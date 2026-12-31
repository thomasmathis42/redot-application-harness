/**************************************************************************/
/*  rah_reference_access.h                                                */
/**************************************************************************/
/*  Redot Application Harness (RAH) reference build.                      */
/*  MIT License. See LICENSE.                                             */
/**************************************************************************/

#pragma once

#include "editor/animation/animation_player_editor_plugin.h"
#include "editor/animation/animation_track_editor.h"
#include "editor/docks/scene_tree_dock.h"
#include "editor/docks/import_dock.h"
#include "editor/docks/filesystem_dock.h"
#include "editor/file_system/dependency_editor.h"
#include "editor/gui/directory_create_dialog.h"
#include "editor/gui/editor_dir_dialog.h"
#include "scene/animation/animation_player.h"
#include "scene/gui/check_box.h"
#include "scene/gui/line_edit.h"
#include "scene/gui/rich_text_label.h"
#include "editor/editor_node.h"
#include "editor/gui/editor_file_dialog.h"
#include "editor/inspector/editor_inspector.h"
#include "editor/inspector/editor_resource_picker.h"
#include "scene/gui/option_button.h"
#include "editor/gui/create_dialog.h"
#include "editor/scene/scene_tree_editor.h"
#include "editor/scene/2d/sprite_2d_editor_plugin.h"
#include "editor/scene/sprite_frames_editor_plugin.h"
#include "editor/scene/2d/tiles/tile_map_layer_editor.h"
#include "editor/scene/2d/tiles/tile_set_atlas_source_editor.h"
#include "editor/scene/2d/tiles/tile_set_editor.h"
#include "editor/scene/2d/tiles/tiles_editor_plugin.h"
#include "editor/script/script_create_dialog.h"
#include "scene/gui/spin_box.h"

// The stock TileMapEditorPlugin singleton (a global of tiles_editor_plugin.cpp that no header declares).
extern TileMapEditorPlugin *tile_map_plugin_singleton;

