/**************************************************************************/
/*  rah_write_tools.cpp                                                   */
/**************************************************************************/
/*  Redot Application Harness (RAH). MIT License. See LICENSE.            */
/**************************************************************************/

#include "rah_write_tools.h"

#include "rah_glb.h"
#include "rah_invariant_checker.h"
#include "rah_node_tools.h"
#include "rah_live.h"
#include "rah_handoff_tools.h"
#include "rah_read_support.h"
#include "rah_registry.h"

#include "core/crypto/crypto_core.h"
#include "core/config/project_settings.h"
#include "core/io/config_file.h"
#include "core/io/dir_access.h"
#include "core/io/file_access.h"
#include "core/io/image.h"
#include "core/io/marshalls.h"
#include "editor/export/editor_export.h"
#include "core/io/resource_loader.h"
#include "core/io/resource_importer.h"
#include "core/object/class_db.h"
#include "core/object/undo_redo.h"
#include "core/object/script_language.h"
#include "editor/script/script_editor_plugin.h"
#include "editor/shader/text_shader_editor.h"
#include "editor/shader/visual_shader_editor_plugin.h"
#include "core/os/os.h"
#include "core/string/char_utils.h"
#include "core/variant/variant_parser.h"
#include "editor/editor_node.h"
#include "editor/editor_undo_redo_manager.h"
#include "editor/docks/inspector_dock.h"
#include "editor/inspector/editor_inspector.h"
#include "editor/file_system/editor_file_system.h"
#include "scene/2d/light_occluder_2d.h"
#include "scene/2d/tile_map_layer.h"
#include "scene/animation/animation_blend_space_1d.h"
#include "scene/animation/animation_blend_space_2d.h"
#include "scene/property_utils.h"
#include "scene/resources/2d/tile_set.h"
#include "scene/resources/audio_stream_wav.h"
#include "scene/resources/font.h"
#include "scene/resources/material.h"
#include "scene/resources/packed_scene.h"
#include "scene/resources/visual_shader.h"
#include "servers/rendering/shader_types.h"

#include <climits>
#include <cmath>

using Read = RAHReadSupport;

namespace {
Dictionary field(const String &p_type, const Variant &p_default, const String &p_description) {
	Dictionary field;
	field["type"] = p_type;
	field["default"] = p_default;
	field["description"] = p_description;
	return field;
}

void register_tool(RAHRegistry *p_registry, const String &p_name, const String &p_description, const Dictionary &p_properties, const Array &p_required, const Callable &p_handler, bool p_read_only = false, bool p_destructive = false) {
	Dictionary descriptor;
	descriptor["name"] = p_name;
	descriptor["description"] = p_description;
	Dictionary schema;
	schema["type"] = "object";
	schema["properties"] = p_properties;
	schema["required"] = p_required;
	descriptor["input_schema"] = schema;
	Dictionary annotations;
	annotations["readOnlyHint"] = p_read_only;
	annotations["destructiveHint"] = p_destructive;
	annotations["idempotentHint"] = p_read_only || p_name == "scene_open" || p_name == "scene_save";
	annotations["openWorldHint"] = false;
	descriptor["annotations"] = annotations;
	descriptor["contexts"] = RAHLive::contexts(p_name);
	p_registry->register_core_tool(descriptor, p_handler);
}

Dictionary io_error() {
	return Read::error("store_failed", "could not read or write the session transaction store");
}

Dictionary history(int p_id) {
	EditorUndoRedoManager *manager = EditorUndoRedoManager::get_singleton();
	UndoRedo *undo = manager->get_or_create_history(p_id).undo_redo;
	Array actions;
	for (int i = 0; i < undo->get_history_count(); i++) {
		actions.push_back(Read::safe_text(undo->get_action_name(i)));
	}
	Dictionary result;
	result["actions"] = actions;
	result["position"] = undo->get_current_action();
	result["unsaved"] = manager->is_history_unsaved(p_id);
	return result;
}

// A pending .res edit can follow a dock rename to its native binary
// extension. Packed scenes have their own tab and history checks.
bool is_external_resource_file(const String &p_path) {
	const String extension = p_path.get_extension().to_lower();
	return extension != "tscn" && extension != "scn" && RAHInvariantChecker::is_resource(p_path);
}

// Shared history can keep a deleted file alive. A later scene save scans
// edited subresources too, and would otherwise recreate the discarded file.
void clear_restored_edits(const Array &p_changes, const HashSet<String> &p_owners) {
	HashSet<String> discarded;
	for (const Dictionary &change : p_changes) {
		const String path = change["path"];
		if (change["after"].get_type() == Variant::NIL && is_external_resource_file(path)) {
			discarded.insert(path);
		}
	}
	for (const String &path : p_owners) {
		if (is_external_resource_file(path)) {
			discarded.insert(path);
		}
	}
	if (discarded.is_empty()) {
		return;
	}
	List<Ref<Resource>> cached;
	ResourceCache::get_cached_resources(&cached);
	for (const Ref<Resource> &res : cached) {
		if (res->is_edited() && discarded.has(res->get_path().get_slice("::", 0))) {
			res->set_edited(false);
		}
	}
}

// The saver omits defaults. REPLACE reuses the instance and cannot undo a
// pending Inspector edit when there is no assignment for it in the file.
void discard_resource_properties(Resource *p_resource) {
	List<PropertyInfo> properties;
	p_resource->get_property_list(&properties);
	ShaderMaterial *material = Object::cast_to<ShaderMaterial>(p_resource);
	for (const PropertyInfo &property : properties) {
		if (!(property.usage & PROPERTY_USAGE_STORAGE) || !(property.usage & PROPERTY_USAGE_EDITOR) ||
				(property.usage & PROPERTY_USAGE_READ_ONLY) || property.name == SNAME("script") || property.name == SNAME("resource_path")) {
			continue;
		}
		if (material && property.name.begins_with("shader_parameter/")) {
			// Uniforms have no ClassDB default. Clear the cached override
			// even when the shader property has already been reset.
			material->set_shader_parameter(property.name.trim_prefix("shader_parameter/"), Variant());
			continue;
		}
		bool valid = false;
		const Variant initial = PropertyUtils::get_property_default_value(p_resource, property.name, &valid);
		if (valid && p_resource->get(property.name) != initial) {
			p_resource->set(property.name, initial);
		}
	}
	if (material && !material->is_built_in()) {
		// A pending shader swap can hide earlier edits. copy_from also
		// assigns uniforms omitted by the saver, using the saved shader's
		// property list. REPLACE below restores registered subresources.
		material->reload_from_file();
	}
}

void prepare_source_owners(const HashSet<String> &p_paths, const HashSet<String> &p_discarded, const HashSet<String> &p_restored_scenes, List<Ref<Resource>> &r_notify) {
	if (p_paths.is_empty() && p_restored_scenes.is_empty()) {
		return;
	}
	// REPLACE keeps subresources registered at their original addresses.
	// Like Resource::copy_from, hide intermediate resets from observers:
	// an empty ArrayMesh would make its instances drop material overrides.
	List<Ref<Resource>> cached;
	ResourceCache::get_cached_resources(&cached);
	for (const Ref<Resource> &res : cached) {
		if (res->is_blocking_signals() || !p_paths.has(res->get_path().get_slice("::", 0))) {
			continue;
		}
		res->set_block_signals(true);
		if (res->is_built_in()) {
			r_notify.push_front(res);
		} else {
			r_notify.push_back(res);
		}
	}
	for (const Ref<Resource> &res : cached) {
		const String path = res->get_path().get_slice("::", 0);
		if (p_restored_scenes.has(path) && res->get_path() != path) {
			// The renderer rejects clearing a polygon through its setter.
			// Load a fresh instance even if the saved scene omitted the points.
			OccluderPolygon2D *polygon = Object::cast_to<OccluderPolygon2D>(res.ptr());
			if (polygon && !polygon->get_polygon().is_empty()) {
				res->set_path(String());
				continue;
			}
			// A second tab can keep an embedded resource alive across the
			// scene reload. A saved edit has already lost its edited flag.
			const bool blocked = res->is_blocking_signals();
			res->set_block_signals(true);
			discard_resource_properties(res.ptr());
			res->set_block_signals(blocked);
		} else if (p_paths.has(path) && p_discarded.has(path) && res->is_edited()) {
			discard_resource_properties(res.ptr());
		}
	}
}

void reload_source_owners(const HashSet<String> &p_paths, const List<Ref<Resource>> &p_notify) {
	HashSet<String> refreshed;
	for (const String &path : p_paths) {
		Ref<Resource> owner = ResourceCache::get_ref(path);
		if (owner.is_valid() && ResourceLoader::load(path, "", ResourceFormatLoader::CACHE_MODE_REPLACE) == owner) {
			refreshed.insert(path);
		}
	}
	clear_restored_edits(Array(), refreshed);
	for (const Ref<Resource> &res : p_notify) {
		res->set_block_signals(false);
		res->emit_changed();
		res->notify_property_list_changed();
	}
}

// IGNORE loads set the path string without registering it. set_path would
// otherwise see the same string and leave the old instance in the cache.
void register_restored_resource(const Ref<Resource> &p_resource, const String &p_path) {
	p_resource->set_path_cache(String());
	p_resource->set_path(p_path, true);
	p_resource->set_edited(false);
}

// A save can reuse an ID and clear the old child's path. When undo puts
// that child back, only the file's current graph can claim the ID.
void reattach_children(const Ref<Resource> &p_owner) {
	for (const KeyValue<String, Ref<Resource>> &entry : Read::embedded_resources(p_owner, true)) {
		if (entry.value->get_path().is_empty() && !Object::cast_to<Script>(entry.value.ptr())) {
			entry.value->set_path(entry.key, true);
		}
	}
}

// Resource::reload_from_file copies into the existing instance. That cannot
// change its class or remove indexed properties missing in the fresh copy.
Ref<Resource> reload_external(const Ref<Resource> &p_resource) {
	const String path = p_resource->get_path();
	TileSet *tiles = Object::cast_to<TileSet>(p_resource.ptr());
	VisualShader *shader = Object::cast_to<VisualShader>(p_resource.ptr());
	AnimationNodeBlendSpace1D *blend_1d = Object::cast_to<AnimationNodeBlendSpace1D>(p_resource.ptr());
	AnimationNodeBlendSpace2D *blend_2d = Object::cast_to<AnimationNodeBlendSpace2D>(p_resource.ptr());
	List<StringName> metadata;
	p_resource->get_meta_list(&metadata);
	if (!shader && !blend_1d && !blend_2d && !(tiles && tiles->get_patterns_count()) && metadata.is_empty() && ResourceLoader::get_resource_type(path) == p_resource->get_class()) {
		p_resource->reload_from_file();
		return Ref<Resource>();
	}
	// Load first. An unreadable file must not empty the live resource.
	Ref<Resource> fresh = ResourceLoader::load(path, "", ResourceFormatLoader::CACHE_MODE_IGNORE);
	if (fresh.is_null()) {
		return Ref<Resource>();
	}
	if (fresh->get_class() != p_resource->get_class()) {
		register_restored_resource(fresh, path);
		return fresh;
	}
	const bool blocked = p_resource->is_blocking_signals();
	p_resource->set_block_signals(true);
	for (const StringName &key : metadata) {
		if (!fresh->has_meta(key)) {
			p_resource->remove_meta(key);
		}
	}
	auto clear_points = [](auto *p_space) {
		while (p_space && p_space->get_blend_point_count()) {
			p_space->remove_blend_point(p_space->get_blend_point_count() - 1);
		}
	};
	clear_points(blend_1d);
	clear_points(blend_2d);
	if (tiles) {
		while (tiles->get_patterns_count()) {
			tiles->remove_pattern(tiles->get_patterns_count() - 1);
		}
	}
	if (shader) {
		for (int i = 0; i < VisualShader::TYPE_MAX; i++) {
			const VisualShader::Type type = VisualShader::Type(i);
			for (int id : shader->get_node_list(type)) {
				if (id != VisualShader::NODE_ID_OUTPUT) {
					shader->remove_node(type, id);
				}
			}
		}
		while (shader->get_varyings_count()) {
			const String name = shader->get_varying_by_index(0)->name;
			shader->remove_varying(name);
		}
	}
	p_resource->copy_from(fresh);
	p_resource->set_block_signals(blocked);
	if (!blocked) {
		p_resource->emit_changed();
	}
	return Ref<Resource>();
}

// A direct reload copies a fresh graph, including defaults omitted by the
// saver, but leaves its embedded resources unregistered. Repair the paths
// only after copying so a failed reload leaves the original graph intact.
void refresh_child_paths(const HashSet<String> &p_files) {
	if (p_files.is_empty()) {
		return;
	}
	HashSet<String> stale;
	List<Ref<Resource>> cached;
	ResourceCache::get_cached_resources(&cached);
	for (const Ref<Resource> &res : cached) {
		const String address = res->get_path();
		if (address.contains("::") && p_files.has(address.get_slice("::", 0)) && !Object::cast_to<Script>(res.ptr())) {
			stale.insert(address);
		}
	}
	for (const String &path : p_files) {
		const Ref<Resource> root = ResourceCache::get_ref(path);
		if (root.is_null()) {
			continue;
		}
		for (const KeyValue<String, Ref<Resource>> &entry : Read::embedded_resources(root)) {
			stale.erase(entry.key);
			if (!Object::cast_to<Script>(entry.value.ptr()) && ResourceCache::get_ref(entry.key) != entry.value) {
				register_restored_resource(entry.value, entry.key);
			}
		}
	}
	// A child retained only by history must not be adopted by a future
	// REUSE load, which would skip assigning the saved values.
	for (const String &address : stale) {
		Ref<Resource> old = ResourceCache::get_ref(address);
		if (old.is_valid()) {
			old->set_path(String());
			old->set_edited(false);
		}
	}
}

// The editor's filesystem scan only reloads a file if the owner is still
// cached. An outside edit can leave just its children held by history.
void drop_unloaded_children(const RAHTransactionStore &p_store, int p_previous_size) {
	const Array &log = p_store.get_log();
	if (log.size() == p_previous_size) {
		return;
	}
	HashSet<String> unloaded;
	const Dictionary entry = log.back();
	for (const Dictionary &change : Array(entry["changes"])) {
		const String path = change["path"];
		if (is_external_resource_file(path) && !ResourceCache::has(path)) {
			unloaded.insert(path);
		}
	}
	refresh_child_paths(unloaded);
}

void invalidate_restored_actions(const Array &p_changes, const HashSet<String> &p_discarded) {
	HashSet<String> restored = p_discarded;
	for (const Dictionary &change : p_changes) {
		const String path = change["path"];
		if (is_external_resource_file(path)) {
			restored.insert(path);
		}
	}
	if (restored.is_empty()) {
		return;
	}
	EditorUndoRedoManager *manager = EditorUndoRedoManager::get_singleton();
	const int id = EditorUndoRedoManager::GLOBAL_HISTORY;
	const auto &global = manager->get_or_create_history(id);
	for (const auto *stack : { &global.undo_stack, &global.redo_stack }) {
		for (const auto &action : *stack) {
			Resource *resource = Object::cast_to<Resource>(ObjectDB::get_instance(action.inspector_resource));
			if (resource && restored.has(resource->get_path().get_slice("::", 0))) {
				// The restored bytes no longer correspond to the old cursor. The
				// stack is shared, so retain pending work without its save point.
				if (manager->is_history_unsaved(id)) {
					manager->set_history_as_unsaved(id);
				} else {
					manager->clear_history(id, false);
				}
				return;
			}
		}
	}
}

void collect_editors(Node *p_node, HashMap<String, ScriptEditorBase *> &r_scripts, HashMap<String, ShaderEditor *> &r_shaders) {
	if (ScriptEditorBase *tab = Object::cast_to<ScriptEditorBase>(p_node)) {
		const Ref<Resource> resource = tab->get_edited_resource();
		if (resource.is_valid()) {
			r_scripts[resource->get_path()] = tab;
		}
	} else if (TextShaderEditor *tab = Object::cast_to<TextShaderEditor>(p_node)) {
		Ref<Resource> resource = tab->get_code_editor()->get_edited_shader();
		if (resource.is_null()) {
			resource = tab->get_code_editor()->get_edited_shader_include();
		}
		if (resource.is_valid()) {
			r_shaders[resource->get_path()] = tab;
		}
	} else if (VisualShaderEditor *tab = Object::cast_to<VisualShaderEditor>(p_node)) {
		if (tab->get_visual_shader().is_valid()) {
			r_shaders[tab->get_visual_shader()->get_path()] = tab;
		}
	}
	for (int i = 0; i < p_node->get_child_count(true); i++) {
		collect_editors(p_node->get_child(i, true), r_scripts, r_shaders);
	}
}

} // namespace

bool RAHWriteTools::_affected(const String &p_scene, const Array &p_changes) {
	Array pending{ p_scene };
	HashSet<String> seen;
	for (int i = 0; i < pending.size(); i++) {
		const String path = pending[i];
		if (seen.has(path)) {
			continue;
		}
		seen.insert(path);
		for (const Dictionary &change : p_changes) {
			if (change["path"] == Variant(path) || change["path"] == Variant(path + ".import")) {
				return true;
			}
		}
		String checked;
		if (Read::existing_path(path, checked).is_empty()) {
			pending.append_array(Read::dependencies(path));
		}
	}
	return false;
}

