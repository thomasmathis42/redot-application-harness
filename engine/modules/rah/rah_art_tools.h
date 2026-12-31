/**************************************************************************/
/*  rah_art_tools.h                                                       */
/**************************************************************************/
/*  Redot Application Harness (RAH). MIT License. See LICENSE.            */
/**************************************************************************/

#pragma once

#include "core/io/image.h"
#include "core/math/rect2i.h"
#include "core/math/vector2i.h"
#include "core/object/object.h"
#include "core/object/ref_counted.h"
#include "core/templates/vector.h"
#include "editor/scene/2d/sprite_2d_editor_plugin.h"
#include "scene/resources/sprite_frames.h"
#include "scene/resources/texture.h"

class Node;
class RAHRegistry;
class Sprite2D;
class SpriteFramesEditor;

// sprite_art_preview, sprite_art_create_sibling, sprite_art_convert, sprite_frames_info,
// sprite_frames_add_from_sheet, sprite_frames_animation_add and sprite_frames_animation_set: the Sprite2D
// editor's collision, occluder and conversion commands and the SpriteFrames editor's sheet and animation
// commands with explicit arguments (patches 0029 and 0030). The commands run in the editor's own plugins,
// which the tools never aim through the dialogs: no dialog setting, selection order or remembered sheet size
// is read, so one call cannot change the next.
class RAHArtTools : public Object {
	GDCLASS(RAHArtTools, Object);
	friend struct RAHArtToolsTestAccess;

	// A sheet's slicing, in pixels: the cell grid and the frame, separation and offset it implies.
	struct Grid {
		Size2i count;
		Size2i size;
		Size2i separation;
		Size2i offset;
	};

	struct SpriteTarget {
		String path; // The scene.
		int index = -1; // Its tab.
		Node *root = nullptr;
		Sprite2D *sprite = nullptr;
		String node; // The sprite's address in the scene.
		int history = 0; // The scene's undo history.
	};

	struct FramesTarget {
		String path; // The scene.
		int index = -1; // Its tab.
		Node *root = nullptr;
		Node *sprite = nullptr; // An AnimatedSprite2D or AnimatedSprite3D.
		String node;
		Ref<SpriteFrames> frames; // Its SpriteFrames.
		bool in_scene = false;
		bool read_only = false;
		int history = 0;
	};

	static Dictionary _refused(const String &p_code, const String &p_reason, const String &p_message, const Dictionary &p_details = Dictionary());
	static Dictionary _scene(const Dictionary &p_args, String &r_path, int &r_index, Node *&r_root, bool p_edit);
	static Dictionary _sprite(const Dictionary &p_args, SpriteTarget &r_target, bool p_edit);
	static Dictionary _kind(const String &p_kind, int &r_menu);
	static Dictionary _parameters(const Dictionary &p_args, float &r_simplification, int &r_shrink, int &r_grow);
	static Rect2i _frame_rect(const Sprite2D *p_sprite, const Ref<Image> &p_image);
	static Dictionary _geometry(Sprite2D *p_sprite, int p_menu, float p_simplification, int p_shrink, int p_grow, Sprite2DEditor::ArtGeometry &r_geometry);
	static Array _points(const Vector<Vector2> &p_points, int &r_budget, bool &r_truncated);
	static Dictionary _frames(const Dictionary &p_args, FramesTarget &r_target, bool p_edit);
	static Dictionary _frames_editor(SpriteFramesEditor *&r_editor);
	static Dictionary _animation_name(const Variant &p_name);
	static Dictionary _fps(const Variant &p_fps, double &r_fps);
	static Dictionary _sheet(const Variant &p_input, String &r_path, Ref<Texture2D> &r_sheet);
	static Dictionary _pair(const Variant &p_value, const String &p_name, int p_min, Size2i &r_pair);
	static Dictionary _grid(const Dictionary &p_args, const Size2i &p_texture, Grid &r_grid);
	static Dictionary _cells(const Variant &p_cells, const Size2i &p_count, Vector<int> &r_cells);
	static Dictionary _order(const String &p_order, int &r_order);
	static Rect2 _cell_region(const Grid &p_grid, int p_cell);
	static bool _protected_path(const String &p_path);
	static Dictionary _problem(int p_menu, const Sprite2DEditor::ArtGeometry &p_geometry);
	static String _problem_text(int p_menu);
	Dictionary _preview(const Dictionary &p_args);
	Dictionary _create_sibling(const Dictionary &p_args);
	Dictionary _convert(const Dictionary &p_args);
	Dictionary _frames_info(const Dictionary &p_args);
	Dictionary _add_from_sheet(const Dictionary &p_args);
	Dictionary _animation_add(const Dictionary &p_args);
	Dictionary _animation_set(const Dictionary &p_args);

protected:
	static void _bind_methods() {}

public:
	void register_tools(RAHRegistry *p_registry);
};
