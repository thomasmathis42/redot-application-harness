/**************************************************************************/
/*  rah_reference_driver.cpp                                              */
/**************************************************************************/
/*  Redot Application Harness (RAH) reference build.                      */
/*  MIT License. See LICENSE.                                             */
/**************************************************************************/

#include "rah_reference_driver.h"

#include "rah_reference_access.h"

#include <cstdlib>

#include "core/config/project_settings.h"
#include "core/input/input.h"
#include "core/io/dir_access.h"
#include "core/io/file_access.h"
#include "core/io/json.h"
#include "core/io/resource_loader.h"
#include "core/io/resource_uid.h"
#include "core/templates/hash_set.h"
#include "core/math/math_funcs.h"
#include "scene/property_utils.h"
#include "editor/docks/inspector_dock.h"
#include "core/os/os.h"
#include "core/variant/typed_array.h"
#include "editor/docks/scene_tree_dock.h"
#include "editor/editor_data.h"
#include "editor/editor_node.h"
#include "editor/editor_undo_redo_manager.h"
#include "editor/file_system/editor_file_system.h"
#include "editor/gui/create_dialog.h"
#include "editor/gui/editor_file_dialog.h"
#include "editor/scene/scene_tree_editor.h"
#include "editor/script/script_create_dialog.h"
#include "editor/settings/editor_settings.h"
#include "core/object/message_queue.h"
#include "core/object/script_language.h"
#include "scene/2d/animated_sprite_2d.h"
#include "scene/2d/sprite_2d.h"
#include "scene/2d/tile_map_layer.h"
#include "editor/scene/canvas_item_editor_plugin.h"
#include "scene/main/viewport.h"
#include "scene/resources/2d/tile_set.h"
#include "scene/3d/sprite_3d.h"
#include "scene/gui/check_box.h"
#include "scene/gui/spin_box.h"
#include "scene/resources/packed_scene.h"
#include "scene/resources/sprite_frames.h"
#include "scene/gui/dialogs.h"
#include "scene/gui/tree.h"
#include "scene/main/scene_tree.h"
#include "scene/main/window.h"

// Step file (written by tools/rah_reference.py from tests/differential/cases.json):
//   {"scene": "res://plain.tscn",
//    "steps": [{"op": "settings", "editor_settings": {...}},
//              {"op": "open"},
//              {"op": "select", "nodes": ["."]},
//              {"op": "add_node", "parent": ".", "type": "Node"},
//              {"op": "save", "label": "op"},
//              {"op": "undo", "count": 1}, {"op": "save", "label": "undo"},
//              {"op": "redo", "count": 1}, {"op": "save", "label": "redo"}]}
// Node addresses are relative to the edited scene root ("." is the root); "$created" is the
// node the last add_node step created. Each step runs on its own frame, a few frames after
// the previous one, so the dock's deferred selection and tree updates have run in between,
// as they do between two clicks.

RAHReferenceDriver::RAHReferenceDriver() {
	OS *os = OS::get_singleton();
	steps_path = os->get_environment(ENV_STEPS);
	result_path = os->get_environment(ENV_RESULT);
	out_dir = os->get_environment(ENV_OUT);
}

bool RAHReferenceDriver::_is_editor_ready() const {
	EditorNode *en = EditorNode::get_singleton();
	EditorFileSystem *efs = EditorFileSystem::get_singleton();
	return en && en->is_editor_ready() && efs && !efs->doing_first_scan() && !efs->is_scanning() && !efs->is_importing();
}

void RAHReferenceDriver::_notification(int p_what) {
	switch (p_what) {
		case NOTIFICATION_ENTER_TREE: {
			if (steps_path.is_empty() || result_path.is_empty() || out_dir.is_empty()) {
				ERR_PRINT("RAH reference: RAH_REFERENCE_STEPS, RAH_REFERENCE_RESULT and RAH_REFERENCE_OUT must all be set.");
				return;
			}
			Error err = OK;
			const String text = FileAccess::get_file_as_string(steps_path, &err);
			const Variant parsed = err == OK ? JSON::parse_string(text) : Variant();
			if (parsed.get_type() != Variant::DICTIONARY) {
				ERR_PRINT("RAH reference: the step file could not be read or is not a JSON object.");
				failed = true;
				_finish();
				return;
			}
			plan = parsed;
			steps = plan.get("steps", Array());
			for (int i = 0; i < steps.size(); i++) {
				tile_run = tile_run || String(Dictionary(steps[i]).get("op", "")).begins_with("tile");
			}
			set_process_internal(true);
		} break;
		case NOTIFICATION_INTERNAL_PROCESS: {
			if (finished) {
				return;
			}
			if (!_is_editor_ready()) {
				return;
			}
			if (wait_frames > 0) {
				wait_frames--;
				return;
			}
			if (failed || next_step >= steps.size()) {
				_finish();
				return;
			}
			const Dictionary step = steps[next_step];
			next_step++;
			wait_frames = STEP_GAP_FRAMES;
			_run_step(step);
		} break;
	}
}

void RAHReferenceDriver::_record(const Dictionary &p_step, const String &p_status, const String &p_message, const Dictionary &p_extra) {
	Dictionary r = p_extra.duplicate();
	r["op"] = p_step.get("op", "");
	r["status"] = p_status;
	if (!p_message.is_empty()) {
		r["message"] = p_message;
	}
	step_results.push_back(r);
	if (p_status == "error") {
		failed = true;
	} else if (p_status == "refused") {
		refused = true;
	}
}

void RAHReferenceDriver::_run_step(const Dictionary &p_step) {
	const String op = p_step.get("op", "");
	if (op == "settings") {
		_step_settings(p_step);
	} else if (op == "open") {
		_step_open(p_step);
	} else if (op == "select") {
		_step_select(p_step);
	} else if (op == "add_node") {
		_step_add_node(p_step);
	} else if (op == "instance") {
		_step_instance(p_step);
	} else if (op == "rename") {
		_step_rename(p_step);
	} else if (op == "reparent") {
		_step_reparent(p_step);
	} else if (op == "delete") {
		_step_delete(p_step);
	} else if (op == "duplicate") {
		_step_duplicate(p_step);
	} else if (op == "change_type") {
		_step_change_type(p_step);
	} else if (op == "save_branch") {
		_step_save_branch(p_step);
	} else if (op == "attach_script") {
		_step_attach_script(p_step);
	} else if (op == "detach_script") {
		_step_detach_script(p_step);
	} else if (op == "set_property" || op == "resource_set_property" || op == "resource_create" || op == "import_set_options") {
		_step_tier0(p_step);
	} else if (op == "file_rename") {
		_step_file_rename(p_step);
	} else if (op == "file_move") {
		_step_file_move(p_step);
	} else if (op == "file_duplicate") {
		_step_file_duplicate(p_step);
	} else if (op == "file_delete") {
		_step_file_delete(p_step);
	} else if (op == "animation_edit") {
		_step_animation_edit(p_step);
	} else if (op == "animation_key_insert") {
		_step_animation_key_insert(p_step);
	} else if (op == "animation_key_delete") {
		_step_animation_key_delete(p_step);
	} else if (op == "animation_key_move") {
		_step_animation_key_move(p_step);
	} else if (op == "sprite_art_open") {
		_step_sprite_art_open(p_step);
	} else if (op == "sprite_art_confirm") {
		_step_sprite_art_confirm(p_step);
	} else if (op == "sprite_frames_pick") {
		_step_sprite_frames_pick(p_step);
	} else if (op == "sprite_frames_add") {
		_step_sprite_frames_add(p_step);
	} else if (op == "sprite_frames_animation_add") {
		_step_sprite_frames_animation_add(p_step);
	} else if (op == "sprite_frames_animation_rename") {
		_step_sprite_frames_animation_rename(p_step);
	} else if (op == "sprite_frames_animation_set") {
		_step_sprite_frames_animation_set(p_step);
	} else if (op == "tileset_open") {
		_step_tileset_open(p_step);
	} else if (op == "tileset_source_pick") {
		_step_tileset_pick(p_step);
	} else if (op == "tileset_atlas_add" || op == "tileset_atlas_set_property" || op == "tileset_tiles_auto" || op == "tileset_tiles_create" || op == "tileset_tiles_remove" || op == "tileset_alternative_create") {
		_step_tileset_edit(p_step);
	} else if (op == "tilemap_open") {
		_step_tilemap_open(p_step);
	} else if (op == "tilemap_brush") {
		_step_tilemap_brush(p_step);
	} else if (op == "tilemap_terrain") {
		_step_tilemap_terrain(p_step);
	} else if (op == "tilemap_stroke") {
		_step_tilemap_stroke(p_step);
	} else if (op == "snapshot") {
		_step_snapshot(p_step);
	} else if (op == "save") {
		_step_save(p_step);
	} else if (op == "undo") {
		_step_undo_redo(p_step, true);
	} else if (op == "redo") {
		_step_undo_redo(p_step, false);
	} else {
		_record(p_step, "error", "unknown step: " + op);
	}
}

void RAHReferenceDriver::_finish() {
	if (finished) {
		return;
	}
	finished = true;
	set_process_internal(false);

	Dictionary result;
	result["schema_version"] = 1;
	result["scene"] = plan.get("scene", "");
	// The one case the stock editor cannot leave cleanly: one that has asked for a pattern preview (known issue E42). It
	// is observed, not guessed from the plan: the reference build counts the calls of TilesEditorUtils::queue_pattern_preview
	// (engine/reference/patches/0007), and every step and its deferred work has run by now.
	const bool stock_exit_bypassed = RAHReferenceAccess::pattern_previews_queued() > 0;
	if (tile_run) {
		result["stock_exit_bypassed"] = stock_exit_bypassed;
	}
	result["ok"] = !failed;
	result["refused"] = refused;
	result["steps_total"] = steps.size();
	result["steps_run"] = next_step;
	result["steps"] = step_results;
	Node *created = Object::cast_to<Node>(ObjectDB::get_instance(last_created));
	Node *root = EditorNode::get_singleton() ? EditorNode::get_singleton()->get_edited_scene() : nullptr;
	if (created && root && created->is_inside_tree() && root->is_ancestor_of(created)) {
		result["created"] = String(root->get_path_to(created));
	}
	if (!result_path.is_empty()) {
		Ref<FileAccess> f = FileAccess::open(result_path, FileAccess::WRITE);
		if (f.is_valid()) {
			f->store_string(JSON::stringify(result, "  "));
		} else {
			ERR_PRINT("RAH reference: could not write the result file.");
		}
	}

	if (!is_inside_tree()) {
		return;
	}
	if (stock_exit_bypassed) {
		// A pattern preview starts a job on the Tiles editor's worker thread, and the stock editor then crashes while it
		// shuts down (Windows exit code 0xC0000005, known issue E42; the reference build's own runs show it after every
		// run in which the editor queued a preview and after none in which it did not). Everything this run reports is
		// written already, so the process ends here, without the editor's shutdown. The result file says so.
		std::_Exit(failed ? 1 : 0);
	}
	RAHReferenceAccess::exit_editor(failed ? 1 : 0);
}

// --- Helpers -----------------------------------------------------------------------------

Node *RAHReferenceDriver::_edited_root(String &r_error) const {
	Node *root = EditorNode::get_singleton()->get_edited_scene();
	if (!root) {
		r_error = "no edited scene";
		return nullptr;
	}
	const String scene = plan.get("scene", "");
	if (root->get_scene_file_path() != scene) {
		r_error = "the edited scene is not " + scene;
		return nullptr;
	}
	return root;
}

Node *RAHReferenceDriver::_resolve(const String &p_path, String &r_error) const {
	Node *root = _edited_root(r_error);
	if (!root) {
		return nullptr;
	}
	if (p_path == "$created") {
		Node *created = Object::cast_to<Node>(ObjectDB::get_instance(last_created));
		if (!created || !created->is_inside_tree()) {
			r_error = "no node was created by an earlier step";
		}
		return created;
	}
	if (p_path.is_empty() || p_path == ".") {
		return root;
	}
	Node *node = root->get_node_or_null(NodePath(p_path));
	if (!node) {
		r_error = "node not found: " + p_path;
	}
	return node;
}

int RAHReferenceDriver::_history_id() const {
	return bool(plan.get("resource_history", false)) ? EditorUndoRedoManager::GLOBAL_HISTORY : EditorNode::get_editor_data().get_current_edited_scene_history_id();
}

uint64_t RAHReferenceDriver::_history_version() const {
	EditorUndoRedoManager::History &history = EditorUndoRedoManager::get_singleton()->get_or_create_history(_history_id());
	return history.undo_redo ? history.undo_redo->get_version() : 0;
}

String RAHReferenceDriver::_take_dialog_messages(SceneTreeDock *p_dock) const {
	// The stock handlers report refusals through two AcceptDialogs. Read and hide them so
	// each step sees only its own message.
	PackedStringArray parts;
	AcceptDialog *accept = RAHReferenceAccess::accept_dialog(p_dock);
	if (accept && accept->is_visible()) {
		parts.push_back(accept->get_text());
		accept->hide();
	}
	AcceptDialog *error = RAHReferenceAccess::error_dialog(p_dock->get_tree_editor());
	if (error && error->is_visible()) {
		parts.push_back(error->get_text());
		error->hide();
	}
	return String(" | ").join(parts);
}

bool RAHReferenceDriver::_select(const Array &p_paths, String &r_error, Vector<Node *> *r_nodes) {
	SceneTreeDock *dock = SceneTreeDock::get_singleton();
	Vector<Node *> nodes;
	for (int i = 0; i < p_paths.size(); i++) {
		Node *n = _resolve(p_paths[i], r_error);
		if (!n) {
			return false;
		}
		nodes.push_back(n);
	}
	if (nodes.is_empty()) {
		r_error = "nothing to select";
		return false;
	}
	// What a click does: the tree item becomes the tree editor's selected node, and the
	// editor selection holds exactly the clicked nodes.
	dock->get_tree_editor()->update_tree();
	dock->set_selection(nodes);
	dock->set_selected(nodes[0], false);
	dock->set_selection(nodes); // The tree sync may have added the cursor node again.
	EditorSelection *selection = EditorNode::get_singleton()->get_editor_selection();
	if (selection->get_full_selected_node_list().size() != nodes.size()) {
		r_error = "editor selection does not match the requested nodes";
		return false;
	}
	for (Node *n : nodes) {
		if (!selection->is_selected(n)) {
			r_error = "editor selection does not contain a requested node";
			return false;
		}
	}
	if (dock->get_tree_editor()->get_selected() != nodes[0]) {
		r_error = "the scene tree's selected node is not the first requested node";
		return false;
	}
	if (r_nodes) {
		*r_nodes = nodes;
	}
	return true;
}

Dictionary RAHReferenceDriver::_history() const {
	EditorUndoRedoManager *manager = EditorUndoRedoManager::get_singleton();
	UndoRedo *undo = manager->get_or_create_history(_history_id()).undo_redo;
	Array actions;
	for (int i = 0; i < undo->get_history_count(); i++) {
		actions.push_back(undo->get_action_name(i));
	}
	Dictionary result;
	result["actions"] = actions;
	result["position"] = undo->get_current_action();
	result["unsaved"] = manager->is_history_unsaved(_history_id());
	return result;
}