Dictionary RAHWriteTools::_ensure_store() {
	if (store_ready) {
		return Dictionary();
	}
	const String state = OS::get_singleton()->get_environment("RAH_STATE_DIR");
	if (state.is_empty() || store.open(state.path_join("transactions")) != OK) {
		return io_error();
	}
	store_ready = true;
	return Dictionary();
}

// A moved file keeps its baseline: carry the errors recorded under the old path to the new one, and
// follow every renamed path inside the recorded messages.
void RAHWriteTools::_rekey_baselines(const Dictionary &p_renames) {
	Vector<String> olds;
	for (const Variant &key : p_renames.keys()) {
		olds.push_back(key);
		// An overwrite replaces the destination's baseline even when the
		// incoming file had none. Keep sources until all moves are mapped.
		const String destination = p_renames[key];
		if (!p_renames.has(destination)) {
			invariant_baseline.erase(destination);
			ownership_baseline.erase(destination);
		}
	}
	struct Longest {
		bool operator()(const String &p_a, const String &p_b) const { return p_a.length() > p_b.length(); }
	};
	olds.sort_custom<Longest>();
	Dictionary rekeyed;
	for (const Variant &key : invariant_baseline.keys()) {
		Array errors;
		for (const Variant &error : Array(invariant_baseline[key])) {
			String text = error;
			for (const String &old : olds) {
				text = text.replace(old, String(p_renames[old]));
			}
			errors.push_back(text);
		}
		const String path = key;
		rekeyed[p_renames.has(path) ? String(p_renames[path]) : path] = errors;
	}
	invariant_baseline = rekeyed;
	Dictionary scenes;
	for (const Variant &key : ownership_baseline.keys()) {
		const String path = key;
		scenes[p_renames.has(path) ? String(p_renames[path]) : path] = ownership_baseline[key];
	}
	ownership_baseline = scenes;
}

Error RAHWriteTools::_capture_invariant_baseline() {
	invariant_baseline.clear();
	ownership_baseline.clear();
	// Capture before handlers run, while dependencies still have their before-state.
	// Load each recorded blob from a temporary copy with its original resource identity.
	const String folder = OS::get_singleton()->get_temp_path().path_join("rah-before-invariants");
	if (DirAccess::make_dir_recursive_absolute(folder) != OK) {
		return ERR_CANT_CREATE;
	}
	for (const String &path : before.keys()) {
		if (!RAHInvariantChecker::is_resource_file(path) && path != "res://project.godot") {
			continue;
		}
		const String temp = folder.path_join(path.get_file());
		Ref<FileAccess> file = FileAccess::open(temp, FileAccess::WRITE);
		if (file.is_null() || !file->store_buffer(store.blob(before[path]))) {
			return ERR_CANT_CREATE;
		}
		file->close();
		Dictionary copies;
		copies[path] = temp;
		const Dictionary report = RAHInvariantChecker::check(Array{ path }, copies);
		invariant_baseline[path] = Dictionary(Array(report["files"])[0])["errors"];
		DirAccess::remove_absolute(temp);
	}
	if (EditorNode::get_singleton()) {
		EditorData &data = EditorNode::get_editor_data();
		for (int i = 0; i < data.get_edited_scene_count(); i++) {
			ownership_baseline[data.get_scene_path(i)] = RAHInvariantChecker::ownership(data.get_edited_scene_root(i));
		}
	}
	return OK;
}

Array RAHWriteTools::_new_ownership(const String &p_path, Node *p_root) const {
	Array errors;
	const Array old = writing ? Array(ownership_baseline.get(p_path, Array())) : Array();
	for (const Variant &error : RAHInvariantChecker::ownership(p_root)) {
		if (!old.has(error)) {
			errors.push_back(error);
		}
	}
	return errors;
}

Dictionary RAHWriteTools::begin(const String &p_tool) {
	EditorFileSystem *fs = EditorFileSystem::get_singleton();
	if (writing || !EditorNode::get_singleton() || !fs || fs->is_scanning() || fs->is_importing() || fs->doing_first_scan()) {
		return Read::error("busy", "write requires an idle editor filesystem");
	}
	Dictionary failure = _ensure_store();
	if (!failure.is_empty()) {
		return failure;
	}
	const int prior_entries = store.get_log().size();
	if (store.begin(p_tool, before) != OK) {
		return io_error();
	}
	drop_unloaded_children(store, prior_entries);
	writing = true;
	if (p_tool == "transaction_revert") {
		invariant_baseline.clear();
		ownership_baseline.clear();
	} else if (_capture_invariant_baseline() != OK) {
		writing = false;
		return io_error();
	}
	tabs_before = _open_tabs();
	pending_save = SceneSaveState();
	if (!pending_owners.is_empty() && !EditorUndoRedoManager::get_singleton()->is_history_unsaved(EditorUndoRedoManager::GLOBAL_HISTORY)) {
		pending_owners.clear();
	}
	move_hints.clear();
	reverts.clear();
	source_reload = SourceReload();
	return Dictionary();
}

Vector<RAHWriteTools::SceneTab> RAHWriteTools::_open_tabs() {
	Vector<SceneTab> tabs;
	if (!EditorNode::get_singleton()) {
		return tabs;
	}
	EditorData &data = EditorNode::get_editor_data();
	for (int i = 0; i < data.get_edited_scene_count(); i++) {
		SceneTab tab;
		tab.history_id = data.get_scene_history_id(i);
		tab.path = data.get_scene_path(i);
		tab.unsaved = EditorUndoRedoManager::get_singleton()->is_history_unsaved(tab.history_id);
		tabs.push_back(tab);
	}
	return tabs;
}

// Which open tab is the one recorded when the call began? The history id follows a tab through a move. The
// editor saves and reloads the open scenes that depend on moved files, and a reloaded scene is a new tab with a
// new id; it is found again by the path it had, or by the path the move gave it, unless that tab is another one
// that was recorded.
int RAHWriteTools::_find_tab(const SceneTab &p_recorded, const Vector<SceneTab> &p_recorded_all, const Vector<SceneTab> &p_open, const Dictionary &p_moves) {
	for (int i = 0; i < p_open.size(); i++) {
		if (p_open[i].history_id == p_recorded.history_id) {
			return i;
		}
	}
	if (p_recorded.path.is_empty()) {
		return -1;
	}
	const String moved = p_moves.get(p_recorded.path, "");
	for (int i = 0; i < p_open.size(); i++) {
		bool other = false;
		for (const SceneTab &tab : p_recorded_all) {
			other = other || tab.history_id == p_open[i].history_id;
		}
		if (!other && (p_open[i].path == p_recorded.path || (!moved.is_empty() && p_open[i].path == moved))) {
			return i;
		}
	}
	return -1;
}

// A file operation can move an open scene and then fail. Rollback puts the files back, so each tab that
// was open when the call began returns to the path it had (the dock changed the scene root's path, and
// EditorData's tab path may still be the old one), whether or not it has unsaved edits.
void RAHWriteTools::_restore_tab_paths(const Vector<SceneTab> &p_recorded, const Dictionary &p_moves) {
	const Vector<SceneTab> open = _open_tabs();
	if (open.is_empty()) {
		return;
	}
	EditorData &data = EditorNode::get_editor_data();
	for (const SceneTab &tab : p_recorded) {
		const int index = tab.path.is_empty() ? -1 : _find_tab(tab, p_recorded, open, p_moves);
		if (index >= 0 && open[index].path != tab.path) {
			data.set_scene_path(index, tab.path);
		}
	}
}

void RAHWriteTools::forget_paths(const Vector<String> &p_paths, const Vector<String> &p_folders) {
	for (const String &path : p_paths) {
		for (const String &name : { path, path + ".import", path + ".uid" }) {
			store.forget(name);
		}
	}
	for (const String &folder : p_folders) {
		store.forget_under(folder.ends_with("/") ? folder : folder + "/");
	}
}

bool RAHWriteTools::take_injection(const String &p_point) {
	if (!injected.has(p_point)) {
		return false;
	}
	injected.erase(p_point);
	return true;
}

Error RAHWriteTools::_settle(const Array &p_changes, bool p_restore_imports, const Dictionary &p_moved, bool p_dock_updated, const String &p_new_asset, bool p_dock_copy) {
	EditorFileSystem *fs = EditorFileSystem::get_singleton();
	if (!fs || p_changes.is_empty()) {
		return OK;
	}
	if (p_dock_copy) {
		// A scan's progress dialog can run the next editor frame. Finish the dock's
		// queued additions first so the frame cannot process those same actions again.
		fs->flush_queued_refresh();
	}
	Vector<String> imports;
	bool full_scan = false;
	// Moves and deletions start their own scan. A moved script's UID has already been
	// re-pointed by the dock and must not be removed again with the old path.
	const bool dock_scan = p_dock_updated;
	for (const Dictionary &change : p_changes) {
		const String path = change["path"];
		full_scan = full_scan || !fs->get_filesystem_path(path.get_base_dir());
		// A direct update would index the root settings file as a resource until the next directory
		// rescan. An all-resources export would then include it alongside project.binary.
		if (!dock_scan && path != "res://project.godot") {
			// A copy within one directory timestamp tick can escape the dock scan.
			// Register only missed files, never their generated sidecars.
			const bool copied = p_dock_copy && change["before"].get_type() == Variant::NIL;
			if (!copied || (!path.ends_with(".import") && !path.ends_with(".uid") && !fs->find_file(path, nullptr))) {
				fs->update_file(path);
			}
		}
		if (path == p_new_asset && path.get_extension().to_lower() == "glb") {
			// Set this before the first scan. The default extracts textures into the project.
			HashMap<StringName, Variant> options;
			options["gltf/embedded_image_handling"] = 3; // HANDLE_BINARY_EMBED_AS_UNCOMPRESSED
			fs->reimport_file_with_custom_parameters(path, "scene", options);
			continue;
		}
		const String source = p_restore_imports && path.ends_with(".import") ? path.trim_suffix(".import") : path;
		// A moved asset keeps its valid .import; the dock does not reimport it, so neither does a file tool.
		if (change["after"].get_type() != Variant::NIL && !p_moved.has(source) && FileAccess::exists(source) && ResourceFormatImporter::get_singleton()->get_importer_by_file(source).is_valid() && !imports.has(source)) {
			imports.push_back(source);
		}
	}
	if (dock_scan) {
		// Wait for it below.
	} else if (full_scan) {
		fs->scan();
	} else {
		fs->scan_changes();
	}
	const uint64_t deadline = OS::get_singleton()->get_ticks_msec() + 30000;
	while (true) {
		if (OS::get_singleton()->get_ticks_msec() >= deadline) {
			return ERR_TIMEOUT;
		}
		if (fs->is_scanning() || fs->is_importing()) {
			// Complete only filesystem work, not another tool dispatch.
			fs->notification(Node::NOTIFICATION_PROCESS);
			OS::get_singleton()->delay_usec(1000);
		} else if (!imports.is_empty()) {
			// update_file() refreshes mtimes, so scan_changes() can miss a new
			// import or same-tick edit. Explicitly import the changed sources.
			fs->reimport_files(imports);
			imports.clear();
		} else {
			break;
		}
	}
	return OK;
}

// Scenes to reload, and the scenes that must stay as they are. A tab that had unsaved edits when the call began
// is kept by its identity, not its path: the call may have moved it, so the path it has now is not the one it was
// recorded under, and the path it had is affected whenever the files at it were restored.
Array RAHWriteTools::_reload_targets(const Vector<SceneTab> &p_open, const Array &p_changes, const Vector<SceneTab> &p_recorded, const Dictionary &p_moves, Array &r_stale) {
	// The open tabs that had unsaved edits when the call began.
	Vector<const SceneTab *> kept_by_tab;
	kept_by_tab.resize(p_open.size());
	for (int i = 0; i < p_open.size(); i++) {
		kept_by_tab.write[i] = nullptr;
	}
	for (const SceneTab &recorded : p_recorded) {
		const int index = recorded.unsaved ? _find_tab(recorded, p_recorded, p_open, p_moves) : -1;
		if (index >= 0) {
			kept_by_tab.write[index] = &recorded;
		}
	}
	Array reload;
	for (int i = 0; i < p_open.size(); i++) {
		const SceneTab &tab = p_open[i];
		const SceneTab *kept = kept_by_tab[i];
		const bool affected = (!tab.path.is_empty() && _affected(tab.path, p_changes)) || (kept && !kept->path.is_empty() && _affected(kept->path, p_changes));
		if (!affected) {
			continue;
		}
		if (kept) {
			r_stale.push_back(tab.path);
		} else if (!tab.path.is_empty()) {
			reload.push_back(tab.path);
		}
	}
	return reload;
}

Dictionary RAHWriteTools::_reload(const Array &p_changes, const SourceReload &p_sources, const Vector<SceneTab> &p_recorded, const Dictionary &p_moves, bool p_discard) {
	Array stale;
	Array stale_scripts;
	Dictionary result;
	result["stale_scenes"] = stale;
	result["stale_scripts"] = stale_scripts;
	EditorNode *editor = EditorNode::get_singleton();
	if (p_changes.is_empty() || !editor) {
		return result;
	}
	EditorData &data = EditorNode::get_editor_data();
	Array scenes = _reload_targets(_open_tabs(), p_changes, p_recorded, p_moves, stale);
	// A discarded live attachment does not change its owner's file. Do not
	// propagate it to other open scenes that depend on the saved copy.
	Array refresh = p_sources.owners.is_empty() ? p_changes : p_changes.duplicate();
	for (const String &path : p_sources.owners) {
		if (!p_discard && p_sources.discarded.has(path)) {
			continue; // Rollback keeps the edits that preceded the failed call.
		}
		if (is_external_resource_file(path)) {
			Dictionary consumer;
			consumer["path"] = path;
			refresh.push_back(consumer);
		} else if (!scenes.has(path)) {
			scenes.push_back(path);
		}
	}
	// Clean consumers still match their save point. Only invalidate actions
	// for files actually restored or edits explicitly discarded.
	invalidate_restored_actions(p_changes, p_discard ? p_sources.discarded : HashSet<String>());
	HashMap<String, ScriptEditorBase *> script_tabs;
	HashMap<String, ShaderEditor *> shader_tabs;
	collect_editors(editor, script_tabs, shader_tabs);
	HashSet<String> preserve;
	for (const KeyValue<String, ScriptEditorBase *> &tab : script_tabs) {
		if (tab.value->is_unsaved()) {
			preserve.insert(tab.key.get_slice("::", 0));
		}
	}
	for (const KeyValue<String, ShaderEditor *> &tab : shader_tabs) {
		VisualShaderEditor *visual = Object::cast_to<VisualShaderEditor>(tab.value);
		// Stock's visual-shader is_unsaved() is a stub; its resource tracks edits.
		if (tab.value->is_unsaved() || (visual && visual->get_visual_shader()->is_edited())) {
			preserve.insert(tab.key.get_slice("::", 0));
		}
	}
	HashSet<String> scripts;
	HashSet<String> restored_scenes;
	HashSet<String> restored_files;
	HashSet<String> owners;
	Vector<String> resources;
	for (const Dictionary &change : refresh) {
		const String changed_path = change["path"];
		const String path = changed_path.trim_suffix(".import");
		if (preserve.has(path)) {
			stale_scripts.push_back(path);
			continue;
		}
		String checked;
		if (!Read::existing_path(path, checked).is_empty() || !Read::check_dependencies(path).is_empty()) {
			continue;
		}
		if (scenes.has(path)) {
			restored_scenes.insert(path);
		}
		Ref<Resource> cached = ResourceCache::get_ref(path);
		if (path.get_extension().to_lower() == "gd" || Object::cast_to<Script>(cached.ptr())) {
			scripts.insert(path);
			continue;
		}
		if (cached.is_valid() && !cached->editor_can_reload_from_file()) {
			continue;
		}
		if (!p_sources.owners.has(path) && is_external_resource_file(path) && RAHInvariantChecker::is_resource_file(path)) {
			restored_files.insert(path);
		}
		if (cached.is_null()) {
			continue;
		}
		if (p_sources.owners.has(path)) {
			owners.insert(path);
		} else if (restored_files.has(path) && ResourceLoader::get_resource_type(path) != cached->get_class()) {
			// A restored material may otherwise resolve its texture against the
			// displaced class and silently clear the link in its setter.
			resources.insert(0, path);
		} else {
			resources.push_back(path);
		}
	}
	for (const String &path : p_sources.script_order(scripts, preserve, stale_scripts)) {
		Ref<Script> cached_script = ResourceCache::get_ref(path);
		if (cached_script.is_null()) {
			continue;
		}
		if (scripts.has(path)) {
			// Same path as ScriptEditor::_reload_scripts, without its mtime shortcut.
			Ref<Script> fresh = ResourceLoader::load(path, cached_script->get_class(), ResourceFormatLoader::CACHE_MODE_IGNORE);
			if (fresh.is_null()) {
				stale_scripts.push_back(path);
				continue;
			}
			// The GDScript loader can already have recompiled the cached script in place.
			if (fresh != cached_script) {
				cached_script->set_source_code(fresh->get_source_code());
				cached_script->reload(true);
			}
			ScriptEditorBase **tab = script_tabs.getptr(path);
			if (tab) {
				(*tab)->edited_file_data.last_modified_time = FileAccess::get_modified_time(path);
				(*tab)->reload_text();
			}
			if (!cached_script->is_valid() && !cached_script->is_trait()) {
				stale_scripts.push_back(path);
				continue;
			}
		} else if (cached_script->reload(true) != OK) {
			// Only the edited file was validated. Its new interface can
			// invalidate a dependent script even when the save succeeded.
			const String owner = path.get_slice("::", 0);
			if (!stale_scripts.has(owner)) {
				stale_scripts.push_back(owner);
			}
			continue;
		}
		prepare_attachment(cached_script);
		if (ScriptEditor::get_singleton()) {
			ScriptEditor::get_singleton()->update_docs_from_script(cached_script);
		}
	}
	if (p_discard) {
		for (const String &path : p_sources.discarded) {
			if (scenes.has(path) && !preserve.has(path)) {
				restored_scenes.insert(path);
			}
		}
	}
	// Clear discarded uniforms while the old shader still lists them.
	List<Ref<Resource>> notify;
	prepare_source_owners(owners, p_sources.discarded, restored_scenes, notify);
	for (const String &path : resources) {
		Ref<Resource> cached = ResourceCache::get_ref(path);
		if (cached.is_valid() && cached->editor_can_reload_from_file()) {
			// Reload copies properties through setters. Don't turn a clean file
			// into a pending edit while another resource owns the dirty history.
			const bool clean = !cached->is_edited() && is_external_resource_file(path);
			if (restored_files.has(path)) {
				Ref<Resource> replacement = reload_external(cached);
				if (replacement.is_valid()) {
					_replace_external(cached, replacement, path, false);
				}
			} else {
				cached->reload_from_file();
			}
			if (clean) {
				cached->set_edited(false);
			}
			ShaderEditor **tab = shader_tabs.getptr(path);
			if (tab) {
				if (TextShaderEditor *text = Object::cast_to<TextShaderEditor>(*tab)) {
					text->get_code_editor()->reload_text();
				}
			}
		}
	}
	refresh_child_paths(restored_files);
	reload_source_owners(owners, notify);
	for (const String &path : scenes) {
		// Built-in buffers belong to their scene; reloading it also replaces them.
		if (preserve.has(path)) {
			stale.push_back(path);
			if (!stale_scripts.has(path)) {
				stale_scripts.push_back(path);
			}
			continue;
		}
		String checked;
		if (Read::existing_path(path, checked).is_empty()) {
			// Applying edits here would copy pending text from every open
			// buffer into the cache, even after undo restored the saved text.
			editor->reload_scene(path, preserve.is_empty());
		} else {
			const int index = data.get_edited_scene_from_path(path);
			if (index >= 0) {
				// Unsaved edits are never closed away without the caller's say-so (discard).
				if (!p_discard && EditorUndoRedoManager::get_singleton()->is_history_unsaved(data.get_scene_history_id(index))) {
					stale.push_back(path);
					continue;
				}
				editor->close_scene_at(index);
			}
		}
	}
	return result;
}

