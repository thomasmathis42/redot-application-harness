/**************************************************************************/
/*  rah_navigation_bake.cpp                                               */
/**************************************************************************/
/*  Redot Application Harness (RAH). MIT License. See LICENSE.            */
/**************************************************************************/

#include "rah_node_tools.h"

#include "rah_read_support.h"

#include "core/object/undo_redo.h"
#include "editor/editor_node.h"
#include "editor/editor_undo_redo_manager.h"

#ifndef NAVIGATION_3D_DISABLED
#include "scene/3d/navigation/navigation_region_3d.h"
#include "scene/resources/3d/navigation_mesh_source_geometry_data_3d.h"
#include "scene/resources/navigation_mesh.h"
#include "servers/navigation_3d/navigation_server_3d.h"
#endif // NAVIGATION_3D_DISABLED

using Read = RAHReadSupport;

namespace {

// Preflight limits: keep a synchronous editor bake bounded.
constexpr int64_t MAX_SOURCE_VERTICES = 1000000;
constexpr int64_t MAX_SOURCE_TRIANGLES = 1000000;
constexpr double MAX_GRID_COLUMNS = 16.0 * 1024.0 * 1024.0; // Cells on the XZ plane.
constexpr double MAX_GRID_LAYERS = 8191.0; // Recast stores span heights in 13 bits.

Dictionary nav_refused(const String &p_reason, const String &p_message, Dictionary p_details = Dictionary()) {
	p_details["reason"] = p_reason;
	return Read::error("bad_argument", p_message, p_details);
}

} // namespace

