/**************************************************************************/
/*  rah_tile_tools.cpp                                                    */
/**************************************************************************/
/*  Redot Application Harness (RAH). MIT License. See LICENSE.            */
/**************************************************************************/

#include "rah_tile_tools.h"

#include "rah_node_tools.h"
#include "rah_live.h"
#include "rah_read_support.h"
#include "rah_registry.h"

#include "core/io/file_access.h"
#include "core/io/resource_loader.h"
#include "core/math/math_funcs.h"
#include "core/object/undo_redo.h"
#include "core/os/os.h"
#include "core/templates/hash_set.h"
#include "editor/docks/scene_tree_dock.h"
#include "editor/editor_data.h"
#include "editor/editor_node.h"
#include "editor/editor_undo_redo_manager.h"
#include "editor/scene/2d/tiles/tile_set_atlas_source_editor.h"
#include "editor/scene/2d/tiles/tile_set_editor.h"
#include "editor/scene/2d/tiles/tiles_editor_plugin.h"
#include "scene/2d/tile_map_layer.h"
#include "scene/gui/range.h"
#include "scene/main/canvas_item.h"
#include "scene/main/canvas_layer.h"
#include "scene/main/node.h"
#include "scene/main/window.h"
#include "scene/resources/2d/tile_set.h"
#include "scene/resources/texture.h"

using Read = RAHReadSupport;
using BrushTool = TileMapLayerSubEditorPlugin::BrushTool;
using TransformType = TileMapLayerEditorTilesPlugin::TileTransformType;

namespace {
constexpr int MAX_LISTED_CELLS = 256; // Cells and tiles a result lists.
constexpr int MAX_PAGE_CELLS = 5000;
constexpr int DEFAULT_PAGE_CELLS = 1000;
constexpr int MAX_PAGE_TILES = 1000;
constexpr int DEFAULT_PAGE_TILES = 200;
constexpr double MAX_TILE_CELLS = 65536; // Cells one tilemap_paint call may write.
constexpr double MAX_TERRAIN_CELLS = 4096; // Cells one tilemap_paint_terrain call may write.
constexpr int MAX_STROKE_POINTS = 4096;
constexpr int MAX_BRUSH_TILES = 256;
constexpr int MAX_TRANSFORMS = 8;
constexpr int MAX_LISTED_TILES = 4096; // Tiles one create or remove call may name.
constexpr double MAX_AUTO_GRID_CELLS = 65536; // The grid tileset_tiles_auto may scan.
constexpr double MAX_AUTO_PIXELS = 16777216; // The texture area tileset_tiles_auto may scan.
constexpr double CELL_MIN = -32768; // TileMapLayer saves cell coordinates as int16.
constexpr double CELL_MAX = 32767;
constexpr double ID_MAX = 32767; // TileMapCell holds source, atlas coordinates and alternative as int16.
constexpr double ATLAS_VALUE_MAX = 65536; // Pixels: margins, separation and region size.
constexpr double SCATTERING_MAX = 1000;
// The bits of an alternative tile id that flip or transpose a cell; a stored alternative id never has them.
constexpr int TRANSFORM_BITS = TileSetAtlasSource::TRANSFORM_FLIP_H | TileSetAtlasSource::TRANSFORM_FLIP_V | TileSetAtlasSource::TRANSFORM_TRANSPOSE;
constexpr double SEED_MAX = 9007199254740991.0; // 2^53 - 1: every whole number up to it is exact in a double.
constexpr int NAME_MAX_LENGTH = 256;

Dictionary field(const String &p_type, const Variant &p_default, const String &p_description) {
	Dictionary result;
	result["type"] = p_type;
	if (p_default.get_type() != Variant::NIL) {
		result["default"] = p_default;
	}
	result["description"] = p_description;
	return result;
}

Dictionary array_field(const Dictionary &p_items, const String &p_description) {
	Dictionary result;
	result["type"] = "array";
	result["description"] = p_description;
	result["items"] = p_items;
	return result;
}

Dictionary int_array_field(const String &p_description) {
	Dictionary items;
	items["type"] = "integer";
	return array_field(items, p_description);
}

Dictionary choice_field(const Array &p_values, const Variant &p_default, const String &p_description) {
	Dictionary result = field("string", p_default, p_description);
	result["enum"] = p_values;
	return result;
}

Dictionary object_field(const Dictionary &p_properties, const Array &p_required, const String &p_description) {
	Dictionary result;
	result["type"] = "object";
	result["description"] = p_description;
	result["properties"] = p_properties;
	result["required"] = p_required;
	return result;
}

void select_node(Node *p_node) {
	EditorSelection *selection = EditorNode::get_singleton()->get_editor_selection();
	selection->clear();
	selection->add_node(p_node);
}

// The undo history of a scene or the global one, with its version, to see whether a command recorded an action.
struct HistoryMark {
	UndoRedo *undo = nullptr;
	uint64_t version = 0;
	explicit HistoryMark(int p_history) {
		undo = EditorUndoRedoManager::get_singleton()->get_or_create_history(p_history).undo_redo;
		version = undo ? undo->get_version() : 0;
	}
	bool changed() const { return undo && undo->get_version() != version; }
	String last_action() const { return (undo && undo->get_current_action() >= 0) ? undo->get_action_name(undo->get_current_action()) : String(); }
};

// The value a spin box with the editor's min and step holds after a number is typed in (Range snaps with R128
// arithmetic; a decimal step like 0.001 is not exact in binary). A value off the step is refused.
struct StepSnap : public Range {
	static double snap(double p_value, double p_min, double p_step) { return _snapped_r128(p_value - p_min, p_step) + p_min; }
};

struct CellOrder {
	bool operator()(const Vector2i &p_a, const Vector2i &p_b) const { return p_a.y != p_b.y ? p_a.y < p_b.y : p_a.x < p_b.x; }
};

Array vector_array(const Vector2i &p_value) {
	return Array{ p_value.x, p_value.y };
}

Array rect_array(const Rect2i &p_rect) {
	return Array{ p_rect.position.x, p_rect.position.y, p_rect.size.x, p_rect.size.y };
}

Variant texture_path(const Ref<Texture2D> &p_texture) {
	if (p_texture.is_null() || p_texture->get_path().is_empty() || p_texture->is_built_in()) {
		return Variant();
	}
	return Read::resource_path(p_texture->get_path());
}

String shape_name(TileSet::TileShape p_shape) {
	switch (p_shape) {
		case TileSet::TILE_SHAPE_ISOMETRIC:
			return "isometric";
		case TileSet::TILE_SHAPE_HALF_OFFSET_SQUARE:
			return "half_offset_square";
		case TileSet::TILE_SHAPE_HEXAGON:
			return "hexagon";
		default:
			return "square";
	}
}

String layout_name(TileSet::TileLayout p_layout) {
	switch (p_layout) {
		case TileSet::TILE_LAYOUT_STACKED_OFFSET:
			return "stacked_offset";
		case TileSet::TILE_LAYOUT_STAIRS_RIGHT:
			return "stairs_right";
		case TileSet::TILE_LAYOUT_STAIRS_DOWN:
			return "stairs_down";
		case TileSet::TILE_LAYOUT_DIAMOND_RIGHT:
			return "diamond_right";
		case TileSet::TILE_LAYOUT_DIAMOND_DOWN:
			return "diamond_down";
		default:
			return "stacked";
	}
}

String terrain_mode_name(TileSet::TerrainMode p_mode) {
	switch (p_mode) {
		case TileSet::TERRAIN_MODE_MATCH_CORNERS:
			return "match_corners";
		case TileSet::TERRAIN_MODE_MATCH_SIDES:
			return "match_sides";
		default:
			return "match_corners_and_sides";
	}
}

Vector<Vector2i> atlas_tiles(const Ref<TileSetAtlasSource> &p_source) {
	Vector<Vector2i> tiles;
	for (int i = 0; i < p_source->get_tiles_count(); i++) {
		tiles.push_back(p_source->get_tile_id(i));
	}
	tiles.sort_custom<CellOrder>();
	return tiles;
}

// Every (tile, alternative) of an atlas source, the alternative in the high bits of the key's second component.
HashSet<Vector3i> atlas_alternatives(const Ref<TileSetAtlasSource> &p_source) {
	HashSet<Vector3i> result;
	for (int i = 0; i < p_source->get_tiles_count(); i++) {
		const Vector2i coords = p_source->get_tile_id(i);
		for (int j = 0; j < p_source->get_alternative_tiles_count(coords); j++) {
			result.insert(Vector3i(coords.x, coords.y, p_source->get_alternative_tile_id(coords, j)));
		}
	}
	return result;
}
} // namespace

// --- Arguments ---------------------------------------------------------------------------

Dictionary RAHTileTools::_refused(const String &p_code, const String &p_reason, const String &p_message, const Dictionary &p_details) {
	Dictionary details = p_details.duplicate();
	details["reason"] = p_reason;
	return Read::error(p_code, p_message, details);
}

// A JSON number that is a whole number inside the range, checked as a double: casting a double outside the integer
// type's range is undefined behavior, so nothing is cast before the range check.
Dictionary RAHTileTools::_integer(const Variant &p_value, const String &p_name, double p_min, double p_max, int64_t &r_value, const String &p_range_reason) {
	Dictionary details;
	details["argument"] = p_name;
	if (p_value.get_type() != Variant::INT && p_value.get_type() != Variant::FLOAT) {
		return _refused("bad_argument", "not_a_number", p_name + " must be a number", details);
	}
	const double value = p_value;
	if (!Math::is_finite(value)) {
		return _refused("bad_argument", "not_finite", p_name + " must be a finite number", details);
	}
	if (Math::floor(value) != value) {
		return _refused("bad_argument", "not_whole", p_name + " must be a whole number", details);
	}
	if (value < p_min || value > p_max) {
		details["min"] = p_min;
		details["max"] = p_max;
		return _refused("bad_argument", p_range_reason, vformat("%s must be from %d to %d", p_name, int64_t(p_min), int64_t(p_max)), details);
	}
	r_value = int64_t(value);
	return Dictionary();
}

Dictionary RAHTileTools::_pair(const Variant &p_value, const String &p_name, int64_t p_min, int64_t p_max, Vector2i &r_pair, const String &p_range_reason) {
	if (p_value.get_type() != Variant::ARRAY || Array(p_value).size() != 2) {
		Dictionary details;
		details["argument"] = p_name;
		return _refused("bad_argument", "pair", p_name + " must be an array of two numbers", details);
	}
	const Array pair = p_value;
	int64_t x = 0;
	int64_t y = 0;
	Dictionary failure = _integer(pair[0], p_name + "[0]", double(p_min), double(p_max), x, p_range_reason);
	if (!failure.is_empty()) {
		return failure;
	}
	failure = _integer(pair[1], p_name + "[1]", double(p_min), double(p_max), y, p_range_reason);
	if (!failure.is_empty()) {
		return failure;
	}
	r_pair = Vector2i(int(x), int(y));
	return Dictionary();
}

// M6C-D23: a cell is saved as two int16 coordinates, so a point beyond them would wrap in the layer.
Dictionary RAHTileTools::_cell(const Variant &p_value, const String &p_name, Vector2i &r_cell) {
	return _pair(p_value, p_name, int64_t(CELL_MIN), int64_t(CELL_MAX), r_cell, "cell_out_of_range");
}

Dictionary RAHTileTools::_points(const Variant &p_points, const String &p_tool, Vector<Vector2i> &r_points) {
	r_points.clear();
	if (p_points.get_type() != Variant::ARRAY) {
		return _refused("bad_argument", "points", "points must be an array of [x, y] cells");
	}
	const Array points = p_points;
	const int minimum = 1;
	const int maximum = p_tool == "paint" ? MAX_STROKE_POINTS : (p_tool == "line" || p_tool == "rect") ? 2 : 1;
	if (points.size() < minimum || points.size() > maximum || ((p_tool == "line" || p_tool == "rect") && points.size() != 2)) {
		Dictionary details;
		details["tool"] = p_tool;
		details["max"] = maximum;
		return _refused("bad_argument", "point_count", p_tool == "paint" ? String("paint takes 1 to 4096 points") : p_tool == "bucket" ? String("bucket takes exactly 1 point") : "line and rect take exactly 2 points", details);
	}
	for (int i = 0; i < points.size(); i++) {
		Vector2i cell;
		const Dictionary failure = _cell(points[i], vformat("points[%d]", i), cell);
		if (!failure.is_empty()) {
			return failure;
		}
		r_points.push_back(cell);
	}
	return Dictionary();
}

Dictionary RAHTileTools::_tool(const String &p_tool, BrushTool &r_tool) {
	if (p_tool == "paint") {
		r_tool = TileMapLayerSubEditorPlugin::BRUSH_PAINT;
	} else if (p_tool == "line") {
		r_tool = TileMapLayerSubEditorPlugin::BRUSH_LINE;
	} else if (p_tool == "rect") {
		r_tool = TileMapLayerSubEditorPlugin::BRUSH_RECT;
	} else if (p_tool == "bucket") {
		r_tool = TileMapLayerSubEditorPlugin::BRUSH_BUCKET;
	} else {
		return _refused("bad_argument", "tool", "tool must be paint, line, rect or bucket: " + Read::safe_text(p_tool));
	}
	return Dictionary();
}

