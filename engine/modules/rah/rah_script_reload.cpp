/**************************************************************************/
/*  rah_script_reload.cpp                                                 */
/**************************************************************************/
/*  Redot Application Harness (RAH). MIT License. See LICENSE.            */
/**************************************************************************/

#include "rah_write_tools.h"

#include "rah_read_support.h"
#include "core/io/file_access.h"
#include "core/object/script_language.h"
#include "modules/modules_enabled.gen.h"
#include "scene/main/node.h"
#include "scene/resources/material.h"

#ifdef MODULE_GDSCRIPT_ENABLED
#include "modules/gdscript/gdscript_cache.h"
#include "modules/gdscript/gdscript_parser.h"
#endif

namespace {

String script_path(Script *p_script) {
#ifdef MODULE_GDSCRIPT_ENABLED
	if (GDScript *gd = Object::cast_to<GDScript>(p_script)) {
		return gd->get_root_script()->get_path();
	}
#endif
	return p_script->get_path();
}

#ifdef MODULE_GDSCRIPT_ENABLED

// The pinned setter only stores the string and marks the export list dirty.
// Restore it before any parse or notification, including on embedded scripts
// which have no file to reread. Inner classes have their own export lists.
void mark_exports_dirty(GDScript *p_script) {
	const String source = p_script->get_source_code();
	p_script->set_source_code(source.is_empty() ? "\n" : "");
	p_script->set_source_code(source);
}

void invalidate_exports(GDScript *p_script) {
	mark_exports_dirty(p_script);
	for (const KeyValue<StringName, Ref<GDScript>> &inner : p_script->get_subclasses()) {
		invalidate_exports(inner.value.ptr());
	}
}

void trait_names(const GDScriptParser::ClassNode *p_class, const String &p_path, HashMap<StringName, String> &r_traits) {
	if (p_class->type == GDScriptParser::Node::TRAIT) {
		r_traits.insert(p_class->fqcn, p_path);
	}
	for (const GDScriptParser::ClassNode::Member &member : p_class->members) {
		if (member.type == GDScriptParser::ClassNode::Member::CLASS || member.type == GDScriptParser::ClassNode::Member::TRAIT) {
			trait_names(member.m_class, p_path, r_traits);
		}
	}
}

// Inner classes can add more bases. A preload alone is not an ordering
// constraint (a base can preload a child).
void collect_bases(const GDScriptParser::ClassNode *p_class, HashSet<String> &r_bases) {
	if (!p_class->base_type.script_path.is_empty()) {
		r_bases.insert(p_class->base_type.script_path);
	}
	for (const GDScriptParser::UsesNode *trait : p_class->traits) {
		if (!trait->path.is_empty()) {
			r_bases.insert(trait->path);
		}
	}
	for (const GDScriptParser::ClassNode::Member &member : p_class->members) {
		if (member.type == GDScriptParser::ClassNode::Member::CLASS || member.type == GDScriptParser::ClassNode::Member::TRAIT) {
			collect_bases(member.m_class, r_bases);
		}
	}
}

void collect_bases(const GDScript *p_script, const HashMap<StringName, String> &p_traits, HashSet<String> &r_bases) {
	Ref<GDScript> base = p_script->get_base();
	if (base.is_valid()) {
		r_bases.insert(script_path(base.ptr()));
	}
	for (const KeyValue<StringName, String> &trait : p_traits) {
		if (p_script->has_trait(trait.key)) {
			r_bases.insert(trait.value);
		}
	}
	for (const KeyValue<StringName, Ref<GDScript>> &inner : p_script->get_subclasses()) {
		collect_bases(inner.value.ptr(), p_traits, r_bases);
	}
}

struct ScriptOrder {
	const HashSet<String> &changed;
	const HashSet<String> &preserve;
	Array &stale;
	HashMap<String, HashSet<String>> bases;
	HashSet<String> visited;
	HashSet<String> affected;
	Vector<String> paths;

	bool can_refresh(const String &p_path) {
		const String owner = p_path.get_slice("::", 0);
		Ref<GDScript> script = ResourceCache::get_ref(p_path);
		if (!preserve.has(owner) && script.is_valid()) {
			if (script->is_built_in()) {
				invalidate_exports(script.ptr());
				return true;
			}
			String checked;
			if (!RAHReadSupport::existing_path(p_path, checked).is_empty()) {
				return false; // A revert can delete a descendant while restoring its base.
			}
			if (RAHReadSupport::check_dependencies(p_path).is_empty() && script->get_source_code() == FileAccess::get_file_as_string(p_path)) {
				// A nested trait can change the consumer's exports without
				// changing its text. reload(true) alone reuses the old list.
				invalidate_exports(script.ptr());
				return true;
			}
		}
		if (!stale.has(owner)) {
			stale.push_back(owner);
		}
		return false;
	}

	bool visit(const String &p_path) {
		if (visited.has(p_path)) {
			return affected.has(p_path);
		}
		visited.insert(p_path);
		bool reload = changed.has(p_path);
		if (const HashSet<String> *parents = bases.getptr(p_path)) {
			for (const String &parent : *parents) {
				if (visit(parent)) {
					reload = true;
				}
			}
		}
		if (!reload) {
			return false;
		}
		// A script may already contain unsaved editor text. Do not compile
		// that text or propagate through the skipped branch.
		if (!changed.has(p_path) && !can_refresh(p_path)) {
			return false;
		}
		affected.insert(p_path);
		paths.push_back(p_path);
		return true;
	}
};

#endif
} // namespace

