/**************************************************************************/
/*  rah_resource_tools.cpp                                                */
/**************************************************************************/
/*  Redot Application Harness (RAH). MIT License. See LICENSE.            */
/**************************************************************************/

#include "rah_write_tools.h"

#include "rah_node_tools.h"
#include "rah_read_support.h"
#include "rah_registry.h"
#include "rah_invariant_checker.h"
#include "rah_live.h"
#include "core/core_constants.h"
#include "core/io/config_file.h"
#include "core/io/dir_access.h"
#include "core/io/file_access.h"
#include "core/io/resource_importer.h"
#include "core/io/resource_loader.h"
#include "core/io/resource_uid.h"
#include "core/object/script_language.h"
#include "editor/docks/import_dock.h"
#include "editor/docks/inspector_dock.h"
#include "editor/editor_node.h"
#include "editor/editor_undo_redo_manager.h"
#include "editor/gui/create_dialog.h"
#include "editor/inspector/editor_inspector.h"
#include "editor/settings/editor_feature_profile.h"
#include "scene/resources/packed_scene.h"
#include "scene/resources/sprite_frames.h"

using Read = RAHReadSupport;

namespace {
bool object_read_only(Object *p_object) {
	if (p_object->has_method("_is_read_only") && bool(p_object->call("_is_read_only"))) {
		return true;
	}
	Resource *resource = Object::cast_to<Resource>(p_object);
	return resource && EditorNode::get_singleton()->is_resource_read_only(Ref<Resource>(resource));
}

bool property_info(Object *p_object, const StringName &p_name, PropertyInfo &r_info) {
	List<PropertyInfo> properties;
	p_object->get_property_list(&properties, true);
	for (const PropertyInfo &info : properties) {
		if (info.name == p_name && !(info.usage & (PROPERTY_USAGE_GROUP | PROPERTY_USAGE_SUBGROUP | PROPERTY_USAGE_CATEGORY))) {
			r_info = info;
			return true;
		}
	}
	return false;
}

// Same rule as EditorInspector::_is_property_disabled_by_feature_profile.
bool hidden_by_profile(Object *p_object, const StringName &p_property) {
	EditorFeatureProfileManager *profiles = EditorFeatureProfileManager::get_singleton();
	const Ref<EditorFeatureProfile> profile = profiles ? profiles->get_current_profile() : Ref<EditorFeatureProfile>();
	if (profile.is_null()) {
		return false;
	}
	for (StringName name = p_object->get_class(); name != StringName(); name = ClassDB::get_parent_class(name)) {
		if (profile->is_class_property_disabled(name, p_property) || profile->is_class_disabled(name)) {
			return true;
		}
	}
	return false;
}

// The Inspector only edits editor-visible properties that the feature profile allows.
bool inspector_editable(Object *p_object, const PropertyInfo &p_info) {
	return (p_info.usage & PROPERTY_USAGE_EDITOR) && !(p_info.usage & PROPERTY_USAGE_READ_ONLY) && !hidden_by_profile(p_object, p_info.name);
}

int path_hint(const PropertyInfo &p_info, bool &r_array) {
	r_array = false;
	if (p_info.type == Variant::STRING || p_info.type == Variant::STRING_NAME) {
		return p_info.hint;
	}
	// Typed arrays of paths: hint_string "<type>/<hint>:<filter>".
	if ((p_info.type == Variant::ARRAY || p_info.type == Variant::PACKED_STRING_ARRAY) && p_info.hint == PROPERTY_HINT_TYPE_STRING) {
		const String head = p_info.hint_string.get_slice(":", 0);
		if (head.contains("/") && (head.get_slice("/", 0).to_int() == Variant::STRING || head.get_slice("/", 0).to_int() == Variant::STRING_NAME)) {
			r_array = true;
			return head.get_slice("/", 1).to_int();
		}
	}
	return PROPERTY_HINT_NONE;
}

// Path-valued properties reach @tool setters and importers, so they stay inside the
// project; the stock UI accepts any typed path (expected difference RAH-M6a-R3).
Dictionary check_path_value(const PropertyInfo &p_info, const Variant &p_value) {
	bool array = false;
	const int hint = path_hint(p_info, array);
	if (hint == PROPERTY_HINT_GLOBAL_FILE || hint == PROPERTY_HINT_GLOBAL_DIR || hint == PROPERTY_HINT_GLOBAL_SAVE_FILE) {
		return Read::error("unsupported", "properties that take paths outside the project are refused: " + String(p_info.name));
	}
	if (hint != PROPERTY_HINT_FILE && hint != PROPERTY_HINT_DIR && hint != PROPERTY_HINT_SAVE_FILE && hint != PROPERTY_HINT_FILE_PATH) {
		return Dictionary();
	}
	PackedStringArray values;
	if (array) {
		values = PackedStringArray(p_value);
	} else {
		values.push_back(p_value);
	}
	for (String text : values) {
		if (text.is_empty()) {
			continue;
		}
		if (text.begins_with("uid://")) {
			const ResourceUID::ID id = ResourceUID::get_singleton()->text_to_id(text);
			if (id == ResourceUID::INVALID_ID || !ResourceUID::get_singleton()->has_id(id)) {
				return Read::error("bad_path", "unknown uid in path property: " + String(p_info.name));
			}
			text = ResourceUID::get_singleton()->get_id_path(id);
		}
		String path;
		Dictionary failure = Read::path(text, path);
		if (!failure.is_empty()) {
			return Read::error("bad_path", "path property must name a res:// path inside the project: " + String(p_info.name));
		}
		Ref<DirAccess> da = DirAccess::create(DirAccess::ACCESS_RESOURCES);
		String current = "res://";
		for (const String &segment : path.trim_prefix("res://").split("/", false)) {
			current = current.path_join(segment);
			if (da->is_link(current)) {
				return Read::error("bad_path", "path property cannot traverse a filesystem link: " + String(p_info.name));
			}
		}
	}
	return Dictionary();
}

bool resource_is(const Ref<Resource> &p_resource, const String &p_class) {
	if (p_resource->is_class(p_class)) {
		return true;
	}
	Ref<Script> script = p_resource->get_script();
	while (script.is_valid()) {
		if (script->get_global_name() == StringName(p_class)) {
			return true;
		}
		script = script->get_base_script();
	}
	return false;
}

bool matches_hint(const Ref<Resource> &p_resource, const PropertyInfo &p_info, const Ref<Script> &p_script = {}) {
	if (p_script.is_valid()) {
		const Ref<Script> actual = p_resource->get_script();
		return actual.is_valid() && actual->inherits_script(p_script);
	}
	if (p_info.hint == PROPERTY_HINT_RESOURCE_TYPE) {
		bool allowed = false;
		for (const String &part : p_info.hint_string.split(",")) {
			const String type = part.strip_edges();
			if (type.begins_with("-")) {
				if (resource_is(p_resource, type.substr(1))) {
					return false;
				}
			} else {
				allowed = allowed || resource_is(p_resource, type);
			}
		}
		return allowed;
	}
	return p_info.class_name == StringName() || resource_is(p_resource, p_info.class_name);
}

// Follow stored links within one owner. The editor retargets direct slots
// on scene save, but an undo can bring back a displaced instance inside
// a built-in material or a container such as SpriteFrames.animations.
template <typename F>
class ResourceLinks {
	const F &visit;
	HashSet<ObjectID> seen;
	HashSet<const void *> active;
	struct Repair {
		Variant original; // Keep the backing address alive for this walk.
		Variant replacement;
	};
	HashMap<const void *, Repair> repairs;
	HashMap<const void *, Repair> aliases;
	HashSet<const void *> checked_history;
	bool updating_history = false;