Dictionary RAHWriteTools::_rollback(const Array &p_changes, const Dictionary &p_failure) {
	// Restoring project.godot alone would let a later save resurrect a rejected batch.
	for (const KeyValue<Variant, Variant> &entry : settings_before) {
		ProjectSettings::get_singleton()->set_setting(entry.key, entry.value);
	}
	Dictionary failure = p_failure.duplicate(true);
	Dictionary details = failure.get("details", Dictionary());
	// The caller's change list comes from a scan that may have trusted a cached stamp (a file replaced by
	// one of the same size and time looks unchanged). What gets restored comes from a full uncached scan
	// of the bytes; the caller's list is kept for the paths it names.
	Array changes = p_changes;
	Dictionary current;
	if (store.scan(current, true) == OK) {
		changes = RAHTransactionStore::diff(before, current);
		for (const Dictionary &change : p_changes) {
			bool known = false;
			for (const Dictionary &other : changes) {
				known = known || other["path"] == change["path"];
			}
			if (!known) {
				changes.push_back(change);
			}
		}
	}
	Error restored = _restore(changes);
	Dictionary after;
	bool verified = false;
	if (restored == OK) {
		if (injected.has("disturb_restore")) {
			// Test-only: leave the first path wrong once, as a transient failure could, so the check below fails.
			injected.erase("disturb_restore");
			for (const Dictionary &change : changes) {
				const String path = change["path"];
				if (change["before"].get_type() != Variant::NIL) {
					Ref<FileAccess> file = FileAccess::open(path, FileAccess::WRITE);
					if (file.is_valid()) {
						file->store_string("disturbed after restore");
						file->close();
						store.forget(path);
						break;
					}
				}
			}
		}
		verified = store.scan(after, true) == OK && after == before;
		if (!verified && store.scan(current, true) == OK) {
			// One more pass with the difference the check found, before giving up on the files.
			const Array remaining = RAHTransactionStore::diff(before, current);
			restored = _restore(remaining);
			details["restore_passes"] = 2;
			for (const Dictionary &change : remaining) {
				bool known = false;
				for (const Dictionary &other : changes) {
					known = known || other["path"] == change["path"];
				}
				if (!known) {
					changes.push_back(change);
				}
			}
			verified = restored == OK && store.scan(after, true) == OK && after == before;
		}
	}
	// Even a successful editor save can be rejected by the transaction checks.
	pending_save.restore(this);
	if (restored == OK) {
		// Tabs that were open come back to the paths they had before any file was reloaded; a scene with unsaved
		// edits is never closed or reloaded, whatever happened to its file.
		_restore_tab_paths(tabs_before, move_hints);
		// Restore every file, but don't reload a pending edit from the old bytes.
		// A sibling file can have been written successfully before the failure.
		Array reload;
		for (const Dictionary &change : changes) {
			const String path = change["path"];
			if (pending_save.files.has(path)) {
				// A later scan must not mistake the restored timestamp for an outside edit.
				EditorFileSystem::get_singleton()->update_file(path);
			} else {
				reload.push_back(change);
			}
		}
		details.merge(_reload(reload, source_reload, tabs_before, move_hints), true);
		Array paths;
		for (const Dictionary &change : changes) {
			const String path = change["path"];
			if (change["before"].get_type() != Variant::NIL && (RAHInvariantChecker::is_resource_file(path) || path == "res://project.godot")) {
				paths.push_back(path);
			}
		}
		details["invariant_warnings"] = RAHInvariantChecker::check(paths);
	}
	for (const Dictionary &change : changes) {
		if (change["path"] == Variant("res://project.godot")) {
			details["restart_recommended"] = true;
		}
	}
	// Keep pending.json on any failed recovery, so a replacement can journal it.
	if (restored != OK || !verified || store.complete(before) != OK) {
		store_ready = false;
		return Read::error("rollback_failed", "could not restore all files after a rejected write", details);
	}
	failure["details"] = details;
	return failure;
}

// Restores the bytes of a change list; a changed .import is settled so the editor reimports the restored source.
Error RAHWriteTools::_restore(const Array &p_changes) {
	Error restored = store.restore(p_changes);
	if (restored == OK) {
		for (const Dictionary &change : p_changes) {
			if (String(change["path"]).ends_with(".import")) {
				restored = _settle(p_changes, true);
				break;
			}
		}
	}
	return restored;
}

// The dock copies the import settings with a new UID. Reimport then replaces
// the old source and destination paths. ReplaceFileW sometimes leaves that
// intermediate file beside the final sidecar even after a successful save.
Error RAHWriteTools::_remove_copy_backup(const String &p_sidecar, const Dictionary &p_copied, Dictionary &r_after) {
	if (before.has(p_sidecar) || !p_copied.has(p_sidecar)) {
		return OK;
	}
	const String prefix = p_sidecar + "~RF";
	String backup;
	for (const KeyValue<Variant, Variant> &file : r_after) {
		const String path = file.key;
		if (path.length() != prefix.length() + 12 || !path.begins_with(prefix) || !path.ends_with(".TMP") || before.has(path) || p_copied.has(path)) {
			continue;
		}
		bool hex = true;
		for (int i = 0; i < 8; i++) {
			hex = hex && is_hex_digit(path[prefix.length() + i]);
		}
		if (!hex) {
			continue;
		}
		if (!backup.is_empty() || !r_after.has(p_sidecar) || file.value != p_copied[p_sidecar] || file.value == r_after[p_sidecar]) {
			return ERR_INVALID_DATA;
		}
		backup = path;
	}
	if (backup.is_empty()) {
		return OK;
	}
	Ref<ConfigFile> import_settings;
	import_settings.instantiate();
	if (import_settings->load(p_sidecar) != OK || import_settings->get_value("deps", "source_file", "") != Variant(p_sidecar.trim_suffix(".import"))) {
		return ERR_INVALID_DATA;
	}
	// Never trust a filename alone. Recheck the bytes before each attempt and
	// require an uncached scan to prove that only the known backup disappeared.
	for (int i = 0; i < 10 && FileAccess::exists(backup); i++) {
		String path;
		if (!Read::existing_path(backup, path).is_empty() || FileAccess::get_sha256(path) != String(p_copied[p_sidecar])) {
			return ERR_BUSY;
		}
		if (DirAccess::remove_absolute(path) == OK) {
			break;
		}
		OS::get_singleton()->delay_usec(20000);
	}
	store.forget(backup);
	Dictionary verified;
	if (store.scan(verified, true) != OK || verified.has(backup)) {
		return ERR_BUSY;
	}
	r_after.erase(backup);
	return verified == r_after ? OK : ERR_BUSY;
}

Variant RAHWriteTools::finish(const String &p_tool, const Dictionary &p_arguments, const Variant &p_raw_result) {
	struct WriteScope {
		bool &writing;
		Dictionary &previous;
		~WriteScope() { previous.clear(); writing = false; }
	} scope{ writing, settings_before };
	// File tools hand the pipeline two private hints: the renames to carry baselines across, and
	// whether files that depended on deleted ones are allowed to be left broken. Neither is returned.
	Variant p_result = p_raw_result;
	Dictionary baseline_renames;
	Dictionary moved;
	bool dock_updated = false;
	bool accept_breakage = false;
	if (p_raw_result.get_type() == Variant::DICTIONARY && !RAHRegistry::is_error(p_raw_result)) {
		Dictionary stripped = Dictionary(p_raw_result).duplicate();
		if (stripped.has("_baseline_renames")) {
			baseline_renames = stripped["_baseline_renames"];
			stripped.erase("_baseline_renames");
			for (const Variant &key : baseline_renames.keys()) {
				moved[baseline_renames[key]] = true;
			}
		}
		if (stripped.has("_filesystem_updated")) {
			dock_updated = stripped["_filesystem_updated"];
			stripped.erase("_filesystem_updated");
		}
		if (stripped.has("_accept_dependent_breakage")) {
			accept_breakage = stripped["_accept_dependent_breakage"];
			stripped.erase("_accept_dependent_breakage");
		}
		p_result = stripped;
	} else if (RAHRegistry::is_error(p_raw_result)) {
		// A failed file operation can still have moved some of its items: it hands over the partial map in its
		// details, so every source and destination is rehashed even though the call is being rolled back.
		Dictionary error = Dictionary(p_raw_result).duplicate();
		Dictionary details = Dictionary(error.get("details", Dictionary())).duplicate();
		if (details.has("_baseline_renames")) {
			baseline_renames = details["_baseline_renames"];
			details.erase("_baseline_renames");
			error["details"] = details;
			p_result = error;
		}
	}
	move_hints = baseline_renames;
	for (const Variant &key : baseline_renames.keys()) {
		// Moved files keep their time stamps; one moved over a file of the same size and time must still be hashed.
		const String source = key;
		const String destination = baseline_renames[key];
		for (const String &path : { source, source + ".import", source + ".uid", destination, destination + ".import", destination + ".uid" }) {
			store.forget(path);
		}
	}
	Dictionary after;
	if (store.scan(after) != OK) {
		return _rollback(RAHTransactionStore::diff(before, after), io_error());
	}
	Array changes = RAHTransactionStore::diff(before, after);
	String asset;
	// Drain the dock's queued additions even on a partial copy, before rollback deletes the source.
	const bool dock_copy = p_tool == "file_duplicate" && !changes.is_empty();
	if (!RAHRegistry::is_error(p_result) || dock_copy) {
		if (p_tool == "asset_import" || (p_tool == "asset_import_chunk" && bool(Dictionary(p_result).get("complete", false)))) {
			asset = Dictionary(p_result)["path"];
		}
		const Error settled = _settle(changes, p_tool == "transaction_revert", moved, dock_updated, asset, dock_copy);
		if (settled != OK) {
			return _rollback(changes, Read::error("busy", "filesystem scan/import did not finish within 30 seconds"));
		}
		Dictionary copied;
		String sidecar;
#ifdef WINDOWS_ENABLED
		if (p_tool == "file_duplicate" && Dictionary(p_result).get("type", "") == Variant("file")) {
			sidecar = String(Dictionary(p_result)["to"]) + ".import";
			if (after.has(sidecar)) {
				copied = after;
				after = Dictionary();
			}
		}
#endif
		if (store.scan(after) != OK) {
			return _rollback(RAHTransactionStore::diff(before, after), io_error());
		}
		if (!copied.is_empty() && _remove_copy_backup(sidecar, copied, after) != OK) {
			return _rollback(RAHTransactionStore::diff(before, after), Read::error("busy", "could not verify the copied import sidecar after reimport"));
		}
		changes = RAHTransactionStore::diff(before, after);
	}
	if (RAHRegistry::is_error(p_result)) {
		return _rollback(changes, p_result);
	}
	if (!asset.is_empty()) {
		if (!FileAccess::exists(asset + ".import") || !ResourceLoader::is_import_valid(asset) ||
				ResourceLoader::load(asset, "", ResourceFormatLoader::CACHE_MODE_IGNORE).is_null()) {
			return _rollback(changes, Read::error("import_failed", "the editor could not import and load the asset"));
		}
	}
	if (p_tool != "transaction_revert" && take_injection("after_handler")) {
		// Test-only: a rejection after the handler's side effects, as the invariant checker would raise.
		return _rollback(changes, Read::error("invariant_failed", "write rejected; failure injected by the test tools", Dictionary()));
	}
	if (!baseline_renames.is_empty()) {
		_rekey_baselines(baseline_renames);
	}
	Array paths;
	for (const Dictionary &change : changes) {
		const String path = change["path"];
		if (change["after"].get_type() != Variant::NIL && (RAHInvariantChecker::is_resource_file(path, invariant_baseline.has(path)) || path == "res://project.godot")) {
			paths.push_back(path);
		}
		// New or changed import metadata belongs to its resource: check the file it describes as well.
		if (change["after"].get_type() != Variant::NIL && path.ends_with(".import")) {
			const String owner = path.trim_suffix(".import");
			if (RAHInvariantChecker::is_resource_file(owner) && FileAccess::exists(owner) && !paths.has(owner)) {
				paths.push_back(owner);
			}
		}
	}
	bool capped = false;
	const Array dependents = RAHInvariantChecker::dependents(after, changes, capped);
	// Files left broken on purpose (a forced delete) are listed, not loaded: loading them only logs errors.
	if (!accept_breakage) {
		paths.append_array(dependents);
	}
	Dictionary report = RAHInvariantChecker::check(paths);
	const Dictionary invariant_warnings = report.duplicate(true);
	if (p_tool != "transaction_revert") {
		report = RAHInvariantChecker::new_violations(report, invariant_baseline);
	}
	report["dependents_checked"] = accept_breakage ? Array() : dependents;
	if (accept_breakage) {
		report["dependents_unchecked"] = dependents;
	}
	report["dependents_capped"] = capped;
	Array live_errors;
	if (p_tool != "transaction_revert" && EditorNode::get_singleton()) {
		EditorData &data = EditorNode::get_editor_data();
		for (int i = 0; i < data.get_edited_scene_count(); i++) {
			if (paths.has(data.get_scene_path(i))) {
				const Array errors = _new_ownership(data.get_scene_path(i), data.get_edited_scene_root(i));
				if (!errors.is_empty()) {
					Dictionary item;
					item["path"] = data.get_scene_path(i);
					item["errors"] = errors;
					live_errors.push_back(item);
				}
			}
		}
	}
	if (!live_errors.is_empty()) {
		report["valid"] = false;
		report["live_errors"] = live_errors;
	}
	if (p_tool != "transaction_revert" && !bool(report["valid"])) {
		return _rollback(changes, Read::error("invariant_failed", "write rejected; previous file bytes restored", report));
	}
	Dictionary result;
	if (p_result.get_type() == Variant::DICTIONARY) {
		result = Dictionary(p_result).duplicate();
	} else {
		result["value"] = p_result;
	}
	Array new_warnings;
	for (const Dictionary &change : changes) {
		const String path = change["path"];
		if (change["after"].get_type() == Variant::NIL || (path.get_extension() != "tscn" && path.get_extension() != "scn")) {
			continue;
		}
		Array old;
		if (change["before"].get_type() != Variant::NIL) {
			const String folder = OS::get_singleton()->get_temp_path().path_join("rah-before-warnings");
			const String temp = folder.path_join(path.get_file());
			if (DirAccess::make_dir_recursive_absolute(folder) != OK) {
				return _rollback(changes, io_error());
			}
			Ref<FileAccess> file = FileAccess::open(temp, FileAccess::WRITE);
			if (file.is_null() || !file->store_buffer(store.blob(change["before"]))) {
				return _rollback(changes, io_error());
			}
			file->close();
			// A before-state that depends on a file this call removed (a revert of a call that created it)
			// cannot load now; it has no baseline, and loading it would only log errors.
			if (!baseline_renames.is_empty()) {
				// The dependents of moved files were rewritten; their baseline gets the same rewrite.
				HashMap<String, String> renames;
				for (const Variant &key : baseline_renames.keys()) {
					renames[key] = baseline_renames[key];
				}
				ResourceLoader::rename_dependencies(temp, renames);
			}
			bool loadable = true;
			for (const Variant &dependency : Read::dependencies(temp)) {
				const String file = dependency;
				if (file.begins_with("res://") && !FileAccess::exists(file)) {
					loadable = false;
					break;
				}
			}
			if (loadable) {
				old = RAHInvariantChecker::warnings(temp, path);
			}
			DirAccess::remove_absolute(temp);
		}
		for (const Dictionary &warning : RAHInvariantChecker::warnings(path)) {
			if (!old.has(warning)) {
				Dictionary item = warning.duplicate();
				item["path"] = path;
				new_warnings.push_back(item);
			}
		}
	}
	if (p_tool == "transaction_revert") {
		result["invariant_warnings"] = invariant_warnings;
	}
	result["new_warnings"] = new_warnings;
	result["invariants"] = report;
	result["dependents_checked"] = accept_breakage ? Array() : dependents;
	if (accept_breakage) {
		result["dependents_unchecked"] = dependents;
	}
	result["dependents_capped"] = capped;
	for (const Dictionary &change : changes) {
		if (change["path"] == Variant("res://project.godot") && p_tool == "transaction_revert") {
			result["restart_recommended"] = true;
		}
	}
	if (!settings_before.is_empty() && RAHHandoffTools::record_setting_keys(settings_before.keys()) != OK) {
		return _rollback(changes, Read::error("store_failed", "could not record project setting keys"));
	}
	if (changes.is_empty()) {
		if (store.complete(after) != OK) {
			return _rollback(changes, io_error());
		}
		result["transaction"] = Variant();
	} else {
		Dictionary transaction;
		Dictionary recorded = p_arguments;
		if (p_tool == "asset_import" || p_tool == "asset_import_chunk" || p_tool == "script_write" || p_tool == "shader_write") {
			recorded = p_arguments.duplicate();
			recorded.erase("source");
			recorded.erase("base64");
		}
		if (store.accept(p_tool, recorded, after, changes, reverts, transaction) != OK) {
			return _rollback(changes, io_error());
		}
		result["transaction"] = transaction;
	}
	// A failed journal write still rolls back. Keep the pending edits
	// until a requested discard can no longer be rolled back.
	if (p_tool == "transaction_revert" || p_tool == "script_write" || p_tool == "shader_write") {
		const bool discard = p_tool == "transaction_revert" && bool(p_arguments.get("discard", false));
		result.merge(_reload(changes, source_reload, Vector<SceneTab>(), Dictionary(), discard), true);
		if (discard) {
			clear_restored_edits(changes, source_reload.discarded);
			for (const String &path : source_reload.discarded) {
				pending_owners.erase(ResourceCache::get_ref(path));
			}
		}
	}
	for (const String &path : pending_save.files) {
		pending_owners.erase(ResourceCache::get_ref(path));
	}
	return result;
}

