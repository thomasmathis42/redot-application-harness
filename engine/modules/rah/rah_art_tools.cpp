/**************************************************************************/
/*  rah_art_tools.cpp                                                     */
/**************************************************************************/
/*  Redot Application Harness (RAH). MIT License. See LICENSE.            */
/**************************************************************************/

#include "rah_art_tools.h"
#include "rah_live.h"

#include "rah_node_tools.h"
#include "rah_read_support.h"
#include "rah_registry.h"

#include "core/io/file_access.h"
#include "core/io/resource_loader.h"
#include "core/math/math_funcs.h"
#include "core/object/undo_redo.h"
#include "editor/docks/scene_tree_dock.h"
#include "editor/editor_data.h"
#include "editor/editor_node.h"
#include "editor/editor_undo_redo_manager.h"
#include "editor/scene/sprite_frames_editor_plugin.h"
#include "scene/2d/animated_sprite_2d.h"
#include "scene/2d/light_occluder_2d.h"
#include "scene/2d/physics/collision_polygon_2d.h"
#include "scene/2d/sprite_2d.h"
#include "scene/3d/sprite_3d.h"
#include "scene/gui/range.h"
#include "scene/main/node.h"
#include "scene/resources/atlas_texture.h"
#include "scene/resources/sprite_frames.h"

using Read = RAHReadSupport;