Error RAHReferenceDriver::_copy_project_files(const String &p_from, const String &p_to) const {
	// Include sidecars and hidden files; exclude only the root editor cache.
	Ref<DirAccess> da = DirAccess::open(p_from);
	ERR_FAIL_COND_V(da.is_null(), ERR_CANT_OPEN);
	Error err = DirAccess::make_dir_recursive_absolute(p_to);
	ERR_FAIL_COND_V(err != OK, err);
	err = da->list_dir_begin();
	ERR_FAIL_COND_V(err != OK, err);
	for (String name = da->get_next(); !name.is_empty(); name = da->get_next()) {
		if (name == "." || name == ".." || (name == ".godot" && p_from == ProjectSettings::get_singleton()->globalize_path("res://"))) {
			continue;
		}
		const String from = p_from.path_join(name);
		const String to = p_to.path_join(name);
		if (da->current_is_dir()) {
			err = _copy_project_files(from, to);
		} else {
			err = da->copy(from, to);
		}
		if (err != OK) {
			da->list_dir_end();
			return err;
		}
	}
	da->list_dir_end();
	return OK;
}

// --- Steps -------------------------------------------------------------------------------

void RAHReferenceDriver::_step_settings(const Dictionary &p_step) {
	const Dictionary settings = p_step.get("editor_settings", Dictionary());
	for (const KeyValue<Variant, Variant> &kv : settings) {
		EditorSettings::get_singleton()->set(kv.key, kv.value);
	}
	Dictionary extra;
	extra["count"] = settings.size();
	_record(p_step, "done", "", extra);
}

void RAHReferenceDriver::_step_open(const Dictionary &p_step) {
	const String scene = plan.get("scene", "");
	if (!scene.begins_with("res://")) {
		_record(p_step, "error", "scene must be a res:// path");
		return;
	}
	const Error err = EditorNode::get_singleton()->load_scene(scene);
	if (err != OK) {
		_record(p_step, "error", vformat("load_scene failed with error %d", (int)err));
		return;
	}
	wait_frames = SETTLE_FRAMES; // Scene switching is partly deferred.
	_record(p_step, "done", "");
}

void RAHReferenceDriver::_step_select(const Dictionary &p_step) {
	String error;
	if (!_select(p_step.get("nodes", Array()), error)) {
		_record(p_step, "error", error);
		return;
	}
	_record(p_step, "done", "");
}

void RAHReferenceDriver::_step_add_node(const Dictionary &p_step) {
	SceneTreeDock *dock = SceneTreeDock::get_singleton();
	String error;
	Node *parent = _resolve(p_step.get("parent", "."), error);
	if (!parent) {
		_record(p_step, "error", error);
		return;
	}
	if (dock->get_tree_editor()->get_selected() != parent) {
		_record(p_step, "error", "the parent is not the selected node (select it first)");
		return;
	}
	const String type = p_step.get("type", "");
	const uint64_t before = _history_version();

	// The Add Child Node button: opens the Create dialog and emits add_node_used.
	RAHReferenceAccess::tool_selected(dock, RAHReferenceAccess::tool_new(), false);
	CreateDialog *dialog = RAHReferenceAccess::create_dialog(dock);
	if (!dialog->is_visible()) {
		const String why = _take_dialog_messages(dock);
		_record(p_step, "error", "the Create dialog did not open" + String(why.is_empty() ? "" : ": " + why));
		return;
	}
	// Picking the type in the dialog's tree. A type the dialog hides (abstract, virtual,
	// disabled by the feature profile, not a Node) cannot be picked, so the selection stays
	// on the base type; that is a refusal, not a creation of the base type.
	RAHReferenceAccess::select_type(dialog, type);
	if (dialog->get_selected_type() != type) {
		dialog->hide();
		RAHReferenceAccess::cleanup(dialog);
		_record(p_step, "refused", "type is not offered by the Create dialog: " + type);
		return;
	}
	// The Create button.
	RAHReferenceAccess::confirmed(dialog);
	const String messages = _take_dialog_messages(dock);
	if (_history_version() == before) {
		if (dialog->is_visible()) {
			dialog->hide();
			RAHReferenceAccess::cleanup(dialog);
		}
		_record(p_step, "refused", messages.is_empty() ? "the Create dialog did not create the type: " + type : messages);
		return;
	}
	// _post_do_create selected the new node.
	const List<Node *> &selected = EditorNode::get_singleton()->get_editor_selection()->get_top_selected_node_list();
	Dictionary extra;
	if (selected.size() == 1 && selected.front()->get()->get_parent() == parent) {
		last_created = selected.front()->get()->get_instance_id();
		extra["created"] = String(EditorNode::get_singleton()->get_edited_scene()->get_path_to(selected.front()->get()));
	} else {
		_record(p_step, "error", "the created node is not the single selected child of the parent");
		return;
	}
	_record(p_step, "done", messages, extra);
}

void RAHReferenceDriver::_step_instance(const Dictionary &p_step) {
	SceneTreeDock *dock = SceneTreeDock::get_singleton();
	String error;
	Node *parent = _resolve(p_step.get("parent", "."), error);
	if (!parent) {
		_record(p_step, "error", error);
		return;
	}
	if (dock->get_tree_editor()->get_selected() != parent) {
		_record(p_step, "error", "the parent is not the selected node (select it first)");
		return;
	}
	Vector<String> files;
	const Array paths = p_step.get("paths", Array());
	for (int i = 0; i < paths.size(); i++) {
		files.push_back(paths[i]);
	}
	if (files.is_empty()) {
		_record(p_step, "error", "no scene paths to instantiate");
		return;
	}
	const int index = p_step.get("index", -1);
	const uint64_t before = _history_version();
	// The Instantiate Child Scene button emits add_node_used before the file dialog; the
	// dialog's selection then reaches instantiate_scenes (append) or, for a drop at a
	// position, _perform_instantiate_scenes with that position.
	dock->emit_signal(SNAME("add_node_used"));
	if (index < 0) {
		dock->instantiate_scenes(files, parent);
	} else {
		RAHReferenceAccess::perform_instantiate_scenes(dock, files, parent, index);
	}
	const String messages = _take_dialog_messages(dock);
	if (_history_version() == before) {
		_record(p_step, messages.is_empty() ? "noop" : "refused", messages);
		return;
	}
	Dictionary extra;
	const List<Node *> &selected = EditorNode::get_singleton()->get_editor_selection()->get_top_selected_node_list();
	if (!selected.is_empty()) {
		last_created = selected.back()->get()->get_instance_id();
		extra["created"] = String(EditorNode::get_singleton()->get_edited_scene()->get_path_to(selected.back()->get()));
	}
	_record(p_step, "done", messages, extra);
}

void RAHReferenceDriver::_step_rename(const Dictionary &p_step) {
	SceneTreeDock *dock = SceneTreeDock::get_singleton();
	String error;
	Vector<Node *> nodes;
	Array one;
	one.push_back(p_step.get("node", "."));
	if (!_select(one, error, &nodes)) {
		_record(p_step, "error", error);
		return;
	}
	Node *node = nodes[0];
	const String name = p_step.get("name", "");
	// The Rename menu item checks the selection before the inline editor opens.
	RAHReferenceAccess::set_current_option(dock, RAHReferenceAccess::tool_rename());
	if (!RAHReferenceAccess::validate_no_foreign(dock)) {
		_record(p_step, "refused", _take_dialog_messages(dock));
		return;
	}
	const String old_name = node->get_name();
	const uint64_t before = _history_version();
	// What the inline Tree editor does when the edit is committed (_edited, single node).
	dock->get_tree_editor()->rename_node(node, name);
	const String messages = _take_dialog_messages(dock);
	Dictionary extra;
	extra["name_before"] = old_name;
	extra["name_after"] = String(node->get_name());
	extra["unique"] = node->is_unique_name_in_owner();
	if (_history_version() == before) {
		_record(p_step, messages.is_empty() ? "noop" : "refused", messages, extra);
		return;
	}
	_record(p_step, "done", messages, extra);
}

void RAHReferenceDriver::_step_reparent(const Dictionary &p_step) {
	SceneTreeDock *dock = SceneTreeDock::get_singleton();
	String error;
	Vector<Node *> nodes;
	if (!_select(p_step.get("nodes", Array()), error, &nodes)) {
		_record(p_step, "error", error);
		return;
	}
	Node *new_parent = _resolve(p_step.get("new_parent", "."), error);
	if (!new_parent) {
		_record(p_step, "error", error);
		return;
	}
	const int index = p_step.get("index", -1);
	const bool keep = p_step.get("keep_global_transform", true);
	// Both the Reparent dialog and a tree drop check the selection first.
	RAHReferenceAccess::set_current_option(dock, RAHReferenceAccess::tool_reparent());
	if (!RAHReferenceAccess::validate_no_foreign(dock)) {
		_record(p_step, "refused", _take_dialog_messages(dock));
		return;
	}
	const uint64_t before = _history_version();
	String path;
	if (index < 0) {
		// The Reparent dialog: appends under the chosen parent with its keep-transform box.
		path = "reparent_dialog";
		RAHReferenceAccess::node_reparent(dock, new_parent->get_path(), keep);
	} else if (keep && index < new_parent->get_child_count(false)) {
		// A tree drop above the sibling at that position (keep transform is the un-shifted drop).
		path = "tree_drop";
		TypedArray<Node> selection;
		for (Node *n : nodes) {
			selection.push_back(n);
		}
		RAHReferenceAccess::nodes_dragged(dock, selection, new_parent->get_child(index, false)->get_path(), -1);
	} else {
		// No UI gesture gives a position without keeping the transform (Shift-drop keeps the
		// local transform but the driver cannot hold Shift); the common handler is called.
		path = "do_reparent";
		RAHReferenceAccess::do_reparent(dock, new_parent, index, nodes, keep);
	}
	const String messages = _take_dialog_messages(dock);
	Dictionary extra;
	extra["path"] = path;
	if (_history_version() == before) {
		_record(p_step, messages.is_empty() ? "noop" : "refused", messages, extra);
		return;
	}
	_record(p_step, "done", messages, extra);
}

void RAHReferenceDriver::_step_delete(const Dictionary &p_step) {
	SceneTreeDock *dock = SceneTreeDock::get_singleton();
	String error;
	Vector<Node *> nodes;
	if (!_select(p_step.get("nodes", Array()), error, &nodes)) {
		_record(p_step, "error", error);
		return;
	}
	Node *root = EditorNode::get_singleton()->get_edited_scene();
	for (Node *n : nodes) {
		if (n == root) {
			// Observe stock's behavior without attempting to save an empty scene.
			const int id = _history_id();
			RAHReferenceAccess::tool_selected(dock, RAHReferenceAccess::tool_erase(), true);
			Dictionary extra;
			extra["root_delete"] = EditorNode::get_singleton()->get_edited_scene() == nullptr ? "stock_permits" : "stock_refuses";
			if (extra["root_delete"] != Variant("stock_permits") || !EditorUndoRedoManager::get_singleton()->undo_history(id) || EditorNode::get_singleton()->get_edited_scene() != root) {
				_record(p_step, "error", "root deletion probe or restoration failed", extra);
				return;
			}
			_record(p_step, "refused", "stock root deletion observed and undone; no save (decision 4)", extra);
			return;
		}
	}
	const bool delete_tracks = p_step.get("delete_animation_tracks", true);
	// Pinned for the reference run: the confirmation dialog is skipped by _tool_selected's
	// confirm override only when the track question is not asked.
	EditorSettings::get_singleton()->set("docks/scene_tree/ask_before_deleting_related_animation_tracks", false);
	RAHReferenceAccess::delete_tracks_checkbox(dock)->set_pressed(delete_tracks);
	const uint64_t before = _history_version();
	// The Delete key / menu item with the confirmation already given.
	RAHReferenceAccess::tool_selected(dock, RAHReferenceAccess::tool_erase(), true);
	const String messages = _take_dialog_messages(dock);
	if (_history_version() == before) {
		_record(p_step, messages.is_empty() ? "noop" : "refused", messages);
		return;
	}
	_record(p_step, "done", messages);
}

// --- Scene operations (M6c step 3) -------------------------------------------------------

// Where the Scene dock does not list a node, so no gesture can select it. The decision is the dock's
// own: the stock SceneTreeEditor builds a tree item for exactly the nodes it lists, and none for a
// node below one it does not list. Returns a reason ("internal", "unowned" or "non_editable_instance")
// naming why the topmost unlisted node on the way down from the root is hidden, or an empty string
// for a listed node. Only that label is derived from the node; whether it is listed never is.
String RAHReferenceDriver::_unlisted(Node *p_root, Node *p_node) const {
	SceneTreeEditor *tree = SceneTreeDock::get_singleton()->get_tree_editor();
	if (!RAHReferenceAccess::tree_lists(tree, p_root)) {
		return "no_tree"; // The tree did not catch up with the scene; the gate then fails on the guard.
	}
	if (RAHReferenceAccess::tree_lists(tree, p_node)) {
		return String();
	}
	Node *hidden = p_node;
	for (Node *node = p_node; node && node != p_root; node = node->get_parent()) {
		if (!RAHReferenceAccess::tree_lists(tree, node)) {
			hidden = node;
		}
	}
	if (hidden->is_internal()) {
		return "internal";
	}
	if (!hidden->get_owner()) {
		return "unowned";
	}
	return "non_editable_instance";
}

static Dictionary _guard(const String &p_reason) {
	Dictionary extra;
	extra["guard"] = p_reason;
	return extra;
}

void RAHReferenceDriver::_step_duplicate(const Dictionary &p_step) {
	SceneTreeDock *dock = SceneTreeDock::get_singleton();
	String error;
	Vector<Node *> nodes;
	if (!_select(p_step.get("nodes", Array()), error, &nodes)) {
		_record(p_step, "error", error);
		return;
	}
	Node *root = EditorNode::get_singleton()->get_edited_scene();
	for (Node *n : nodes) {
		const String reason = _unlisted(root, n);
		if (!reason.is_empty()) {
			_record(p_step, "refused", "RAH guard: the Scene dock does not list this node (" + reason + ")", _guard(reason));
			return;
		}
	}
	const uint64_t before = _history_version();
	// The Duplicate menu item / shortcut.
	RAHReferenceAccess::tool_selected(dock, RAHReferenceAccess::tool_duplicate(), false);
	const String messages = _take_dialog_messages(dock);
	if (_history_version() == before) {
		_record(p_step, messages.is_empty() ? "noop" : "refused", messages);
		return;
	}
	Dictionary extra;
	Array created;
	for (Node *n : EditorNode::get_singleton()->get_editor_selection()->get_top_selected_node_list()) {
		created.push_back(String(root->get_path_to(n)));
	}
	extra["selected_after"] = created;
	_record(p_step, "done", messages, extra);
}

