/**************************************************************************/
/*  rah_live.cpp                                                          */
/**************************************************************************/
/*  Redot Application Harness (RAH). MIT License. See LICENSE.            */
/**************************************************************************/

#include "rah_live.h"

#include "rah_call_context.h"
#include "rah_invariant_checker.h"
#include "rah_read_support.h"
#include "rah_registry.h"
#include "rah_tile_tools.h"

#include "core/config/project_settings.h"
#include "core/input/input.h"
#include "core/io/file_access.h"
#include "core/io/resource.h"
#include "core/io/resource_loader.h"
#include "core/object/script_language.h"
#include "editor/editor_node.h"
#include "editor/editor_undo_redo_manager.h"
#include "editor/file_system/editor_file_system.h"
#include "scene/gui/dialogs.h"
#include "scene/gui/line_edit.h"
#include "scene/gui/popup.h"
#include "scene/gui/text_edit.h"
#include "scene/main/scene_tree.h"
#include "scene/main/viewport.h"
#include "scene/main/window.h"
#include "scene/resources/packed_scene.h"

#ifdef WINDOWS_ENABLED
#include <windows.h>
#include <bcrypt.h>
#endif

using Read = RAHReadSupport;

bool RAHLive::active = false;
int RAHLive::commits = 0;
HashSet<int> RAHLive::touched_histories;
int RAHLive::saves = 0;
HashMap<int, HashMap<uint64_t, double>> RAHLive::owned;
int RAHLive::epoch = 0;
ObjectID RAHLive::observed;
bool RAHLive::test_track = false;
RAHLive::HistoryState RAHLive::test_before_state;
bool RAHLive::test_before_unsaved = false;

namespace {

struct Entry {
	const char *name;
	RAHLive::Kind kind;
	const char *scene_key;
	bool objects; // Reads or edits objects of a scene, so a @tool script in that scene refuses the call.
};

// script_validate is not here: the script language's validator parses and preloads project scripts, which is project code.
// M6C-D39: every core tool live mode runs. A tool that is not here is refused, so a new tool is live only by being
// added to this table (and tests/test_rah_live.h checks each descriptor against it). Live mode never runs project code
// and never loads from disk: the tools that open scripts, instance scenes, instantiate a scene to ask it something or
// load a resource file are not here (refused as project_code), and the tools that are here refuse a scene that holds a
// @tool script, a value that would load or instantiate an object, and a resource that is not already in the open scene.
const Entry ENTRIES[] = {
	// Reads of the editor and the project (the file reads see saved files, not the live edits).
	{ "scene_list_open", RAHLive::READ, "", false },
	{ "editor_history", RAHLive::READ, "", false },
	{ "node_get_property", RAHLive::READ, "", true },
	{ "property_list", RAHLive::READ, "scene", true },
	{ "animation_keys", RAHLive::READ, "", true },
	{ "sprite_frames_info", RAHLive::READ, "", true },
	{ "sprite_art_preview", RAHLive::READ, "", true },
	{ "tileset_info", RAHLive::READ, "", true },
	{ "tilemap_cells", RAHLive::READ, "", true },
	{ "project_info", RAHLive::READ, "", false },
	{ "settings_get", RAHLive::READ, "", false },
	{ "class_docs", RAHLive::READ, "", false }, // Built-in classes only; a project's script class is refused as project_code.
	{ "file_list", RAHLive::READ, "", false },
	{ "scene_read", RAHLive::READ, "", false }, // A scene the editor already holds in its resource cache; never a load from disk.
	{ "guide", RAHLive::READ, "", false },
	{ "known_issues", RAHLive::READ, "", false },
	// The bridge asks host_info whether this editor can run live calls; the bridge never forwards the tool.
	{ "host_info", RAHLive::READ, "", false },
	// Scene edits: one action each, on the open, current scene.
	{ "node_add", RAHLive::WRITE, "scene", true },
	{ "node_rename", RAHLive::WRITE, "scene", true },
	{ "node_reparent", RAHLive::WRITE, "scene", true },
	{ "node_delete", RAHLive::WRITE, "scene", true },
	{ "node_duplicate", RAHLive::WRITE, "scene", true },
	{ "node_change_type", RAHLive::WRITE, "scene", true },
	{ "node_set_property", RAHLive::WRITE, "scene", true },
	{ "resource_set_property", RAHLive::WRITE, "path", true },
	{ "animation_key_insert", RAHLive::WRITE, "scene", true },
	{ "animation_key_delete", RAHLive::WRITE, "scene", true },
	{ "animation_key_move", RAHLive::WRITE, "scene", true },
	{ "sprite_art_create_sibling", RAHLive::WRITE, "scene", true },
	{ "sprite_art_convert", RAHLive::WRITE, "scene", true },
	{ "sprite_frames_add_from_sheet", RAHLive::WRITE, "scene", true },
	{ "sprite_frames_animation_add", RAHLive::WRITE, "scene", true },
	{ "sprite_frames_animation_set", RAHLive::WRITE, "scene", true },
	{ "tileset_atlas_add", RAHLive::WRITE, "path", true },
	{ "tileset_atlas_set_property", RAHLive::WRITE, "path", true },
	{ "tileset_tiles_auto", RAHLive::WRITE, "path", true },
	{ "tileset_tiles_create", RAHLive::WRITE, "path", true },
	{ "tileset_tiles_remove", RAHLive::WRITE, "path", true },
	{ "tileset_alternative_create", RAHLive::WRITE, "path", true },
	{ "tilemap_paint", RAHLive::WRITE, "scene", true },
	{ "tilemap_paint_terrain", RAHLive::WRITE, "scene", true },
	// M6C-D42: one step of an action a live call made.
	{ "editor_undo", RAHLive::HISTORY, "scene", true },
	{ "editor_redo", RAHLive::HISTORY, "scene", true },
};

String refusal_reason(const String &p_tool, bool p_core) {
	if (!p_core) {
		return "addon";
	}
	if (p_tool.begins_with("file_") || p_tool == "node_save_branch" || p_tool == "resource_create" || p_tool == "import_set_options" ||
			p_tool == "scene_build" || p_tool == "resource_create_many" || p_tool == "settings_set_many" ||
			p_tool == "settings_set" || p_tool == "project_export" || p_tool == "addons_manifest_save" || p_tool == "addons_manifest_pin" ||
			p_tool == "addons_adapter_save") {
		return "files";
	}
	if (p_tool == "scene_save") {
		return "save";
	}
	// These open or run project code, or load a file to answer: the sandbox does that, then hands the work off.
	// M6D-D15: adapter drafting, recording and verification run the add-on's code in the sandbox and its replay editor.
	if (p_tool == "config_warnings" || p_tool == "resource_read" || p_tool == "node_instance" || p_tool == "node_attach_script" || p_tool == "node_detach_script" || p_tool == "script_validate" ||
			p_tool == "addons_adapter_draft" || p_tool == "addons_adapter_record" || p_tool == "addons_adapter_verify") {
		return "project_code";
	}
	return "not_live";
}

String refusal_message(const String &p_tool, const String &p_reason) {
	if (p_reason == "addon") {
		return p_tool + " is not a core editing tool; live mode runs core editing tools only";
	}
	if (p_reason == "files") {
		return p_tool + " changes files; live mode edits only the open scene, so use the sandbox and hand the work off";
	}
	if (p_reason == "save") {
		return "live mode never saves; the person saves the scene";
	}
	if (p_reason == "project_code") {
		return p_tool + " can run project @tool code or opens scripts, scenes or files; live mode never does, so use the sandbox and hand the work off";
	}
	return p_tool + " is not a live tool; use the sandbox";
}

Dictionary refusal(const String &p_code, const String &p_reason, const String &p_message, const Dictionary &p_extra = Dictionary()) {
	Dictionary details = p_extra.duplicate();
	details["reason"] = p_reason;
	return Read::error(p_code, p_message, details);
}

Dictionary reply_error(Dictionary p_out, const Dictionary &p_error) {
	p_out["error"] = p_error.get("message", "tool error");
	if (p_error.has("details")) {
		p_out["details"] = p_error["details"];
	}
	return p_out;
}

EditorUndoRedoManager *manager() {
	return EditorNode::get_singleton() ? EditorUndoRedoManager::get_singleton() : nullptr;
}

// The first reason a visible window, or one inside it, says the person is in the middle of something: "" when none.
// Every window is looked at, the editor's own and a floating one (a detached Script Editor, a dialog), not only the root.
String window_busy(Window *p_window, bool p_root, String &r_message) {
	if (!p_window->is_visible()) {
		return String();
	}
	// A tooltip is a popup the pointer passes through; it never blocks anything.
	const bool passthrough = p_window->get_flag(Window::FLAG_MOUSE_PASSTHROUGH);
	if (!p_root && !passthrough && (Object::cast_to<AcceptDialog>(p_window) || Object::cast_to<Popup>(p_window) || p_window->is_exclusive())) {
		r_message = "a dialog or menu is open in the editor";
		return "dialog";
	}
	if (p_window->gui_is_dragging()) {
		r_message = "the person is dragging something in the editor";
		return "drag";
	}
	Control *focus = p_window->has_focus() ? p_window->gui_get_focus_owner() : nullptr;
	if (focus && (Object::cast_to<LineEdit>(focus) || Object::cast_to<TextEdit>(focus))) {
		r_message = "the person is typing in a text field";
		return "text_focus";
	}
	return String();
}

String windows_busy(Node *p_node, bool p_root, String &r_message) {
	if (Window *window = Object::cast_to<Window>(p_node)) {
		const String reason = window_busy(window, p_root, r_message);
		if (!reason.is_empty()) {
			return reason;
		}
		if (!window->is_visible()) {
			return String(); // Nothing below a hidden window is on screen.
		}
	}
	for (int i = 0; i < p_node->get_child_count(true); i++) {
		const String reason = windows_busy(p_node->get_child(i, true), false, r_message);
		if (!reason.is_empty()) {
			return reason;
		}
	}
	return String();
}

bool runs_project_code(Object *p_object) {
	if (!p_object) {
		return false;
	}
	const Ref<Script> script = p_object->get_script();
	return script.is_valid() && script->is_tool();
}

// Looks through a scene's nodes and the resources they store (properties, arrays and dictionaries of them) for an object
// that runs a @tool script, or, when p_address is not empty, for the built-in resource that has that path. Properties
// are read only from objects that have no @tool script, so the scan itself never runs project code.
Dictionary scan_scene(Node *p_root, const String &p_address, Ref<Resource> *r_found) {
	HashSet<ObjectID> seen;
	Vector<Object *> pending;
	pending.push_back(p_root);
	int budget = 20000;
	const auto push = [&](const Variant &p_value, auto &&p_self, int p_depth) -> void {
		if (p_depth > 8) {
			return;
		}
		if (p_value.get_type() == Variant::OBJECT) {
			Object *object = p_value.get_validated_object();
			if (Object::cast_to<Resource>(object)) {
				pending.push_back(object);
			}
		} else if (p_value.get_type() == Variant::ARRAY) {
			for (const Variant &item : Array(p_value)) {
				p_self(item, p_self, p_depth + 1);
			}
		} else if (p_value.get_type() == Variant::DICTIONARY) {
			const Dictionary dictionary = p_value;
			for (const Variant &key : dictionary.keys()) {
				p_self(key, p_self, p_depth + 1);
				p_self(dictionary[key], p_self, p_depth + 1);
			}
		}
	};
	while (!pending.is_empty()) {
		Object *object = pending[pending.size() - 1];
		pending.resize(pending.size() - 1);
		if (seen.has(object->get_instance_id())) {
			continue;
		}
		seen.insert(object->get_instance_id());
		if (--budget < 0) {
			return refusal("unsupported", "project_code", "the scene is too large to check for @tool scripts; use the sandbox and hand the work off");
		}
		if (runs_project_code(object)) {
			String where;
			if (Node *node = Object::cast_to<Node>(object)) {
				where = node == p_root ? String(".") : String(p_root->get_path_to(node));
			} else if (Resource *resource = Object::cast_to<Resource>(object)) {
				where = resource->get_path();
			}
			return refusal("unsupported", "project_code", "the scene holds a @tool script (" + Read::safe_text(where) + "); live mode never runs project code, so edit this scene in the sandbox and hand the work off");
		}
		if (Resource *resource = Object::cast_to<Resource>(object)) {
			if (r_found && !p_address.is_empty() && resource->get_path() == p_address) {
				*r_found = Ref<Resource>(resource);
				return Dictionary();
			}
		}
		if (Node *node = Object::cast_to<Node>(object)) {
			for (int i = 0; i < node->get_child_count(true); i++) {
				pending.push_back(node->get_child(i, true));
			}
		}
		List<PropertyInfo> properties;
		object->get_property_list(&properties);
		for (const PropertyInfo &info : properties) {
			if ((info.type == Variant::OBJECT || info.type == Variant::ARRAY || info.type == Variant::DICTIONARY) && (info.usage & PROPERTY_USAGE_STORAGE)) {
				push(object->get(info.name), push, 0);
			}
		}
	}
	return Dictionary();
}

} // namespace