	static const void *identity(const Variant &p_value) {
		return p_value.get_type() == Variant::ARRAY ? Array(p_value).id() : Dictionary(p_value).id();
	}

	bool value(Variant &r_value, const PropertyInfo &p_type, bool &r_changed, const Ref<Script> &p_script = {}, bool p_alias = false) {
		if (r_value.get_type() == Variant::OBJECT) {
			if (updating_history) {
				return true; // Never visit or edit an object held only by history.
			}
			const Ref<Resource> original = r_value;
			if (original.is_null()) {
				return true;
			}
			Ref<Resource> link = original;
			// A live alias can already hold the current file, so the
			// resolver alone cannot check the restored slot's constraint.
			if (!visit(p_type, link, p_script) || (p_alias && !matches_hint(link, p_type, p_script))) {
				return false;
			}
			if (link != original) {
				r_value = link;
				r_changed = true;
			}
			return !link->is_built_in() || walk(link.ptr());
		}
		const bool array = r_value.get_type() == Variant::ARRAY;
		if (!array && r_value.get_type() != Variant::DICTIONARY) {
			return true;
		}
		const void *id = identity(r_value);
		if (updating_history) {
			if (const Repair *known = repairs.getptr(id)) {
				r_value = known->replacement;
				r_changed = true;
				return true;
			}
			// Shared branches in history need only one scan. Live slots
			// still require validation against each property's constraints.
			if (checked_history.has(id)) {
				return true;
			}
		} else if (const Repair *alias = aliases.getptr(id)) {
			// The same container may have been detached again before another
			// replacement. Check its current contents for displaced links too.
			r_value = alias->replacement;
			r_changed = true;
			bool changed = false;
			return value(r_value, p_type, changed, p_script, true);
		}
		if (active.has(id)) {
			return true;
		}
		active.insert(id);
		const Variant original = r_value;
		// A typed container keeps its script constraint separately from the native class.
		const Ref<Script> script = array ? Array(r_value).get_typed_script() : Dictionary(r_value).get_typed_value_script();
		PropertyInfo item;
		item.class_name = array ? Array(r_value).get_typed_class_name() : Dictionary(r_value).get_typed_value_class_name();
		if (item.class_name == StringName()) {
			item.class_name = p_type.class_name;
		}
		// Copy only on change. An undo value can share this container.
		Array keys = array ? Array() : Dictionary(r_value).keys();
		PropertyInfo key_type;
		key_type.class_name = keys.get_typed_class_name();
		const Ref<Script> key_script = keys.get_typed_script();
		bool rekey = false;
		const int count = array ? Array(r_value).size() : keys.size();
		for (int i = 0; i < count; i++) {
			const Variant original_key = array ? Variant() : keys.get(i);
			Variant entry = array ? Array(r_value).get(i) : Dictionary(r_value).get(original_key, Variant());
			if (!array) {
				Variant key = original_key;
				bool key_changed = false;
				if (!value(key, key_type, key_changed, key_script, p_alias)) {
					return false;
				}
				if (key_changed) {
					keys.set(i, key);
					rekey = true;
				}
			}
			bool changed = false;
			if (!value(entry, item, changed, script, p_alias)) {
				return false;
			}
			if (changed) {
				if (!r_changed) {
					r_value = r_value.duplicate(false);
					r_changed = true;
				}
				if (array) {
					Array(r_value).set(i, entry);
				} else if (!Dictionary(r_value).set(original_key, entry)) {
					return false;
				}
			}
		}
		if (rekey) {
			// Keep the original order and both type constraints. Two displaced
			// keys can resolve to one file. Never silently merge their entries.
			const Array values = Dictionary(r_value).values();
			Dictionary updated = Dictionary(r_value).duplicate(false);
			updated.clear();
			for (int i = 0; i < count; i++) {
				if (updated.has(keys[i]) || !updated.set(keys[i], values[i])) {
					return false;
				}
			}
			r_value = updated;
			r_changed = true;
		}
		active.erase(id);
		// Validate each slot under its own constraints before sharing a repair.
		// Equal but independent containers must stay independent.
		if (r_changed) {
			if (const Repair *repair = repairs.getptr(id)) {
				r_value = repair->replacement;
			} else {
				// Shallow duplicates are writable. Restore this container's
				// flag after filling it, before sharing it with other slots.
				if (original.is_read_only()) {
					if (array) {
						Array(r_value).make_read_only();
					} else {
						Dictionary(r_value).make_read_only();
					}
				}
				repairs.insert(id, Repair{ original, r_value });
			}
		} else if (updating_history) {
			checked_history.insert(id);
		}
		return true;
	}

public:
	explicit ResourceLinks(const F &p_visit) : visit(p_visit) {}