// The script SceneTreeDock::_replace_node would copy onto the replacement. It copies each stored
// property whose value differs from a default instance of the old node's type, built from the
// node's custom type when it has one (a script class instance, or a type registered with
// add_custom_type); the custom type's own script is therefore the default and is not copied.
static Ref<Script> _retained_script(Node *p_node) {
	Ref<Script> script = p_node->get_script();
	if (script.is_null()) {
		return script;
	}
	Variant instance;
	if (p_node->has_meta(SceneStringName(_custom_type_script))) {
		const Ref<Script> custom = PropertyUtils::get_custom_type_script(p_node);
		if (custom.is_valid()) {
			instance = EditorNode::get_editor_data().script_class_instance(custom->get_global_name());
			if (instance.get_type() != Variant::OBJECT || !Object::cast_to<Node>(instance)) {
				const EditorData::CustomType *type = EditorNode::get_editor_data().get_custom_type_by_path(custom->get_path());
				instance = type ? EditorNode::get_editor_data().instantiate_custom_type(type->name, custom->get_instance_base_type()) : Variant();
			}
		}
	}
	Node *default_node = instance.get_type() == Variant::OBJECT ? Object::cast_to<Node>(instance) : nullptr;
	if (!default_node) {
		return script; // The default instance is a plain node of the old class: any script differs.
	}
	const Ref<Script> default_script = default_node->get_script();
	memdelete(default_node);
	return default_script == script ? Ref<Script>() : script;
}

void RAHReferenceDriver::_step_change_type(const Dictionary &p_step) {
	SceneTreeDock *dock = SceneTreeDock::get_singleton();
	String error;
	Vector<Node *> nodes;
	if (!_select(p_step.get("nodes", Array()), error, &nodes)) {
		_record(p_step, "error", error);
		return;
	}
	Node *root = EditorNode::get_singleton()->get_edited_scene();
	Vector<String> paths;
	for (Node *n : nodes) {
		if (n->is_internal()) {
			_record(p_step, "refused", "RAH guard: the Scene dock does not list this node (internal)", _guard("internal"));
			return;
		}
		paths.push_back(String(root->get_path_to(n)));
	}
	const String type = p_step.get("type", "");
	// RAH guard the editor lacks (E24): the transfer copies a script the new type cannot extend and the
	// scene is saved with it (and an error logged). Only a script the transfer retains matters: it
	// copies a stored property when it differs from a default instance of the old node's type, so a
	// custom type's own, unchanged script stays behind. That case runs the stock operation below.
	Array retained;
	if (ClassDB::class_exists(type)) {
		for (Node *n : nodes) {
			const Ref<Script> script = _retained_script(n);
			retained.push_back(script.is_valid());
			if (script.is_valid() && !ClassDB::is_parent_class(type, script->get_instance_base_type())) {
				_record(p_step, "refused", "RAH guard: the node's script does not extend the new type", _guard("script_incompatible"));
				return;
			}
		}
	}
	const uint64_t before = _history_version();
	// Change Type: the menu item checks the selection, then opens the Create dialog.
	RAHReferenceAccess::tool_selected(dock, RAHReferenceAccess::tool_replace(), false);
	CreateDialog *dialog = RAHReferenceAccess::create_dialog(dock);
	if (!dialog->is_visible()) {
		_record(p_step, "refused", _take_dialog_messages(dock));
		return;
	}
	RAHReferenceAccess::clear_search(dialog);
	RAHReferenceAccess::select_type(dialog, type);
	if (dialog->get_selected_type() != type) {
		dialog->hide();
		RAHReferenceAccess::cleanup(dialog);
		_record(p_step, "refused", "type is not offered by the Create dialog: " + type);
		return;
	}
	RAHReferenceAccess::confirmed(dialog);
	const String messages = _take_dialog_messages(dock);
	if (_history_version() == before) {
		if (dialog->is_visible()) {
			dialog->hide();
			RAHReferenceAccess::cleanup(dialog);
		}
		_record(p_step, "refused", messages.is_empty() ? "the Create dialog did not change the type to: " + type : messages);
		return;
	}
	Dictionary extra;
	extra["root_changed"] = EditorNode::get_singleton()->get_edited_scene() != root;
	// Check the guard's model of the transfer against what the stock operation did: a node whose
	// script the model says is dropped must have none, and one it says is kept must still have it.
	Node *new_root = EditorNode::get_singleton()->get_edited_scene();
	for (int i = 0; i < paths.size() && i < retained.size(); i++) {
		Node *replaced = paths[i] == String(".") ? new_root : new_root->get_node_or_null(NodePath(paths[i]));
		const Ref<Script> after = replaced ? Ref<Script>(replaced->get_script()) : Ref<Script>();
		if (!replaced || after.is_valid() != bool(retained[i])) {
			_record(p_step, "error", "the stock Change Type disagrees with the reference's model of the script transfer for " + paths[i], extra);
			return;
		}
	}
	_record(p_step, "done", messages, extra);
}

// True when saving p_node's branch over p_target would make the new scene contain itself:
// the branch instances p_target, directly or through the dependencies of an instanced scene.
static bool _branch_contains(Node *p_node, const String &p_target) {
	Vector<String> pending;
	HashSet<String> seen;
	List<Node *> stack;
	stack.push_back(p_node);
	while (!stack.is_empty()) {
		Node *node = stack.front()->get();
		stack.pop_front();
		if (!node->get_scene_file_path().is_empty()) {
			pending.push_back(node->get_scene_file_path());
		}
		for (int i = 0; i < node->get_child_count(false); i++) {
			stack.push_back(node->get_child(i, false));
		}
	}
	while (!pending.is_empty()) {
		const String file = pending[pending.size() - 1];
		pending.resize(pending.size() - 1);
		if (seen.has(file)) {
			continue;
		}
		seen.insert(file);
		if (file == p_target) {
			return true;
		}
		List<String> dependencies;
		ResourceLoader::get_dependencies(file, &dependencies);
		for (const String &dependency : dependencies) {
			String resolved = dependency.get_slice("::", 0);
			if (resolved.begins_with("uid://")) {
				const ResourceUID::ID id = ResourceUID::get_singleton()->text_to_id(resolved);
				resolved = ResourceUID::get_singleton()->has_id(id) ? ResourceUID::get_singleton()->get_id_path(id) : dependency.get_slice("::", 2);
			}
			if (resolved.get_extension() == "tscn" || resolved.get_extension() == "scn") {
				pending.push_back(resolved);
			}
		}
	}
	return false;
}

void RAHReferenceDriver::_step_save_branch(const Dictionary &p_step) {
	SceneTreeDock *dock = SceneTreeDock::get_singleton();
	String error;
	Vector<Node *> nodes;
	Array one;
	one.push_back(p_step.get("node", "."));
	if (!_select(one, error, &nodes)) {
		_record(p_step, "error", error);
		return;
	}
	Node *node = nodes[0];
	const String file = p_step.get("path", "");
	EditorFileDialog *dialog = RAHReferenceAccess::new_scene_from_dialog(dock);
	const uint64_t before = _history_version();
	// The Save Branch as Scene menu item: refuses with a dialog or opens the file dialog.
	RAHReferenceAccess::tool_selected(dock, RAHReferenceAccess::tool_new_scene_from(), false);
	if (!dialog->is_visible()) {
		_record(p_step, "refused", _take_dialog_messages(dock));
		return;
	}
	// The branch is eligible. RAH adds guards the file dialog's flow does not have; the
	// reference records them as RAH decisions and does not run the stock handler.
	if (!file.begins_with("res://")) {
		dialog->hide();
		_record(p_step, "refused", "RAH guard: the path is not a res:// path", _guard("bad_path"));
		return;
	}
	if (file.get_extension() != "tscn" && file.get_extension() != "scn") {
		dialog->hide();
		_record(p_step, "refused", "RAH guard: the path is not a scene file", _guard("bad_argument"));
		return;
	}
	if (!DirAccess::dir_exists_absolute(file.get_base_dir())) {
		dialog->hide();
		_record(p_step, "refused", "RAH guard: the folder does not exist (the file dialog cannot browse there)", _guard("not_found"));
		return;
	}
	if (!EditorNode::get_singleton()->is_scene_open(file) && _branch_contains(node, file)) {
		dialog->hide();
		_record(p_step, "refused", "RAH guard: the new scene would contain itself", _guard("cyclic"));
		return;
	}
	if (!EditorNode::get_singleton()->is_scene_open(file) && FileAccess::exists(file) && !bool(p_step.get("overwrite", false))) {
		dialog->hide();
		_record(p_step, "refused", "RAH guard: the file exists and overwrite was not confirmed", _guard("exists"));
		return;
	}
	// The dialog's option checkboxes, as clicked.
	TypedArray<Node> boxes = dialog->find_children("*", "CheckBox", true, false);
	const char *keys[3] = { "reset_position", "reset_rotation", "reset_scale" };
	const bool defaults[3] = { true, false, false };
	const char *labels[3] = { "Reset Position", "Reset Rotation", "Reset Scale" };
	for (int i = 0; i < 3; i++) {
		const bool wanted = p_step.get(keys[i], defaults[i]);
		if (wanted == defaults[i]) {
			continue;
		}
		bool found = false;
		for (int b = 0; b < boxes.size(); b++) {
			CheckBox *box = Object::cast_to<CheckBox>(boxes[b]);
			if (box && box->get_text() == TTR(labels[i])) {
				box->set_pressed(wanted);
				found = true;
			}
		}
		if (!found) {
			dialog->hide();
			_record(p_step, "error", String("the file dialog has no option ") + labels[i]);
			return;
		}
	}
	// The file dialog's confirmation (its own overwrite prompt is answered by the case).
	dialog->hide();
	RAHReferenceAccess::new_scene_from(dock, file);
	const String messages = _take_dialog_messages(dock);
	if (_history_version() == before) {
		_record(p_step, messages.is_empty() ? "noop" : "refused", messages);
		return;
	}
	Dictionary extra;
	extra["file_exists"] = FileAccess::exists(file);
	_record(p_step, "done", messages, extra);
}

void RAHReferenceDriver::_step_attach_script(const Dictionary &p_step) {
	SceneTreeDock *dock = SceneTreeDock::get_singleton();
	String error;
	Vector<Node *> nodes;
	if (!_select(p_step.get("nodes", Array()), error, &nodes)) {
		_record(p_step, "error", error);
		return;
	}
	Node *root = EditorNode::get_singleton()->get_edited_scene();
	for (Node *n : nodes) {
		const String reason = _unlisted(root, n);
		if (!reason.is_empty()) {
			_record(p_step, "refused", "RAH guard: the Scene dock does not list this node (" + reason + ")", _guard(reason));
			return;
		}
	}
	const String existing = p_step.get("script", "");
	const String created = p_step.get("new_script", "");
	const String inherits = p_step.get("inherits", "");
	// RAH guards the dialog does not have.
	if (!existing.is_empty()) {
		if (existing.contains("::")) {
			// The dialog's Load field takes a file path; a script inside a scene or resource has none.
			_record(p_step, "refused", "RAH guard: built-in scripts are not supported", _guard("bad_path"));
			return;
		}
		if (!FileAccess::exists(existing)) {
			_record(p_step, "refused", "RAH guard: the script file does not exist", _guard("not_found"));
			return;
		}
		Ref<Script> script = ResourceLoader::load(existing, "Script");
		if (script.is_valid()) {
			const String base = script->get_instance_base_type();
			for (Node *n : nodes) {
				if (!ClassDB::is_parent_class(n->get_class(), base)) {
					_record(p_step, "refused", "RAH guard: the script does not fit this node type", _guard("incompatible_base"));
					return;
				}
			}
		}
	} else {
		if (FileAccess::exists(created)) {
			_record(p_step, "refused", "RAH guard: the new script's file exists (the dialog would load it)", _guard("exists"));
			return;
		}
		if (!inherits.is_empty() && ClassDB::class_exists(inherits)) {
			for (Node *n : nodes) {
				if (!ClassDB::is_parent_class(n->get_class(), inherits)) {
					_record(p_step, "refused", "RAH guard: the base does not fit this node type", _guard("incompatible_base"));
					return;
				}
			}
		}
	}
	const uint64_t before = _history_version();
	// The Attach Script menu item: configures and opens the Script Create dialog.
	RAHReferenceAccess::tool_selected(dock, RAHReferenceAccess::tool_attach_script(), false);
	ScriptCreateDialog *dialog = dock->get_script_create_dialog();
	// The dialog refreshes through the validation panel on the next idle frame; a person's
	// clicks take frames, so let the queued updates run after each edit.
	MessageQueue::get_singleton()->flush();
	if (!dialog->is_visible()) {
		_record(p_step, "refused", _take_dialog_messages(dock));
		return;
	}
	if (!inherits.is_empty()) {
		RAHReferenceAccess::script_parent(dialog, inherits);
		MessageQueue::get_singleton()->flush();
	}
	const String file = existing.is_empty() ? created : existing;
	RAHReferenceAccess::script_path(dialog, file);
	MessageQueue::get_singleton()->flush();
	if (RAHReferenceAccess::script_is_new(dialog) != existing.is_empty()) {
		dialog->hide();
		_record(p_step, "error", "the dialog is in the wrong mode for this case");
		return;
	}
	const String template_name = p_step.get("template", "");
	if (!template_name.is_empty() && !RAHReferenceAccess::script_uses_templates(dialog)) {
		// With Use Template off the menu holds only "Empty" and a template cannot be picked: a person
		// clicks the checkbox first, which refills the menu on the next idle frame.
		RAHReferenceAccess::script_use_templates(dialog, true);
		MessageQueue::get_singleton()->flush();
	}
	if (!template_name.is_empty() && !RAHReferenceAccess::script_template(dialog, template_name)) {
		dialog->hide();
		_record(p_step, "refused", "RAH guard: the dialog offers no such template", _guard("template_not_found"));
		return;
	}
	Button *ok = dialog->get_ok_button();
	if (ok->is_disabled()) {
		dialog->hide();
		_record(p_step, "refused", "the dialog's Create/Load button is disabled");
		return;
	}
	Dictionary extra;
	extra["dialog_path"] = RAHReferenceAccess::script_path_text(dialog);
	// A click on the dialog's Create or Load button.
	ok->emit_signal(SceneStringName(pressed));
	const String messages = _take_dialog_messages(dock);
	if (_history_version() == before) {
		_record(p_step, messages.is_empty() ? "noop" : "refused", messages, extra);
		return;
	}
	_record(p_step, "done", messages, extra);
}

void RAHReferenceDriver::_step_detach_script(const Dictionary &p_step) {
	SceneTreeDock *dock = SceneTreeDock::get_singleton();
	String error;
	Vector<Node *> nodes;
	if (!_select(p_step.get("nodes", Array()), error, &nodes)) {
		_record(p_step, "error", error);
		return;
	}
	Node *root = EditorNode::get_singleton()->get_edited_scene();
	bool any = false;
	for (Node *n : nodes) {
		const String reason = _unlisted(root, n);
		if (!reason.is_empty()) {
			_record(p_step, "refused", "RAH guard: the Scene dock does not list this node (" + reason + ")", _guard(reason));
			return;
		}
		const Ref<Script> existing = n->get_script();
		if (existing != EditorNode::get_singleton()->get_object_custom_type_base(n)) {
			any = true;
		}
	}
	if (!any) {
		_record(p_step, "refused", "RAH guard: no selected node has a script to detach (the menu item is hidden)", _guard("no_script"));
		return;
	}
	const uint64_t before = _history_version();
	RAHReferenceAccess::tool_selected(dock, RAHReferenceAccess::tool_detach_script(), false);
	const String messages = _take_dialog_messages(dock);
	if (_history_version() == before) {
		_record(p_step, messages.is_empty() ? "noop" : "refused", messages);
		return;
	}
	_record(p_step, "done", messages);
}