// Forwarders to the private UI handlers the reference driver drives. The three editor
// classes name this struct as a friend in engine/reference/patches (test-only lines that
// are never part of the RAH patch series). Nothing here changes behaviour: every
// forwarder calls the stock handler the matching button, dialog or drop would call.
struct RAHReferenceAccess {
	static void exit_editor(int p_code) { EditorNode::get_singleton()->_exit_editor(p_code); }
	static uint32_t pattern_previews_queued() { return TilesEditorUtils::rah_reference_pattern_previews_queued; }
	static void inspector_set(EditorInspector *p_inspector, Object *p_object, const String &p_name, const Variant &p_value) {
		p_inspector->edit(p_object);
		p_inspector->_edit_set(p_name, p_value, false, "");
	}
	static Ref<Resource> picker_value(Object *p_owner, const Dictionary &p_value) {
		EditorResourcePicker *picker = memnew(EditorResourcePicker);
		picker->set_resource_owner(p_owner);
		if (p_value.has("resource")) {
			picker->_file_selected(p_value["resource"]);
		} else {
			picker->inheritors_array.push_back(p_value["new"]);
			picker->_edit_menu_cbk(EditorResourcePicker::TYPE_BASE_ID);
		}
		Ref<Resource> result = picker->get_edited_resource();
		memdelete(picker);
		return result;
	}
	static Ref<Resource> new_resource(const String &p_class, const String &p_path) {
		FileSystemDock *dock = FileSystemDock::get_singleton();
		dock->current_path = p_path.get_base_dir() + "/";
		dock->new_resource_dialog->popup_create(true);
		dock->new_resource_dialog->select_type(p_class);
		dock->new_resource_dialog->_confirmed();
		return EditorNode::get_singleton()->saving_resource;
	}
	static void save_new_resource(const String &p_path) {
		EditorNode *editor = EditorNode::get_singleton();
		editor->file->hide();
		editor->_dialog_action(p_path);
	}
	static void reimport(const String &p_path, const Dictionary &p_options, const String &p_importer) {
		ImportDock *dock = ImportDock::get_singleton();
		dock->set_edit_path(p_path);
		if (!p_importer.is_empty()) {
			for (int i = 0; i < dock->import_as->get_item_count(); i++) {
				if (dock->import_as->get_item_metadata(i) == Variant(p_importer)) {
					dock->import_as->select(i);
					dock->_importer_selected(i);
					break;
				}
			}
		}
		Object *parameters = dock->import_opts->get_edited_object();
		List<PropertyInfo> properties;
		parameters->get_property_list(&properties);
		for (const KeyValue<Variant, Variant> &entry : p_options) {
			Variant value = entry.value;
			for (const PropertyInfo &info : properties) {
				if (info.name != StringName(entry.key) || info.type == Variant::NIL || value.get_type() == info.type) {
					continue;
				}
				// JSON numbers are doubles; integer Inspector widgets emit integers.
				const Variant *arguments[] = { &value };
				Variant converted;
				Callable::CallError error;
				Variant::construct(info.type, converted, arguments, 1, error);
				ERR_FAIL_COND(error.error != Callable::CallError::CALL_OK);
				value = converted;
				break;
			}
			inspector_set(dock->import_opts, parameters, entry.key, value);
		}
		dock->_reimport_attempt();
		if (dock->reimport_confirm->is_visible()) {
			dock->reimport_confirm->hide();
			dock->_reimport_and_cleanup();
		}
	}
	// SceneTreeDock
	static int tool_new() { return SceneTreeDock::TOOL_NEW; }
	static int tool_rename() { return SceneTreeDock::TOOL_RENAME; }
	static int tool_reparent() { return SceneTreeDock::TOOL_REPARENT; }
	static int tool_erase() { return SceneTreeDock::TOOL_ERASE; }
	static void tool_selected(SceneTreeDock *p_dock, int p_tool, bool p_confirm_override) { p_dock->_tool_selected(p_tool, p_confirm_override); }
	static void set_current_option(SceneTreeDock *p_dock, int p_option) { p_dock->current_option = p_option; }
	static CreateDialog *create_dialog(SceneTreeDock *p_dock) { return p_dock->create_dialog; }
	static AcceptDialog *accept_dialog(SceneTreeDock *p_dock) { return p_dock->accept; }
	static CheckBox *delete_tracks_checkbox(SceneTreeDock *p_dock) { return p_dock->delete_tracks_checkbox; }
	static bool validate_no_foreign(SceneTreeDock *p_dock) { return p_dock->_validate_no_foreign(); }
	static void node_reparent(SceneTreeDock *p_dock, const NodePath &p_path, bool p_keep_global_xform) { p_dock->_node_reparent(p_path, p_keep_global_xform); }
	static void nodes_dragged(SceneTreeDock *p_dock, const Array &p_nodes, const NodePath &p_to, int p_type) { p_dock->_nodes_dragged(p_nodes, p_to, p_type); }
	static void do_reparent(SceneTreeDock *p_dock, Node *p_new_parent, int p_position_in_parent, const Vector<Node *> &p_nodes, bool p_keep_global_xform) { p_dock->_do_reparent(p_new_parent, p_position_in_parent, p_nodes, p_keep_global_xform); }
	static void perform_instantiate_scenes(SceneTreeDock *p_dock, const Vector<String> &p_files, Node *p_parent, int p_pos) { p_dock->_perform_instantiate_scenes(p_files, p_parent, p_pos); }
	static int tool_duplicate() { return SceneTreeDock::TOOL_DUPLICATE; }
	static int tool_replace() { return SceneTreeDock::TOOL_REPLACE; }
	static int tool_new_scene_from() { return SceneTreeDock::TOOL_NEW_SCENE_FROM; }
	static int tool_attach_script() { return SceneTreeDock::TOOL_ATTACH_SCRIPT; }
	static int tool_detach_script() { return SceneTreeDock::TOOL_DETACH_SCRIPT; }
	static EditorFileDialog *new_scene_from_dialog(SceneTreeDock *p_dock) { return p_dock->new_scene_from_dialog; }
	// The file dialog's file_selected handler.
	static void new_scene_from(SceneTreeDock *p_dock, const String &p_file) { p_dock->_new_scene_from(p_file); }

	// ScriptCreateDialog: what typing in its fields does.
	static void script_parent(ScriptCreateDialog *p_dialog, const String &p_parent) {
		p_dialog->parent_name->set_text(p_parent);
		p_dialog->_parent_name_changed(p_parent);
	}
	static void script_path(ScriptCreateDialog *p_dialog, const String &p_path) {
		p_dialog->file_path->set_text(p_path);
		p_dialog->_path_changed(p_path);
	}
	static bool script_is_new(ScriptCreateDialog *p_dialog) { return p_dialog->is_new_script_created; }
	static String script_parent_text(ScriptCreateDialog *p_dialog) { return p_dialog->parent_name->get_text(); }
	static String script_path_text(ScriptCreateDialog *p_dialog) { return p_dialog->file_path->get_text(); }
	// The Use Template checkbox, as a click on it: toggles the box, then the dialog's handler runs.
	static bool script_uses_templates(ScriptCreateDialog *p_dialog) { return p_dialog->use_templates->is_pressed(); }
	static void script_use_templates(ScriptCreateDialog *p_dialog, bool p_on) {
		p_dialog->use_templates->set_pressed(p_on);
		p_dialog->_use_template_pressed();
	}
	// Selects a template in the template menu by name; false if the menu has none by that name.
	static bool script_template(ScriptCreateDialog *p_dialog, const String &p_name) {
		for (const ScriptLanguage::ScriptTemplate &t : p_dialog->template_list) {
			if (t.name == p_name || t.inherit + ": " + t.name == p_name) {
				p_dialog->template_menu->select(t.id);
				p_dialog->_template_changed(t.id);
				return true;
			}
		}
		return false;
	}