// A tile as the palette selects it: {source, atlas_coords, alternative}. Every id is validated in double before the
// int16 cell is built.
Dictionary RAHTileTools::_tile_reference(const Variant &p_tile, const String &p_name, TileMapCell &r_cell) {
	if (p_tile.get_type() != Variant::DICTIONARY) {
		Dictionary details;
		details["argument"] = p_name;
		return _refused("bad_argument", "tile", p_name + " must be {source, atlas_coords, alternative}", details);
	}
	const Dictionary tile = p_tile;
	for (const Variant &key : tile.keys()) {
		if (String(key) != "source" && String(key) != "atlas_coords" && String(key) != "alternative") {
			Dictionary details;
			details["argument"] = p_name;
			return _refused("bad_argument", "tile", p_name + " has an unknown key: " + Read::safe_text(String(key)), details);
		}
	}
	if (!tile.has("source") || !tile.has("atlas_coords")) {
		Dictionary details;
		details["argument"] = p_name;
		return _refused("bad_argument", "tile", p_name + " needs source and atlas_coords", details);
	}
	int64_t source = 0;
	int64_t alternative = 0;
	Vector2i coords;
	Dictionary failure = _integer(tile["source"], p_name + ".source", 0, ID_MAX, source);
	if (!failure.is_empty()) {
		return failure;
	}
	failure = _pair(tile["atlas_coords"], p_name + ".atlas_coords", 0, int64_t(ID_MAX), coords);
	if (!failure.is_empty()) {
		return failure;
	}
	if (tile.has("alternative")) {
		failure = _integer(tile["alternative"], p_name + ".alternative", 0, ID_MAX, alternative);
		if (!failure.is_empty()) {
			return failure;
		}
	}
	r_cell = TileMapCell(int(source), coords, int(alternative));
	return Dictionary();
}

Dictionary RAHTileTools::_tile_references(const Variant &p_tiles, Vector<TileMapCell> &r_cells) {
	r_cells.clear();
	if (p_tiles.get_type() != Variant::ARRAY || Array(p_tiles).is_empty() || Array(p_tiles).size() > MAX_BRUSH_TILES) {
		Dictionary details;
		details["max"] = MAX_BRUSH_TILES;
		return _refused("bad_argument", "tile_count", "tiles must list 1 to 256 tiles", details);
	}
	const Array tiles = p_tiles;
	for (int i = 0; i < tiles.size(); i++) {
		TileMapCell cell;
		const Dictionary failure = _tile_reference(tiles[i], vformat("tiles[%d]", i), cell);
		if (!failure.is_empty()) {
			return failure;
		}
		if (r_cells.has(cell)) {
			Dictionary details;
			details["argument"] = vformat("tiles[%d]", i);
			return _refused("bad_argument", "duplicate_tile", "a tile is listed twice", details);
		}
		r_cells.push_back(cell);
	}
	return Dictionary();
}

Dictionary RAHTileTools::_transforms(const Variant &p_transforms, Vector<TransformType> &r_transforms) {
	r_transforms.clear();
	if (p_transforms.get_type() != Variant::ARRAY || Array(p_transforms).size() > MAX_TRANSFORMS) {
		Dictionary details;
		details["max"] = MAX_TRANSFORMS;
		return _refused("bad_argument", "transform_count", "transform takes at most 8 steps", details);
	}
	for (const Variant &item : Array(p_transforms)) {
		const String name = item.get_type() == Variant::STRING ? String(item) : String();
		if (name == "rotate_left") {
			r_transforms.push_back(TileMapLayerEditorTilesPlugin::TRANSFORM_ROTATE_LEFT);
		} else if (name == "rotate_right") {
			r_transforms.push_back(TileMapLayerEditorTilesPlugin::TRANSFORM_ROTATE_RIGHT);
		} else if (name == "flip_h") {
			r_transforms.push_back(TileMapLayerEditorTilesPlugin::TRANSFORM_FLIP_H);
		} else if (name == "flip_v") {
			r_transforms.push_back(TileMapLayerEditorTilesPlugin::TRANSFORM_FLIP_V);
		} else {
			return _refused("bad_argument", "transform", "a transform step must be rotate_left, rotate_right, flip_h or flip_v");
		}
	}
	return Dictionary();
}

// Exactly one of tiles, pattern and erase: true.
Dictionary RAHTileTools::_brush_selection(const Dictionary &p_args, bool &r_erase, bool &r_has_tiles, bool &r_has_pattern) {
	r_erase = false;
	if (p_args.has("erase")) {
		if (p_args["erase"].get_type() != Variant::BOOL) {
			return _refused("bad_argument", "erase", "erase must be a boolean");
		}
		r_erase = p_args["erase"];
	}
	r_has_tiles = p_args.has("tiles");
	r_has_pattern = p_args.has("pattern");
	if (int(r_has_tiles) + int(r_has_pattern) + int(r_erase) != 1) {
		return _refused("bad_argument", "brush", "give exactly one of tiles, pattern and erase: true");
	}
	if (r_erase && p_args.has("transform")) {
		return _refused("bad_argument", "erase_transform", "transform needs tiles or pattern; the eraser is one empty cell");
	}
	return Dictionary();
}

Dictionary RAHTileTools::_random(const Dictionary &p_args, bool p_erase, bool &r_random, double &r_scattering, bool &r_seeded, uint64_t &r_seed) {
	r_random = false;
	r_scattering = 0;
	r_seeded = false;
	r_seed = 0;
	if (p_args.has("random")) {
		if (p_args["random"].get_type() != Variant::BOOL) {
			return _refused("bad_argument", "random", "random must be a boolean");
		}
		r_random = p_args["random"];
	}
	if (p_erase && (r_random || p_args.has("scattering") || p_args.has("seed"))) {
		return _refused("bad_argument", "erase_random", "random, scattering and seed do not apply to the eraser");
	}
	if (!r_random && (p_args.has("scattering") || p_args.has("seed"))) {
		return _refused("bad_argument", "random_required", "scattering and seed need random: true");
	}
	if (p_args.has("scattering")) {
		const Variant value = p_args["scattering"];
		if ((value.get_type() != Variant::INT && value.get_type() != Variant::FLOAT) || !Math::is_finite(double(value))) {
			return _refused("bad_argument", "not_finite", "scattering must be a finite number");
		}
		r_scattering = value;
		if (r_scattering < 0 || r_scattering > SCATTERING_MAX) {
			Dictionary details;
			details["argument"] = "scattering";
			details["min"] = 0;
			details["max"] = SCATTERING_MAX;
			return _refused("bad_argument", "range", "scattering must be from 0 to 1000", details);
		}
		const double snapped = StepSnap::snap(r_scattering, 0.0, 0.001);
		if (Math::abs(snapped - r_scattering) > 1e-9) {
			Dictionary details;
			details["argument"] = "scattering";
			details["step"] = 0.001;
			return _refused("bad_argument", "step", "scattering must be a multiple of 0.001", details);
		}
		r_scattering = snapped;
	}
	if (p_args.has("seed")) {
		int64_t seed = 0;
		const Dictionary failure = _integer(p_args["seed"], "seed", 0, SEED_MAX, seed);
		if (!failure.is_empty()) {
			return failure;
		}
		r_seeded = true;
		r_seed = uint64_t(seed);
	}
	return Dictionary();
}

Dictionary RAHTileTools::_contiguous(const Dictionary &p_args, bool &r_contiguous) {
	r_contiguous = true;
	if (p_args.has("contiguous")) {
		if (p_args["contiguous"].get_type() != Variant::BOOL) {
			return _refused("bad_argument", "contiguous", "contiguous must be a boolean");
		}
		r_contiguous = p_args["contiguous"];
	}
	return Dictionary();
}

// The atlas inspector's own fields. The name has no editor limit; RAH keeps it a short single line.
Dictionary RAHTileTools::_atlas_property(const Variant &p_property, const Variant &p_value, String &r_property, Variant &r_value) {
	const String property = p_property.get_type() == Variant::STRING ? String(p_property) : String();
	r_property = property;
	if (property == "name") {
		if (p_value.get_type() != Variant::STRING) {
			return _refused("bad_argument", "value", "name must be a string");
		}
		const String name = p_value;
		if (name.length() > NAME_MAX_LENGTH || name.contains_char('\n') || name.contains_char('\r')) {
			return _refused("bad_argument", "value", "name must be one line of at most 256 characters");
		}
		r_value = name;
	} else if (property == "margins" || property == "separation" || property == "texture_region_size") {
		Vector2i pair;
		const bool size = property == "texture_region_size";
		const Dictionary failure = _pair(p_value, property, size ? 1 : 0, int64_t(ATLAS_VALUE_MAX), pair);
		if (!failure.is_empty()) {
			return failure;
		}
		r_value = pair;
	} else if (property == "use_texture_padding") {
		if (p_value.get_type() != Variant::BOOL) {
			return _refused("bad_argument", "value", "use_texture_padding must be a boolean");
		}
		r_value = p_value;
	} else {
		return _refused("bad_argument", "property", "property must be name, margins, separation, texture_region_size or use_texture_padding: " + Read::safe_text(property));
	}
	return Dictionary();
}

// Tiles to create: one size for the call, inside the atlas grid, none twice.
Dictionary RAHTileTools::_created_tiles(const Variant &p_tiles, const Vector2i &p_grid, Vector<Vector2i> &r_coords, Vector2i &r_size) {
	r_coords.clear();
	r_size = Vector2i(1, 1);
	if (p_tiles.get_type() != Variant::ARRAY || Array(p_tiles).is_empty() || Array(p_tiles).size() > MAX_LISTED_TILES) {
		Dictionary details;
		details["max"] = MAX_LISTED_TILES;
		return _refused("bad_argument", "tile_count", "tiles must list 1 to 4096 tiles", details);
	}
	const Array tiles = p_tiles;
	HashSet<Vector2i> seen;
	for (int i = 0; i < tiles.size(); i++) {
		const String name = vformat("tiles[%d]", i);
		if (tiles[i].get_type() != Variant::DICTIONARY) {
			return _refused("bad_argument", "tile", name + " must be {atlas_coords, size}");
		}
		const Dictionary tile = tiles[i];
		for (const Variant &key : tile.keys()) {
			if (String(key) != "atlas_coords" && String(key) != "size") {
				return _refused("bad_argument", "tile", name + " has an unknown key: " + Read::safe_text(String(key)));
			}
		}
		if (!tile.has("atlas_coords")) {
			return _refused("bad_argument", "tile", name + " needs atlas_coords");
		}
		Vector2i coords;
		Dictionary failure = _pair(tile["atlas_coords"], name + ".atlas_coords", 0, int64_t(ID_MAX), coords);
		if (!failure.is_empty()) {
			return failure;
		}
		Vector2i size(1, 1);
		if (tile.has("size")) {
			failure = _pair(tile["size"], name + ".size", 1, int64_t(ATLAS_VALUE_MAX), size);
			if (!failure.is_empty()) {
				return failure;
			}
		}
		if (i == 0) {
			r_size = size;
		} else if (size != r_size) {
			return _refused("bad_argument", "mixed_sizes", "every tile of one call must have the same size");
		}
		if (int64_t(coords.x) + size.x > p_grid.x || int64_t(coords.y) + size.y > p_grid.y) {
			Dictionary details;
			details["argument"] = name;
			details["grid_size"] = vector_array(p_grid);
			return _refused("bad_argument", "outside_grid", name + " does not fit in the atlas grid", details);
		}
		if (seen.has(coords)) {
			Dictionary details;
			details["argument"] = name;
			return _refused("bad_argument", "duplicate_tile", name + " is listed twice", details);
		}
		seen.insert(coords);
		r_coords.push_back(coords);
	}
	if (r_size != Vector2i(1, 1) && r_coords.size() != 1) {
		return _refused("bad_argument", "one_big_tile", "a tile larger than 1x1 is created alone (the editor's Shift-drag makes one)");
	}
	return Dictionary();
}

Dictionary RAHTileTools::_removed_tiles(const Variant &p_tiles, Vector<TileSetAtlasSourceEditor::TileSelection> &r_tiles) {
	r_tiles.clear();
	if (p_tiles.get_type() != Variant::ARRAY || Array(p_tiles).is_empty() || Array(p_tiles).size() > MAX_LISTED_TILES) {
		Dictionary details;
		details["max"] = MAX_LISTED_TILES;
		return _refused("bad_argument", "tile_count", "tiles must list 1 to 4096 tiles", details);
	}
	const Array tiles = p_tiles;
	HashSet<Vector3i> seen;
	for (int i = 0; i < tiles.size(); i++) {
		const String name = vformat("tiles[%d]", i);
		if (tiles[i].get_type() != Variant::DICTIONARY) {
			return _refused("bad_argument", "tile", name + " must be {atlas_coords, alternative}");
		}
		const Dictionary tile = tiles[i];
		for (const Variant &key : tile.keys()) {
			if (String(key) != "atlas_coords" && String(key) != "alternative") {
				return _refused("bad_argument", "tile", name + " has an unknown key: " + Read::safe_text(String(key)));
			}
		}
		if (!tile.has("atlas_coords")) {
			return _refused("bad_argument", "tile", name + " needs atlas_coords");
		}
		Vector2i coords;
		Dictionary failure = _pair(tile["atlas_coords"], name + ".atlas_coords", 0, int64_t(ID_MAX), coords);
		if (!failure.is_empty()) {
			return failure;
		}
		int64_t alternative = 0;
		if (tile.has("alternative")) {
			failure = _integer(tile["alternative"], name + ".alternative", 0, ID_MAX, alternative);
			if (!failure.is_empty()) {
				return failure;
			}
			// M6C-D33: the editor's Delete takes the stored id. A transformed id (flip or transpose bits set) passes the
			// editor's existence test, which strips the bits, but its removal and its undo would act on the raw id, so
			// an undo could create a tile that was never there.
			if ((alternative & TRANSFORM_BITS) != 0) {
				Dictionary details;
				details["argument"] = name + ".alternative";
				return _refused("bad_argument", "transformed_alternative", name + ".alternative must be a stored alternative id, without the flip and transpose bits", details);
			}
		}
		const Vector3i key(coords.x, coords.y, int(alternative));
		if (seen.has(key)) {
			Dictionary details;
			details["argument"] = name;
			return _refused("bad_argument", "duplicate_tile", name + " is listed twice", details);
		}
		seen.insert(key);
		TileSetAtlasSourceEditor::TileSelection selected;
		selected.tile = coords;
		selected.alternative = int(alternative);
		r_tiles.push_back(selected);
	}
	return Dictionary();
}