void RAHReferenceDriver::_step_tier0(const Dictionary &p_step) {
	const String op = p_step["op"];
	const Dictionary args = p_step["arguments"];
	if (op == "import_set_options") {
		RAHReferenceAccess::reimport(args["path"], args["options"], args.get("importer", ""));
	} else if (op == "resource_create") {
		Ref<Resource> created = RAHReferenceAccess::new_resource(args["class"], args["path"]);
		if (created.is_null()) {
			_record(p_step, "error", "New Resource did not instantiate the selected class");
			return;
		}
		RAHReferenceAccess::save_new_resource(args["path"]);
	} else {
		String error;
		Object *object = nullptr;
		if (op == "set_property") {
			object = _resolve(args["node"], error);
		} else {
			Ref<Resource> base = ResourceLoader::load(args["path"]);
			edited_resource = args.has("sub_resource") ? ResourceCache::get_ref(String(args["path"]) + "::" + String(args["sub_resource"])) : base;
			object = edited_resource.ptr();
		}
		if (!object) {
			_record(p_step, "error", "property target unavailable");
			return;
		}
		Variant value = args["value"];
		if (value.get_type() == Variant::DICTIONARY) {
			value = RAHReferenceAccess::picker_value(object, value);
		}
		RAHReferenceAccess::inspector_set(InspectorDock::get_singleton()->get_inspector(), object, args["property"], value);
	}
	_record(p_step, "done", "");
}

void RAHReferenceDriver::_step_save(const Dictionary &p_step) {
	const String label = p_step.get("label", "op");
	if (refused) {
		_record(p_step, "skipped", "the operation was refused; nothing to save");
		return;
	}
	String error;
	if (!_edited_root(error)) {
		_record(p_step, "error", error);
		return;
	}
	const String scene = plan.get("scene", "");
	// The Save Scene action minus its thumbnail (which only writes the editor cache).
	if (bool(plan.get("save_scene", true))) {
		EditorNode::get_singleton()->save_scene_if_open(scene);
	} else if (edited_resource.is_valid() && !edited_resource->is_built_in()) {
		EditorNode::get_singleton()->save_resource_in_path(edited_resource, edited_resource->get_path());
	}
	if (bool(plan.get("save_scene", true)) && !bool(plan.get("global_history_stays_unsaved", false)) && EditorUndoRedoManager::get_singleton()->is_history_unsaved(_history_id())) {
		_record(p_step, "error", "the scene is still marked unsaved after save_scene_if_open");
		return;
	}
	const String project = ProjectSettings::get_singleton()->globalize_path("res://");
	const Error err = _copy_project_files(project, out_dir.path_join(label));
	if (err != OK) {
		_record(p_step, "error", vformat("copying the project files failed with error %d", (int)err));
		return;
	}
	Dictionary extra;
	extra["label"] = label;
	extra["history"] = _history();
	// The editor's node selection, as sorted scene-relative paths (the selection is a set).
	Array selection;
	Node *selection_root = EditorNode::get_singleton()->get_edited_scene();
	for (Node *n : EditorNode::get_singleton()->get_editor_selection()->get_full_selected_node_list()) {
		selection.push_back(String(selection_root->get_path_to(n)));
	}
	selection.sort();
	extra["selection"] = selection;
	_record(p_step, "done", "", extra);
}

void RAHReferenceDriver::_step_undo_redo(const Dictionary &p_step, bool p_undo) {
	String error;
	if (!_edited_root(error)) {
		_record(p_step, "error", error);
		return;
	}
	const int count = p_step.get("count", 1);
	EditorUndoRedoManager *manager = EditorUndoRedoManager::get_singleton();
	const int id = _history_id();
	PackedStringArray actions;
	for (int i = 0; i < count; i++) {
		EditorUndoRedoManager::History &history = manager->get_or_create_history(id);
		const List<EditorUndoRedoManager::Action> &stack = p_undo ? history.undo_stack : history.redo_stack;
		if (stack.is_empty()) {
			Dictionary extra;
			extra["actions"] = actions;
			_record(p_step, "error", vformat("nothing to %s at step %d of %d", p_undo ? "undo" : "redo", i + 1, count), extra);
			return;
		}
		actions.push_back(stack.back()->get().action_name);
		const bool ok = p_undo ? manager->undo_history(id) : manager->redo_history(id);
		if (!ok) {
			Dictionary extra;
			extra["actions"] = actions;
			_record(p_step, "error", String(p_undo ? "undo" : "redo") + " reported failure", extra);
			return;
		}
	}
	Dictionary extra;
	extra["actions"] = actions;
	_record(p_step, "done", "", extra);
}

// --- File operations (FileSystem dock) -------------------------------------------------------
//
// These steps drive the dock as a person does: the context-menu command (_file_option), the
// dialog or edited field, and the confirmation. Where RAH refuses something the dock would do
// differently (or would let the operating system decide), the step records a `guard` and does not
// run the stock handler, as the scene steps do. RAH's decisions: M6C-D5 (path and name guards),
// M6C-D6 (protected paths, sidecars, the open scene) and M6C-D7 (delete with dependents).

static String _normalize_res_path(const String &p_input, bool &r_ok) {
	r_ok = false;
	if (!p_input.begins_with("res://") || p_input.contains("\\")) {
		return String();
	}
	PackedStringArray segments;
	for (const String &segment : p_input.trim_prefix("res://").split("/", false)) {
		if (segment == ".." || segment.to_lower() == ".godot" || segment.contains(":") || (segment != "." && (segment.ends_with(".") || segment.ends_with(" ")))) {
			return String();
		}
		if (segment != ".") {
			segments.push_back(segment);
		}
	}
	r_ok = true;
	return "res://" + String("/").join(segments);
}

static bool _is_protected_path(const String &p_path) {
	const String lower = p_path.to_lower();
	return lower == "res://project.godot" || lower == "res://addons/rah_bridge" || lower.begins_with("res://addons/rah_bridge/");
}

// The protected path a folder holds (decision M6C-D6, review round): moving, renaming or deleting the folder
// would carry the bridge add-on with it. Only an installed bridge counts.
static bool _path_inside(const String &p_path, const String &p_folder);

static String _protected_descendant(const String &p_folder) {
	const String bridge = "res://addons/rah_bridge";
	if (_path_inside(bridge, p_folder.to_lower()) && DirAccess::exists(bridge)) {
		return bridge;
	}
	return String();
}

static bool _sidecar_name(const String &p_name) {
	const String extension = p_name.get_extension().to_lower();
	return extension == "import" || extension == "uid";
}

static bool _path_exists(const String &p_path) {
	return FileAccess::exists(p_path) || DirAccess::exists(p_path);
}

static bool _path_inside(const String &p_path, const String &p_folder) {
	return p_path.begins_with(p_folder == "res://" ? p_folder : p_folder + "/");
}

static void _digest_folder(const String &p_folder, bool p_root, Dictionary &r_digest) {
	Ref<DirAccess> directory = DirAccess::open(p_folder);
	if (directory.is_null()) {
		return;
	}
	directory->list_dir_begin();
	for (String name = directory->get_next(); !name.is_empty(); name = directory->get_next()) {
		if (name == "." || name == ".." || (p_root && name == ".godot")) {
			continue;
		}
		const String path = p_folder.path_join(name);
		if (directory->current_is_dir()) {
			r_digest["dir:" + path] = "";
			_digest_folder(path, false, r_digest);
		} else {
			r_digest[path] = FileAccess::get_sha256(path);
		}
	}
	directory->list_dir_end();
}

static Dictionary _project_digest() {
	Dictionary digest;
	_digest_folder("res://", true, digest);
	return digest;
}

// Validates a dock command's item as RAH's file tools do. Returns false with either a RAH guard
// (reason the dock cannot express) or a natural refusal (what the dock itself does).
static bool _file_item(const Variant &p_input, String &r_path, bool &r_folder, String &r_guard, String &r_natural, bool p_destructive = true) {
	bool ok = false;
	r_path = _normalize_res_path(p_input, ok);
	if (!ok) {
		r_guard = "bad_path";
		return false;
	}
	if (r_path == "res://") {
		r_natural = "the dock offers no such command for the project root";
		return false;
	}
	if (_is_protected_path(r_path)) {
		r_guard = "protected";
		return false;
	}
	r_folder = DirAccess::exists(r_path);
	if (!r_folder && !FileAccess::exists(r_path)) {
		r_guard = "not_found";
		return false;
	}
	if (!r_folder && _sidecar_name(r_path)) {
		r_guard = "sidecar";
		return false;
	}
	if (r_folder && p_destructive && !_protected_descendant(r_path).is_empty()) {
		r_guard = "protected_descendant";
		return false;
	}
	return true;
}

static bool _extra_invalid_name(const String &p_name) {
	return p_name.contains_char('*') || p_name.contains_char('|') || p_name.contains_char('>') || p_name.contains_char('<') || p_name.contains_char('?') || p_name.contains_char('"') || p_name.ends_with(".") || p_name.ends_with(" ");
}

static String _selected_argument(const String &p_path, bool p_folder) {
	return p_folder ? p_path + "/" : p_path;
}

static TreeItem *_find_tree_item(TreeItem *p_item, const String &p_path) {
	for (TreeItem *item = p_item; item; item = item->get_next()) {
		if (String(item->get_metadata(0)) == p_path) {
			return item;
		}
		TreeItem *found = _find_tree_item(item->get_first_child(), p_path);
		if (found) {
			return found;
		}
	}
	return nullptr;
}

void RAHReferenceDriver::_finish_file_step(const Dictionary &p_step, const Dictionary &p_before, const String &p_messages, Dictionary p_extra) {
	const Dictionary after = _project_digest();
	const bool changed = after != p_before;
	if (!p_messages.is_empty()) {
		p_extra["messages"] = p_messages;
	}
	// The dock reports every failure as an I/O error, a warning or a prompt it was asked to answer.
	// A message makes the step a refusal even when the dock changed files on the way (it saves the
	// open dependents and project.godot before it finds out that a move fails).
	if (!p_messages.is_empty()) {
		p_extra["side_effects"] = changed;
		_record(p_step, "refused", p_messages, p_extra);
	} else {
		_record(p_step, changed ? "done" : "noop", String(), p_extra);
	}
}

void RAHReferenceDriver::_refuse_file_step(const Dictionary &p_step, const String &p_guard, const String &p_natural) {
	if (!p_guard.is_empty()) {
		_record(p_step, "refused", "RAH guard: " + p_guard, _guard(p_guard));
	} else {
		_record(p_step, "refused", p_natural);
	}
}

void RAHReferenceDriver::_step_file_rename(const Dictionary &p_step) {
	FileSystemDock *dock = FileSystemDock::get_singleton();
	String path, guard, natural;
	bool folder = false;
	if (!_file_item(p_step.get("path", ""), path, folder, guard, natural)) {
		_refuse_file_step(p_step, guard, natural);
		return;
	}
	const String name = String(p_step.get("name", "")).strip_edges();
	// What the rename field itself refuses (shown as warnings); everything else is RAH's.
	bool dock_refuses = name.is_empty() || name.contains_char('/') || name.contains_char('\\') || name.contains_char(':') || name[0] == '.';
	if (!dock_refuses && !folder && _sidecar_name(name)) {
		// RAH reserves these names before the extension rule the field applies.
		_refuse_file_step(p_step, "sidecar_target", String());
		return;
	}
	if (!dock_refuses && !folder && path.get_extension() != name.get_extension() && !EditorFileSystem::get_singleton()->get_valid_extensions().has(name.get_extension())) {
		dock_refuses = true;
	}
	if (!dock_refuses) {
		if (_extra_invalid_name(name)) {
			_refuse_file_step(p_step, "invalid_name", String());
			return;
		}
		const String target = path.get_base_dir().path_join(name);
		if (target == path) {
			_refuse_file_step(p_step, "same_name", String());
			return;
		}
		if (target.to_lower() == path.to_lower()) {
			_refuse_file_step(p_step, "case_only", String());
			return;
		}
		if (_is_protected_path(target)) {
			_refuse_file_step(p_step, "protected", String());
			return;
		}
		if (!_path_exists(target) && !folder && (FileAccess::exists(target + ".import") || FileAccess::exists(target + ".uid"))) {
			_refuse_file_step(p_step, "sidecar_exists", String());
			return;
		}
	}
	RAHReferenceAccess::editor_messages();
	const Dictionary before = _project_digest();
	// The Rename command selects the item and edits its tree entry; the edited text is the new name.
	const String selected = _selected_argument(path, folder);
	Tree *tree = dock->get_tree_control();
	TreeItem *item = _find_tree_item(tree->get_root(), selected);
	if (!item) {
		_record(p_step, "error", "the FileSystem tree has no entry for " + selected);
		return;
	}
	tree->set_selected(item, 0);
	RAHReferenceAccess::file_option(dock, RAHReferenceAccess::menu_rename(), Vector<String>{ selected });
	RAHReferenceAccess::tree_edit_and_submit(tree, item, p_step.get("name", ""));
	_finish_file_step(p_step, before, RAHReferenceAccess::editor_messages());
}

void RAHReferenceDriver::_step_file_move(const Dictionary &p_step) {
	FileSystemDock *dock = FileSystemDock::get_singleton();
	String guard, natural;
	const Array inputs = p_step.get("paths", Array());
	Vector<String> paths;
	Vector<bool> folders;
	HashSet<String> seen;
	for (const Variant &input : inputs) {
		String path;
		bool folder = false;
		if (!_file_item(input, path, folder, guard, natural)) {
			_refuse_file_step(p_step, guard, natural);
			return;
		}
		if (seen.has(path.to_lower())) {
			_refuse_file_step(p_step, "duplicate", String());
			return;
		}
		seen.insert(path.to_lower());
		paths.push_back(path);
		folders.push_back(folder);
	}
	bool ok = false;
	const String to = _normalize_res_path(p_step.get("to", ""), ok);
	if (!ok) {
		_refuse_file_step(p_step, "bad_path", String());
		return;
	}
	if (_is_protected_path(to)) {
		_refuse_file_step(p_step, "protected", String());
		return;
	}
	const bool create_folder = p_step.get("create_folder", false);
	if (FileAccess::exists(to)) {
		_refuse_file_step(p_step, "target_not_folder", String());
		return;
	}
	if (!DirAccess::exists(to) && !create_folder) {
		_refuse_file_step(p_step, "target_folder", String());
		return;
	}
	// RAH's per-item guards, in the order of the dock's list (the Move command reverses a sorted selection).
	Vector<String> targets;
	HashSet<String> target_names;
	for (int i = 0; i < paths.size(); i++) {
		const String target = to.path_join(paths[i].get_file());
		if (_is_protected_path(target)) {
			_refuse_file_step(p_step, "protected", String());
			return;
		}
		if (!folders[i] && _sidecar_name(target)) {
			_refuse_file_step(p_step, "sidecar_target", String());
			return;
		}
		if (target == paths[i]) {
			_refuse_file_step(p_step, "same_path", String());
			return;
		}
		bool nested = false;
		for (int j = 0; j < paths.size(); j++) {
			nested = nested || (folders[j] && i != j && _path_inside(paths[i].to_lower(), paths[j].to_lower()));
		}
		if (nested) {
			continue; // The dock drops items inside another selected folder.
		}
		if (target_names.has(target.to_lower())) {
			_refuse_file_step(p_step, "duplicate_target", String());
			return;
		}
		target_names.insert(target.to_lower());
		if (!folders[i] && !_path_exists(target) && (FileAccess::exists(target + ".import") || FileAccess::exists(target + ".uid"))) {
			_refuse_file_step(p_step, "sidecar_exists", String());
			return;
		}
	}
	RAHReferenceAccess::editor_messages();
	const Dictionary before = _project_digest();
	if (!DirAccess::exists(to)) {
		// The Move dialog's Create Folder button.
		dock->create_directory(to, "res://");
	}
	Vector<String> selected;
	for (int i = 0; i < paths.size(); i++) {
		selected.push_back(_selected_argument(paths[i], folders[i]));
	}
	RAHReferenceAccess::file_option(dock, RAHReferenceAccess::menu_move(), selected);
	RAHReferenceAccess::hide_move_dialog(dock);
	if (RAHReferenceAccess::to_move_count(dock) == 0) {
		_record(p_step, "refused", "the Move command listed nothing to move");
		return;
	}
	RAHReferenceAccess::move_confirm(dock, to);
	String messages;
	if (RAHReferenceAccess::overwrite_open(dock)) {
		if (bool(p_step.get("overwrite", false))) {
			RAHReferenceAccess::overwrite_answer(dock, true);
		} else {
			messages = RAHReferenceAccess::overwrite_text(dock);
			RAHReferenceAccess::overwrite_cancel(dock);
		}
	}
	const String after = RAHReferenceAccess::editor_messages();
	messages = messages.is_empty() ? after : (after.is_empty() ? messages : messages + " | " + after);
	_finish_file_step(p_step, before, messages);
}