// What a call found before it ran; the guard compares the editor with it afterwards.
struct RAHLive::Snapshot {
	Vector<int> ids; // The global, remote and every open scene's history.
	Vector<HistoryState> states;
	Vector<bool> unsaved; // Whether each history was unsaved, in the same order as ids.
	int index = -1; // The current scene tab, or -1 when a call names no scene.
	int scene_history = EditorUndoRedoManager::INVALID_HISTORY;
	String path;
	HashMap<String, String> files; // sha256 of every file a call could touch, as it was before the call.
	Array ownership;
	ObjectID root;
	bool selection_known = false;
	Vector<ObjectID> selection;
};

RAHLive::Policy RAHLive::policy(const String &p_tool, bool p_core) {
	Policy result;
	if (p_core) {
		for (const Entry &entry : ENTRIES) {
			if (p_tool == entry.name) {
				result.kind = entry.kind;
				result.scene_key = entry.scene_key;
				result.scene_objects = entry.objects;
				return result;
			}
		}
	}
	result.reason = refusal_reason(p_tool, p_core);
	return result;
}

Array RAHLive::contexts(const String &p_tool) {
	Array result{ "data", "gpu" };
	if (policy(p_tool, true).kind != REFUSED) {
		result.push_back("live");
	}
	return result;
}

PackedStringArray RAHLive::allowed_tools() {
	PackedStringArray names;
	for (const Entry &entry : ENTRIES) {
		names.push_back(entry.name);
	}
	names.sort();
	return names;
}

bool RAHLive::in_live_call() {
	return active;
}

Dictionary RAHLive::disk_write_blocked() {
	if (!active) {
		return Dictionary();
	}
	return refusal("edit_failed", "disk_write", "a live call never writes files; the person saves");
}

