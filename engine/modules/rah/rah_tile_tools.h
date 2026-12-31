/**************************************************************************/
/*  rah_tile_tools.h                                                      */
/**************************************************************************/
/*  Redot Application Harness (RAH). MIT License. See LICENSE.            */
/**************************************************************************/

#pragma once

#include "rah_write_tools.h"

#include "core/math/rect2i.h"
#include "core/math/vector2i.h"
#include "core/object/object.h"
#include "core/object/ref_counted.h"
#include "core/templates/hash_map.h"
#include "core/templates/vector.h"
#include "editor/scene/2d/tiles/tile_map_layer_editor.h"
#include "editor/scene/2d/tiles/tile_set_atlas_source_editor.h"
#include "scene/resources/2d/tile_set.h"

class Node;
class RAHRegistry;
class TileMapLayer;

// tileset_info, tilemap_cells, the six TileSet atlas writes (tileset_atlas_add, tileset_atlas_set_property,
// tileset_tiles_auto, tileset_tiles_create, tileset_tiles_remove, tileset_alternative_create) and the two
// TileMapLayer brush writes (tilemap_paint, tilemap_paint_terrain): the TileSet editor's atlas commands and the
// TileMapLayer editor's tile and terrain brushes with explicit arguments (patches 0031 and 0032). The commands run
// in the editor's own plugins, which a call aims at the TileSet or layer it names and releases with the plugin's
// drag state idle; no tool button, key or mouse position is read, so one call cannot change the next.
class RAHTileTools : public Object {
	GDCLASS(RAHTileTools, Object);
	friend struct RAHTileToolsTestAccess;
	friend class RAHLive; // M6C-D41: asks _check_idle before a live call.

	// The TileSet a call names: a .tres/.res file, or a scene's built-in TileSet.
	struct TileSetTarget {
		String path; // The file, or the scene.
		String sub; // The built-in TileSet's id in the scene, else empty.
		String address;
		bool scene = false;
		int index = -1; // The scene's tab, when the TileSet is built into a scene that is open.
		Ref<Resource> base; // The file's resource (the scene's PackedScene is not loaded for edits).
		Ref<TileSet> tile_set;
		RAHWriteTools::ResourceCheckpoint checkpoint;
		bool read_only = false;
		int history = 0; // The undo history a command on one of its sources records in.
	};

	struct AtlasTarget {
		TileSetTarget tile_set;
		int source_id = TileSet::INVALID_SOURCE;
		Ref<TileSetAtlasSource> source;
		TileSetAtlasSourceEditor *editor = nullptr;
	};

	struct LayerTarget {
		String path; // The scene.
		int index = -1; // Its tab.
		Node *root = nullptr;
		TileMapLayer *layer = nullptr;
		String node; // The layer's address in the scene.
		Ref<TileSet> tile_set;
		int history = 0; // The scene's undo history.
	};

	// What a brush stroke wrote, as the editor reports it.
	struct Stroke {
		HashMap<Vector2i, TileMapCell> previous;
		String action;
	};

	// Arguments, validated in double before anything is cast to an integer.
	static Dictionary _refused(const String &p_code, const String &p_reason, const String &p_message, const Dictionary &p_details = Dictionary());
	static Dictionary _integer(const Variant &p_value, const String &p_name, double p_min, double p_max, int64_t &r_value, const String &p_range_reason = "range");
	static Dictionary _pair(const Variant &p_value, const String &p_name, int64_t p_min, int64_t p_max, Vector2i &r_pair, const String &p_range_reason = "range");
	static Dictionary _cell(const Variant &p_value, const String &p_name, Vector2i &r_cell);
	static Dictionary _points(const Variant &p_points, const String &p_tool, Vector<Vector2i> &r_points);
	static Dictionary _tool(const String &p_tool, TileMapLayerSubEditorPlugin::BrushTool &r_tool);
	static Dictionary _tile_reference(const Variant &p_tile, const String &p_name, TileMapCell &r_cell);
	static Dictionary _tile_references(const Variant &p_tiles, Vector<TileMapCell> &r_cells);
	static Dictionary _transforms(const Variant &p_transforms, Vector<TileMapLayerEditorTilesPlugin::TileTransformType> &r_transforms);
	static Dictionary _brush_selection(const Dictionary &p_args, bool &r_erase, bool &r_has_tiles, bool &r_has_pattern);
	static Dictionary _random(const Dictionary &p_args, bool p_erase, bool &r_random, double &r_scattering, bool &r_seeded, uint64_t &r_seed);
	static Dictionary _contiguous(const Dictionary &p_args, bool &r_contiguous);
	static Dictionary _atlas_property(const Variant &p_property, const Variant &p_value, String &r_property, Variant &r_value);
	static Dictionary _created_tiles(const Variant &p_tiles, const Vector2i &p_grid, Vector<Vector2i> &r_coords, Vector2i &r_size);
	static Dictionary _removed_tiles(const Variant &p_tiles, Vector<TileSetAtlasSourceEditor::TileSelection> &r_tiles);
	static Dictionary _auto_mode(const String &p_mode, int &r_mode);