Dictionary RAHTileTools::_auto_mode(const String &p_mode, int &r_mode) {
	if (p_mode == "create_opaque") {
		r_mode = 0;
	} else if (p_mode == "remove_transparent") {
		r_mode = 1;
	} else if (p_mode == "remove_outside") {
		r_mode = 2;
	} else {
		return _refused("bad_argument", "mode", "mode must be create_opaque, remove_transparent or remove_outside: " + Read::safe_text(p_mode));
	}
	return Dictionary();
}

// --- Limits ------------------------------------------------------------------------------

// The cells a line between two cells can have, as a double so a distance of 65535 cells cannot overflow a product.
// A square grid's line has the larger of the two distances (Bresenham); the half-offset shapes can have up to the sum.
double RAHTileTools::_line_length(const Vector2i &p_from, const Vector2i &p_to, bool p_square) {
	const double dx = Math::abs(double(p_to.x) - double(p_from.x));
	const double dy = Math::abs(double(p_to.y) - double(p_from.y));
	return (p_square ? MAX(dx, dy) : dx + dy) + 1;
}

// M6C-D26: an upper bound on the cells one stroke writes, checked before anything is recorded. A paint stroke is its
// first cell and one line per motion; a line is one line; a rect is its area. A stamped brush multiplies the lines.
double RAHTileTools::_stroke_cells(BrushTool p_tool, const Vector<Vector2i> &p_points, bool p_square, double p_brush_cells) {
	if (p_points.is_empty()) {
		return 0;
	}
	switch (p_tool) {
		case TileMapLayerSubEditorPlugin::BRUSH_PAINT: {
			double cells = 1;
			for (int i = 1; i < p_points.size(); i++) {
				cells += _line_length(p_points[i - 1], p_points[i], p_square);
			}
			return cells * MAX(p_brush_cells, 1.0);
		}
		case TileMapLayerSubEditorPlugin::BRUSH_LINE: {
			return _line_length(p_points[0], p_points[p_points.size() - 1], p_square) * MAX(p_brush_cells, 1.0);
		}
		case TileMapLayerSubEditorPlugin::BRUSH_RECT: {
			const Vector2i a = p_points[0];
			const Vector2i b = p_points[p_points.size() - 1];
			return (Math::abs(double(b.x) - double(a.x)) + 1) * (Math::abs(double(b.y) - double(a.y)) + 1);
		}
		default:
			return 0;
	}
}

// The cells a bucket fill can write: a fill from an empty cell is bounded by the layer's used rectangle (the editor
// refuses to flood past it), a fill from a tile by the layer's used cells. It stops a flood across a sparse layer.
double RAHTileTools::_bucket_bound(bool p_empty_cell, const Rect2i &p_used_rect, int64_t p_used_cells) {
	return p_empty_cell ? double(p_used_rect.size.x) * double(p_used_rect.size.y) : double(p_used_cells);
}

double RAHTileTools::_bucket_cells(const TileMapLayer *p_layer, const Vector2i &p_cell) {
	const bool empty = p_layer->get_cell(p_cell).source_id == TileSet::INVALID_SOURCE;
	return _bucket_bound(empty, empty ? p_layer->get_used_rect() : Rect2i(), empty ? 0 : p_layer->get_used_cells().size());
}

Dictionary RAHTileTools::_check_cells(double p_cells, double p_limit) {
	if (p_cells <= p_limit) {
		return Dictionary();
	}
	Dictionary details;
	details["cells"] = MIN(p_cells, 1e15);
	details["limit"] = p_limit;
	return _refused("bad_argument", "too_many_cells", vformat("the stroke can write up to %d cells; the limit is %d", int64_t(MIN(p_cells, 1e15)), int64_t(p_limit)), details);
}

// What the editor reports of a stroke it refused (M6C-D36): nothing was applied or recorded.
Dictionary RAHTileTools::_stroke_failure(TileMapLayerSubEditorPlugin::BrushStrokeResult p_result, double p_limit, const String &p_editor) {
	switch (p_result) {
		case TileMapLayerSubEditorPlugin::BRUSH_STROKE_OK:
			return Dictionary();
		case TileMapLayerSubEditorPlugin::BRUSH_STROKE_CELL_OUT_OF_RANGE: {
			Dictionary details;
			details["min"] = CELL_MIN;
			details["max"] = CELL_MAX;
			return _refused("bad_argument", "cell_out_of_range", "the stroke would write a cell outside -32768..32767 (a brush or a terrain's neighbors reach past the points); nothing was changed", details);
		}
		case TileMapLayerSubEditorPlugin::BRUSH_STROKE_TOO_MANY_CELLS: {
			Dictionary details;
			details["limit"] = p_limit;
			return _refused("bad_argument", "too_many_cells", vformat("the stroke would write more than %d cells (neighbors a terrain fixes count); nothing was changed", int64_t(p_limit)), details);
		}
		default:
			return Read::error("not_ready", "the " + p_editor + " editor could not start the stroke");
	}
}

// --- Read-only, history and scene helpers ----------------------------------------------------------

bool RAHTileTools::_built_in_to(const Ref<Resource> &p_resource, const String &p_scene) {
	if (p_resource.is_null() || !p_resource->is_built_in()) {
		return false;
	}
	const String path = p_resource->get_path();
	return path.is_empty() || path.get_slice("::", 0) == p_scene;
}

// The editor's read-only rule, with the scene a call names in place of the editor's active tab: a resource built into
// another scene (an instance's or an inherited scene's) is read-only, as is anything from an imported file.
bool RAHTileTools::_read_only_in_scene(const Ref<Resource> &p_resource, const String &p_scene_path) {
	if (p_resource.is_null()) {
		return false;
	}
	const String path = p_resource->get_path();
	if (!path.is_resource_file()) {
		const int srpos = path.find("::");
		if (srpos != -1) {
			const String base = path.substr(0, srpos);
			if (ResourceLoader::get_resource_type(base) == "PackedScene") {
				if (p_scene_path != base || FileAccess::exists(base + ".import")) {
					return true;
				}
			} else if (FileAccess::exists(base + ".import")) {
				return true;
			}
		}
	} else if (FileAccess::exists(path + ".import")) {
		return true;
	}
	return false;
}

// Visible as the editor draws it (CanvasItem::is_visible_in_tree). A scene in the active tab is in the tree and the
// engine answers. A scene in another tab is not, so its answer is rebuilt from the same rules as CanvasItem's
// _enter_tree: a CanvasItem is hidden by itself or by its CanvasItem parent; under a CanvasLayer only that layer's own
// visibility counts; under any other node, the nearest Window's visibility (a SubViewport does not hide anything).
bool RAHTileTools::_visible_in_scene(const Node *p_node) {
	const CanvasItem *item = Object::cast_to<CanvasItem>(p_node);
	if (!item) {
		return true;
	}
	if (item->is_inside_tree()) {
		return item->is_visible_in_tree();
	}
	if (!item->is_visible()) {
		return false;
	}
	const Node *parent = item->get_parent();
	if (!parent) {
		return true;
	}
	if (Object::cast_to<CanvasItem>(parent)) {
		return _visible_in_scene(parent);
	}
	if (const CanvasLayer *layer = Object::cast_to<CanvasLayer>(parent)) {
		return layer->is_visible();
	}
	for (const Node *node = parent; node; node = node->get_parent()) {
		if (const Window *window = Object::cast_to<Window>(node)) {
			return window->is_visible();
		}
		if (Object::cast_to<Viewport>(node)) {
			return true;
		}
	}
	return true;
}

// M6C-D34: a drag in progress belongs to a person (a stroke, or an atlas drag). Every step that retargets the editor
// (opening a scene, selecting a node, showing a TileSet) commits or cancels one, so a call checks first, before it
// changes anything, and a refused call leaves the drag, the selection and both histories as they were.
Dictionary RAHTileTools::_check_idle() {
	TileMapEditorPlugin *plugin = TileMapEditorPlugin::get_singleton();
	TileMapLayerEditor *panel = plugin ? plugin->get_tile_map_layer_editor() : nullptr;
	if (panel) {
		const TileMapLayerEditorTilesPlugin *tiles = panel->get_tiles_plugin();
		const TileMapLayerEditorTerrainsPlugin *terrains = panel->get_terrains_plugin();
		if ((tiles && tiles->is_dragging()) || (terrains && terrains->is_dragging())) {
			return Read::error("busy", "the TileMapLayer editor is in the middle of a drag");
		}
	}
	const TileSetEditor *editor = TileSetEditor::get_singleton();
	if (editor && editor->get_atlas_source_editor() && editor->get_atlas_source_editor()->is_dragging()) {
		return Read::error("busy", "the atlas source editor is in the middle of a drag");
	}
	return Dictionary();
}

String RAHTileTools::_history_name(int p_history) {
	return p_history == EditorUndoRedoManager::GLOBAL_HISTORY ? "global" : "scene";
}

bool RAHTileTools::_same_cell(const TileMapCell &p_a, const TileMapCell &p_b) {
	return p_a.source_id == p_b.source_id && p_a.get_atlas_coords() == p_b.get_atlas_coords() && p_a.alternative_tile == p_b.alternative_tile;
}

Variant RAHTileTools::_cell_variant(const TileMapCell &p_cell) {
	if (p_cell.source_id == TileSet::INVALID_SOURCE) {
		return Variant();
	}
	Dictionary result;
	result["source"] = int(p_cell.source_id);
	result["atlas_coords"] = vector_array(p_cell.get_atlas_coords());
	result["alternative"] = int(p_cell.alternative_tile);
	return result;
}

Array RAHTileTools::_tile_array(const Vector<Vector2i> &p_coords, int p_budget, int &r_count, bool &r_truncated) {
	Array result;
	r_count = p_coords.size();
	r_truncated = p_coords.size() > p_budget;
	for (int i = 0; i < p_coords.size() && i < p_budget; i++) {
		result.push_back(vector_array(p_coords[i]));
	}
	return result;
}

// --- Targets -----------------------------------------------------------------------------

// M6C-D27: a TileSet is a .tres/.res file or a scene's built-in sub-resource, as resource_set_property addresses
// one. A write opens the scene and makes it current; a read finds the live TileSet of an open scene (its tab need not
// be the active one) or loads the file. Imported files and TileSets built into another scene are read-only.
Dictionary RAHTileTools::_tile_set_target(const Dictionary &p_args, TileSetTarget &r_target, bool p_edit) {
	if (!EditorNode::get_singleton()) {
		return Read::error("not_ready", "tile editing requires the editor");
	}
	Dictionary failure = Read::existing_path(p_args["path"], r_target.path);
	if (!failure.is_empty()) {
		return failure;
	}
	if (p_edit) {
		failure = _check_idle();
		if (!failure.is_empty()) {
			return failure;
		}
	}
	const String extension = r_target.path.get_extension();
	r_target.sub = p_args.get("sub_resource", "");
	r_target.scene = extension == "tscn" || extension == "scn";
	if (r_target.scene) {
		if (r_target.sub.is_empty()) {
			return _refused("bad_argument", "sub_resource", "a scene needs sub_resource, the id of its built-in TileSet");
		}
	} else if (extension != "tres" && extension != "res") {
		return _refused("unsupported", "path", "path must be a .tres/.res TileSet or a scene with sub_resource");
	} else if (!r_target.sub.is_empty()) {
		return _refused("bad_argument", "sub_resource", "sub_resource is for a scene's built-in TileSet");
	}
	if (p_edit && (FileAccess::exists(r_target.path + ".import") || ResourceLoader::is_imported(r_target.path))) {
		return _refused("not_editable", "read_only", "imported files cannot be edited: " + r_target.path);
	}
	if (r_target.scene) {
		if (p_edit) {
			Node *root = nullptr;
			failure = RAHNodeTools::_open(p_args["path"], r_target.path, r_target.index, root);
			if (!failure.is_empty()) {
				return failure;
			}
		} else {
			r_target.index = EditorNode::get_editor_data().get_edited_scene_from_path(r_target.path);
		}
	}
	String path;
	Ref<Resource> base;
	Ref<Resource> resource;
	failure = RAHWriteTools::_resource(p_args["path"], r_target.sub, path, base, resource);
	if (!failure.is_empty()) {
		return failure;
	}
	r_target.address = r_target.sub.is_empty() ? r_target.path : r_target.path + "::" + r_target.sub;
	r_target.base = base;
	r_target.tile_set = resource;
	if (r_target.tile_set.is_null()) {
		return _refused("bad_argument", "not_tile_set", "the resource is not a TileSet: " + Read::safe_text(r_target.address));
	}
	r_target.read_only = _read_only_in_scene(r_target.tile_set, r_target.scene ? r_target.path : String());
	if (r_target.scene && r_target.index >= 0) {
		r_target.history = EditorNode::get_editor_data().get_scene_history_id(r_target.index);
	} else {
		r_target.history = EditorUndoRedoManager::GLOBAL_HISTORY;
	}
	if (p_edit && r_target.read_only) {
		return _refused("not_editable", "read_only", "the TileSet is read-only (imported, or built into another scene)");
	}
	return Dictionary();
}