Dictionary RAHNodeTools::_navigation_bake_3d(const Dictionary &p_args) {
#ifdef NAVIGATION_3D_DISABLED
	return nav_refused("unavailable", "3D navigation is disabled in this build");
#else
	String path;
	int index;
	Node *root = nullptr;
	Node *node = nullptr;
	Dictionary failure = _open(p_args["scene"], path, index, root);
	if (!failure.is_empty()) { return failure; }
	failure = _local_node(root, p_args["node"], node);
	if (!failure.is_empty()) { return failure; }
	NavigationRegion3D *region = Object::cast_to<NavigationRegion3D>(node);
	if (!region) {
		return nav_refused("not_navigation_region", "node must be a NavigationRegion3D");
	}
	failure = _parent(root, region);
	if (!failure.is_empty()) { return failure; }
	NavigationServer3D *server = NavigationServer3D::get_singleton();
	if (!server) {
		return Read::error("not_ready", "the 3D navigation server is not available");
	}

	// Work on a private copy: the region's mesh may be shared or saved in its own file.
	const Ref<NavigationMesh> previous = region->get_navigation_mesh();
	Ref<NavigationMesh> baked;
	if (previous.is_valid()) {
		if (region->is_baking()) {
			return Read::error("conflict", "this navigation region is already baking");
		}
		baked = previous->duplicate(false);
		if (baked.is_null()) {
			return Read::error("internal", "navigation mesh settings could not be copied");
		}
		baked->clear();
	} else {
		baked.instantiate();
	}
	if (baked->get_source_geometry_mode() != NavigationMesh::SOURCE_GEOMETRY_ROOT_NODE_CHILDREN) {
		return nav_refused("source_mode", "only the root node children source geometry mode is supported");
	}
	const real_t cell_size = baked->get_cell_size();
	const real_t cell_height = baked->get_cell_height();
	if (!Math::is_finite(cell_size) || !Math::is_finite(cell_height) || cell_size <= 0 || cell_height <= 0) {
		return nav_refused("bad_settings", "navigation mesh cell size and height must be positive and finite");
	}
	// Recast doubles the voxel radius into a byte and converts other sizes to signed integers.
	if (!(baked->get_agent_radius() / cell_size <= 127) ||
			!(baked->get_agent_height() / cell_height <= MAX_GRID_LAYERS) ||
			!(baked->get_agent_max_climb() / cell_height <= MAX_GRID_LAYERS) ||
			!(double(baked->get_edge_max_length() / cell_size) < INT32_MAX) ||
			!(double(baked->get_border_size() / cell_size) < INT32_MAX) ||
			!(baked->get_region_min_size() <= 46340) || !(baked->get_region_merge_size() <= 46340) ||
			!(baked->get_vertices_per_polygon() <= 12)) {
		return nav_refused("bad_settings", "navigation mesh settings exceed supported bake ranges");
	}
	if (!region->get_global_transform().is_finite() || Math::is_zero_approx(region->get_global_transform().basis.determinant())) {
		return nav_refused("bad_transform", "navigation region needs an invertible transform");
	}

	Ref<NavigationMeshSourceGeometryData3D> source;
	source.instantiate();
	server->parse_source_geometry_data(baked, source, region);
	if (!source->has_data()) {
		return nav_refused("empty_geometry", "the region's children provide no source geometry");
	}
	const Vector<float> &vertices = source->get_vertices();
	const Vector<int> &indices = source->get_indices();
	Dictionary counts;
	counts["source_vertices"] = vertices.size() / 3;
	counts["source_triangles"] = indices.size() / 3;
	if (vertices.size() % 3 != 0 || indices.size() % 3 != 0 || vertices.is_empty() || indices.is_empty()) {
		return nav_refused("invalid_geometry", "parsed source geometry is malformed", counts);
	}
	if (vertices.size() / 3 > MAX_SOURCE_VERTICES || indices.size() / 3 > MAX_SOURCE_TRIANGLES) {
		counts["max_vertices"] = MAX_SOURCE_VERTICES;
		counts["max_triangles"] = MAX_SOURCE_TRIANGLES;
		return nav_refused("geometry_limit", "source geometry exceeds the bake limit", counts);
	}
	for (const float value : vertices) {
		if (!Math::is_finite(value)) {
			return nav_refused("invalid_geometry", "source geometry contains non-finite coordinates", counts);
		}
	}
	const int vertex_count_in = vertices.size() / 3;
	for (const int vertex : indices) {
		if (vertex < 0 || vertex >= vertex_count_in) {
			return nav_refused("invalid_geometry", "source geometry indexes a missing vertex", counts);
		}
	}

	AABB bounds = source->get_bounds();
	const AABB filter = baked->get_filter_baking_aabb();
	if (filter.has_volume()) {
		// Redot allocates the entire filter grid even for a tiny source mesh.
		bounds = filter;
		bounds.position += baked->get_filter_baking_aabb_offset();
	}
	if (!bounds.position.is_finite() || !bounds.size.is_finite() || !bounds.get_end().is_finite() || bounds.size.x <= 0 || bounds.size.z <= 0) {
		return nav_refused("empty_geometry", "source geometry has no area to bake inside the filter", counts);
	}
	const double border = MAX(0.0, double(baked->get_border_size()));
	const double columns = Math::ceil((double(bounds.size.x) + 2.0 * border) / cell_size) * Math::ceil((double(bounds.size.z) + 2.0 * border) / cell_size);
	const double layers = Math::ceil(double(bounds.size.y) / cell_height) + 1.0;
	if (!Math::is_finite(columns) || !Math::is_finite(layers) || columns > MAX_GRID_COLUMNS || layers > MAX_GRID_LAYERS) {
		Dictionary details = counts;
		details["grid_columns"] = columns;
		details["grid_layers"] = layers;
		details["max_grid_columns"] = MAX_GRID_COLUMNS;
		details["max_grid_layers"] = MAX_GRID_LAYERS;
		return nav_refused("grid_limit", "bake grid is too large; raise cell_size/cell_height or shrink the geometry", details);
	}

	server->bake_from_source_geometry_data(baked, source);
	const int vertex_count = baked->get_vertices().size();
	const int polygon_count = baked->get_polygon_count();
	if (vertex_count == 0 || polygon_count == 0) {
		return nav_refused("unwalkable", "the bake produced no walkable polygons", counts);
	}

	EditorUndoRedoManager *manager = EditorUndoRedoManager::get_singleton();
	manager->create_action(TTR("Bake NavigationMesh"), UndoRedo::MERGE_DISABLE, region);
	manager->add_do_property(region, "navigation_mesh", baked);
	manager->add_undo_property(region, "navigation_mesh", previous);
	manager->commit_action();
	if (region->get_navigation_mesh() != baked) {
		return Read::error("internal", "baked navigation mesh was not assigned to the region");
	}

	Dictionary result;
	result["scene"] = path;
	result["node"] = String(root->get_path_to(region));
	result["history"] = "scene";
	result["vertex_count"] = vertex_count;
	result["polygon_count"] = polygon_count;
	return _save(result, path, index, p_args.get("save", true));
#endif // NAVIGATION_3D_DISABLED
}