	// FileSystemDock: the Move, Rename, Duplicate and Remove commands and their dialogs.
	static int menu_move() { return FileSystemDock::FILE_MENU_MOVE; }
	static int menu_rename() { return FileSystemDock::FILE_MENU_RENAME; }
	static int menu_remove() { return FileSystemDock::FILE_MENU_REMOVE; }
	static int menu_duplicate() { return FileSystemDock::FILE_MENU_DUPLICATE; }
	static void file_option(FileSystemDock *p_dock, int p_option, const Vector<String> &p_selected) { p_dock->_file_option(p_option, p_selected); }
	static int to_move_count(FileSystemDock *p_dock) { return p_dock->to_move.size(); }
	static void hide_move_dialog(FileSystemDock *p_dock) { p_dock->move_dialog->hide(); }
	// Entering text in the tree's line editor for an item and pressing Enter: the dock's item_edited
	// handler renames the item. Tree::edit_selected() also measures the item's drawn rectangle, which
	// needs a drawn tree, so the editing state it would set is set directly.
	static void tree_edit_and_submit(Tree *p_tree, TreeItem *p_item, const String &p_text) {
		p_tree->popup_edited_item = p_item;
		p_tree->popup_edited_item_col = 0;
		p_tree->popup_edit_committed = false;
		p_tree->_line_editor_submit(p_text);
	}
	// The Move dialog's confirmation; an overwrite prompt may follow.
	static void move_confirm(FileSystemDock *p_dock, const String &p_to) { p_dock->_move_operation_confirm(p_to, false); }
	static bool overwrite_open(FileSystemDock *p_dock) { return p_dock->overwrite_dialog->is_visible(); }
	static String overwrite_text(FileSystemDock *p_dock) { return p_dock->overwrite_dialog_header->get_text() + " " + p_dock->overwrite_dialog_file_list->get_text(); }
	static void overwrite_answer(FileSystemDock *p_dock, bool p_replace) { p_dock->_overwrite_dialog_action(p_replace); }
	static void overwrite_cancel(FileSystemDock *p_dock) { p_dock->overwrite_dialog->hide(); }
	static DirectoryCreateDialog *name_dialog(FileSystemDock *p_dock) { return p_dock->make_dir_dialog; }
	static String name_error(DirectoryCreateDialog *p_dialog, const String &p_name) { return p_dialog->_validate_path(p_name); }
	static void name_enter(DirectoryCreateDialog *p_dialog, const String &p_name) {
		p_dialog->dir_path->set_text(p_name);
		p_dialog->ok_pressed();
	}
	static DependencyRemoveDialog *remove_dialog(FileSystemDock *p_dock) { return p_dock->remove_dialog; }
	static bool remove_lists_dependents(DependencyRemoveDialog *p_dialog) { return p_dialog->vb_owners->is_visible(); }
	static void remove_confirm(DependencyRemoveDialog *p_dialog) { p_dialog->ok_pressed(); }
	static void remove_dependents(DependencyRemoveDialog *p_dialog, TreeItem *p_item, Array &r_out) {
		if (!p_item) {
			return;
		}
		for (TreeItem *child = p_item->get_first_child(); child; child = child->get_next()) {
			r_out.push_back(child->get_text(0));
			remove_dependents(p_dialog, child, r_out);
		}
	}
	static Tree *remove_tree(DependencyRemoveDialog *p_dialog) { return p_dialog->owners; }
	// What the editor shows after a file command: its warning dialog and I/O error list (both cleared).
	static String editor_messages() {
		EditorNode *editor = EditorNode::get_singleton();
		PackedStringArray parts;
		if (editor->warning && editor->warning->is_visible()) {
			parts.push_back(editor->warning->get_text());
			editor->warning->hide();
		}
		if (editor->load_errors) {
			const String text = editor->load_errors->get_parsed_text().strip_edges();
			if (!text.is_empty()) {
				parts.push_back(text);
			}
			editor->load_errors->clear();
		}
		if (editor->load_error_dialog) {
			editor->load_error_dialog->hide();
		}
		return String(" | ").join(parts);
	}