// M6C-D28: the TileSet editor is aimed at the TileSet and its atlas source editor at the source with the editor's own
// list click, and the action must land where the file or scene saves: an atlas source with no path yet (new in an
// unsaved file) would record in the open scene's history (EditorUndoRedoManager::get_history_id_for_object).
Dictionary RAHTileTools::_atlas_target(const Dictionary &p_args, AtlasTarget &r_target) {
	Dictionary failure = _tile_set_target(p_args, r_target.tile_set, true);
	if (!failure.is_empty()) {
		return failure;
	}
	int64_t source = 0;
	failure = _integer(p_args["source"], "source", 0, ID_MAX, source);
	if (!failure.is_empty()) {
		return failure;
	}
	r_target.source_id = int(source);
	const Ref<TileSet> tile_set = r_target.tile_set.tile_set;
	if (!tile_set->has_source(r_target.source_id)) {
		return _refused("not_found", "source", "the TileSet has no source " + itos(r_target.source_id));
	}
	r_target.source = tile_set->get_source(r_target.source_id);
	if (r_target.source.is_null()) {
		return _refused("unsupported", "not_atlas_source", "source " + itos(r_target.source_id) + " is not an atlas source");
	}
	EditorNode::get_singleton()->push_item(tile_set.ptr());
	TileSetEditor *editor = TileSetEditor::get_singleton();
	if (!editor || editor->get_edited_tile_set() != tile_set || !editor->get_atlas_source_editor()) {
		return Read::error("not_ready", "the TileSet editor did not take the TileSet");
	}
	editor->edit_source(r_target.source_id);
	r_target.editor = editor->get_atlas_source_editor();
	if (r_target.editor->get_edited_atlas_source() != r_target.source.ptr() || r_target.editor->get_edited_source_id() != r_target.source_id) {
		return Read::error("not_ready", "the TileSet editor did not take the source");
	}
	const int history = EditorUndoRedoManager::get_singleton()->get_history_id_for_object(r_target.source.ptr());
	if (history != r_target.tile_set.history) {
		return _refused("not_editable", "unsaved_source", "the atlas source is new and not saved yet, so the editor would record the edit in another undo history; save the TileSet first");
	}
	if (!r_target.tile_set.scene && bool(p_args.get("save", true)) &&
			r_target.source->get_path().get_slice("::", 0) == r_target.tile_set.path) {
		r_target.tile_set.checkpoint.begin(r_target.source);
	}
	return Dictionary();
}

Dictionary RAHTileTools::_atlas_save(Dictionary p_result, TileSetTarget &p_target, bool p_save) {
	if (p_target.scene) {
		return RAHNodeTools::_save(p_result, p_target.path, p_target.index, p_save);
	}
	const Dictionary failure = p_target.checkpoint.persist(p_target.base, p_target.path, p_save);
	return failure.is_empty() ? p_result : failure;
}

// M6C-D29: the layer must be a TileMapLayer the Scene dock lists (layers in editable instances are allowed, as in the
// editor). The deprecated TileMap and its internal layers are not supported; a disabled or hidden layer, or one without
// a TileSet, has no painting panel.
Dictionary RAHTileTools::_layer_target(const Dictionary &p_args, LayerTarget &r_target, bool p_edit) {
	if (!EditorNode::get_singleton() || !SceneTreeDock::get_singleton()) {
		return Read::error("not_ready", "tile painting requires the editor");
	}
	Dictionary failure;
	if (p_edit) {
		failure = _check_idle();
		if (!failure.is_empty()) {
			return failure;
		}
		failure = RAHNodeTools::_open(p_args["scene"], r_target.path, r_target.index, r_target.root);
	} else {
		failure = Read::path(p_args["scene"], r_target.path);
		if (failure.is_empty()) {
			EditorData &data = EditorNode::get_editor_data();
			r_target.index = data.get_edited_scene_from_path(r_target.path);
			if (r_target.index < 0) {
				return Read::error("not_open", "scene must be open: " + r_target.path);
			}
			r_target.root = data.get_edited_scene_root(r_target.index);
		}
	}
	if (!failure.is_empty()) {
		return failure;
	}
	Node *node = nullptr;
	failure = RAHNodeTools::_address(r_target.root, p_args["node"], node);
	if (!failure.is_empty()) {
		return failure;
	}
	if (node->is_class("TileMap") || (node->get_parent() && node->get_parent()->is_class("TileMap"))) {
		return _refused("unsupported", "deprecated_tile_map", "the deprecated TileMap node is not supported; use TileMapLayer nodes");
	}
	r_target.layer = Object::cast_to<TileMapLayer>(node);
	if (!r_target.layer) {
		return _refused("bad_argument", "not_tile_map_layer", "node must be a TileMapLayer: " + Read::safe_text(String(p_args["node"])));
	}
	if (p_edit) {
		failure = RAHNodeTools::_visible(r_target.root, node, false);
		if (!failure.is_empty()) {
			return failure;
		}
	}
	r_target.node = String(r_target.root->get_path_to(node));
	r_target.tile_set = r_target.layer->get_tile_set();
	r_target.history = EditorNode::get_editor_data().get_scene_history_id(r_target.index);
	if (p_edit) {
		if (!r_target.layer->is_enabled()) {
			return _refused("not_editable", "layer_disabled", "the layer is disabled; the editor shows no painting panel for it");
		}
		if (!_visible_in_scene(r_target.layer)) {
			return _refused("not_editable", "layer_hidden", "the layer is hidden; the editor shows no painting panel for it");
		}
		if (r_target.tile_set.is_null()) {
			return _refused("not_editable", "no_tile_set", "the layer has no TileSet; assign one in the Inspector first");
		}
	}
	return Dictionary();
}

// What selecting the layer in the Scene dock does: it becomes the only selected node and the edited object, which the
// TileMapLayer panel takes. The panel must hold exactly this layer, as one layer (not a multi-node edit).
Dictionary RAHTileTools::_brush_panel(const LayerTarget &p_target, TileMapLayerEditor *&r_panel) {
	select_node(p_target.layer);
	EditorNode::get_singleton()->push_item(p_target.layer);
	TileMapEditorPlugin *plugin = TileMapEditorPlugin::get_singleton();
	r_panel = plugin ? plugin->get_tile_map_layer_editor() : nullptr;
	if (!r_panel || r_panel->get_edited_layer() != p_target.layer || r_panel->is_multi_node_editing()) {
		return Read::error("not_ready", "the TileMapLayer editor did not take the layer");
	}
	return Dictionary();
}

// --- Reads -------------------------------------------------------------------------------

Dictionary RAHTileTools::_describe_tile_set(const Ref<TileSet> &p_tile_set, int p_source, int p_limit, int p_offset) const {
	Ref<TileSet> tile_set = p_tile_set;
	Dictionary result;
	result["tile_size"] = vector_array(tile_set->get_tile_size());
	result["tile_shape"] = shape_name(tile_set->get_tile_shape());
	result["tile_layout"] = layout_name(tile_set->get_tile_layout());
	result["tile_offset_axis"] = tile_set->get_tile_offset_axis() == TileSet::TILE_OFFSET_AXIS_VERTICAL ? "vertical" : "horizontal";

	Array sources;
	for (int i = 0; i < tile_set->get_source_count(); i++) {
		const int id = tile_set->get_source_id(i);
		const Ref<TileSetSource> source = tile_set->get_source(id);
		Dictionary item;
		item["id"] = id;
		item["name"] = Read::safe_text(source->get_name());
		const Ref<TileSetAtlasSource> atlas = source;
		const Ref<TileSetScenesCollectionSource> scenes = source;
		if (atlas.is_valid()) {
			item["type"] = "atlas";
			item["texture"] = texture_path(atlas->get_texture());
			item["margins"] = vector_array(atlas->get_margins());
			item["separation"] = vector_array(atlas->get_separation());
			item["texture_region_size"] = vector_array(atlas->get_texture_region_size());
			item["use_texture_padding"] = atlas->get_use_texture_padding();
			item["grid_size"] = vector_array(atlas->get_atlas_grid_size());
			item["tile_count"] = atlas->get_tiles_count();
			item["tiles_outside_texture"] = atlas->get_tiles_outside_texture().size();
		} else if (scenes.is_valid()) {
			item["type"] = "scenes";
			item["tile_count"] = scenes->get_scene_tiles_count();
		} else {
			item["type"] = "unknown";
		}
		sources.push_back(item);
	}
	result["sources"] = sources;

	Array patterns;
	for (int i = 0; i < tile_set->get_patterns_count(); i++) {
		const Ref<TileMapPattern> pattern = tile_set->get_pattern(i);
		Dictionary item;
		item["index"] = i;
		item["size"] = vector_array(pattern->get_size());
		item["cells"] = pattern->get_used_cells().size();
		patterns.push_back(item);
	}
	result["patterns"] = patterns;

	Array terrain_sets;
	for (int i = 0; i < tile_set->get_terrain_sets_count(); i++) {
		Dictionary item;
		item["index"] = i;
		item["mode"] = terrain_mode_name(tile_set->get_terrain_set_mode(i));
		Array terrains;
		for (int j = 0; j < tile_set->get_terrains_count(i); j++) {
			Dictionary terrain;
			terrain["index"] = j;
			terrain["name"] = Read::safe_text(tile_set->get_terrain_name(i, j));
			terrain["color"] = tile_set->get_terrain_color(i, j).to_html();
			terrains.push_back(terrain);
		}
		item["terrains"] = terrains;
		terrain_sets.push_back(item);
	}
	result["terrain_sets"] = terrain_sets;

	if (p_source >= 0) {
		const Ref<TileSetSource> source = tile_set->get_source(p_source);
		result["source"] = p_source;
		Array tiles;
		const Ref<TileSetAtlasSource> atlas = source;
		const Ref<TileSetScenesCollectionSource> scenes = source;
		if (atlas.is_valid()) {
			for (const Vector2i &coords : atlas_tiles(atlas)) {
				Dictionary item;
				item["atlas_coords"] = vector_array(coords);
				item["size_in_atlas"] = vector_array(atlas->get_tile_size_in_atlas(coords));
				Array alternatives;
				for (int j = 0; j < atlas->get_alternative_tiles_count(coords); j++) {
					alternatives.push_back(atlas->get_alternative_tile_id(coords, j));
				}
				item["alternatives"] = alternatives;
				item["animation_frames"] = atlas->get_tile_animation_frames_count(coords);
				const TileData *data = atlas->get_tile_data(coords, 0);
				if (data) {
					item["terrain_set"] = data->get_terrain_set();
					item["terrain"] = data->get_terrain();
					item["probability"] = data->get_probability();
				}
				tiles.push_back(item);
			}
		} else if (scenes.is_valid()) {
			for (int i = 0; i < scenes->get_scene_tiles_count(); i++) {
				const int id = scenes->get_scene_tile_id(i);
				Dictionary item;
				item["id"] = id;
				const Ref<PackedScene> scene = scenes->get_scene_tile_scene(id);
				item["scene"] = scene.is_valid() ? Read::resource_path(scene->get_path()) : Variant();
				tiles.push_back(item);
			}
		}
		Dictionary page = Read::page(tiles, "tiles", p_limit, p_offset);
		result.merge(page);
	}
	return result;
}

Dictionary RAHTileTools::_info(const Dictionary &p_args) {
	TileSetTarget target;
	Dictionary failure = _tile_set_target(p_args, target, false);
	if (!failure.is_empty()) {
		return failure;
	}
	int limit = DEFAULT_PAGE_TILES;
	int offset = 0;
	if (!Read::integer(p_args, "limit", DEFAULT_PAGE_TILES, 1, MAX_PAGE_TILES, limit) || !Read::integer(p_args, "offset", 0, 0, INT32_MAX, offset)) {
		return _refused("bad_argument", "page", "limit must be from 1 to 1000 and offset a whole number from 0");
	}
	int source = -1;
	if (p_args.has("source")) {
		int64_t value = 0;
		failure = _integer(p_args["source"], "source", 0, ID_MAX, value);
		if (!failure.is_empty()) {
			return failure;
		}
		source = int(value);
		if (!target.tile_set->has_source(source)) {
			return _refused("not_found", "source", "the TileSet has no source " + itos(source));
		}
	}
	Dictionary result = _describe_tile_set(target.tile_set, source, limit, offset);
	result["path"] = target.path;
	result["sub_resource"] = target.sub;
	result["in_scene"] = target.scene;
	result["open"] = target.scene && target.index >= 0;
	result["read_only"] = target.read_only;
	result["history"] = _history_name(target.history);
	return result;
}

Dictionary RAHTileTools::_cells(const Dictionary &p_args) {
	LayerTarget target;
	Dictionary failure = _layer_target(p_args, target, false);
	if (!failure.is_empty()) {
		return failure;
	}
	int limit = DEFAULT_PAGE_CELLS;
	int offset = 0;
	if (!Read::integer(p_args, "limit", DEFAULT_PAGE_CELLS, 1, MAX_PAGE_CELLS, limit) || !Read::integer(p_args, "offset", 0, 0, INT32_MAX, offset)) {
		return _refused("bad_argument", "page", "limit must be from 1 to 5000 and offset a whole number from 0");
	}
	bool filtered = false;
	Rect2i rect;
	if (p_args.has("rect")) {
		const Variant value = p_args["rect"];
		if (value.get_type() != Variant::ARRAY || Array(value).size() != 4) {
			return _refused("bad_argument", "rect", "rect must be [x, y, width, height]");
		}
		const Array parts = value;
		int64_t numbers[4] = { 0, 0, 0, 0 };
		for (int i = 0; i < 4; i++) {
			failure = _integer(parts[i], vformat("rect[%d]", i), i < 2 ? CELL_MIN : 1, i < 2 ? CELL_MAX : 65536, numbers[i], i < 2 ? "cell_out_of_range" : "range");
			if (!failure.is_empty()) {
				return failure;
			}
		}
		rect = Rect2i(int(numbers[0]), int(numbers[1]), int(numbers[2]), int(numbers[3]));
		filtered = true;
	}
	Vector<Vector2i> used;
	for (const Variant &cell : target.layer->get_used_cells()) {
		const Vector2i coords = cell;
		if (!filtered || rect.has_point(coords)) {
			used.push_back(coords);
		}
	}
	used.sort_custom<CellOrder>();
	Array cells;
	for (int i = offset; i < used.size() && i < int64_t(offset) + limit; i++) {
		const TileMapCell cell = target.layer->get_cell(used[i]);
		Dictionary item;
		item["cell"] = vector_array(used[i]);
		item["source"] = int(cell.source_id);
		item["atlas_coords"] = vector_array(cell.get_atlas_coords());
		item["alternative"] = int(cell.alternative_tile);
		cells.push_back(item);
	}
	Dictionary result;
	result["scene"] = target.path;
	result["node"] = target.node;
	Dictionary tile_set;
	if (target.tile_set.is_valid()) {
		const String path = target.tile_set->get_path();
		tile_set["path"] = Read::resource_path(path.get_slice("::", 0));
		tile_set["sub_resource"] = path.contains("::") ? path.get_slice("::", 1) : String();
		// Judged against the scene the call names, not the active tab: a TileSet built into an instanced scene is another
		// scene's, and read-only here.
		tile_set["in_scene"] = _built_in_to(target.tile_set, target.path);
		tile_set["read_only"] = _read_only_in_scene(target.tile_set, target.path);
		result["tile_set"] = tile_set;
	} else {
		result["tile_set"] = Variant();
	}
	const Rect2i used_rect = target.layer->get_used_rect();
	result["used_rect"] = used_rect.has_area() ? Variant(rect_array(used_rect)) : Variant();
	result["enabled"] = target.layer->is_enabled();
	result["visible"] = _visible_in_scene(target.layer);
	result["total"] = used.size();
	result["cells"] = cells;
	result["truncated"] = int64_t(offset) + limit < used.size();
	return result;
}