Dictionary RAHLive::object_value_blocked() {
	if (!active) {
		return Dictionary();
	}
	return refusal("unsupported", "object_value", "live mode never loads or instantiates an object from a value (a resource path, a new resource, or text that builds one); change that property in the sandbox and hand the work off");
}

Dictionary RAHLive::external_blocked(const String &p_address) {
	return refusal("unsupported", "external_resource", "live mode reads and edits resources built into an open scene only, not " + Read::safe_text(p_address));
}

Dictionary RAHLive::scripted_blocked(Object *p_object) {
	if (!active || !runs_project_code(p_object)) {
		return Dictionary();
	}
	return refusal("unsupported", "project_code", "the object runs a @tool script; live mode never runs project code, so use the sandbox and hand the work off");
}

Dictionary RAHLive::cached_resource(const String &p_path, Ref<Resource> &r_resource) {
	r_resource = Ref<Resource>();
	if (!active) {
		return Dictionary();
	}
	// The editor's own cache holds what the person has open; a hit is read, never loaded or reloaded from disk.
	r_resource = ResourceCache::get_ref(p_path);
	if (r_resource.is_null()) {
		return refusal("unsupported", "not_cached", "live mode reads only what the editor already holds loaded, never a file from disk; the person opens the scene, or use the sandbox");
	}
	return Dictionary();
}

Dictionary RAHLive::project_code_blocked(const String &p_tool, const String &p_reason) {
	return refusal("unsupported", "project_code", p_tool + ": " + p_reason + "; live mode never runs project code or opens project scripts, so use the sandbox and hand the work off");
}

Dictionary RAHLive::instance_blocked(Node *p_node) {
	if (!active || !p_node) {
		return Dictionary();
	}
	// Copying a node that is an instance of a scene asks the resource loader for that scene file; so does any instance below.
	Vector<Node *> pending;
	pending.push_back(p_node);
	int budget = 20000;
	while (!pending.is_empty()) {
		Node *node = pending[pending.size() - 1];
		pending.resize(pending.size() - 1);
		if (--budget < 0) {
			return refusal("unsupported", "project_code", "the nodes are too many to check for scene instances; use the sandbox and hand the work off");
		}
		if (!node->get_scene_file_path().is_empty()) {
			return refusal("unsupported", "project_code", "the nodes include an instance of another scene (" + Read::safe_text(node->get_scene_file_path()) + "); copying it loads the scene file, which live mode never does, so duplicate it in the sandbox and hand the work off");
		}
		for (int i = 0; i < node->get_child_count(true); i++) {
			pending.push_back(node->get_child(i, true));
		}
	}
	return Dictionary();
}

Dictionary RAHLive::uncached_blocked(const String &p_path) {
	if (!active || ResourceCache::has(p_path)) {
		return Dictionary();
	}
	return refusal("unsupported", "not_cached", "live mode reads only what the editor already holds loaded, never a file from disk; the person opens the scene, or use the sandbox");
}

bool RAHLive::text_builds_object(const String &p_text) {
	// VariantParser builds an object from Object(...) and asks the resource loader for the Resource forms.
	return p_text.contains("Object") || p_text.contains("Resource");
}

Dictionary RAHLive::project_code_in(Node *p_root) {
	return p_root ? scan_scene(p_root, String(), nullptr) : Dictionary();
}

Dictionary RAHLive::scene_resource(Node *p_root, const String &p_address, Ref<Resource> &r_resource) {
	r_resource = Ref<Resource>();
	Dictionary failure = p_root ? scan_scene(p_root, p_address, &r_resource) : Dictionary();
	if (!failure.is_empty()) {
		return failure;
	}
	if (r_resource.is_null()) {
		return refusal("not_found", "not_in_scene", "the resource is not built into the live scene: " + Read::safe_text(p_address));
	}
	return Dictionary();
}

Dictionary RAHLive::texture_blocked(const String &p_path) {
	if (!active) {
		return Dictionary();
	}
	// An imported image only: an imported texture never runs a script, while a .tres (or a scene) could.
	if (!ResourceLoader::is_imported(p_path) || !ClassDB::is_parent_class(ResourceLoader::get_resource_type(p_path), "Texture2D")) {
		return refusal("unsupported", "object_value", "live mode loads imported images only, not " + Read::safe_text(p_path));
	}
	return Dictionary();
}

String RAHLive::classify_commit(const HistoryState &p_before, const HistoryState &p_after, int p_commits) {
	// The history's own numbers decide: a tool may group several editor actions into one (node_add does, in a sub-history
	// whose commits are announced too), so the announcements only tell a merge from no action at all.
	// A merge leaves exists, version and undo unchanged, and clears any replaceable live-owned redo branch (redo -> 0).
	if (p_before.exists == p_after.exists && p_before.version == p_after.version && p_before.undo == p_after.undo) {
		if (p_commits > 0 && (p_after.redo == p_before.redo || p_after.redo == 0)) {
			return "merged";
		}
		return p_before.redo == p_after.redo ? String() : String("multiple_actions");
	}
	if (p_after.version == p_before.version + 1 && p_after.undo == p_before.undo + 1) {
		return String();
	}
	return "multiple_actions";
}

String RAHLive::classify_step(const HistoryState &p_before, const HistoryState &p_after, bool p_redo) {
	if (p_before == p_after) {
		return String();
	}
	const int direction = p_redo ? 1 : -1;
	if (p_after.version == p_before.version + direction && p_after.undo == p_before.undo + direction && p_after.redo == p_before.redo - direction) {
		return String();
	}
	return "multiple_actions";
}

// Every string in the arguments, however deep, that names an existing file (a "res://scene.tscn::Id" address names its
// file). Lists and dictionaries are walked, so a path inside a nested argument is watched like a top-level one.
void RAHLive::_collect_paths(const Variant &p_value, HashSet<String> &r_paths, int p_depth, int &r_budget) {
	if (p_depth > 16 || --r_budget < 0) {
		return;
	}
	if (p_value.get_type() == Variant::STRING) {
		const String text = String(p_value).get_slice("::", 0);
		String resolved;
		if (!text.is_empty() && text.length() < 1024 && Read::existing_path(text, resolved).is_empty() && FileAccess::exists(resolved)) {
			r_paths.insert(resolved);
		}
	} else if (p_value.get_type() == Variant::ARRAY) {
		for (const Variant &item : Array(p_value)) {
			_collect_paths(item, r_paths, p_depth + 1, r_budget);
		}
	} else if (p_value.get_type() == Variant::DICTIONARY) {
		const Dictionary dictionary = p_value;
		for (const Variant &key : dictionary.keys()) {
			_collect_paths(key, r_paths, p_depth + 1, r_budget);
			_collect_paths(dictionary[key], r_paths, p_depth + 1, r_budget);
		}
	}
}

#ifdef BCRYPT_SHA256_ALG_HANDLE
// The Windows SHA-256 provider can use CPU acceleration. Keep the same digest
// as FileAccess and stream the entire file at both boundaries of each call.
String RAHLive::_windows_sha256(const String &p_path) {
	const Ref<FileAccess> file = FileAccess::open(p_path, FileAccess::READ);
	BCRYPT_HASH_HANDLE hash = nullptr;
	if (file.is_null() || BCryptCreateHash(BCRYPT_SHA256_ALG_HANDLE, &hash, nullptr, 0, nullptr, 0, 0) != 0) {
		return String();
	}
	String result;
	uint8_t buffer[65536];
	while (true) {
		const uint64_t count = file->get_buffer(buffer, sizeof(buffer));
		if (count > sizeof(buffer) || (count && BCryptHashData(hash, buffer, ULONG(count), 0) != 0)) {
			break;
		}
		if (count < sizeof(buffer)) {
			uint8_t digest[32];
			if (file->get_error() == ERR_FILE_EOF && BCryptFinishHash(hash, digest, sizeof(digest), 0) == 0) {
				result = String::hex_encode_buffer(digest, sizeof(digest));
			}
			break;
		}
	}
	BCryptDestroyHash(hash);
	return result;
}
#endif