	// UndoRedo keeps the original property value. Remember only identity
	// matches in the corresponding editor action, including nested aliases.
	void history(bool p_update) {
		if (p_update && repairs.is_empty()) {
			return;
		}
		active.clear();
		updating_history = p_update;
		EditorUndoRedoManager *manager = EditorUndoRedoManager::get_singleton();
		EditorData &data = EditorNode::get_editor_data();
		for (int i = -1; i < data.get_edited_scene_count(); i++) {
			const int id = i < 0 ? EditorUndoRedoManager::GLOBAL_HISTORY : data.get_scene_history_id(i);
			if (!manager->has_history(id)) {
				continue;
			}
			EditorUndoRedoManager::History &history = manager->get_or_create_history(id);
			for (auto *stack : { &history.undo_stack, &history.redo_stack }) {
				for (EditorUndoRedoManager::Action &action : *stack) {
					for (auto &slot : action.containers) {
						if (p_update) {
							Variant current = slot.current;
							bool changed = false;
							if (!value(current, PropertyInfo(), changed)) {
								active.clear();
							} else if (changed) {
								slot.current = current;
							}
						} else if (identity(slot.recorded) != identity(slot.current)) {
							aliases.insert(identity(slot.recorded), Repair{ slot.recorded, slot.current });
						}
					}
				}
			}
		}
	}

	bool walk(Object *p_object) {
		if (seen.has(p_object->get_instance_id()) || Object::cast_to<Script>(p_object) || Object::cast_to<PackedScene>(p_object)) {
			return true;
		}
		seen.insert(p_object->get_instance_id());
		List<PropertyInfo> properties;
		p_object->get_property_list(&properties);
		for (PropertyInfo &info : properties) {
			if (!(info.usage & PROPERTY_USAGE_STORAGE) || info.name == SNAME("script") ||
					(info.type != Variant::OBJECT && info.type != Variant::ARRAY && info.type != Variant::DICTIONARY && info.type != Variant::NIL)) {
				continue;
			}
			if (info.name == SNAME("animations") && Object::cast_to<SpriteFrames>(p_object)) {
				// SpriteFrames serializes Texture2D references in untyped frame dictionaries.
				info.class_name = SNAME("Texture2D");
			}
			Variant slot = p_object->get(info.name);
			bool changed = false;
			if (!value(slot, info, changed)) {
				return false;
			}
			if (changed) {
				bool valid = false;
				p_object->set(info.name, slot, &valid);
				if (!valid) {
					return false;
				}
			}
		}
		if (Node *node = Object::cast_to<Node>(p_object)) {
			for (int i = 0; i < node->get_child_count(); i++) {
				if (!walk(node->get_child(i))) {
					return false;
				}
			}
		}
		return true;
	}
};

Array usage_names(uint32_t p_usage) {
	Array result;
	for (int i = 0; i < CoreConstants::get_global_constant_count(); i++) {
		const String name = CoreConstants::get_global_constant_name(i);
		const uint32_t flag = CoreConstants::get_global_constant_value(i);
		if (name.begins_with("PROPERTY_USAGE_") && flag && !(flag & (flag - 1)) && (p_usage & flag)) {
			result.push_back(name);
		}
	}
	return result;
}

Dictionary field(const String &p_type, const String &p_description, const Variant &p_default = Variant()) {
	Dictionary result;
	result["type"] = p_type;
	result["description"] = p_description;
	result["default"] = p_default.get_type() != Variant::NIL ? p_default : p_type == "string" ? Variant("") : p_type == "boolean" ? Variant(false) : p_type == "integer" ? Variant(0) : Variant(Dictionary());
	return result;
}

void tool(RAHRegistry *p_registry, const String &p_name, const String &p_description, const Dictionary &p_properties, const Array &p_required, const Callable &p_handler, bool p_read_only = false) {
	Dictionary schema;
	schema["type"] = "object";
	schema["properties"] = p_properties;
	schema["required"] = p_required;
	Dictionary annotations;
	annotations["readOnlyHint"] = p_read_only;
	annotations["destructiveHint"] = !p_read_only;
	annotations["idempotentHint"] = p_read_only;
	annotations["openWorldHint"] = false;
	Dictionary descriptor;
	descriptor["name"] = p_name;
	descriptor["description"] = p_description;
	descriptor["input_schema"] = schema;
	descriptor["annotations"] = annotations;
	descriptor["contexts"] = RAHLive::contexts(p_name);
	p_registry->register_core_tool(descriptor, p_handler);
}
} // namespace

Dictionary RAHWriteTools::_resource(const String &p_input, const String &p_sub, String &r_path, Ref<Resource> &r_base, Ref<Resource> &r_resource) {
	Dictionary failure = Read::existing_path(p_input, r_path);
	if (!failure.is_empty()) {
		return failure;
	}
	String address = r_path;
	if (!p_sub.is_empty()) {
		failure = Read::existing_path(r_path + "::" + p_sub, address, false, true);
		if (!failure.is_empty()) {
			return failure;
		}
	}
	if (RAHLive::in_live_call()) {
		// M6C-D39: only a built-in resource of an open scene, found among that scene's own objects. A resource file, a disk
		// copy and the cache's copy (which may be a stale load) are never used, so the edit lands on what the person sees.
		const String extension = r_path.get_extension();
		if ((extension != "tscn" && extension != "scn") || p_sub.is_empty()) {
			return RAHLive::external_blocked(address);
		}
		EditorData &data = EditorNode::get_editor_data();
		const int index = data.get_edited_scene_from_path(r_path);
		if (index < 0 || !data.get_edited_scene_root(index)) {
			return Read::error("not_open", "scene must be open: " + r_path);
		}
		r_base = Ref<Resource>();
		return RAHLive::scene_resource(data.get_edited_scene_root(index), address, r_resource);
	}
	failure = Read::check_dependencies(address);
	if (!failure.is_empty()) {
		return failure;
	}
	r_base = ResourceLoader::load(r_path, "", ResourceFormatLoader::CACHE_MODE_REUSE);
	r_resource = p_sub.is_empty() ? r_base : Read::subresource(r_base, address);
	if (r_resource.is_null()) {
		return Read::error(r_base.is_valid() ? "not_found" : "load_failed", "could not load resource: " + address);
	}
	return Dictionary();
}