// --- Atlas writes -------------------------------------------------------------------------

Dictionary RAHTileTools::_atlas_add(const Dictionary &p_args) {
	TileSetTarget target;
	Dictionary failure = _tile_set_target(p_args, target, true);
	if (!failure.is_empty()) {
		return failure;
	}
	String texture_path_text;
	failure = Read::existing_path(p_args["texture"], texture_path_text);
	if (failure.is_empty()) {
		failure = Read::check_dependencies(texture_path_text);
	}
	if (!failure.is_empty()) {
		return failure;
	}
	failure = RAHLive::texture_blocked(texture_path_text);
	if (!failure.is_empty()) {
		return failure;
	}
	const Ref<Texture2D> texture = ResourceLoader::load(texture_path_text);
	if (texture.is_null()) {
		return _refused("bad_argument", "not_a_texture", "texture must be a Texture2D resource: " + texture_path_text);
	}
	if (texture->get_width() < 1 || texture->get_height() < 1) {
		return _refused("bad_argument", "empty_texture", "the texture has no size: " + texture_path_text);
	}
	const Ref<TileSet> tile_set = target.tile_set;
	EditorNode::get_singleton()->push_item(tile_set.ptr());
	TileSetEditor *editor = TileSetEditor::get_singleton();
	if (!editor || editor->get_edited_tile_set() != tile_set) {
		return Read::error("not_ready", "the TileSet editor did not take the TileSet");
	}
	if (EditorUndoRedoManager::get_singleton()->get_history_id_for_object(tile_set.ptr()) != target.history) {
		return _refused("not_editable", "unsaved_source", "the TileSet is not stored where its undo history is; save it first");
	}

	// Adding a source edits the TileSet itself. Other atlas commands edit an existing source.
	if (!target.scene && bool(p_args.get("save", true))) {
		target.checkpoint.begin(tile_set);
	}
	// The dialog that follows Add Atlas Source (create tiles in the non-transparent regions?) is answered No: a
	// separate call creates tiles.
	const HistoryMark mark(target.history);
	int source_id = TileSet::INVALID_SOURCE;
	const Ref<TileSetAtlasSource> source = editor->add_atlas_source(texture, source_id);
	if (!mark.changed() || source.is_null()) {
		return Read::error("conflict", "the editor recorded no action");
	}
	const String action = mark.last_action();
	editor->edit_source(source_id);
	Dictionary result;
	result["path"] = target.path;
	result["sub_resource"] = target.sub;
	result["source"] = source_id;
	result["texture"] = texture_path_text;
	result["grid_size"] = vector_array(source->get_atlas_grid_size());
	result["texture_region_size"] = vector_array(source->get_texture_region_size());
	result["action"] = action;
	result["history"] = _history_name(target.history);
	return _atlas_save(result, target, p_args.get("save", true));
}

Dictionary RAHTileTools::_atlas_set_property(const Dictionary &p_args) {
	String property;
	Variant value;
	Dictionary failure = _atlas_property(p_args["property"], p_args["value"], property, value);
	if (!failure.is_empty()) {
		return failure;
	}
	AtlasTarget target;
	failure = _atlas_target(p_args, target);
	if (!failure.is_empty()) {
		return failure;
	}
	const Variant current = property == "name" ? Variant(target.source->get_name()) : target.source->get(property);
	if (current == value) {
		Dictionary details;
		details["argument"] = "value";
		return _refused("bad_argument", "no_change", "the property has this value already", details);
	}
	// M6C-D35: an edit that would leave tiles outside the texture cannot be saved: the file loads without them (the
	// engine drops a tile that does not fit, with an error). The edit can be made unsaved (save false) and the tiles
	// removed (tileset_tiles_auto, remove_outside) before saving; a saved edit is refused before anything changes.
	const bool save = p_args.get("save", true);
	if (save && (property == "margins" || property == "separation" || property == "texture_region_size")) {
		const Ref<TileSetAtlasSource> source = target.source;
		const Vector2i margins = property == "margins" ? Vector2i(value) : source->get_margins();
		const Vector2i separation = property == "separation" ? Vector2i(value) : source->get_separation();
		const Vector2i region = property == "texture_region_size" ? Vector2i(value) : source->get_texture_region_size();
		const int stranded = source->get_tiles_to_be_removed_on_change(source->get_texture(), margins, separation, region).size();
		if (stranded > 0) {
			Dictionary details;
			details["argument"] = "value";
			details["tiles_outside_texture"] = stranded;
			return _refused("conflict", "tiles_outside_texture", vformat("the value would leave %d tile(s) outside the texture, and a saved TileSet cannot reload them; use save false, then tileset_tiles_auto with remove_outside, then save", stranded), details);
		}
	}
	// M6C-D30: the edit is one undo step recorded where every other atlas command records: in the history of the file or
	// scene the TileSet is stored in. (The editor's own inspector edits a proxy object, which always records in the
	// global history, even for a built-in TileSet, so a scene's unsaved edit left its own history unchanged; the
	// proxy's undo also acts on whichever source it shows then, known issue E39.)
	const HistoryMark mark(target.tile_set.history);
	if (target.editor->set_atlas_property(property, value) != OK || !mark.changed()) {
		return Read::error("conflict", "the editor recorded no action");
	}
	Dictionary result;
	result["path"] = target.tile_set.path;
	result["sub_resource"] = target.tile_set.sub;
	result["source"] = target.source_id;
	result["property"] = property;
	result["value"] = Read::encode(property == "name" ? Variant(target.source->get_name()) : target.source->get(property));
	result["grid_size"] = vector_array(target.source->get_atlas_grid_size());
	result["tiles_outside_texture"] = target.source->get_tiles_outside_texture().size();
	result["action"] = mark.last_action();
	result["history"] = _history_name(target.tile_set.history);
	return _atlas_save(result, target.tile_set, save);
}

Dictionary RAHTileTools::_tiles_auto(const Dictionary &p_args) {
	int mode = 0;
	Dictionary failure = _auto_mode(p_args["mode"], mode);
	if (!failure.is_empty()) {
		return failure;
	}
	AtlasTarget target;
	failure = _atlas_target(p_args, target);
	if (!failure.is_empty()) {
		return failure;
	}
	const Ref<TileSetAtlasSource> source = target.source;
	if (mode != 2) {
		const Ref<Texture2D> texture = source->get_texture();
		if (texture.is_null()) {
			return _refused("bad_argument", "no_texture", "the atlas has no texture to scan");
		}
		const Vector2i grid = source->get_atlas_grid_size();
		if (double(grid.x) * double(grid.y) > MAX_AUTO_GRID_CELLS) {
			Dictionary details;
			details["grid_size"] = vector_array(grid);
			details["limit"] = MAX_AUTO_GRID_CELLS;
			return _refused("bad_argument", "too_many_tiles", "the atlas grid has more than 65536 cells; raise the region size first", details);
		}
		if (double(texture->get_width()) * double(texture->get_height()) > MAX_AUTO_PIXELS) {
			return _refused("bad_argument", "texture_too_large", "the texture has more than 16777216 pixels to scan");
		}
	} else if (!source->has_tiles_outside_texture()) {
		return _refused("conflict", "no_tiles_outside", "the atlas has no tiles outside its texture (the editor's menu item is disabled)");
	}

	const Vector<Vector2i> before = atlas_tiles(source);
	const HistoryMark mark(target.tile_set.history);
	if (mode == 0) {
		target.editor->auto_create_tiles();
	} else if (mode == 1) {
		target.editor->auto_remove_tiles();
	} else {
		target.editor->cleanup_outside_tiles();
	}
	if (!mark.changed()) {
		return _refused("conflict", mode == 0 ? "nothing_created" : "nothing_removed", "the editor recorded no action: there was nothing to " + String(mode == 0 ? "create" : "remove"));
	}
	const Vector<Vector2i> after = atlas_tiles(source);
	HashSet<Vector2i> before_set;
	HashSet<Vector2i> after_set;
	for (const Vector2i &coords : before) {
		before_set.insert(coords);
	}
	for (const Vector2i &coords : after) {
		after_set.insert(coords);
	}
	Vector<Vector2i> created;
	Vector<Vector2i> removed;
	for (const Vector2i &coords : after) {
		if (!before_set.has(coords)) {
			created.push_back(coords);
		}
	}
	for (const Vector2i &coords : before) {
		if (!after_set.has(coords)) {
			removed.push_back(coords);
		}
	}
	Dictionary result;
	result["path"] = target.tile_set.path;
	result["sub_resource"] = target.tile_set.sub;
	result["source"] = target.source_id;
	result["mode"] = p_args["mode"];
	int count = 0;
	bool truncated = false;
	if (mode == 0) {
		result["created"] = _tile_array(created, MAX_LISTED_CELLS, count, truncated);
		result["created_count"] = count;
	} else {
		result["removed"] = _tile_array(removed, MAX_LISTED_CELLS, count, truncated);
		result["removed_count"] = count;
	}
	result["truncated"] = truncated;
	result["action"] = mark.last_action();
	result["history"] = _history_name(target.tile_set.history);
	return _atlas_save(result, target.tile_set, p_args.get("save", true));
}

Dictionary RAHTileTools::_tiles_create(const Dictionary &p_args) {
	AtlasTarget target;
	Dictionary failure = _atlas_target(p_args, target);
	if (!failure.is_empty()) {
		return failure;
	}
	const Ref<TileSetAtlasSource> source = target.source;
	Vector<Vector2i> coords;
	Vector2i size;
	failure = _created_tiles(p_args["tiles"], source->get_atlas_grid_size(), coords, size);
	if (!failure.is_empty()) {
		return failure;
	}
	for (int i = 0; i < coords.size(); i++) {
		// A tile that overlaps one that exists is refused, where the editor's drag silently skips occupied cells.
		if (!source->has_room_for_tile(coords[i], size, 1, Vector2i(), 1)) {
			Dictionary details;
			details["argument"] = vformat("tiles[%d]", i);
			return _refused("conflict", "occupied", "a tile exists there already, or the new tile would overlap one", details);
		}
	}
	const HistoryMark mark(target.tile_set.history);
	const bool big = size != Vector2i(1, 1);
	const bool done = big ? target.editor->create_big_tile(coords[0], size) : target.editor->create_tiles(coords);
	if (!done || !mark.changed()) {
		return Read::error("conflict", "the editor recorded no action");
	}
	Dictionary result;
	result["path"] = target.tile_set.path;
	result["sub_resource"] = target.tile_set.sub;
	result["source"] = target.source_id;
	Vector<Vector2i> made;
	for (const Vector2i &item : coords) {
		if (source->has_tile(item)) {
			made.push_back(item);
		}
	}
	int count = 0;
	bool truncated = false;
	result["created"] = _tile_array(made, MAX_LISTED_CELLS, count, truncated);
	result["created_count"] = count;
	result["truncated"] = truncated;
	result["size"] = vector_array(size);
	result["action"] = mark.last_action();
	result["history"] = _history_name(target.tile_set.history);
	return _atlas_save(result, target.tile_set, p_args.get("save", true));
}