	// Limits and counts.
	static double _line_length(const Vector2i &p_from, const Vector2i &p_to, bool p_square);
	static double _stroke_cells(TileMapLayerSubEditorPlugin::BrushTool p_tool, const Vector<Vector2i> &p_points, bool p_square, double p_brush_cells);
	static double _bucket_bound(bool p_empty_cell, const Rect2i &p_used_rect, int64_t p_used_cells);
	static double _bucket_cells(const TileMapLayer *p_layer, const Vector2i &p_cell);
	static Dictionary _check_cells(double p_cells, double p_limit);
	static Dictionary _stroke_failure(TileMapLayerSubEditorPlugin::BrushStrokeResult p_result, double p_limit, const String &p_editor);

	// Read-only, history and scene helpers.
	static bool _read_only_in_scene(const Ref<Resource> &p_resource, const String &p_scene_path);
	static bool _visible_in_scene(const Node *p_node);
	static bool _built_in_to(const Ref<Resource> &p_resource, const String &p_scene);
	static String _history_name(int p_history);
	static bool _same_cell(const TileMapCell &p_a, const TileMapCell &p_b);
	static Variant _cell_variant(const TileMapCell &p_cell);
	static Array _tile_array(const Vector<Vector2i> &p_coords, int p_budget, int &r_count, bool &r_truncated);
	static Dictionary _check_idle();

	Dictionary _tile_set_target(const Dictionary &p_args, TileSetTarget &r_target, bool p_edit);
	Dictionary _atlas_target(const Dictionary &p_args, AtlasTarget &r_target);
	Dictionary _atlas_save(Dictionary p_result, TileSetTarget &p_target, bool p_save);
	Dictionary _layer_target(const Dictionary &p_args, LayerTarget &r_target, bool p_edit);
	Dictionary _brush_panel(const LayerTarget &p_target, TileMapLayerEditor *&r_panel);

	Dictionary _describe_tile_set(const Ref<TileSet> &p_tile_set, int p_source, int p_limit, int p_offset) const;
	Dictionary _info(const Dictionary &p_args);
	Dictionary _cells(const Dictionary &p_args);
	Dictionary _atlas_add(const Dictionary &p_args);
	Dictionary _atlas_set_property(const Dictionary &p_args);
	Dictionary _tiles_auto(const Dictionary &p_args);
	Dictionary _tiles_create(const Dictionary &p_args);
	Dictionary _tiles_remove(const Dictionary &p_args);
	Dictionary _alternative_create(const Dictionary &p_args);
	Dictionary _paint(const Dictionary &p_args);
	Dictionary _paint_terrain(const Dictionary &p_args);
	Dictionary _test_tiles(const Dictionary &p_args);
	void _preview_probe_done(Ref<TileMapPattern> p_pattern, Ref<Texture2D> p_texture);
	int previews_done = 0; // The test tool's pattern previews that came back (a headless sandbox draws no frame, so none do).
	Dictionary _brush_result(const LayerTarget &p_target, const Dictionary &p_args, TileMapLayerSubEditorPlugin::BrushTool p_tool, const Stroke &p_stroke);

protected:
	static void _bind_methods() {}

public:
	void register_tools(RAHRegistry *p_registry);
};
