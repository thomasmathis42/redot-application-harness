/**************************************************************************/
/*  Redot Application Harness (RAH). MIT License. See LICENSE.            */
/**************************************************************************/

#include "rah_view_3d.h"

#include "core/math/triangle_mesh.h"
#include "core/templates/hash_map.h"
#include "scene/3d/camera_3d.h"
#include "scene/3d/mesh_instance_3d.h"
#include "scene/main/viewport.h"
#include "scene/resources/mesh.h"

namespace {
String excluded(MeshInstance3D *p_instance, Camera3D *p_camera) {
	if (p_instance->get_viewport() != p_camera->get_viewport()) { return "other_viewport"; }
	if (!p_instance->is_visible_in_tree() || p_instance->get_cast_shadows_setting() == GeometryInstance3D::SHADOW_CASTING_SETTING_SHADOWS_ONLY) { return "hidden"; }
	if (!(p_instance->get_layer_mask() & p_camera->get_cull_mask())) { return "layer_masked"; }
	if (p_instance->get_mesh().is_null()) { return "empty"; }
	const Transform3D transform = p_instance->get_global_transform();
	if (!transform.is_finite() || transform.basis.determinant() == 0) { return "invalid"; }
	return String();
}

// Include unrequested meshes as potential blockers. Never report an unobstructed
// ray from a partial scan when a scene is too large to inspect synchronously.
String gather(Node *p_scene, Camera3D *p_camera, Vector<MeshInstance3D *> &r_meshes) {
	Vector<Node *> nodes{ p_scene };
	int64_t triangles = 0;
	for (int i = 0; i < nodes.size(); i++) {
		Node *node = nodes[i];
		if (Object::cast_to<Viewport>(node)) { continue; }
		const int children = node->get_child_count();
		if (children > 10000 - nodes.size()) { return "limit"; }
		for (int j = 0; j < children; j++) { nodes.push_back(node->get_child(j)); }
		MeshInstance3D *instance = Object::cast_to<MeshInstance3D>(node);
		if (!instance || !excluded(instance, p_camera).is_empty()) { continue; }
		if (r_meshes.size() >= 512 || String(p_scene->get_path_to(instance)).length() > 512) { return "limit"; }
		const Ref<Mesh> mesh = instance->get_mesh();
		// Dynamic surfaces can change without invalidating the engine's cached
		// triangle acceleration structure. Do not use stale geometry for picks.
		if (mesh->is_class("ImmediateMesh")) { return "unsupported_geometry"; }
		const int64_t before = triangles;
		for (int s = 0; s < mesh->get_surface_count(); s++) {
			const Mesh::PrimitiveType type = mesh->surface_get_primitive_type(s);
			if (type != Mesh::PRIMITIVE_TRIANGLES && type != Mesh::PRIMITIVE_TRIANGLE_STRIP) { continue; }
			const uint64_t format = mesh->surface_get_format(s);
			if (format & (Mesh::ARRAY_FLAG_USES_EMPTY_VERTEX_ARRAY | Mesh::ARRAY_FLAG_USE_DYNAMIC_UPDATE)) { return "unsupported_geometry"; }
			const int n = (format & Mesh::ARRAY_FORMAT_INDEX) ? mesh->surface_get_array_index_len(s) : mesh->surface_get_array_len(s);
			if (n == 0) { continue; }
			if (n < 3 || (type == Mesh::PRIMITIVE_TRIANGLES && n % 3)) { return "unsupported_geometry"; }
			triangles += type == Mesh::PRIMITIVE_TRIANGLES ? n / 3 : n - 2;
			if (triangles > 500000) { return "limit"; }
		}
		if (triangles == before) { continue; }
		const Ref<TriangleMesh> shape = mesh->generate_triangle_mesh();
		if (shape.is_null() || !shape->is_valid()) { return "unsupported_geometry"; }
		r_meshes.push_back(instance);
	}
	return String();
}
} // namespace