Dictionary RAHTileTools::_tiles_remove(const Dictionary &p_args) {
	AtlasTarget target;
	Dictionary failure = _atlas_target(p_args, target);
	if (!failure.is_empty()) {
		return failure;
	}
	const Ref<TileSetAtlasSource> source = target.source;
	Vector<TileSetAtlasSourceEditor::TileSelection> tiles;
	failure = _removed_tiles(p_args["tiles"], tiles);
	if (!failure.is_empty()) {
		return failure;
	}
	for (int i = 0; i < tiles.size(); i++) {
		if (!source->has_tile(tiles[i].tile) || !source->has_alternative_tile(tiles[i].tile, tiles[i].alternative)) {
			Dictionary details;
			details["argument"] = vformat("tiles[%d]", i);
			return _refused("not_found", "tile", vformat("tiles[%d] does not exist", i), details);
		}
	}
	const HashSet<Vector3i> before = atlas_alternatives(source);
	const HistoryMark mark(target.tile_set.history);
	target.editor->delete_tiles(tiles);
	if (!mark.changed()) {
		return Read::error("conflict", "the editor recorded no action");
	}
	const HashSet<Vector3i> after = atlas_alternatives(source);
	Vector<Vector3i> gone;
	for (const Vector3i &item : before) {
		if (!after.has(item)) {
			gone.push_back(item);
		}
	}
	struct GoneOrder {
		bool operator()(const Vector3i &p_a, const Vector3i &p_b) const { return p_a.y != p_b.y ? p_a.y < p_b.y : p_a.x != p_b.x ? p_a.x < p_b.x : p_a.z < p_b.z; }
	};
	gone.sort_custom<GoneOrder>();
	Array removed;
	for (int i = 0; i < gone.size() && i < MAX_LISTED_CELLS; i++) {
		Dictionary item;
		item["atlas_coords"] = Array{ gone[i].x, gone[i].y };
		item["alternative"] = gone[i].z;
		removed.push_back(item);
	}
	Dictionary result;
	result["path"] = target.tile_set.path;
	result["sub_resource"] = target.tile_set.sub;
	result["source"] = target.source_id;
	result["removed"] = removed;
	result["removed_count"] = gone.size();
	result["truncated"] = gone.size() > MAX_LISTED_CELLS;
	result["action"] = mark.last_action();
	result["history"] = _history_name(target.tile_set.history);
	return _atlas_save(result, target.tile_set, p_args.get("save", true));
}

Dictionary RAHTileTools::_alternative_create(const Dictionary &p_args) {
	AtlasTarget target;
	Dictionary failure = _atlas_target(p_args, target);
	if (!failure.is_empty()) {
		return failure;
	}
	Vector2i coords;
	failure = _pair(p_args["atlas_coords"], "atlas_coords", 0, int64_t(ID_MAX), coords);
	if (!failure.is_empty()) {
		return failure;
	}
	if (!target.source->has_tile(coords)) {
		return _refused("not_found", "tile", "the source has no tile at " + String(Variant(coords)));
	}
	const HistoryMark mark(target.tile_set.history);
	const int alternative = target.editor->create_alternative_tile(coords);
	if (!mark.changed() || !target.source->has_alternative_tile(coords, alternative)) {
		return Read::error("conflict", "the editor recorded no action");
	}
	Dictionary result;
	result["path"] = target.tile_set.path;
	result["sub_resource"] = target.tile_set.sub;
	result["source"] = target.source_id;
	result["atlas_coords"] = vector_array(coords);
	result["alternative"] = alternative;
	result["action"] = mark.last_action();
	result["history"] = _history_name(target.tile_set.history);
	return _atlas_save(result, target.tile_set, p_args.get("save", true));
}

// --- Brushes -----------------------------------------------------------------------------

Dictionary RAHTileTools::_brush_result(const LayerTarget &p_target, const Dictionary &p_args, BrushTool p_tool, const Stroke &p_stroke) {
	Vector<Vector2i> changed;
	for (const KeyValue<Vector2i, TileMapCell> &entry : p_stroke.previous) {
		if (!_same_cell(entry.value, p_target.layer->get_cell(entry.key))) {
			changed.push_back(entry.key);
		}
	}
	changed.sort_custom<CellOrder>();
	Array cells;
	bool has_rect = false;
	Rect2i rect;
	for (int i = 0; i < changed.size(); i++) {
		if (!has_rect) {
			rect = Rect2i(changed[i], Vector2i(1, 1));
			has_rect = true;
		} else {
			rect.expand_to(changed[i]);
			rect.expand_to(changed[i] + Vector2i(1, 1));
		}
		if (i < MAX_LISTED_CELLS) {
			Dictionary item;
			item["cell"] = vector_array(changed[i]);
			item["before"] = _cell_variant(p_stroke.previous[changed[i]]);
			item["after"] = _cell_variant(p_target.layer->get_cell(changed[i]));
			cells.push_back(item);
		}
	}
	Dictionary result;
	result["scene"] = p_target.path;
	result["node"] = p_target.node;
	result["tool"] = p_args["tool"];
	result["action"] = p_stroke.action;
	result["touched"] = p_stroke.previous.size();
	result["changed"] = changed.size();
	result["rect"] = has_rect ? Variant(rect_array(rect)) : Variant();
	result["cells"] = cells;
	result["truncated"] = changed.size() > MAX_LISTED_CELLS;
	const Rect2i used_rect = p_target.layer->get_used_rect();
	result["used_rect"] = used_rect.has_area() ? Variant(rect_array(used_rect)) : Variant();
	result["history"] = "scene";
	return result;
}

// M6C-D31: a stroke is the editor's own: a hover over the first cell, a press, the motions of a paint stroke and a
// release over the last cell, on the panel the layer is shown in. The brush is set as the palette, the Patterns tab, the
// transform buttons and the toolbar set it, and the sizes are checked before any of it is recorded.
Dictionary RAHTileTools::_paint(const Dictionary &p_args) {
	BrushTool tool;
	Dictionary failure = _tool(p_args["tool"], tool);
	if (!failure.is_empty()) {
		return failure;
	}
	Vector<Vector2i> points;
	failure = _points(p_args["points"], p_args["tool"], points);
	if (!failure.is_empty()) {
		return failure;
	}
	bool erase = false;
	bool has_tiles = false;
	bool has_pattern = false;
	failure = _brush_selection(p_args, erase, has_tiles, has_pattern);
	if (!failure.is_empty()) {
		return failure;
	}
	Vector<TileMapCell> cells;
	if (has_tiles) {
		failure = _tile_references(p_args["tiles"], cells);
		if (!failure.is_empty()) {
			return failure;
		}
	}
	int64_t pattern_index = 0;
	if (has_pattern) {
		failure = _integer(p_args["pattern"], "pattern", 0, ID_MAX, pattern_index);
		if (!failure.is_empty()) {
			return failure;
		}
	}
	Vector<TransformType> transforms;
	if (p_args.has("transform")) {
		failure = _transforms(p_args["transform"], transforms);
		if (!failure.is_empty()) {
			return failure;
		}
	}
	bool random = false;
	double scattering = 0;
	bool seeded = false;
	uint64_t seed = 0;
	failure = _random(p_args, erase, random, scattering, seeded, seed);
	if (!failure.is_empty()) {
		return failure;
	}
	bool contiguous = true;
	failure = _contiguous(p_args, contiguous);
	if (!failure.is_empty()) {
		return failure;
	}
	if (p_args.has("contiguous") && tool != TileMapLayerSubEditorPlugin::BRUSH_BUCKET) {
		return _refused("bad_argument", "contiguous", "contiguous is for the bucket tool");
	}

	LayerTarget target;
	failure = _layer_target(p_args, target, true);
	if (!failure.is_empty()) {
		return failure;
	}
	const Ref<TileSet> tile_set = target.tile_set;
	// The brush must exist in the TileSet: the editor's palette lists only what is there.
	for (int i = 0; i < cells.size(); i++) {
		const TileMapCell cell = cells[i];
		if (!tile_set->has_source(cell.source_id)) {
			return _refused("not_found", "source", vformat("tiles[%d]: the TileSet has no source %d", i, int(cell.source_id)));
		}
		const Ref<TileSetSource> source = tile_set->get_source(cell.source_id);
		const Ref<TileSetAtlasSource> atlas = source;
		if (atlas.is_valid()) {
			if ((cell.alternative_tile & TRANSFORM_BITS) != 0) {
				return _refused("bad_argument", "transformed_alternative", vformat("tiles[%d]: an alternative tile id of an atlas source has no flip or transpose bits; use transform", i));
			}
			if (!atlas->has_tile(cell.get_atlas_coords()) || !atlas->has_alternative_tile(cell.get_atlas_coords(), cell.alternative_tile)) {
				return _refused("not_found", "tile", vformat("tiles[%d]: the atlas source has no such tile or alternative", i));
			}
		} else if (cell.get_atlas_coords() != Vector2i(0, 0) || !source->has_alternative_tile(Vector2i(), cell.alternative_tile)) {
			return _refused("not_found", "tile", vformat("tiles[%d]: a scene tile needs atlas_coords [0, 0] and an existing scene id as alternative", i));
		}
	}
	if (has_pattern) {
		if (pattern_index >= tile_set->get_patterns_count()) {
			return _refused("not_found", "pattern", "the TileSet has no pattern " + itos(pattern_index));
		}
		if (tile_set->get_pattern(int(pattern_index))->is_empty()) {
			return _refused("bad_argument", "empty_pattern", "pattern " + itos(pattern_index) + " has no cells");
		}
	}

	TileMapLayerEditor *panel = nullptr;
	failure = _brush_panel(target, panel);
	if (!failure.is_empty()) {
		return failure;
	}
	TileMapLayerEditorTilesPlugin *plugin = panel->get_tiles_plugin();
	if (!plugin) {
		return Read::error("not_ready", "the Tiles editor is not available");
	}
	plugin->edit(target.layer->get_instance_id());
	if (has_tiles) {
		plugin->select_brush_tiles(cells);
	} else if (has_pattern) {
		plugin->select_brush_pattern(int(pattern_index));
	}
	for (const TransformType step : transforms) {
		if (!plugin->can_transform_brush(step)) {
			return _refused("bad_argument", "transform_unavailable", "the editor disables this transform for the selected brush (scene tiles cannot be transformed, and a pattern on a non-square grid cannot be rotated)");
		}
		plugin->transform_brush(step);
	}
	plugin->set_brush_options(random, scattering, contiguous);
	const Ref<TileMapPattern> brush = plugin->get_brush_pattern();
	if (!erase && (brush.is_null() || brush->is_empty())) {
		return _refused("bad_argument", "empty_brush", "the selection gives an empty brush");
	}
	const bool square = tile_set->get_tile_shape() == TileSet::TILE_SHAPE_SQUARE;
	const double brush_cells = erase || random ? 1.0 : double(brush->get_used_cells().size());
	const double bound = tool == TileMapLayerSubEditorPlugin::BRUSH_BUCKET ? _bucket_cells(target.layer, points[0]) : _stroke_cells(tool, points, square, brush_cells);
	failure = _check_cells(bound, MAX_TILE_CELLS);
	if (!failure.is_empty()) {
		return failure;
	}

	// M6C-D36: the editor checks every batch of cells the stroke computes (the cells a solver writes beside the ones
	// asked for, the cells a stamped brush covers) against the int16 range and the cell limit before it applies one,
	// discards the staged writes when any batch is refused (leaving the live layer untouched), and records nothing.
	// A seed gives the stroke its own generator; the editor's global one is not touched.
	Stroke stroke;
	const HistoryMark mark(target.history);
	TileMapLayerSubEditorPlugin::BrushStrokeOptions options;
	options.max_cells = int64_t(MAX_TILE_CELLS);
	options.seeded = seeded;
	options.seed = seed;
	failure = _stroke_failure(plugin->brush_stroke(tool, points, erase, options, stroke.previous), MAX_TILE_CELLS, "Tiles");
	if (!failure.is_empty()) {
		return failure;
	}
	if (!mark.changed()) {
		return _refused("conflict", "nothing_painted", "the editor recorded no action: the stroke wrote no cell");
	}
	stroke.action = mark.last_action();
	return RAHNodeTools::_save(_brush_result(target, p_args, tool, stroke), target.path, target.index, p_args.get("save", true));
}