	// AnimationPlayerEditor / AnimationTrackEditor: the Animation panel's key commands.
	static AnimationPlayer *panel_player() { return AnimationPlayerEditor::get_singleton()->get_player(); }
	static AnimationTrackEditor *track_editor() { return AnimationPlayerEditor::get_singleton()->get_track_editor(); }
	// The timeline cursor, as a click on the ruler sets it (without seeking the player).
	static void set_cursor(AnimationTrackEditor *p_editor, float p_time) { p_editor->timeline->set_play_position(p_time); }
	static void clear_keys(AnimationTrackEditor *p_editor) { p_editor->_clear_selection(); }
	// Clicking a key (p_single: no modifier) or Shift-clicking it (adds to the selection).
	static void click_key(AnimationTrackEditor *p_editor, int p_key, bool p_single, int p_track) { p_editor->_key_selected(p_key, p_single, p_track); }
	// What the Inspector's key icon queues for these nodes, without committing: (track, path, type) of each entry.
	static Array queue_entries(AnimationTrackEditor *p_editor, const Vector<Node *> &p_nodes, const String &p_property) {
		p_editor->make_insert_queue();
		for (Node *node : p_nodes) {
			p_editor->insert_node_value_key(node, p_property, false, false);
		}
		Array entries;
		for (const AnimationTrackEditor::InsertData &data : p_editor->insert_data) {
			Dictionary entry;
			entry["track"] = data.track_idx;
			entry["path"] = String(data.path);
			entry["type"] = int(data.type);
			entries.push_back(entry);
		}
		p_editor->insert_data.clear();
		p_editor->insert_queue = false;
		return entries;
	}
	static bool dialog_open(AnimationTrackEditor *p_editor) { return p_editor->insert_confirm->is_visible(); }
	static bool dialog_offers_reset(AnimationTrackEditor *p_editor) { return p_editor->insert_confirm_reset->is_visible(); }
	static bool dialog_offers_bezier(AnimationTrackEditor *p_editor) { return p_editor->insert_confirm_bezier->is_visible(); }
	static void dialog_answer(AnimationTrackEditor *p_editor, bool p_reset, bool p_bezier) {
		p_editor->insert_confirm_reset->set_pressed(p_reset);
		p_editor->insert_confirm_bezier->set_pressed(p_bezier);
	}
	// The dialog's Create button (hides the dialog, then emits confirmed) and its Cancel button.
	static void dialog_create(AnimationTrackEditor *p_editor) {
		p_editor->insert_confirm->hide();
		p_editor->_confirm_insert_list();
	}
	static void dialog_cancel(AnimationTrackEditor *p_editor) {
		p_editor->insert_confirm->hide();
		p_editor->insert_data.clear();
	}
	static void delete_keys(AnimationTrackEditor *p_editor) { p_editor->_edit_menu_pressed(AnimationTrackEditor::EDIT_DELETE_SELECTION); }
	// A drag of the selected keys that ends p_offset seconds away.
	static void drag_keys(AnimationTrackEditor *p_editor, float p_offset) {
		p_editor->_move_selection_begin();
		p_editor->_move_selection(p_offset);
		p_editor->_move_selection_commit();
	}
	// Whether the Inspector shows an editor (with its key icon) for the property.
	static bool inspector_lists(EditorInspector *p_inspector, const String &p_property) { return p_inspector->editor_property_map.has(p_property); }

	// CreateDialog
	static void select_type(CreateDialog *p_dialog, const String &p_type) { p_dialog->select_type(p_type); }
	static void confirmed(CreateDialog *p_dialog) { p_dialog->_confirmed(); }
	static void cleanup(CreateDialog *p_dialog) { p_dialog->_cleanup(); }
	// The user clears the search box (Change Type starts with the current type typed in).
	static void clear_search(CreateDialog *p_dialog) {
		p_dialog->search_box->clear();
		p_dialog->_text_changed(String());
	}

	// SceneTreeEditor
	static AcceptDialog *error_dialog(SceneTreeEditor *p_editor) { return p_editor->error; }
	// Whether the Scene dock's tree has an item for the node: the editor's own lookup, which
	// SceneTreeEditor::set_selected uses, after the tree has caught up with the scene. A node with no
	// item is not listed, so no click can select it.
	static bool tree_lists(SceneTreeEditor *p_editor, Node *p_node) {
		p_editor->update_tree();
		TreeItem *root = p_editor->tree->get_root();
		return root && p_editor->_find(root, p_node->get_path()) != nullptr;
	}
	// SceneTreeDock: Change Type's second refusal (an instanced scene), which Convert to Polygon2D and Convert to
	// MeshInstance2D skip. The first is validate_no_foreign.
	static bool validate_no_instance(SceneTreeDock *p_dock) { return p_dock->_validate_no_instance(); }