Dictionary RAHWriteTools::_new_resource(const String &p_class, const Dictionary &p_properties, const String &p_owner, Ref<Resource> &r_resource, int p_depth) {
	if (p_depth > 16 || p_properties.size() > 1000) {
		return Read::error("bad_argument", "resource construction exceeds depth or property limit");
	}
	String native = p_class;
	String script_path;
	if (ScriptServer::is_global_class(p_class) && ScriptServer::is_global_class_abstract(p_class)) {
		return Read::error("bad_argument", "class must be a concrete Resource");
	}
	if (ScriptServer::is_global_class(p_class)) {
		native = ScriptServer::get_global_class_native_base(p_class);
		Dictionary failure = Read::existing_path(ScriptServer::get_global_class_path(p_class), script_path);
		if (failure.is_empty()) {
			failure = Read::check_dependencies(script_path);
		}
		if (!failure.is_empty()) {
			return failure;
		}
		if (script_path.begins_with("res://addons/")) {
			for (int i = script_path.find_char('/', 13); i >= 0; i = script_path.find_char('/', i + 1)) {
				const String plugin = script_path.substr(0, i).path_join("plugin.cfg");
				if (FileAccess::exists(plugin)) {
					if (!EditorNode::get_singleton()->is_addon_plugin_enabled(plugin)) {
						return Read::error("bad_argument", "Resource class belongs to a disabled add-on");
					}
					break;
				}
			}
		}
	}
	EditorFeatureProfileManager *profiles = EditorFeatureProfileManager::get_singleton();
	const Ref<EditorFeatureProfile> profile = profiles ? profiles->get_current_profile() : Ref<EditorFeatureProfile>();
	if (p_class.begins_with("Editor") || native.begins_with("Editor") || (profile.is_valid() && (profile->is_class_disabled(p_class) || profile->is_class_disabled(native)))) {
		return Read::error("bad_argument", "Resource class is hidden by the editor's creation filters");
	}
	if (!ClassDB::class_exists(native) || !ClassDB::is_class_exposed(native) || !ClassDB::is_parent_class(native, "Resource") || !ClassDB::can_instantiate(native)) {
		return Read::error("bad_argument", "class must be a concrete Resource: " + Read::safe_text(p_class));
	}
	// Same constructors and automatic property initialization as New Resource / the picker.
	Variant instance;
	if (script_path.is_empty()) {
		instance = ClassDB::instantiate(p_class);
	} else {
		// The editor uses the cached script's native base to create the instance.
		const Ref<Script> script = RAHNodeTools::_load_attachment(script_path);
		if (script.is_valid() && !script->get_instance_base_type().is_empty()) {
			instance = EditorNode::get_editor_data().script_class_instance(p_class);
		}
	}
	r_resource = instance;
	if (r_resource.is_null()) {
		return Read::error("bad_argument", "could not instantiate Resource class: " + Read::safe_text(p_class));
	}
	if (!p_owner.is_empty()) {
		// A previous temporary child can still be held by redo after a save
		// resets the engine's generator for this file.
		String address;
		do {
			address = p_owner + "::" + Resource::generate_scene_unique_id();
		} while (ResourceCache::has(address));
		r_resource->set_path(address);
	}
	EditorNode::get_editor_data().instantiate_object_properties(r_resource.ptr());
	if (!p_properties.is_empty() && object_read_only(r_resource.ptr())) {
		return Read::error("bad_argument", "new resource is read-only");
	}
	for (const KeyValue<Variant, Variant> &entry : p_properties) {
		PropertyInfo info;
		if (entry.key.get_type() != Variant::STRING || !property_info(r_resource.ptr(), entry.key, info) || !inspector_editable(r_resource.ptr(), info) || entry.key == Variant("script") || entry.key == Variant("resource_path")) {
			return Read::error("bad_argument", "new resource property is unknown, hidden from the Inspector, read-only or reserved: " + Read::safe_text(entry.key));
		}
		Variant value = entry.value;
		Dictionary failure = _decode_property(info, value, p_owner, p_depth);
		if (!failure.is_empty()) {
			return failure;
		}
		bool valid = false;
		r_resource->set(info.name, value, &valid);
		if (!valid) {
			return Read::error("bad_argument", "resource rejected property: " + String(info.name));
		}
	}
	return Dictionary();
}

Dictionary RAHWriteTools::_decode_property(const PropertyInfo &p_info, Variant &r_value, const String &p_owner, int p_depth) {
	if (p_info.type != Variant::OBJECT || p_info.hint == PROPERTY_HINT_NODE_TYPE || ClassDB::is_parent_class(p_info.class_name, "Node")) {
		Dictionary failure = _property_value(p_info.name, p_info.type, r_value, false);
		return failure.is_empty() ? check_path_value(p_info, r_value) : failure;
	}
	if (r_value.get_type() == Variant::NIL) {
		return Dictionary();
	}
	if (r_value.get_type() != Variant::DICTIONARY) {
		return Read::error("bad_argument", "Resource value must be null, {resource} or {new, properties}");
	}
	// M6C-D38: a value that would load or instantiate an object (a file, a script class, a @tool script) is never live.
	const Dictionary blocked = RAHLive::object_value_blocked();
	if (!blocked.is_empty()) {
		return blocked;
	}
	const Dictionary encoded = r_value;
	Ref<Resource> resource;
	Dictionary failure;
	if (encoded.size() == 1 && encoded.has("resource") && encoded["resource"].get_type() == Variant::STRING) {
		String path;
		Ref<Resource> base;
		failure = _resource(encoded["resource"], "", path, base, resource);
	} else if (encoded.has("new") && encoded["new"].get_type() == Variant::STRING && encoded.size() == (encoded.has("properties") ? 2 : 1) && (!encoded.has("properties") || encoded["properties"].get_type() == Variant::DICTIONARY)) {
		failure = _new_resource(encoded["new"], encoded.get("properties", Dictionary()), p_owner, resource, p_depth + 1);
	} else {
		return Read::error("bad_argument", "Resource value accepts only {resource: path} or {new: class, properties?: map}");
	}
	if (!failure.is_empty()) {
		return failure;
	}
	if (!matches_hint(resource, p_info)) {
		return Read::error("bad_argument", "Resource class does not satisfy property hint: " + String(p_info.name));
	}
	r_value = resource;
	return Dictionary();
}