String RAHLive::_file_stamp(const String &p_path) {
	if (!FileAccess::exists(p_path)) {
		return "<absent>";
	}
#ifdef BCRYPT_SHA256_ALG_HANDLE
	const String digest = _windows_sha256(p_path);
	if (!digest.is_empty()) {
		return digest;
	}
#endif
	return FileAccess::get_sha256(p_path);
}

bool RAHLive::_files_changed(const HashMap<String, String> &p_before) {
	for (const KeyValue<String, String> &file : p_before) {
		if (_file_stamp(file.key) != file.value) {
			return true;
		}
	}
	return false;
}

static void collect_state_dependencies(const Ref<SceneState> &p_state, const String &p_self, PackedStringArray &r_paths) {
	if (p_state.is_null()) {
		return;
	}
	const auto add_dep = [&](const String &p_dep) {
		const String file = p_dep.get_slice("::", 0);
		if (file.is_empty() || file == p_self) {
			return;
		}
		const Variant safe = Read::resource_path(file);
		if (safe.get_type() == Variant::STRING && !r_paths.has(safe)) {
			r_paths.push_back(safe);
		}
	};
	const Ref<SceneState> base = p_state->get_base_scene_state();
	if (base.is_valid()) {
		add_dep(base->get_path());
	}
	const auto collect_variant = [&](const Variant &p_value, const auto &p_self_fn, int p_depth) -> void {
		if (p_depth > 16) {
			return;
		}
		if (p_value.get_type() == Variant::OBJECT) {
			const Resource *res = Object::cast_to<Resource>(p_value.get_validated_object());
			if (res && !res->get_path().is_empty()) {
				add_dep(res->get_path());
			}
		} else if (p_value.get_type() == Variant::ARRAY) {
			for (const Variant &item : Array(p_value)) {
				p_self_fn(item, p_self_fn, p_depth + 1);
			}
		} else if (p_value.get_type() == Variant::DICTIONARY) {
			const Dictionary dict = p_value;
			for (const Variant &key : dict.keys()) {
				p_self_fn(key, p_self_fn, p_depth + 1);
				p_self_fn(dict[key], p_self_fn, p_depth + 1);
			}
		}
	};
	for (int i = 0; i < p_state->get_node_count(); i++) {
		const Ref<PackedScene> instance = p_state->get_node_instance(i);
		if (instance.is_valid()) {
			add_dep(instance->get_path());
		} else if (p_state->is_node_instance_placeholder(i)) {
			add_dep(p_state->get_node_instance_placeholder(i));
		}
		for (int j = 0; j < p_state->get_node_property_count(i); j++) {
			collect_variant(p_state->get_node_property_value(i, j), collect_variant, 0);
		}
	}
}

Array RAHLive::indexed_dependencies(const String &p_path, const Ref<SceneState> &p_state) {
	const String base = p_path.get_slice("::", 0);
	PackedStringArray paths;
	if (EditorFileSystem *efs = EditorFileSystem::get_singleton()) {
		int idx = -1;
		EditorFileSystemDirectory *dir = efs->find_file(base, &idx);
		if (dir && idx >= 0) {
			for (const String &dep : dir->get_file_raw_deps(idx)) {
				const Variant safe = Read::dependency_resource_path(dep, base);
				if (safe.get_type() == Variant::STRING && !paths.has(safe)) {
					paths.push_back(safe);
				}
			}
		}
	}
	Ref<SceneState> state = p_state;
	if (state.is_null() && !base.is_empty()) {
		const Ref<Resource> cached = ResourceCache::get_ref(base);
		if (const PackedScene *packed = Object::cast_to<PackedScene>(cached.ptr())) {
			state = packed->get_state();
		}
	}
	collect_state_dependencies(state, base, paths);
	paths.sort();
	Array result;
	for (const String &item : paths) {
		result.push_back(item);
	}
	return result;
}

String RAHLive::_named_script_path(const StringName &p_name, bool p_base) {
	String source;
	if (ScriptServer::is_global_class(p_name)) {
		source = ScriptServer::get_global_class_path(p_name);
	} else if (p_base) {
		// Only extends can resolve a singleton after a global class miss.
		const ProjectSettings::AutoloadInfo *info = ProjectSettings::get_singleton()->get_autoload_list().getptr(p_name);
		if (info && info->is_singleton && info->path.get_extension().to_lower() == "gd") {
			source = info->path;
		}
	}
	String path;
	return !source.is_empty() && Read::path(source, path).is_empty() ? path : String();
}

// The files a call could name, read or write: the current scene, the project settings, every file the arguments name at any
// depth, and the transitive dependencies indexed by the editor or held in cached SceneStates (textures, sheets, sub-scenes,
// scripts), each with its .import and .uid sidecar existence and hash. Never calls ResourceLoader::get_dependencies.
HashMap<String, String> RAHLive::_watched(const String &p_scene, const Dictionary &p_args) {
	HashSet<String> paths;
	Vector<String> queue;
	const auto enqueue = [&](const String &p_path) {
		if (!p_path.is_empty() && !paths.has(p_path)) {
			paths.insert(p_path);
			queue.push_back(p_path);
		}
	};
	if (!p_scene.is_empty()) {
		enqueue(p_scene);
	}
	HashSet<String> named;
	int budget = 4096;
	_collect_paths(p_args, named, 0, budget);
	for (const String &path : named) {
		enqueue(path);
	}
	for (int head = 0; head < queue.size(); head++) {
		const String current = queue[head];
		// Imported scenes also have indexed edges, regardless of their source extension.
		for (const Variant &dependency : indexed_dependencies(current)) {
			const String dep_path = String(dependency);
			if (!dep_path.is_empty() && dep_path.begins_with("res://")) {
				enqueue(dep_path);
			}
		}
		// The pinned GDScript parser reports no dependencies. Tokenize saved source
		// without loading scripts or evaluating expressions in the person's editor.
		String script;
		if (current.get_extension().to_lower() == "gd" && Read::existing_path(current, script).is_empty()) {
			const Ref<FileAccess> file = FileAccess::open(script, FileAccess::READ);
			if (file.is_valid()) {
				Read::ScriptNames names;
				for (const String &literal : Read::source_literals(file->get_as_utf8_string(), &names)) {
					const Variant safe = Read::dependency_resource_path(literal, script);
					if (safe.get_type() == Variant::STRING) {
						enqueue(safe);
					}
				}
				for (const StringName &name : names.bases) {
					enqueue(_named_script_path(name, true));
				}
				for (const StringName &name : names.traits) {
					enqueue(_named_script_path(name, false));
				}
			}
		}
	}
	paths.insert("res://project.godot");
	HashMap<String, String> files;
	for (const String &path : paths) {
		files[path] = _file_stamp(path);
		files[path + ".import"] = _file_stamp(path + ".import");
		files[path + ".uid"] = _file_stamp(path + ".uid");
	}
	return files;
}