void RAHReferenceDriver::_step_file_duplicate(const Dictionary &p_step) {
	FileSystemDock *dock = FileSystemDock::get_singleton();
	String path, guard, natural;
	bool folder = false;
	if (!_file_item(p_step.get("path", ""), path, folder, guard, natural, false)) {
		_refuse_file_step(p_step, guard, natural);
		return;
	}
	bool ok = false;
	const String target = _normalize_res_path(p_step.get("to", ""), ok);
	if (!ok) {
		_refuse_file_step(p_step, "bad_path", String());
		return;
	}
	if (target == "res://") {
		_refuse_file_step(p_step, "root", String());
		return;
	}
	if (_is_protected_path(target)) {
		_refuse_file_step(p_step, "protected", String());
		return;
	}
	if (!folder && _sidecar_name(target)) {
		_refuse_file_step(p_step, "sidecar_target", String());
		return;
	}
	// The Duplicate dialog names the copy relative to the item's folder.
	const String base = path.get_base_dir();
	if (!_path_inside(target, base)) {
		_record(p_step, "error", "the Duplicate dialog can only name a copy below the item's folder");
		return;
	}
	const String relative = target.trim_prefix(base == "res://" ? base : base + "/");
	RAHReferenceAccess::editor_messages();
	const Dictionary before = _project_digest();
	RAHReferenceAccess::file_option(dock, RAHReferenceAccess::menu_duplicate(), Vector<String>{ _selected_argument(path, folder) });
	DirectoryCreateDialog *dialog = RAHReferenceAccess::name_dialog(dock);
	const String error = RAHReferenceAccess::name_error(dialog, relative);
	if (!error.is_empty()) {
		dialog->hide();
		_record(p_step, "refused", error);
		return;
	}
	// Past the dialog's own validation: names RAH refuses on every platform.
	for (const String &part : relative.split("/")) {
		if (_extra_invalid_name(part)) {
			dialog->hide();
			_refuse_file_step(p_step, "invalid_name", String());
			return;
		}
	}
	if (!folder && !_path_exists(target) && (FileAccess::exists(target + ".import") || FileAccess::exists(target + ".uid"))) {
		dialog->hide();
		_refuse_file_step(p_step, "sidecar_exists", String());
		return;
	}
	RAHReferenceAccess::name_enter(dialog, relative);
	dialog->hide();
	_finish_file_step(p_step, before, RAHReferenceAccess::editor_messages());
}

void RAHReferenceDriver::_step_file_delete(const Dictionary &p_step) {
	FileSystemDock *dock = FileSystemDock::get_singleton();
	if (delete_pending) {
		// Phase two: the person presses Remove once the dialog's own scan has finished (the dialog
		// starts one when it opens, and a click in the same frame would race with it).
		delete_pending = false;
		DependencyRemoveDialog *dialog = RAHReferenceAccess::remove_dialog(dock);
		RAHReferenceAccess::remove_confirm(dialog);
		dialog->hide();
		_finish_file_step(p_step, delete_before, RAHReferenceAccess::editor_messages(), delete_extra);
		return;
	}
	String guard, natural;
	const Array inputs = p_step.get("paths", Array());
	Vector<String> paths;
	Vector<bool> folders;
	HashSet<String> seen;
	for (const Variant &input : inputs) {
		String path;
		bool folder = false;
		if (!_file_item(input, path, folder, guard, natural)) {
			_refuse_file_step(p_step, guard, natural);
			return;
		}
		if (seen.has(path.to_lower())) {
			_refuse_file_step(p_step, "duplicate", String());
			return;
		}
		seen.insert(path.to_lower());
		paths.push_back(path);
		folders.push_back(folder);
	}
	const auto removed = [&](const String &p_path) {
		for (int i = 0; i < paths.size(); i++) {
			if (folders[i] ? (p_path == paths[i] || _path_inside(p_path, paths[i])) : p_path == paths[i]) {
				return true;
			}
		}
		return false;
	};
	EditorData &data = EditorNode::get_editor_data();
	for (int i = 0; i < data.get_edited_scene_count(); i++) {
		const String open = data.get_scene_path(i);
		if (!open.is_empty() && removed(open)) {
			_refuse_file_step(p_step, "open_scene", String());
			return;
		}
	}
	RAHReferenceAccess::editor_messages();
	const Dictionary before = _project_digest();
	Vector<String> selected;
	for (int i = 0; i < paths.size(); i++) {
		selected.push_back(_selected_argument(paths[i], folders[i]));
	}
	// The Remove command: the dialog lists what depends on the files. The dialog does not look at autoloads.
	RAHReferenceAccess::file_option(dock, RAHReferenceAccess::menu_remove(), selected);
	DependencyRemoveDialog *dialog = RAHReferenceAccess::remove_dialog(dock);
	Array listed;
	if (RAHReferenceAccess::remove_lists_dependents(dialog)) {
		RAHReferenceAccess::remove_dependents(dialog, RAHReferenceAccess::remove_tree(dialog)->get_root(), listed);
	}
	bool depends = !listed.is_empty();
	List<PropertyInfo> settings;
	ProjectSettings::get_singleton()->get_property_list(&settings);
	for (const PropertyInfo &setting : settings) {
		if (setting.name.begins_with("autoload/") && removed(ResourceUID::ensure_path(String(ProjectSettings::get_singleton()->get_setting(setting.name)).trim_prefix("*")))) {
			depends = true;
		}
	}
	Dictionary extra;
	extra["dependents_listed"] = listed.size();
	if (depends && !bool(p_step.get("force", false))) {
		dialog->hide();
		_record(p_step, "refused", "RAH guard: dependents", _guard("dependents"));
		return;
	}
	// Phase one is done; run the step again when the editor is idle.
	delete_pending = true;
	delete_before = before;
	delete_extra = extra;
	next_step--;
}

// --- Tile operations (M6c step 5c) --------------------------------------------------------
//
// The TileSet editor's atlas commands and the TileMapLayer editor's brushes, driven as a person does: the TileSet is
// opened in the editor, a source is clicked in the list, and the command is the menu item, the inspector field, the
// Setup tool's drag or the Delete command. The brushes are set on the panel's own controls (the palette selection, the
// Patterns list, the transform buttons, the toolbar and the Terrains tree and list) and the stroke is mouse events on
// the 2D viewport: a hover over the first cell, a press, the motions of a paint stroke and a release. The atlas view's
// pixel hit-testing is not driven: the Setup tool's drag and the Select tool's selection are applied to the cells
// the case names, with the editor's own drag and Delete code from there. RAH's guards are named as `guard` where the
// editor has no such refusal (M6C-D23 and after).

void RAHReferenceDriver::_step_tileset_open(const Dictionary &p_step) {
	if (refused) {
		_record(p_step, "skipped", "an earlier step was refused");
		return;
	}
	const String path = p_step.get("path", "");
	const String sub = p_step.get("sub_resource", "");
	Ref<Resource> base = ResourceLoader::load(path);
	Ref<TileSet> loaded = sub.is_empty() ? Ref<TileSet>(base) : Ref<TileSet>(ResourceCache::get_ref(path + "::" + sub));
	if (loaded.is_null()) {
		_record(p_step, "error", "the TileSet could not be loaded");
		return;
	}
	tile_set = loaded;
	edited_resource = sub.is_empty() ? base : Ref<Resource>();
	EditorNode::get_singleton()->push_item(loaded.ptr());
	TileSetEditor *editor = RAHReferenceAccess::tile_set_editor();
	if (!editor || RAHReferenceAccess::tile_set_of(editor) != loaded) {
		_record(p_step, "error", "the TileSet editor did not take the TileSet");
		return;
	}
	_record(p_step, "done", "");
}

void RAHReferenceDriver::_step_tileset_pick(const Dictionary &p_step) {
	if (refused) {
		_record(p_step, "skipped", "an earlier step was refused");
		return;
	}
	TileSetEditor *editor = RAHReferenceAccess::tile_set_editor();
	const int source = p_step.get("source", -1);
	if (!editor || !RAHReferenceAccess::source_pick(editor, source) || !RAHReferenceAccess::atlas_edited(RAHReferenceAccess::atlas_editor(editor)) || tile_set->get_source(source).ptr() != RAHReferenceAccess::atlas_edited(RAHReferenceAccess::atlas_editor(editor))) {
		_record(p_step, "error", "the sources list has no such atlas source");
		return;
	}
	_record(p_step, "done", "");
}

void RAHReferenceDriver::_step_tileset_edit(const Dictionary &p_step) {
	if (refused) {
		_record(p_step, "skipped", "an earlier step was refused");
		return;
	}
	const String op = p_step["op"];
	TileSetEditor *editor = RAHReferenceAccess::tile_set_editor();
	if (!editor || tile_set.is_null()) {
		_record(p_step, "error", "no TileSet is open");
		return;
	}
	TileSetAtlasSourceEditor *atlas = RAHReferenceAccess::atlas_editor(editor);
	const uint64_t before = _history_version();
	Dictionary extra;
	if (op == "tileset_atlas_add") {
		RAHReferenceAccess::atlas_add(editor, p_step.get("texture", ""));
		// The dialog that follows Add Atlas Source asks about creating tiles; the answer is No.
		extra["prompt"] = RAHReferenceAccess::atlas_prompt_open(editor);
		RAHReferenceAccess::atlas_prompt_no(editor);
	} else if (op == "tileset_atlas_set_property") {
		Variant value = p_step.get("value", Variant());
		const String property = p_step.get("property", "");
		if (property == "margins" || property == "separation" || property == "texture_region_size") {
			const Array pair = value;
			value = Vector2i(pair[0], pair[1]);
		}
		RAHReferenceAccess::atlas_inspector_set(atlas, property, value);
	} else if (op == "tileset_tiles_auto") {
		const String mode = p_step.get("mode", "");
		RAHReferenceAccess::atlas_menu_auto(atlas, mode == "create_opaque" ? 0 : (mode == "remove_transparent" ? 1 : 2));
	} else if (op == "tileset_tiles_create") {
		const Array tiles = p_step.get("tiles", Array());
		Vector<Vector2i> cells;
		Vector2i size(1, 1);
		for (int i = 0; i < tiles.size(); i++) {
			const Dictionary tile = tiles[i];
			const Array coords = tile.get("atlas_coords", Array());
			cells.push_back(Vector2i(coords[0], coords[1]));
			if (tile.has("size")) {
				const Array pair = tile["size"];
				size = Vector2i(pair[0], pair[1]);
			}
		}
		if (size != Vector2i(1, 1)) {
			RAHReferenceAccess::atlas_drag_big(atlas, cells[0], size);
		} else {
			RAHReferenceAccess::atlas_drag_create(atlas, cells);
		}
	} else if (op == "tileset_tiles_remove") {
		Vector<TileSetAtlasSourceEditor::TileSelection> selection;
		const Array tiles = p_step.get("tiles", Array());
		for (int i = 0; i < tiles.size(); i++) {
			const Dictionary tile = tiles[i];
			const Array coords = tile.get("atlas_coords", Array());
			TileSetAtlasSourceEditor::TileSelection selected;
			selected.tile = Vector2i(coords[0], coords[1]);
			selected.alternative = tile.get("alternative", 0);
			selection.push_back(selected);
		}
		RAHReferenceAccess::atlas_select_delete(atlas, selection);
	} else if (op == "tileset_alternative_create") {
		const Array coords = p_step.get("atlas_coords", Array());
		RAHReferenceAccess::atlas_alternative(atlas, Vector2i(coords[0], coords[1]));
	}
	if (_history_version() == before) {
		_record(p_step, "noop", "the editor recorded no action", extra);
		return;
	}
	_record(p_step, "done", "", extra);
}

void RAHReferenceDriver::_step_tilemap_open(const Dictionary &p_step) {
	if (refused) {
		_record(p_step, "skipped", "an earlier step was refused");
		return;
	}
	String error;
	Node *root = EditorNode::get_singleton()->get_edited_scene();
	Node *node = _resolve(p_step.get("node", "."), error);
	if (!node || !root) {
		_record(p_step, "error", error.is_empty() ? "no edited scene" : error);
		return;
	}
	if (node->is_class("TileMap") || (node->get_parent() && node->get_parent()->is_class("TileMap"))) {
		_record(p_step, "refused", "RAH guard: the deprecated TileMap is not supported", _guard("deprecated_tile_map"));
		return;
	}
	TileMapLayer *layer = Object::cast_to<TileMapLayer>(node);
	if (!layer) {
		_record(p_step, "refused", "RAH guard: the node is not a TileMapLayer", _guard("not_tile_map_layer"));
		return;
	}
	const String hidden = _unlisted(root, node);
	if (!hidden.is_empty()) {
		_record(p_step, "refused", "RAH guard: the Scene dock does not list this node (" + hidden + ")", _guard(hidden));
		return;
	}
	// The panel shows no tools for these layers (its cant_edit_label); RAH names the reason.
	if (!layer->is_enabled()) {
		_record(p_step, "refused", "RAH guard: the layer is disabled", _guard("layer_disabled"));
		return;
	}
	if (!layer->is_visible_in_tree()) {
		_record(p_step, "refused", "RAH guard: the layer is hidden", _guard("layer_hidden"));
		return;
	}
	if (layer->get_tile_set().is_null()) {
		_record(p_step, "refused", "RAH guard: the layer has no TileSet", _guard("no_tile_set"));
		return;
	}
	EditorNode::get_singleton()->push_item(layer);
	TileMapLayerEditor *panel = RAHReferenceAccess::map_editor();
	if (!panel || RAHReferenceAccess::map_edited(panel) != layer->get_instance_id() || RAHReferenceAccess::map_multi(panel)) {
		_record(p_step, "error", "the TileMapLayer editor did not take the layer");
		return;
	}
	tile_layer = layer->get_instance_id();
	tile_set = layer->get_tile_set();
	const String tab = p_step.get("tab", "tiles");
	RAHReferenceAccess::map_tab(panel, tab == "terrains" ? 2 : (tab == "patterns" ? 1 : 0));
	_record(p_step, "done", "");
}