Dictionary RAHWriteTools::_property_list(const Dictionary &p_args) {
	const bool scene = p_args.has("scene");
	if (scene == p_args.has("resource") || (scene && (!p_args.has("node") || p_args.has("sub_resource"))) || (!scene && p_args.has("node"))) {
		return Read::error("bad_argument", "use {scene, node} or {resource, sub_resource?}");
	}
	int limit, offset;
	if (!Read::integer(p_args, "limit", 100, 1, 1000, limit) || !Read::integer(p_args, "offset", 0, 0, INT_MAX, offset)) {
		return Read::error("bad_argument", "limit must be 1-1000 and offset non-negative");
	}
	Object *object = nullptr;
	Ref<Resource> base, resource;
	String path;
	Dictionary failure;
	if (scene) {
		int index;
		failure = _open(p_args["scene"], path, index);
		Node *node = nullptr;
		if (failure.is_empty()) {
			failure = _node(p_args, index, node);
		}
		object = node;
	} else {
		failure = _resource(p_args["resource"], p_args.get("sub_resource", ""), path, base, resource);
		object = resource.ptr();
	}
	if (!failure.is_empty()) {
		return failure;
	}
	List<PropertyInfo> properties;
	object->get_property_list(&properties, true);
	Array items;
	Read::Encoder encoder;
	String category, group, subgroup, group_base, subgroup_base;
	for (const PropertyInfo &info : properties) {
		String kind = "property";
		if (info.usage & PROPERTY_USAGE_CATEGORY) {
			kind = "category";
			category = info.name;
			group = "";
			subgroup = "";
			group_base = "";
			subgroup_base = "";
		} else if (info.usage & PROPERTY_USAGE_GROUP) {
			kind = "group";
			group = info.name;
			group_base = info.hint_string.get_slice(",", 0);
			subgroup = "";
			subgroup_base = "";
		} else if (info.usage & PROPERTY_USAGE_SUBGROUP) {
			kind = "subgroup";
			subgroup = info.name;
			subgroup_base = info.hint_string.get_slice(",", 0);
		} else if (!(info.usage & PROPERTY_USAGE_EDITOR) || hidden_by_profile(object, info.name)) {
			continue;
		}
		if (kind == "property") {
			String label = info.name;
			if (!subgroup.is_empty() && !subgroup_base.is_empty()) {
				if (label.begins_with(subgroup_base)) {
					label = label.trim_prefix(subgroup_base);
				} else if (!subgroup_base.begins_with(label)) {
					subgroup = "";
				}
			}
			if (!group.is_empty() && !group_base.is_empty() && subgroup.is_empty() && !label.begins_with(group_base) && !group_base.begins_with(label)) {
				group = "";
				subgroup = "";
			}
		}
		Dictionary item;
		item["kind"] = kind;
		item["name"] = Read::safe_text(info.name);
		item["type"] = Variant::get_type_name(info.type);
		item["class_name"] = Read::safe_text(info.class_name);
		item["hint"] = info.hint;
		item["hint_string"] = Read::safe_text(info.hint_string);
		item["usage"] = usage_names(info.usage);
		item["category"] = Read::safe_text(category);
		item["group"] = Read::safe_text(group);
		item["subgroup"] = Read::safe_text(subgroup);
		const bool read_only = (info.usage & PROPERTY_USAGE_READ_ONLY) || object_read_only(object);
		item["read_only"] = read_only;
		bool valid = false;
		Variant revert;
		if (kind == "property") {
			revert = EditorPropertyRevert::get_property_revert_value(object, info.name, &valid);
		}
		item["can_revert"] = kind == "property" && !read_only && EditorPropertyRevert::can_property_revert(object, info.name);
		item["revert_value"] = valid ? encoder.encode(revert) : Variant();
		item["value"] = kind == "property" ? encoder.encode(object->get(info.name)) : Variant();
		items.push_back(item);
	}
	return encoder.finish(Read::page(items, "properties", limit, offset));
}

void RAHWriteTools::ResourceCheckpoint::begin(const Ref<Resource> &p_target) {
	EditorUndoRedoManager *manager = EditorUndoRedoManager::get_singleton();
	const int id = EditorUndoRedoManager::GLOBAL_HISTORY;
	if (p_target.is_null() || manager->get_history_id_for_object(p_target.ptr()) != id) {
		return;
	}
	target = p_target;
	target_was_clean = !target->is_edited();
	version = manager->get_or_create_history(id).undo_redo->get_version();
	clean = !manager->is_history_unsaved(id);
	if (clean) {
		// Inspector hooks can add changes to another resource in the same action.
		List<Ref<Resource>> cached;
		ResourceCache::get_cached_resources(&cached);
		for (const Ref<Resource> &res : cached) {
			if (res->is_edited()) { dirty.insert(res->get_instance_id(), res->get_edited_version()); }
		}
	}
}