void RAHLive::_own(int p_history, uint64_t p_version, double p_stamp) {
	// A commit replaces the redo branch: whatever a live call tracked at this version or above is gone.
	HashMap<uint64_t, double> &versions = owned[p_history];
	Vector<uint64_t> stale;
	for (const KeyValue<uint64_t, double> &entry : versions) {
		if (entry.key >= p_version) {
			stale.push_back(entry.key);
		}
	}
	for (const uint64_t version : stale) {
		versions.erase(version);
	}
	versions[p_version] = p_stamp;
	size_t total = 0;
	for (const KeyValue<int, HashMap<uint64_t, double>> &history : owned) {
		total += history.value.size();
	}
	if (total > 4096) {
		owned.clear(); // Older live actions become the person's; undoing them is the person's to do.
	}
}

bool RAHLive::_owns(int p_history, uint64_t p_version, double p_stamp) {
	const HashMap<uint64_t, double> *versions = owned.getptr(p_history);
	if (!versions) {
		return false;
	}
	const double *stamp = versions->getptr(p_version);
	return stamp && *stamp == p_stamp;
}

// A history or version change outside a live call is the person's: a new action, an Inspector edit that merged into a
// live action (which leaves the stack and the version where they were), an undo or redo, a replaced redo branch. The
// announcements say nothing about which history, so every live action stops being steppable by live mode.
void RAHLive::_person_changed() {
	if (active) {
		return;
	}
	owned.clear();
	epoch++;
}

void RAHLive::observe() {
	EditorUndoRedoManager *undo = manager();
	if (!undo || observed == undo->get_instance_id()) {
		return;
	}
	unobserve();
	observed = undo->get_instance_id();
	undo->connect("history_changed", callable_mp_static(&RAHLive::_person_changed));
	undo->connect("version_changed", callable_mp_static(&RAHLive::_person_changed));
}

void RAHLive::unobserve() {
	if (observed.is_valid()) {
		if (Object *object = ObjectDB::get_instance(observed)) {
			const Callable changed = callable_mp_static(&RAHLive::_person_changed);
			for (const char *signal : { "history_changed", "version_changed" }) {
				if (object->is_connected(signal, changed)) {
					object->disconnect(signal, changed);
				}
			}
		}
	}
	observed = ObjectID();
}

RAHLive::HistoryState RAHLive::_state(int p_history) {
	HistoryState state;
	EditorUndoRedoManager *undo = manager();
	if (!undo || !undo->has_history(p_history)) {
		return state;
	}
	EditorUndoRedoManager::History &history = undo->get_or_create_history(p_history);
	state.exists = true;
	state.version = history.undo_redo->get_version();
	state.undo = history.undo_stack.size();
	state.redo = history.redo_stack.size();
	return state;
}

// Moves one history back to what a call found: undoes the actions the call added (or redoes what it undid). A commit
// cleared the redo stack, which cannot come back; the redo entry the rollback itself makes is dropped. True only when the
// whole state is what the call found: undo count, redo count (the original one, never assumed empty), version and unsaved mark.
bool RAHLive::_restore(int p_history, const HistoryState &p_before, bool p_before_unsaved, bool p_discard_redo) {
	EditorUndoRedoManager *undo = manager();
	if (!undo || !undo->has_history(p_history)) {
		return !p_before.exists;
	}
	EditorUndoRedoManager::History &history = undo->get_or_create_history(p_history);
	for (int guard = 0; guard < 256 && int(history.undo_stack.size()) > p_before.undo && !history.undo_stack.is_empty(); guard++) {
		undo->undo_history(p_history);
	}
	for (int guard = 0; guard < 256 && int(history.undo_stack.size()) < p_before.undo && !history.redo_stack.is_empty(); guard++) {
		undo->redo_history(p_history);
	}
	if (p_discard_redo) {
		history.redo_stack.clear();
		history.undo_redo->discard_redo();
	}
	// A commit empties the redo stack and the cleared steps cannot come back. A rollback that had to discard its own redo
	// entry is complete only when the call found no redo steps either: a live-owned redo branch the commit erased is a
	// change the rollback could not take back, so the history is compared with what the call found, redo count included.
	return _restored(p_before, _state(p_history)) && undo->is_history_unsaved(p_history) == p_before_unsaved;
}

bool RAHLive::_restored(const HistoryState &p_before, const HistoryState &p_now) {
	return p_now.undo == p_before.undo && p_now.redo == p_before.redo && p_now.version == p_before.version;
}

void RAHLive::_restore_selection(const Snapshot &p_snapshot) {
	EditorNode *editor = EditorNode::get_singleton();
	if (!editor || !p_snapshot.selection_known) {
		return;
	}
	Node *root = Object::cast_to<Node>(ObjectDB::get_instance(p_snapshot.root));
	if (!root || editor->get_edited_scene() != root) {
		return;
	}
	Vector<Node *> nodes;
	for (const ObjectID &id : p_snapshot.selection) {
		Node *node = Object::cast_to<Node>(ObjectDB::get_instance(id));
		if (!node || !node->is_inside_tree() || (node != root && !root->is_ancestor_of(node))) {
			return; // A selected node is gone: the call's own selection stands.
		}
		nodes.push_back(node);
	}
	EditorSelection *selection = editor->get_editor_selection();
	List<Node *> current = selection->get_full_selected_node_list();
	bool same = current.size() == nodes.size();
	for (Node *node : nodes) {
		same = same && selection->is_selected(node);
	}
	if (same) {
		return;
	}
	selection->clear();
	for (Node *node : nodes) {
		selection->add_node(node);
	}
}

// M6C-D39: the target scene is the current tab, named and open. Nothing here opens, loads or switches a scene.
Dictionary RAHLive::_scope(const String &p_scene, String &r_path, int &r_index) {
	EditorNode *editor = EditorNode::get_singleton();
	if (test_track && !editor) {
		r_path = p_scene;
		r_index = 0;
		return Dictionary();
	}
	if (!editor || !editor->get_edited_scene()) {
		return refusal("not_open", "no_scene", "no scene is open in the editor");
	}
	EditorData &data = EditorNode::get_editor_data();
	const int current = data.get_edited_scene();
	const String current_path = data.get_scene_path(current);
	if (current_path.is_empty()) {
		return refusal("not_open", "unnamed_scene", "the current scene has no file yet; the person must save it once");
	}
	Dictionary failure = Read::existing_path(p_scene, r_path);
	if (!failure.is_empty()) {
		return failure;
	}
	if (r_path == current_path) {
		r_index = current;
		return Dictionary();
	}
	Dictionary extra;
	extra["current"] = current_path;
	if (data.get_edited_scene_from_path(r_path) >= 0) {
		return refusal("not_open", "not_current", "live mode edits the current scene tab only: " + current_path, extra);
	}
	return refusal("not_open", "not_open", "the scene is not open in the editor; live mode edits the current scene tab only: " + current_path, extra);
}

Dictionary RAHLive::_owned_step(int p_index, bool p_redo) {
	EditorUndoRedoManager *undo = manager();
	if (!undo || p_index < 0) {
		return Dictionary();
	}
	const int id = EditorNode::get_editor_data().get_scene_history_id(p_index);
	if (!undo->has_history(id)) {
		return Dictionary();
	}
	EditorUndoRedoManager::History &history = undo->get_or_create_history(id);
	const bool has_step = p_redo ? !history.redo_stack.is_empty() : !history.undo_stack.is_empty();
	if (!has_step) {
		return Dictionary(); // The handler reports no_history.
	}
	const EditorUndoRedoManager::Action &action = p_redo ? history.redo_stack.back()->get() : history.undo_stack.back()->get();
	const uint64_t version = history.undo_redo->get_version() + (p_redo ? 1 : 0);
	if (_owns(id, version, action.timestamp)) {
		return Dictionary();
	}
	Dictionary extra;
	extra["action"] = Read::safe_text(action.action_name);
	return refusal("conflict", "person_action", String("the next ") + (p_redo ? "redo" : "undo") + " step is not a live edit; live mode steps only its own actions, and the person undoes their own", extra);
}

