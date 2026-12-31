/**************************************************************************/
/*  rah_navigation_path.cpp                                               */
/**************************************************************************/
/*  Redot Application Harness (RAH). MIT License. See LICENSE.            */
/**************************************************************************/

#include "rah_node_tools.h"

#include "rah_read_support.h"

#ifndef NAVIGATION_3D_DISABLED
#include "core/config/project_settings.h"
#include "scene/3d/navigation/navigation_region_3d.h"
#include "scene/resources/navigation_mesh.h"
#include "servers/navigation_3d/navigation_server_3d.h"
#endif // NAVIGATION_3D_DISABLED

namespace {

// Keeps the synchronous map build of the temporary copy bounded.
constexpr int MAX_PATH_QUERY_POLYGONS = 500000;

Dictionary path_refused(const String &p_reason, const String &p_message, Dictionary p_details = Dictionary()) {
	p_details["reason"] = p_reason;
	return RAHReadSupport::error("bad_argument", p_message, p_details);
}

#ifndef NAVIGATION_3D_DISABLED

Array path_point_out(const Vector3 &p_point) {
	return Array{ double(p_point.x), double(p_point.y), double(p_point.z) };
}

#endif // NAVIGATION_3D_DISABLED

} // namespace

// Read only. Queries a route over a private copy of one region: a temporary map and region that hold the region's
// current navigation mesh and global transform. The scene's own region and map are never changed or updated.
Dictionary RAHNodeTools::_navigation_path_3d(const Dictionary &p_args) {
#ifdef NAVIGATION_3D_DISABLED
	return path_refused("unavailable", "3D navigation is disabled in this build");
#else
	Vector3 start;
	Vector3 end;
	if (!_vector3_arg(p_args["start"], start) || !Math::is_finite(start.length_squared())) {
		return path_refused("bad_vector", "start must be an array of three finite numbers");
	}
	if (!_vector3_arg(p_args["end"], end) || !Math::is_finite(end.length_squared())) {
		return path_refused("bad_vector", "end must be an array of three finite numbers");
	}
	const real_t tolerance = p_args.get("tolerance", 0.5);
	if (!Math::is_finite(tolerance) || tolerance < 0) {
		return path_refused("bad_tolerance", "tolerance must be a finite number of zero or more");
	}

	String scene_path;
	int index;
	Node *root = nullptr;
	Node *node = nullptr;
	Dictionary failure = _open(p_args["scene"], scene_path, index, root);
	if (!failure.is_empty()) {
		return failure;
	}
	failure = _address(root, p_args["node"], node);
	if (!failure.is_empty()) {
		return failure;
	}
	NavigationRegion3D *region = Object::cast_to<NavigationRegion3D>(node);
	if (!region) {
		return path_refused("not_navigation_region", "node must be a NavigationRegion3D");
	}
	if (!region->is_enabled()) {
		return path_refused("disabled", "the navigation region is disabled");
	}
	if (!region->is_inside_tree()) {
		return path_refused("not_in_tree", "the navigation region is not in the edited scene tree");
	}
	const Ref<NavigationMesh> mesh = region->get_navigation_mesh();
	if (mesh.is_null() || mesh->get_polygon_count() == 0 || mesh->get_vertices().is_empty()) {
		return path_refused("unbaked", "the navigation region has no baked navigation mesh");
	}
	if (mesh->get_polygon_count() > MAX_PATH_QUERY_POLYGONS) {
		Dictionary details;
		details["polygons"] = mesh->get_polygon_count();
		details["limit"] = MAX_PATH_QUERY_POLYGONS;
		return path_refused("too_large", "the navigation mesh has too many polygons for a path check", details);
	}
	const Transform3D transform = region->get_global_transform();
	if (!transform.is_finite()) {
		return path_refused("bad_transform", "the navigation region's global transform is not finite");
	}
	const uint32_t layers = region->get_navigation_layers();

	NavigationServer3D *server = NavigationServer3D::get_singleton();
	if (!server) {
		return RAHReadSupport::error("not_ready", "the 3D navigation server is not available");
	}
	const RID map = server->map_create();
	if (!map.is_valid()) {
		return RAHReadSupport::error("not_ready", "the 3D navigation server cannot create maps");
	}
	const RID copy = server->region_create();
	if (!copy.is_valid()) {
		server->free(map);
		return RAHReadSupport::error("not_ready", "the 3D navigation server cannot create regions");
	}

	// The map stays inactive, so the server never processes it; one forced update builds it at once.
	server->map_set_use_async_iterations(map, false);
	// Match World3D's project defaults, including how nearby edges are merged.
	const real_t cell_size = GLOBAL_GET("navigation/3d/default_cell_size");
	const real_t cell_height = GLOBAL_GET("navigation/3d/default_cell_height");
	server->map_set_cell_size(map, cell_size);
	server->map_set_cell_height(map, cell_height);
	server->map_set_up(map, GLOBAL_GET("navigation/3d/default_up"));
	server->map_set_merge_rasterizer_cell_scale(map, GLOBAL_GET("navigation/3d/merge_rasterizer_cell_scale"));
	server->map_set_use_edge_connections(map, GLOBAL_GET("navigation/3d/use_edge_connections"));
	server->map_set_edge_connection_margin(map, GLOBAL_GET("navigation/3d/default_edge_connection_margin"));
	server->region_set_use_async_iterations(copy, false);
	server->region_set_enabled(copy, true);
	server->region_set_use_edge_connections(copy, region->get_use_edge_connections());
	server->region_set_navigation_layers(copy, layers);
	server->region_set_transform(copy, transform);
	server->region_set_navigation_mesh(copy, mesh);
	server->region_set_map(copy, map);
	server->map_force_update(map);

	Vector<Vector3> points;
	Vector3 nearest_start;
	Vector3 nearest_end;
	const bool built = server->map_get_iteration_id(map) != 0;
	if (built) {
		points = server->map_get_path(map, start, end, true, layers);
		if (!points.is_empty()) {
			nearest_start = server->map_get_closest_point(map, start);
			nearest_end = server->map_get_closest_point(map, end);
		}
	}
	server->free(copy);
	server->free(map);
	if (!built) {
		return RAHReadSupport::error("not_ready", "the temporary navigation map could not be built");
	}

	Dictionary result;
	result["scene"] = scene_path;
	result["node"] = String(root->get_path_to(region));
	result["cell_mismatch"] = cell_size > mesh->get_cell_size() || cell_height > mesh->get_cell_height();
	Array path;
	bool finite = true;
	double distance = 0;
	for (int i = 0; i < points.size(); i++) {
		finite = finite && points[i].is_finite();
		if (i > 0) {
			distance += double(points[i - 1].distance_to(points[i]));
		}
		path.push_back(path_point_out(points[i]));
	}
	if (points.is_empty() || !finite || !Math::is_finite(distance)) {
		result["reachable"] = false;
		result["reason"] = "no_path";
		result["path"] = Array();
		return result;
	}

	const Vector3 first = points[0];
	const Vector3 last = points[points.size() - 1];
	const double start_error = double(start.distance_to(first));
	const double end_error = double(end.distance_to(last));
	if (!Math::is_finite(start_error) || !Math::is_finite(end_error)) {
		return path_refused("bad_vector", "endpoint distance exceeds the supported range");
	}
	// A partial route can end on the wrong island even within a generous caller tolerance.
	const bool complete = first.distance_to(nearest_start) <= 1e-4 && last.distance_to(nearest_end) <= 1e-4;
	const bool on_mesh = start_error <= tolerance && end_error <= tolerance;

	result["reachable"] = complete && on_mesh;
	if (!complete) {
		result["reason"] = "partial";
	} else if (!on_mesh) {
		result["reason"] = "off_mesh";
	}
	result["path"] = path;
	result["distance"] = distance;
	result["start_error"] = start_error;
	result["end_error"] = end_error;
	return result;
#endif // NAVIGATION_3D_DISABLED
}