	// Sprite2DEditor: the Sprite2D menu's four art commands, their preview dialog and its Create button.
	static Sprite2DEditor *sprite_editor() {
		Sprite2DEditorPlugin *plugin = Object::cast_to<Sprite2DEditorPlugin>(EditorNode::get_editor_data().get_editor_by_name("Sprite2D"));
		return plugin ? plugin->sprite_editor : nullptr;
	}
	static Sprite2D *sprite_node(Sprite2DEditor *p_editor) { return p_editor->node; }
	// The menu ids of the four commands by tool kind; -1 for an unknown kind.
	static int art_menu(const String &p_kind) {
		if (p_kind == "mesh_2d") {
			return Sprite2DEditor::MENU_OPTION_CONVERT_TO_MESH_2D;
		}
		if (p_kind == "polygon_2d") {
			return Sprite2DEditor::MENU_OPTION_CONVERT_TO_POLYGON_2D;
		}
		if (p_kind == "collision_polygon") {
			return Sprite2DEditor::MENU_OPTION_CREATE_COLLISION_POLY_2D;
		}
		if (p_kind == "light_occluder") {
			return Sprite2DEditor::MENU_OPTION_CREATE_LIGHT_OCCLUDER_2D;
		}
		return -1;
	}
	static bool art_is_convert(int p_menu) { return p_menu == Sprite2DEditor::MENU_OPTION_CONVERT_TO_MESH_2D || p_menu == Sprite2DEditor::MENU_OPTION_CONVERT_TO_POLYGON_2D; }
	// The dialog's spin boxes: 0 simplification, 1 shrink, 2 grow.
	static SpinBox *sprite_spin(Sprite2DEditor *p_editor, int p_which) { return p_which == 0 ? p_editor->simplification : (p_which == 1 ? p_editor->shrink_pixels : p_editor->grow_pixels); }
	// The menu item: the dialog opens (and traces) or the error dialog explains why not.
	static void sprite_menu(Sprite2DEditor *p_editor, int p_menu) { p_editor->_menu_option(p_menu); }
	// The error dialog's text, which is cleared (hidden) by reading it.
	static String sprite_error(Sprite2DEditor *p_editor) {
		String text;
		if (p_editor->err_dialog->is_visible()) {
			text = p_editor->err_dialog->get_text();
			p_editor->err_dialog->hide();
		}
		return text;
	}
	static bool sprite_dialog_open(Sprite2DEditor *p_editor) { return p_editor->debug_uv_dialog->is_visible(); }
	// The dialog's Create button: hides the dialog, then emits confirmed.
	static void sprite_confirm(Sprite2DEditor *p_editor) {
		p_editor->debug_uv_dialog->hide();
		p_editor->_create_node();
	}
	static void sprite_cancel(Sprite2DEditor *p_editor) { p_editor->debug_uv_dialog->hide(); }

	// SpriteFramesEditor: the animation list, the Add Animation, speed and loop controls and the Select Frames dialog.
	static SpriteFramesEditor *frames_editor() {
		SpriteFramesEditorPlugin *plugin = Object::cast_to<SpriteFramesEditorPlugin>(EditorNode::get_editor_data().get_editor_by_name("SpriteFrames"));
		return plugin ? plugin->frames_editor : nullptr;
	}
	static Ref<SpriteFrames> frames_of(SpriteFramesEditor *p_editor) { return p_editor->frames; }
	static Node *frames_sprite(SpriteFramesEditor *p_editor) { return p_editor->animated_sprite; }
	static String frames_edited(SpriteFramesEditor *p_editor) { return p_editor->edited_anim; }
	static Tree *frames_tree(SpriteFramesEditor *p_editor) { return p_editor->animations; }
	// Clicks the animation's row in the list (the editor's handler runs when the frame is processed).
	static bool frames_pick(SpriteFramesEditor *p_editor, const String &p_name) {
		for (TreeItem *item = p_editor->animations->get_root() ? p_editor->animations->get_root()->get_first_child() : nullptr; item; item = item->get_next()) {
			if (item->get_text(0) == p_name) {
				item->select(0);
				return true;
			}
		}
		return false;
	}
	static void frames_add_animation(SpriteFramesEditor *p_editor) { p_editor->_animation_add(); }
	// Typing a name into the new animation's row and pressing Enter.
	static bool frames_rename(SpriteFramesEditor *p_editor, const String &p_from, const String &p_to) {
		for (TreeItem *item = p_editor->animations->get_root() ? p_editor->animations->get_root()->get_first_child() : nullptr; item; item = item->get_next()) {
			if (item->get_text(0) == p_from) {
				tree_edit_and_submit(p_editor->animations, item, p_to);
				return true;
			}
		}
		return false;
	}
	static SpinBox *frames_speed_box(SpriteFramesEditor *p_editor) { return p_editor->anim_speed; }
	// The loop button, clicked: it toggles, then the editor's handler runs.
	static void frames_loop(SpriteFramesEditor *p_editor, bool p_loop) {
		p_editor->anim_loop->set_pressed(p_loop);
		p_editor->_animation_loop_changed();
	}
	// The Select Frames dialog: opens on the sheet (resetting its settings as the editor does), its spin boxes
	// (0 h, 1 v, 2 size x, 3 size y, 4 separation x, 5 separation y, 6 offset x, 7 offset y), Select All, a click on
	// a cell, the Frame Order menu and the Add Frame(s) button.
	static void sheet_open(SpriteFramesEditor *p_editor, const String &p_path) { p_editor->_prepare_sprite_sheet(p_path); }
	static SpinBox *sheet_box(SpriteFramesEditor *p_editor, int p_which) {
		SpinBox *boxes[] = { p_editor->split_sheet_h, p_editor->split_sheet_v, p_editor->split_sheet_size_x, p_editor->split_sheet_size_y, p_editor->split_sheet_sep_x, p_editor->split_sheet_sep_y, p_editor->split_sheet_offset_x, p_editor->split_sheet_offset_y };
		return boxes[p_which];
	}
	static void sheet_select_all(SpriteFramesEditor *p_editor) { p_editor->_sheet_select_all_frames(); }
	static void sheet_click(SpriteFramesEditor *p_editor, int p_cell) {
		if (p_editor->frames_selected.has(p_cell)) {
			p_editor->frames_selected.erase(p_cell);
		} else {
			p_editor->frames_selected.insert(p_cell, p_editor->selected_count);
			p_editor->selected_count++;
		}
		p_editor->last_frame_selected = p_cell;
		p_editor->frames_need_sort = true;
	}
	static int sheet_selected(SpriteFramesEditor *p_editor) { return p_editor->frames_selected.size(); }
	static void sheet_order(SpriteFramesEditor *p_editor, int p_order) {
		p_editor->split_sheet_order->select(p_editor->split_sheet_order->get_item_index(p_order));
		p_editor->_sheet_order_selected(p_order);
	}
	static void sheet_confirm(SpriteFramesEditor *p_editor) {
		p_editor->split_sheet_dialog->hide();
		p_editor->_sheet_add_frames();
	}
	static void sheet_cancel(SpriteFramesEditor *p_editor) { p_editor->split_sheet_dialog->hide(); }