void RAHReferenceDriver::_step_tilemap_brush(const Dictionary &p_step) {
	if (refused) {
		_record(p_step, "skipped", "an earlier step was refused");
		return;
	}
	TileMapLayerEditor *panel = RAHReferenceAccess::map_editor();
	TileMapLayerEditorTilesPlugin *tiles = panel ? RAHReferenceAccess::map_tiles(panel) : nullptr;
	if (!tiles) {
		_record(p_step, "error", "the Tiles editor is not available");
		return;
	}
	Dictionary extra;
	if (p_step.has("tiles")) {
		Vector<TileMapCell> cells;
		const Array tiles_array = p_step["tiles"];
		for (int i = 0; i < tiles_array.size(); i++) {
			const Dictionary tile = tiles_array[i];
			const Array coords = tile.get("atlas_coords", Array());
			cells.push_back(TileMapCell(tile.get("source", 0), Vector2i(coords[0], coords[1]), tile.get("alternative", 0)));
		}
		RAHReferenceAccess::tiles_select(tiles, cells);
	} else if (p_step.has("pattern")) {
		if (!RAHReferenceAccess::tiles_pattern(tiles, p_step["pattern"])) {
			_record(p_step, "error", "the Patterns list has no such pattern");
			return;
		}
	}
	const Array transforms = p_step.get("transform", Array());
	for (int i = 0; i < transforms.size(); i++) {
		const String name = transforms[i];
		const int which = name == "rotate_left" ? 0 : (name == "rotate_right" ? 1 : (name == "flip_h" ? 2 : 3));
		if (!RAHReferenceAccess::tiles_transform(tiles, which)) {
			_record(p_step, "refused", "the editor disables the transform button", _guard("transform_unavailable"));
			return;
		}
	}
	RAHReferenceAccess::tiles_options(tiles, p_step.get("random", false), p_step.get("scattering", 0.0), p_step.get("contiguous", true));
	extra["brush_cells"] = RAHReferenceAccess::tiles_brush(tiles)->get_used_cells().size();
	_record(p_step, "done", "", extra);
}

void RAHReferenceDriver::_step_tilemap_terrain(const Dictionary &p_step) {
	if (refused) {
		_record(p_step, "skipped", "an earlier step was refused");
		return;
	}
	TileMapLayerEditor *panel = RAHReferenceAccess::map_editor();
	TileMapLayerEditorTerrainsPlugin *terrains = panel ? RAHReferenceAccess::map_terrains(panel) : nullptr;
	if (!terrains || tile_set.is_null()) {
		_record(p_step, "error", "the Terrains editor is not available");
		return;
	}
	const int set = p_step.get("terrain_set", 0);
	const int terrain = p_step.get("terrain", 0);
	const String mode = p_step.get("mode", "connect");
	const int type = RAHReferenceAccess::terrains_type(mode);
	Array pattern;
	if (p_step.has("tile")) {
		const Dictionary tile = p_step["tile"];
		const Array coords = tile.get("atlas_coords", Array());
		const Ref<TileSetAtlasSource> atlas = tile_set->get_source(tile.get("source", 0));
		const TileData *data = atlas.is_valid() ? atlas->get_tile_data(Vector2i(coords[0], coords[1]), tile.get("alternative", 0)) : nullptr;
		if (!data) {
			_record(p_step, "error", "the tile has no data");
			return;
		}
		pattern = data->get_terrains_pattern().as_array();
	}
	const bool erase = p_step.get("erase", false);
	if (!erase && !RAHReferenceAccess::terrains_has_patterns(terrains, set, terrain)) {
		_record(p_step, "refused", "the Terrains palette has no tile of this terrain");
		return;
	}
	if (!RAHReferenceAccess::terrains_pick(terrains, set, terrain, type, pattern, tile_set)) {
		_record(p_step, "refused", "the Terrains palette has no such item");
		return;
	}
	RAHReferenceAccess::terrains_contiguous(terrains, p_step.get("contiguous", true));
	_record(p_step, "done", "");
}

static Ref<InputEventMouseMotion> _tile_motion(const Vector2 &p_position) {
	Ref<InputEventMouseMotion> motion;
	motion.instantiate();
	motion->set_position(p_position);
	motion->set_global_position(p_position);
	return motion;
}

static Ref<InputEventMouseButton> _tile_button(const Vector2 &p_position, bool p_pressed, MouseButton p_button) {
	Ref<InputEventMouseButton> button;
	button.instantiate();
	button->set_position(p_position);
	button->set_global_position(p_position);
	button->set_button_index(p_button);
	button->set_pressed(p_pressed);
	return button;
}

void RAHReferenceDriver::_step_tilemap_stroke(const Dictionary &p_step) {
	if (refused) {
		_record(p_step, "skipped", "an earlier step was refused");
		return;
	}
	TileMapLayer *layer = Object::cast_to<TileMapLayer>(ObjectDB::get_instance(tile_layer));
	TileMapLayerEditor *panel = RAHReferenceAccess::map_editor();
	if (!layer || !panel || tile_set.is_null()) {
		_record(p_step, "error", "no layer is open");
		return;
	}
	const String tool = p_step.get("tool", "paint");
	const int which = tool == "line" ? 1 : (tool == "rect" ? 2 : (tool == "bucket" ? 3 : 0));
	const bool terrain = p_step.get("terrain", false);
	const bool erase = p_step.get("erase", false);
	TileMapLayerEditorTilesPlugin *tiles = RAHReferenceAccess::map_tiles(panel);
	TileMapLayerEditorTerrainsPlugin *terrains = RAHReferenceAccess::map_terrains(panel);
	// The tool button, the eraser toggle, and the seed the random picks use.
	if (terrain) {
		RAHReferenceAccess::terrains_tool(terrains, which);
		RAHReferenceAccess::terrains_erase(terrains, false);
	} else {
		RAHReferenceAccess::tiles_tool(tiles, which);
		RAHReferenceAccess::tiles_erase(tiles, false);
	}
	if (p_step.has("seed")) {
		Math::seed(uint64_t(double(p_step["seed"])));
	}
	// Mouse positions: the layer's local position of a cell (its centre), placed so the brush's top-left cell lands on the
	// point for the paint and line tools of the Tiles plugin, then into the viewport control's space.
	Vector2 offset;
	if (!terrain && (which == 0 || which == 1) && (erase || !RAHReferenceAccess::tiles_random(tiles))) {
		offset = erase ? Vector2() : RAHReferenceAccess::tiles_brush_offset(tiles, RAHReferenceAccess::tiles_brush(tiles), tile_set);
	}
	CanvasItemEditor *canvas = CanvasItemEditor::get_singleton();
	Control *control = canvas->get_viewport_control();
	const Transform2D to_control = canvas->get_canvas_transform() * layer->get_global_transform_with_canvas();
	const Array points = p_step.get("points", Array());
	Vector<Vector2> positions;
	for (int i = 0; i < points.size(); i++) {
		const Array cell = points[i];
		positions.push_back(to_control.xform(tile_set->map_to_local(Vector2i(cell[0], cell[1])) + offset));
	}
	if (positions.is_empty()) {
		_record(p_step, "error", "no points");
		return;
	}
	// The mouse position the release reads is the engine's own (a headless display server has none): a motion parsed
	// by Input sets it. The plugin gets the event through the panel, as the canvas editor forwards it.
	const Transform2D to_window = control->get_global_transform_with_canvas();
	const MouseButton button = erase ? MouseButton::RIGHT : MouseButton::LEFT;
	const uint64_t before = _history_version();
	// The viewport's mouse position after each motion must be the one asked for: the release reads it.
	double mouse_error = 0;
	Array mouse_trace;
	auto hover = [&](const Vector2 &p_position) {
		Input::get_singleton()->parse_input_event(_tile_motion(to_window.xform(p_position)));
		Input::get_singleton()->flush_buffered_events(); // Motions are held back until the frame ends; the position is set when they are let through.
		mouse_error = MAX(mouse_error, double(control->get_local_mouse_position().distance_to(p_position)));
		mouse_trace.push_back(Array{ p_position.x, p_position.y, control->get_local_mouse_position().x, control->get_local_mouse_position().y, to_window.xform(p_position).x, to_window.xform(p_position).y, Input::get_singleton()->get_mouse_position().x, Input::get_singleton()->get_mouse_position().y, control->get_viewport()->get_mouse_position().x, control->get_viewport()->get_mouse_position().y });
		RAHReferenceAccess::map_forward(panel, _tile_motion(p_position));
	};
	hover(positions[0]);
	RAHReferenceAccess::map_forward(panel, _tile_button(positions[0], true, button));
	if (which == 0) {
		for (int i = 1; i < positions.size(); i++) {
			hover(positions[i]);
		}
	} else if (which == 1 || which == 2) {
		hover(positions[positions.size() - 1]);
	}
	RAHReferenceAccess::map_forward(panel, _tile_button(positions[positions.size() - 1], false, button));
	Dictionary extra;
	extra["mouse_error"] = mouse_error;
	if (mouse_error > 0.01) {
		extra["mouse_trace"] = mouse_trace;
		_record(p_step, "error", vformat("the viewport's mouse position does not follow the motion (off by %f)", mouse_error), extra);
		return;
	}
	if (_history_version() == before) {
		_record(p_step, "refused", "the editor recorded no action", extra);
		return;
	}
	_record(p_step, "done", "", extra);
}

void RAHReferenceDriver::_step_snapshot(const Dictionary &p_step) {
	const String label = p_step.get("label", "op");
	if (refused) {
		_record(p_step, "skipped", "the operation was refused; nothing to copy");
		return;
	}
	const String project = ProjectSettings::get_singleton()->globalize_path("res://");
	const Error err = _copy_project_files(project, out_dir.path_join(label));
	if (err != OK) {
		_record(p_step, "error", vformat("copying the project files failed with error %d", (int)err));
		return;
	}
	Dictionary extra;
	extra["label"] = label;
	EditorData &data = EditorNode::get_editor_data();
	Array scenes;
	for (int i = 0; i < data.get_edited_scene_count(); i++) {
		Dictionary scene;
		scene["path"] = data.get_scene_path(i);
		scene["unsaved"] = EditorUndoRedoManager::get_singleton()->is_history_unsaved(data.get_scene_history_id(i));
		scene["current"] = data.get_edited_scene_root(i) == EditorNode::get_singleton()->get_edited_scene();
		scenes.push_back(scene);
	}
	extra["scenes"] = scenes;
	if (EditorNode::get_singleton()->get_edited_scene()) {
		extra["history"] = _history();
	}
	_record(p_step, "done", "", extra);
}

// --- Animation keys (Animation panel) ---------------------------------------------------------
//
// These steps drive the Animation panel as a person does: select the AnimationPlayer (the panel then shows
// its assigned animation), click the Inspector's key icon on selected nodes (and answer the confirmation
// dialog), click keys, then press Delete or drag the selection. Where RAH refuses something the panel would
// do (or would answer with a silent default), the step records a `guard` and does not run the stock handler.
// RAH's decisions: M6C-D9 (targeting), M6C-D10 (insert), M6C-D11 (keys), M6C-D12 (move).

bool RAHReferenceDriver::_panel(const Dictionary &p_step, AnimationTrackEditor *&r_editor, Ref<Animation> &r_animation, String &r_error) const {
	Node *node = _resolve(p_step.get("player", "."), r_error);
	if (!node) {
		return false;
	}
	AnimationPlayer *player = Object::cast_to<AnimationPlayer>(node);
	const String name = p_step.get("animation", "");
	if (!player || !player->has_animation(name)) {
		r_error = "the step names no animation of an AnimationPlayer";
		return false;
	}
	if (RAHReferenceAccess::panel_player() != player) {
		r_error = "the Animation panel is not on the player";
		return false;
	}
	r_editor = RAHReferenceAccess::track_editor();
	r_animation = player->get_animation(name);
	if (!r_editor || r_editor->get_current_animation() != r_animation) {
		r_error = "the Animation panel does not show the animation";
		return false;
	}
	return true;
}

// The animation lives in the open scene (its history, and the scene file, hold it).
static bool _animation_in_scene(const Ref<Animation> &p_animation, const String &p_scene) {
	if (!p_animation->is_built_in()) {
		return false;
	}
	const String path = p_animation->get_path();
	return path.is_empty() || path.get_slice("::", 0) == p_scene;
}

void RAHReferenceDriver::_step_animation_edit(const Dictionary &p_step) {
	String error;
	if (!_edited_root(error)) {
		_record(p_step, "error", error);
		return;
	}
	const String player_path = p_step.get("player", ".");
	Node *node = _resolve(player_path, error);
	if (!node) {
		_record(p_step, "error", error);
		return;
	}
	AnimationPlayer *player = Object::cast_to<AnimationPlayer>(node);
	if (!player) {
		_record(p_step, "refused", "RAH guard: the node is not an AnimationPlayer", _guard("not_animation_player"));
		return;
	}
	const String name = p_step.get("animation", "");
	if (!player->has_animation(name)) {
		_record(p_step, "refused", "RAH guard: the player has no such animation", _guard("animation"));
		return;
	}
	// Choosing an animation other than the assigned one in the dropdown records a Change Animation step,
	// which is a view change and not part of the edit being compared; assign it first so none is recorded.
	if (player->get_assigned_animation() != name) {
		player->set_assigned_animation(name);
	}
	if (!_select(Array{ player_path }, error)) {
		_record(p_step, "error", error);
		return;
	}
	_record(p_step, "done", "");
}

