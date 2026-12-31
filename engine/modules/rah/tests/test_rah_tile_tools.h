/**************************************************************************/
/*  test_rah_tile_tools.h                                                 */
/**************************************************************************/
/*  Redot Application Harness (RAH). MIT License. See LICENSE.            */
/**************************************************************************/

#pragma once

#include "../rah_registry.h"
#include "../rah_tile_tools.h"
#include "core/io/image.h"
#include "core/math/math_funcs.h"
#include "editor/editor_undo_redo_manager.h"
#include "scene/2d/node_2d.h"
#include "scene/2d/tile_map_layer.h"
#include "scene/resources/image_texture.h"
#include "tests/test_macros.h"

#include <cmath>
#include <limits>

struct RAHTileToolsTestAccess {
	static Dictionary integer(const Variant &p_value, const String &p_name, double p_min, double p_max, int64_t &r_value, const String &p_reason = "range") { return RAHTileTools::_integer(p_value, p_name, p_min, p_max, r_value, p_reason); }
	static Dictionary pair(const Variant &p_value, const String &p_name, int64_t p_min, int64_t p_max, Vector2i &r_pair) { return RAHTileTools::_pair(p_value, p_name, p_min, p_max, r_pair); }
	static Dictionary cell(const Variant &p_value, const String &p_name, Vector2i &r_cell) { return RAHTileTools::_cell(p_value, p_name, r_cell); }
	static Dictionary points(const Variant &p_points, const String &p_tool, Vector<Vector2i> &r_points) { return RAHTileTools::_points(p_points, p_tool, r_points); }
	static Dictionary tool(const String &p_tool, TileMapLayerSubEditorPlugin::BrushTool &r_tool) { return RAHTileTools::_tool(p_tool, r_tool); }
	static Dictionary tile_reference(const Variant &p_tile, const String &p_name, TileMapCell &r_cell) { return RAHTileTools::_tile_reference(p_tile, p_name, r_cell); }
	static Dictionary tile_references(const Variant &p_tiles, Vector<TileMapCell> &r_cells) { return RAHTileTools::_tile_references(p_tiles, r_cells); }
	static Dictionary transforms(const Variant &p_transforms, Vector<TileMapLayerEditorTilesPlugin::TileTransformType> &r_transforms) { return RAHTileTools::_transforms(p_transforms, r_transforms); }
	static Dictionary brush_selection(const Dictionary &p_args, bool &r_erase, bool &r_tiles, bool &r_pattern) { return RAHTileTools::_brush_selection(p_args, r_erase, r_tiles, r_pattern); }
	static Dictionary random(const Dictionary &p_args, bool p_erase, bool &r_random, double &r_scattering, bool &r_seeded, uint64_t &r_seed) { return RAHTileTools::_random(p_args, p_erase, r_random, r_scattering, r_seeded, r_seed); }
	static Dictionary contiguous(const Dictionary &p_args, bool &r_contiguous) { return RAHTileTools::_contiguous(p_args, r_contiguous); }
	static Dictionary atlas_property(const Variant &p_property, const Variant &p_value, String &r_property, Variant &r_value) { return RAHTileTools::_atlas_property(p_property, p_value, r_property, r_value); }
	static Dictionary created_tiles(const Variant &p_tiles, const Vector2i &p_grid, Vector<Vector2i> &r_coords, Vector2i &r_size) { return RAHTileTools::_created_tiles(p_tiles, p_grid, r_coords, r_size); }
	static Dictionary removed_tiles(const Variant &p_tiles, Vector<TileSetAtlasSourceEditor::TileSelection> &r_tiles) { return RAHTileTools::_removed_tiles(p_tiles, r_tiles); }
	static Dictionary auto_mode(const String &p_mode, int &r_mode) { return RAHTileTools::_auto_mode(p_mode, r_mode); }
	static double line_length(const Vector2i &p_from, const Vector2i &p_to, bool p_square) { return RAHTileTools::_line_length(p_from, p_to, p_square); }
	static double stroke_cells(TileMapLayerSubEditorPlugin::BrushTool p_tool, const Vector<Vector2i> &p_points, bool p_square, double p_brush_cells) { return RAHTileTools::_stroke_cells(p_tool, p_points, p_square, p_brush_cells); }
	static double bucket_bound(bool p_empty_cell, const Rect2i &p_used_rect, int64_t p_used_cells) { return RAHTileTools::_bucket_bound(p_empty_cell, p_used_rect, p_used_cells); }
	static Dictionary check_cells(double p_cells, double p_limit) { return RAHTileTools::_check_cells(p_cells, p_limit); }
	static bool read_only_in_scene(const Ref<Resource> &p_resource, const String &p_scene) { return RAHTileTools::_read_only_in_scene(p_resource, p_scene); }
	static bool built_in_to(const Ref<Resource> &p_resource, const String &p_scene) { return RAHTileTools::_built_in_to(p_resource, p_scene); }
	static bool visible_in_scene(const Node *p_node) { return RAHTileTools::_visible_in_scene(p_node); }
	static Dictionary stroke_failure(TileMapLayerSubEditorPlugin::BrushStrokeResult p_result, double p_limit) { return RAHTileTools::_stroke_failure(p_result, p_limit, "Tiles"); }
	static String history_name(int p_history) { return RAHTileTools::_history_name(p_history); }
	static bool same_cell(const TileMapCell &p_a, const TileMapCell &p_b) { return RAHTileTools::_same_cell(p_a, p_b); }
	static Variant cell_variant(const TileMapCell &p_cell) { return RAHTileTools::_cell_variant(p_cell); }
};