	// TileSetEditor and TileSetAtlasSourceEditor: the sources list, Add Atlas Source, the Advanced menu, the atlas
	// inspector, the Setup tool's drags, the Select tool's Delete and the alternative tile button.
	static TileSetEditor *tile_set_editor() { return TileSetEditor::get_singleton(); }
	static Ref<TileSet> tile_set_of(TileSetEditor *p_editor) { return p_editor->tile_set; }
	static TileSetAtlasSourceEditor *atlas_editor(TileSetEditor *p_editor) { return p_editor->tile_set_atlas_source_editor; }
	static TileSetAtlasSource *atlas_edited(TileSetAtlasSourceEditor *p_editor) { return p_editor->tile_set_atlas_source; }
	// A click on the source's row in the list: the row is selected and the list's item_selected handlers run.
	static bool source_pick(TileSetEditor *p_editor, int p_source) {
		for (int i = 0; i < p_editor->sources_list->get_item_count(); i++) {
			if (int(p_editor->sources_list->get_item_metadata(i)) == p_source) {
				p_editor->sources_list->select(i);
				p_editor->sources_list->emit_signal(SceneStringName(item_selected), i);
				return true;
			}
		}
		return false;
	}
	// Add Atlas Source with one texture picked in the file dialog; the dialog that follows is answered No.
	static void atlas_add(TileSetEditor *p_editor, const String &p_texture) {
		Vector<String> paths;
		paths.push_back(p_texture);
		p_editor->_load_texture_files(paths);
	}
	static bool atlas_prompt_open(TileSetEditor *p_editor) { return p_editor->tile_set_atlas_source_editor->confirm_auto_create_tiles->is_visible(); }
	static void atlas_prompt_no(TileSetEditor *p_editor) {
		p_editor->tile_set_atlas_source_editor->confirm_auto_create_tiles->hide();
		p_editor->tile_set_atlas_source_editor->_cancel_auto_create_tiles();
	}
	// A field of the atlas inspector, edited as the inspector does.
	static void atlas_inspector_set(TileSetAtlasSourceEditor *p_editor, const String &p_name, const Variant &p_value) { p_editor->atlas_source_inspector->_edit_set(p_name, p_value, false, ""); }
	static void atlas_menu_auto(TileSetAtlasSourceEditor *p_editor, int p_mode) {
		const int options[] = { TileSetAtlasSourceEditor::ADVANCED_AUTO_CREATE_TILES, TileSetAtlasSourceEditor::ADVANCED_AUTO_REMOVE_TILES, TileSetAtlasSourceEditor::ADVANCED_CLEANUP_TILES };
		p_editor->_menu_option(options[p_mode]);
	}
	// The Setup tool's paint drag over cells: the press and motion create a tile in each empty cell, the release records.
	static void atlas_drag_create(TileSetAtlasSourceEditor *p_editor, const Vector<Vector2i> &p_cells) {
		p_editor->drag_type = TileSetAtlasSourceEditor::DRAG_TYPE_CREATE_TILES;
		for (const Vector2i &cell : p_cells) {
			if (p_editor->tile_set_atlas_source->get_tile_at_coords(cell) == TileSetSource::INVALID_ATLAS_COORDS) {
				p_editor->tile_set_atlas_source->create_tile(cell);
				p_editor->drag_modified_tiles.insert(cell);
			}
		}
		p_editor->_end_dragging();
	}
	// The Shift-drag: a first tile on press, the resize on motion (when it fits), the release records.
	static void atlas_drag_big(TileSetAtlasSourceEditor *p_editor, const Vector2i &p_cell, const Vector2i &p_size) {
		TileSetAtlasSource *source = p_editor->tile_set_atlas_source;
		p_editor->drag_type = TileSetAtlasSourceEditor::DRAG_TYPE_CREATE_BIG_TILE;
		p_editor->drag_current_tile = p_cell;
		source->create_tile(p_cell);
		if (source->has_room_for_tile(p_cell, p_size, source->get_tile_animation_columns(p_editor->drag_current_tile), source->get_tile_animation_separation(p_editor->drag_current_tile), source->get_tile_animation_frames_count(p_editor->drag_current_tile), p_editor->drag_current_tile)) {
			source->move_tile_in_atlas(p_editor->drag_current_tile, p_cell, p_size);
			p_editor->drag_current_tile = p_cell;
		}
		p_editor->_end_dragging();
	}
	// The Select tool's selection, then its Delete command.
	static void atlas_select_delete(TileSetAtlasSourceEditor *p_editor, const Vector<TileSetAtlasSourceEditor::TileSelection> &p_tiles) {
		p_editor->selection.clear();
		for (const TileSetAtlasSourceEditor::TileSelection &tile : p_tiles) {
			p_editor->selection.insert(tile);
		}
		p_editor->_menu_option(TileSetAtlasSourceEditor::TILE_DELETE);
	}
	static void atlas_alternative(TileSetAtlasSourceEditor *p_editor, const Vector2i &p_cell) { p_editor->_tile_alternatives_create_button_pressed(p_cell); }