// The script that defines a saved override may belong to an instanced
// scene or to the root's inherited scene. Visit each packed scene once.
static void prepare_scene_scripts(const Ref<PackedScene> &p_scene, HashSet<ObjectID> &r_seen) {
	if (p_scene.is_null() || r_seen.has(p_scene->get_instance_id())) {
		return;
	}
	r_seen.insert(p_scene->get_instance_id());
	const Ref<SceneState> state = p_scene->get_state();
	for (int i = 0; i < state->get_node_count(); i++) {
		prepare_scene_scripts(state->get_node_instance(i), r_seen);
		for (int j = 0; j < state->get_node_property_count(i); j++) {
			if (state->get_node_property_name(i, j) == SNAME("script")) {
				Ref<Script> script = state->get_node_property_value(i, j);
				if (script.is_valid() && !r_seen.has(script->get_instance_id())) {
					r_seen.insert(script->get_instance_id());
					RAHWriteTools::prepare_attachment(script);
				}
			}
		}
	}
}

Dictionary RAHWriteTools::_open(const String &p_input, String &r_path, int &r_index) {
	Dictionary failure = Read::existing_path(p_input, r_path);
	if (!failure.is_empty()) {
		return failure;
	}
	if (r_path.get_extension() != "tscn" && r_path.get_extension() != "scn") {
		return Read::error("bad_argument", "scene must be a .tscn or .scn path");
	}
	if (!EditorNode::get_singleton()) {
		return Read::error("not_ready", "scene operation requires the editor");
	}
	if (RAHLive::in_live_call()) {
		// M6C-D39: the scene is the one the person has open and current, taken from the editor's own state. Nothing is loaded
		// from disk or opened, so a saved copy that differs from the live scene, or that cannot load, changes nothing.
		EditorData &data = EditorNode::get_editor_data();
		r_index = data.get_edited_scene_from_path(r_path);
		if (r_index < 0 || r_index != data.get_edited_scene() || !data.get_edited_scene_root(r_index)) {
			return Read::error("not_open", "live mode edits the scene that is open and current only: " + r_path);
		}
		if (FileAccess::exists(r_path + ".import")) {
			return Read::error("unsupported", "imported scenes must be inherited before editing: " + r_path);
		}
		return Dictionary();
	}
	failure = Read::check_dependencies(r_path);
	if (!failure.is_empty()) {
		return failure;
	}
	// Validate before load_scene, whose failure path is interactive.
	Ref<PackedScene> scene = ResourceLoader::load(r_path, "PackedScene", ResourceFormatLoader::CACHE_MODE_IGNORE);
	if (scene.is_null()) {
		return Read::error("load_failed", "could not load scene: " + r_path);
	}
	if (FileAccess::exists(r_path + ".import")) {
		return Read::error("unsupported", "imported scenes must be inherited before editing: " + r_path);
	}
	if (EditorNode::get_editor_data().get_edited_scene_from_path(r_path) < 0) {
		HashSet<ObjectID> seen;
		prepare_scene_scripts(scene, seen);
	}
	if (EditorNode::get_singleton()->load_scene(r_path) != OK) {
		return Read::error("load_failed", "could not open scene: " + r_path);
	}
	r_index = EditorNode::get_editor_data().get_edited_scene_from_path(r_path);
	if (r_index < 0) {
		return Read::error("load_failed", "scene did not enter editor state: " + r_path);
	}
	return Dictionary();
}

Dictionary RAHWriteTools::_scene_open(const Dictionary &p_args) {
	if (!EditorNode::get_singleton()) {
		return Read::error("not_ready", "scene operation requires the editor");
	}
	String path;
	Dictionary failure = Read::existing_path(p_args["path"], path);
	if (!failure.is_empty()) {
		return failure;
	}
	const bool already_open = EditorNode::get_editor_data().get_edited_scene_from_path(path) >= 0;
	int index;
	failure = _open(p_args["path"], path, index);
	if (!failure.is_empty()) {
		return failure;
	}
	Dictionary result;
	result["path"] = path;
	result["already_open"] = already_open;
	return result;
}

Dictionary RAHWriteTools::_scene_list_open(const Dictionary &p_args) {
	if (!EditorNode::get_singleton()) {
		return Read::error("not_ready", "scene operation requires the editor");
	}
	Array result;
	EditorData &data = EditorNode::get_editor_data();
	for (int i = 0; i < data.get_edited_scene_count(); i++) {
		if (!data.get_edited_scene_root(i)) {
			continue;
		}
		Dictionary scene;
		scene["path"] = Read::resource_path(data.get_scene_path(i));
		scene["current"] = i == data.get_edited_scene();
		scene["unsaved"] = EditorUndoRedoManager::get_singleton()->is_history_unsaved(data.get_scene_history_id(i));
		result.push_back(scene);
	}
	Dictionary out;
	out["scenes"] = result;
	return out;
}

// A TileMapLayer keeps a cell that was erased (or restored to empty by an undo) as a cell with no tile until its next
// internal update, which the editor runs on a frame between one person's action and the next; a save in the same call
// would write it. Only a layer that holds such a cell is brought up to date, as that frame would have, so a save never
// runs the internal update (and with it a script's _update_cells, the rendering, physics and navigation updates) of a
// layer nobody erased from. A layer is looked for among the nodes the saved scene owns: not in an internal child, not in
// a node queued for deletion and not in an instance the scene does not edit (M6C-D25).
static bool tile_map_layer_has_erased_cells(const TileMapLayer *p_layer) {
	for (const KeyValue<Vector2i, CellData> &cell : p_layer->get_tile_map_layer_data()) {
		if (cell.value.cell.source_id == TileSet::INVALID_SOURCE) {
			return true;
		}
	}
	return false;
}

static void settle_erased_cells(Node *p_root, Node *p_node) {
	if (p_node->is_queued_for_deletion()) {
		return;
	}
	if (p_node != p_root && !p_node->get_scene_file_path().is_empty() && !p_root->is_editable_instance(p_node)) {
		return; // Another scene's nodes.
	}
	if (TileMapLayer *layer = Object::cast_to<TileMapLayer>(p_node)) {
		if (layer->is_inside_tree() && tile_map_layer_has_erased_cells(layer)) {
			layer->update_internals();
		}
	}
	for (int i = 0; i < p_node->get_child_count(false); i++) {
		settle_erased_cells(p_root, p_node->get_child(i, false));
	}
}

static void collect_edited_files(HashSet<String> &r_files) {
	// The editor clears edited flags before writing external files. Record
	// the owning file even when only a subresource has its edited flag set.
	List<Ref<Resource>> cached;
	ResourceCache::get_cached_resources(&cached);
	for (const Ref<Resource> &res : cached) {
		if (!res->is_edited()) {
			continue;
		}
		const String path = res->get_path().get_slice("::", 0);
		if (path.begins_with("res://") && is_external_resource_file(path)) {
			r_files.insert(path);
		}
	}
}

// The text loader can leave a clean subresource marked edited. Trust a
// disjoint history only when every pending action identifies its owner.
static bool pending_inspector_files(const EditorUndoRedoManager::History &p_history, HashSet<String> &r_files) {
	if (p_history.saved_version == 0) {
		return false;
	}
	const uint64_t version = p_history.undo_redo->get_version();
	const bool undo = version > p_history.saved_version;
	const auto *entry = undo ? p_history.undo_stack.back() : p_history.redo_stack.back();
	uint64_t count = undo ? version - p_history.saved_version : p_history.saved_version - version;
	for (; count > 0; count--) {
		if (!entry) {
			return false;
		}
		const Resource *target = Object::cast_to<Resource>(ObjectDB::get_instance(entry->get().inspector_resource));
		if (!target || !target->get_path().begins_with("res://")) {
			return false;
		}
		r_files.insert(target->get_path().get_slice("::", 0));
		entry = entry->prev();
	}
	return true;
}

Dictionary RAHWriteTools::_prepare_reload(const Array &p_changes, bool p_discard) {
	HashSet<String> changed, sources;
	for (const Dictionary &change : p_changes) {
		const String path = change["path"];
		changed.insert(path);
		const String ext = path.get_extension().to_lower();
		if (ext == "gd" || ext == "gdshader") {
			sources.insert(path);
			if (ext == "gd") {
				// A removed trait is absent on disk when a revert brings it
				// back. Match consumers against both sets of declarations.
				String checked;
				if (Read::existing_path(path, checked).is_empty()) {
					source_reload.collect_traits(path, FileAccess::get_file_as_string(checked));
				}
				if (change.has("source")) {
					source_reload.collect_traits(path, change["source"]);
				} else if (change["after"].get_type() != Variant::NIL) {
					const Vector<uint8_t> bytes = store.blob(change["after"]);
					if (!bytes.is_empty()) {
						source_reload.collect_traits(path, String::utf8((const char *)bytes.ptr(), bytes.size()));
					}
				}
			}
		}
	}
	EditorData &data = EditorNode::get_editor_data();
	EditorUndoRedoManager *manager = EditorUndoRedoManager::get_singleton();
	const bool global = manager->is_history_unsaved(EditorUndoRedoManager::GLOBAL_HISTORY);
	HashSet<String> open, pending, affected;
	for (int i = 0; i < data.get_edited_scene_count(); i++) {
		const String path = data.get_scene_path(i);
		const bool dirty = manager->is_history_unsaved(data.get_scene_history_id(i));
		if (dirty) {
			pending.insert(path);
		}
		if (!path.is_empty()) {
			open.insert(path);
		}
		Node *root = data.get_edited_scene_root(i);
		if ((dirty && !path.is_empty() && _affected(path, p_changes)) || (!sources.is_empty() && root && source_reload.uses_source(root, sources))) {
			affected.insert(path);
		}
	}
	if (global || !sources.is_empty()) {
		// An edited subresource and the script consumer can be different
		// objects in the same file. Reloading replaces both.
		HashSet<String> edited;
		const bool known = global && pending_inspector_files(manager->get_or_create_history(EditorUndoRedoManager::GLOBAL_HISTORY), edited);
		List<Ref<Resource>> cached;
		ResourceCache::get_cached_resources(&cached);
		for (const Ref<Resource> &res : cached) {
			const String path = res->get_path().get_slice("::", 0);
			if (!open.has(path)) {
				if (!path.begins_with("res://") || !is_external_resource_file(path)) {
					continue;
				}
				if (global && res->is_edited()) {
					const bool text_child = res->get_path() != path && path.get_extension().to_lower() == "tres";
					if (!text_child || !known || edited.has(path) || changed.has(path)) {
						pending.insert(path);
					}
				}
			}
			if (changed.has(path) || (!sources.is_empty() && source_reload.uses_source(res.ptr(), sources))) {
				affected.insert(path);
			}
		}
	}
	for (const String &path : affected) {
		if (path.is_empty()) {
			return Read::error("unsaved", "reload would overwrite an unsaved new scene");
		}
		if (!p_discard && pending.has(path)) {
			const String kind = open.has(path) ? "scene" : "resource";
			return Read::error("unsaved", "reload would overwrite unsaved " + kind + " edits: " + path);
		}
		// A removed export can reappear on a later write or revert. Clean
		// owners need their saved override, not the script's default value.
		if (!changed.has(path)) {
			source_reload.owners.insert(path);
		}
		if (pending.has(path)) {
			source_reload.discarded.insert(path);
		}
	}
	return Dictionary();
}

void RAHWriteTools::SceneSaveState::capture(int p_scene) {
	collect_edited_files(files);
	EditorUndoRedoManager *manager = EditorUndoRedoManager::get_singleton();
	const int global = EditorUndoRedoManager::GLOBAL_HISTORY;
	if (!files.is_empty() || manager->is_history_unsaved(global)) {
		histories.insert(global);
	}
	if (manager->is_history_unsaved(p_scene)) {
		histories.insert(p_scene);
	}
}

void RAHWriteTools::SceneSaveState::restore(RAHWriteTools *p_pipeline) const {
	if (histories.is_empty() && !resource_action.is_valid()) {
		return;
	}
	EditorUndoRedoManager *manager = EditorUndoRedoManager::get_singleton();
	if (resource_action.is_valid()) {
		// Reverse only the single Inspector step that wrote this file.
		// A plugin may have pushed another action while saving.
		const int id = EditorUndoRedoManager::GLOBAL_HISTORY;
		const auto &history = manager->get_or_create_history(id);
		const uint64_t version = history.undo_redo->get_version();
		bool reversed = false;
		if (version == resource_version + 1 && !history.undo_stack.is_empty() && history.undo_stack.back()->get().inspector_resource == resource_action) {
			reversed = manager->undo_history(id);
		} else if (version + 1 == resource_version && !history.redo_stack.is_empty() && history.redo_stack.back()->get().inspector_resource == resource_action) {
			reversed = manager->redo_history(id);
		}
		if (reversed && p_pipeline) {
			// UndoRedo dirties this target even when only another file had pending edits.
			Resource *target = Object::cast_to<Resource>(ObjectDB::get_instance(resource_action));
			if (target && p_pipeline->_repair_history_links(target) && resource_was_clean) {
				target->set_edited(false);
			}
		}
	}
	for (const String &path : files) {
		Ref<Resource> owner = ResourceCache::get_ref(path);
		if (owner.is_valid()) {
			if (resource_action.is_valid()) {
				reattach_children(owner);
			}
			owner->set_edited(true);
		}
	}
	for (int id : histories) {
		if (manager->has_history(id)) {
			manager->set_history_as_unsaved(id);
		}
	}
	manager->emit_signal(SNAME("history_changed"));
}