namespace TestRAHTileTools {

using BrushTool = TileMapLayerSubEditorPlugin::BrushTool;

static String reason(const Dictionary &p_failure) {
	return Dictionary(p_failure["details"]).get("reason", "");
}

static String code(const Dictionary &p_failure) {
	return p_failure.get("code", Dictionary(p_failure["details"]).get("code", ""));
}

static Array pair_of(double p_x, double p_y) {
	return Array{ p_x, p_y };
}

// An array holding one cell (Array{ cell } would copy the cell).
static Array one_cell(double p_x, double p_y) {
	Array cells;
	cells.push_back(pair_of(p_x, p_y));
	return cells;
}

static Dictionary tile_dict(double p_source, double p_x, double p_y, double p_alternative = 0) {
	Dictionary tile;
	tile["source"] = p_source;
	tile["atlas_coords"] = pair_of(p_x, p_y);
	tile["alternative"] = p_alternative;
	return tile;
}

TEST_CASE("[RAH] Tile tool descriptors are strict, read-only where they only read, and offer every context") {
	RAHRegistry registry;
	RAHTileTools tools;
	tools.register_tools(&registry);
	const char *names[] = { "tileset_info", "tilemap_cells", "tileset_atlas_add", "tileset_atlas_set_property", "tileset_tiles_auto", "tileset_tiles_create", "tileset_tiles_remove", "tileset_alternative_create", "tilemap_paint", "tilemap_paint_terrain" };
	for (const char *raw : names) {
		const String name = raw;
		REQUIRE(registry.has_tool(name));
		const Dictionary descriptor = registry.get_tool_descriptor(name);
		const Dictionary annotations = descriptor["annotations"];
		const bool read_only = name == "tileset_info" || name == "tilemap_cells";
		const bool destructive = name == "tileset_tiles_auto" || name == "tileset_tiles_remove" || name == "tilemap_paint" || name == "tilemap_paint_terrain";
		CHECK(bool(annotations["readOnlyHint"]) == read_only);
		CHECK(bool(annotations["idempotentHint"]) == read_only);
		CHECK(bool(annotations["destructiveHint"]) == destructive);
		CHECK(bool(annotations["openWorldHint"]) == false);
		const Array contexts = descriptor["contexts"];
		CHECK(contexts.has("data"));
		CHECK(contexts.has("gpu"));
		CHECK(contexts.has("live"));
		CHECK(bool(registry.call_tool(name, Dictionary())["protocol_error"]));
		Dictionary extra;
		extra["path"] = "res://ground.tres";
		extra["scene"] = "res://main.tscn";
		extra["node"] = "Ground";
		extra["extra"] = true;
		CHECK(bool(registry.call_tool(name, extra)["protocol_error"]));
		// Every write takes save; the reads do not.
		const Dictionary properties = Dictionary(descriptor["input_schema"])["properties"];
		CHECK(properties.has("save") == !read_only);
	}
	Dictionary paint;
	paint["scene"] = "res://main.tscn";
	paint["node"] = "Ground";
	paint["tool"] = "stamp";
	paint["points"] = one_cell(0, 0);
	CHECK(bool(registry.call_tool("tilemap_paint", paint)["protocol_error"])); // The tool is an enum.
	paint["tool"] = "paint";
	paint["seed"] = 1.5;
	CHECK(bool(registry.call_tool("tilemap_paint", paint)["protocol_error"])); // The seed is an integer.
	Dictionary create;
	create["path"] = "res://ground.tres";
	create["source"] = 0;
	create["tiles"] = Array{ Dictionary() };
	CHECK(bool(registry.call_tool("tileset_tiles_create", create)["protocol_error"])); // atlas_coords is required.
	Dictionary property;
	property["path"] = "res://ground.tres";
	property["source"] = 0;
	property["property"] = "id";
	property["value"] = 3;
	CHECK(bool(registry.call_tool("tileset_atlas_set_property", property)["protocol_error"])); // The property is an enum.
}

TEST_CASE("[RAH] Tile integers are checked in double before anything is cast, whatever the input") {
	int64_t value = -7;
	CHECK(RAHTileToolsTestAccess::integer(3, "n", 0, 10, value).is_empty());
	CHECK(value == 3);
	CHECK(RAHTileToolsTestAccess::integer(10.0, "n", 0, 10, value).is_empty());
	CHECK(value == 10);
	const double huge[] = { 1e30, -1e30, 1e300, 9.3e18, -9.3e18, 4294967296.0, 2147483648.0 };
	for (const double number : huge) {
		value = -7;
		const Dictionary failure = RAHTileToolsTestAccess::integer(number, "n", -32768, 32767, value);
		CHECK(reason(failure) == "range");
		CHECK(value == -7);
	}
	const double bad[] = { std::numeric_limits<double>::quiet_NaN(), std::numeric_limits<double>::infinity(), -std::numeric_limits<double>::infinity() };
	for (const double number : bad) {
		value = -7;
		CHECK(reason(RAHTileToolsTestAccess::integer(number, "n", -32768, 32767, value)) == "not_finite");
		CHECK(value == -7);
	}
	CHECK(reason(RAHTileToolsTestAccess::integer(1.5, "n", 0, 10, value)) == "not_whole");
	CHECK(reason(RAHTileToolsTestAccess::integer(-0.25, "n", -10, 10, value)) == "not_whole");
	CHECK(reason(RAHTileToolsTestAccess::integer(11, "n", 0, 10, value)) == "range");
	CHECK(reason(RAHTileToolsTestAccess::integer(-1, "n", 0, 10, value, "cell_out_of_range")) == "cell_out_of_range");
	CHECK(reason(RAHTileToolsTestAccess::integer("3", "n", 0, 10, value)) == "not_a_number");
	CHECK(reason(RAHTileToolsTestAccess::integer(Variant(), "n", 0, 10, value)) == "not_a_number");
	CHECK(reason(RAHTileToolsTestAccess::integer(true, "n", 0, 10, value)) == "not_a_number");
	// The largest exact seed, and one beyond it.
	CHECK(RAHTileToolsTestAccess::integer(9007199254740991.0, "seed", 0, 9007199254740991.0, value).is_empty());
	CHECK(value == int64_t(9007199254740991LL));
	CHECK(reason(RAHTileToolsTestAccess::integer(9007199254740992.0, "seed", 0, 9007199254740991.0, value)) == "range");
}

TEST_CASE("[RAH] Cells are int16: -32768 to 32767, from numbers only, in pairs of exactly two") {
	Vector2i cell;
	CHECK(RAHTileToolsTestAccess::cell(pair_of(-32768, 32767), "p", cell).is_empty());
	CHECK(cell == Vector2i(-32768, 32767));
	CHECK(reason(RAHTileToolsTestAccess::cell(pair_of(32768, 0), "p", cell)) == "cell_out_of_range");
	CHECK(reason(RAHTileToolsTestAccess::cell(pair_of(0, -32769), "p", cell)) == "cell_out_of_range");
	CHECK(reason(RAHTileToolsTestAccess::cell(pair_of(1e30, 0), "p", cell)) == "cell_out_of_range");
	CHECK(reason(RAHTileToolsTestAccess::cell(pair_of(0, -1e30), "p", cell)) == "cell_out_of_range");
	CHECK(reason(RAHTileToolsTestAccess::cell(pair_of(std::numeric_limits<double>::quiet_NaN(), 0), "p", cell)) == "not_finite");
	CHECK(reason(RAHTileToolsTestAccess::cell(pair_of(0, std::numeric_limits<double>::infinity()), "p", cell)) == "not_finite");
	CHECK(reason(RAHTileToolsTestAccess::cell(pair_of(0.5, 0), "p", cell)) == "not_whole");
	CHECK(reason(RAHTileToolsTestAccess::cell(Array{ 1 }, "p", cell)) == "pair");
	CHECK(reason(RAHTileToolsTestAccess::cell(Array{ 1, 2, 3 }, "p", cell)) == "pair");
	CHECK(reason(RAHTileToolsTestAccess::cell("1,2", "p", cell)) == "pair");

	Vector<Vector2i> points;
	CHECK(RAHTileToolsTestAccess::points(Array{ pair_of(1, 2), pair_of(3, 4) }, "paint", points).is_empty());
	CHECK(points.size() == 2);
	CHECK(RAHTileToolsTestAccess::points(Array{ pair_of(1, 2), pair_of(3, 4) }, "line", points).is_empty());
	CHECK(RAHTileToolsTestAccess::points(Array{ pair_of(1, 2), pair_of(3, 4) }, "rect", points).is_empty());
	CHECK(RAHTileToolsTestAccess::points(one_cell(1, 2), "bucket", points).is_empty());
	CHECK(reason(RAHTileToolsTestAccess::points(one_cell(1, 2), "line", points)) == "point_count");
	CHECK(reason(RAHTileToolsTestAccess::points(Array{ pair_of(1, 2), pair_of(3, 4), pair_of(5, 6) }, "rect", points)) == "point_count");
	CHECK(reason(RAHTileToolsTestAccess::points(Array{ pair_of(1, 2), pair_of(3, 4) }, "bucket", points)) == "point_count");
	CHECK(reason(RAHTileToolsTestAccess::points(Array(), "paint", points)) == "point_count");
	CHECK(reason(RAHTileToolsTestAccess::points("x", "paint", points)) == "points");
	Array many;
	for (int i = 0; i < 4096; i++) {
		many.push_back(pair_of(i % 100, i / 100));
	}
	CHECK(RAHTileToolsTestAccess::points(many, "paint", points).is_empty());
	CHECK(points.size() == 4096);
	many.push_back(pair_of(0, 0));
	CHECK(reason(RAHTileToolsTestAccess::points(many, "paint", points)) == "point_count");
	// One bad point refuses the call and names its index.
	const Dictionary failure = RAHTileToolsTestAccess::points(Array{ pair_of(1, 2), pair_of(40000, 4) }, "paint", points);
	CHECK(reason(failure) == "cell_out_of_range");
	CHECK(String(Dictionary(failure["details"])["argument"]) == "points[1][0]");

	BrushTool tool;
	CHECK(RAHTileToolsTestAccess::tool("bucket", tool).is_empty());
	CHECK(tool == TileMapLayerSubEditorPlugin::BRUSH_BUCKET);
	CHECK(reason(RAHTileToolsTestAccess::tool("fill", tool)) == "tool");
}

TEST_CASE("[RAH] Tile references hold int16 ids, no unknown keys and no repeats") {
	TileMapCell cell;
	CHECK(RAHTileToolsTestAccess::tile_reference(tile_dict(1, 2, 3, 4), "t", cell).is_empty());
	CHECK(cell.source_id == 1);
	CHECK(cell.get_atlas_coords() == Vector2i(2, 3));
	CHECK(cell.alternative_tile == 4);
	CHECK(RAHTileToolsTestAccess::tile_reference(tile_dict(32767, 32767, 32767, 32767), "t", cell).is_empty());
	CHECK(cell.source_id == 32767);
	CHECK(reason(RAHTileToolsTestAccess::tile_reference(tile_dict(32768, 0, 0), "t", cell)) == "range");
	CHECK(reason(RAHTileToolsTestAccess::tile_reference(tile_dict(0, 40000, 0), "t", cell)) == "range");
	CHECK(reason(RAHTileToolsTestAccess::tile_reference(tile_dict(0, 0, 0, 65536), "t", cell)) == "range");
	CHECK(reason(RAHTileToolsTestAccess::tile_reference(tile_dict(-1, 0, 0), "t", cell)) == "range");
	CHECK(reason(RAHTileToolsTestAccess::tile_reference(tile_dict(1e30, 0, 0), "t", cell)) == "range");
	CHECK(reason(RAHTileToolsTestAccess::tile_reference(tile_dict(0, -1e30, 0), "t", cell)) == "range");
	CHECK(reason(RAHTileToolsTestAccess::tile_reference(tile_dict(0, 0, std::numeric_limits<double>::quiet_NaN()), "t", cell)) == "not_finite");
	Dictionary extra = tile_dict(0, 0, 0);
	extra["flip"] = true;
	CHECK(reason(RAHTileToolsTestAccess::tile_reference(extra, "t", cell)) == "tile");
	Dictionary missing;
	missing["source"] = 0;
	CHECK(reason(RAHTileToolsTestAccess::tile_reference(missing, "t", cell)) == "tile");
	CHECK(reason(RAHTileToolsTestAccess::tile_reference(Array(), "t", cell)) == "tile");
	// The alternative defaults to 0.
	Dictionary no_alternative = tile_dict(0, 1, 1);
	no_alternative.erase("alternative");
	CHECK(RAHTileToolsTestAccess::tile_reference(no_alternative, "t", cell).is_empty());
	CHECK(cell.alternative_tile == 0);

	Vector<TileMapCell> cells;
	CHECK(RAHTileToolsTestAccess::tile_references(Array{ tile_dict(0, 0, 0), tile_dict(0, 1, 0) }, cells).is_empty());
	CHECK(cells.size() == 2);
	CHECK(reason(RAHTileToolsTestAccess::tile_references(Array{ tile_dict(0, 0, 0), tile_dict(0, 0, 0) }, cells)) == "duplicate_tile");
	CHECK(reason(RAHTileToolsTestAccess::tile_references(Array(), cells)) == "tile_count");
	Array too_many;
	for (int i = 0; i < 257; i++) {
		too_many.push_back(tile_dict(0, i % 100, i / 100));
	}
	CHECK(reason(RAHTileToolsTestAccess::tile_references(too_many, cells)) == "tile_count");
	too_many.pop_back();
	CHECK(RAHTileToolsTestAccess::tile_references(too_many, cells).is_empty());
}

TEST_CASE("[RAH] Brush arguments name exactly one brush and the random options need random") {
	bool erase = true;
	bool tiles = true;
	bool pattern = true;
	Dictionary args;
	CHECK(reason(RAHTileToolsTestAccess::brush_selection(args, erase, tiles, pattern)) == "brush");
	args["tiles"] = Array{ tile_dict(0, 0, 0) };
	CHECK(RAHTileToolsTestAccess::brush_selection(args, erase, tiles, pattern).is_empty());
	CHECK((tiles && !pattern && !erase));
	args["pattern"] = 0;
	CHECK(reason(RAHTileToolsTestAccess::brush_selection(args, erase, tiles, pattern)) == "brush");
	args.erase("tiles");
	CHECK(RAHTileToolsTestAccess::brush_selection(args, erase, tiles, pattern).is_empty());
	CHECK((!tiles && pattern && !erase));
	args.erase("pattern");
	args["erase"] = true;
	CHECK(RAHTileToolsTestAccess::brush_selection(args, erase, tiles, pattern).is_empty());
	CHECK((!tiles && !pattern && erase));
	args["transform"] = Array{ "flip_h" };
	CHECK(reason(RAHTileToolsTestAccess::brush_selection(args, erase, tiles, pattern)) == "erase_transform");
	args.erase("transform");
	args["tiles"] = Array{ tile_dict(0, 0, 0) };
	CHECK(reason(RAHTileToolsTestAccess::brush_selection(args, erase, tiles, pattern)) == "brush");
	args.erase("tiles");
	args["erase"] = "yes";
	CHECK(reason(RAHTileToolsTestAccess::brush_selection(args, erase, tiles, pattern)) == "erase");
	args["erase"] = false;
	CHECK(reason(RAHTileToolsTestAccess::brush_selection(args, erase, tiles, pattern)) == "brush"); // Nothing chosen.

	bool random = true;
	double scattering = 5;
	bool seeded = true;
	uint64_t seed = 9;
	Dictionary options;
	CHECK(RAHTileToolsTestAccess::random(options, false, random, scattering, seeded, seed).is_empty());
	CHECK((!random && scattering == 0 && !seeded && seed == 0));
	options["random"] = true;
	options["scattering"] = 0.125;
	options["seed"] = 77;
	CHECK(RAHTileToolsTestAccess::random(options, false, random, scattering, seeded, seed).is_empty());
	CHECK((random && Math::is_equal_approx(scattering, 0.125) && seeded && seed == 77));
	options["scattering"] = 1000;
	CHECK(RAHTileToolsTestAccess::random(options, false, random, scattering, seeded, seed).is_empty());
	options["scattering"] = 1000.001;
	CHECK(reason(RAHTileToolsTestAccess::random(options, false, random, scattering, seeded, seed)) == "range");
	options["scattering"] = -0.001;
	CHECK(reason(RAHTileToolsTestAccess::random(options, false, random, scattering, seeded, seed)) == "range");
	options["scattering"] = 1e30;
	CHECK(reason(RAHTileToolsTestAccess::random(options, false, random, scattering, seeded, seed)) == "range");
	options["scattering"] = std::numeric_limits<double>::quiet_NaN();
	CHECK(reason(RAHTileToolsTestAccess::random(options, false, random, scattering, seeded, seed)) == "not_finite");
	options["scattering"] = std::numeric_limits<double>::infinity();
	CHECK(reason(RAHTileToolsTestAccess::random(options, false, random, scattering, seeded, seed)) == "not_finite");
	options["scattering"] = 0.0004;
	CHECK(reason(RAHTileToolsTestAccess::random(options, false, random, scattering, seeded, seed)) == "step");
	options["scattering"] = 0.5;
	options["seed"] = -1;
	CHECK(reason(RAHTileToolsTestAccess::random(options, false, random, scattering, seeded, seed)) == "range");
	options["seed"] = 1e30;
	CHECK(reason(RAHTileToolsTestAccess::random(options, false, random, scattering, seeded, seed)) == "range");
	options["seed"] = 2.5;
	CHECK(reason(RAHTileToolsTestAccess::random(options, false, random, scattering, seeded, seed)) == "not_whole");
	options["seed"] = std::numeric_limits<double>::infinity();
	CHECK(reason(RAHTileToolsTestAccess::random(options, false, random, scattering, seeded, seed)) == "not_finite");
	// The eraser takes none of them, and scattering and seed need random.
	Dictionary eraser;
	eraser["random"] = true;
	CHECK(reason(RAHTileToolsTestAccess::random(eraser, true, random, scattering, seeded, seed)) == "erase_random");
	eraser = Dictionary();
	eraser["seed"] = 3;
	CHECK(reason(RAHTileToolsTestAccess::random(eraser, true, random, scattering, seeded, seed)) == "erase_random");
	eraser = Dictionary();
	eraser["scattering"] = 1;
	CHECK(reason(RAHTileToolsTestAccess::random(eraser, true, random, scattering, seeded, seed)) == "erase_random");
	Dictionary quiet;
	quiet["scattering"] = 1;
	CHECK(reason(RAHTileToolsTestAccess::random(quiet, false, random, scattering, seeded, seed)) == "random_required");
	quiet = Dictionary();
	quiet["seed"] = 1;
	CHECK(reason(RAHTileToolsTestAccess::random(quiet, false, random, scattering, seeded, seed)) == "random_required");
	quiet = Dictionary();
	quiet["random"] = "no";
	CHECK(reason(RAHTileToolsTestAccess::random(quiet, false, random, scattering, seeded, seed)) == "random");

	bool contiguous = false;
	CHECK(RAHTileToolsTestAccess::contiguous(Dictionary(), contiguous).is_empty());
	CHECK(contiguous);
	Dictionary flag;
	flag["contiguous"] = false;
	CHECK(RAHTileToolsTestAccess::contiguous(flag, contiguous).is_empty());
	CHECK(!contiguous);
	flag["contiguous"] = 0;
	CHECK(reason(RAHTileToolsTestAccess::contiguous(flag, contiguous)) == "contiguous");

	Vector<TileMapLayerEditorTilesPlugin::TileTransformType> transforms;
	CHECK(RAHTileToolsTestAccess::transforms(Array{ "rotate_left", "rotate_right", "flip_h", "flip_v", "flip_v", "flip_h", "rotate_left", "rotate_right" }, transforms).is_empty());
	CHECK(transforms.size() == 8);
	CHECK(reason(RAHTileToolsTestAccess::transforms(Array{ "rotate_left", "rotate_right", "flip_h", "flip_v", "flip_v", "flip_h", "rotate_left", "rotate_right", "flip_h" }, transforms)) == "transform_count");
	CHECK(reason(RAHTileToolsTestAccess::transforms(Array{ "spin" }, transforms)) == "transform");
	CHECK(reason(RAHTileToolsTestAccess::transforms(Array{ 3 }, transforms)) == "transform");
	CHECK(reason(RAHTileToolsTestAccess::transforms("flip_h", transforms)) == "transform_count");
	CHECK(RAHTileToolsTestAccess::transforms(Array(), transforms).is_empty());
}

TEST_CASE("[RAH] Atlas arguments: inspector fields, tiles to create and remove, modes") {
	String property;
	Variant value;
	CHECK(RAHTileToolsTestAccess::atlas_property("margins", pair_of(2, 3), property, value).is_empty());
	CHECK(Vector2i(value) == Vector2i(2, 3));
	CHECK(RAHTileToolsTestAccess::atlas_property("separation", pair_of(0, 0), property, value).is_empty());
	CHECK(RAHTileToolsTestAccess::atlas_property("texture_region_size", pair_of(1, 65536), property, value).is_empty());
	CHECK(reason(RAHTileToolsTestAccess::atlas_property("texture_region_size", pair_of(0, 16), property, value)) == "range");
	CHECK(reason(RAHTileToolsTestAccess::atlas_property("texture_region_size", pair_of(16, 65537), property, value)) == "range");
	CHECK(reason(RAHTileToolsTestAccess::atlas_property("margins", pair_of(-1, 0), property, value)) == "range");
	CHECK(reason(RAHTileToolsTestAccess::atlas_property("margins", pair_of(1e30, 0), property, value)) == "range");
	CHECK(reason(RAHTileToolsTestAccess::atlas_property("margins", pair_of(std::numeric_limits<double>::quiet_NaN(), 0), property, value)) == "not_finite");
	CHECK(reason(RAHTileToolsTestAccess::atlas_property("margins", pair_of(0.5, 0), property, value)) == "not_whole");
	CHECK(reason(RAHTileToolsTestAccess::atlas_property("margins", 3, property, value)) == "pair");
	CHECK(RAHTileToolsTestAccess::atlas_property("name", "Ground", property, value).is_empty());
	CHECK(String(value) == "Ground");
	CHECK(reason(RAHTileToolsTestAccess::atlas_property("name", "two\nlines", property, value)) == "value");
	CHECK(reason(RAHTileToolsTestAccess::atlas_property("name", String("x").repeat(257), property, value)) == "value");
	CHECK(reason(RAHTileToolsTestAccess::atlas_property("name", 4, property, value)) == "value");
	CHECK(RAHTileToolsTestAccess::atlas_property("use_texture_padding", true, property, value).is_empty());
	CHECK(reason(RAHTileToolsTestAccess::atlas_property("use_texture_padding", 1, property, value)) == "value");
	CHECK(reason(RAHTileToolsTestAccess::atlas_property("id", 3, property, value)) == "property");
	CHECK(reason(RAHTileToolsTestAccess::atlas_property("texture", "res://a.png", property, value)) == "property");
	CHECK(reason(RAHTileToolsTestAccess::atlas_property(Variant(), 1, property, value)) == "property");

	Vector<Vector2i> coords;
	Vector2i size;
	Dictionary a;
	a["atlas_coords"] = pair_of(1, 1);
	Dictionary b;
	b["atlas_coords"] = pair_of(2, 1);
	CHECK(RAHTileToolsTestAccess::created_tiles(Array{ a, b }, Vector2i(4, 2), coords, size).is_empty());
	CHECK((coords.size() == 2 && size == Vector2i(1, 1)));
	CHECK(reason(RAHTileToolsTestAccess::created_tiles(Array{ a, a }, Vector2i(4, 2), coords, size)) == "duplicate_tile");
	Dictionary outside;
	outside["atlas_coords"] = pair_of(4, 0);
	CHECK(reason(RAHTileToolsTestAccess::created_tiles(Array{ outside }, Vector2i(4, 2), coords, size)) == "outside_grid");
	Dictionary big;
	big["atlas_coords"] = pair_of(0, 0);
	big["size"] = pair_of(2, 2);
	CHECK(RAHTileToolsTestAccess::created_tiles(Array{ big }, Vector2i(4, 2), coords, size).is_empty());
	CHECK(size == Vector2i(2, 2));
	big["size"] = pair_of(5, 1);
	CHECK(reason(RAHTileToolsTestAccess::created_tiles(Array{ big }, Vector2i(4, 2), coords, size)) == "outside_grid");
	big["size"] = pair_of(2, 2);
	CHECK(reason(RAHTileToolsTestAccess::created_tiles(Array{ big, b }, Vector2i(4, 2), coords, size)) == "mixed_sizes");
	Dictionary big2 = big.duplicate();
	big2["atlas_coords"] = pair_of(2, 0);
	CHECK(reason(RAHTileToolsTestAccess::created_tiles(Array{ big, big2 }, Vector2i(4, 2), coords, size)) == "one_big_tile");
	Dictionary zero;
	zero["atlas_coords"] = pair_of(0, 0);
	zero["size"] = pair_of(0, 1);
	CHECK(reason(RAHTileToolsTestAccess::created_tiles(Array{ zero }, Vector2i(4, 2), coords, size)) == "range");
	Dictionary huge;
	huge["atlas_coords"] = pair_of(1e30, 0);
	CHECK(reason(RAHTileToolsTestAccess::created_tiles(Array{ huge }, Vector2i(4, 2), coords, size)) == "range");
	huge["atlas_coords"] = pair_of(0, 0);
	huge["size"] = pair_of(1e30, 1);
	CHECK(reason(RAHTileToolsTestAccess::created_tiles(Array{ huge }, Vector2i(4, 2), coords, size)) == "range");
	huge["size"] = pair_of(std::numeric_limits<double>::infinity(), 1);
	CHECK(reason(RAHTileToolsTestAccess::created_tiles(Array{ huge }, Vector2i(4, 2), coords, size)) == "not_finite");
	Dictionary unknown = a.duplicate();
	unknown["flip"] = 1;
	CHECK(reason(RAHTileToolsTestAccess::created_tiles(Array{ unknown }, Vector2i(4, 2), coords, size)) == "tile");
	CHECK(reason(RAHTileToolsTestAccess::created_tiles(Array(), Vector2i(4, 2), coords, size)) == "tile_count");
	Array crowd;
	for (int i = 0; i < 4097; i++) {
		Dictionary tile;
		tile["atlas_coords"] = pair_of(i % 200, i / 200);
		crowd.push_back(tile);
	}
	CHECK(reason(RAHTileToolsTestAccess::created_tiles(crowd, Vector2i(32767, 32767), coords, size)) == "tile_count");
	crowd.pop_back();
	CHECK(RAHTileToolsTestAccess::created_tiles(crowd, Vector2i(32767, 32767), coords, size).is_empty());
	CHECK(coords.size() == 4096);

	Vector<TileSetAtlasSourceEditor::TileSelection> removed;
	Dictionary tile;
	tile["atlas_coords"] = pair_of(1, 0);
	Dictionary alternative = tile.duplicate();
	alternative["alternative"] = 2;
	CHECK(RAHTileToolsTestAccess::removed_tiles(Array{ tile, alternative }, removed).is_empty());
	CHECK(removed.size() == 2);
	CHECK((removed[1].tile == Vector2i(1, 0) && removed[1].alternative == 2));
	CHECK(reason(RAHTileToolsTestAccess::removed_tiles(Array{ tile, tile }, removed)) == "duplicate_tile");
	alternative["alternative"] = -1;
	CHECK(reason(RAHTileToolsTestAccess::removed_tiles(Array{ alternative }, removed)) == "range");
	alternative["alternative"] = 1e30;
	CHECK(reason(RAHTileToolsTestAccess::removed_tiles(Array{ alternative }, removed)) == "range");
	CHECK(reason(RAHTileToolsTestAccess::removed_tiles(Array(), removed)) == "tile_count");
	// M6C-D33: a stored alternative id has no flip or transpose bit; 4097 is alternative 1 flipped, not an id.
	for (const int64_t transformed : { 4096, 4097, 8193, 16385, 28673, 32767 }) {
		alternative["alternative"] = transformed;
		CHECK(reason(RAHTileToolsTestAccess::removed_tiles(Array{ alternative }, removed)) == "transformed_alternative");
	}
	alternative["alternative"] = 4095;
	CHECK(RAHTileToolsTestAccess::removed_tiles(Array{ alternative }, removed).is_empty());

	int mode = -1;
	CHECK(RAHTileToolsTestAccess::auto_mode("create_opaque", mode).is_empty());
	CHECK(mode == 0);
	CHECK(RAHTileToolsTestAccess::auto_mode("remove_transparent", mode).is_empty());
	CHECK(mode == 1);
	CHECK(RAHTileToolsTestAccess::auto_mode("remove_outside", mode).is_empty());
	CHECK(mode == 2);
	CHECK(reason(RAHTileToolsTestAccess::auto_mode("merge", mode)) == "mode");
}

TEST_CASE("[RAH] Stroke sizes are bounded before anything is recorded, even across the whole int16 plane") {
	using Tool = TileMapLayerSubEditorPlugin;
	// A square grid's line has the larger distance in cells, a half-offset grid's up to the sum.
	CHECK(RAHTileToolsTestAccess::line_length(Vector2i(0, 0), Vector2i(0, 0), true) == 1);
	CHECK(RAHTileToolsTestAccess::line_length(Vector2i(0, 0), Vector2i(3, -5), true) == 6);
	CHECK(RAHTileToolsTestAccess::line_length(Vector2i(0, 0), Vector2i(3, -5), false) == 9);
	// The extremes cannot overflow: 65535 cells either way, in double.
	const Vector2i low(-32768, -32768);
	const Vector2i high(32767, 32767);
	CHECK(RAHTileToolsTestAccess::line_length(low, high, true) == 65536);
	CHECK(RAHTileToolsTestAccess::line_length(low, high, false) == 131071);
	Vector<Vector2i> corners;
	corners.push_back(low);
	corners.push_back(high);
	const double rect = RAHTileToolsTestAccess::stroke_cells(Tool::BRUSH_RECT, corners, true, 1);
	CHECK(rect == 65536.0 * 65536.0);
	CHECK(!RAHTileToolsTestAccess::check_cells(rect, 65536).is_empty());
	CHECK(reason(RAHTileToolsTestAccess::check_cells(rect, 65536)) == "too_many_cells");
	CHECK(reason(RAHTileToolsTestAccess::check_cells(rect, 4096)) == "too_many_cells");
	CHECK(RAHTileToolsTestAccess::check_cells(65536, 65536).is_empty());
	CHECK(RAHTileToolsTestAccess::check_cells(4096, 4096).is_empty());
	CHECK(!RAHTileToolsTestAccess::check_cells(4097, 4096).is_empty());
	CHECK(!RAHTileToolsTestAccess::check_cells(std::numeric_limits<double>::infinity(), 4096).is_empty());
	// A line, and a paint stroke (its first cell plus one line per motion), each times the brush's cells.
	CHECK(RAHTileToolsTestAccess::stroke_cells(Tool::BRUSH_LINE, corners, true, 1) == 65536);
	CHECK(RAHTileToolsTestAccess::stroke_cells(Tool::BRUSH_LINE, corners, true, 4) == 4 * 65536);
	CHECK(RAHTileToolsTestAccess::stroke_cells(Tool::BRUSH_PAINT, corners, true, 1) == 65537);
	CHECK(!RAHTileToolsTestAccess::check_cells(RAHTileToolsTestAccess::stroke_cells(Tool::BRUSH_PAINT, corners, true, 1), 65536).is_empty());
	Vector<Vector2i> single;
	single.push_back(Vector2i(5, 5));
	CHECK(RAHTileToolsTestAccess::stroke_cells(Tool::BRUSH_PAINT, single, true, 1) == 1);
	CHECK(RAHTileToolsTestAccess::stroke_cells(Tool::BRUSH_PAINT, single, true, 6) == 6);
	CHECK(RAHTileToolsTestAccess::stroke_cells(Tool::BRUSH_RECT, single, true, 1) == 1);
	CHECK(RAHTileToolsTestAccess::stroke_cells(Tool::BRUSH_PAINT, Vector<Vector2i>(), true, 1) == 0);
	// A 4096 point paint stroke along the full diagonal sums its segments.
	Vector<Vector2i> zigzag;
	for (int i = 0; i < 4096; i++) {
		zigzag.push_back(i % 2 == 0 ? low : high);
	}
	CHECK(RAHTileToolsTestAccess::stroke_cells(Tool::BRUSH_PAINT, zigzag, true, 1) == 1 + 4095.0 * 65536.0);

	// A bucket fill is bounded by the used rectangle from an empty cell and by the used cells from a tile.
	CHECK(RAHTileToolsTestAccess::bucket_bound(true, Rect2i(), 0) == 0);
	CHECK(RAHTileToolsTestAccess::bucket_bound(true, Rect2i(0, 0, 10, 5), 2) == 10.0 * 5.0);
	CHECK(RAHTileToolsTestAccess::bucket_bound(false, Rect2i(0, 0, 10, 5), 2) == 2);
	// A sparse layer's empty cell is refused: two cells 60000 apart have a used rectangle of billions of cells.
	const double sparse = RAHTileToolsTestAccess::bucket_bound(true, Rect2i(-30000, 0, 30001, 20001), 2);
	CHECK(sparse > 65536);
	CHECK(!RAHTileToolsTestAccess::check_cells(RAHTileToolsTestAccess::bucket_bound(true, Rect2i(-32768, -32768, 65536, 65536), 2), 65536).is_empty());
	CHECK(RAHTileToolsTestAccess::check_cells(RAHTileToolsTestAccess::bucket_bound(false, Rect2i(-32768, -32768, 65536, 65536), 3), 65536).is_empty()); // A fill from a tile is its used cells.
}

TEST_CASE("[RAH] Cells are compared and listed as the editor stores them, empty cells as null") {
	const TileMapCell empty;
	CHECK(RAHTileToolsTestAccess::cell_variant(empty).get_type() == Variant::NIL);
	const TileMapCell tile(2, Vector2i(3, 4), 5);
	const Dictionary listed = RAHTileToolsTestAccess::cell_variant(tile);
	CHECK(int(listed["source"]) == 2);
	CHECK(Array(listed["atlas_coords"]) == Array{ 3, 4 });
	CHECK(int(listed["alternative"]) == 5);
	CHECK(RAHTileToolsTestAccess::same_cell(tile, TileMapCell(2, Vector2i(3, 4), 5)));
	CHECK(!RAHTileToolsTestAccess::same_cell(tile, TileMapCell(2, Vector2i(3, 4), 6)));
	CHECK(!RAHTileToolsTestAccess::same_cell(tile, TileMapCell(2, Vector2i(4, 3), 5)));
	CHECK(!RAHTileToolsTestAccess::same_cell(tile, TileMapCell(1, Vector2i(3, 4), 5)));
	CHECK(RAHTileToolsTestAccess::same_cell(empty, TileMapCell()));
	CHECK(!RAHTileToolsTestAccess::same_cell(empty, tile));
}

TEST_CASE("[RAH] Read-only, built-in and history helpers do not need the scene tree") {
	CHECK(!RAHTileToolsTestAccess::read_only_in_scene(Ref<Resource>(), "res://a.tscn"));
	Ref<Resource> loose;
	loose.instantiate();
	CHECK(!RAHTileToolsTestAccess::read_only_in_scene(loose, "res://a.tscn"));
	// A resource with no path is built in to whichever scene asks (a TileSet made in the editor and not saved yet).
	CHECK(RAHTileToolsTestAccess::built_in_to(loose, "res://a.tscn"));
	CHECK(!RAHTileToolsTestAccess::built_in_to(Ref<Resource>(), "res://a.tscn"));
	CHECK(RAHTileToolsTestAccess::history_name(EditorUndoRedoManager::GLOBAL_HISTORY) == "global");
	CHECK(RAHTileToolsTestAccess::history_name(3) == "scene");
	CHECK(RAHTileToolsTestAccess::history_name(1) == "scene");
}

TEST_CASE("[RAH] A refused stroke is reported with its reason, the limit and the range") {
	using Plugin = TileMapLayerSubEditorPlugin;
	CHECK(RAHTileToolsTestAccess::stroke_failure(Plugin::BRUSH_STROKE_OK, 65536).is_empty());
	const Dictionary range = RAHTileToolsTestAccess::stroke_failure(Plugin::BRUSH_STROKE_CELL_OUT_OF_RANGE, 65536);
	CHECK(reason(range) == "cell_out_of_range");
	CHECK(code(range) == "bad_argument");
	CHECK(double(Dictionary(range["details"])["min"]) == -32768);
	CHECK(double(Dictionary(range["details"])["max"]) == 32767);
	const Dictionary many = RAHTileToolsTestAccess::stroke_failure(Plugin::BRUSH_STROKE_TOO_MANY_CELLS, 4096);
	CHECK(reason(many) == "too_many_cells");
	CHECK(double(Dictionary(many["details"])["limit"]) == 4096);
	CHECK(code(RAHTileToolsTestAccess::stroke_failure(Plugin::BRUSH_STROKE_NOT_READY, 4096)) == "not_ready");
}

TEST_CASE("[RAH] A node that is not a CanvasItem hides nothing; the CanvasItem rules are checked live") {
	// The CanvasItem, CanvasLayer and Window rules need nodes with a canvas; the differential gate's tile guard suite
	// checks them in the editor (hidden parents and a hidden CanvasLayer, in the active tab and in another one).
	CHECK(RAHTileToolsTestAccess::visible_in_scene(nullptr));
	Node *plain = memnew(Node);
	CHECK(RAHTileToolsTestAccess::visible_in_scene(plain));
	memdelete(plain);
}

} // namespace TestRAHTileTools