Dictionary RAHTileTools::_paint_terrain(const Dictionary &p_args) {
	BrushTool tool;
	Dictionary failure = _tool(p_args["tool"], tool);
	if (!failure.is_empty()) {
		return failure;
	}
	Vector<Vector2i> points;
	failure = _points(p_args["points"], p_args["tool"], points);
	if (!failure.is_empty()) {
		return failure;
	}
	int64_t terrain_set = 0;
	failure = _integer(p_args["terrain_set"], "terrain_set", 0, ID_MAX, terrain_set);
	if (!failure.is_empty()) {
		return failure;
	}
	bool erase = false;
	if (p_args.has("erase")) {
		if (p_args["erase"].get_type() != Variant::BOOL) {
			return _refused("bad_argument", "erase", "erase must be a boolean");
		}
		erase = p_args["erase"];
	}
	const String mode = p_args.get("mode", "connect");
	TileMapLayerEditorTerrainsPlugin::SelectedType type = TileMapLayerEditorTerrainsPlugin::SELECTED_TYPE_CONNECT;
	if (mode == "path") {
		type = TileMapLayerEditorTerrainsPlugin::SELECTED_TYPE_PATH;
	} else if (mode == "pattern") {
		type = TileMapLayerEditorTerrainsPlugin::SELECTED_TYPE_PATTERN;
	} else if (mode != "connect") {
		return _refused("bad_argument", "mode", "mode must be connect, path or pattern: " + Read::safe_text(mode));
	}
	int64_t terrain = 0;
	if (p_args.has("terrain")) {
		failure = _integer(p_args["terrain"], "terrain", 0, ID_MAX, terrain);
		if (!failure.is_empty()) {
			return failure;
		}
	} else if (!erase) {
		return _refused("bad_argument", "terrain", "terrain is required unless erase is true");
	}
	TileMapCell tile_cell;
	const bool has_tile = p_args.has("tile");
	if (has_tile) {
		failure = _tile_reference(p_args["tile"], "tile", tile_cell);
		if (!failure.is_empty()) {
			return failure;
		}
	}
	if (erase && (mode != "connect" || has_tile || p_args.has("seed"))) {
		return _refused("bad_argument", "erase_options", "mode, tile and seed do not apply to erase");
	}
	if (mode == "pattern" && !has_tile) {
		return _refused("bad_argument", "tile", "mode pattern needs tile, the tile whose terrain pattern is chosen");
	}
	if (mode != "pattern" && has_tile) {
		return _refused("bad_argument", "tile", "tile is for mode pattern");
	}
	bool seeded = false;
	uint64_t seed = 0;
	if (p_args.has("seed")) {
		int64_t value = 0;
		failure = _integer(p_args["seed"], "seed", 0, SEED_MAX, value);
		if (!failure.is_empty()) {
			return failure;
		}
		seeded = true;
		seed = uint64_t(value);
	}
	bool contiguous = true;
	failure = _contiguous(p_args, contiguous);
	if (!failure.is_empty()) {
		return failure;
	}
	if (p_args.has("contiguous") && tool != TileMapLayerSubEditorPlugin::BRUSH_BUCKET) {
		return _refused("bad_argument", "contiguous", "contiguous is for the bucket tool");
	}

	LayerTarget target;
	failure = _layer_target(p_args, target, true);
	if (!failure.is_empty()) {
		return failure;
	}
	const Ref<TileSet> tile_set = target.tile_set;
	if (terrain_set >= tile_set->get_terrain_sets_count()) {
		return _refused("not_found", "terrain_set", "the TileSet has no terrain set " + itos(terrain_set));
	}
	if (erase) {
		// The editor needs a terrain selected to enable the tools; the eraser uses the set's first.
		if (tile_set->get_terrains_count(int(terrain_set)) < 1) {
			return _refused("not_found", "terrain", "the terrain set has no terrain to select for the eraser");
		}
		terrain = p_args.has("terrain") ? terrain : 0;
	}
	if (terrain >= tile_set->get_terrains_count(int(terrain_set))) {
		return _refused("not_found", "terrain", "the terrain set has no terrain " + itos(terrain));
	}
	TileSet::TerrainsPattern pattern(*tile_set, int(terrain_set));
	if (has_tile) {
		if (!tile_set->has_source(tile_cell.source_id)) {
			return _refused("not_found", "source", "the TileSet has no source " + itos(tile_cell.source_id));
		}
		const Ref<TileSetAtlasSource> atlas = tile_set->get_source(tile_cell.source_id);
		if (atlas.is_valid() && (tile_cell.alternative_tile & TRANSFORM_BITS) != 0) {
			return _refused("bad_argument", "transformed_alternative", "tile.alternative is a stored alternative tile id, without flip or transpose bits");
		}
		if (atlas.is_null() || !atlas->has_tile(tile_cell.get_atlas_coords()) || !atlas->has_alternative_tile(tile_cell.get_atlas_coords(), tile_cell.alternative_tile)) {
			return _refused("not_found", "tile", "tile is not a tile of an atlas source of the TileSet");
		}
		const TileData *data = atlas->get_tile_data(tile_cell.get_atlas_coords(), tile_cell.alternative_tile);
		if (!data || data->get_terrain_set() != int(terrain_set)) {
			return _refused("bad_argument", "tile", "tile is not in terrain set " + itos(terrain_set));
		}
		pattern = data->get_terrains_pattern();
	}

	TileMapLayerEditor *panel = nullptr;
	failure = _brush_panel(target, panel);
	if (!failure.is_empty()) {
		return failure;
	}
	TileMapLayerEditorTerrainsPlugin *plugin = panel->get_terrains_plugin();
	if (!plugin) {
		return Read::error("not_ready", "the Terrains editor is not available");
	}
	plugin->edit(target.layer->get_instance_id());
	// M6C-D32: a terrain with no tile has nothing to paint with; the editor lists only connect and path for it.
	if (!erase && !plugin->has_terrain_patterns(int(terrain_set), int(terrain))) {
		return _refused("not_editable", "no_terrain_tiles", "no tile in the TileSet uses this terrain");
	}
	if (!plugin->select_terrain(int(terrain_set), int(terrain), type, pattern)) {
		return _refused("not_editable", mode == "pattern" ? "pattern_not_listed" : "terrain_not_listed", "the Terrains palette has no such item");
	}
	plugin->set_bucket_contiguous(contiguous);
	const bool square = tile_set->get_tile_shape() == TileSet::TILE_SHAPE_SQUARE;
	const double bound = tool == TileMapLayerSubEditorPlugin::BRUSH_BUCKET ? _bucket_cells(target.layer, points[0]) : _stroke_cells(tool, points, square, 1.0);
	failure = _check_cells(bound, MAX_TERRAIN_CELLS);
	if (!failure.is_empty()) {
		return failure;
	}

	// M6C-D36: as in tilemap_paint. The cells counted are every cell the solver writes, the neighbors it fixes beside
	// the cells asked for included.
	Stroke stroke;
	const HistoryMark mark(target.history);
	TileMapLayerSubEditorPlugin::BrushStrokeOptions options;
	options.max_cells = int64_t(MAX_TERRAIN_CELLS);
	options.seeded = seeded;
	options.seed = seed;
	failure = _stroke_failure(plugin->brush_stroke(tool, points, erase, options, stroke.previous), MAX_TERRAIN_CELLS, "Terrains");
	if (!failure.is_empty()) {
		return failure;
	}
	if (!mark.changed()) {
		return _refused("conflict", "nothing_painted", "the editor recorded no action: the stroke wrote no cell");
	}
	stroke.action = mark.last_action();
	return RAHNodeTools::_save(_brush_result(target, p_args, tool, stroke), target.path, target.index, p_args.get("save", true));
}

// --- Test-only ---------------------------------------------------------------------------

void RAHTileTools::_preview_probe_done(Ref<TileMapPattern> p_pattern, Ref<Texture2D> p_texture) {
	previews_done++;
}

// A stroke left open (the person's drag the busy checks protect), the editors' state, and the global random sequence.
Dictionary RAHTileTools::_test_tiles(const Dictionary &p_args) {
	const String action = p_args.get("action", "");
	Dictionary result;
	if (action == "random_seed") {
		Math::seed(uint64_t(int64_t(p_args.get("seed", 0))));
		return result;
	}
	if (action == "random_draw") {
		result["value"] = int64_t(Math::rand());
		return result;
	}
	if (action == "preview_queue") {
		// Pattern previews queued as the Patterns tab queues them (RAH-X19). The Tiles editor starts them in turn on the main
		// thread. A headless sandbox draws no frame, so the first stays in the scene tree waiting for its frame and the others
		// stay queued; the shutdown that follows has to end both.
		LayerTarget target;
		Dictionary failure = _layer_target(p_args, target, false);
		if (!failure.is_empty()) {
			return failure;
		}
		TilesEditorUtils *utils = TilesEditorUtils::get_singleton();
		const int patterns = target.tile_set.is_valid() ? target.tile_set->get_patterns_count() : 0;
		if (!utils || patterns < 1) {
			return Read::error("not_ready", "the TileSet has no pattern to preview");
		}
		const int count = CLAMP(int(p_args.get("count", 1)), 1, 500);
		for (int i = 0; i < count; i++) {
			utils->queue_pattern_preview(target.tile_set, target.tile_set->get_pattern(i % patterns), callable_mp(this, &RAHTileTools::_preview_probe_done));
		}
		result["queued"] = count;
		return result;
	}
	if (action == "preview_state") {
		result["previews_done"] = previews_done;
		return result;
	}
	TileMapEditorPlugin *plugin = TileMapEditorPlugin::get_singleton();
	TileMapLayerEditor *panel = plugin ? plugin->get_tile_map_layer_editor() : nullptr;
	if (!panel) {
		return Read::error("not_ready", "no TileMapLayer editor");
	}
	TileMapLayerEditorTilesPlugin *tiles = panel->get_tiles_plugin();
	TileMapLayerEditorTerrainsPlugin *terrains = panel->get_terrains_plugin();
	if (action == "drag_begin") {
		BrushTool tool;
		Vector<Vector2i> points;
		Vector<TileMapCell> cells;
		Dictionary failure = _tool(p_args["tool"], tool);
		if (failure.is_empty()) {
			failure = _points(p_args["points"], p_args["tool"], points);
		}
		const bool terrain = p_args.get("terrain", false);
		if (failure.is_empty() && !terrain) {
			failure = _tile_references(p_args["tiles"], cells);
		}
		LayerTarget target;
		if (failure.is_empty()) {
			failure = _layer_target(p_args, target, true);
		}
		if (failure.is_empty()) {
			failure = _brush_panel(target, panel);
		}
		if (!failure.is_empty()) {
			return failure;
		}
		TileMapLayerSubEditorPlugin::BrushStrokeOptions options;
		TileMapLayerSubEditorPlugin::BrushStrokeResult began;
		if (terrain) {
			terrains = panel->get_terrains_plugin();
			terrains->edit(target.layer->get_instance_id());
			if (!terrains->select_terrain(0, 0, TileMapLayerEditorTerrainsPlugin::SELECTED_TYPE_CONNECT, TileSet::TerrainsPattern())) {
				return Read::error("not_ready", "terrain 0 of set 0 is not in the palette");
			}
			began = terrains->begin_brush_stroke(tool, points, false, options);
		} else {
			tiles = panel->get_tiles_plugin();
			tiles->edit(target.layer->get_instance_id());
			tiles->select_brush_tiles(cells);
			began = tiles->begin_brush_stroke(tool, points, false, options);
		}
		if (began != TileMapLayerSubEditorPlugin::BRUSH_STROKE_OK) {
			return Read::error("not_ready", "the stroke did not start");
		}
		return result;
	}
	if (action == "drag_end") {
		HashMap<Vector2i, TileMapCell> previous;
		if (tiles) {
			tiles->end_brush_stroke(previous);
		}
		if (terrains) {
			terrains->end_brush_stroke(previous);
		}
		return result;
	}
	// state
	result["tiles_dragging"] = tiles && tiles->is_dragging();
	result["terrains_dragging"] = terrains && terrains->is_dragging();
	const TileSetEditor *editor = TileSetEditor::get_singleton();
	result["atlas_dragging"] = editor && editor->get_atlas_source_editor() && editor->get_atlas_source_editor()->is_dragging();
	const TileMapLayer *layer = panel->get_edited_layer();
	result["edited_layer"] = layer && layer->get_owner() ? Variant(String(layer->get_owner()->get_path_to(layer))) : Variant();
	Array selected;
	const TypedArray<Node> top = EditorNode::get_singleton()->get_editor_selection()->get_top_selected_nodes();
	for (int i = 0; i < top.size(); i++) {
		const Node *node = Object::cast_to<Node>(top[i]);
		if (node) {
			selected.push_back(node->get_owner() ? String(node->get_owner()->get_path_to(node)) : String("."));
		}
	}
	selected.sort();
	result["selection"] = selected;
	return result;
}

// --- Registration ------------------------------------------------------------------------