Dictionary RAHWriteTools::_save(const String &p_path, int p_index) {
	// M6C-D38: whatever asked for it, a live call never reaches the disk.
	const Dictionary blocked = RAHLive::disk_write_blocked();
	if (!blocked.is_empty()) {
		return blocked;
	}
	if (!EditorNode::get_singleton()) {
		return Read::error("not_ready", "save requires the editor");
	}
	RAHRegistry *registry = RAHRegistry::get_singleton();
	RAHWriteTools *pipeline = registry ? registry->get_write_pipeline() : nullptr;
	Node *root = EditorNode::get_editor_data().get_edited_scene_root(p_index);
	if (root) {
		settle_erased_cells(root, root);
	}
	const Array ownership = pipeline ? pipeline->_new_ownership(p_path, root) : RAHInvariantChecker::ownership(root);
	if (!ownership.is_empty()) {
		Dictionary details;
		details["errors"] = ownership;
		return Read::error("invariant_failed", "live scene contains nodes that save would drop", details);
	}
	SceneSaveState standalone;
	const bool transactional = pipeline && pipeline->writing;
	SceneSaveState &pending = transactional ? pipeline->pending_save : standalone;
	pending.capture(EditorNode::get_editor_data().get_scene_history_id(p_index));
	String message;
	Array warnings;
	const Error error = EditorNode::get_singleton()->save_scene_with_error(p_path, p_index, message, false, &warnings);
	for (int i = 0; i < warnings.size(); i++) {
		warnings[i] = Read::safe_text(warnings[i]);
	}
	if (error != OK) {
		if (!transactional) {
			standalone.restore();
		}
		Dictionary details;
		details["save_warnings"] = warnings;
		return Read::error("save_failed", message.is_empty() ? "could not save scene: " + p_path : message, details);
	}
	Dictionary result;
	result["path"] = p_path;
	result["save_warnings"] = warnings;
	return result;
}

Dictionary RAHWriteTools::_scene_save(const Dictionary &p_args) {
	if (!EditorNode::get_singleton()) {
		return Read::error("not_ready", "scene operation requires the editor");
	}
	String path;
	Dictionary failure = Read::existing_path(p_args["path"], path);
	if (!failure.is_empty()) {
		return failure;
	}
	const int index = EditorNode::get_editor_data().get_edited_scene_from_path(path);
	if (index < 0) {
		return Read::error("not_found", "scene is not open: " + path);
	}
	return _save(path, index);
}

Dictionary RAHWriteTools::_scene_close(const Dictionary &p_args) {
	if (!EditorNode::get_singleton()) {
		return Read::error("not_ready", "scene operation requires the editor");
	}
	String path;
	Dictionary failure = Read::path(p_args["path"], path);
	if (!failure.is_empty()) {
		return failure;
	}
	EditorData &data = EditorNode::get_editor_data();
	const int index = data.get_edited_scene_from_path(path);
	if (index < 0) {
		return Read::error("not_found", "scene is not open: " + path);
	}
	if (!bool(p_args.get("discard", false)) && EditorUndoRedoManager::get_singleton()->is_history_unsaved(data.get_scene_history_id(index))) {
		return Read::error("unsaved", "scene has unsaved edits: " + path);
	}
	EditorNode::get_singleton()->close_scene_at(index);
	Dictionary result;
	result["path"] = path;
	return result;
}

Dictionary RAHWriteTools::_node(const Dictionary &p_args, int p_index, Node *&r_node) {
	const String address = p_args["node"];
	const NodePath node_path(address);
	if (node_path.is_absolute() || node_path.get_subname_count() || address.contains("\\") || address.split("/").has("..")) {
		return Read::error("bad_argument", "node must be a relative path within the scene");
	}
	Node *root = EditorNode::get_editor_data().get_edited_scene_root(p_index);
	if (!root) {
		return Read::error("not_open", "scene has no edited root");
	}
	r_node = root->get_node_or_null(node_path);
	if (!r_node) {
		return Read::error("not_found", "node not found in scene: " + String(p_args["scene"]) + " node: " + Read::safe_text(address));
	}
	return Dictionary();
}

bool RAHWriteTools::_editable(Node *p_root, Node *p_node) {
	for (Node *node = p_node; node && node != p_root; node = node->get_parent()) {
		if (node->is_internal() || !node->get_owner()) {
			return false;
		}
		Node *owner = node->get_owner();
		if (owner != p_root && !p_root->is_editable_instance(owner)) {
			return false;
		}
	}
	return p_root == p_node || p_root->is_ancestor_of(p_node);
}

Dictionary RAHWriteTools::_property_value(const String &p_property, Variant::Type p_type, Variant &r_value, bool p_node_property) {
	if (p_node_property && (p_property == "name" || p_property == "script" || p_property == "owner")) {
		const String tool = p_property == "name" ? "node_rename" : p_property == "script" ? "node_attach_script or node_detach_script" : "node_reparent";
		return Read::error("bad_argument", "use " + tool + " to change " + p_property);
	}

	if (r_value.get_type() == Variant::DICTIONARY && Dictionary(r_value).has("type") && Dictionary(r_value).has("text")) {
		const Dictionary encoded = r_value;
		if (encoded.size() != 2 || encoded["type"].get_type() != Variant::STRING || encoded["text"].get_type() != Variant::STRING) {
			return Read::error("bad_argument", "value text form requires only string type and text");
		}
		if (RAHLive::in_live_call() && RAHLive::text_builds_object(encoded["text"])) {
			return RAHLive::object_value_blocked();
		}
		VariantParser::StreamString stream;
		stream.s = encoded["text"];
		String message;
		int line = 0;
		if (VariantParser::parse(&stream, r_value, message, line) != OK || Variant::get_type_name(r_value.get_type()) != String(encoded["type"])) {
			return Read::error("bad_argument", "value text does not parse as its declared type");
		}
	}
	if (p_type != Variant::NIL && r_value.get_type() != p_type) {
		if ((p_type == Variant::BOOL && (r_value.get_type() == Variant::INT || r_value.get_type() == Variant::FLOAT)) ||
				(p_type == Variant::INT && r_value.get_type() == Variant::FLOAT && (!std::isfinite(double(r_value)) || std::floor(double(r_value)) != double(r_value) || double(r_value) < -9223372036854775808.0 || double(r_value) >= 9223372036854775808.0))) {
			return Read::error("bad_argument", "lossy numeric conversion for property: " + p_property);
		}
		if (!Variant::can_convert_strict(r_value.get_type(), p_type)) {
			return Read::error("bad_argument", "value type does not match property: " + p_property);
		}
		Callable::CallError error;
		const Variant *args[] = { &r_value };
		Variant converted;
		Variant::construct(p_type, converted, args, 1, error);
		if (error.error != Callable::CallError::CALL_OK) {
			return Read::error("bad_argument", "value cannot be converted for property: " + p_property);
		}
		r_value = converted;
	}
	return Dictionary();
}

Dictionary RAHWriteTools::_node_get_property(const Dictionary &p_args) {
	if (!EditorNode::get_singleton()) {
		return Read::error("not_ready", "property read requires the editor");
	}
	String path;
	Dictionary failure = Read::path(p_args["scene"], path);
	if (!failure.is_empty()) {
		return failure;
	}
	const int index = EditorNode::get_editor_data().get_edited_scene_from_path(path);
	if (index < 0) {
		return Read::error("not_open", "scene must be open: " + path);
	}
	Node *node = nullptr;
	failure = _node(p_args, index, node);
	if (!failure.is_empty()) {
		return failure;
	}
	failure = RAHLive::scripted_blocked(node);
	if (!failure.is_empty()) {
		return failure;
	}
	bool valid = false;
	const Variant value = node->get(p_args["property"], &valid);
	if (!valid) {
		return Read::error("bad_argument", "unknown property: " + String(p_args["property"]));
	}
	Dictionary result;
	result["value"] = Read::encode(value);
	return result;
}

Dictionary RAHWriteTools::_node_set_property(const Dictionary &p_args) {
	Dictionary fields;
	fields[p_args["property"]] = p_args["value"];
	Dictionary args = p_args.duplicate();
	args["properties"] = fields;
	Dictionary result = _node_set_properties(args);
	if (!RAHRegistry::is_error(result)) {
		result["value"] = Dictionary(result["values"])[p_args["property"]];
		result.erase("values");
	}
	return result;
}

Dictionary RAHWriteTools::_node_values(Node *p_node, const Dictionary &p_properties, const String &p_path, Dictionary &r_values, HashSet<String> &r_refresh) {
	// Validate every value against the initial inspector before opening an undo action.
	List<PropertyInfo> properties;
	p_node->get_property_list(&properties);
	for (const KeyValue<Variant, Variant> &entry : p_properties) {
		const String property = entry.key;
		Variant value = entry.value;
		if (property == "name" || property == "script" || property == "owner") {
			return _property_value(property, Variant::NIL, value);
		}
		const PropertyInfo *found = nullptr;
		for (const PropertyInfo &item : properties) {
			if (item.name == property) {
				found = &item;
				break;
			}
		}
		if (!found || (found->usage & PROPERTY_USAGE_READ_ONLY)) {
			return Read::error("bad_argument", "property is unknown or read-only: " + property);
		}
		Dictionary failure = _decode_property(*found, value, p_path);
		if (!failure.is_empty()) { return failure; }
		if (found->usage & PROPERTY_USAGE_UPDATE_ALL_IF_MODIFIED) { r_refresh.insert(property); }
		r_values[property] = value;
	}
	return Dictionary();
}

Dictionary RAHWriteTools::_node_set_properties(const Dictionary &p_args) {
	String path;
	int index;
	Dictionary failure = _open(p_args["scene"], path, index);
	if (!failure.is_empty()) {
		return failure;
	}
	Node *node = nullptr;
	failure = _node(p_args, index, node);
	if (!failure.is_empty()) {
		return failure;
	}
	if (!_editable(EditorNode::get_editor_data().get_edited_scene_root(index), node)) {
		return Read::error("not_editable", "node is internal, unowned or inside a non-editable instance");
	}
	failure = RAHLive::scripted_blocked(node);
	if (!failure.is_empty()) {
		return failure;
	}
	const Dictionary requested = p_args["properties"];
	if (requested.is_empty() || requested.size() > 64) {
		return Read::error("bad_argument", "properties must contain 1 to 64 entries");
	}
	Dictionary values;
	HashSet<String> refresh;
	failure = _node_values(node, requested, path, values, refresh);
	if (!failure.is_empty()) { return failure; }
	EditorUndoRedoManager *manager = EditorUndoRedoManager::get_singleton();
	const bool batch = values.size() > 1;
	if (batch) {
		if (bool(node->call("_dont_undo_redo"))) { return Read::error("not_editable", "batch edits require editor undo"); }
		manager->create_action("Set node properties", UndoRedo::MERGE_DISABLE, node, true);
	}
	for (const KeyValue<Variant, Variant> &entry : values) {
		const String property = entry.key;
		if (InspectorDock::get_singleton()->get_inspector()->set_property_with_undo(node, property, entry.value, refresh.has(property)) != OK) {
			if (batch) { manager->commit_action(false); }
			return Read::error("edit_failed", "inspector could not set property: " + property);
		}
	}
	if (batch) { manager->commit_action(); }
	Dictionary result;
	if (bool(p_args.get("save", true))) {
		result = _save(path, index);
		if (RAHRegistry::is_error(result)) {
			return result;
		}
	}
	Dictionary actual;
	for (const String &key : values.keys()) { actual[key] = Read::encode(node->get(key)); }
	result["values"] = actual;
	return result;
}

Dictionary RAHWriteTools::_editor_history(const Dictionary &p_args) {
	if (!EditorNode::get_singleton()) {
		return Read::error("not_ready", "scene operation requires the editor");
	}
	String path;
	Dictionary failure = Read::existing_path(p_args["scene"], path);
	if (!failure.is_empty()) {
		return failure;
	}
	const int index = EditorNode::get_editor_data().get_edited_scene_from_path(path);
	Dictionary result;
	if (index >= 0) {
		result = history(EditorNode::get_editor_data().get_scene_history_id(index));
	} else {
		result["actions"] = Array();
		result["position"] = -1;
		result["unsaved"] = false;
	}
	result["scene"] = path;
	result["global"] = history(EditorUndoRedoManager::GLOBAL_HISTORY);
	// The editor selection belongs to the scene being edited; any other open scene reports none.
	Array selection;
	Node *edited = EditorNode::get_singleton()->get_edited_scene();
	if (index >= 0 && edited && index == EditorNode::get_editor_data().get_edited_scene()) {
		for (Node *node : EditorNode::get_singleton()->get_editor_selection()->get_full_selected_node_list()) {
			selection.push_back(String(edited->get_path_to(node)));
		}
		selection.sort();
	}
	result["selection"] = selection;
	return result;
}

Dictionary RAHWriteTools::_history_step(const Dictionary &p_args, bool p_redo) {
	String path;
	int index;
	Dictionary failure = _open(p_args["scene"], path, index);
	if (!failure.is_empty()) {
		return failure;
	}
	EditorUndoRedoManager *manager = EditorUndoRedoManager::get_singleton();
	Ref<Resource> base, resource;
	String resource_path;
	if (p_args.has("resource")) {
		failure = _resource(p_args["resource"], "", resource_path, base, resource);
		if (!failure.is_empty()) {
			return failure;
		}
		if (resource_path.get_extension() != "tres" && resource_path.get_extension() != "res") {
			return Read::error("unsupported", "resource history requires a .tres/.res");
		}
	}
	const int id = resource.is_valid() ? manager->get_history_id_for_object(resource.ptr()) : EditorNode::get_editor_data().get_scene_history_id(index);
	UndoRedo *undo = manager->get_or_create_history(id).undo_redo;
	if (!(p_redo ? undo->has_redo() : undo->has_undo())) {
		return Read::error("no_history", p_redo ? "no scene action to redo" : "no scene action to undo");
	}
	ResourceCheckpoint checkpoint;
	Ref<Resource> target, action_owner;
	if (resource.is_valid() && id == EditorUndoRedoManager::GLOBAL_HISTORY) {
		// The named file selects the global stack, not necessarily its top action.
		const EditorUndoRedoManager::History &history = manager->get_or_create_history(id);
		const auto &stack = p_redo ? history.redo_stack : history.undo_stack;
		if (!stack.is_empty()) {
			target = Object::cast_to<Resource>(ObjectDB::get_instance(stack.back()->get().inspector_resource));
			// Reload can replace a source while the shared history keeps the
			// old object alive. Cache membership cannot tell them apart.
			const TileSetSource *source = Object::cast_to<TileSetSource>(target.ptr());
			if (source && !source->get_tile_set()) {
				return Read::error("conflict", "the atlas source for this action is detached from its TileSet");
			}
			if (target.is_valid()) {
				const String owner = target->get_path().get_slice("::", 0);
				if (owner.is_empty() && !source) {
					return Read::error("conflict", "the resource for this action is detached from its file");
				}
				// Stepping a retained action would mark the removed file for saving again.
				if (owner.begins_with("res://") && is_external_resource_file(owner) && !FileAccess::exists(owner)) {
					return Read::error("conflict", "the resource file for this action no longer exists");
				}
				if (source) {
					action_owner = source->get_tile_set();
				} else if (target->get_path().contains("::")) {
					action_owner = ResourceCache::get_ref(owner);
					if (action_owner.is_null()) {
						String file;
						Ref<Resource> current;
						failure = _resource(owner, "", file, action_owner, current);
						if (!failure.is_empty()) {
							return failure;
						}
					}
					if (Read::subresource(action_owner, target->get_path()) != target) {
						return Read::error("conflict", "the subresource for this action is no longer in its file");
					}
				} else {
					action_owner = target;
				}
				if (bool(p_args.get("save", true))) {
					checkpoint.begin(target);
					if (action_owner != base) {
						checkpoint.clean = false; // Saving the selector cannot certify the action.
					}
				}
			}
		}
	}
	const bool was_clean = target.is_valid() && !target->is_edited();
	if (!(p_redo ? manager->redo_history(id) : manager->undo_history(id))) {
		return Read::error("no_history", p_redo ? "no scene action to redo" : "no scene action to undo");
	}
	if (!displaced_resources.is_empty()) {
		auto repair = [&]() {
			return resource.is_null() ? _repair_history_links(EditorNode::get_editor_data().get_edited_scene_root(index)) : _repair_history_links(target.ptr());
		};
		if (!repair()) {
			if (p_redo) {
				manager->undo_history(id);
			} else {
				manager->redo_history(id);
			}
			// Both sides can hold displaced references. UndoRedo also
			// marks the resource edited for each direction of the step.
			if (repair() && was_clean) {
				target->set_edited(false);
			}
			return Read::error("conflict", "the file referenced by this history action is unavailable or incompatible");
		}
	}
	if (action_owner.is_valid() && (!bool(p_args.get("save", true)) || action_owner != base)) {
		reattach_children(action_owner);
		pending_owners.insert(action_owner);
	}
	// Reloading a reverted file can leave its subresources outside ResourceCache.
	// A scene save scans only cached resources, so flag the action's owning file.
	if (target.is_valid() && target->get_path().contains("::") && ResourceCache::get_ref(target->get_path()) != target) {
		Ref<Resource> owner = ResourceCache::get_ref(target->get_path().get_slice("::", 0));
		if (owner.is_valid()) {
			owner->set_edited(true);
		}
	}
	Dictionary result;
	if (bool(p_args.get("save", true))) {
		if (resource.is_valid()) {
			result = checkpoint.persist(base, resource_path, true, !p_redo);
		} else {
			result = _save(path, index);
		}
		if (RAHRegistry::is_error(result)) {
			return result;
		}
	}
	result["scene"] = path;
	return result;
}