void RAHReferenceDriver::_step_animation_key_insert(const Dictionary &p_step) {
	if (refused) {
		_record(p_step, "skipped", "an earlier step was refused");
		return;
	}
	AnimationTrackEditor *editor = nullptr;
	Ref<Animation> animation;
	String error;
	if (!_panel(p_step, editor, animation, error)) {
		_record(p_step, "error", error);
		return;
	}
	Node *root = EditorNode::get_singleton()->get_edited_scene();
	Vector<Node *> nodes;
	const Array paths = p_step.get("nodes", Array());
	for (int i = 0; i < paths.size(); i++) {
		Node *node = _resolve(paths[i], error);
		if (!node) {
			_record(p_step, "error", error);
			return;
		}
		nodes.push_back(node);
	}
	const String property = p_step.get("property", "");
	const float time = double(p_step.get("time", 0.0));
	if (!_animation_in_scene(animation, plan.get("scene", ""))) {
		_record(p_step, "refused", "RAH guard: the animation is not stored in this scene", _guard("external_animation"));
		return;
	}
	for (Node *node : nodes) {
		const String reason = _unlisted(root, node);
		if (!reason.is_empty()) {
			_record(p_step, "refused", "RAH guard: the Scene dock does not list this node (" + reason + ")", _guard(reason));
			return;
		}
	}
	if (property.contains_char(':')) {
		_record(p_step, "refused", "RAH guard: sub-resource properties are not supported", _guard("property_path"));
		return;
	}
	if (!RAHReferenceAccess::inspector_lists(InspectorDock::get_inspector_singleton(), property)) {
		_record(p_step, "refused", "RAH guard: the Inspector lists no such property", _guard("property"));
		return;
	}
	if (time < 0 || time > animation->get_length()) {
		_record(p_step, "refused", "RAH guard: the time lies outside the animation", _guard("time_out_of_range"));
		return;
	}
	// A key already at that time on a track the editor would key: the editor replaces it silently.
	const Array queued = RAHReferenceAccess::queue_entries(editor, nodes, property);
	if (queued.is_empty()) {
		_record(p_step, "error", "the editor queued no key");
		return;
	}
	for (const Variant &entry : queued) {
		const int track = Dictionary(entry)["track"];
		if (track < 0) {
			continue;
		}
		// A key only approximately at that time, or multiple serialized keys within CMP_EPSILON (E33).
		const int approx_found = animation->track_find_key(track, time, Animation::FIND_MODE_APPROX);
		const int count = animation->track_get_key_count(track);
		for (int existing = 0; existing < count; existing++) {
			const double existing_time = animation->track_get_key_time(track, existing);
			if (Math::is_equal_approx(existing_time, double(time)) && (existing_time != double(time) || approx_found != existing)) {
				_record(p_step, "refused", "RAH guard: a key lies near this time but not at it", _guard("inexact_overlap"));
				return;
			}
		}
	}
	for (const Variant &entry : queued) {
		const int track = Dictionary(entry)["track"];
		if (track >= 0 && animation->track_find_key(track, time, Animation::FIND_MODE_APPROX) != -1 && !bool(p_step.get("overwrite", false))) {
			_record(p_step, "refused", "RAH guard: a key exists at this time", _guard("key_exists"));
			return;
		}
	}
	const uint64_t before = _history_version();
	RAHReferenceAccess::set_cursor(editor, time);
	// The Inspector's key icon: the plugin clears the key selection, then keys the property.
	RAHReferenceAccess::clear_keys(editor);
	editor->insert_value_key(property, false);
	Dictionary extra;
	if (RAHReferenceAccess::dialog_open(editor)) {
		const bool offers_reset = RAHReferenceAccess::dialog_offers_reset(editor);
		const bool offers_bezier = RAHReferenceAccess::dialog_offers_bezier(editor);
		extra["dialog"] = true;
		extra["offers_reset"] = offers_reset;
		extra["offers_bezier"] = offers_bezier;
		const Variant reset_answer = p_step.get("reset", Variant());
		const Variant bezier_answer = p_step.get("bezier", Variant());
		if (reset_answer.get_type() == Variant::BOOL && bool(reset_answer) && !offers_reset) {
			RAHReferenceAccess::dialog_cancel(editor);
			_record(p_step, "refused", "RAH guard: the dialog does not offer RESET tracks", _guard("reset_unavailable"));
			return;
		}
		if (bezier_answer.get_type() == Variant::BOOL && bool(bezier_answer) && !offers_bezier) {
			RAHReferenceAccess::dialog_cancel(editor);
			_record(p_step, "refused", "RAH guard: the dialog does not offer Bezier curves", _guard("bezier_unavailable"));
			return;
		}
		const bool reset = reset_answer.get_type() == Variant::BOOL ? bool(reset_answer) : bool(EDITOR_GET("editors/animation/default_create_reset_tracks"));
		const bool bezier = bezier_answer.get_type() == Variant::BOOL ? bool(bezier_answer) : bool(EDITOR_GET("editors/animation/default_create_bezier_tracks"));
		RAHReferenceAccess::dialog_answer(editor, reset, bezier);
		RAHReferenceAccess::dialog_create(editor);
	}
	if (_history_version() == before) {
		_record(p_step, "error", "the Animation panel recorded no action");
		return;
	}
	_record(p_step, "done", "", extra);
}

// The keys of a step's `keys` list as the panel selects them: (track, key index), after the guards.
// Returns false after recording the guard or the error.
bool RAHReferenceDriver::_animation_keys(const Dictionary &p_step, const Ref<Animation> &p_animation, Vector<Vector2i> &r_keys) {
	r_keys.clear();
	const Array keys = p_step.get("keys", Array());
	for (int i = 0; i < keys.size(); i++) {
		const Dictionary item = keys[i];
		const int track = item["track"];
		if (track < 0 || track >= p_animation->get_track_count()) {
			_record(p_step, "refused", "RAH guard: no such track", _guard("track"));
			return false;
		}
		const int key = p_animation->track_find_key(track, double(item["time"]), Animation::FIND_MODE_APPROX);
		if (key < 0) {
			_record(p_step, "refused", "RAH guard: no key at that time", _guard("key"));
			return false;
		}
		r_keys.push_back(Vector2i(track, key));
	}
	return true;
}

// Clicks the keys: the first one plainly, the others with Shift (adding to the selection).
static void _click_keys(AnimationTrackEditor *p_editor, const Vector<Vector2i> &p_keys) {
	RAHReferenceAccess::clear_keys(p_editor);
	for (int i = 0; i < p_keys.size(); i++) {
		RAHReferenceAccess::click_key(p_editor, p_keys[i].y, i == 0, p_keys[i].x);
	}
}

void RAHReferenceDriver::_step_animation_key_delete(const Dictionary &p_step) {
	if (refused) {
		_record(p_step, "skipped", "an earlier step was refused");
		return;
	}
	AnimationTrackEditor *editor = nullptr;
	Ref<Animation> animation;
	String error;
	if (!_panel(p_step, editor, animation, error)) {
		_record(p_step, "error", error);
		return;
	}
	if (!_animation_in_scene(animation, plan.get("scene", ""))) {
		_record(p_step, "refused", "RAH guard: the animation is not stored in this scene", _guard("external_animation"));
		return;
	}
	Vector<Vector2i> keys;
	if (!_animation_keys(p_step, animation, keys)) {
		return;
	}
	const uint64_t before = _history_version();
	_click_keys(editor, keys);
	RAHReferenceAccess::delete_keys(editor);
	if (_history_version() == before) {
		_record(p_step, "error", "the Animation panel recorded no action");
		return;
	}
	_record(p_step, "done", "");
}

void RAHReferenceDriver::_step_animation_key_move(const Dictionary &p_step) {
	if (refused) {
		_record(p_step, "skipped", "an earlier step was refused");
		return;
	}
	AnimationTrackEditor *editor = nullptr;
	Ref<Animation> animation;
	String error;
	if (!_panel(p_step, editor, animation, error)) {
		_record(p_step, "error", error);
		return;
	}
	if (!_animation_in_scene(animation, plan.get("scene", ""))) {
		_record(p_step, "refused", "RAH guard: the animation is not stored in this scene", _guard("external_animation"));
		return;
	}
	Vector<Vector2i> keys;
	if (!_animation_keys(p_step, animation, keys)) {
		return;
	}
	const float offset = double(p_step.get("offset", 0.0));
	if (Math::abs(offset) <= CMP_EPSILON) {
		_record(p_step, "refused", "RAH guard: the editor commits no move for a zero offset", _guard("zero_offset"));
		return;
	}
	// Move Keys: a key may land before 0 (the drag does not clamp), and an unselected key at a moved key's
	// new time is removed (undo restores it).
	for (const Vector2i &key : keys) {
		const float to = float(animation->track_get_key_time(key.x, key.y)) + offset;
		if (to < 0) {
			_record(p_step, "refused", "RAH guard: a key would move before 0", _guard("time_out_of_range"));
			return;
		}
	}
	bool overlapped = false;
	bool inexact = false;
	for (int i = 0; i < keys.size(); i++) {
		const Vector2i &key = keys[i];
		const float from = float(animation->track_get_key_time(key.x, key.y));
		const float to = from + offset;
		// Scan every key on the track:
		// - at `from`, another key within CMP_EPSILON would be erased when stock undo reinserts at `from`;
		// - at `to`, a selected key within CMP_EPSILON could shadow an unselected key or divert FIND_MODE_APPROX.
		const int approx_found = animation->track_find_key(key.x, to, Animation::FIND_MODE_APPROX);
		const int count = animation->track_get_key_count(key.x);
		for (int other = 0; other < count; other++) {
			if (other == key.y) {
				continue;
			}
			const double other_time = animation->track_get_key_time(key.x, other);
			if (Math::is_equal_approx(other_time, double(from))) {
				inexact = true;
			}
			if (keys.has(Vector2i(key.x, other)) || !Math::is_equal_approx(other_time, double(to))) {
				continue;
			}
			overlapped = true;
			// Only approximately on the displaced key, or shadowed in stock FIND_MODE_APPROX (E33).
			inexact = inexact || other_time != double(to) || approx_found != other;
		}
		for (int j = 0; j < keys.size(); j++) {
			if (j == i || keys[j].x != key.x) {
				continue;
			}
			const float other_to = float(animation->track_get_key_time(keys[j].x, keys[j].y)) + offset;
			if (Math::is_equal_approx(double(other_to), double(to))) {
				inexact = true;
			}
		}
	}
	if (inexact) {
		_record(p_step, "refused", "RAH guard: a moved key would land near another key but not on it", _guard("inexact_overlap"));
		return;
	}
	if (overlapped && !bool(p_step.get("overwrite", false))) {
		_record(p_step, "refused", "RAH guard: a moved key would replace another key", _guard("key_exists"));
		return;
	}
	const uint64_t before = _history_version();
	_click_keys(editor, keys);
	RAHReferenceAccess::drag_keys(editor, offset);
	if (_history_version() == before) {
		_record(p_step, "error", "the Animation panel recorded no action");
		return;
	}
	_record(p_step, "done", "");
}

// --- Sprite art and SpriteFrames (M6c step 5b) -----------------------------------------------------
//
// The Sprite2D menu's four art commands (preview dialog, settings, Create) and the SpriteFrames panel's sheet
// dialog, animation list and animation controls. Where RAH refuses something the editor would do differently
// (silently clamp, rewrite or ignore), the step records a `guard` decided from stock facts and does not run the
// stock handler. RAH's decisions: M6C-D14 (Sprite2D targeting), D15 (parameters), D16 (geometry), D17 (Convert
// follows Change Type), D18 (one undo step for siblings; the stock records one per polygon, E35), D19
// (SpriteFrames targeting), D20 (sheet and grid), D21 (animation add and set) and D22 (the panel's selected
// animation and the node's animation are not changed). The confirm and the view steps run on separate frames,
// so the preview dialog's one-shot centering callback has run before a Convert replaces the node.

void RAHReferenceDriver::_step_sprite_art_open(const Dictionary &p_step) {
	if (refused) {
		_record(p_step, "skipped", "an earlier step was refused");
		return;
	}
	art_probe = String();
	String error;
	if (!_edited_root(error)) {
		_record(p_step, "error", error);
		return;
	}
	Node *root = EditorNode::get_singleton()->get_edited_scene();
	Node *node = _resolve(p_step.get("node", "."), error);
	if (!node) {
		_record(p_step, "error", error);
		return;
	}
	Sprite2D *sprite = Object::cast_to<Sprite2D>(node);
	if (!sprite) {
		_record(p_step, "refused", "RAH guard: the node is not a Sprite2D", _guard("not_sprite_2d"));
		return;
	}
	const String hidden = _unlisted(root, node);
	if (!hidden.is_empty()) {
		_record(p_step, "refused", "RAH guard: the Scene dock does not list this node (" + hidden + ")", _guard(hidden));
		return;
	}
	Sprite2DEditor *editor = RAHReferenceAccess::sprite_editor();
	if (!editor || RAHReferenceAccess::sprite_node(editor) != sprite) {
		_record(p_step, "error", "the Sprite2D editor is not on the node");
		return;
	}
	const int menu = RAHReferenceAccess::art_menu(p_step.get("kind", ""));
	if (menu < 0) {
		_record(p_step, "error", "unknown kind");
		return;
	}
	// The editor's own refusals: a sprite of another scene, a sprite without a texture.
	const bool foreign = sprite->get_owner() != root && sprite != root;
	if (foreign || sprite->get_texture().is_null()) {
		RAHReferenceAccess::sprite_menu(editor, menu);
		const String message = RAHReferenceAccess::sprite_error(editor);
		if (message.is_empty()) {
			_record(p_step, "error", "the Sprite2D editor did not refuse");
			return;
		}
		_record(p_step, "refused", message);
		return;
	}
	const Ref<Image> image = sprite->get_texture()->get_image();
	if (image.is_null() || image->is_empty()) {
		_record(p_step, "refused", "RAH guard: the texture has no image to trace", _guard("image_unavailable"));
		return;
	}
	if (RAHReferenceAccess::art_is_convert(menu)) {
		// Convert skips Change Type's checks (E36); RAH applies them. The stock command is still run (by the
		// confirming step) and undone, to record that it permits the operation.
		SceneTreeDock *dock = SceneTreeDock::get_singleton();
		RAHReferenceAccess::set_current_option(dock, RAHReferenceAccess::tool_replace());
		const bool no_foreign = RAHReferenceAccess::validate_no_foreign(dock);
		_take_dialog_messages(dock);
		if (!no_foreign) {
			art_probe = (sprite != root && sprite->get_owner() != root) ? "foreign" : "inherited";
		} else if (!RAHReferenceAccess::validate_no_instance(dock)) {
			_take_dialog_messages(dock);
			art_probe = "instance";
		}
	}
	// The three spin boxes, typed into: a value outside the range is clamped and one off the step is rounded.
	const char *names[] = { "simplification", "shrink", "grow" };
	const double defaults[] = { 2.0, 0.0, 2.0 };
	String parameter_guard;
	for (int i = 0; i < 3; i++) {
		const double value = double(p_step.get(names[i], defaults[i]));
		SpinBox *box = RAHReferenceAccess::sprite_spin(editor, i);
		box->set_value(value);
		if (parameter_guard.is_empty() && Math::abs(box->get_value() - value) > 1e-9) {
			parameter_guard = (value < box->get_min() || value > box->get_max()) ? "range" : "step";
		}
	}
	if (art_probe.is_empty() && !parameter_guard.is_empty()) {
		_record(p_step, "refused", "RAH guard: a setting is outside the dialog's range or step", _guard(parameter_guard));
		return;
	}
	if (!art_probe.is_empty() && !parameter_guard.is_empty()) {
		art_probe = String(); // Not a case this driver decides: a parameter guard follows the Convert guard in RAH.
		_record(p_step, "error", "a case combines a Convert guard with a parameter guard");
		return;
	}
	RAHReferenceAccess::sprite_menu(editor, menu);
	if (!RAHReferenceAccess::sprite_dialog_open(editor)) {
		_record(p_step, "error", "the Sprite2D editor's preview dialog did not open: " + RAHReferenceAccess::sprite_error(editor));
		return;
	}
	_record(p_step, "done", "");
}