// M6C-D42: a commit clears the redo stack of its own history and of the global one (and a global commit clears every
// scene's), and cleared redo steps cannot come back. A write is refused up front while the person has any redo step a
// commit could clear, in any open scene; only redo steps that live calls made (and undid) may be replaced.
Dictionary RAHLive::_redo_blocked(int p_scene_history) {
	EditorUndoRedoManager *undo = manager();
	if (!undo) {
		return Dictionary();
	}
	const auto blocked = [&](const String &p_where) {
		Dictionary extra;
		extra["history"] = p_where;
		return refusal("conflict", "redo_stack_present", "the person has undone edits that a live edit would erase (" + p_where + " redo history); the person redoes or discards them first", extra);
	};
	if (undo->has_history(EditorUndoRedoManager::GLOBAL_HISTORY) && undo->get_or_create_history(EditorUndoRedoManager::GLOBAL_HISTORY).undo_redo->has_redo()) {
		return blocked("global");
	}
	EditorData &data = EditorNode::get_editor_data();
	for (int i = 0; i < data.get_edited_scene_count(); i++) {
		const int id = data.get_scene_history_id(i);
		if (!undo->has_history(id)) {
			continue;
		}
		EditorUndoRedoManager::History &history = undo->get_or_create_history(id);
		if (history.redo_stack.is_empty()) {
			continue;
		}
		// A scene's redo steps (the current tab's, or another tab's, which a global commit would clear) may be replaced only
		// when every one of them is a live action that was undone.
		const uint64_t version = history.undo_redo->get_version();
		uint64_t offset = 1;
		for (List<EditorUndoRedoManager::Action>::Element *E = history.redo_stack.back(); E; E = E->prev(), offset++) {
			if (!_owns(id, version + offset, E->get().timestamp)) {
				return blocked(id == p_scene_history ? String("scene") : Read::safe_text(data.get_scene_path(i)));
			}
		}
	}
	return Dictionary();
}

// M6C-D38, D39: the save rule, the arguments that would reach beyond the open scene, the scene scope, and the project code
// a scene could run.
Dictionary RAHLive::_prepare(const String &p_tool, const Policy &p_policy, const Dictionary &p_descriptor, Dictionary &r_args, int &r_index) {
	r_index = -1;
	const Dictionary properties = Dictionary(p_descriptor.get("input_schema", Dictionary())).get("properties", Dictionary());
	if (p_policy.kind != READ && properties.has("save")) {
		if (r_args.has("save") && bool(r_args["save"])) {
			return refusal("unsupported", "save", refusal_message(p_tool, "save"));
		}
		r_args["save"] = false;
	}
	String path;
	if ((p_tool == "node_add" || p_tool == "node_change_type") && r_args.has("type")) {
		// A script class or add-on custom type attaches a script, which may be a @tool script that runs on creation.
		if (r_args["type"].get_type() != Variant::STRING || !ClassDB::class_exists(StringName(String(r_args["type"])))) {
			return refusal("unsupported", "project_code", "live mode adds built-in node types only, not a script class or custom type: " + Read::safe_text(String(r_args["type"])));
		}
	}
	// A tool whose scene is not the current one still has a scene whose objects it touches: the named one when it is open.
	const auto scan_named = [&](const String &p_name) -> Dictionary {
		EditorNode *editor = EditorNode::get_singleton();
		if (!editor) {
			return Dictionary();
		}
		EditorData &data = EditorNode::get_editor_data();
		String file;
		int index = -1;
		if (!p_name.is_empty() && Read::existing_path(p_name, file).is_empty()) {
			index = data.get_edited_scene_from_path(file);
		} else if (p_name.is_empty()) {
			index = data.get_edited_scene();
		}
		return index >= 0 ? project_code_in(data.get_edited_scene_root(index)) : Dictionary();
	};
	const auto string_arg = [&](const char *p_key) {
		return r_args.get(p_key, Variant()).get_type() == Variant::STRING ? String(r_args[p_key]) : String();
	};
	if (p_tool == "property_list") {
		if (r_args.has("resource")) {
			return refusal("unsupported", "files", "live mode lists node properties of the current scene; read resource files with resource_read");
		}
		Dictionary failure = _scope(r_args.get("scene", ""), path, r_index);
		return failure.is_empty() ? scan_named(path) : failure;
	}
	if (p_policy.kind == READ) {
		if (!p_policy.scene_objects) {
			return Dictionary();
		}
		// A read names its scene in "scene" or, for a TileSet in a scene, in "path". A resource file is not a live read.
		String file = string_arg("scene");
		if (file.is_empty()) {
			file = string_arg("path");
		}
		if (!file.is_empty()) {
			String resolved;
			if (Read::existing_path(file, resolved).is_empty()) {
				if (resolved.get_extension() != "tscn" && resolved.get_extension() != "scn") {
					return refusal("unsupported", "external_resource", "live mode reads objects of the open scenes only, not " + Read::safe_text(resolved));
				}
				return scan_named(resolved);
			}
			return Dictionary(); // The handler reports the bad path.
		}
		return scan_named(String());
	}
	if (p_policy.kind == HISTORY && r_args.has("resource")) {
		return refusal("unsupported", "resource_history", "live mode steps the current scene's history only");
	}
	if (p_policy.scene_key == "path") {
		// A TileSet or resource that lives in a file is another history and a file save; only the current scene's
		// built-in resources are live.
		String file;
		Dictionary failure = Read::existing_path(r_args.get("path", ""), file);
		if (!failure.is_empty()) {
			return failure;
		}
		if (file.get_extension() != "tscn" && file.get_extension() != "scn") {
			return refusal("unsupported", "external_resource", "live mode edits resources built into the current scene only, not " + file);
		}
		failure = _scope(file, path, r_index);
		return failure.is_empty() ? scan_named(path) : failure;
	}
	if (!p_policy.scene_key.is_empty()) {
		Dictionary failure = _scope(r_args.get(p_policy.scene_key, ""), path, r_index);
		if (!failure.is_empty()) {
			return failure;
		}
		if (p_policy.kind == HISTORY) {
			failure = _owned_step(r_index, p_tool == "editor_redo");
			if (!failure.is_empty()) {
				return failure;
			}
		}
		return scan_named(path);
	}
	return Dictionary();
}

// M6C-D41: nothing runs while the person or the editor is in the middle of something.
Dictionary RAHLive::_busy() {
	EditorNode *editor = EditorNode::get_singleton();
	if (!editor) {
		return Dictionary();
	}
	const auto busy = [](const String &p_reason, const String &p_message) {
		return refusal("busy", p_reason, p_message);
	};
	if (editor->is_exiting()) {
		return busy("exiting", "the editor is closing");
	}
	if (editor->is_changing_scene()) {
		return busy("scene_change", "the editor is changing the scene; try again in a moment");
	}
	EditorFileSystem *fs = EditorFileSystem::get_singleton();
	if (fs && (fs->is_scanning() || fs->is_importing() || fs->doing_first_scan())) {
		return busy("filesystem", "the editor is scanning or importing files; try again in a moment");
	}
	EditorUndoRedoManager *undo = EditorUndoRedoManager::get_singleton();
	if (undo && undo->is_committing_action()) {
		return busy("committing", "the editor is committing an action; try again in a moment");
	}
	Dictionary drag = RAHTileTools::_check_idle();
	if (!drag.is_empty()) {
		return busy("drag", "the person is dragging in a tile or atlas editor");
	}
	if (Input::get_singleton() && !Input::get_singleton()->get_mouse_button_mask().is_empty()) {
		return busy("mouse", "a mouse button is held");
	}
	SceneTree *tree = editor->get_tree();
	Window *root = tree ? tree->get_root() : nullptr;
	if (root) {
		String message;
		const String reason = windows_busy(root, true, message);
		if (!reason.is_empty()) {
			return busy(reason, message);
		}
	}
	return Dictionary();
}