Dictionary RAHWriteTools::_editor_undo(const Dictionary &p_args) { return _history_step(p_args, false); }
Dictionary RAHWriteTools::_editor_redo(const Dictionary &p_args) { return _history_step(p_args, true); }

Dictionary RAHWriteTools::_check_invariants(const Dictionary &p_args) {
	return RAHInvariantChecker::check(p_args["paths"]);
}

Dictionary RAHWriteTools::_transaction_list(const Dictionary &p_args) {
	Dictionary failure = _ensure_store();
	if (!failure.is_empty()) {
		return failure;
	}
	Dictionary current;
	// A spanning write owns its partial changes until finish(), including jobs.
	const int prior_entries = store.get_log().size();
	if (!writing && store.detect_drift(current) != OK) {
		return io_error();
	}
	drop_unloaded_children(store, prior_entries);
	int limit, offset;
	if (!Read::integer(p_args, "limit", 50, 1, 1000, limit) || !Read::integer(p_args, "offset", 0, 0, INT_MAX, offset)) {
		return Read::error("bad_argument", "limit must be 1-1000 and offset must be non-negative");
	}
	Array items;
	const Array &log = store.get_log();
	for (int i = log.size() - 1; i >= 0; i--) {
		const Dictionary entry = log[i];
		Dictionary item;
		for (const String &key : { String("id"), String("tool"), String("time"), String("reverts") }) {
			item[key] = entry[key];
		}
		Array changed;
		for (const Dictionary &change : Array(entry["changes"])) {
			changed.push_back(change["path"]);
		}
		item["changed"] = changed;
		if (entry.has("interrupted_tool")) {
			item["interrupted_tool"] = entry["interrupted_tool"];
		}
		items.push_back(item);
	}
	return Read::page(items, "transactions", limit, offset);
}

Dictionary RAHWriteTools::_transaction_revert(const Dictionary &p_args) {
	Dictionary current;
	if (store.detect_drift(current) != OK || (writing && current != before && store.begin("transaction_revert", before) != OK)) {
		return io_error();
	}
	const bool single = int64_t(p_args.get("id", 0)) != 0;
	const bool to = int64_t(p_args.get("to", -1)) != -1;
	if (single == to || (to && bool(p_args.get("cascade", false)))) {
		return Read::error("bad_argument", "exactly one of id and to is required; cascade is only valid with id");
	}
	const Array &log = store.get_log();
	int target;
	if (!Read::integer(p_args, single ? "id" : "to", 0, single ? 1 : 0, log.size(), target)) {
		return Read::error("bad_argument", "transaction id or to is outside the session history");
	}
	HashSet<int> selected;
	Dictionary desired;
	auto plan_restore = [&]() {
		desired = before.duplicate();
		for (int i = log.size() - 1; i >= 0; i--) {
			if (!selected.has(i)) {
				continue;
			}
			for (const Dictionary &change : Array(Dictionary(log[i])["changes"])) {
				if (change["before"].get_type() == Variant::NIL) {
					desired.erase(change["path"]);
				} else {
					desired[change["path"]] = change["before"];
				}
			}
		}
	};
	if (!single) {
		for (int i = target; i < log.size(); i++) {
			selected.insert(i);
		}
		plan_restore();
	}
	const bool cascade = p_args.get("cascade", false);
	HashMap<String, Variant> parsed_ids;
	while (single) {
		HashSet<String> touched;
		selected.insert(target - 1);
		for (const Dictionary &change : Array(Dictionary(log[target - 1])["changes"])) {
			touched.insert(change["path"]);
		}
		Array conflicts;
		// Reconstruct versions only for logs predating script dependency recording.
		// Start at the first legacy entry, then advance all changes together.
		Dictionary versions;
		bool replaying = false;
		for (int i = target; i < log.size(); i++) {
			const Dictionary entry = log[i];
			const Array changes = entry["changes"];
			const Dictionary dependencies = entry.get("dependencies", Dictionary());
			const bool legacy = !entry.has("script_literals");
			if (legacy && !replaying) {
				versions = current.duplicate();
				for (int j = log.size() - 1; j > i; j--) {
					for (const Dictionary &later : Array(Dictionary(log[j])["changes"])) {
						versions[later["path"]] = later["before"];
					}
				}
				replaying = true;
			} else if (replaying) {
				for (const Dictionary &change : changes) {
					versions[change["path"]] = change["after"];
				}
			}
			bool overlaps = selected.has(i);
			for (const Dictionary &change : changes) {
				const String file = change["path"];
				const bool tracked = dependencies.has(file) || RAHInvariantChecker::tracks_dependencies(file);
				Array edges = dependencies.get(file, Array());
				if (legacy && tracked && change["after"].get_type() != Variant::NIL) {
					edges = edges.duplicate();
					if (store.collect_dependencies(file, versions, edges, &current) != OK) {
						return io_error();
					}
				}
				bool dependency_conflict = touched.has(file) || touched.has(file + ".import");
				for (const String &path : touched) {
					dependency_conflict = dependency_conflict || edges.has(path) || (path.ends_with(".import") && edges.has(path.trim_suffix(".import")));
				}
				// A tracked revision already has its own edges. Walking today's
				// scene here could undo its creation for a script attached later.
				if (!dependency_conflict && !tracked && current.get(file, Variant()) == change["after"]) {
					Array roots;
					for (const String &path : touched) {
						Dictionary root;
						root["path"] = path;
						roots.push_back(root);
					}
					dependency_conflict = _affected(file, roots);
				}
				if (dependency_conflict) {
					overlaps = true;
					if (!conflicts.has(file)) {
						conflicts.push_back(file);
					}
				}
			}
			if (overlaps && cascade) {
				selected.insert(i);
				for (const Dictionary &change : changes) {
					touched.insert(change["path"]);
				}
			}
		}
		plan_restore();
		HashMap<String, int> removed;
		if (store.removed_dependencies(desired, current, selected, removed, parsed_ids) != OK) {
			return io_error();
		}
		if (cascade && !removed.is_empty()) {
			// Each pass adds at least one whole deletion. Recheck its later
			// overlaps and the versions the expanded plan restores.
			for (const KeyValue<String, int> &item : removed) {
				selected.insert(item.value);
			}
			continue;
		}
		if (!cascade && !removed.is_empty()) {
			for (int i = target; i < log.size(); i++) {
				for (const Dictionary &change : Array(Dictionary(log[i])["changes"])) {
					const String path = change["path"];
					if (removed.has(path) && removed[path] == i && !conflicts.has(path)) {
						conflicts.push_back(path);
					}
				}
			}
		}
		if (!cascade && !conflicts.is_empty()) {
			Dictionary details;
			details["files"] = conflicts;
			return Read::error("conflict", "later transactions changed overlapping or dependent files", details);
		}
		break;
	}
	const Array changes = RAHTransactionStore::diff(before, desired);
	if (!EditorNode::get_singleton()) {
		return Read::error("not_ready", "revert requires the editor");
	}
	Dictionary failure = _prepare_reload(changes, p_args.get("discard", false));
	if (!failure.is_empty()) {
		return failure;
	}
	if (store.restore(changes, false) != OK) {
		return io_error();
	}
	// Check the target bytes before the editor can drop an incompatible
	// reference. Consumers restored in this transaction have their own bytes.
	HashSet<String> restored;
	for (const Dictionary &change : changes) {
		restored.insert(change["path"]);
	}
	for (const Dictionary &change : changes) {
		const String path = change["path"];
		const String ext = path.get_extension().to_lower();
		if (change["after"].get_type() == Variant::NIL || (ext != "tres" && ext != "res")) {
			continue;
		}
		Ref<Resource> previous = ResourceCache::get_ref(path);
		if (previous.is_null() || ResourceLoader::get_resource_type(path) == previous->get_class()) {
			continue;
		}
		Ref<Resource> replacement = ResourceLoader::load(path, "", ResourceFormatLoader::CACHE_MODE_IGNORE);
		if (replacement.is_valid() && !_compatible_replacement(previous, replacement, restored)) {
			if (store.restore(changes) != OK) {
				return io_error();
			}
			// The bytes match again, but a later scan of the new timestamps
			// would reload the old bytes over a pending Inspector edit.
			for (const String &file : restored) {
				EditorFileSystem::get_singleton()->update_file(file);
			}
			return Read::error("conflict", "restored resource is incompatible with a loaded property: " + path);
		}
	}
	reverts.clear();
	for (int i = log.size() - 1; i >= 0; i--) {
		if (selected.has(i)) {
			reverts.push_back(i + 1);
		}
	}
	Dictionary result;
	result["reverted"] = selected.size();
	return result;
}

Dictionary RAHWriteTools::_test_corrupt(const Dictionary &p_args) {
	String path;
	Dictionary failure = Read::existing_path(p_args["path"], path);
	if (!failure.is_empty()) {
		return failure;
	}
	if (path.get_extension() != "tscn") {
		return Read::error("bad_argument", "path must name an existing .tscn scene");
	}
	Ref<FileAccess> file = FileAccess::open(path, FileAccess::WRITE);
	if (file.is_null()) {
		return Read::error("save_failed", "could not write test scene: " + path);
	}
	file->store_string("[gd_scene format=3]\n\n[node THIS IS BROKEN\n");
	return Dictionary();
}

Dictionary RAHWriteTools::_test_write(const Dictionary &p_args) {
	int sleep_ms;
	if (!Read::integer(p_args, "sleep_ms", 0, 0, 60000, sleep_ms)) {
		return Read::error("bad_argument", "sleep_ms must be 0-60000");
	}
	String path;
	Dictionary failure = Read::path(p_args["path"], path);
	if (!failure.is_empty()) {
		return failure;
	}
	if (bool(p_args.get("delete", false))) {
		if (FileAccess::exists(path) && DirAccess::remove_absolute(path) != OK) {
			return Read::error("save_failed", "could not delete test file: " + path);
		}
		OS::get_singleton()->delay_usec(uint64_t(sleep_ms) * 1000);
		return Dictionary();
	}
	const CharString text = String(p_args.get("text", "")).utf8();
	Vector<uint8_t> bytes;
	if (bool(p_args.get("base64", false))) {
		bytes.resize(text.length());
		size_t size = 0;
		if (text.length() % 4 || CryptoCore::b64_decode(bytes.ptrw(), bytes.size(), &size, (const uint8_t *)text.get_data(), text.length()) != OK) {
			return Read::error("bad_argument", "text must be standard base64");
		}
		bytes.resize(size);
		if (CryptoCore::b64_encode_str(bytes.ptr(), bytes.size()) != String(p_args.get("text", ""))) {
			return Read::error("bad_argument", "text must be canonical standard base64");
		}
	} else {
		bytes.resize(text.length());
		memcpy(bytes.ptrw(), text.get_data(), text.length());
	}
	if (DirAccess::make_dir_recursive_absolute(path.get_base_dir()) != OK) {
		return Read::error("save_failed", "could not create test file directory");
	}
	Ref<FileAccess> file = FileAccess::open(path, FileAccess::WRITE);
	if (file.is_null() || !file->store_buffer(bytes)) {
		return Read::error("save_failed", "could not write test file: " + path);
	}
	file->close();
	OS::get_singleton()->delay_usec(uint64_t(sleep_ms) * 1000);
	return Dictionary();
}

Dictionary RAHWriteTools::_test_inject(const Dictionary &p_args) {
	const String point = p_args["point"];
	if (point == "clear") {
		injected.clear();
		return Dictionary();
	}
	// after_handler: reject the call after its handler ran. after_dock: a file operation reports a failure after
	// the dock call. disturb_restore: leave one restored file wrong, once, so the verification fails.
	if (point != "after_handler" && point != "after_dock" && point != "disturb_restore") {
		return Read::error("bad_argument", "point must be after_handler, after_dock, disturb_restore or clear");
	}
	injected.insert(point);
	return Dictionary();
}

Dictionary RAHWriteTools::_prepare_setting(const String &key, Variant &value, bool p_create) {
	ProjectSettings *settings = ProjectSettings::get_singleton();
	if (key.is_empty() || key.find("/") <= 0 || key.ends_with("/") || key.contains("\n") || key.contains("\r")) {
		return Read::error("bad_argument", "key must be a project setting section/name");
	}
	const bool exists = settings->has_setting(key);
	if (!exists && !p_create) { return Read::error("unknown_setting", "unknown setting; use create=true"); }
	const Variant previous = exists ? settings->get_setting(key) : Variant();
	if (value.get_type() == Variant::DICTIONARY && Dictionary(value).has("type") && Dictionary(value).has("text")) {
		const Dictionary encoded = value;
		if (encoded.size() != 2 || encoded["type"].get_type() != Variant::STRING || encoded["text"].get_type() != Variant::STRING) {
			return Read::error("bad_argument", "setting text form requires string type and text");
		}
		if (!RAHHandoffTools::valid_setting_text(encoded["text"])) {
			return Read::error("invalid", "setting text is outside the input event allow-list");
		}
		VariantParser::StreamString stream;
		stream.s = encoded["text"];
		String message;
		int line = 0;
		// Only input actions may decode objects; validate the resulting InputEvents below.
		if (VariantParser::parse(&stream, value, message, line, nullptr, key.begins_with("input/")) != OK || Variant::get_type_name(value.get_type()) != String(encoded["type"])) {
			return Read::error("bad_argument", "setting text does not parse as its declared type");
		}
	}
	if (!RAHHandoffTools::valid_setting_value(key, value)) { return Read::error("invalid", "objects are allowed only in input action event arrays"); }
	return _property_value(key, value.get_type() == Variant::NIL ? Variant::NIL : previous.get_type(), value);
}

Dictionary RAHWriteTools::_settings_set(const Dictionary &p_args) {
	Dictionary request, entries;
	entries[p_args["key"]] = p_args["value"];
	request["settings"] = entries;
	request["create"] = p_args.get("create", false);
	Dictionary result = _settings_set_many(request);
	if (!RAHRegistry::is_error(result)) {
		result["key"] = p_args["key"];
		result["value"] = Dictionary(result["values"])[p_args["key"]];
		result.erase("values");
	}
	return result;
}

Dictionary RAHWriteTools::_settings_set_many(const Dictionary &p_args) {
	const Dictionary requested = p_args["settings"];
	if (requested.is_empty() || requested.size() > 128) {
		return Read::error("bad_argument", "settings must contain 1 to 128 entries");
	}
	Dictionary values, encoded;
	for (const KeyValue<Variant, Variant> &entry : requested) {
		Variant value = entry.value;
		Dictionary failure = _prepare_setting(entry.key, value, p_args.get("create", false));
		if (!failure.is_empty()) {
			failure["message"] = Read::safe_text(entry.key) + ": " + String(failure["message"]);
			return failure;
		}
		values[entry.key] = value;
		encoded[entry.key] = Read::encode(value);
	}
	ProjectSettings *settings = ProjectSettings::get_singleton();
	for (const KeyValue<Variant, Variant> &entry : values) {
		const String key = entry.key;
		settings_before[key] = settings->has_setting(key) ? settings->get_setting(key) : Variant();
		settings->set_setting(key, entry.value);
	}
	if (settings->save() != OK) {
		return Read::error("save_failed", "could not save project settings");
	}
	Dictionary result;
	result["values"] = encoded;
	return result;
}