void RAHWriteTools::ResourceCheckpoint::saved(bool p_undo) {
	EditorUndoRedoManager *manager = EditorUndoRedoManager::get_singleton();
	const int id = EditorUndoRedoManager::GLOBAL_HISTORY;
	EditorUndoRedoManager::History &history = manager->get_or_create_history(id);
	// A save can run plugin callbacks. Never credit a different action, or
	// allow a later undo to reach a stale save point after a mixed save.
	const auto &stack = p_undo ? history.redo_stack : history.undo_stack;
	bool isolated = clean && history.undo_redo->get_version() == (p_undo ? version - 1 : version + 1) &&
			!stack.is_empty() && stack.back()->get().inspector_resource == target->get_instance_id() && !target->is_edited();
	if (isolated) {
		List<Ref<Resource>> cached;
		ResourceCache::get_cached_resources(&cached);
		for (const Ref<Resource> &res : cached) {
			if (!res->is_edited()) { continue; }
			const uint32_t *previous_version = dirty.getptr(res->get_instance_id());
			if (!previous_version || *previous_version != res->get_edited_version()) {
				isolated = false;
				break;
			}
		}
	}
	if (isolated) {
		manager->set_history_as_saved(id);
	} else if (manager->is_history_unsaved(id)) {
		manager->set_history_as_unsaved(id);
	} else {
		return;
	}
	manager->emit_signal(SNAME("history_changed"));
}

Dictionary RAHWriteTools::ResourceCheckpoint::persist(const Ref<Resource> &p_owner, const String &p_path, bool p_save, bool p_undo) {
	if (RAHLive::in_live_call()) {
		return RAHLive::disk_write_blocked();
	}
	RAHRegistry *registry = RAHRegistry::get_singleton();
	RAHWriteTools *pipeline = registry ? registry->get_write_pipeline() : nullptr;
	if (!p_save) {
		// A scene save can run before the atlas editor flags its file, or
		// while a filesystem reload has left the child outside the cache.
		p_owner->set_edited(true);
		if (pipeline) {
			pipeline->pending_owners.insert(p_owner);
		}
		return Dictionary();
	}
	// Saving one property also writes earlier pending edits in this file.
	// If a later transaction check rejects it, keep those edits in memory.
	if (pipeline && pipeline->pending_owners.has(p_owner)) {
		pipeline->pending_save.files.insert(p_path);
		pipeline->pending_save.histories.insert(EditorUndoRedoManager::GLOBAL_HISTORY);
	}
	if (EditorNode::get_singleton()->save_resource_with_error(p_owner, p_path) != OK) {
		p_owner->set_edited(true);
		if (pipeline) {
			pipeline->pending_owners.insert(p_owner);
		}
		return Read::error("save_failed", "could not save resource: " + p_path);
	}
	if (pipeline && !clean && target.is_valid()) {
		pipeline->pending_save.resource_action = target->get_instance_id();
		pipeline->pending_save.resource_version = version;
		pipeline->pending_save.resource_was_clean = target_was_clean;
	}
	saved(p_undo);
	return Dictionary();
}

Dictionary RAHWriteTools::_resource_set_property(const Dictionary &p_args) {
	String path;
	Dictionary failure = Read::existing_path(p_args["path"], path);
	if (!failure.is_empty()) {
		return failure;
	}
	if (FileAccess::exists(path + ".import") || ResourceLoader::is_imported(path)) {
		return Read::error("unsupported", "imported resources cannot be edited; use import_set_options");
	}
	const bool scene = path.get_extension() == "tscn" || path.get_extension() == "scn";
	if ((!scene && path.get_extension() != "tres" && path.get_extension() != "res") || (scene && String(p_args.get("sub_resource", "")).is_empty())) {
		return Read::error("unsupported", "use a .tres/.res or a scene with sub_resource");
	}
	int index = -1;
	if (scene) {
		failure = _open(p_args["path"], path, index);
		if (!failure.is_empty()) {
			return failure;
		}
	}
	Ref<Resource> base, resource;
	failure = _resource(p_args["path"], p_args.get("sub_resource", ""), path, base, resource);
	if (!failure.is_empty()) {
		return failure;
	}
	failure = RAHLive::scripted_blocked(resource.ptr());
	if (!failure.is_empty()) {
		return failure;
	}
	const String property = p_args["property"];
	PropertyInfo info;
	if (!property_info(resource.ptr(), property, info) || !inspector_editable(resource.ptr(), info) || object_read_only(resource.ptr()) || property == "script" || property == "resource_path") {
		return Read::error("bad_argument", "resource property is unknown, hidden from the Inspector, read-only or reserved: " + Read::safe_text(property));
	}
	Variant value = p_args["value"];
	failure = _decode_property(info, value, path);
	if (!failure.is_empty()) {
		return failure;
	}
	ResourceCheckpoint checkpoint;
	if (!scene && bool(p_args.get("save", true))) {
		checkpoint.begin(resource);
	}
	if (InspectorDock::get_singleton()->get_inspector()->set_property_with_undo(resource.ptr(), property, value, info.usage & PROPERTY_USAGE_UPDATE_ALL_IF_MODIFIED) != OK) {
		return Read::error("edit_failed", "inspector could not set resource property");
	}
	Dictionary result;
	const bool save = p_args.get("save", true);
	if (!scene) {
		result = checkpoint.persist(base, path, save);
	} else if (save) {
		result = _save(path, index);
	}
	if (RAHRegistry::is_error(result)) {
		return result;
	}
	result["path"] = path;
	result["value"] = Read::encode(resource->get(property));
	return result;
}

bool RAHWriteTools::_compatible_replacement(const Ref<Resource> &p_previous, const Ref<Resource> &p_current, const HashSet<String> &p_restored) {
	if (p_previous.is_null() || (p_previous->get_class() == p_current->get_class() && p_previous->get_script() == p_current->get_script())) {
		return true;
	}
	auto accepts = [&](const PropertyInfo &p_info, const Ref<Resource> &p_link, const Ref<Script> &p_script) {
		return p_link != p_previous || matches_hint(p_current, p_info, p_script);
	};
	ResourceLinks links(accepts);
	List<Ref<Resource>> cached;
	ResourceCache::get_cached_resources(&cached);
	for (const Ref<Resource> &res : cached) {
		const String path = res->get_path().get_slice("::", 0);
		if (path.begins_with("res://") && !p_restored.has(path) && res != p_previous && !Object::cast_to<Script>(res.ptr()) &&
				!Object::cast_to<PackedScene>(res.ptr()) && !links.walk(res.ptr())) {
			return false;
		}
	}
	EditorData &data = EditorNode::get_editor_data();
	for (int i = 0; i < data.get_edited_scene_count(); i++) {
		Node *root = data.get_edited_scene_root(i);
		if (root && !p_restored.has(data.get_scene_path(i)) && !links.walk(root)) {
			return false;
		}
	}
	return true;
}