Ref<Script> RAHWriteTools::prepare_attachment(const Ref<Script> &p_script) {
#ifdef MODULE_GDSCRIPT_ENABLED
	// An inner base normally gets its exports on its first placeholder.
	// It may be new even after a successful reload of the derived script.
	Ref<GDScript> script = p_script;
	Vector<Ref<GDScript>> inner;
	for (Ref<GDScript> current = script; current.is_valid() && current->is_valid(); current = current->get_base()) {
		if (!current->is_root_script()) {
			inner.push_back(current);
		}
	}
	if (!inner.is_empty()) {
		// Background validation can put unsaved text in the outer script.
		// Parsing it here could strip saved overrides from every open scene.
		for (Ref<GDScript> current = script; current.is_valid(); current = current->get_base()) {
			GDScript *root = current->get_root_script();
			String checked;
			if (!root->is_built_in() && (!RAHReadSupport::existing_path(root->get_path(), checked).is_empty() || root->get_source_code() != FileAccess::get_file_as_string(checked))) {
				return p_script;
			}
		}
		for (const Ref<GDScript> &base : inner) {
			mark_exports_dirty(base.ptr());
		}
		// Refresh existing placeholders as well as the next attachment.
		mark_exports_dirty(script.ptr());
		script->update_exports();
	}
#endif
	return p_script;
}

void RAHWriteTools::SourceReload::collect_traits(const String &p_path, const String &p_source) {
#ifdef MODULE_GDSCRIPT_ENABLED
	if (p_source.contains("trait")) {
		GDScriptParser parser;
		if (parser.parse(p_source, p_path, false) == OK) {
			trait_names(parser.get_tree(), p_path, traits);
		}
	}
#endif
}

// Reloading a script can change the exports on derived instances and trait
// consumers even if the scene tab itself never reloads.
bool RAHWriteTools::SourceReload::uses_source(const Object *p_object, const HashSet<String> &p_changed) const {
	for (Ref<Script> attached = p_object->get_script(); attached.is_valid(); attached = attached->get_base_script()) {
		if (p_changed.has(script_path(attached.ptr()))) {
			return true;
		}
		for (const KeyValue<StringName, String> &trait : traits) {
			if (attached->has_trait(trait.key)) {
				return true;
			}
		}
	}
	if (const ShaderMaterial *material = Object::cast_to<ShaderMaterial>(p_object)) {
		return material->get_shader().is_valid() && p_changed.has(material->get_shader()->get_path());
	}
	if (const Node *node = Object::cast_to<Node>(p_object)) {
		for (int i = 0; i < node->get_child_count(true); i++) {
			if (uses_source(node->get_child(i, true), p_changed)) {
				return true;
			}
		}
	}
	return false;
}

Vector<String> RAHWriteTools::SourceReload::script_order(const HashSet<String> &p_scripts, const HashSet<String> &p_preserve, Array &r_stale) const {
#ifdef MODULE_GDSCRIPT_ENABLED
	if (p_scripts.is_empty()) {
		return {};
	}
	// A restore can change extends on both sides of an edge. Resolve those
	// declarations from the restored files before compiling any of them.
	ScriptOrder order{ p_scripts, p_preserve, r_stale };
	for (const String &path : p_scripts) {
		GDScriptCache::remove_parser(path);
		Ref<GDScript> gd = ResourceCache::get_ref(path);
		// In the editor the analyzer reads cached trait text. Stage the
		// restored text before resolving any other file's uses clause.
		if (gd.is_valid()) {
			invalidate_exports(gd.ptr());
			if (p_scripts.size() > 1) {
				gd->load_source_code(path);
			}
		}
	}
	List<Ref<Resource>> cached;
	ResourceCache::get_cached_resources(&cached);
	for (const Ref<Resource> &resource : cached) {
		Ref<GDScript> gd = resource;
		if (gd.is_null()) {
			continue;
		}
		const String path = gd->get_path();
		if (p_scripts.has(path) && p_scripts.size() > 1) {
			Error err;
			Ref<GDScriptParserRef> parser = GDScriptCache::get_parser(path, GDScriptParserRef::USES_SOLVED, err);
			if (err == OK && parser.is_valid()) {
				collect_bases(parser->get_parser()->get_tree(), order.bases[path]);
			}
		} else if (path.begins_with("res://")) {
			// After a failed analysis the script can still have its base link.
			// Restoring a removed member should repair that child too.
			collect_bases(gd.ptr(), traits, order.bases[path]);
		}
	}
	for (const String &path : p_scripts) {
		order.visit(path);
	}
	// Unchanged descendants still hold copies of the old member indices.
	for (const KeyValue<String, HashSet<String>> &entry : order.bases) {
		order.visit(entry.key);
	}
	return order.paths;
#else
	Vector<String> paths;
	for (const String &path : p_scripts) {
		paths.push_back(path);
	}
	return paths;
#endif
}