namespace {
constexpr int MAX_LISTED_POINTS = 5000;
constexpr int MAX_LISTED_FRAMES = 5000;
constexpr int MAX_LISTED_REGIONS = 5000;
constexpr int MAX_GRID_VALUE = 1 << 20; // Pixels; keeps every product of the grid inside 32 bits.
constexpr double SIMPLIFICATION_MIN = 0.01;
constexpr double SIMPLIFICATION_MAX = 10.0;
constexpr double FPS_MAX = 120.0;
constexpr int PIXELS_MAX = 10;

Dictionary field(const String &p_type, const Variant &p_default, const String &p_description) {
	Dictionary result;
	result["type"] = p_type;
	if (p_default.get_type() != Variant::NIL) {
		result["default"] = p_default;
	}
	result["description"] = p_description;
	return result;
}

Dictionary array_field(const String &p_item_type, const String &p_description) {
	Dictionary result;
	result["type"] = "array";
	result["description"] = p_description;
	Dictionary items;
	items["type"] = p_item_type;
	result["items"] = items;
	return result;
}

Dictionary choice_field(const Array &p_values, const Variant &p_default, const String &p_description) {
	Dictionary result = field("string", p_default, p_description);
	result["enum"] = p_values;
	return result;
}

void select(const Vector<Node *> &p_nodes) {
	EditorSelection *selection = EditorNode::get_singleton()->get_editor_selection();
	selection->clear();
	for (Node *node : p_nodes) {
		selection->add_node(node);
	}
}

// The undo history of the scene, with its version, to see whether a command recorded an action.
struct HistoryMark {
	UndoRedo *undo = nullptr;
	uint64_t version = 0;
	explicit HistoryMark(int p_history) {
		undo = EditorUndoRedoManager::get_singleton()->get_or_create_history(p_history).undo_redo;
		version = undo ? undo->get_version() : 0;
	}
	bool changed() const { return undo && undo->get_version() != version; }
};

bool built_in_to(const Ref<Resource> &p_resource, const String &p_scene) {
	if (p_resource.is_null() || !p_resource->is_built_in()) {
		return false;
	}
	const String path = p_resource->get_path();
	return path.is_empty() || path.get_slice("::", 0) == p_scene;
}

bool is_read_only_in_scene(const Ref<Resource> &p_resource, const String &p_scene_path) {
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

Array rect_array(const Rect2 &p_rect) {
	return Array{ p_rect.position.x, p_rect.position.y, p_rect.size.x, p_rect.size.y };
}

Array point_array(const Vector2 &p_point) {
	return Array{ p_point.x, p_point.y };
}

// A JSON number that is a whole number, as the schema's "integer" accepts it.
bool whole(const Variant &p_value, double &r_value) {
	if (p_value.get_type() != Variant::INT && p_value.get_type() != Variant::FLOAT) {
		return false;
	}
	r_value = p_value;
	return Math::is_finite(r_value) && Math::floor(r_value) == r_value;
}

bool number(const Variant &p_value, double &r_value) {
	if (p_value.get_type() != Variant::INT && p_value.get_type() != Variant::FLOAT) {
		return false;
	}
	r_value = p_value;
	return Math::is_finite(r_value);
}

// The value a spin box with the editor's min and step holds after a number is typed in: Range snaps with
// R128 arithmetic (a decimal step like 0.01 is not exact in binary). The dialogs round to their step, and a
// value off the step is refused here instead.
struct StepSnap : public Range {
	static double snap(double p_value, double p_min, double p_step) { return _snapped_r128(p_value - p_min, p_step) + p_min; }
};

String menu_action(int p_menu) {
	switch (p_menu) {
		case Sprite2DEditor::MENU_OPTION_CONVERT_TO_MESH_2D:
			return TTR("Convert to MeshInstance2D");
		case Sprite2DEditor::MENU_OPTION_CONVERT_TO_POLYGON_2D:
			return TTR("Convert to Polygon2D");
		case Sprite2DEditor::MENU_OPTION_CREATE_COLLISION_POLY_2D:
			return TTR("Create CollisionPolygon2D Sibling");
		case Sprite2DEditor::MENU_OPTION_CREATE_LIGHT_OCCLUDER_2D:
			return TTR("Create LightOccluder2D Sibling");
	}
	return String();
}

String kind_name(int p_menu) {
	switch (p_menu) {
		case Sprite2DEditor::MENU_OPTION_CONVERT_TO_MESH_2D:
			return "mesh_2d";
		case Sprite2DEditor::MENU_OPTION_CONVERT_TO_POLYGON_2D:
			return "polygon_2d";
		case Sprite2DEditor::MENU_OPTION_CREATE_COLLISION_POLY_2D:
			return "collision_polygon";
		case Sprite2DEditor::MENU_OPTION_CREATE_LIGHT_OCCLUDER_2D:
			return "light_occluder";
	}
	return String();
}

bool is_sibling_menu(int p_menu) {
	return p_menu == Sprite2DEditor::MENU_OPTION_CREATE_COLLISION_POLY_2D || p_menu == Sprite2DEditor::MENU_OPTION_CREATE_LIGHT_OCCLUDER_2D;
}

Ref<SpriteFrames> frames_of(Node *p_node) {
	if (AnimatedSprite2D *sprite_2d = Object::cast_to<AnimatedSprite2D>(p_node)) {
		return sprite_2d->get_sprite_frames();
	}
	if (AnimatedSprite3D *sprite_3d = Object::cast_to<AnimatedSprite3D>(p_node)) {
		return sprite_3d->get_sprite_frames();
	}
	return Ref<SpriteFrames>();
}

String texture_path(const Ref<Texture2D> &p_texture) {
	if (p_texture.is_null() || p_texture->get_path().is_empty() || p_texture->is_built_in()) {
		return String();
	}
	return p_texture->get_path();
}
} // namespace

Dictionary RAHArtTools::_refused(const String &p_code, const String &p_reason, const String &p_message, const Dictionary &p_details) {
	Dictionary details = p_details.duplicate();
	details["reason"] = p_reason;
	return Read::error(p_code, p_message, details);
}

// The scene the call is about: opened and made current for an edit, open already for a read.
Dictionary RAHArtTools::_scene(const Dictionary &p_args, String &r_path, int &r_index, Node *&r_root, bool p_edit) {
	if (!EditorNode::get_singleton() || !SceneTreeDock::get_singleton()) {
		return Read::error("not_ready", "sprite editing requires the editor");
	}
	if (p_edit) {
		return RAHNodeTools::_open(p_args["scene"], r_path, r_index, r_root);
	}
	Dictionary failure = Read::path(p_args["scene"], r_path);
	if (!failure.is_empty()) {
		return failure;
	}
	EditorData &data = EditorNode::get_editor_data();
	r_index = data.get_edited_scene_from_path(r_path);
	if (r_index < 0) {
		return Read::error("not_open", "scene must be open: " + r_path);
	}
	r_root = data.get_edited_scene_root(r_index);
	return Dictionary();
}

bool RAHArtTools::_protected_path(const String &p_path) {
	const String lower = p_path.to_lower();
	return lower == "res://project.godot" || lower == "res://addons/rah_bridge" || lower.begins_with("res://addons/rah_bridge/");
}

// M6C-D14: the sprite must be a Sprite2D the Scene dock lists, the stock conversion refusals must pass, and
// its texture must hand out an image.
Dictionary RAHArtTools::_sprite(const Dictionary &p_args, SpriteTarget &r_target, bool p_edit) {
	Dictionary failure = _scene(p_args, r_target.path, r_target.index, r_target.root, p_edit);
	if (!failure.is_empty()) {
		return failure;
	}
	Node *node = nullptr;
	failure = RAHNodeTools::_address(r_target.root, p_args["node"], node);
	if (!failure.is_empty()) {
		return failure;
	}
	r_target.sprite = Object::cast_to<Sprite2D>(node);
	if (!r_target.sprite) {
		return _refused("bad_argument", "not_sprite_2d", "node must be a Sprite2D: " + Read::safe_text(String(p_args["node"])));
	}
	failure = RAHNodeTools::_visible(r_target.root, node, false);
	if (!failure.is_empty()) {
		return failure;
	}
	r_target.node = String(r_target.root->get_path_to(node));
	r_target.history = EditorNode::get_editor_data().get_scene_history_id(r_target.index);
	// The two refusals the Sprite2D editor shows before its preview dialog opens (stock text). The scene's root is
	// passed: a scene in a tab that is not the active one is not in the tree.
	const String message = Sprite2DEditor::get_conversion_error(r_target.sprite, r_target.root);
	if (!message.is_empty()) {
		return _refused("not_editable", r_target.sprite->get_texture().is_null() ? "empty_texture" : "foreign", message);
	}
	const Ref<Image> image = r_target.sprite->get_texture()->get_image();
	if (image.is_null() || image->is_empty()) {
		return _refused("not_editable", "image_unavailable", "the sprite's texture has no image to trace (a placeholder, viewport or canvas texture)");
	}
	return Dictionary();
}

Dictionary RAHArtTools::_kind(const String &p_kind, int &r_menu) {
	if (p_kind == "collision_polygon") {
		r_menu = Sprite2DEditor::MENU_OPTION_CREATE_COLLISION_POLY_2D;
	} else if (p_kind == "light_occluder") {
		r_menu = Sprite2DEditor::MENU_OPTION_CREATE_LIGHT_OCCLUDER_2D;
	} else if (p_kind == "polygon_2d") {
		r_menu = Sprite2DEditor::MENU_OPTION_CONVERT_TO_POLYGON_2D;
	} else if (p_kind == "mesh_2d") {
		r_menu = Sprite2DEditor::MENU_OPTION_CONVERT_TO_MESH_2D;
	} else {
		return _refused("bad_argument", "kind", "kind must be collision_polygon, light_occluder, polygon_2d or mesh_2d: " + Read::safe_text(p_kind));
	}
	return Dictionary();
}

// M6C-D15: the dialog's own ranges and steps, with the dialog's constructor values as the defaults.
Dictionary RAHArtTools::_parameters(const Dictionary &p_args, float &r_simplification, int &r_shrink, int &r_grow) {
	double simplification = 2.0;
	if (p_args.has("simplification")) {
		if (!number(p_args["simplification"], simplification)) {
			return _refused("bad_argument", "not_finite", "simplification must be a finite number");
		}
	}
	if (simplification < SIMPLIFICATION_MIN || simplification > SIMPLIFICATION_MAX) {
		Dictionary details;
		details["argument"] = "simplification";
		details["min"] = SIMPLIFICATION_MIN;
		details["max"] = SIMPLIFICATION_MAX;
		return _refused("bad_argument", "range", "simplification must be from 0.01 to 10", details);
	}
	const double snapped = StepSnap::snap(simplification, SIMPLIFICATION_MIN, 0.01);
	if (Math::abs(snapped - simplification) > 1e-9) {
		Dictionary details;
		details["argument"] = "simplification";
		details["step"] = 0.01;
		return _refused("bad_argument", "step", "simplification must be a multiple of 0.01", details);
	}
	r_simplification = float(snapped);
	const char *names[] = { "shrink", "grow" };
	const int defaults[] = { 0, 2 };
	int *outputs[] = { &r_shrink, &r_grow };
	for (int i = 0; i < 2; i++) {
		double value = defaults[i];
		if (p_args.has(names[i])) {
			if (!number(p_args[names[i]], value)) {
				return _refused("bad_argument", "not_finite", String(names[i]) + " must be a finite number");
			}
		}
		Dictionary details;
		details["argument"] = names[i];
		details["min"] = 0;
		details["max"] = PIXELS_MAX;
		if (value < 0 || value > PIXELS_MAX) {
			return _refused("bad_argument", "range", String(names[i]) + " must be from 0 to 10 pixels", details);
		}
		if (Math::floor(value) != value) {
			details["step"] = 1;
			return _refused("bad_argument", "step", String(names[i]) + " must be a whole number of pixels", details);
		}
		*outputs[i] = int(value);
	}
	return Dictionary();
}

// The sprite's frame in texture pixels, as the editor computes it (a Rect2 truncated to a Rect2i).
Rect2i RAHArtTools::_frame_rect(const Sprite2D *p_sprite, const Ref<Image> &p_image) {
	Rect2 rect = p_sprite->is_region_enabled() ? p_sprite->get_region_rect() : Rect2(Point2(), p_image->get_size());
	rect.size /= Vector2(p_sprite->get_hframes(), p_sprite->get_vframes());
	rect.position += p_sprite->get_frame_coords() * rect.size;
	return rect;
}

// The editor's preview computation for the sprite. A frame without area is invalid geometry; the stock code
// would trace nothing and report the same.
Dictionary RAHArtTools::_geometry(Sprite2D *p_sprite, int p_menu, float p_simplification, int p_shrink, int p_grow, Sprite2DEditor::ArtGeometry &r_geometry) {
	const Ref<Image> image = p_sprite->get_texture()->get_image();
	const Rect2i rect = _frame_rect(p_sprite, image);
	if (rect.size.x <= 0 || rect.size.y <= 0) {
		return _refused("bad_argument", "invalid_geometry", "the sprite's frame has no area (region, hframes and vframes leave less than one pixel): " + _problem_text(p_menu));
	}
	if (Sprite2DEditor::compute_art_geometry(p_sprite, Sprite2DEditor::Menu(p_menu), p_simplification, p_shrink, p_grow, r_geometry) != OK) {
		return _refused("not_editable", "image_unavailable", "the sprite's image could not be traced");
	}
	return Dictionary();
}

// M6C-D16: nothing to create is refused with the stock text. (A polygon with fewer than three points after
// the editor's simplification could not be created; none was found in 3,466 traced polygons of tiny islands and
// random noise, so there is no guard for it. The editor's own trace drops such polygons.)
Dictionary RAHArtTools::_problem(int p_menu, const Sprite2DEditor::ArtGeometry &p_geometry) {
	if (p_menu == Sprite2DEditor::MENU_OPTION_CONVERT_TO_MESH_2D) {
		if (p_geometry.computed_vertices.size() < 3) {
			return _refused("bad_argument", "invalid_geometry", _problem_text(p_menu));
		}
		return Dictionary();
	}
	if (p_geometry.computed_outline_lines.is_empty()) {
		return _refused("bad_argument", "invalid_geometry", _problem_text(p_menu));
	}
	return Dictionary();
}

// The text the Sprite2D editor shows for a command that has nothing to create.
String RAHArtTools::_problem_text(int p_menu) {
	switch (p_menu) {
		case Sprite2DEditor::MENU_OPTION_CONVERT_TO_MESH_2D:
			return TTR("Invalid geometry, can't replace by mesh.");
		case Sprite2DEditor::MENU_OPTION_CONVERT_TO_POLYGON_2D:
			return TTR("Invalid geometry, can't create polygon.");
		case Sprite2DEditor::MENU_OPTION_CREATE_COLLISION_POLY_2D:
			return TTR("Invalid geometry, can't create collision polygon.");
		case Sprite2DEditor::MENU_OPTION_CREATE_LIGHT_OCCLUDER_2D:
			return TTR("Invalid geometry, can't create light occluder.");
	}
	return String();
}

Array RAHArtTools::_points(const Vector<Vector2> &p_points, int &r_budget, bool &r_truncated) {
	Array list;
	for (int i = 0; i < p_points.size(); i++) {
		if (r_budget <= 0) {
			r_truncated = true;
			break;
		}
		list.push_back(point_array(p_points[i]));
		r_budget--;
	}
	return list;
}

Dictionary RAHArtTools::_preview(const Dictionary &p_args) {
	SpriteTarget target;
	Dictionary failure = _sprite(p_args, target, false);
	if (!failure.is_empty()) {
		return failure;
	}
	int menu = 0;
	failure = _kind(p_args["kind"], menu);
	if (!failure.is_empty()) {
		return failure;
	}
	float simplification = 2;
	int shrink = 0;
	int grow = 2;
	failure = _parameters(p_args, simplification, shrink, grow);
	if (!failure.is_empty()) {
		return failure;
	}
	Sprite2DEditor::ArtGeometry geometry;
	failure = _geometry(target.sprite, menu, simplification, shrink, grow, geometry);
	if (!failure.is_empty()) {
		return failure;
	}
	const Dictionary problem = _problem(menu, geometry);
	int budget = MAX_LISTED_POINTS;
	bool truncated = false;
	Array polygons;
	Array texture_polygons;
	Array would_create;
	Dictionary result;
	if (menu == Sprite2DEditor::MENU_OPTION_CONVERT_TO_MESH_2D) {
		result["vertex_count"] = geometry.computed_vertices.size();
		result["triangle_count"] = geometry.computed_indices.size() / 3;
		result["vertices"] = _points(geometry.computed_vertices, budget, truncated);
		if (problem.is_empty()) {
			Dictionary item;
			item["type"] = "MeshInstance2D";
			item["vertices"] = geometry.computed_vertices.size();
			item["triangles"] = geometry.computed_indices.size() / 3;
			would_create.push_back(item);
		}
	} else {
		int total = 0;
		for (int i = 0; i < geometry.computed_outline_lines.size(); i++) {
			polygons.push_back(_points(geometry.computed_outline_lines[i], budget, truncated));
			texture_polygons.push_back(_points(geometry.outline_lines[i], budget, truncated));
			total += geometry.computed_outline_lines[i].size();
			if (menu != Sprite2DEditor::MENU_OPTION_CONVERT_TO_POLYGON_2D && problem.is_empty()) {
				Dictionary item;
				item["type"] = menu == Sprite2DEditor::MENU_OPTION_CREATE_COLLISION_POLY_2D ? "CollisionPolygon2D" : "LightOccluder2D";
				item["points"] = geometry.computed_outline_lines[i].size();
				would_create.push_back(item);
			}
		}
		if (menu == Sprite2DEditor::MENU_OPTION_CONVERT_TO_POLYGON_2D && problem.is_empty()) {
			Dictionary item;
			item["type"] = "Polygon2D";
			item["polygons"] = geometry.computed_outline_lines.size();
			item["points"] = total;
			would_create.push_back(item);
		}
		result["polygon_count"] = geometry.computed_outline_lines.size();
		result["polygons"] = polygons;
		result["texture_polygons"] = texture_polygons;
	}
	result["scene"] = target.path;
	result["node"] = target.node;
	result["kind"] = kind_name(menu);
	result["simplification"] = simplification;
	result["shrink"] = shrink;
	result["grow"] = grow;
	result["rect"] = rect_array(geometry.rect);
	result["valid"] = problem.is_empty();
	if (!problem.is_empty()) {
		result["problem"] = String(problem["message"]);
		result["problem_reason"] = String(Dictionary(problem["details"]).get("reason", ""));
	}
	result["would_create"] = would_create;
	result["truncated"] = truncated;
	return result;
}

Dictionary RAHArtTools::_create_sibling(const Dictionary &p_args) {
	SpriteTarget target;
	Dictionary failure = _sprite(p_args, target, true);
	if (!failure.is_empty()) {
		return failure;
	}
	int menu = 0;
	failure = _kind(p_args["kind"], menu);
	if (!failure.is_empty()) {
		return failure;
	}
	if (!is_sibling_menu(menu)) {
		return _refused("bad_argument", "kind", "kind must be collision_polygon or light_occluder; polygon_2d and mesh_2d replace the sprite (sprite_art_convert)");
	}
	float simplification = 2;
	int shrink = 0;
	int grow = 2;
	failure = _parameters(p_args, simplification, shrink, grow);
	if (!failure.is_empty()) {
		return failure;
	}
	Sprite2DEditor::ArtGeometry geometry;
	failure = _geometry(target.sprite, menu, simplification, shrink, grow, geometry);
	if (!failure.is_empty()) {
		return failure;
	}
	failure = _problem(menu, geometry);
	if (!failure.is_empty()) {
		return failure;
	}
	Sprite2DEditorPlugin *plugin = Object::cast_to<Sprite2DEditorPlugin>(EditorNode::get_editor_data().get_editor_by_name("Sprite2D"));
	Sprite2DEditor *editor = plugin ? plugin->get_sprite_editor() : nullptr;
	if (!editor) {
		return Read::error("not_ready", "the Sprite2D editor is not available");
	}

	const bool as_child = target.sprite == target.root;
	Node *parent = as_child ? target.sprite : target.sprite->get_parent();
	Vector<Node *> before;
	for (int i = 0; i < parent->get_child_count(); i++) {
		before.push_back(parent->get_child(i));
	}
	const int polygons = geometry.computed_outline_lines.size();

	select(Vector<Node *>{ target.sprite });
	const HistoryMark mark(target.history);
	// M6C-D18: the editor records one action per polygon (E35); one outer action makes the call one undo step.
	EditorUndoRedoManager *manager = EditorUndoRedoManager::get_singleton();
	manager->create_action(menu_action(menu), UndoRedo::MERGE_DISABLE, target.sprite);
	const String error = editor->create_from_geometry(target.sprite, Sprite2DEditor::Menu(menu), geometry);
	manager->commit_action();
	if (!error.is_empty() || !mark.changed()) {
		return Read::error("conflict", error.is_empty() ? "the editor recorded no action" : error);
	}

	Array created;
	for (int i = 0; i < parent->get_child_count(); i++) {
		Node *child = parent->get_child(i);
		if (before.has(child)) {
			continue;
		}
		Dictionary item;
		item["path"] = String(target.root->get_path_to(child));
		item["type"] = child->get_class();
		if (CollisionPolygon2D *collision = Object::cast_to<CollisionPolygon2D>(child)) {
			item["points"] = collision->get_polygon().size();
		} else if (LightOccluder2D *occluder = Object::cast_to<LightOccluder2D>(child)) {
			item["points"] = occluder->get_occluder_polygon().is_valid() ? occluder->get_occluder_polygon()->get_polygon().size() : 0;
		}
		created.push_back(item);
	}
	Dictionary result;
	result["scene"] = target.path;
	result["node"] = target.node;
	result["kind"] = kind_name(menu);
	result["created"] = created;
	result["parent"] = String(target.root->get_path_to(parent));
	result["as_child"] = as_child;
	result["stock_actions"] = polygons;
	result["actions"] = 1;
	result["history"] = "scene";
	return RAHNodeTools::_save(result, target.path, target.index, p_args.get("save", true));
}

Dictionary RAHArtTools::_convert(const Dictionary &p_args) {
	SpriteTarget target;
	Dictionary failure = _sprite(p_args, target, true);
	if (!failure.is_empty()) {
		return failure;
	}
	int menu = 0;
	failure = _kind(p_args["kind"], menu);
	if (!failure.is_empty()) {
		return failure;
	}
	if (is_sibling_menu(menu)) {
		return _refused("bad_argument", "kind", "kind must be polygon_2d or mesh_2d; collision_polygon and light_occluder add siblings (sprite_art_create_sibling)");
	}
	// M6C-D17: Convert follows Change Type's rules, which the Convert command skips (E36).
	List<Node *> one;
	one.push_back(target.sprite);
	const String foreign = SceneTreeDock::get_singleton()->foreign_node_error(one, true);
	if (!foreign.is_empty()) {
		Dictionary failed = _refused("not_editable", target.sprite != target.root && target.sprite->get_owner() != target.root ? "foreign" : "inherited", foreign);
		Dictionary details = failed["details"];
		details["node"] = target.node;
		return failed;
	}
	if (target.sprite != target.root && !target.sprite->get_scene_file_path().is_empty()) {
		Dictionary details;
		details["node"] = target.node;
		return _refused("not_editable", "instance", "This operation can't be done on instantiated scenes.", details);
	}
	float simplification = 2;
	int shrink = 0;
	int grow = 2;
	failure = _parameters(p_args, simplification, shrink, grow);
	if (!failure.is_empty()) {
		return failure;
	}
	Sprite2DEditor::ArtGeometry geometry;
	failure = _geometry(target.sprite, menu, simplification, shrink, grow, geometry);
	if (!failure.is_empty()) {
		return failure;
	}
	failure = _problem(menu, geometry);
	if (!failure.is_empty()) {
		return failure;
	}
	Sprite2DEditorPlugin *plugin = Object::cast_to<Sprite2DEditorPlugin>(EditorNode::get_editor_data().get_editor_by_name("Sprite2D"));
	Sprite2DEditor *editor = plugin ? plugin->get_sprite_editor() : nullptr;
	if (!editor) {
		return Read::error("not_ready", "the Sprite2D editor is not available");
	}

	select(Vector<Node *>{ target.sprite });
	const HistoryMark mark(target.history);
	const String error = editor->create_from_geometry(target.sprite, Sprite2DEditor::Menu(menu), geometry);
	if (!error.is_empty() || !mark.changed()) {
		return Read::error("conflict", error.is_empty() ? "the editor recorded no action" : error);
	}

	Node *current_root = EditorNode::get_singleton()->get_edited_scene();
	Node *converted = target.node == "." ? current_root : current_root->get_node_or_null(NodePath(target.node));
	Dictionary result;
	result["scene"] = target.path;
	result["node"] = target.node;
	result["kind"] = kind_name(menu);
	result["previous_type"] = "Sprite2D";
	result["type"] = converted ? converted->get_class() : String();
	if (menu == Sprite2DEditor::MENU_OPTION_CONVERT_TO_MESH_2D) {
		result["vertex_count"] = geometry.computed_vertices.size();
		result["index_count"] = geometry.computed_indices.size();
	} else {
		int points = 0;
		for (int i = 0; i < geometry.computed_outline_lines.size(); i++) {
			points += geometry.computed_outline_lines[i].size();
		}
		result["polygons"] = geometry.computed_outline_lines.size();
		result["points"] = points;
	}
	result["history"] = "scene";
	return RAHNodeTools::_save(result, target.path, target.index, p_args.get("save", true));
}

// M6C-D19: an AnimatedSprite2D or AnimatedSprite3D the Scene dock lists, with SpriteFrames stored in this
// scene (their undo is the scene's, and a scene save writes them).
Dictionary RAHArtTools::_frames(const Dictionary &p_args, FramesTarget &r_target, bool p_edit) {
	Dictionary failure = _scene(p_args, r_target.path, r_target.index, r_target.root, p_edit);
	if (!failure.is_empty()) {
		return failure;
	}
	Node *node = nullptr;
	failure = RAHNodeTools::_address(r_target.root, p_args["node"], node);
	if (!failure.is_empty()) {
		return failure;
	}
	if (!Object::cast_to<AnimatedSprite2D>(node) && !Object::cast_to<AnimatedSprite3D>(node)) {
		return _refused("bad_argument", "not_animated_sprite", "node must be an AnimatedSprite2D or AnimatedSprite3D: " + Read::safe_text(String(p_args["node"])));
	}
	if (p_edit) {
		failure = RAHNodeTools::_visible(r_target.root, node, false);
		if (!failure.is_empty()) {
			return failure;
		}
	}
	r_target.sprite = node;
	r_target.node = String(r_target.root->get_path_to(node));
	r_target.history = EditorNode::get_editor_data().get_scene_history_id(r_target.index);
	r_target.frames = frames_of(node);
	if (r_target.frames.is_null()) {
		return _refused("not_editable", "no_sprite_frames", "the node has no SpriteFrames; assign one in the Inspector first");
	}
	r_target.in_scene = built_in_to(r_target.frames, r_target.path);
	// Evaluate PackedScene sub-resources against the requested scene rather than the active editor tab,
	// while keeping the editor's .import read-only checks.
	r_target.read_only = is_read_only_in_scene(r_target.frames, r_target.path);
	if (!p_edit) {
		return Dictionary();
	}
	if (!r_target.in_scene) {
		return _refused("not_editable", "external_resource", "the SpriteFrames are not stored in this scene (an external resource, or an instanced or inherited scene's); their undo is not the scene's and a scene save would not write them");
	}
	if (r_target.read_only) {
		return _refused("not_editable", "read_only", "the SpriteFrames are read-only (imported)");
	}
	return Dictionary();
}

// The SpriteFrames editor's explicit commands take the frames in the call. The panel is not aimed at the node
// (no selection, no EditorNode::push_item, no SpriteFramesEditor::edit): a Select Frames dialog a person has open
// keeps its sheet, zoom and spin boxes, and undo and redo act on these frames whatever the panel shows then.
Dictionary RAHArtTools::_frames_editor(SpriteFramesEditor *&r_editor) {
	SpriteFramesEditorPlugin *plugin = Object::cast_to<SpriteFramesEditorPlugin>(EditorNode::get_editor_data().get_editor_by_name("SpriteFrames"));
	r_editor = plugin ? plugin->get_frames_editor() : nullptr;
	if (!r_editor) {
		return Read::error("not_ready", "the SpriteFrames editor is not available");
	}
	return Dictionary();
}

// M6C-D21: Add Animation's rename step silently turns "/" into "_" and "," into a space; RAH refuses instead.
Dictionary RAHArtTools::_animation_name(const Variant &p_name) {
	if (p_name.get_type() != Variant::STRING && p_name.get_type() != Variant::STRING_NAME) {
		return Read::error("bad_argument", "name must be a string");
	}
	const String name = p_name;
	if (name.is_empty()) {
		return _refused("bad_argument", "bad_name", "the animation name must not be empty");
	}
	if (name.contains_char('/') || name.contains_char(',')) {
		return _refused("bad_argument", "bad_name", "the animation name must not contain '/' or ',' (the editor would silently replace them): " + Read::safe_text(name));
	}
	return Dictionary();
}

Dictionary RAHArtTools::_fps(const Variant &p_fps, double &r_fps) {
	double value = 0;
	if (!number(p_fps, value)) {
		return _refused("bad_argument", "not_finite", "fps must be a finite number");
	}
	if (value < 0 || value > FPS_MAX) {
		Dictionary details;
		details["min"] = 0;
		details["max"] = FPS_MAX;
		return _refused("bad_argument", "range", "fps must be from 0 to 120", details);
	}
	const double snapped = StepSnap::snap(value, 0, 0.01);
	if (Math::abs(snapped - value) > 1e-9) {
		Dictionary details;
		details["step"] = 0.01;
		return _refused("bad_argument", "step", "fps must be a multiple of 0.01", details);
	}
	r_fps = snapped;
	return Dictionary();
}

// M6C-D20: the sheet is a texture file of the project.
Dictionary RAHArtTools::_sheet(const Variant &p_input, String &r_path, Ref<Texture2D> &r_sheet) {
	if (p_input.get_type() != Variant::STRING) {
		return Read::error("bad_argument", "sheet must be a res:// path");
	}
	const String input = p_input;
	if (input.contains("::")) {
		return Read::error("bad_path", "sheet must be a texture file, not a sub-resource: " + Read::safe_text(input));
	}
	Dictionary failure = Read::existing_path(input, r_path);
	if (!failure.is_empty()) {
		return failure;
	}
	if (_protected_path(r_path)) {
		return _refused("bad_argument", "protected", "protected project or bridge path: " + r_path);
	}
	failure = RAHLive::texture_blocked(r_path);
	if (!failure.is_empty()) {
		return failure;
	}
	r_sheet = ResourceLoader::load(r_path);
	if (r_sheet.is_null()) {
		return _refused("bad_argument", "not_texture", "the file is not a Texture2D: " + r_path);
	}
	if (r_sheet->get_width() < 1 || r_sheet->get_height() < 1) {
		return _refused("bad_argument", "not_texture", "the texture has no size: " + r_path);
	}
	return Dictionary();
}

Dictionary RAHArtTools::_pair(const Variant &p_value, const String &p_name, int p_min, Size2i &r_pair) {
	if (p_value.get_type() != Variant::ARRAY || Array(p_value).size() != 2) {
		return Read::error("bad_argument", p_name + " must be an array of two integers, [x, y]");
	}
	const Array pair = p_value;
	int values[2] = { 0, 0 };
	for (int i = 0; i < 2; i++) {
		double value = 0;
		if (!number(pair[i], value)) {
			return _refused("bad_argument", "not_finite", p_name + " must hold finite numbers");
		}
		if (Math::floor(value) != value) {
			Dictionary details;
			details["argument"] = p_name;
			details["step"] = 1;
			return _refused("bad_argument", "step", p_name + " must hold whole numbers of pixels", details);
		}
		if (value < p_min || value > MAX_GRID_VALUE) {
			Dictionary details;
			details["argument"] = p_name;
			details["min"] = p_min;
			details["max"] = MAX_GRID_VALUE;
			return _refused("bad_argument", "range", p_name + " must be from " + itos(p_min) + " to " + itos(MAX_GRID_VALUE) + " pixels", details);
		}
		values[i] = int(value);
	}
	r_pair = Size2i(values[0], values[1]);
	return Dictionary();
}

// M6C-D20: the Select Frames dialog's grid. The frame size defaults to what the dialog computes from the
// frame counts (its default mode), and the grid must lie inside the texture, which the dialog's spin box
// limits enforce.
Dictionary RAHArtTools::_grid(const Dictionary &p_args, const Size2i &p_texture, Grid &r_grid) {
	int counts[2] = { 0, 0 };
	const char *names[] = { "h", "v" };
	for (int i = 0; i < 2; i++) {
		if (!p_args.has(names[i])) {
			return Read::error("bad_argument", String(names[i]) + " is required: the number of frames across and down");
		}
		double value = 0;
		if (!number(p_args[names[i]], value)) {
			return _refused("bad_argument", "not_finite", String(names[i]) + " must be a finite number");
		}
		Dictionary details;
		details["argument"] = names[i];
		details["min"] = 1;
		details["max"] = 128;
		if (value < 1 || value > 128) {
			return _refused("bad_argument", "range", String(names[i]) + " must be from 1 to 128", details);
		}
		if (Math::floor(value) != value) {
			details["step"] = 1;
			return _refused("bad_argument", "step", String(names[i]) + " must be a whole number", details);
		}
		counts[i] = int(value);
	}
	r_grid = Grid();
	r_grid.count = Size2i(counts[0], counts[1]);
	if (p_args.has("separation")) {
		Dictionary failure = _pair(p_args["separation"], "separation", 0, r_grid.separation);
		if (!failure.is_empty()) {
			return failure;
		}
	}
	if (p_args.has("offset")) {
		Dictionary failure = _pair(p_args["offset"], "offset", 0, r_grid.offset);
		if (!failure.is_empty()) {
			return failure;
		}
	}
	if (p_args.has("frame_size")) {
		Dictionary failure = _pair(p_args["frame_size"], "frame_size", 1, r_grid.size);
		if (!failure.is_empty()) {
			return failure;
		}
	} else {
		const Size2i available = p_texture - r_grid.offset;
		const Size2i gaps = r_grid.count - Size2i(1, 1);
		r_grid.size = (available - r_grid.separation * gaps) / r_grid.count;
	}
	if (r_grid.size.x < 1 || r_grid.size.y < 1) {
		Dictionary details;
		details["frame_size"] = point_array(Vector2(r_grid.size));
		return _refused("bad_argument", "grid_out_of_bounds", "the grid leaves no room for a frame of at least one pixel in the texture", details);
	}
	const int64_t extent_x = int64_t(r_grid.offset.x) + int64_t(r_grid.count.x) * r_grid.size.x + int64_t(r_grid.count.x - 1) * r_grid.separation.x;
	const int64_t extent_y = int64_t(r_grid.offset.y) + int64_t(r_grid.count.y) * r_grid.size.y + int64_t(r_grid.count.y - 1) * r_grid.separation.y;
	if (extent_x > p_texture.x || extent_y > p_texture.y) {
		Dictionary details;
		details["extent"] = Array{ extent_x, extent_y };
		details["texture_size"] = Array{ p_texture.x, p_texture.y };
		return _refused("bad_argument", "grid_out_of_bounds", "the grid reaches beyond the texture (" + itos(extent_x) + " x " + itos(extent_y) + " pixels of " + itos(p_texture.x) + " x " + itos(p_texture.y) + ")", details);
	}
	return Dictionary();
}

// M6C-D20: cells are indices h * y + x; absent means every cell, in index order (Select All).
Dictionary RAHArtTools::_cells(const Variant &p_cells, const Size2i &p_count, Vector<int> &r_cells) {
	r_cells.clear();
	const int total = p_count.x * p_count.y;
	if (p_cells.get_type() == Variant::NIL) {
		for (int i = 0; i < total; i++) {
			r_cells.push_back(i);
		}
		return Dictionary();
	}
	if (p_cells.get_type() != Variant::ARRAY) {
		return Read::error("bad_argument", "cells must be an array of cell indices");
	}
	const Array cells = p_cells;
	if (cells.is_empty()) {
		return _refused("bad_argument", "no_cells", "cells must not be empty; the dialog cannot add with no frame selected (omit cells to add every cell)");
	}
	HashSet<int> seen;
	for (int i = 0; i < cells.size(); i++) {
		double value = 0;
		if (!whole(cells[i], value)) {
			return Read::error("bad_argument", "cells must hold whole numbers");
		}
		Dictionary details;
		details["cell"] = value;
		details["cells"] = total;
		// Range first, in double: a value beyond int64 (1e30) must never be cast. The text of one that is out of
		// range is the integer where it fits one, else the number in scientific notation.
		if (value < 0 || value >= total) {
			const String shown = Math::abs(value) < 9e15 ? String::num_int64(int64_t(value)) : String::num_scientific(value);
			return _refused("bad_argument", "cell_out_of_range", "cell " + shown + " lies outside the grid (0 to " + itos(total - 1) + ")", details);
		}
		if (seen.has(int(value))) {
			return _refused("bad_argument", "duplicate_cell", "cell " + itos(int(value)) + " is listed twice", details);
		}
		seen.insert(int(value));
		r_cells.push_back(int(value));
	}
	return Dictionary();
}

Dictionary RAHArtTools::_order(const String &p_order, int &r_order) {
	static const char *names[] = { "selection", "lr_tb", "lr_bt", "rl_tb", "rl_bt", "tb_lr", "tb_rl", "bt_lr", "bt_rl" };
	static const int values[] = {
		SpriteFramesEditor::FRAME_ORDER_SELECTION,
		SpriteFramesEditor::FRAME_ORDER_LEFT_RIGHT_TOP_BOTTOM,
		SpriteFramesEditor::FRAME_ORDER_LEFT_RIGHT_BOTTOM_TOP,
		SpriteFramesEditor::FRAME_ORDER_RIGHT_LEFT_TOP_BOTTOM,
		SpriteFramesEditor::FRAME_ORDER_RIGHT_LEFT_BOTTOM_TOP,
		SpriteFramesEditor::FRAME_ORDER_TOP_BOTTOM_LEFT_RIGHT,
		SpriteFramesEditor::FRAME_ORDER_TOP_BOTTOM_RIGHT_LEFT,
		SpriteFramesEditor::FRAME_ORDER_BOTTOM_TOP_LEFT_RIGHT,
		SpriteFramesEditor::FRAME_ORDER_BOTTOM_TOP_RIGHT_LEFT,
	};
	for (int i = 0; i < 9; i++) {
		if (p_order == names[i]) {
			r_order = values[i];
			return Dictionary();
		}
	}
	return _refused("bad_argument", "order", "order must be selection, lr_tb, lr_bt, rl_tb, rl_bt, tb_lr, tb_rl, bt_lr or bt_rl: " + Read::safe_text(p_order));
}

// The region of a cell, computed as the dialog does.
Rect2 RAHArtTools::_cell_region(const Grid &p_grid, int p_cell) {
	const Point2 frame_coords(p_cell % p_grid.count.x, p_cell / p_grid.count.x);
	return Rect2(p_grid.offset + frame_coords * (p_grid.size + p_grid.separation), p_grid.size);
}

Dictionary RAHArtTools::_frames_info(const Dictionary &p_args) {
	FramesTarget target;
	Dictionary failure = _frames(p_args, target, false);
	if (!failure.is_empty()) {
		return failure;
	}
	const Ref<SpriteFrames> frames = target.frames;
	Vector<String> names = frames->get_animation_names();
	names.sort();
	Array animations;
	int listed = 0;
	bool truncated = false;
	for (const String &name : names) {
		Dictionary animation;
		animation["name"] = Read::safe_text(name);
		animation["fps"] = frames->get_animation_speed(name);
		animation["loop"] = frames->get_animation_loop(name);
		const int count = frames->get_frame_count(name);
		animation["frame_count"] = count;
		Array list;
		for (int i = 0; i < count; i++) {
			if (listed >= MAX_LISTED_FRAMES) {
				truncated = true;
				break;
			}
			listed++;
			Dictionary frame;
			frame["index"] = i;
			frame["duration"] = frames->get_frame_duration(name, i);
			const Ref<Texture2D> texture = frames->get_frame_texture(name, i);
			const Ref<AtlasTexture> atlas = texture;
			if (atlas.is_valid()) {
				frame["atlas"] = Read::resource_path(texture_path(atlas->get_atlas()));
				frame["region"] = rect_array(atlas->get_region());
			} else {
				frame["texture"] = Read::resource_path(texture_path(texture));
			}
			list.push_back(frame);
		}
		animation["frames"] = list;
		animations.push_back(animation);
	}
	Dictionary result;
	result["scene"] = target.path;
	result["node"] = target.node;
	result["type"] = target.sprite->get_class();
	result["animation"] = Read::safe_text(String(target.sprite->call("get_animation")));
	result["in_scene"] = target.in_scene;
	result["read_only"] = target.read_only;
	result["animations"] = animations;
	if (truncated) {
		result["truncated"] = true;
	}

	const bool grid_given = p_args.has("h") || p_args.has("v") || p_args.has("frame_size") || p_args.has("separation") || p_args.has("offset");
	if (!p_args.has("sheet")) {
		if (grid_given) {
			return Read::error("bad_argument", "the grid arguments need a sheet");
		}
		return result;
	}
	String sheet_path;
	Ref<Texture2D> sheet;
	failure = _sheet(p_args["sheet"], sheet_path, sheet);
	if (!failure.is_empty()) {
		return failure;
	}
	const Size2i texture_size = sheet->get_size();
	Dictionary sheet_info;
	sheet_info["path"] = sheet_path;
	sheet_info["texture_size"] = Array{ texture_size.x, texture_size.y };
	// Auto Slice reads the sheet's pixels; a texture with no image would crash the stock estimate (E37).
	const Ref<Image> image = sheet->get_image();
	if (image.is_null() || image->is_empty()) {
		sheet_info["estimated"] = Variant();
		sheet_info["estimated_reason"] = "image_unavailable";
	} else {
		const Size2i estimated = SpriteFramesEditor::estimate_sprite_sheet_size(sheet);
		Dictionary counts;
		counts["h"] = estimated.x;
		counts["v"] = estimated.y;
		sheet_info["estimated"] = counts;
	}
	if (grid_given) {
		Grid grid;
		failure = _grid(p_args, texture_size, grid);
		if (!failure.is_empty()) {
			return failure;
		}
		Array regions;
		const int total = grid.count.x * grid.count.y;
		for (int i = 0; i < total && i < MAX_LISTED_REGIONS; i++) {
			Dictionary item;
			item["cell"] = i;
			item["region"] = rect_array(_cell_region(grid, i));
			regions.push_back(item);
		}
		sheet_info["regions"] = regions;
		sheet_info["frame_size"] = Array{ grid.size.x, grid.size.y };
		sheet_info["regions_truncated"] = total > MAX_LISTED_REGIONS;
	}
	result["sheet"] = sheet_info;
	return result;
}

Dictionary RAHArtTools::_add_from_sheet(const Dictionary &p_args) {
	FramesTarget target;
	Dictionary failure = _frames(p_args, target, true);
	if (!failure.is_empty()) {
		return failure;
	}
	const String animation = p_args["animation"];
	if (animation.is_empty() || !target.frames->has_animation(animation)) {
		return _refused("not_found", "animation", "animation not found: " + Read::safe_text(animation));
	}
	String sheet_path;
	Ref<Texture2D> sheet;
	failure = _sheet(p_args["sheet"], sheet_path, sheet);
	if (!failure.is_empty()) {
		return failure;
	}
	Grid grid;
	failure = _grid(p_args, sheet->get_size(), grid);
	if (!failure.is_empty()) {
		return failure;
	}
	Vector<int> cells;
	failure = _cells(p_args.get("cells", Variant()), grid.count, cells);
	if (!failure.is_empty()) {
		return failure;
	}
	int order = 0;
	failure = _order(p_args.get("order", "selection"), order);
	if (!failure.is_empty()) {
		return failure;
	}
	SpriteFramesEditor *editor = nullptr;
	failure = _frames_editor(editor);
	if (!failure.is_empty()) {
		return failure;
	}

	const Ref<SpriteFrames> frames = target.frames;
	const int before = frames->get_frame_count(animation);
	const HistoryMark mark(target.history);
	if (editor->add_sheet_frames(frames, animation, sheet, grid.count, grid.size, grid.offset, grid.separation, cells, order) != OK || !mark.changed()) {
		return Read::error("conflict", "the editor recorded no action");
	}
	Array added;
	for (int i = before; i < frames->get_frame_count(animation); i++) {
		const Ref<AtlasTexture> atlas = frames->get_frame_texture(animation, i);
		Dictionary item;
		item["index"] = i;
		if (atlas.is_valid()) {
			const Rect2 region = atlas->get_region();
			item["region"] = rect_array(region);
			for (int cell = 0; cell < grid.count.x * grid.count.y; cell++) {
				if (_cell_region(grid, cell) == region) {
					item["cell"] = cell;
					break;
				}
			}
		}
		added.push_back(item);
	}
	Dictionary result;
	result["scene"] = target.path;
	result["node"] = target.node;
	result["animation"] = Read::safe_text(animation);
	result["sheet"] = sheet_path;
	result["frame_size"] = Array{ grid.size.x, grid.size.y };
	result["frame_count_before"] = before;
	result["frame_count_after"] = frames->get_frame_count(animation);
	result["added"] = added;
	result["history"] = "scene";
	return RAHNodeTools::_save(result, target.path, target.index, p_args.get("save", true));
}

Dictionary RAHArtTools::_animation_add(const Dictionary &p_args) {
	FramesTarget target;
	Dictionary failure = _frames(p_args, target, true);
	if (!failure.is_empty()) {
		return failure;
	}
	failure = _animation_name(p_args["name"]);
	if (!failure.is_empty()) {
		return failure;
	}
	const String name = p_args["name"];
	if (target.frames->has_animation(name)) {
		return _refused("conflict", "animation_exists", "an animation named " + Read::safe_text(name) + " exists already");
	}
	SpriteFramesEditor *editor = nullptr;
	failure = _frames_editor(editor);
	if (!failure.is_empty()) {
		return failure;
	}
	const HistoryMark mark(target.history);
	editor->add_animation(target.frames, target.sprite, name);
	if (!mark.changed() || !target.frames->has_animation(name)) {
		return Read::error("conflict", "the editor recorded no action");
	}
	Dictionary result;
	result["scene"] = target.path;
	result["node"] = target.node;
	result["animation"] = Read::safe_text(name);
	// The editor makes the new animation the node's current one, as selecting it in the list does.
	result["node_animation"] = Read::safe_text(String(target.sprite->call("get_animation")));
	result["history"] = "scene";
	return RAHNodeTools::_save(result, target.path, target.index, p_args.get("save", true));
}

Dictionary RAHArtTools::_animation_set(const Dictionary &p_args) {
	FramesTarget target;
	Dictionary failure = _frames(p_args, target, true);
	if (!failure.is_empty()) {
		return failure;
	}
	const String animation = p_args["animation"];
	if (animation.is_empty() || !target.frames->has_animation(animation)) {
		return _refused("not_found", "animation", "animation not found: " + Read::safe_text(animation));
	}
	if (p_args.has("fps") == p_args.has("loop")) {
		return Read::error("bad_argument", "give exactly one of fps and loop");
	}
	const Ref<SpriteFrames> frames = target.frames;
	Dictionary result;
	result["scene"] = target.path;
	result["node"] = target.node;
	result["animation"] = Read::safe_text(animation);
	double fps = 0;
	bool loop = false;
	if (p_args.has("fps")) {
		failure = _fps(p_args["fps"], fps);
		if (!failure.is_empty()) {
			return failure;
		}
		if (frames->get_animation_speed(animation) == fps) {
			Dictionary details;
			details["fps"] = fps;
			return _refused("bad_argument", "no_change", "the animation's speed is " + String::num(fps) + " already", details);
		}
		result["before"] = frames->get_animation_speed(animation);
	} else {
		if (p_args["loop"].get_type() != Variant::BOOL) {
			return Read::error("bad_argument", "loop must be a boolean");
		}
		loop = p_args["loop"];
		if (frames->get_animation_loop(animation) == loop) {
			Dictionary details;
			details["loop"] = loop;
			return _refused("bad_argument", "no_change", String("the animation's loop is ") + (loop ? "on" : "off") + " already", details);
		}
		result["before"] = frames->get_animation_loop(animation);
	}
	SpriteFramesEditor *editor = nullptr;
	failure = _frames_editor(editor);
	if (!failure.is_empty()) {
		return failure;
	}
	const HistoryMark mark(target.history);
	if (p_args.has("fps")) {
		// M6C-D21: one call is one undo step; the editor's own FPS command merges a drag of the spin box.
		editor->set_animation_speed(frames, animation, fps, UndoRedo::MERGE_DISABLE);
		result["after"] = frames->get_animation_speed(animation);
	} else {
		editor->set_animation_loop(frames, animation, loop);
		result["after"] = frames->get_animation_loop(animation);
	}
	if (!mark.changed()) {
		return Read::error("conflict", "the editor recorded no action");
	}
	result["history"] = "scene";
	return RAHNodeTools::_save(result, target.path, target.index, p_args.get("save", true));
}

void RAHArtTools::register_tools(RAHRegistry *p_registry) {
	const Array kinds{ "collision_polygon", "light_occluder", "polygon_2d", "mesh_2d" };
	const Array siblings{ "collision_polygon", "light_occluder" };
	const Array conversions{ "polygon_2d", "mesh_2d" };
	const Array orders{ "selection", "lr_tb", "lr_bt", "rl_tb", "rl_bt", "tb_lr", "tb_rl", "bt_lr", "bt_rl" };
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

	auto art_properties = [&](const Array &p_kinds, const String &p_scene_text, bool p_write) {
		Dictionary properties;
		properties["scene"] = field("string", Variant(), p_scene_text);
		properties["node"] = field("string", Variant(), "Path of a Sprite2D relative to the scene root (\".\" is the root).");
		properties["kind"] = choice_field(p_kinds, Variant(), "What to trace: collision_polygon and light_occluder add sibling nodes, polygon_2d and mesh_2d replace the sprite.");
		properties["simplification"] = field("number", 2.0, "The preview dialog's Simplification, 0.01 to 10 in steps of 0.01. Always the default unless given; the dialog's remembered value is never used.");
		properties["shrink"] = field("integer", 0, "The dialog's Shrink (Pixels), 0 to 10.");
		properties["grow"] = field("integer", 2, "The dialog's Grow (Pixels), 0 to 10.");
		if (p_write) {
			properties["save"] = field("boolean", true, "Save through the editor; false leaves unsaved edits.");
		}
		return properties;
	};

	{
		Tool tool;
		tool.name = "sprite_art_preview";
		tool.description = "Preview what the Sprite2D editor's four art commands would make for a Sprite2D, without changing anything: the traced polygons in node coordinates (and in texture pixels), the frame rectangle, the number of vertices and triangles for a mesh, and the nodes a call would create. The sprite's region, hframes, vframes, frame, flip, offset and centering are honored as the editor does. valid is false, with problem, where the real call would be refused for having nothing to create.";
		tool.properties = art_properties(kinds, scene_read, false);
		tool.required = Array{ "scene", "node", "kind" };
		tool.handler = callable_mp(this, &RAHArtTools::_preview);
		tool.read_only = true;
		tool.idempotent = true;
		tools.push_back(tool);
	}
	{
		Tool tool;
		tool.name = "sprite_art_create_sibling";
		tool.description = "Create CollisionPolygon2D or LightOccluder2D siblings from a Sprite2D's opaque pixels, as the Sprite2D editor's Create Sibling commands do: one node per traced island, added after the sprite's siblings (children of the sprite when it is the scene root), owned by the scene, with the sprite's transform. One undo step for the whole call (the editor records one step per island, known issue E35). Refused: sprites the Scene dock does not list or the scene does not own, an empty or image-less texture, parameters outside the dialog's ranges, and art with nothing to trace.";
		tool.properties = art_properties(siblings, scene_write, true);
		tool.required = Array{ "scene", "node", "kind" };
		tool.handler = callable_mp(this, &RAHArtTools::_create_sibling);
		tools.push_back(tool);
	}
	{
		Tool tool;
		tool.name = "sprite_art_convert";
		tool.description = "Replace a Sprite2D with a Polygon2D or MeshInstance2D traced from its opaque pixels, as the Sprite2D editor's Convert commands do (the node keeps its name and place; matching properties carry over). One undo step. Unlike the editor's Convert, which skips Change Type's checks (known issue E36), inherited nodes and instanced scenes are refused (not_editable: inherited, foreign, instance); the scene root is allowed. Refused: an empty or image-less texture, parameters outside the dialog's ranges, and art with nothing to trace.";
		tool.properties = art_properties(conversions, scene_write, true);
		tool.required = Array{ "scene", "node", "kind" };
		tool.handler = callable_mp(this, &RAHArtTools::_convert);
		tool.destructive = true;
		tools.push_back(tool);
	}
	{
		Tool tool;
		tool.name = "sprite_frames_info";
		tool.description = "List the SpriteFrames of an AnimatedSprite2D or AnimatedSprite3D from the live scene, including unsaved edits: each animation's name, speed, loop and frames (texture, or atlas and region, and duration), whether the frames are stored in the scene (in_scene) and read-only. With sheet, also the sheet's size, the Auto Slice estimate of its grid (estimated) and, with h and v, the region of every cell the grid would give. Use it to plan sprite_frames_add_from_sheet.";
		Dictionary properties;
		properties["scene"] = field("string", Variant(), scene_read);
		properties["node"] = field("string", Variant(), "Path of an AnimatedSprite2D or AnimatedSprite3D relative to the scene root.");
		properties["sheet"] = field("string", Variant(), "A res:// Texture2D file to slice; adds its size, the Auto Slice estimate and, with h and v, the cell regions.");
		properties["h"] = field("integer", Variant(), "Frames across, 1 to 128 (with sheet).");
		properties["v"] = field("integer", Variant(), "Frames down, 1 to 128 (with sheet).");
		properties["frame_size"] = array_field("integer", "Frame width and height in pixels, [w, h]. Default: what the dialog computes from h, v, separation and offset.");
		properties["separation"] = array_field("integer", "Gap between frames in pixels, [x, y]. Default [0, 0].");
		properties["offset"] = array_field("integer", "Offset of the first frame in pixels, [x, y]. Default [0, 0].");
		tool.properties = properties;
		tool.required = Array{ "scene", "node" };
		tool.handler = callable_mp(this, &RAHArtTools::_frames_info);
		tool.read_only = true;
		tool.idempotent = true;
		tools.push_back(tool);
	}
	{
		Tool tool;
		tool.name = "sprite_frames_add_from_sheet";
		tool.description = "Append frames cut from a sprite sheet to an animation, as the SpriteFrames editor's Add Frames from Sprite Sheet dialog does: one AtlasTexture per chosen cell, duration 1, region cell by cell; cells are numbered h * y + x. The grid is h by v frames (frame_size defaults to what the dialog computes in its frame-count mode), with separation and offset, and must lie inside the texture. cells lists the chosen cells in selection order (omit it for Select All); order sorts them as the dialog's Frame Order does. One undo step. The animation is named in the call: the panel's selected animation and the node's animation are not changed. The frames must be stored in this scene (not an external .tres) and not read-only.";
		Dictionary properties;
		properties["scene"] = field("string", Variant(), scene_write);
		properties["node"] = field("string", Variant(), "Path of an AnimatedSprite2D or AnimatedSprite3D relative to the scene root.");
		properties["animation"] = field("string", Variant(), "Name of an existing animation of the node's SpriteFrames.");
		properties["sheet"] = field("string", Variant(), "A res:// Texture2D file.");
		properties["h"] = field("integer", Variant(), "Frames across, 1 to 128.");
		properties["v"] = field("integer", Variant(), "Frames down, 1 to 128.");
		properties["frame_size"] = array_field("integer", "Frame width and height in pixels, [w, h]. Default: what the dialog computes from h, v, separation and offset.");
		properties["separation"] = array_field("integer", "Gap between frames in pixels, [x, y]. Default [0, 0].");
		properties["offset"] = array_field("integer", "Offset of the first frame in pixels, [x, y]. Default [0, 0].");
		properties["cells"] = array_field("integer", "Cell indices (h * y + x) in the order they would be clicked; no repeats. Omit for every cell.");
		properties["order"] = choice_field(orders, "selection", "Frame Order: selection (as listed), or by row (lr_tb, lr_bt, rl_tb, rl_bt) or by column (tb_lr, tb_rl, bt_lr, bt_rl).");
		properties["save"] = field("boolean", true, "Save through the editor; false leaves unsaved edits.");
		tool.properties = properties;
		tool.required = Array{ "scene", "node", "animation", "sheet", "h", "v" };
		tool.handler = callable_mp(this, &RAHArtTools::_add_from_sheet);
		tools.push_back(tool);
	}
	{
		Tool tool;
		tool.name = "sprite_frames_animation_add";
		tool.description = "Add an empty animation with a given name to an AnimatedSprite2D or AnimatedSprite3D's SpriteFrames, as the editor's Add Animation button does (which names it new_animation and needs a rename). One undo step. As in the editor, the new animation becomes the node's current animation. Names with '/' or ',' are refused (the editor would silently change them); an existing name is a conflict.";
		Dictionary properties;
		properties["scene"] = field("string", Variant(), scene_write);
		properties["node"] = field("string", Variant(), "Path of an AnimatedSprite2D or AnimatedSprite3D relative to the scene root.");
		properties["name"] = field("string", Variant(), "The new animation's name.");
		properties["save"] = field("boolean", true, "Save through the editor; false leaves unsaved edits.");
		tool.properties = properties;
		tool.required = Array{ "scene", "node", "name" };
		tool.handler = callable_mp(this, &RAHArtTools::_animation_add);
		tools.push_back(tool);
	}
	{
		Tool tool;
		tool.name = "sprite_frames_animation_set";
		tool.description = "Set an animation's speed (fps, 0 to 120 in steps of 0.01) or loop flag, as the SpriteFrames editor does; exactly one of the two per call. One undo step (the editor's own speed field merges a drag into one step). A value equal to the current one is refused (no_change).";
		Dictionary properties;
		properties["scene"] = field("string", Variant(), scene_write);
		properties["node"] = field("string", Variant(), "Path of an AnimatedSprite2D or AnimatedSprite3D relative to the scene root.");
		properties["animation"] = field("string", Variant(), "Name of an existing animation.");
		properties["fps"] = field("number", Variant(), "Frames per second, 0 to 120, a multiple of 0.01.");
		properties["loop"] = field("boolean", Variant(), "Whether the animation loops.");
		properties["save"] = field("boolean", true, "Save through the editor; false leaves unsaved edits.");
		tool.properties = properties;
		tool.required = Array{ "scene", "node", "animation" };
		tool.handler = callable_mp(this, &RAHArtTools::_animation_set);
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