// Saving over an existing file transfers its path to the new instance.
// As in the Import dock, retarget cached consumers too. Otherwise a later
// save embeds the old pathless instance as a new child of the consumer.
Error RAHWriteTools::_replace_external(const Ref<Resource> &p_previous, const Ref<Resource> &p_current, const String &p_path, bool p_save) {
	EditorNode *editor = EditorNode::get_singleton();
	if (p_previous.is_null()) {
		return editor->save_resource_with_error(p_current, p_path);
	}
	List<Ref<Resource>> cached;
	ResourceCache::get_cached_resources(&cached);
	HashSet<ObjectID> clean;
	Vector<Ref<Resource>> consumers;
	for (const Ref<Resource> &res : cached) {
		const String path = res->get_path();
		const String ext = path.get_slice("::", 0).get_extension().to_lower();
		if (!path.begins_with("res://") || (ext != "tres" && ext != "res") || res == p_previous || res == p_current ||
				Object::cast_to<Script>(res.ptr()) || Object::cast_to<PackedScene>(res.ptr())) {
			continue;
		}
		if (!res->is_edited()) {
			clean.insert(res->get_instance_id());
		}
		if (path.is_resource_file()) {
			consumers.push_back(res);
		}
	}
	if (p_save) {
		// Leave read-only containers for the copy-on-change pass below.
		const Error err = editor->save_resource_with_error(p_current, p_path, false, true);
		if (err != OK) {
			return err;
		}
	}
	auto replace = [&](const PropertyInfo &, Ref<Resource> &r_link, const Ref<Script> &) {
		if (r_link == p_previous) {
			r_link = p_current;
		}
		return true;
	};
	ResourceLinks links(replace);
	for (const Ref<Resource> &consumer : consumers) {
		if (!links.walk(consumer.ptr())) {
			links.history(true);
			return ERR_CANT_CREATE;
		}
	}
	// The editor's scene pass only follows the first level of a container.
	EditorData &data = EditorNode::get_editor_data();
	for (int i = 0; i < data.get_edited_scene_count(); i++) {
		Node *root = data.get_edited_scene_root(i);
		if (root && !links.walk(root)) {
			links.history(true);
			return ERR_CANT_CREATE;
		}
	}
	links.history(true);
	for (const Ref<Resource> &res : cached) {
		if (clean.has(res->get_instance_id())) {
			res->set_edited(false);
		}
	}
	Vector<ObjectID> expired;
	for (const KeyValue<ObjectID, String> &entry : displaced_resources) {
		if (!ObjectDB::get_instance(entry.key)) {
			expired.push_back(entry.key);
		}
	}
	for (ObjectID id : expired) {
		displaced_resources.erase(id);
	}
	displaced_resources.insert(p_previous->get_instance_id(), p_path);
	return OK;
}

bool RAHWriteTools::_repair_history_links(Object *p_target) {
	auto resolve = [&](const PropertyInfo &p_info, Ref<Resource> &r_link, const Ref<Script> &p_script) {
		const String *original = displaced_resources.getptr(r_link->get_instance_id());
		if (!original || !r_link->get_path().is_empty()) {
			return true;
		}
		String path;
		if (!Read::existing_path(*original, path).is_empty()) {
			return false;
		}
		r_link = ResourceLoader::load(path);
		return r_link.is_valid() && matches_hint(r_link, p_info, p_script);
	};
	if (!p_target || displaced_resources.is_empty()) {
		return true;
	}
	ResourceLinks links(resolve);
	links.history(false);
	const bool ok = links.walk(p_target);
	links.history(true);
	return ok;
}

Dictionary RAHWriteTools::_resource_create(const Dictionary &p_args) {
	String path;
	Dictionary failure = Read::path(p_args["path"], path);
	if (!failure.is_empty()) {
		return failure;
	}
	if (path.get_extension() != "tres" && path.get_extension() != "res") {
		return Read::error("bad_argument", "resource_create path must end in .tres or .res");
	}
	if (FileAccess::exists(path) && !bool(p_args.get("overwrite", false))) {
		return Read::error("conflict", "resource path already exists: " + path);
	}
	const Ref<Resource> previous = ResourceCache::get_ref(path);
	if (pending_owners.has(previous)) {
		return Read::error("unsaved", "replacing this resource would discard pending edits: " + path);
	}
	if (!DirAccess::dir_exists_absolute(path.get_base_dir())) {
		return Read::error("not_found", "resource parent directory does not exist");
	}
	Ref<Resource> resource;
	failure = _new_resource(p_args["class"], p_args.get("properties", Dictionary()), "", resource, 1);
	if (!failure.is_empty()) {
		return failure;
	}
	Ref<PackedScene> packed = resource;
	if (packed.is_valid()) {
		Node *root = memnew(Node);
		root->set_name("Node");
		const Error err = packed->pack(root);
		memdelete(root);
		if (err != OK) {
			return Read::error("save_failed", "could not initialize new PackedScene");
		}
	}
	if (RAHLive::in_live_call()) {
		return RAHLive::disk_write_blocked();
	}
	if (!_compatible_replacement(previous, resource)) {
		return Read::error("conflict", "replacement is incompatible with a loaded resource property: " + path);
	}
	if (_replace_external(previous, resource, path, true) != OK) {
		return Read::error("save_failed", "could not save new resource: " + path);
	}
	Dictionary result;
	result["path"] = path;
	result["uid"] = Read::uid(path);
	result["value"] = Read::encode(resource);
	return result;
}