namespace {
Dictionary check_destination(const String &p_input, String &r_path, bool p_replace = false) {
	Dictionary failure = Read::path(p_input, r_path);
	if (!failure.is_empty()) { return failure; }
	String parent;
	failure = Read::existing_path(r_path.get_base_dir(), parent, true);
	if (!failure.is_empty()) { return failure; }
	Ref<DirAccess> dir = DirAccess::create(DirAccess::ACCESS_RESOURCES);
	if (!r_path.get_file().is_valid_filename() || r_path.contains("/.") || dir->is_link(r_path) ||
			dir->is_link(r_path + ".uid") || dir->is_link(r_path + ".import")) {
		return Read::error("bad_path", "use a visible project file without links");
	}
	if (DirAccess::exists(r_path) || (!p_replace && (FileAccess::exists(r_path) || FileAccess::exists(r_path + ".uid") || FileAccess::exists(r_path + ".import")))) {
		return Read::error("conflict", "destination or sidecar already exists: " + r_path);
	}
	return Dictionary();
}

Dictionary batch_error(const String &p_field, int p_index, Dictionary p_error) {
	p_error["message"] = p_field + "[" + itos(p_index) + "]: " + String(p_error["message"]);
	Dictionary details = p_error["details"];
	details["index"] = p_index;
	return p_error;
}

Dictionary batch_items(const Dictionary &p_fields, const Array &p_required) {
	Dictionary item;
	item["type"] = "object";
	item["properties"] = p_fields;
	item["required"] = p_required;
	Dictionary list;
	list["type"] = "array";
	list["items"] = item;
	return list;
}

Dictionary batch_input(const String &p_input, const String &p_type, String &r_path) {
	Dictionary failure = Read::existing_path(p_input, r_path);
	if (!failure.is_empty()) { return failure; }
	if (!ClassDB::is_parent_class(ResourceLoader::get_resource_type(r_path), p_type)) {
		return Read::error("bad_argument", "expected " + p_type + " at " + r_path);
	}
	return Read::check_dependencies(r_path);
}

Dictionary save_bytes(const String &p_path, const PackedByteArray &p_bytes) {
	Ref<FileAccess> file = FileAccess::open(p_path, FileAccess::WRITE);
	if (file.is_null() || !file->store_buffer(p_bytes)) {
		return Read::error("save_failed", "could not write " + p_path);
	}
	file->close();
	Dictionary result;
	result["path"] = p_path;
	result["sha256"] = FileAccess::get_sha256(p_path);
	return result;
}
} // namespace

Dictionary RAHWriteTools::_scene_create(const Dictionary &p_args) {
	String path;
	Dictionary failure = check_destination(p_args["path"], path);
	if (!failure.is_empty()) { return failure; }
	const String type = p_args.get("type", "Node2D");
	const String name = p_args["name"];
	if (path.get_extension() != "tscn" || name.strip_edges().is_empty() || name.validate_node_name() != name ||
			(type != "Node" && type != "Node2D" && type != "Node3D" && type != "Control")) {
		return Read::error("bad_argument", "expected a .tscn, valid root name and Node, Node2D, Node3D or Control");
	}
	Node *root = Object::cast_to<Node>(ClassDB::instantiate(type));
	if (!root) { return Read::error("unsupported", "root class unavailable"); }
	root->set_name(name);
	Ref<PackedScene> scene;
	scene.instantiate();
	const Error packed = scene->pack(root);
	memdelete(root);
	if (packed != OK || EditorNode::get_singleton()->save_resource_with_error(scene, path) != OK) {
		return Read::error("save_failed", "could not create scene");
	}
	Dictionary result;
	result["path"] = path;
	return result;
}

Dictionary RAHWriteTools::_resource_create_many(const Dictionary &p_args) {
	const Array resources = p_args["resources"];
	if (resources.is_empty() || resources.size() > 64) {
		return Read::error("bad_argument", "resources must contain 1 to 64 entries");
	}
	HashSet<String> destinations;
	for (int i = 0; i < resources.size(); i++) {
		const Dictionary spec = resources[i];
		String path;
		Dictionary failure = check_destination(spec["path"], path);
		if (!failure.is_empty()) { return batch_error("resources", i, failure); }
		if (destinations.has(path.to_lower())) {
			return batch_error("resources", i, Read::error("conflict", "duplicate resource path: " + path));
		}
		destinations.insert(path.to_lower());
	}
	// Earlier saves are available to ResourceLoader. The outer write owns every file.
	Array created;
	for (int i = 0; i < resources.size(); i++) {
		Dictionary result = _resource_create(resources[i]);
		if (RAHRegistry::is_error(result)) { return batch_error("resources", i, result); }
		created.push_back(result);
	}
	Dictionary result;
	result["resources"] = created;
	return result;
}

Dictionary RAHWriteTools::_scene_build(const Dictionary &p_args) {
	String path;
	Dictionary failure = check_destination(p_args["path"], path);
	if (!failure.is_empty()) { return failure; }
	const Array nodes = p_args["nodes"];
	if (path.get_extension() != "tscn" || nodes.is_empty() || nodes.size() > 256) {
		return Read::error("bad_argument", "expected a new .tscn and 1 to 256 nodes");
	}
	// Keep the tree out of editor history until the whole description packs successfully.
	struct Tree {
		Node *root = nullptr;
		~Tree() { if (root) { memdelete(root); } }
	} tree;
	HashMap<String, Node *> by_path;
	for (int i = 0; i < nodes.size(); i++) {
		const Dictionary spec = nodes[i];
		const String name = spec["name"];
		const String parent = spec.get("parent", ".");
		const bool instance = spec.has("instance");
		auto reject = [i](const String &p_reason) {
			return batch_error("nodes", i, Read::error("bad_argument", p_reason));
		};
		if (name.is_empty() || name.strip_edges() != name || name.validate_node_name() != name || name.begins_with("%")) {
			return reject("invalid node name");
		}
		if (i == 0 && (instance || spec.has("parent"))) { return reject("root requires a type and no parent"); }
		if (i && !by_path.has(parent)) { return reject("parent must name an earlier node"); }
		if (instance == spec.has("type") || (instance && spec.has("script"))) {
			return reject("supply type and optional script, or instance");
		}
		const String address = i == 0 ? "." : parent == "." ? name : parent + "/" + name;
		if (by_path.has(address)) { return reject("duplicate sibling name"); }
		Node *node = nullptr;
		if (instance) {
			String source;
			failure = batch_input(spec["instance"], "PackedScene", source);
			if (!failure.is_empty()) { return batch_error("nodes", i, failure); }
			Ref<PackedScene> packed = ResourceLoader::load(source, "PackedScene");
			if (packed.is_null() || !(node = packed->instantiate(PackedScene::GEN_EDIT_STATE_INSTANCE))) {
				return reject("could not instantiate scene");
			}
		} else {
			failure = RAHNodeTools::_instantiate(spec["type"], node);
			if (!failure.is_empty()) { return batch_error("nodes", i, failure); }
		}
		node->set_name(name);
		if (i == 0) {
			tree.root = node;
		} else {
			by_path[parent]->add_child(node);
			node->set_owner(tree.root);
		}
		if (String(node->get_name()) != name) { return reject("node name conflicts with another child"); }
		by_path[address] = node;
		if (spec.has("script")) {
			String source;
			failure = batch_input(spec["script"], "Script", source);
			if (!failure.is_empty()) { return batch_error("nodes", i, failure); }
			Ref<Script> attached = RAHNodeTools::_load_attachment(source);
			if (attached.is_null() || !attached->is_valid() || attached->is_abstract() || attached->is_tool() ||
					!ClassDB::is_parent_class(node->get_class(), attached->get_instance_base_type())) {
				return reject("expected a valid, compatible non-tool script");
			}
			node->set_script(attached);
		}
		const Dictionary properties = spec.get("properties", Dictionary());
		if (properties.size() > 64) { return reject("at most 64 properties per node"); }
		Dictionary values;
		HashSet<String> refresh;
		// Let the saver assign paths. The Inspector treats resources in a closed scene as foreign.
		failure = _node_values(node, properties, String(), values, refresh);
		if (!failure.is_empty()) { return batch_error("nodes", i, failure); }
		for (const KeyValue<Variant, Variant> &entry : values) {
			bool valid = false;
			node->set(StringName(String(entry.key)), entry.value, &valid);
			if (!valid) { return reject("node rejected property: " + String(entry.key)); }
		}
	}
	Ref<PackedScene> scene;
	scene.instantiate();
	if (scene->pack(tree.root) != OK || EditorNode::get_singleton()->save_resource_with_error(scene, path) != OK) {
		return Read::error("save_failed", "could not save built scene");
	}
	Dictionary result;
	result["path"] = path;
	result["node_count"] = nodes.size();
	return result;
}

Dictionary RAHWriteTools::_save_source(const String &p_path, const Dictionary &p_args, const PackedByteArray &p_bytes) {
	// The caller has already compared the expected hash with the file.
	if (p_args.has("expected_sha256") && p_args["expected_sha256"] == Variant(String(p_args["source"]).sha256_text())) {
		Dictionary result;
		result["path"] = p_path;
		result["sha256"] = p_args["expected_sha256"];
		return result;
	}
	Dictionary change;
	change["path"] = p_path;
	change["source"] = p_args["source"];
	Dictionary failure = _prepare_reload(Array{ change });
	if (!failure.is_empty()) {
		return failure;
	}
	store.forget(p_path);
	return save_bytes(p_path, p_bytes);
}

Dictionary RAHWriteTools::_script_write(const Dictionary &p_args) {
	String path;
	const bool replace = p_args.has("expected_sha256");
	Dictionary failure = check_destination(p_args["path"], path, replace);
	if (!failure.is_empty()) { return failure; }
	const String source = p_args["source"];
	const PackedByteArray bytes = source.to_utf8_buffer();
	if (path.get_extension() != "gd" || bytes.is_empty() || bytes.size() > 1048576) {
		return Read::error("bad_argument", "expected a .gd script of 1 to 1048576 bytes");
	}
	if (replace) {
		const String hash = p_args["expected_sha256"];
		if (hash.length() != 64 || !FileAccess::exists(path) || FileAccess::get_sha256(path) != hash) {
			return Read::error("conflict", "script missing or changed. Read its sha256 with script_validate");
		}
		HashMap<String, ScriptEditorBase *> scripts;
		HashMap<String, ShaderEditor *> shaders;
		collect_editors(EditorNode::get_singleton(), scripts, shaders);
		if (scripts.has(path) && scripts[path]->is_unsaved()) { return Read::error("conflict", "script has unsaved edits"); }
	}
	failure = Read::check_source_literals(source, path);
	if (!failure.is_empty()) { return failure; }
	for (int i = 0; i < ScriptServer::get_language_count(); i++) {
		ScriptLanguage *language = ScriptServer::get_language(i);
		if (language->get_extension() != "gd") { continue; }
		List<ScriptLanguage::ScriptError> errors;
		if (!language->validate(source, path, nullptr, &errors)) {
			return Read::error("invalid_script", errors.is_empty() ? String("validation failed") :
					"line " + itos(errors.front()->get().line) + ": " + Read::safe_text(errors.front()->get().message));
		}
		return _save_source(path, p_args, bytes);
	}
	return Read::error("unsupported", "GDScript is unavailable");
}

Dictionary RAHWriteTools::_shader_write(const Dictionary &p_args) {
	String path;
	const bool replace = p_args.has("expected_sha256");
	Dictionary failure = check_destination(p_args["path"], path, replace);
	if (!failure.is_empty()) { return failure; }
	const String source = p_args["source"];
	const PackedByteArray bytes = source.to_utf8_buffer();
	if (path.get_extension() != "gdshader" || bytes.is_empty() || bytes.size() > 1048576) {
		return Read::error("bad_argument", "expected a .gdshader of 1 to 1048576 bytes");
	}
	if (replace) {
		const String hash = p_args["expected_sha256"];
		if (hash.length() != 64 || !FileAccess::exists(path) || FileAccess::get_sha256(path) != hash) {
			return Read::error("conflict", "shader missing or changed");
		}
		HashMap<String, ScriptEditorBase *> scripts;
		HashMap<String, ShaderEditor *> shaders;
		collect_editors(EditorNode::get_singleton(), scripts, shaders);
		if (shaders.has(path) && shaders[path]->is_unsaved()) { return Read::error("conflict", "shader has unsaved edits"); }
	}
	// Compile standalone source without resolving includes or invoking a GPU driver.
	if (source.contains("#")) { return Read::error("unsupported", "standalone shaders only, omit # directives"); }
	const String type = ShaderLanguage::get_shader_type(source);
	ShaderTypes *types = ShaderTypes::get_singleton();
	if (!types || !types->get_types().has(type)) { return Read::error("invalid_shader", "unknown or missing shader_type"); }
	RS::ShaderMode mode = RS::SHADER_SPATIAL;
	if (type == "canvas_item") { mode = RS::SHADER_CANVAS_ITEM; }
	if (type == "particles") { mode = RS::SHADER_PARTICLES; }
	if (type == "sky") { mode = RS::SHADER_SKY; }
	if (type == "fog") { mode = RS::SHADER_FOG; }
	ShaderLanguage::ShaderCompileInfo info;
	info.functions = types->get_functions(mode);
	info.render_modes = types->get_modes(mode);
	info.stencil_modes = types->get_stencil_modes(mode);
	info.shader_types = types->get_types();
	info.global_shader_uniform_type_func = [](const StringName &p_name) {
		return ShaderLanguage::DataType(RS::global_shader_uniform_type_get_shader_datatype(RS::get_singleton()->global_shader_parameter_get_type(p_name)));
	};
	ShaderLanguage compiler;
	if (compiler.compile(source, info) != OK) {
		return Read::error("invalid_shader", "line " + itos(compiler.get_error_line()) + ": " + Read::safe_text(compiler.get_error_text()));
	}
	Dictionary result = _save_source(path, p_args, bytes);
	result["shader_type"] = type;
	return result;
}

namespace {
constexpr int64_t MAX_CHUNK = 4194304;
constexpr int64_t MAX_TRANSFER = 67108864;

// Decodes canonical standard base64 of 1..4 MiB.
bool decode_chunk(const Variant &p_text, PackedByteArray &r_bytes) {
	if (p_text.get_type() != Variant::STRING) { return false; }
	const String text = p_text;
	const CharString data = text.utf8();
	if (!data.length() || data.length() % 4 || data.length() > 5592408) { return false; }
	r_bytes.resize(data.length() / 4 * 3);
	size_t length = 0;
	if (CryptoCore::b64_decode(r_bytes.ptrw(), r_bytes.size(), &length, (const uint8_t *)data.get_data(), data.length()) != OK ||
			!length || length > MAX_CHUNK || CryptoCore::b64_encode_str(r_bytes.ptr(), length) != text) {
		return false;
	}
	r_bytes.resize(length);
	return true;
}

bool valid_asset(const String &p_ext, const PackedByteArray &p_bytes) {
	const uint8_t *raw = p_bytes.ptr();
	const int64_t length = p_bytes.size();
	if (p_ext == "glb") {
		return rah_validate_glb(p_bytes);
	}
	if (p_ext == "ttf" || p_ext == "otf" || p_ext == "woff" || p_ext == "woff2") {
		if (length < 12 || !((p_ext == "ttf" && decode_uint32(raw) == 0x100) ||
				(p_ext == "otf" && !memcmp(raw, "OTTO", 4)) || (p_ext == "woff" && !memcmp(raw, "wOFF", 4)) ||
				(p_ext == "woff2" && !memcmp(raw, "wOF2", 4)))) {
			return false;
		}
		Ref<FontFile> font;
		font.instantiate();
		font->set_data(p_bytes);
		return font->get_face_count() > 0;
	}
	if (p_ext == "wav") {
		// The WAV importer can save an empty stream for a header without samples.
		if (length < 44 || memcmp(raw, "RIFF", 4) || memcmp(raw + 8, "WAVE", 4) || decode_uint32(raw + 4) != length - 8) { return false; }
		const Ref<AudioStreamWAV> stream = AudioStreamWAV::load_from_buffer(p_bytes, Dictionary());
		return stream.is_valid() && stream->get_mix_rate() > 0 && stream->get_length() > 0;
	}
	if (p_ext == "ogg") { return length > 35 && !memcmp(raw, "OggS", 4) && !memcmp(raw + 29, "vorbis", 6); }
	if (p_ext == "mp3") { return length > 10 && (!memcmp(raw, "ID3", 3) || (raw[0] == 0xff && (raw[1] & 0xe0) == 0xe0)); }
	Ref<Image> image;
	image.instantiate();
	if (p_ext == "png") { return image->load_png_from_buffer(p_bytes) == OK; }
	if (p_ext == "jpg" || p_ext == "jpeg") { return image->load_jpg_from_buffer(p_bytes) == OK; }
	if (p_ext == "webp") { return image->load_webp_from_buffer(p_bytes) == OK; }
	return false;
}

Dictionary import_bytes(const String &p_path, const PackedByteArray &p_bytes) {
	if (!valid_asset(p_path.get_extension().to_lower(), p_bytes)) {
		return Read::error("bad_argument", "invalid asset or unsupported format for this extension");
	}
	return save_bytes(p_path, p_bytes);
}
} // namespace

Dictionary RAHWriteTools::_asset_import(const Dictionary &p_args) {
	String path;
	Dictionary failure = check_destination(p_args["path"], path);
	if (!failure.is_empty()) { return failure; }
	PackedByteArray bytes;
	if (!decode_chunk(p_args["base64"], bytes)) {
		return Read::error("bad_argument", "expected canonical base64 of up to 4 MiB");
	}
	return import_bytes(path, bytes);
}