void RAHReferenceDriver::_step_sprite_art_confirm(const Dictionary &p_step) {
	if (refused) {
		_record(p_step, "skipped", "an earlier step was refused");
		return;
	}
	Sprite2DEditor *editor = RAHReferenceAccess::sprite_editor();
	if (!editor || !RAHReferenceAccess::sprite_dialog_open(editor)) {
		_record(p_step, "error", "the Sprite2D editor's preview dialog is not open");
		return;
	}
	const uint64_t before = _history_version();
	RAHReferenceAccess::sprite_confirm(editor);
	const String message = RAHReferenceAccess::sprite_error(editor);
	if (!message.is_empty()) {
		// The stock refusal after tracing: nothing to create.
		_record(p_step, "refused", message);
		return;
	}
	const bool changed = _history_version() != before;
	if (!art_probe.is_empty()) {
		// The guard's operation: the stock command ran. Record that it permits it, then take it back.
		Dictionary extra = _guard(art_probe);
		extra["stock_convert"] = changed ? "permits" : "refuses";
		if (changed) {
			EditorUndoRedoManager *manager = EditorUndoRedoManager::get_singleton();
			manager->undo_history(_history_id());
		}
		art_probe = String();
		_record(p_step, "refused", "RAH guard: Convert follows Change Type's rules", extra);
		return;
	}
	if (!changed) {
		_record(p_step, "error", "the Sprite2D editor recorded no action");
		return;
	}
	_record(p_step, "done", "");
}

// RAH's SpriteFrames targeting guards (M6C-D19), from stock facts. Returns the reason, empty when the stock
// panel can be driven; r_error is set when the step itself is broken.
String RAHReferenceDriver::_frames_target(const Dictionary &p_step, Node *&r_node, Ref<SpriteFrames> &r_frames, String &r_error) {
	Node *root = EditorNode::get_singleton()->get_edited_scene();
	r_node = _resolve(p_step.get("node", "."), r_error);
	if (!r_node) {
		return String();
	}
	if (!Object::cast_to<AnimatedSprite2D>(r_node) && !Object::cast_to<AnimatedSprite3D>(r_node)) {
		return "not_animated_sprite";
	}
	const String hidden = _unlisted(root, r_node);
	if (!hidden.is_empty()) {
		return hidden;
	}
	r_frames = r_node->call("get_sprite_frames");
	if (r_frames.is_null()) {
		return "no_sprite_frames";
	}
	const String path = r_frames->get_path();
	if (!r_frames->is_built_in() || !(path.is_empty() || path.get_slice("::", 0) == String(plan.get("scene", "")))) {
		return "external_resource";
	}
	if (EditorNode::get_singleton()->is_resource_read_only(r_frames)) {
		return "read_only";
	}
	return String();
}

// The sheet, grid and cell guards of Add Frames from a sheet (M6C-D20): the dialog clamps its spin boxes, cannot
// name a cell twice or out of range, and disables its button with nothing selected.
String RAHReferenceDriver::_frames_sheet_guard(const Dictionary &p_step, Ref<Texture2D> &r_sheet) {
	const String path = p_step.get("sheet", "");
	if (!path.begins_with("res://") || path.contains("::") || path.contains("\\") || path.contains("..")) {
		return "bad_path";
	}
	if (!FileAccess::exists(path)) {
		return "not_found";
	}
	r_sheet = ResourceLoader::load(path);
	if (r_sheet.is_null() || r_sheet->get_width() < 1 || r_sheet->get_height() < 1) {
		return "not_texture";
	}
	const Size2i texture = r_sheet->get_size();
	const int h = p_step.get("h", 0);
	const int v = p_step.get("v", 0);
	if (h < 1 || h > 128 || v < 1 || v > 128) {
		return "range";
	}
	Size2i separation;
	Size2i offset;
	if (p_step.has("separation")) {
		const Array pair = p_step["separation"];
		separation = Size2i(pair[0], pair[1]);
	}
	if (p_step.has("offset")) {
		const Array pair = p_step["offset"];
		offset = Size2i(pair[0], pair[1]);
	}
	if (separation.x < 0 || separation.y < 0 || offset.x < 0 || offset.y < 0) {
		return "range";
	}
	const Size2i count(h, v);
	Size2i size = (texture - offset - separation * (count - Size2i(1, 1))) / count;
	if (p_step.has("frame_size")) {
		const Array pair = p_step["frame_size"];
		size = Size2i(pair[0], pair[1]);
		if (size.x < 1 || size.y < 1) {
			return "range";
		}
	}
	if (size.x < 1 || size.y < 1) {
		return "grid_out_of_bounds";
	}
	const int64_t extent_x = int64_t(offset.x) + int64_t(count.x) * size.x + int64_t(count.x - 1) * separation.x;
	const int64_t extent_y = int64_t(offset.y) + int64_t(count.y) * size.y + int64_t(count.y - 1) * separation.y;
	if (extent_x > texture.x || extent_y > texture.y) {
		return "grid_out_of_bounds";
	}
	if (p_step.has("cells")) {
		const Array cells = p_step["cells"];
		if (cells.is_empty()) {
			return "no_cells";
		}
		HashSet<int> seen;
		for (int i = 0; i < cells.size(); i++) {
			const int cell = cells[i];
			if (cell < 0 || cell >= h * v) {
				return "cell_out_of_range";
			}
			if (seen.has(cell)) {
				return "duplicate_cell";
			}
			seen.insert(cell);
		}
	}
	return String();
}

void RAHReferenceDriver::_step_sprite_frames_pick(const Dictionary &p_step) {
	if (refused) {
		_record(p_step, "skipped", "an earlier step was refused");
		return;
	}
	String error;
	if (!_edited_root(error)) {
		_record(p_step, "error", error);
		return;
	}
	Node *node = nullptr;
	Ref<SpriteFrames> frames;
	String guard = _frames_target(p_step, node, frames, error);
	if (!error.is_empty()) {
		_record(p_step, "error", error);
		return;
	}
	if (!guard.is_empty()) {
		_record(p_step, "refused", "RAH guard: the SpriteFrames cannot be edited here (" + guard + ")", _guard(guard));
		return;
	}
	const String animation = p_step.get("animation", "");
	if (animation.is_empty() || !frames->has_animation(animation)) {
		_record(p_step, "refused", "RAH guard: the SpriteFrames have no such animation", _guard("animation"));
		return;
	}
	SpriteFramesEditor *editor = RAHReferenceAccess::frames_editor();
	if (!editor || RAHReferenceAccess::frames_of(editor) != frames || RAHReferenceAccess::frames_sprite(editor) != node) {
		_record(p_step, "error", "the SpriteFrames panel is not on the node");
		return;
	}
	const String mode = p_step.get("mode", "add");
	if (mode == "add") {
		Ref<Texture2D> sheet;
		guard = _frames_sheet_guard(p_step, sheet);
		if (!guard.is_empty()) {
			_record(p_step, "refused", "RAH guard: the sheet, grid or cells are not usable (" + guard + ")", _guard(guard));
			return;
		}
	} else {
		SpinBox *box = RAHReferenceAccess::frames_speed_box(editor);
		if (p_step.has("fps")) {
			const double fps = p_step["fps"];
			const double current = box->get_value();
			box->set_value_no_signal(fps);
			const double held = box->get_value();
			box->set_value_no_signal(current);
			if (held != fps) {
				guard = (fps < box->get_min() || fps > box->get_max()) ? "range" : "step";
			} else if (frames->get_animation_speed(animation) == fps) {
				guard = "no_change";
			}
		} else if (frames->get_animation_loop(animation) == bool(p_step.get("loop", false))) {
			guard = "no_change";
		}
		if (!guard.is_empty()) {
			_record(p_step, "refused", "RAH guard: the animation setting is not usable (" + guard + ")", _guard(guard));
			return;
		}
	}
	// Choosing the animation in the list: the panel's selected animation and, when the node is bound, the node's.
	Dictionary extra;
	extra["edited_before"] = RAHReferenceAccess::frames_edited(editor);
	if (RAHReferenceAccess::frames_edited(editor) != animation) {
		if (!RAHReferenceAccess::frames_pick(editor, animation)) {
			_record(p_step, "error", "the animation list has no row for the animation");
			return;
		}
	}
	_record(p_step, "done", "", extra);
}

static int _frame_order_id(const String &p_name) {
	static const char *names[] = { "selection", "lr_tb", "lr_bt", "rl_tb", "rl_bt", "tb_lr", "tb_rl", "bt_lr", "bt_rl" };
	for (int i = 0; i < 9; i++) {
		if (p_name == names[i]) {
			return i; // The dialog's FRAME_ORDER values are 0 to 8 in this order.
		}
	}
	return -1;
}

void RAHReferenceDriver::_step_sprite_frames_add(const Dictionary &p_step) {
	if (refused) {
		_record(p_step, "skipped", "an earlier step was refused");
		return;
	}
	SpriteFramesEditor *editor = RAHReferenceAccess::frames_editor();
	const String animation = p_step.get("animation", "");
	if (!editor || String(RAHReferenceAccess::frames_edited(editor)) != animation) {
		_record(p_step, "error", "the panel's selected animation is not the requested one");
		return;
	}
	const int order = _frame_order_id(p_step.get("order", "selection"));
	if (order < 0) {
		_record(p_step, "error", "unknown order");
		return;
	}
	const Ref<SpriteFrames> frames = RAHReferenceAccess::frames_of(editor);
	RAHReferenceAccess::sheet_open(editor, p_step.get("sheet", ""));
	const int h = p_step.get("h", 1);
	const int v = p_step.get("v", 1);
	// The dialog's frame-count mode: counts first, then the offset and separation (which recompute the size).
	RAHReferenceAccess::sheet_box(editor, 0)->set_value(h);
	RAHReferenceAccess::sheet_box(editor, 1)->set_value(v);
	if (p_step.has("offset")) {
		const Array pair = p_step["offset"];
		RAHReferenceAccess::sheet_box(editor, 6)->set_value(int(pair[0]));
		RAHReferenceAccess::sheet_box(editor, 7)->set_value(int(pair[1]));
	}
	if (p_step.has("separation")) {
		const Array pair = p_step["separation"];
		RAHReferenceAccess::sheet_box(editor, 4)->set_value(int(pair[0]));
		RAHReferenceAccess::sheet_box(editor, 5)->set_value(int(pair[1]));
	}
	if (p_step.has("frame_size")) {
		// Typing a size switches the dialog to its size mode, which derives the counts again.
		const Array pair = p_step["frame_size"];
		RAHReferenceAccess::sheet_box(editor, 2)->set_value(int(pair[0]));
		RAHReferenceAccess::sheet_box(editor, 3)->set_value(int(pair[1]));
	}
	Dictionary extra;
	Array grid;
	for (int i = 0; i < 8; i++) {
		grid.push_back(int(RAHReferenceAccess::sheet_box(editor, i)->get_value()));
	}
	extra["grid"] = grid;
	if (int(grid[0]) != h || int(grid[1]) != v) {
		RAHReferenceAccess::sheet_cancel(editor);
		_record(p_step, "error", "the dialog's grid is not the requested one", extra);
		return;
	}
	if (p_step.has("cells")) {
		const Array cells = p_step["cells"];
		for (int i = 0; i < cells.size(); i++) {
			RAHReferenceAccess::sheet_click(editor, cells[i]);
		}
	} else {
		RAHReferenceAccess::sheet_select_all(editor);
	}
	RAHReferenceAccess::sheet_order(editor, order);
	const int count_before = frames->get_frame_count(animation);
	const uint64_t before = _history_version();
	RAHReferenceAccess::sheet_confirm(editor);
	if (_history_version() == before) {
		_record(p_step, "error", "the Select Frames dialog recorded no action", extra);
		return;
	}
	extra["frames_added"] = frames->get_frame_count(animation) - count_before;
	_record(p_step, "done", "", extra);
}

void RAHReferenceDriver::_step_sprite_frames_animation_add(const Dictionary &p_step) {
	if (refused) {
		_record(p_step, "skipped", "an earlier step was refused");
		return;
	}
	String error;
	if (!_edited_root(error)) {
		_record(p_step, "error", error);
		return;
	}
	Node *node = nullptr;
	Ref<SpriteFrames> frames;
	String guard = _frames_target(p_step, node, frames, error);
	if (!error.is_empty()) {
		_record(p_step, "error", error);
		return;
	}
	const String name = p_step.get("name", "");
	if (guard.is_empty()) {
		// The editor renames "/" to "_" and "," to a space, and numbers a name that exists; RAH refuses.
		if (name.is_empty() || name.contains_char('/') || name.contains_char(',')) {
			guard = "bad_name";
		} else if (frames->has_animation(name)) {
			guard = "animation_exists";
		}
	}
	if (!guard.is_empty()) {
		_record(p_step, "refused", "RAH guard: the animation cannot be added (" + guard + ")", _guard(guard));
		return;
	}
	SpriteFramesEditor *editor = RAHReferenceAccess::frames_editor();
	if (!editor || RAHReferenceAccess::frames_of(editor) != frames || RAHReferenceAccess::frames_sprite(editor) != node) {
		_record(p_step, "error", "the SpriteFrames panel is not on the node");
		return;
	}
	if (frames->has_animation("new_animation")) {
		_record(p_step, "error", "the fixture already has an animation named new_animation");
		return;
	}
	const uint64_t before = _history_version();
	RAHReferenceAccess::frames_add_animation(editor);
	if (_history_version() == before || !frames->has_animation("new_animation")) {
		_record(p_step, "error", "the Add Animation button recorded no action");
		return;
	}
	_record(p_step, "done", "");
}

void RAHReferenceDriver::_step_sprite_frames_animation_rename(const Dictionary &p_step) {
	if (refused) {
		_record(p_step, "skipped", "an earlier step was refused");
		return;
	}
	SpriteFramesEditor *editor = RAHReferenceAccess::frames_editor();
	const String name = p_step.get("name", "");
	if (!editor) {
		_record(p_step, "error", "the SpriteFrames panel is not available");
		return;
	}
	const Ref<SpriteFrames> frames = RAHReferenceAccess::frames_of(editor);
	const uint64_t before = _history_version();
	if (!RAHReferenceAccess::frames_rename(editor, "new_animation", name)) {
		_record(p_step, "error", "the animation list has no row named new_animation");
		return;
	}
	if (_history_version() == before || !frames->has_animation(name) || frames->has_animation("new_animation")) {
		_record(p_step, "error", "the rename recorded no action or did not give the requested name");
		return;
	}
	_record(p_step, "done", "");
}

void RAHReferenceDriver::_step_sprite_frames_animation_set(const Dictionary &p_step) {
	if (refused) {
		_record(p_step, "skipped", "an earlier step was refused");
		return;
	}
	SpriteFramesEditor *editor = RAHReferenceAccess::frames_editor();
	const String animation = p_step.get("animation", "");
	if (!editor || String(RAHReferenceAccess::frames_edited(editor)) != animation) {
		_record(p_step, "error", "the panel's selected animation is not the requested one");
		return;
	}
	const uint64_t before = _history_version();
	if (p_step.has("fps")) {
		RAHReferenceAccess::frames_speed_box(editor)->set_value(double(p_step["fps"]));
	} else {
		RAHReferenceAccess::frames_loop(editor, bool(p_step.get("loop", false)));
	}
	if (_history_version() == before) {
		_record(p_step, "error", "the SpriteFrames panel recorded no action");
		return;
	}
	_record(p_step, "done", "");
}