Dictionary RAHWriteTools::_import_set_options(const Dictionary &p_args) {
	String path, sidecar;
	Dictionary failure = Read::existing_path(p_args["path"], path);
	if (failure.is_empty()) {
		failure = Read::existing_path(path + ".import", sidecar);
	}
	if (!failure.is_empty()) {
		return failure;
	}
	failure = Read::check_dependencies(path);
	if (!failure.is_empty()) {
		return failure;
	}
	Ref<ConfigFile> config;
	config.instantiate();
	if (config->load(sidecar, true) != OK) {
		return Read::error("load_failed", "could not load import settings: " + path);
	}
	const String current = config->get_value("remap", "importer", "");
	const String name = p_args.get("importer", current);
	Ref<ResourceImporter> importer = ResourceFormatImporter::get_singleton()->get_importer_by_name(name);
	List<String> extensions;
	if (importer.is_valid()) {
		importer->get_recognized_extensions(&extensions);
	}
	if (importer.is_null() || !extensions.find(path.get_extension().to_lower())) {
		return Read::error("bad_argument", "importer is unavailable or does not recognize this file: " + Read::safe_text(name));
	}
	List<ResourceImporter::ImportOption> options;
	importer->get_import_options(path, &options);
	HashMap<StringName, Variant> existing, values;
	if (config->has_section("params")) {
		for (const String &key : config->get_section_keys("params")) {
			existing[key] = config->get_value("params", key);
		}
		importer->handle_compatibility_options(existing);
	}
	List<PropertyInfo> properties;
	for (const ResourceImporter::ImportOption &option : options) {
		properties.push_back(option.option);
		values[option.option.name] = existing.has(option.option.name) ? existing[option.option.name] : option.default_value;
	}
	const Dictionary edits = p_args["options"];
	for (const KeyValue<Variant, Variant> &entry : edits) {
		const String key = entry.key;
		bool found = false;
		for (const PropertyInfo &info : properties) {
			if (info.name != StringName(key)) {
				continue;
			}
			found = true;
			Variant value = entry.value;
			failure = _decode_property(info, value, path);
			if (!failure.is_empty()) {
				return failure;
			}
			values[info.name] = value;
			break;
		}
		if (!found) {
			return Read::error("bad_argument", "unknown import option: " + Read::safe_text(key));
		}
	}
	// The Import dock lists only visible options (for the values being applied) and
	// does not let a person edit read-only ones.
	for (const KeyValue<Variant, Variant> &entry : edits) {
		const StringName key = String(entry.key);
		for (const PropertyInfo &info : properties) {
			if (info.name != key) {
				continue;
			}
			if (!(info.usage & PROPERTY_USAGE_EDITOR) || (info.usage & PROPERTY_USAGE_READ_ONLY) || !importer->get_option_visibility(path, key, values)) {
				return Read::error("bad_argument", "import option is hidden or read-only in the Import dock: " + Read::safe_text(entry.key));
			}
			break;
		}
	}
	List<String> cleanup;
	if (name != current && current != "keep" && current != "skip") {
		if (ResourceLoader::load(path).is_valid()) {
			cleanup.push_back(path);
		}
	}
	RAHInvariantChecker::LoadErrors errors;
	const Error err = cleanup.is_empty() ? ImportDock::get_singleton()->reimport_with_parameters(Vector<String>{ path }, importer, properties, values) : ImportDock::get_singleton()->reimport_with_cleanup(Vector<String>{ path }, importer, properties, values, cleanup);
	if (err != OK || !errors.get_errors().is_empty() || !ResourceLoader::is_import_valid(path)) {
		return Read::error("import_failed", "reimport failed for: " + path);
	}
	Dictionary result;
	result["path"] = path;
	result["importer"] = name;
	Dictionary encoded;
	for (const KeyValue<StringName, Variant> &entry : values) {
		encoded[entry.key] = entry.value;
	}
	result["options"] = Read::encode(encoded);
	return result;
}

void RAHWriteTools::_register_resource_tools(RAHRegistry *p_registry) {
	Dictionary props;
	props["scene"] = field("string", "Scene res:// path; requires node, excludes resource.");
	props["node"] = field("string", "Relative scene node path; root is '.'.");
	props["resource"] = field("string", "Resource res:// path; excludes scene/node.");
	props["sub_resource"] = field("string", "Optional built-in sub-resource id.");
	props["limit"] = field("integer", "Page size, default 100, 1-1000.", 100);
	props["offset"] = field("integer", "Non-negative page offset, default 0.");
	tool(p_registry, "property_list", "Inspect editor-visible properties, dynamic/script exports, revert values and ordered group markers. Reads live editor cache; project tool code may execute.", props, Array(), callable_mp(this, &RAHWriteTools::_property_list), true);
	props.clear();
	props["path"] = field("string", "Resource res:// path, or scene with sub_resource.");
	props["sub_resource"] = field("string", "Optional built-in sub-resource id.");
	props["property"] = field("string", "Existing writable property.");
	Dictionary value;
	value["additionalProperties"] = true;
	value["description"] = "JSON-native, {type,text}, {resource: path}, {new: class, properties?: map}, or null.";
	props["value"] = value;
	props["save"] = field("boolean", "Save through the editor, default true.", true);
	tool(p_registry, "resource_set_property", "Edit a resource through inspector undo and save its file or containing scene. Imported files require import_set_options.", props, Array{ "path", "property", "value" }, callable_mp(this, &RAHWriteTools::_resource_set_property));
	props.clear();
	props["path"] = field("string", "New .tres/.res res:// path in an existing directory.");
	props["class"] = field("string", "Concrete native, extension or global script Resource class.");
	Dictionary map = field("object", "Property names to values; unknown properties refused.");
	map["additionalProperties"] = true;
	props["properties"] = map;
	props["overwrite"] = field("boolean", "Permit replacing an existing resource, default false.");
	tool(p_registry, "resource_create", "Create and save a resource with the editor's New Resource constructors and save path, including a uid.", props, Array{ "path", "class" }, callable_mp(this, &RAHWriteTools::_resource_create));
	props.clear();
	props["path"] = field("string", "Existing imported source res:// path.");
	props["options"] = map;
	props["importer"] = field("string", "Optional Import As importer name; defaults to current importer.");
	tool(p_registry, "import_set_options", "Merge validated importer options and reimport synchronously through the Import dock operation, including add-on import plugins. No dialogs; changing importer performs stock resource cleanup.", props, Array{ "path", "options" }, callable_mp(this, &RAHWriteTools::_import_set_options));
}