Dictionary rah_view_sample(Node *p_scene, const Dictionary &p_request) {
	Viewport *viewport = p_scene->get_viewport();
	const Vector2 size = viewport->get_visible_rect().size;
	Camera3D *camera = viewport->get_camera_3d();
	Dictionary row;
	row["size"] = Array{ size.x, size.y };
	if (!camera) {
		row["status"] = "no_camera";
		return row;
	}
	row["camera"] = String(p_scene->get_path_to(camera));
	const real_t determinant = camera->get_camera_projection().determinant();
	if (!Math::is_finite(determinant) || determinant == 0 || !size.is_finite() || size.x <= 0 || size.y <= 0 || !camera->get_camera_transform().is_finite()) {
		row["status"] = "invalid_camera";
		return row;
	}
	Vector<MeshInstance3D *> meshes;
	const String failure = gather(p_scene, camera, meshes);
	if (!failure.is_empty()) {
		row["status"] = failure;
		return row;
	}
	Array objects, risks;
	const bool clearance = bool(p_request.get("clearance", false));
	HashMap<MeshInstance3D *, Dictionary> bounds_cache;
	for (const String &path : Array(p_request.get("nodes", Array()))) {
		Node *node = p_scene->get_node_or_null(NodePath(path));
		MeshInstance3D *instance = Object::cast_to<MeshInstance3D>(node);
		const String reason = instance ? excluded(instance, camera) : String(node ? "not_mesh" : "missing");
		Dictionary object;
		if (reason.is_empty()) {
			object = rah_view_bounds(camera, instance, size);
			if (clearance) { bounds_cache.insert(instance, object.duplicate()); }
			if (bool(object.get("camera_clip_risk", false))) { risks.push_back(path); }
		} else {
			object["status"] = reason;
		}
		object["node"] = path;
		objects.push_back(object);
	}
	// Clearance scans every gathered mesh, including unrequested walls and
	// cover, for real near-plane cuts only. Box-only heuristics are excluded.
	if (clearance) {
		Array cut;
		int64_t count = 0;
		for (MeshInstance3D *instance : meshes) {
			HashMap<MeshInstance3D *, Dictionary>::Iterator cached = bounds_cache.find(instance);
			const Dictionary bounds = cached ? cached->value : rah_view_bounds(camera, instance, size);
			const String status = bounds.get("status", String());
			if (status != "in_view" && status != "outside" && status != "behind") {
				row["status"] = "unsupported_geometry";
				return row;
			}
			if (!bool(bounds.get("near_clipped", false))) { continue; }
			count++;
			if (cut.size() < 16) { cut.push_back(String(p_scene->get_path_to(instance))); }
		}
		Dictionary summary;
		summary["status"] = count ? "intersecting" : "clear";
		summary["nodes"] = cut;
		summary["count"] = count;
		summary["truncated"] = count > cut.size();
		row["clearance"] = summary;
	}
	row["status"] = "ok";
	row["camera_clip_risks"] = risks;
	row["picks"] = rah_view_rays(p_scene, camera, size, meshes, objects, p_request.get("points", Array()));
	if (clearance) {
		for (Dictionary object : objects) {
			if (!object.has("bounds")) { continue; }
			const Array bounds = object["bounds"];
			const double area = (double(bounds[2]) / size.x) * (double(bounds[3]) / size.y);
			object["bounds_fraction"] = CLAMP(area, 0.0, 1.0);
			// A clear line of sight can start inside the subject.
			const String occlusion = object["occlusion"];
			if (bool(object["near_clipped"])) {
				object["framing"] = "near_cut";
			} else if (bool(object["camera_inside_bounds"])) {
				object["framing"] = "inside_bounds";
			} else {
				object["framing"] = occlusion == "clear" ? String("visible") : occlusion;
			}
		}
	}
	row["objects"] = objects;
	return row;
}