	// TileMapLayerEditor: the tabs, the Tiles plugin's toolbar, palette and Patterns list, and the Terrains plugin's
	// tree, list and toolbar.
	static TileMapLayerEditor *map_editor() {
		return tile_map_plugin_singleton ? tile_map_plugin_singleton->editor : nullptr;
	}
	static ObjectID map_edited(TileMapLayerEditor *p_editor) { return p_editor->edited_tile_map_layer_id; }
	static bool map_multi(TileMapLayerEditor *p_editor) { return p_editor->is_multi_node_edit; }
	static void map_tab(TileMapLayerEditor *p_editor, int p_tab) { p_editor->tabs_bar->set_current_tab(p_tab); }
	static TileMapLayerEditorTilesPlugin *map_tiles(TileMapLayerEditor *p_editor) { return Object::cast_to<TileMapLayerEditorTilesPlugin>(p_editor->tile_map_editor_plugins[0]); }
	static TileMapLayerEditorTerrainsPlugin *map_terrains(TileMapLayerEditor *p_editor) { return Object::cast_to<TileMapLayerEditorTerrainsPlugin>(p_editor->tile_map_editor_plugins[1]); }
	static bool map_forward(TileMapLayerEditor *p_editor, const Ref<InputEvent> &p_event) { return p_editor->forward_canvas_gui_input(p_event); }
	// A click on a tool button of the Tiles plugin (0 paint, 1 line, 2 rect, 3 bucket).
	static void tiles_tool(TileMapLayerEditorTilesPlugin *p_plugin, int p_tool) {
		Button *buttons[] = { p_plugin->paint_tool_button, p_plugin->line_tool_button, p_plugin->rect_tool_button, p_plugin->bucket_tool_button };
		buttons[p_tool]->set_pressed(true);
		buttons[p_tool]->emit_signal(SceneStringName(pressed));
	}
	static void tiles_erase(TileMapLayerEditorTilesPlugin *p_plugin, bool p_erase) { p_plugin->erase_button->set_pressed(p_erase); }
	// The palette click: the selection, then the brush built from it (what the atlas view's handler does).
	static void tiles_select(TileMapLayerEditorTilesPlugin *p_plugin, const Vector<TileMapCell> &p_cells) {
		p_plugin->tile_set_selection.clear();
		for (const TileMapCell &cell : p_cells) {
			p_plugin->tile_set_selection.insert(cell);
		}
		p_plugin->_update_selection_pattern_from_tileset_tiles_selection();
	}
	// A click on a pattern in the Patterns tab's list (the list is rebuilt first, as it is on the frame after a change).
	static bool tiles_pattern(TileMapLayerEditorTilesPlugin *p_plugin, int p_index) {
		p_plugin->_update_patterns_list();
		if (p_index < 0 || p_index >= p_plugin->patterns_item_list->get_item_count()) {
			return false;
		}
		p_plugin->patterns_item_list->select(p_index);
		p_plugin->patterns_item_list->emit_signal(SceneStringName(item_selected), p_index);
		return true;
	}
	// The transform button (0 rotate left, 1 rotate right, 2 flip h, 3 flip v): false when the editor disables it.
	static bool tiles_transform(TileMapLayerEditorTilesPlugin *p_plugin, int p_which) {
		Button *buttons[] = { p_plugin->transform_button_rotate_left, p_plugin->transform_button_rotate_right, p_plugin->transform_button_flip_h, p_plugin->transform_button_flip_v };
		if (buttons[p_which]->is_disabled()) {
			return false;
		}
		buttons[p_which]->emit_signal(SceneStringName(pressed));
		return true;
	}
	static void tiles_options(TileMapLayerEditorTilesPlugin *p_plugin, bool p_random, double p_scattering, bool p_contiguous) {
		p_plugin->random_tile_toggle->set_pressed(p_random);
		p_plugin->scatter_spinbox->set_value(p_scattering);
		p_plugin->bucket_contiguous_checkbox->set_pressed(p_contiguous);
	}
	static Ref<TileMapPattern> tiles_brush(TileMapLayerEditorTilesPlugin *p_plugin) { return p_plugin->selection_pattern; }
	static Vector2 tiles_brush_offset(TileMapLayerEditorTilesPlugin *p_plugin, const Ref<TileMapPattern> &p_pattern, const Ref<TileSet> &p_tile_set) { return (Vector2(p_pattern->get_size()) / 2.0 - Vector2(0.5, 0.5)) * p_tile_set->get_tile_size(); }
	static bool tiles_random(TileMapLayerEditorTilesPlugin *p_plugin) { return p_plugin->random_tile_toggle->is_pressed(); }
	// The terrain palette's list entries by mode: connect 0, path 1, pattern 2 (TileMapLayerEditorTerrainsPlugin::SelectedType).
	static int terrains_type(const String &p_mode) {
		return p_mode == "path" ? int(TileMapLayerEditorTerrainsPlugin::SELECTED_TYPE_PATH) : (p_mode == "pattern" ? int(TileMapLayerEditorTerrainsPlugin::SELECTED_TYPE_PATTERN) : int(TileMapLayerEditorTerrainsPlugin::SELECTED_TYPE_CONNECT));
	}
	static void terrains_tool(TileMapLayerEditorTerrainsPlugin *p_plugin, int p_tool) {
		Button *buttons[] = { p_plugin->paint_tool_button, p_plugin->line_tool_button, p_plugin->rect_tool_button, p_plugin->bucket_tool_button };
		buttons[p_tool]->set_pressed(true);
		buttons[p_tool]->emit_signal(SceneStringName(pressed));
	}
	static void terrains_erase(TileMapLayerEditorTerrainsPlugin *p_plugin, bool p_erase) { p_plugin->erase_button->set_pressed(p_erase); }
	static void terrains_contiguous(TileMapLayerEditorTerrainsPlugin *p_plugin, bool p_contiguous) { p_plugin->bucket_contiguous_checkbox->set_pressed(p_contiguous); }
	// A click on the terrain's row in the tree, then on the mode's item in the list (the connect and path items, or the
	// pattern's item). The palette is rebuilt first, as it is on the frame after a TileSet change.
	static bool terrains_pick(TileMapLayerEditorTerrainsPlugin *p_plugin, int p_set, int p_terrain, int p_type, const Array &p_pattern, const Ref<TileSet> &p_tile_set) {
		p_plugin->tile_set_changed();
		for (TreeItem *item = p_plugin->terrains_tree->get_root()->get_first_child(); item; item = item->get_next_visible()) {
			Dictionary metadata = item->get_metadata(0);
			if (!metadata.has("terrain_set") || int(metadata["terrain_set"]) != p_set || int(metadata["terrain_id"]) != p_terrain) {
				continue;
			}
			item->select(0);
			p_plugin->_update_tiles_list();
			for (int i = 0; i < p_plugin->terrains_tile_list->get_item_count(); i++) {
				Dictionary entry = p_plugin->terrains_tile_list->get_item_metadata(i);
				if (int(entry["type"]) != p_type) {
					continue;
				}
				if (p_type == int(TileMapLayerEditorTerrainsPlugin::SELECTED_TYPE_PATTERN)) {
					TileSet::TerrainsPattern listed(*p_tile_set, p_set);
					listed.from_array(entry["terrains_pattern"]);
					TileSet::TerrainsPattern wanted(*p_tile_set, p_set);
					wanted.from_array(p_pattern);
					if (listed != wanted) {
						continue;
					}
				}
				p_plugin->terrains_tile_list->select(i);
				return true;
			}
			return false;
		}
		return false;
	}
	static bool terrains_has_patterns(TileMapLayerEditorTerrainsPlugin *p_plugin, int p_set, int p_terrain) {
		p_plugin->tile_set_changed();
		return p_set >= 0 && p_set < (int)p_plugin->per_terrain_terrains_patterns.size() && p_terrain >= 0 && p_terrain < (int)p_plugin->per_terrain_terrains_patterns[p_set].size() && !p_plugin->per_terrain_terrains_patterns[p_set][p_terrain].is_empty();
	}
};