Dictionary RAHLive::call(RAHRegistry *p_registry, const String &p_name, const Dictionary &p_arguments, bool p_core, const Callable &p_handler, const Dictionary &p_descriptor, const Dictionary &p_output_schema, Dictionary p_out) {
	const Policy tool_policy = policy(p_name, p_core);
	if (tool_policy.kind == REFUSED) {
		return reply_error(p_out, refusal("unsupported", tool_policy.reason, refusal_message(p_name, tool_policy.reason)));
	}
	if (active) {
		return reply_error(p_out, refusal("busy", "in_flight", "a live call is already running"));
	}
	// The flag stays set until this function returns: the checks, the handler, the rollback and the selection put back all
	// run under it, so nothing in any of them may write a file or load one (M6C-D38).
	struct Flag {
		Flag() { active = true; }
		~Flag() { active = false; }
	} flag;
	observe();
	commits = 0;
	saves = 0;

	Dictionary args = p_arguments.duplicate(true);
	int index = -1;
	Dictionary failure = _prepare(p_name, tool_policy, p_descriptor, args, index);
	if (failure.is_empty() && tool_policy.kind != READ) {
		failure = _busy();
	}
	if (failure.is_empty() && tool_policy.kind == WRITE) {
		failure = _redo_blocked(EditorNode::get_singleton() && index >= 0 ? EditorNode::get_editor_data().get_scene_history_id(index) : EditorUndoRedoManager::INVALID_HISTORY);
	}
	if (!failure.is_empty()) {
		return reply_error(p_out, failure);
	}

	EditorNode *editor = EditorNode::get_singleton();
	EditorUndoRedoManager *undo = manager();
	EditorData *data = editor ? &EditorNode::get_editor_data() : nullptr;
	Snapshot before;
	const bool tracked = (editor && undo && data) || test_track;
	if (editor && undo && data) {
		before.ids.push_back(EditorUndoRedoManager::GLOBAL_HISTORY);
		before.ids.push_back(EditorUndoRedoManager::REMOTE_HISTORY);
		for (int i = 0; i < data->get_edited_scene_count(); i++) {
			before.ids.push_back(data->get_scene_history_id(i));
		}
		for (const int id : before.ids) {
			before.states.push_back(_state(id));
			before.unsaved.push_back(undo->has_history(id) && undo->is_history_unsaved(id));
		}
		Node *root = editor->get_edited_scene();
		if (root) {
			before.index = data->get_edited_scene();
			before.scene_history = data->get_scene_history_id(before.index);
			before.path = data->get_scene_path(before.index);
			before.root = root->get_instance_id();
			before.selection_known = true;
			for (Node *node : editor->get_editor_selection()->get_full_selected_node_list()) {
				before.selection.push_back(node->get_instance_id());
			}
			if (tool_policy.kind != READ) {
				before.ownership = RAHInvariantChecker::ownership(root);
			}
		}
		// Every file a call could name or write, read or write alike: the open scene, the project settings, and what the
		// call names.
		before.files = _watched(before.path, args);
	} else if (test_track) {
		before.scene_history = 1;
		before.ids.push_back(1);
		before.states.push_back(test_before_state);
		before.unsaved.push_back(test_before_unsaved);
	}

	// Run the handler. Connections are undone when the call ends, however it ends.
	// Per-history version_changed signals distinguish a merge into the current scene history from a standalone commit
	// into another history (such as GLOBAL_HISTORY), which leaves the scene's own UndoRedo untouched.
	struct Running {
		struct HistoryLink {
			ObjectID undo_redo_id;
			Callable callback;
		};
		EditorUndoRedoManager *undo;
		EditorNode *editor;
		Vector<HistoryLink> history_links;
		Callable commit = callable_mp_static(&RAHLive::note_commit);
		Callable save = callable_mp_static(&RAHLive::note_save).unbind(1);
		Running(EditorNode *p_editor, EditorUndoRedoManager *p_undo, const Vector<int> &p_ids) :
				undo(p_undo), editor(p_editor) {
			commits = 0;
			touched_histories.clear();
			saves = 0;
			if (undo && editor) {
				undo->connect("history_changed", commit);
				for (const int id : p_ids) {
					if (!undo->has_history(id)) {
						continue;
					}
					UndoRedo *ur = undo->get_or_create_history(id).undo_redo;
					if (!ur) {
						continue;
					}
					Callable cb = callable_mp_static(&RAHLive::note_history_commit).bind(id);
					ur->connect("version_changed", cb);
					history_links.push_back({ ur->get_instance_id(), cb });
				}
				editor->connect("scene_saved", save);
				editor->connect("resource_saved", save);
			}
		}
		~Running() {
			for (const HistoryLink &link : history_links) {
				if (Object *obj = ObjectDB::get_instance(link.undo_redo_id)) {
					if (obj->is_connected("version_changed", link.callback)) {
						obj->disconnect("version_changed", link.callback);
					}
				}
			}
			if (undo && editor) {
				undo->disconnect("history_changed", commit);
				editor->disconnect("scene_saved", save);
				editor->disconnect("resource_saved", save);
			}
		}
	};

	Variant ret;
	bool deferred = false;
	int commit_count = 0;
	int save_count = 0;
	HashSet<int> touched;
	{
		Running running(tracked ? editor : nullptr, tracked ? undo : nullptr, before.ids);
		Ref<RAHCallContext> ctx;
		ctx.instantiate();
		ctx->set_tool_name(p_name);
		Variant args_v = args;
		Variant ctx_v = ctx;
		const Variant *argptrs[2] = { &args_v, &ctx_v };
		bool count_valid = false;
		const int argc = p_handler.get_argument_count(&count_valid) >= 2 ? 2 : 1;
		Callable::CallError ce;
		p_handler.callp(argptrs, argc, ret, ce);
		if (ce.error != Callable::CallError::CALL_OK) {
			ret = p_registry->make_error("the tool's handler could not be called: " + Variant::get_callable_error_text(p_handler, argptrs, argc, ce));
		}
		if (p_registry->has_deferred()) {
			// A native operation that waits for a later frame cannot be checked here.
			p_registry->deferred_completion = Callable();
			deferred = true;
		}
		commit_count = commits;
		save_count = saves;
		touched = touched_histories;
	}

	HistoryState scene_before;
	for (int i = 0; i < before.ids.size(); i++) {
		if (before.ids[i] == before.scene_history) {
			scene_before = before.states[i];
		}
	}
	const HistoryState scene_after = (editor && undo && data)
			? (before.scene_history == EditorUndoRedoManager::INVALID_HISTORY ? HistoryState() : _state(before.scene_history))
			: test_before_state;

	Dictionary live;
	live["scene"] = before.path.is_empty() ? Variant() : Variant(before.path);
	live["changed"] = false;
	live["history"] = "none";
	live["unsaved"] = false;
	const auto reply = [&](const Variant &p_result) {
		if (editor && undo && data && before.scene_history != EditorUndoRedoManager::INVALID_HISTORY && undo->has_history(before.scene_history)) {
			live["unsaved"] = undo->is_history_unsaved(before.scene_history);
		}
		Dictionary out = p_registry->_finish_call(p_name, args, p_result, p_output_schema, false, p_out, false);
		out["live"] = live;
		return out;
	};
	const auto violation = [&](const String &p_code, const String &p_reason, const String &p_message, bool p_rolled_back, const Dictionary &p_extra = Dictionary()) {
		Dictionary extra = p_extra.duplicate();
		extra["rolled_back"] = p_rolled_back;
		// What the guard saw, so a refusal can be told from a bug.
		Dictionary observed_state;
		observed_state["commits"] = commit_count;
		observed_state["saves"] = save_count;
		observed_state["undo_before"] = scene_before.undo;
		observed_state["undo_after"] = scene_after.undo;
		observed_state["version_before"] = int64_t(scene_before.version);
		observed_state["version_after"] = int64_t(scene_after.version);
		extra["observed"] = observed_state;
		return reply(refusal(p_code, p_reason, p_message, extra));
	};

	if (!tracked) {
		return reply(ret);
	}

	const bool step = tool_policy.kind == HISTORY;
	const bool redo = p_name == "editor_redo";
	// Per-history merge check: uses each history's own version_changed signal, so a standalone global or other-scene
	// commit never marks the untouched current scene as merged.
	const auto history_merged = [&](int p_id, const HistoryState &p_before, const HistoryState &p_after) {
		return !step && classify_commit(p_before, p_after, touched.has(p_id) ? 1 : 0) == "merged";
	};
	const bool scene_merged = history_merged(before.scene_history, scene_before, scene_after);
	bool any_merged = scene_merged;
	if (undo) {
		for (int i = 0; i < before.ids.size(); i++) {
			if (before.ids[i] != before.scene_history && history_merged(before.ids[i], before.states[i], _state(before.ids[i]))) {
				any_merged = true;
			}
		}
	}

	// Every history the call touched goes back to what it found, whatever the reason. True only when every one did, in
	// full: undo count, redo count, version and unsaved mark, with no irreversible merge.
	const auto roll_back = [&](bool p_scene, bool p_others) {
		bool ok = true;
		for (int i = 0; i < before.ids.size(); i++) {
			const bool is_scene = before.ids[i] == before.scene_history;
			if ((is_scene && !p_scene) || (!is_scene && !p_others)) {
				continue;
			}
			const HistoryState after_state = is_scene ? scene_after : (undo ? _state(before.ids[i]) : before.states[i]);
			if (history_merged(before.ids[i], before.states[i], after_state)) {
				ok = false;
				continue;
			}
			if (!undo) {
				continue;
			}
			const bool unsaved = undo->has_history(before.ids[i]) && undo->is_history_unsaved(before.ids[i]);
			if (after_state == before.states[i] && unsaved == before.unsaved[i]) {
				continue;
			}
			ok = _restore(before.ids[i], before.states[i], before.unsaved[i], commit_count > 0 && !step) && ok;
		}
		_restore_selection(before);
		return ok;
	};

	if (deferred) {
		const bool ok = roll_back(true, true);
		Dictionary extra;
		if (any_merged) {
			extra["merged"] = true;
		}
		return violation("edit_failed", "deferred", "the tool waits for a later frame, which a live call cannot check", ok, extra);
	}
	const bool changed_file = _files_changed(before.files);
	if (save_count > 0 || changed_file) {
		const bool ok = roll_back(true, true);
		Dictionary extra;
		extra["file_changed"] = true;
		if (any_merged) {
			extra["merged"] = true;
		}
		return violation("edit_failed", "disk_write", "a save or file change was detected during the live call. Check rolled_back for the editor state. Files on disk were not restored.", ok, extra);
	}
	if (undo) {
		for (int i = 0; i < before.ids.size(); i++) {
			if (before.ids[i] == before.scene_history) {
				continue;
			}
			const HistoryState after_state = _state(before.ids[i]);
			if (after_state == before.states[i] && !history_merged(before.ids[i], before.states[i], after_state)) {
				continue;
			}
			const bool global = before.ids[i] == EditorUndoRedoManager::GLOBAL_HISTORY || before.ids[i] == EditorUndoRedoManager::REMOTE_HISTORY;
			const bool ok = roll_back(true, true);
			Dictionary extra;
			if (any_merged) {
				extra["merged"] = true;
			}
			return violation("unsupported", global ? "global_history" : "external_resource", "the call changed a history other than the current scene's; it was taken back", ok, extra);
		}
	}
	if (RAHRegistry::is_error(ret)) {
		// A refusal or failure must leave the editor as it was.
		if (!(scene_before == scene_after) || any_merged) {
			const bool ok = roll_back(true, true);
			Dictionary error = ret;
			Dictionary details = error.get("details", Dictionary());
			details["rolled_back"] = ok;
			if (any_merged) {
				details["merged"] = true;
			}
			error["details"] = details;
			ret = error;
		} else {
			_restore_selection(before);
		}
		return reply(ret);
	}
	const String verdict = step ? classify_step(scene_before, scene_after, redo) : classify_commit(scene_before, scene_after, touched.has(before.scene_history) ? 1 : 0);
	if (!verdict.is_empty()) {
		if (verdict == "merged") {
			// The action joined the person's last one; undoing it would undo theirs too.
			_restore_selection(before);
			Dictionary extra;
			extra["merged"] = true;
			return violation("edit_failed", "merged", "the edit merged into the person's previous action and cannot be taken back alone", false, extra);
		}
		const bool ok = roll_back(true, true);
		return violation("edit_failed", "multiple_actions", "the call did not make exactly one undo action; it was taken back", ok);
	}
	const bool changed = !(scene_before == scene_after);
	if (changed && !step && !undo->is_history_unsaved(before.scene_history)) {
		const bool ok = roll_back(true, true);
		return violation("edit_failed", "not_marked_unsaved", "the edit did not mark the scene unsaved; it was taken back", ok);
	}
	if (changed) {
		Node *root = editor->get_edited_scene();
		const Array now = root ? RAHInvariantChecker::ownership(root) : Array();
		Array added;
		for (const Variant &item : now) {
			if (!before.ownership.has(item)) {
				added.push_back(item);
			}
		}
		if (!added.is_empty()) {
			const bool ok = roll_back(true, true);
			Dictionary extra;
			extra["errors"] = added;
			return violation("invariant_failed", "ownership", "the edit left nodes that a save would drop; it was taken back", ok, extra);
		}
	}
	if (changed) {
		EditorUndoRedoManager::History &history = undo->get_or_create_history(before.scene_history);
		// The action that was committed, undone or redone is on top of the undo stack, or of the redo stack after an undo.
		const bool from_redo = step && !redo;
		const EditorUndoRedoManager::Action *action = nullptr;
		if (from_redo && !history.redo_stack.is_empty()) {
			action = &history.redo_stack.back()->get();
		} else if (!from_redo && !history.undo_stack.is_empty()) {
			action = &history.undo_stack.back()->get();
		}
		if (!step && action) {
			_own(before.scene_history, scene_after.version, action->timestamp);
		}
		live["changed"] = true;
		live["history"] = "scene";
		live["history_id"] = before.scene_history;
		live["action"] = action ? Read::safe_text(action->action_name) : String();
		live["version_before"] = int64_t(scene_before.version);
		live["version_after"] = int64_t(scene_after.version);
	}
	_restore_selection(before);
	return reply(ret);
}
