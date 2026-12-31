/**************************************************************************/
/*  rah_reference_driver.h                                                */
/**************************************************************************/
/*  Redot Application Harness (RAH) reference build.                      */
/*  MIT License. See LICENSE.                                             */
/**************************************************************************/

#pragma once

#include "core/object/object_id.h"
#include "core/io/resource.h"
#include "core/math/vector2i.h"
#include "core/templates/vector.h"
#include "core/variant/array.h"
#include "core/variant/dictionary.h"
#include "scene/resources/2d/tile_set.h"
#include "scene/resources/animation.h"
#include "scene/resources/texture.h"
#include "editor/plugins/editor_plugin.h"

class AnimationTrackEditor;
class Node;
class SceneTreeDock;
class SpriteFrames;

// Drives the stock editor's node operations through their UI handlers, from a step file,
// inside a headless editor. Used only to generate the differential goldens
// (tests/differential/golden). Active only when RAH_REFERENCE_STEPS is set.
class RAHReferenceDriver : public EditorPlugin {
	GDCLASS(RAHReferenceDriver, EditorPlugin);

public:
	static constexpr const char *ENV_STEPS = "RAH_REFERENCE_STEPS";
	static constexpr const char *ENV_RESULT = "RAH_REFERENCE_RESULT";
	static constexpr const char *ENV_OUT = "RAH_REFERENCE_OUT";

private:
	enum {
		SETTLE_FRAMES = 10, // Frames after the editor is ready before the first step.
		STEP_GAP_FRAMES = 2, // Frames between steps, so deferred dock and layout work has run.
	};

	String steps_path;
	String result_path;
	String out_dir;

	Dictionary plan;
	Array steps;
	Array step_results;
	int next_step = 0;
	int wait_frames = SETTLE_FRAMES;
	bool finished = false;
	bool refused = false; // The operation was refused; later saves are skipped.
	bool failed = false; // A driver-level failure; the run stops.
	ObjectID last_created;
	bool delete_pending = false; // A Remove dialog is open and the step runs again to press its button.
	Dictionary delete_before;
	Dictionary delete_extra;
	Ref<Resource> edited_resource;
	String art_probe; // A Convert guard whose stock operation is run and undone by the confirming step.
	Ref<TileSet> tile_set; // The TileSet the tile steps edit, or the one of the layer they paint.
	ObjectID tile_layer; // The TileMapLayer the brush steps paint.
	bool tile_run = false; // The plan has tile steps.

	bool _is_editor_ready() const;
	void _run_step(const Dictionary &p_step);
	void _finish();
	void _record(const Dictionary &p_step, const String &p_status, const String &p_message, const Dictionary &p_extra = Dictionary());

	// Helpers.
	Node *_edited_root(String &r_error) const;
	Node *_resolve(const String &p_path, String &r_error) const;
	int _history_id() const;
	uint64_t _history_version() const;
	Dictionary _history() const;
	String _take_dialog_messages(SceneTreeDock *p_dock) const;
	bool _select(const Array &p_paths, String &r_error, Vector<Node *> *r_nodes = nullptr);
	String _unlisted(Node *p_root, Node *p_node) const;
	Error _copy_project_files(const String &p_from, const String &p_to) const;

	// Steps.
	void _step_settings(const Dictionary &p_step);
	void _step_open(const Dictionary &p_step);
	void _step_select(const Dictionary &p_step);
	void _step_add_node(const Dictionary &p_step);
	void _step_instance(const Dictionary &p_step);
	void _step_rename(const Dictionary &p_step);
	void _step_reparent(const Dictionary &p_step);
	void _step_delete(const Dictionary &p_step);
	void _step_duplicate(const Dictionary &p_step);
	void _step_change_type(const Dictionary &p_step);
	void _step_save_branch(const Dictionary &p_step);
	void _step_attach_script(const Dictionary &p_step);
	void _step_detach_script(const Dictionary &p_step);
	void _step_tier0(const Dictionary &p_step);
	void _finish_file_step(const Dictionary &p_step, const Dictionary &p_before, const String &p_messages, Dictionary p_extra = Dictionary());
	void _refuse_file_step(const Dictionary &p_step, const String &p_guard, const String &p_natural);
	void _step_file_rename(const Dictionary &p_step);
	void _step_file_move(const Dictionary &p_step);
	void _step_file_duplicate(const Dictionary &p_step);
	void _step_file_delete(const Dictionary &p_step);
	bool _panel(const Dictionary &p_step, AnimationTrackEditor *&r_editor, Ref<Animation> &r_animation, String &r_error) const;
	bool _animation_keys(const Dictionary &p_step, const Ref<Animation> &p_animation, Vector<Vector2i> &r_keys);
	void _step_animation_edit(const Dictionary &p_step);
	void _step_animation_key_insert(const Dictionary &p_step);
	void _step_animation_key_delete(const Dictionary &p_step);
	void _step_animation_key_move(const Dictionary &p_step);
	void _step_sprite_art_open(const Dictionary &p_step);
	void _step_sprite_art_confirm(const Dictionary &p_step);
	String _frames_target(const Dictionary &p_step, Node *&r_node, Ref<SpriteFrames> &r_frames, String &r_error);
	String _frames_sheet_guard(const Dictionary &p_step, Ref<Texture2D> &r_sheet);
	void _step_sprite_frames_pick(const Dictionary &p_step);
	void _step_sprite_frames_add(const Dictionary &p_step);
	void _step_sprite_frames_animation_add(const Dictionary &p_step);
	void _step_sprite_frames_animation_rename(const Dictionary &p_step);
	void _step_sprite_frames_animation_set(const Dictionary &p_step);
	void _step_tileset_open(const Dictionary &p_step);
	void _step_tileset_pick(const Dictionary &p_step);
	void _step_tileset_edit(const Dictionary &p_step);
	void _step_tilemap_open(const Dictionary &p_step);
	void _step_tilemap_brush(const Dictionary &p_step);
	void _step_tilemap_terrain(const Dictionary &p_step);
	void _step_tilemap_stroke(const Dictionary &p_step);
	void _step_snapshot(const Dictionary &p_step);
	void _step_save(const Dictionary &p_step);
	void _step_undo_redo(const Dictionary &p_step, bool p_undo);

protected:
	void _notification(int p_what);

public:
	virtual String get_plugin_name() const override { return "RAHReference"; }

	RAHReferenceDriver();
};