void RAHTileTools::register_tools(RAHRegistry *p_registry) {
	const Array tools_names{ "paint", "line", "rect", "bucket" };
	const Array modes{ "create_opaque", "remove_transparent", "remove_outside" };
	const Array transforms{ "rotate_left", "rotate_right", "flip_h", "flip_v" };
	const Array terrain_modes{ "connect", "path", "pattern" };
	const Array atlas_properties{ "name", "margins", "separation", "texture_region_size", "use_texture_padding" };
	const String scene_write = "Scene res:// path; opened and made current.";
	const String scene_read = "Scene res:// path of an open scene.";

	struct Tool {
		String name;
		String description;
		Dictionary properties;
		Array required;
		Callable handler;
		bool read_only = false;
		bool destructive = false;
		bool idempotent = false;
	};
	Vector<Tool> tools;

	auto tile_set_properties = [&](bool p_write) {
		Dictionary properties;
		properties["path"] = field("string", Variant(), p_write ? "A TileSet .tres/.res file, or a scene (opened and made current) with sub_resource." : "A TileSet .tres/.res file, or a scene with sub_resource; a scene that is open is read live, whichever tab it is in.");
		properties["sub_resource"] = field("string", Variant(), "The id of the TileSet built into the scene (the part after :: in its path); leave out for a file.");
		return properties;
	};
	auto atlas_properties_for = [&](bool p_source) {
		Dictionary properties = tile_set_properties(true);
		if (p_source) {
			properties["source"] = field("integer", Variant(), "The id of an atlas source of the TileSet.");
		}
		properties["save"] = field("boolean", true, "Save through the editor (the file, or the scene); false leaves unsaved edits.");
		return properties;
	};
	auto coords_field = [&](const String &p_text) {
		return int_array_field(p_text);
	};
	auto layer_properties = [&](bool p_write) {
		Dictionary properties;
		properties["scene"] = field("string", Variant(), p_write ? scene_write : scene_read);
		properties["node"] = field("string", Variant(), "Path of a TileMapLayer relative to the scene root (\".\" is the root).");
		return properties;
	};
	auto tile_item = [&]() {
		Dictionary item_properties;
		item_properties["source"] = field("integer", Variant(), "Source id, 0 to 32767.");
		item_properties["atlas_coords"] = coords_field("Atlas coordinates [x, y], 0 to 32767 (a scene collection tile uses [0, 0]).");
		item_properties["alternative"] = field("integer", 0, "Alternative id, 0 to 32767 (the scene id for a scene collection tile).");
		return object_field(item_properties, Array{ "source", "atlas_coords" }, "A tile as the palette selects it.");
	};

	{
		Tool tool;
		tool.name = "tileset_info";
		tool.description = "Describe a TileSet from the live editor state, including unsaved edits and scenes in tabs that are not active: tile size, shape, layout and offset axis; the sources (atlas: texture, margins, separation, region size, padding, grid size, tile count and tiles outside the texture; scene collections: tile count); the patterns (index, size); the terrain sets (mode, terrains). With source, the source's tiles are paged too (atlas coordinates, size in the atlas, alternatives, animation frame count, terrain set, terrain, probability). read_only is whether the editor would refuse to edit it. Use it to plan the tileset_* and tilemap_* tools.";
		Dictionary properties = tile_set_properties(false);
		properties["source"] = field("integer", Variant(), "List this atlas or scene source's tiles.");
		properties["limit"] = field("integer", DEFAULT_PAGE_TILES, "Tiles per page, 1 to 1000.");
		properties["offset"] = field("integer", 0, "Tiles to skip.");
		tool.properties = properties;
		tool.required = Array{ "path" };
		tool.handler = callable_mp(this, &RAHTileTools::_info);
		tool.read_only = true;
		tool.idempotent = true;
		tools.push_back(tool);
	}
	{
		Tool tool;
		tool.name = "tilemap_cells";
		tool.description = "List the cells of a TileMapLayer from the live scene, including unsaved edits and scenes in tabs that are not active: its TileSet (file and sub_resource, whether it is built into this scene and whether it is read-only, as the scene the call names sees it), used rectangle, whether it is enabled and visible, and the used cells (cell, source, atlas_coords, alternative) in row order, paged. rect limits the cells to [x, y, width, height].";
		Dictionary properties = layer_properties(false);
		properties["rect"] = coords_field("Only cells inside [x, y, width, height].");
		properties["limit"] = field("integer", DEFAULT_PAGE_CELLS, "Cells per page, 1 to 5000.");
		properties["offset"] = field("integer", 0, "Cells to skip.");
		tool.properties = properties;
		tool.required = Array{ "scene", "node" };
		tool.handler = callable_mp(this, &RAHTileTools::_cells);
		tool.read_only = true;
		tool.idempotent = true;
		tools.push_back(tool);
	}
	{
		Tool tool;
		tool.name = "tileset_atlas_add";
		tool.description = "Add an atlas source made from a texture to a TileSet, as the TileSet editor's Add Atlas Source does: the new source gets the texture and the TileSet's tile size as its region size, with no margins or separation. The editor then asks whether to create tiles in the non-transparent regions; the answer here is No (use tileset_tiles_auto). One undo step, in the global history for a .tres file and the scene's for a built-in TileSet. Imported files and TileSets built into another scene are refused.";
		Dictionary properties = atlas_properties_for(false);
		properties["texture"] = field("string", Variant(), "A res:// Texture2D file.");
		tool.properties = properties;
		tool.required = Array{ "path", "texture" };
		tool.handler = callable_mp(this, &RAHTileTools::_atlas_add);
		tools.push_back(tool);
	}
	{
		Tool tool;
		tool.name = "tileset_atlas_set_property";
		tool.description = "Set one of an atlas source's inspector fields, as the TileSet editor's atlas inspector does: name, margins, separation, texture_region_size (both at least 1) or use_texture_padding. One undo step, in the history of the file or scene the TileSet is stored in (the global history for a .tres file, the scene's own for a built-in TileSet), acting on the source the call named (the editor's own inspector edits a proxy object, and its undo acts on whichever source it shows then: known issue E39). A value equal to the current one is refused (no_change). Margins, separation and region size values that would leave tiles outside the texture are refused when save is true (tiles_outside_texture): a saved TileSet cannot reload them; use save false, then tileset_tiles_auto with remove_outside, then save. The result reports the grid size and how many tiles now lie outside the texture.";
		Dictionary properties = atlas_properties_for(true);
		properties["property"] = choice_field(atlas_properties, Variant(), "The field to set.");
		Dictionary value;
		value["description"] = "The new value: a string for name, [x, y] for margins, separation and texture_region_size, a boolean for use_texture_padding.";
		properties["value"] = value;
		tool.properties = properties;
		tool.required = Array{ "path", "source", "property", "value" };
		tool.handler = callable_mp(this, &RAHTileTools::_atlas_set_property);
		tools.push_back(tool);
	}
	{
		Tool tool;
		tool.name = "tileset_tiles_auto";
		tool.description = "Run one of the atlas source editor's Advanced menu commands: create_opaque makes a tile in every grid cell with an opaque pixel, remove_transparent removes the tiles whose region is fully transparent, remove_outside removes the tiles outside the texture. One undo step. The grid must have at most 65536 cells. Lists at most 256 coordinates and their count.";
		Dictionary properties = atlas_properties_for(true);
		properties["mode"] = choice_field(modes, Variant(), "The command.");
		tool.properties = properties;
		tool.required = Array{ "path", "source", "mode" };
		tool.handler = callable_mp(this, &RAHTileTools::_tiles_auto);
		tool.destructive = true;
		tools.push_back(tool);
	}
	{
		Tool tool;
		tool.name = "tileset_tiles_create";
		tool.description = "Create tiles in an atlas source, as the Setup tool does: 1x1 tiles in one undo step (\"Create tiles\"), or one tile larger than 1x1 (\"Create a tile\", the Shift-drag). Every tile of a call has the same size, must be inside the grid, and must not overlap an existing tile or another in the call (the editor's drag silently skips occupied cells; here they are refused).";
		Dictionary properties = atlas_properties_for(true);
		Dictionary item;
		item["atlas_coords"] = coords_field("Atlas coordinates [x, y].");
		item["size"] = coords_field("Size in cells [w, h], default [1, 1].");
		properties["tiles"] = array_field(object_field(item, Array{ "atlas_coords" }, "A tile to create."), "1 to 4096 tiles.");
		tool.properties = properties;
		tool.required = Array{ "path", "source", "tiles" };
		tool.handler = callable_mp(this, &RAHTileTools::_tiles_create);
		tools.push_back(tool);
	}
	{
		Tool tool;
		tool.name = "tileset_tiles_remove";
		tool.description = "Remove tiles and alternative tiles from an atlas source, as the Select tool's Delete does: one undo step that restores each tile's properties. An alternative of 0 is the tile itself (and its alternatives); an alternative above 0 removes that alternative only, and must be a stored id without flip or transpose bits (transformed_alternative).";
		Dictionary properties = atlas_properties_for(true);
		Dictionary item;
		item["atlas_coords"] = coords_field("Atlas coordinates [x, y] of the tile.");
		item["alternative"] = field("integer", 0, "Alternative id; 0 is the tile.");
		properties["tiles"] = array_field(object_field(item, Array{ "atlas_coords" }, "A tile or alternative to remove."), "1 to 4096 entries.");
		tool.properties = properties;
		tool.required = Array{ "path", "source", "tiles" };
		tool.handler = callable_mp(this, &RAHTileTools::_tiles_remove);
		tool.destructive = true;
		tools.push_back(tool);
	}
	{
		Tool tool;
		tool.name = "tileset_alternative_create";
		tool.description = "Create the next alternative tile of a tile, as the editor's alternative tile button does; returns the new id. One undo step (the editor's undo does not restore the tile's next alternative id: known issue E38).";
		Dictionary properties = atlas_properties_for(true);
		properties["atlas_coords"] = coords_field("Atlas coordinates [x, y] of an existing tile.");
		tool.properties = properties;
		tool.required = Array{ "path", "source", "atlas_coords" };
		tool.handler = callable_mp(this, &RAHTileTools::_alternative_create);
		tools.push_back(tool);
	}
	{
		Tool tool;
		tool.name = "tilemap_paint";
		tool.description = "Paint a TileMapLayer with the Tiles editor's brushes: paint (a stroke through the points, joined by lines as mouse motion is), line and rect (two points), or bucket (one point; contiguous or not). The brush is the palette selection (tiles), a TileSet pattern, or the eraser (erase: true); transform applies the rotate and flip buttons, random is Place Random Tile with scattering and seed. For paint and line a point is where the brush's top-left cell lands. One undo step in the scene's history. The layer must be a TileMapLayer the Scene dock lists, enabled, visible and with a TileSet; the deprecated TileMap is not supported. Cells must be within -32768..32767, the cells a stamped brush writes beside the points included; a stroke may write at most 65536 cells. A stroke that would break either is refused with nothing changed. A seed gives the stroke its own generator and leaves the editor's global random sequence alone. tiles take stored alternative ids (use transform to flip or rotate). Returns the cells that changed (at most 256), before and after. Refused when the stroke writes no cell (nothing_painted).";
		Dictionary properties = layer_properties(true);
		properties["tool"] = choice_field(tools_names, Variant(), "paint, line, rect or bucket.");
		properties["points"] = array_field(coords_field("A cell [x, y]."), "Cells: 1 to 4096 for paint, exactly 2 for line and rect, exactly 1 for bucket.");
		properties["tiles"] = array_field(tile_item(), "The palette selection, 1 to 256 tiles.");
		properties["pattern"] = field("integer", Variant(), "Index of a pattern of the TileSet.");
		properties["erase"] = field("boolean", false, "Use the eraser as the brush.");
		properties["transform"] = array_field(choice_field(transforms, Variant(), "A transform button."), "At most 8 steps, applied in order; refused where the buttons are disabled.");
		properties["random"] = field("boolean", false, "Place Random Tile: pick one of the brush's tiles for each cell, by probability.");
		properties["scattering"] = field("number", 0, "Random tile scattering, 0 to 1000 in steps of 0.001 (needs random).");
		properties["seed"] = field("integer", Variant(), "Seed the random generator first, 0 to 9007199254740991 (needs random).");
		properties["contiguous"] = field("boolean", true, "Bucket only: fill the connected cells (true) or every matching cell.");
		properties["save"] = field("boolean", true, "Save the scene through the editor; false leaves unsaved edits.");
		tool.properties = properties;
		tool.required = Array{ "scene", "node", "tool", "points" };
		tool.handler = callable_mp(this, &RAHTileTools::_paint);
		tool.destructive = true;
		tools.push_back(tool);
	}
	{
		Tool tool;
		tool.name = "tilemap_paint_terrain";
		tool.description = "Paint a TileMapLayer with the Terrains editor: paint, line, rect or bucket in connect, path or pattern mode, or erase. Cells are solved as the editor does (neighbors may change, so more cells than the points can change). pattern mode paints the tile's own terrain pattern and needs tile. terrain is required unless erase. One undo step in the scene's history. The TileSet must already have terrain sets with tiles that use the terrain (known limit: terrain sets are not authored here). A stroke may write at most 4096 cells, the neighbors the solver fixes beside the points included, and may not reach beyond -32768..32767 (a stroke that would is refused with nothing changed; a bucket fill is bounded by the layer's used cells or used rectangle). contiguous is for the bucket tool only. Same layer rules as tilemap_paint.";
		Dictionary properties = layer_properties(true);
		properties["tool"] = choice_field(tools_names, Variant(), "paint, line, rect or bucket.");
		properties["points"] = array_field(coords_field("A cell [x, y]."), "Cells: 1 to 4096 for paint, exactly 2 for line and rect, exactly 1 for bucket.");
		properties["terrain_set"] = field("integer", Variant(), "Index of a terrain set of the TileSet.");
		properties["terrain"] = field("integer", Variant(), "Index of a terrain of the set; required unless erase.");
		properties["mode"] = choice_field(terrain_modes, "connect", "connect, path or pattern. In rect and bucket, path acts as connect.");
		properties["tile"] = tile_item();
		properties["erase"] = field("boolean", false, "Erase with the terrain brush.");
		properties["contiguous"] = field("boolean", true, "Bucket only: fill the connected cells (true) or every matching cell.");
		properties["seed"] = field("integer", Variant(), "Seed the random generator first (a terrain with several candidate tiles picks at random), 0 to 9007199254740991.");
		properties["save"] = field("boolean", true, "Save the scene through the editor; false leaves unsaved edits.");
		tool.properties = properties;
		tool.required = Array{ "scene", "node", "tool", "points", "terrain_set" };
		tool.handler = callable_mp(this, &RAHTileTools::_paint_terrain);
		tool.destructive = true;
		tools.push_back(tool);
	}
	if (OS::get_singleton()->get_environment("RAH_TEST_TOOLS") == "1") {
		Tool tool;
		tool.name = "rah_test_tiles";
		tool.description = "Test-only, guarded by RAH_TEST_TOOLS=1: leave a stroke open on a layer (drag_begin, tilemap_paint arguments), end it (drag_end), report the tile editors' drag state and the selection (state), touch the global random sequence (random_seed, random_draw), or queue pattern previews of a layer's TileSet (preview_queue, count of them) and report how many came back (preview_state).";
		Dictionary properties;
		properties["action"] = choice_field(Array{ "drag_begin", "drag_end", "state", "random_seed", "random_draw", "preview_queue", "preview_state" }, Variant(), "What to do.");
		properties["scene"] = field("string", Variant(), "drag_begin: the scene.");
		properties["node"] = field("string", Variant(), "drag_begin: the layer.");
		properties["tool"] = choice_field(tools_names, "paint", "drag_begin: the brush tool.");
		properties["points"] = array_field(coords_field("A cell [x, y]."), "drag_begin: the cells.");
		properties["tiles"] = array_field(tile_item(), "drag_begin: the palette selection.");
		properties["terrain"] = field("boolean", false, "drag_begin: use the Terrains editor (terrain 0 of set 0, connect).");
		properties["seed"] = field("integer", Variant(), "random_seed: the seed.");
		properties["count"] = field("integer", 1, "preview_queue: how many previews to queue, 1 to 500.");
		tool.properties = properties;
		tool.required = Array{ "action" };
		tool.handler = callable_mp(this, &RAHTileTools::_test_tiles);
		tool.idempotent = true;
		tools.push_back(tool);
	}
	for (const Tool &tool : tools) {
		Dictionary schema;
		schema["type"] = "object";
		schema["properties"] = tool.properties;
		schema["required"] = tool.required;
		Dictionary annotations;
		annotations["readOnlyHint"] = tool.read_only;
		annotations["destructiveHint"] = tool.destructive;
		annotations["idempotentHint"] = tool.idempotent;
		annotations["openWorldHint"] = false;
		Dictionary descriptor;
		descriptor["name"] = tool.name;
		descriptor["description"] = tool.description;
		descriptor["input_schema"] = schema;
		descriptor["annotations"] = annotations;
		descriptor["contexts"] = RAHLive::contexts(tool.name);
		p_registry->register_core_tool(descriptor, tool.handler);
	}
}
