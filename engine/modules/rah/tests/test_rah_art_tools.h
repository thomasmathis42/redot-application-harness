/**************************************************************************/
/*  test_rah_art_tools.h                                                  */
/**************************************************************************/
/*  Redot Application Harness (RAH). MIT License. See LICENSE.            */
/**************************************************************************/

#pragma once

#include "../rah_art_tools.h"
#include "../rah_registry.h"
#include "core/io/image.h"
#include "core/math/math_funcs.h"
#include "core/object/undo_redo.h"
#include "editor/scene/sprite_frames_editor_plugin.h"
#include "scene/2d/sprite_2d.h"
#include "scene/resources/atlas_texture.h"
#include "scene/resources/image_texture.h"
#include "scene/resources/placeholder_textures.h"
#include "scene/resources/sprite_frames.h"
#include "tests/test_macros.h"

struct RAHArtToolsTestAccess {
	using Grid = RAHArtTools::Grid;
	static Dictionary parameters(const Dictionary &p_args, float &r_simplification, int &r_shrink, int &r_grow) { return RAHArtTools::_parameters(p_args, r_simplification, r_shrink, r_grow); }
	static Dictionary kind(const String &p_kind, int &r_menu) { return RAHArtTools::_kind(p_kind, r_menu); }
	static Dictionary animation_name(const Variant &p_name) { return RAHArtTools::_animation_name(p_name); }
	static Dictionary fps(const Variant &p_fps, double &r_fps) { return RAHArtTools::_fps(p_fps, r_fps); }
	static Dictionary sheet(const Variant &p_input, String &r_path, Ref<Texture2D> &r_sheet) { return RAHArtTools::_sheet(p_input, r_path, r_sheet); }
	static Dictionary grid(const Dictionary &p_args, const Size2i &p_texture, Grid &r_grid) { return RAHArtTools::_grid(p_args, p_texture, r_grid); }
	static Dictionary cells(const Variant &p_cells, const Size2i &p_count, Vector<int> &r_cells) { return RAHArtTools::_cells(p_cells, p_count, r_cells); }
	static Dictionary order(const String &p_order, int &r_order) { return RAHArtTools::_order(p_order, r_order); }
	static Rect2 cell_region(const Grid &p_grid, int p_cell) { return RAHArtTools::_cell_region(p_grid, p_cell); }
	static bool protected_path(const String &p_path) { return RAHArtTools::_protected_path(p_path); }
	static Rect2i frame_rect(const Sprite2D *p_sprite, const Ref<Image> &p_image) { return RAHArtTools::_frame_rect(p_sprite, p_image); }
	static Dictionary problem(int p_menu, const Sprite2DEditor::ArtGeometry &p_geometry) { return RAHArtTools::_problem(p_menu, p_geometry); }
	static String problem_text(int p_menu) { return RAHArtTools::_problem_text(p_menu); }
};