Dictionary RAHWriteTools::_asset_import_chunk(const Dictionary &p_args) {
	const Variant offset_v = p_args.get("offset", Variant());
	const Variant total_v = p_args.get("total_bytes", Variant());
	const Variant hash_v = p_args.get("sha256", Variant());
	const auto whole = [](const Variant &p_v) {
		return p_v.get_type() == Variant::INT || (p_v.get_type() == Variant::FLOAT && std::isfinite(double(p_v)) &&
				std::floor(double(p_v)) == double(p_v) && std::fabs(double(p_v)) <= double(MAX_TRANSFER));
	};
	if (!whole(offset_v) || !whole(total_v) || hash_v.get_type() != Variant::STRING) {
		return Read::error("bad_argument", "offset and total_bytes must be integers and sha256 a string");
	}
	const int64_t offset = offset_v;
	const int64_t total = total_v;
	const String hash = hash_v;
	if (offset == 0) {
		upload = ChunkUpload(); // Offset zero always drops any earlier transfer.
	}
	String path;
	Dictionary failure = check_destination(p_args["path"], path);
	if (!failure.is_empty()) { return failure; }
	if (total < 1 || total > MAX_TRANSFER) { return Read::error("bad_argument", "total_bytes must be 1 byte to 64 MiB"); }
	bool hex = hash.length() == 64;
	for (int i = 0; hex && i < 64; i++) {
		hex = is_digit(hash[i]) || (hash[i] >= 'a' && hash[i] <= 'f');
	}
	if (!hex) { return Read::error("bad_argument", "sha256 must be 64 lowercase hex digits"); }
	if (offset < 0) { return Read::error("bad_argument", "offset must be nonnegative"); }
	if (offset != 0 && (!upload.active || offset != upload.bytes.size() || path != upload.path || total != upload.total || hash != upload.sha256)) {
		Dictionary details;
		details["next_offset"] = upload.active ? Variant(upload.bytes.size()) : Variant(0);
		return Read::error("conflict", "chunk does not continue the current transfer. Resume at next_offset or restart at offset 0", details);
	}
	PackedByteArray chunk;
	if (!decode_chunk(p_args["base64"], chunk)) {
		return Read::error("bad_argument", "expected canonical base64 of up to 4 MiB");
	}
	if (chunk.size() > total - offset) { return Read::error("bad_argument", "chunk runs past total_bytes"); }
	if (offset == 0) {
		upload.active = true;
		upload.path = path;
		upload.total = total;
		upload.sha256 = hash;
	}
	upload.bytes.append_array(chunk);
	if (upload.bytes.size() < total) {
		Dictionary partial;
		partial["complete"] = false;
		partial["next_offset"] = upload.bytes.size();
		return partial;
	}
	const PackedByteArray bytes = upload.bytes;
	upload = ChunkUpload();
	unsigned char digest[32];
	if (CryptoCore::sha256(bytes.ptr(), bytes.size(), digest) != OK || String::hex_encode_buffer(digest, 32) != hash) {
		return Read::error("bad_argument", "sha256 does not match the uploaded bytes. Restart at offset 0");
	}
	Dictionary result = import_bytes(path, bytes);
	if (!RAHRegistry::is_error(result)) {
		result["complete"] = true;
		result["next_offset"] = total;
	}
	return result;
}

Dictionary RAHWriteTools::_export_preset_create(const Dictionary &p_args) {
	const Array filters = p_args.get("exclude_filter", Array());
	PackedStringArray patterns;
	if (filters.size() > 128) { return Read::error("bad_argument", "exclude_filter accepts up to 128 globs"); }
	for (const Variant &item : filters) {
		const String glob = item;
		if (glob.is_empty() || glob.length() > 256 || glob != glob.strip_edges() || glob.begins_with("/") ||
				glob.contains(":") || glob.contains("\\") || glob.contains(",") || glob.contains("\"") ||
				glob.split("/").has("..") || glob != glob.strip_escapes()) {
			return Read::error("bad_argument", "exclude_filter needs project-relative globs such as tests/*, without commas, quotes or parent segments");
		}
		patterns.push_back(glob);
	}
	String path;
	Dictionary failure = check_destination("res://export_presets.cfg", path);
	if (!failure.is_empty()) { return failure; }
	if (EditorExport::get_singleton()->get_export_preset_count()) {
		return Read::error("conflict", "presets already loaded. Reopen the project after reverting a preset");
	}
	const String preset = "[preset.0]\nname=\"Windows Desktop\"\nplatform=\"Windows Desktop\"\nrunnable=true\n"
			"export_filter=\"all_resources\"\ninclude_filter=\"\"\nexclude_filter=\"" + String(",").join(patterns) + "\"\nexport_path=\"\"\n"
			"\n[preset.0.options]\nbinary_format/embed_pck=false\nbinary_format/architecture=\"x86_64\"\n"
			"texture_format/s3tc_bptc=true\ntexture_format/etc2_astc=false\ncodesign/enable=false\napplication/modify_resources=false\n";
	return save_bytes(path, preset.to_utf8_buffer());
}

void RAHWriteTools::register_tools(RAHRegistry *p_registry) {
	_register_resource_tools(p_registry);
	Dictionary create;
	create["path"] = field("string", "", "New res:// file in an existing folder.");
	create["type"] = field("string", "Node2D", "Root class: Node, Node2D, Node3D or Control.");
	create["name"] = field("string", "", "Root node name.");
	register_tool(p_registry, "scene_create", "Create a new .tscn with a named root. Set application/run/main_scene separately with settings_set.", create, Array{ "path", "name" }, callable_mp(this, &RAHWriteTools::_scene_create));
	create.erase("name");
	create.erase("type");
	Dictionary map;
	map["type"] = "object";
	map["additionalProperties"] = true;
	Dictionary node;
	node["name"] = field("string", "", "Unique sibling name.");
	node["parent"] = field("string", ".", "Omit on root. Otherwise . or an earlier root-relative node path.");
	node["type"] = field("string", "", "Node class. Required unless instancing a child scene.");
	node["script"] = field("string", "", "Optional compatible non-tool script for a typed node.");
	node["instance"] = field("string", "", "Saved res:// child scene instead of type and script.");
	node["properties"] = map;
	create["nodes"] = batch_items(node, Array{ "name" });
	register_tool(p_registry, "scene_build", "Save a new .tscn from 1-256 nodes in parent-first order. First is the root. Up to 64 node_set_properties values per node. One transaction.", create, Array{ "path", "nodes" }, callable_mp(this, &RAHWriteTools::_scene_build));
	create.erase("nodes");

	Dictionary resource;
	resource["path"] = create["path"];
	resource["class"] = field("string", "", "Concrete Resource class.");
	resource["properties"] = map;
	Dictionary group;
	group["resources"] = batch_items(resource, Array{ "path", "class" });
	register_tool(p_registry, "resource_create_many", "Create 1-64 new .tres or .res files in one transaction. List dependencies first and use resource_create property encodings.", group, Array{ "resources" }, callable_mp(this, &RAHWriteTools::_resource_create_many));
	create["source"] = field("string", "", "UTF-8 GDScript source, up to 1 MiB.");
	create["expected_sha256"] = field("string", "", "Required for replacement. SHA-256 of the current source file.");
	register_tool(p_registry, "script_write", "Validate and save a sandbox .gd script. Creates by default. Supply expected_sha256 to replace. Project scripts can execute as your user.", create, Array{ "path", "source" }, callable_mp(this, &RAHWriteTools::_script_write), false, true);
	Dictionary shader = create.duplicate();
	shader["source"] = field("string", "", "Standalone shader source, up to 1 MiB. No # directives.");
	register_tool(p_registry, "shader_write", "Compile and save a standalone .gdshader. Supply expected_sha256 to replace. Returns sha256 and shader_type.", shader, Array{ "path", "source" }, callable_mp(this, &RAHWriteTools::_shader_write), false, true);
	create.erase("source");
	create.erase("expected_sha256");
	create["base64"] = field("string", "", "Canonical base64, up to 4 MiB decoded.");
	register_tool(p_registry, "asset_import", "Create and import PNG, JPEG, WebP, WAV, Ogg Vorbis, MP3, TTF, OTF, WOFF, WOFF2 or a self-contained GLB 2 model (embedded PNG/JPEG textures allowed). No host paths or overwrites.", create, Array{ "path", "base64" }, callable_mp(this, &RAHWriteTools::_asset_import));
	create["base64"] = field("string", "", "Canonical base64 of this chunk, up to 4 MiB decoded.");
	create["offset"] = field("integer", 0, "Byte offset of this chunk. 0 starts or restarts the transfer; later chunks continue at next_offset.");
	create["total_bytes"] = field("integer", 0, "Full asset size, 1 byte to 64 MiB.");
	create["sha256"] = field("string", "", "Lowercase SHA-256 of the full asset bytes.");
	register_tool(p_registry, "asset_import_chunk", "Upload an asset_import asset of up to 64 MiB in contiguous chunks. Returns complete=false and next_offset until the last chunk, which verifies sha256 and imports in one transaction.", create, Array{ "path", "base64", "offset", "total_bytes", "sha256" }, callable_mp(this, &RAHWriteTools::_asset_import_chunk));
	create.erase("offset");
	create.erase("total_bytes");
	create.erase("sha256");
	Dictionary preset;
	Dictionary exclusions = field("array", Array(), "Optional project-relative globs, e.g. tests/* and tools/*.");
	exclusions["items"] = field("string", "", "One exclusion pattern.");
	preset["exclude_filter"] = exclusions;
	register_tool(p_registry, "export_preset_create", "Create a first unsigned Windows Desktop x86_64 preset with a separate pack. Refuses existing configuration.", preset, Array(), callable_mp(this, &RAHWriteTools::_export_preset_create));

	Dictionary props;
	props["key"] = field("string", "", "Project setting key, including its section.");
	Dictionary setting_value;
	setting_value["description"] = "JSON-native or {type,text}; null erases a setting.";
	setting_value["additionalProperties"] = true;
	props["value"] = setting_value;
	props["create"] = field("boolean", false, "Permit a new setting key.");
	register_tool(p_registry, "settings_set", "Set or erase a sandbox project setting and save project.godot through the transaction pipeline.", props, Array{ "key", "value" }, callable_mp(this, &RAHWriteTools::_settings_set));
	props.erase("key");
	props.erase("value");
	props["settings"] = map;
	register_tool(p_registry, "settings_set_many", "Set 1-128 project setting keys in one save and transaction. Use settings_set values, including null to erase. Set create to allow new keys.", props, Array{ "settings" }, callable_mp(this, &RAHWriteTools::_settings_set_many));
	props.clear();
	props["path"] = field("string", "", "Scene res:// path.");
	register_tool(p_registry, "scene_open", "Open an explicit scene in the editor; no files are saved.", props, Array{ "path" }, callable_mp(this, &RAHWriteTools::_scene_open));
	register_tool(p_registry, "scene_save", "Save an open scene through the editor, without dialogs, returning real save errors. Modified external resources are also saved.", props, Array{ "path" }, callable_mp(this, &RAHWriteTools::_scene_save));
	register_tool(p_registry, "scene_list_open", "List open scenes, the current tab and unsaved state.", Dictionary(), Array(), callable_mp(this, &RAHWriteTools::_scene_list_open), true);
	props["discard"] = field("boolean", false, "Discard unsaved scene edits when closing.");
	register_tool(p_registry, "scene_close", "Close an explicit scene; unsaved edits require discard=true.", props, Array{ "path" }, callable_mp(this, &RAHWriteTools::_scene_close), false, true);
	props.clear();
	props["scene"] = field("string", "", "Explicit scene res:// path.");
	register_tool(p_registry, "editor_history", "Read this scene's editor action names and zero-based current position, plus global history and the nodes selected in the editor (sorted scene-relative paths; empty unless this is the scene being edited). File transactions are separate durable undo.", props, Array{ "scene" }, callable_mp(this, &RAHWriteTools::_editor_history), true);
	props["save"] = field("boolean", true, "Save after editing; false leaves unsaved editor state.");
	props["resource"] = field("string", "", "Optional .tres/.res whose inspector history to undo/redo and save; scene remains the explicit scene context.");
	register_tool(p_registry, "editor_undo", "Undo one scene editor action, then save by default. transaction_revert instead restores exact file bytes and reloads scenes.", props, Array{ "scene" }, callable_mp(this, &RAHWriteTools::_editor_undo));
	register_tool(p_registry, "editor_redo", "Redo one scene editor action, then save by default.", props, Array{ "scene" }, callable_mp(this, &RAHWriteTools::_editor_redo));
	props.erase("resource");
	props["node"] = field("string", ".", "Relative node path, root is '.'.");
	props["property"] = field("string", "", "Existing writable property name.");
	Dictionary value;
	value["description"] = "JSON-native, {type,text} with objects disabled, {resource: path}, {new: class, properties?: map}, or null.";
	value["additionalProperties"] = true;
	props["value"] = value;
	register_tool(p_registry, "node_set_property", "Set a property through the scene's editor undo history; save by default. Refuse unknown/read-only properties and incompatible values.", props, Array{ "scene", "node", "property", "value" }, callable_mp(this, &RAHWriteTools::_node_set_property));
	Dictionary batch = props.duplicate();
	batch.erase("property");
	batch.erase("value");
	Dictionary fields;
	fields["type"] = "object";
	fields["additionalProperties"] = true;
	fields["description"] = "1 to 64 property names and values, in application order. Use node_set_property value encoding.";
	batch["properties"] = fields;
	register_tool(p_registry, "node_set_properties", "Validate all properties on one node, then apply in one inspector undo action and save once. Returns actual values.", batch, Array{ "scene", "node", "properties" }, callable_mp(this, &RAHWriteTools::_node_set_properties));
	props.erase("save");
	props.erase("value");
	register_tool(p_registry, "node_get_property", "Read a live property from an already-open scene, including unsaved edits.", props, Array{ "scene", "node", "property" }, callable_mp(this, &RAHWriteTools::_node_get_property), true);
	props.clear();
	Dictionary paths = field("array", Array(), "Scene/resource res:// paths or res://project.godot.");
	Dictionary items;
	items["type"] = "string";
	paths["items"] = items;
	props["paths"] = paths;
	register_tool(p_registry, "check_invariants", "Reload resources uncached, check scene structure/dependencies and stable serialization. UID attributes vary outside res://; binary comparison uses repeated temporary saves. Project @tool code may execute.", props, Array{ "paths" }, callable_mp(this, &RAHWriteTools::_check_invariants), true);
	props.clear();
	props["limit"] = field("integer", 50, "Newest-first page size, 1-1000.");
	props["offset"] = field("integer", 0, "Non-negative page offset.");
	register_tool(p_registry, "transaction_list", "List durable workspace file transactions, newest first; survives sandbox restarts.", props, Array(), callable_mp(this, &RAHWriteTools::_transaction_list), true);
	props.clear();
	props["id"] = field("integer", 0, "Revert this transaction; later overlapping writes conflict unless cascade=true.");
	props["to"] = field("integer", -1, "Roll back every transaction after this id; zero restores the session starting bytes. Exactly one of id/to.");
	props["cascade"] = field("boolean", false, "Also revert later overlapping writes, dependents and deletions needed to restore scripts, scenes and resources, newest first; id only.");
	props["discard"] = field("boolean", false, "Permit overwriting pending edits to affected open scenes and external resources.");
	register_tool(p_registry, "transaction_revert", "Restore exact file bytes from the content store and reload affected scenes, clearing their editor history. The revert is itself a new transaction.", props, Array(), callable_mp(this, &RAHWriteTools::_transaction_revert), false, true);
	if (OS::get_singleton()->get_environment("RAH_TEST_TOOLS") == "1") {
		props.clear();
		props["path"] = field("string", "", "Existing .tscn to deliberately corrupt; pipeline must roll back.");
		register_tool(p_registry, "rah_test_corrupt", "Test-only forced invalid scene write, guarded by RAH_TEST_TOOLS=1.", props, Array{ "path" }, callable_mp(this, &RAHWriteTools::_test_corrupt), false, true);
		props["path"] = field("string", "", "Workspace res:// file path.");
		props["text"] = field("string", "", "UTF-8 text, or standard base64 when base64=true.");
		props["base64"] = field("boolean", false, "Decode text as standard base64 bytes.");
		props["delete"] = field("boolean", false, "Delete the file instead of writing.");
		props["sleep_ms"] = field("integer", 0, "Block the main thread after writing or deleting, 0-60000 ms.");
		register_tool(p_registry, "rah_test_write", "Test-only workspace file create, modify or delete.", props, Array{ "path", "text" }, callable_mp(this, &RAHWriteTools::_test_write), false, true);
		props.clear();
		props["point"] = field("string", "", "after_handler, after_dock, disturb_restore, or clear to disarm all.");
		register_tool(p_registry, "rah_test_inject", "Test-only one-shot failure injection for the next write call, guarded by RAH_TEST_TOOLS=1.", props, Array{ "point" }, callable_mp(this, &RAHWriteTools::_test_inject), true);
	}
}