namespace TestRAHArtTools {

static String reason(const Dictionary &p_failure) {
	return Dictionary(p_failure["details"]).get("reason", "");
}

static Dictionary args(const Dictionary &p_extra = Dictionary()) {
	Dictionary result;
	for (const Variant &key : p_extra.keys()) {
		result[key] = p_extra[key];
	}
	return result;
}

// An RGBA8 image with fully opaque squares on a transparent ground.
static Ref<Image> image_with(int p_width, int p_height, const Vector<Rect2i> &p_squares) {
	Ref<Image> image = Image::create_empty(p_width, p_height, false, Image::FORMAT_RGBA8);
	image->fill(Color(0, 0, 0, 0));
	for (const Rect2i &square : p_squares) {
		for (int y = square.position.y; y < square.position.y + square.size.y; y++) {
			for (int x = square.position.x; x < square.position.x + square.size.x; x++) {
				image->set_pixel(x, y, Color(1, 0.5, 0.25, 1));
			}
		}
	}
	return image;
}

static Sprite2D *sprite_with(const Ref<Image> &p_image) {
	Sprite2D *sprite = memnew(Sprite2D);
	sprite->set_texture(ImageTexture::create_from_image(p_image));
	return sprite;
}

TEST_CASE("[RAH] Art tool descriptors are strict, read-only where they only read, and offer every context") {
	RAHRegistry registry;
	RAHArtTools tools;
	tools.register_tools(&registry);
	const char *names[] = { "sprite_art_preview", "sprite_art_create_sibling", "sprite_art_convert", "sprite_frames_info", "sprite_frames_add_from_sheet", "sprite_frames_animation_add", "sprite_frames_animation_set" };
	for (const char *raw : names) {
		const String name = raw;
		REQUIRE(registry.has_tool(name));
		const Dictionary descriptor = registry.get_tool_descriptor(name);
		const Dictionary annotations = descriptor["annotations"];
		const bool read_only = name == "sprite_art_preview" || name == "sprite_frames_info";
		CHECK(bool(annotations["readOnlyHint"]) == read_only);
		CHECK(bool(annotations["idempotentHint"]) == read_only);
		CHECK(bool(annotations["destructiveHint"]) == (name == "sprite_art_convert"));
		CHECK(bool(annotations["openWorldHint"]) == false);
		const Array contexts = descriptor["contexts"];
		CHECK(contexts.has("data"));
		CHECK(contexts.has("gpu"));
		CHECK(contexts.has("live"));
		// Nothing is optional that the call cannot do without, and an undeclared argument is refused.
		CHECK(bool(registry.call_tool(name, Dictionary())["protocol_error"]));
		Dictionary extra;
		extra["scene"] = "res://main.tscn";
		extra["node"] = "Sprite";
		extra["extra"] = true;
		CHECK(bool(registry.call_tool(name, extra)["protocol_error"]));
	}
	Dictionary preview;
	preview["scene"] = "res://main.tscn";
	preview["node"] = "Sprite";
	preview["kind"] = "triangle";
	CHECK(bool(registry.call_tool("sprite_art_preview", preview)["protocol_error"]));
	preview["kind"] = "mesh_2d";
	preview["shrink"] = 1.5;
	CHECK(bool(registry.call_tool("sprite_art_preview", preview)["protocol_error"])); // shrink is an integer.
	Dictionary sibling;
	sibling["scene"] = "res://main.tscn";
	sibling["node"] = "Sprite";
	sibling["kind"] = "polygon_2d";
	CHECK(bool(registry.call_tool("sprite_art_create_sibling", sibling)["protocol_error"])); // Siblings only.
	Dictionary convert = sibling.duplicate();
	convert["kind"] = "collision_polygon";
	CHECK(bool(registry.call_tool("sprite_art_convert", convert)["protocol_error"])); // Conversions only.
	Dictionary sheet;
	sheet["scene"] = "res://main.tscn";
	sheet["node"] = "Walker";
	sheet["animation"] = "walk";
	sheet["sheet"] = "res://sheet.png";
	sheet["h"] = 4;
	CHECK(bool(registry.call_tool("sprite_frames_add_from_sheet", sheet)["protocol_error"])); // v is required.
	sheet["v"] = 2;
	sheet["order"] = "diagonal";
	CHECK(bool(registry.call_tool("sprite_frames_add_from_sheet", sheet)["protocol_error"]));
	sheet["order"] = "lr_tb";
	sheet["cells"] = Array{ "a" };
	CHECK(bool(registry.call_tool("sprite_frames_add_from_sheet", sheet)["protocol_error"]));
	sheet["cells"] = Array{ 0, 1 };
	sheet["frame_size"] = Array{ "a", "b" };
	CHECK(bool(registry.call_tool("sprite_frames_add_from_sheet", sheet)["protocol_error"]));
}

TEST_CASE("[RAH] Sheet frames are ordered by all nine Frame Order modes, as the dialog sorts them") {
	// A 3 x 2 grid, cell index = 3 * y + x:   0 1 2
	//                                         3 4 5
	HashMap<int, int> all;
	for (int i = 0; i < 6; i++) {
		all.insert(i, i);
	}
	const Size2i count(3, 2);
	struct Case {
		int order;
		Vector<int> cells;
	};
	const Case cases[] = {
		{ SpriteFramesEditor::FRAME_ORDER_SELECTION, { 0, 1, 2, 3, 4, 5 } },
		{ SpriteFramesEditor::FRAME_ORDER_LEFT_RIGHT_TOP_BOTTOM, { 0, 1, 2, 3, 4, 5 } },
		{ SpriteFramesEditor::FRAME_ORDER_LEFT_RIGHT_BOTTOM_TOP, { 3, 4, 5, 0, 1, 2 } },
		{ SpriteFramesEditor::FRAME_ORDER_RIGHT_LEFT_TOP_BOTTOM, { 2, 1, 0, 5, 4, 3 } },
		{ SpriteFramesEditor::FRAME_ORDER_RIGHT_LEFT_BOTTOM_TOP, { 5, 4, 3, 2, 1, 0 } },
		{ SpriteFramesEditor::FRAME_ORDER_TOP_BOTTOM_LEFT_RIGHT, { 0, 3, 1, 4, 2, 5 } },
		{ SpriteFramesEditor::FRAME_ORDER_TOP_BOTTOM_RIGHT_LEFT, { 2, 5, 1, 4, 0, 3 } },
		{ SpriteFramesEditor::FRAME_ORDER_BOTTOM_TOP_LEFT_RIGHT, { 3, 0, 4, 1, 5, 2 } },
		{ SpriteFramesEditor::FRAME_ORDER_BOTTOM_TOP_RIGHT_LEFT, { 5, 2, 4, 1, 3, 0 } },
	};
	for (const Case &entry : cases) {
		const Vector<Pair<int, int>> ordered = SpriteFramesEditor::sort_sheet_frames(all, count, entry.order);
		REQUIRE(ordered.size() == 6);
		for (int i = 0; i < 6; i++) {
			CHECK_MESSAGE(ordered[i].second == entry.cells[i], "order ", entry.order, " position ", i);
		}
	}
	// As Selected follows the order of the clicks, not the indices.
	HashMap<int, int> clicked;
	clicked.insert(4, 0);
	clicked.insert(0, 1);
	clicked.insert(5, 2);
	clicked.insert(1, 3);
	Vector<Pair<int, int>> ordered = SpriteFramesEditor::sort_sheet_frames(clicked, count, SpriteFramesEditor::FRAME_ORDER_SELECTION);
	REQUIRE(ordered.size() == 4);
	CHECK(ordered[0].second == 4);
	CHECK(ordered[1].second == 0);
	CHECK(ordered[2].second == 5);
	CHECK(ordered[3].second == 1);
	// A sorted mode ignores the clicks and keeps only the chosen cells.
	ordered = SpriteFramesEditor::sort_sheet_frames(clicked, count, SpriteFramesEditor::FRAME_ORDER_RIGHT_LEFT_BOTTOM_TOP);
	REQUIRE(ordered.size() == 4);
	CHECK(ordered[0].second == 5);
	CHECK(ordered[1].second == 4);
	CHECK(ordered[2].second == 1);
	CHECK(ordered[3].second == 0);
	CHECK(SpriteFramesEditor::sort_sheet_frames(HashMap<int, int>(), count, SpriteFramesEditor::FRAME_ORDER_SELECTION).is_empty());
}

TEST_CASE("[RAH] Order names map to the dialog's Frame Order values") {
	const char *names[] = { "selection", "lr_tb", "lr_bt", "rl_tb", "rl_bt", "tb_lr", "tb_rl", "bt_lr", "bt_rl" };
	for (int i = 0; i < 9; i++) {
		int order = -1;
		CHECK(RAHArtToolsTestAccess::order(names[i], order).is_empty());
		CHECK(order == i);
	}
	int order = -1;
	CHECK(reason(RAHArtToolsTestAccess::order("diagonal", order)) == "order");
}

TEST_CASE("[RAH] The slicing grid follows the dialog's frame-count mode and stays inside the texture") {
	RAHArtToolsTestAccess::Grid grid;
	// 64 x 32 in 4 x 2 frames: 16 x 16 each.
	Dictionary a = args();
	a["h"] = 4;
	a["v"] = 2;
	CHECK(RAHArtToolsTestAccess::grid(a, Size2i(64, 32), grid).is_empty());
	CHECK(grid.size == Size2i(16, 16));
	CHECK(grid.offset == Size2i(0, 0));
	CHECK(grid.separation == Size2i(0, 0));
	CHECK(RAHArtToolsTestAccess::cell_region(grid, 0) == Rect2(0, 0, 16, 16));
	CHECK(RAHArtToolsTestAccess::cell_region(grid, 5) == Rect2(16, 16, 16, 16));
	CHECK(RAHArtToolsTestAccess::cell_region(grid, 7) == Rect2(48, 16, 16, 16));

	// Offset and separation: 68 x 36, offset (4, 2), separation (2, 2). The frame is (68 - 4 - 2 * 3) / 4 = 14 wide
	// (integer division, as the dialog) and (36 - 2 - 2) / 2 = 16 tall.
	a["offset"] = Array{ 4, 2 };
	a["separation"] = Array{ 2, 2 };
	CHECK(RAHArtToolsTestAccess::grid(a, Size2i(68, 36), grid).is_empty());
	CHECK(grid.size == Size2i(14, 16));
	CHECK(RAHArtToolsTestAccess::cell_region(grid, 0) == Rect2(4, 2, 14, 16));
	CHECK(RAHArtToolsTestAccess::cell_region(grid, 1) == Rect2(20, 2, 14, 16));
	CHECK(RAHArtToolsTestAccess::cell_region(grid, 4) == Rect2(4, 20, 14, 16));
	CHECK(RAHArtToolsTestAccess::cell_region(grid, 7) == Rect2(52, 20, 14, 16));
	// An explicit frame size must fit: 4 * 15 + 3 * 2 + 4 = 70 > 68.
	a["frame_size"] = Array{ 15, 16 };
	CHECK(reason(RAHArtToolsTestAccess::grid(a, Size2i(68, 36), grid)) == "grid_out_of_bounds");
	a["frame_size"] = Array{ 14, 16 };
	CHECK(RAHArtToolsTestAccess::grid(a, Size2i(68, 36), grid).is_empty());
	CHECK(grid.size == Size2i(14, 16));
	// Separation too wide for a one-pixel frame.
	a.erase("frame_size");
	a["separation"] = Array{ 30, 2 };
	CHECK(reason(RAHArtToolsTestAccess::grid(a, Size2i(68, 36), grid)) == "grid_out_of_bounds");
	// More frames than pixels leaves no frame at all.
	Dictionary many = args();
	many["h"] = 128;
	many["v"] = 1;
	CHECK(reason(RAHArtToolsTestAccess::grid(many, Size2i(64, 32), grid)) == "grid_out_of_bounds");
	many["h"] = 64;
	CHECK(RAHArtToolsTestAccess::grid(many, Size2i(64, 32), grid).is_empty());
	CHECK(grid.size == Size2i(1, 32));
}

TEST_CASE("[RAH] Grid values are validated against the dialog's limits, with a reason") {
	RAHArtToolsTestAccess::Grid grid;
	const Size2i texture(64, 32);
	Dictionary a = args();
	a["h"] = 4;
	CHECK_FALSE(RAHArtToolsTestAccess::grid(a, texture, grid).is_empty()); // v is missing.
	a["v"] = 2;
	CHECK(RAHArtToolsTestAccess::grid(a, texture, grid).is_empty());
	a["h"] = 0;
	CHECK(reason(RAHArtToolsTestAccess::grid(a, texture, grid)) == "range");
	a["h"] = 129;
	CHECK(reason(RAHArtToolsTestAccess::grid(a, texture, grid)) == "range");
	a["h"] = 2.5;
	CHECK(reason(RAHArtToolsTestAccess::grid(a, texture, grid)) == "step");
	a["h"] = Math::INF;
	CHECK(reason(RAHArtToolsTestAccess::grid(a, texture, grid)) == "not_finite");
	a["h"] = 4;
	a["v"] = -1;
	CHECK(reason(RAHArtToolsTestAccess::grid(a, texture, grid)) == "range");
	a["v"] = 2;
	a["separation"] = Array{ -1, 0 };
	CHECK(reason(RAHArtToolsTestAccess::grid(a, texture, grid)) == "range");
	a["separation"] = Array{ 0.5, 0 };
	CHECK(reason(RAHArtToolsTestAccess::grid(a, texture, grid)) == "step");
	a["separation"] = Array{ 0 };
	CHECK_FALSE(RAHArtToolsTestAccess::grid(a, texture, grid).is_empty());
	a.erase("separation");
	a["offset"] = Array{ 0, -4 };
	CHECK(reason(RAHArtToolsTestAccess::grid(a, texture, grid)) == "range");
	a["offset"] = Array{ 62, 0 }; // Four frames cannot start 62 pixels into 64.
	CHECK(reason(RAHArtToolsTestAccess::grid(a, texture, grid)) == "grid_out_of_bounds");
	a.erase("offset");
	a["frame_size"] = Array{ 0, 16 };
	CHECK(reason(RAHArtToolsTestAccess::grid(a, texture, grid)) == "range");
	a["frame_size"] = Array{ 16, 16 };
	CHECK(RAHArtToolsTestAccess::grid(a, texture, grid).is_empty());
	// A frame larger than the grid needs is allowed to leave room at the right and bottom.
	a["frame_size"] = Array{ 8, 8 };
	CHECK(RAHArtToolsTestAccess::grid(a, texture, grid).is_empty());
}

TEST_CASE("[RAH] Cells are unique indices of the grid, in selection order, and absent means every cell") {
	Vector<int> cells;
	const Size2i count(4, 2);
	CHECK(RAHArtToolsTestAccess::cells(Variant(), count, cells).is_empty());
	REQUIRE(cells.size() == 8);
	for (int i = 0; i < 8; i++) {
		CHECK(cells[i] == i);
	}
	CHECK(RAHArtToolsTestAccess::cells(Array{ 5, 0, 7 }, count, cells).is_empty());
	REQUIRE(cells.size() == 3);
	CHECK(cells[0] == 5);
	CHECK(cells[1] == 0);
	CHECK(cells[2] == 7);
	// A whole number written as a float is accepted, as the schema's integer does.
	CHECK(RAHArtToolsTestAccess::cells(Array{ 2.0 }, count, cells).is_empty());
	CHECK(cells[0] == 2);
	CHECK(reason(RAHArtToolsTestAccess::cells(Array{ 8 }, count, cells)) == "cell_out_of_range");
	CHECK(reason(RAHArtToolsTestAccess::cells(Array{ -1 }, count, cells)) == "cell_out_of_range");
	CHECK(reason(RAHArtToolsTestAccess::cells(Array{ 3, 1, 3 }, count, cells)) == "duplicate_cell");
	CHECK(reason(RAHArtToolsTestAccess::cells(Array(), count, cells)) == "no_cells");
	CHECK_FALSE(RAHArtToolsTestAccess::cells(Array{ 1.5 }, count, cells).is_empty());
	CHECK_FALSE(RAHArtToolsTestAccess::cells(Array{ "1" }, count, cells).is_empty());
	CHECK_FALSE(RAHArtToolsTestAccess::cells("all", count, cells).is_empty());
	CHECK(cells.is_empty());
}

// A JSON number can be far beyond int64 (1e30); converting it before the range check would be undefined. The
// range is judged in double, and the refusal names the value without an integer conversion.
TEST_CASE("[RAH] A cell far outside the integer range is refused without a conversion, as NaN and infinity are") {
	Vector<int> cells;
	const Size2i count(4, 2);
	for (const double huge : { 1e30, -1e30, 1e300, -1e300, 9.3e18, -9.3e18, 9e15, 4503599627370496.0 }) {
		Dictionary failure = RAHArtToolsTestAccess::cells(Array{ huge }, count, cells);
		CHECK_MESSAGE(reason(failure) == "cell_out_of_range", "cell ", huge);
		CHECK_MESSAGE(String(failure["message"]).begins_with("cell "), "cell ", huge);
		CHECK_MESSAGE(String(failure["message"]).contains("lies outside the grid (0 to 7)"), "cell ", huge);
		CHECK(cells.is_empty());
	}
	// The message of one that fits an integer keeps the integer; one that does not is in scientific notation.
	CHECK(String(RAHArtToolsTestAccess::cells(Array{ -1 }, count, cells)["message"]).begins_with("cell -1 lies outside"));
	CHECK(String(RAHArtToolsTestAccess::cells(Array{ 100 }, count, cells)["message"]).begins_with("cell 100 lies outside"));
	CHECK(String(RAHArtToolsTestAccess::cells(Array{ 1e30 }, count, cells)["message"]).contains("e+30"));
	CHECK(String(RAHArtToolsTestAccess::cells(Array{ -1e30 }, count, cells)["message"]).begins_with("cell -1"));
	// A large integer variant (int64) is judged the same way.
	CHECK(reason(RAHArtToolsTestAccess::cells(Array{ int64_t(9007199254740993) }, count, cells)) == "cell_out_of_range");
	CHECK(reason(RAHArtToolsTestAccess::cells(Array{ INT64_MIN }, count, cells)) == "cell_out_of_range");
	// Not a whole number at all: NaN and the infinities are not cell indices.
	for (const double bad : { Math::NaN, Math::INF, -Math::INF }) {
		Dictionary failure = RAHArtToolsTestAccess::cells(Array{ bad }, count, cells);
		CHECK_FALSE(failure.is_empty());
		CHECK(String(Dictionary(failure["details"])["code"]) == "bad_argument");
		CHECK(String(failure["message"]) == "cells must hold whole numbers");
		CHECK(cells.is_empty());
	}
	// A valid cell after an invalid one never reaches the list.
	CHECK_FALSE(RAHArtToolsTestAccess::cells(Array{ 0, 1e30 }, count, cells).is_empty());
}

TEST_CASE("[RAH] Cell regions are unique, cover the grid and stay inside the texture") {
	RAHArtToolsTestAccess::Grid grid;
	Dictionary a = args();
	a["h"] = 5;
	a["v"] = 3;
	a["offset"] = Array{ 3, 1 };
	a["separation"] = Array{ 1, 2 };
	const Size2i texture(70, 50);
	REQUIRE(RAHArtToolsTestAccess::grid(a, texture, grid).is_empty());
	Vector<Rect2> regions;
	for (int i = 0; i < 15; i++) {
		const Rect2 region = RAHArtToolsTestAccess::cell_region(grid, i);
		CHECK(region.size == Vector2(grid.size));
		CHECK(region.position.x >= 3);
		CHECK(region.position.y >= 1);
		CHECK(region.position.x + region.size.x <= texture.x);
		CHECK(region.position.y + region.size.y <= texture.y);
		CHECK_FALSE(regions.has(region));
		for (const Rect2 &other : regions) {
			CHECK_FALSE(region.intersects(other));
		}
		regions.push_back(region);
	}
}

TEST_CASE("[RAH] Sprite art parameters follow the dialog's ranges and steps, with the constructor values as defaults") {
	float simplification = 0;
	int shrink = -1;
	int grow = -1;
	CHECK(RAHArtToolsTestAccess::parameters(Dictionary(), simplification, shrink, grow).is_empty());
	CHECK(simplification == 2.0f);
	CHECK(shrink == 0);
	CHECK(grow == 2);

	Dictionary a;
	a["simplification"] = 0.01;
	CHECK(RAHArtToolsTestAccess::parameters(a, simplification, shrink, grow).is_empty());
	CHECK(simplification == 0.01f);
	a["simplification"] = 10;
	CHECK(RAHArtToolsTestAccess::parameters(a, simplification, shrink, grow).is_empty());
	CHECK(simplification == 10.0f);
	a["simplification"] = 2.35;
	CHECK(RAHArtToolsTestAccess::parameters(a, simplification, shrink, grow).is_empty());
	CHECK(Math::is_equal_approx(simplification, 2.35f));
	a["simplification"] = 0.005;
	CHECK(reason(RAHArtToolsTestAccess::parameters(a, simplification, shrink, grow)) == "range");
	a["simplification"] = 0;
	CHECK(reason(RAHArtToolsTestAccess::parameters(a, simplification, shrink, grow)) == "range");
	a["simplification"] = 10.01;
	CHECK(reason(RAHArtToolsTestAccess::parameters(a, simplification, shrink, grow)) == "range");
	a["simplification"] = 2.355;
	CHECK(reason(RAHArtToolsTestAccess::parameters(a, simplification, shrink, grow)) == "step");
	a["simplification"] = Math::NaN;
	CHECK(reason(RAHArtToolsTestAccess::parameters(a, simplification, shrink, grow)) == "not_finite");
	a.erase("simplification");

	a["shrink"] = 10;
	a["grow"] = 0;
	CHECK(RAHArtToolsTestAccess::parameters(a, simplification, shrink, grow).is_empty());
	CHECK(shrink == 10);
	CHECK(grow == 0);
	a["shrink"] = 11;
	CHECK(reason(RAHArtToolsTestAccess::parameters(a, simplification, shrink, grow)) == "range");
	a["shrink"] = -1;
	CHECK(reason(RAHArtToolsTestAccess::parameters(a, simplification, shrink, grow)) == "range");
	a["shrink"] = 1.5;
	CHECK(reason(RAHArtToolsTestAccess::parameters(a, simplification, shrink, grow)) == "step");
	a["shrink"] = 1;
	a["grow"] = 10.5;
	CHECK(reason(RAHArtToolsTestAccess::parameters(a, simplification, shrink, grow)) == "range");
	a["grow"] = 3.25;
	CHECK(reason(RAHArtToolsTestAccess::parameters(a, simplification, shrink, grow)) == "step");
	a["grow"] = Math::INF;
	CHECK(reason(RAHArtToolsTestAccess::parameters(a, simplification, shrink, grow)) == "not_finite");
}

TEST_CASE("[RAH] Sprite art kinds map to the editor's commands") {
	int menu = -1;
	CHECK(RAHArtToolsTestAccess::kind("collision_polygon", menu).is_empty());
	CHECK(menu == Sprite2DEditor::MENU_OPTION_CREATE_COLLISION_POLY_2D);
	CHECK(RAHArtToolsTestAccess::kind("light_occluder", menu).is_empty());
	CHECK(menu == Sprite2DEditor::MENU_OPTION_CREATE_LIGHT_OCCLUDER_2D);
	CHECK(RAHArtToolsTestAccess::kind("polygon_2d", menu).is_empty());
	CHECK(menu == Sprite2DEditor::MENU_OPTION_CONVERT_TO_POLYGON_2D);
	CHECK(RAHArtToolsTestAccess::kind("mesh_2d", menu).is_empty());
	CHECK(menu == Sprite2DEditor::MENU_OPTION_CONVERT_TO_MESH_2D);
	CHECK(reason(RAHArtToolsTestAccess::kind("sprite", menu)) == "kind");
}

TEST_CASE("[RAH] Animation names are refused where the editor would silently rewrite them") {
	CHECK(RAHArtToolsTestAccess::animation_name("walk").is_empty());
	CHECK(RAHArtToolsTestAccess::animation_name("walk left 2").is_empty());
	CHECK(RAHArtToolsTestAccess::animation_name(StringName("run")).is_empty());
	CHECK(reason(RAHArtToolsTestAccess::animation_name("")) == "bad_name");
	CHECK(reason(RAHArtToolsTestAccess::animation_name("a/b")) == "bad_name");
	CHECK(reason(RAHArtToolsTestAccess::animation_name("a,b")) == "bad_name");
	CHECK(reason(RAHArtToolsTestAccess::animation_name("/")) == "bad_name");
	CHECK(reason(RAHArtToolsTestAccess::animation_name(",")) == "bad_name");
	CHECK_FALSE(RAHArtToolsTestAccess::animation_name(5).is_empty());
}

TEST_CASE("[RAH] Animation speed follows the editor's range and step") {
	double fps = -1;
	CHECK(RAHArtToolsTestAccess::fps(0, fps).is_empty());
	CHECK(fps == 0.0);
	CHECK(RAHArtToolsTestAccess::fps(120, fps).is_empty());
	CHECK(fps == 120.0);
	CHECK(RAHArtToolsTestAccess::fps(12.5, fps).is_empty());
	CHECK(fps == 12.5);
	CHECK(RAHArtToolsTestAccess::fps(0.01, fps).is_empty());
	CHECK(Math::is_equal_approx(fps, 0.01));
	CHECK(reason(RAHArtToolsTestAccess::fps(120.01, fps)) == "range");
	CHECK(reason(RAHArtToolsTestAccess::fps(-0.01, fps)) == "range");
	CHECK(reason(RAHArtToolsTestAccess::fps(12.345, fps)) == "step");
	CHECK(reason(RAHArtToolsTestAccess::fps(Math::INF, fps)) == "not_finite");
	CHECK(reason(RAHArtToolsTestAccess::fps(Math::NaN, fps)) == "not_finite");
	CHECK(reason(RAHArtToolsTestAccess::fps("12", fps)) == "not_finite");
}

TEST_CASE("[RAH] Sheet paths are project texture files, never sub-resources or protected paths") {
	String path;
	Ref<Texture2D> sheet;
	CHECK_FALSE(RAHArtToolsTestAccess::sheet(5, path, sheet).is_empty());
	CHECK_FALSE(RAHArtToolsTestAccess::sheet("sheet.png", path, sheet).is_empty());
	CHECK_FALSE(RAHArtToolsTestAccess::sheet("res://scene.tscn::AtlasTexture_1", path, sheet).is_empty());
	CHECK_FALSE(RAHArtToolsTestAccess::sheet("res://../outside.png", path, sheet).is_empty());
	CHECK_FALSE(RAHArtToolsTestAccess::sheet("res://.godot/imported/x.png", path, sheet).is_empty());
	CHECK_FALSE(RAHArtToolsTestAccess::sheet("res://no_such_sheet_file.png", path, sheet).is_empty());
	CHECK(sheet.is_null());
	CHECK(RAHArtToolsTestAccess::protected_path("res://project.godot"));
	CHECK(RAHArtToolsTestAccess::protected_path("res://addons/rah_bridge/plugin.cfg"));
	CHECK(RAHArtToolsTestAccess::protected_path("res://addons/RAH_Bridge"));
	CHECK_FALSE(RAHArtToolsTestAccess::protected_path("res://addons/rah_bridge_extra/a.png"));
	CHECK_FALSE(RAHArtToolsTestAccess::protected_path("res://art/sheet.png"));
}

TEST_CASE("[SceneTree][RAH] A placeholder texture hands out no image, which the stock Auto Slice and trace code dereference (E37)") {
	// E37's premise: a texture without pixels hands out no image, which the editor's Auto Slice and trace
	// commands dereference. RAH checks for it first (image_unavailable).
	Ref<PlaceholderTexture2D> placeholder;
	placeholder.instantiate();
	placeholder->set_size(Size2(16, 16));
	const Ref<Image> image = placeholder->get_image();
	CHECK(image.is_null());
	CHECK(placeholder->get_width() == 16);
}

TEST_CASE("[SceneTree][RAH] An image texture hands out its image") {
	const Ref<ImageTexture> texture = ImageTexture::create_from_image(image_with(8, 8, Vector<Rect2i>{ Rect2i(2, 2, 4, 4) }));
	REQUIRE(texture.is_valid());
	const Ref<Image> image = texture->get_image();
	REQUIRE(image.is_valid());
	CHECK_FALSE(image->is_empty());
}

TEST_CASE("[SceneTree][RAH] Tracing a square gives one polygon, honoring the sprite's flip, offset and centering") {
	Sprite2D *sprite = sprite_with(image_with(16, 16, Vector<Rect2i>{ Rect2i(4, 4, 8, 4) }));
	Sprite2DEditor::ArtGeometry geometry;
	REQUIRE(Sprite2DEditor::compute_art_geometry(sprite, Sprite2DEditor::MENU_OPTION_CREATE_COLLISION_POLY_2D, 2.0f, 0, 0, geometry) == OK);
	CHECK(geometry.rect == Rect2(0, 0, 16, 16));
	REQUIRE(geometry.computed_outline_lines.size() == 1);
	REQUIRE(geometry.outline_lines.size() == 1);
	CHECK(RAHArtToolsTestAccess::problem(Sprite2DEditor::MENU_OPTION_CREATE_COLLISION_POLY_2D, geometry).is_empty());
	const Vector<Vector2> &local = geometry.computed_outline_lines[0];
	const Vector<Vector2> &texture_space = geometry.outline_lines[0];
	REQUIRE(local.size() >= 4);
	REQUIRE(local.size() == texture_space.size());
	// Centered (the default): node coordinates are texture pixels minus half the frame.
	for (int i = 0; i < local.size(); i++) {
		CHECK(local[i].is_equal_approx(texture_space[i] - Vector2(8, 8)));
	}
	// An offset moves a sibling's polygon (it is baked in), but not a Polygon2D's (which has its own offset).
	sprite->set_offset(Vector2(10, 20));
	Sprite2DEditor::ArtGeometry offset_collision;
	REQUIRE(Sprite2DEditor::compute_art_geometry(sprite, Sprite2DEditor::MENU_OPTION_CREATE_COLLISION_POLY_2D, 2.0f, 0, 0, offset_collision) == OK);
	Sprite2DEditor::ArtGeometry offset_polygon;
	REQUIRE(Sprite2DEditor::compute_art_geometry(sprite, Sprite2DEditor::MENU_OPTION_CONVERT_TO_POLYGON_2D, 2.0f, 0, 0, offset_polygon) == OK);
	REQUIRE(offset_collision.computed_outline_lines.size() == 1);
	REQUIRE(offset_polygon.computed_outline_lines.size() == 1);
	for (int i = 0; i < local.size(); i++) {
		CHECK(offset_collision.computed_outline_lines[0][i].is_equal_approx(local[i] + Vector2(10, 20)));
		CHECK(offset_polygon.computed_outline_lines[0][i].is_equal_approx(local[i]));
	}
	// Not centered: the polygon stays in texture coordinates; flip_h mirrors it inside the frame.
	sprite->set_offset(Vector2());
	sprite->set_centered(false);
	Sprite2DEditor::ArtGeometry plain;
	REQUIRE(Sprite2DEditor::compute_art_geometry(sprite, Sprite2DEditor::MENU_OPTION_CREATE_COLLISION_POLY_2D, 2.0f, 0, 0, plain) == OK);
	sprite->set_flip_h(true);
	Sprite2DEditor::ArtGeometry flipped;
	REQUIRE(Sprite2DEditor::compute_art_geometry(sprite, Sprite2DEditor::MENU_OPTION_CREATE_COLLISION_POLY_2D, 2.0f, 0, 0, flipped) == OK);
	REQUIRE(plain.computed_outline_lines.size() == 1);
	REQUIRE(flipped.computed_outline_lines.size() == 1);
	for (int i = 0; i < plain.computed_outline_lines[0].size(); i++) {
		CHECK(flipped.computed_outline_lines[0][i].is_equal_approx(Vector2(16 - plain.computed_outline_lines[0][i].x, plain.computed_outline_lines[0][i].y)));
	}
	memdelete(sprite);
}

TEST_CASE("[SceneTree][RAH] Two islands trace two polygons, which the editor would create with two undo steps (E35)") {
	Sprite2D *sprite = sprite_with(image_with(32, 16, Vector<Rect2i>{ Rect2i(2, 2, 8, 8), Rect2i(20, 4, 8, 8) }));
	Sprite2DEditor::ArtGeometry geometry;
	REQUIRE(Sprite2DEditor::compute_art_geometry(sprite, Sprite2DEditor::MENU_OPTION_CREATE_LIGHT_OCCLUDER_2D, 2.0f, 0, 0, geometry) == OK);
	// One stock action per polygon: the editor's loop opens and commits an action for each of them.
	CHECK(geometry.computed_outline_lines.size() == 2);
	CHECK(RAHArtToolsTestAccess::problem(Sprite2DEditor::MENU_OPTION_CREATE_LIGHT_OCCLUDER_2D, geometry).is_empty());
	// A mesh traces both islands into one vertex list.
	Sprite2DEditor::ArtGeometry mesh;
	REQUIRE(Sprite2DEditor::compute_art_geometry(sprite, Sprite2DEditor::MENU_OPTION_CONVERT_TO_MESH_2D, 2.0f, 0, 0, mesh) == OK);
	CHECK(mesh.computed_vertices.size() >= 8);
	CHECK(mesh.computed_indices.size() >= 12);
	CHECK(mesh.computed_indices.size() % 3 == 0);
	CHECK(mesh.computed_uv.size() == mesh.computed_vertices.size());
	CHECK(RAHArtToolsTestAccess::problem(Sprite2DEditor::MENU_OPTION_CONVERT_TO_MESH_2D, mesh).is_empty());
	memdelete(sprite);
}

TEST_CASE("[SceneTree][RAH] Shrink removes thin art, grow merges islands, an empty image traces nothing") {
	// A 2 pixel wide bar disappears when shrunk by 2 pixels.
	Sprite2D *sprite = sprite_with(image_with(16, 16, Vector<Rect2i>{ Rect2i(4, 4, 2, 8) }));
	Sprite2DEditor::ArtGeometry geometry;
	REQUIRE(Sprite2DEditor::compute_art_geometry(sprite, Sprite2DEditor::MENU_OPTION_CREATE_COLLISION_POLY_2D, 2.0f, 0, 0, geometry) == OK);
	CHECK(geometry.computed_outline_lines.size() == 1);
	REQUIRE(Sprite2DEditor::compute_art_geometry(sprite, Sprite2DEditor::MENU_OPTION_CREATE_COLLISION_POLY_2D, 2.0f, 2, 0, geometry) == OK);
	CHECK(geometry.computed_outline_lines.is_empty());
	const Dictionary problem = RAHArtToolsTestAccess::problem(Sprite2DEditor::MENU_OPTION_CREATE_COLLISION_POLY_2D, geometry);
	CHECK(reason(problem) == "invalid_geometry");
	CHECK(String(problem["message"]) == RAHArtToolsTestAccess::problem_text(Sprite2DEditor::MENU_OPTION_CREATE_COLLISION_POLY_2D));
	memdelete(sprite);

	// Islands three pixels apart become one after a grow of two pixels.
	sprite = sprite_with(image_with(32, 16, Vector<Rect2i>{ Rect2i(2, 4, 8, 8), Rect2i(13, 4, 8, 8) }));
	REQUIRE(Sprite2DEditor::compute_art_geometry(sprite, Sprite2DEditor::MENU_OPTION_CREATE_COLLISION_POLY_2D, 2.0f, 0, 0, geometry) == OK);
	CHECK(geometry.computed_outline_lines.size() == 2);
	REQUIRE(Sprite2DEditor::compute_art_geometry(sprite, Sprite2DEditor::MENU_OPTION_CREATE_COLLISION_POLY_2D, 2.0f, 0, 2, geometry) == OK);
	CHECK(geometry.computed_outline_lines.size() == 1);
	memdelete(sprite);

	// Nothing opaque: each command's own stock text, and an unsuccessful mesh.
	sprite = sprite_with(image_with(16, 16, Vector<Rect2i>()));
	const int menus[] = { Sprite2DEditor::MENU_OPTION_CONVERT_TO_MESH_2D, Sprite2DEditor::MENU_OPTION_CONVERT_TO_POLYGON_2D, Sprite2DEditor::MENU_OPTION_CREATE_COLLISION_POLY_2D, Sprite2DEditor::MENU_OPTION_CREATE_LIGHT_OCCLUDER_2D };
	for (const int menu : menus) {
		REQUIRE(Sprite2DEditor::compute_art_geometry(sprite, Sprite2DEditor::Menu(menu), 2.0f, 0, 2, geometry) == OK);
		const Dictionary empty = RAHArtToolsTestAccess::problem(menu, geometry);
		CHECK(reason(empty) == "invalid_geometry");
		CHECK(String(empty["message"]).begins_with("Invalid geometry, can't "));
	}
	memdelete(sprite);
}

TEST_CASE("[RAH] A mesh with fewer than three vertices cannot be created") {
	Sprite2DEditor::ArtGeometry mesh;
	CHECK(reason(RAHArtToolsTestAccess::problem(Sprite2DEditor::MENU_OPTION_CONVERT_TO_MESH_2D, mesh)) == "invalid_geometry");
	mesh.computed_vertices.push_back(Vector2(0, 0));
	mesh.computed_vertices.push_back(Vector2(4, 0));
	CHECK(reason(RAHArtToolsTestAccess::problem(Sprite2DEditor::MENU_OPTION_CONVERT_TO_MESH_2D, mesh)) == "invalid_geometry");
	mesh.computed_vertices.push_back(Vector2(4, 4));
	CHECK(RAHArtToolsTestAccess::problem(Sprite2DEditor::MENU_OPTION_CONVERT_TO_MESH_2D, mesh).is_empty());
}

TEST_CASE("[SceneTree][RAH] The frame is the region or the image, divided by hframes and vframes, as the editor computes it") {
	const Ref<Image> image = image_with(64, 32, Vector<Rect2i>());
	Sprite2D *sprite = sprite_with(image);
	CHECK(RAHArtToolsTestAccess::frame_rect(sprite, image) == Rect2i(0, 0, 64, 32));
	sprite->set_hframes(4);
	sprite->set_vframes(2);
	CHECK(RAHArtToolsTestAccess::frame_rect(sprite, image) == Rect2i(0, 0, 16, 16));
	sprite->set_frame_coords(Vector2i(3, 1));
	CHECK(RAHArtToolsTestAccess::frame_rect(sprite, image) == Rect2i(48, 16, 16, 16));
	sprite->set_region_enabled(true);
	sprite->set_region_rect(Rect2(8, 4, 32, 16));
	CHECK(RAHArtToolsTestAccess::frame_rect(sprite, image) == Rect2i(8 + 3 * 8, 4 + 8, 8, 8));
	// A frame count above the width leaves a frame without area.
	sprite->set_region_rect(Rect2(0, 0, 2, 2));
	sprite->set_hframes(4);
	sprite->set_frame_coords(Vector2i(0, 0));
	CHECK(RAHArtToolsTestAccess::frame_rect(sprite, image).size.x == 0);
	memdelete(sprite);
}

// The undo and redo of the commands the tools run, replayed with the same do and undo methods the editor's
// actions record, so the result of an undo can be compared with the original exactly.
TEST_CASE("[SceneTree][RAH] Adding sheet frames undoes to the exact original animation and redoes to the same frames") {
	Ref<SpriteFrames> frames;
	frames.instantiate();
	frames->add_animation("walk");
	frames->add_animation("idle");
	Ref<ImageTexture> sheet = ImageTexture::create_from_image(image_with(64, 32, Vector<Rect2i>()));
	Ref<AtlasTexture> existing;
	existing.instantiate();
	existing->set_atlas(sheet);
	existing->set_region(Rect2(0, 0, 4, 4));
	frames->add_frame("walk", existing, 2.5f);

	RAHArtToolsTestAccess::Grid grid;
	Dictionary a = args();
	a["h"] = 4;
	a["v"] = 2;
	REQUIRE(RAHArtToolsTestAccess::grid(a, Size2i(64, 32), grid).is_empty());
	const Vector<int> cells{ 5, 1, 6 };
	const int before = frames->get_frame_count("walk");
	UndoRedo *undo_redo = memnew(UndoRedo);
	undo_redo->create_action("Add Frame");
	for (const int cell : cells) {
		Ref<AtlasTexture> at;
		at.instantiate();
		at->set_atlas(sheet);
		at->set_region(RAHArtToolsTestAccess::cell_region(grid, cell));
		undo_redo->add_do_method(callable_mp(frames.ptr(), &SpriteFrames::add_frame).bind(StringName("walk"), at, 1.0f, -1));
		undo_redo->add_undo_method(callable_mp(frames.ptr(), &SpriteFrames::remove_frame).bind(StringName("walk"), before));
	}
	undo_redo->commit_action();
	REQUIRE(frames->get_frame_count("walk") == before + 3);
	CHECK(frames->get_frame_duration("walk", before) == 1.0f);
	CHECK(Ref<AtlasTexture>(frames->get_frame_texture("walk", before + 2))->get_region() == Rect2(32, 16, 16, 16));
	CHECK(frames->get_frame_count("idle") == 0);

	undo_redo->undo();
	REQUIRE(frames->get_frame_count("walk") == before);
	CHECK(frames->get_frame_texture("walk", 0) == Ref<Texture2D>(existing));
	CHECK(frames->get_frame_duration("walk", 0) == 2.5f);
	undo_redo->redo();
	REQUIRE(frames->get_frame_count("walk") == before + 3);
	CHECK(Ref<AtlasTexture>(frames->get_frame_texture("walk", before))->get_region() == Rect2(16, 16, 16, 16));
	CHECK(Ref<AtlasTexture>(frames->get_frame_texture("walk", before + 1))->get_region() == Rect2(16, 0, 16, 16));
	undo_redo->undo();
	CHECK(frames->get_frame_count("walk") == before);
	memdelete(undo_redo);
}

TEST_CASE("[RAH] One speed or loop call is one undo step, where the editor's speed command merges") {
	Ref<SpriteFrames> frames;
	frames.instantiate();
	frames->add_animation("walk");
	frames->set_animation_speed("walk", 5.0);
	UndoRedo *undo_redo = memnew(UndoRedo);
	// The editor's own speed field: MERGE_ENDS, so dragging it is one step.
	for (const double fps : { 8.0, 9.0, 10.0 }) {
		undo_redo->create_action("Change Animation FPS", UndoRedo::MERGE_ENDS);
		undo_redo->add_do_method(callable_mp(frames.ptr(), &SpriteFrames::set_animation_speed).bind(StringName("walk"), fps));
		undo_redo->add_undo_method(callable_mp(frames.ptr(), &SpriteFrames::set_animation_speed).bind(StringName("walk"), frames->get_animation_speed("walk")));
		undo_redo->commit_action();
	}
	CHECK(undo_redo->get_history_count() == 1);
	undo_redo->undo();
	CHECK(frames->get_animation_speed("walk") == 5.0);
	memdelete(undo_redo);

	// The tool's call: MERGE_DISABLE, so each call is its own step and undoes only itself.
	frames->set_animation_speed("walk", 5.0);
	undo_redo = memnew(UndoRedo);
	for (const double fps : { 8.0, 9.0 }) {
		undo_redo->create_action("Change Animation FPS", UndoRedo::MERGE_DISABLE);
		undo_redo->add_do_method(callable_mp(frames.ptr(), &SpriteFrames::set_animation_speed).bind(StringName("walk"), fps));
		undo_redo->add_undo_method(callable_mp(frames.ptr(), &SpriteFrames::set_animation_speed).bind(StringName("walk"), frames->get_animation_speed("walk")));
		undo_redo->commit_action();
	}
	CHECK(undo_redo->get_history_count() == 2);
	CHECK(frames->get_animation_speed("walk") == 9.0);
	undo_redo->undo();
	CHECK(frames->get_animation_speed("walk") == 8.0);
	undo_redo->undo();
	CHECK(frames->get_animation_speed("walk") == 5.0);
	undo_redo->redo();
	undo_redo->redo();
	CHECK(frames->get_animation_speed("walk") == 9.0);
	memdelete(undo_redo);
}

} // namespace TestRAHArtTools
