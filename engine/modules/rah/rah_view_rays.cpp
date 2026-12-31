/**************************************************************************/
/*  rah_view_rays.cpp                                                     */
/**************************************************************************/
/*  Redot Application Harness (RAH). MIT License. See LICENSE.            */
/**************************************************************************/

#include "rah_view_3d.h"

#include "core/math/triangle_mesh.h"
#include "core/templates/local_vector.h"
#include "scene/3d/camera_3d.h"
#include "scene/3d/mesh_instance_3d.h"
#include "scene/resources/mesh.h"

namespace {
struct Candidate {
	String path;
	Transform3D local;
	Transform3D world;
	Ref<TriangleMesh> triangles;
};

struct Hit {
	String node;
	Vector3 position;
	bool target_hit = false;
};

// Clip the segment to the camera planes. Mesh::generate_triangle_mesh caches
// its acceleration structure, shared by instances, requests and sample rays.
struct ViewRays {
	Projection inverse;
	Transform3D camera;
	Vector2 size;
	LocalVector<Candidate> meshes;

	Hit cast(Vector2 p_point, const String &p_target = String()) const {
		const real_t x = p_point.x * 2 / size.x - 1;
		const real_t y = 1 - p_point.y * 2 / size.y;
		const Vector4 a = inverse.xform(Vector4(x, y, -1, 1));
		const Vector4 b = inverse.xform(Vector4(x, y, 1, 1));
		Hit hit;
		if (a.w == 0 || b.w == 0) { return hit; }
		const Vector3 start = camera.xform(Vector3(a.x, a.y, a.z) / a.w);
		const Vector3 end = camera.xform(Vector3(b.x, b.y, b.z) / b.w);
		real_t best = INFINITY;
		for (const Candidate &mesh : meshes) {
			Vector3 point, normal;
			if (!mesh.triangles->intersect_segment(mesh.local.xform(start), mesh.local.xform(end), point, normal)) { continue; }
			const Vector3 world = mesh.world.xform(point);
			const real_t distance = start.distance_squared_to(world);
			if (!Math::is_finite(distance)) { continue; }
			const bool target = mesh.path == p_target;
			hit.target_hit |= target;
			if (distance < best || (target && distance == best)) {
				best = distance;
				hit.node = mesh.path;
				hit.position = world;
			}
		}
		return hit;
	}
};
} // namespace

Array rah_view_rays(Node *p_scene, Camera3D *p_camera, const Vector2 &p_size, const Vector<MeshInstance3D *> &p_meshes, Array p_objects, const Array &p_points) {
	ViewRays rays;
	rays.camera = p_camera->get_camera_transform();
	rays.inverse = p_camera->get_camera_projection().inverse();
	rays.size = p_size;
	for (MeshInstance3D *instance : p_meshes) {
		const Ref<TriangleMesh> triangles = instance->get_mesh()->generate_triangle_mesh();
		const Transform3D world = instance->get_global_transform();
		rays.meshes.push_back(Candidate{ String(p_scene->get_path_to(instance)), world.affine_inverse(), world, triangles });
	}
	Array picks;
	for (const Array &point : p_points) {
		const Vector2 pixel(point[0], point[1]);
		Dictionary pick;
		pick["point"] = point;
		if (!Rect2(Vector2(), p_size).has_point(pixel)) {
			pick["status"] = "outside";
		} else {
			const Hit hit = rays.cast(pixel);
			pick["status"] = hit.node.is_empty() ? "miss" : "hit";
			if (!hit.node.is_empty()) {
				pick["node"] = hit.node;
				pick["position"] = Array{ hit.position.x, hit.position.y, hit.position.z };
			}
		}
		picks.push_back(pick);
	}

	for (Dictionary row : p_objects) {
		if (!row.has("bounds")) { continue; }
		const Array bounds = row["bounds"];
		const String target = row["node"];
		int samples = 0, blocked = 0;
		Array blockers;
		for (int y = 0; y < 3; y++) {
			for (int x = 0; x < 3; x++) {
				const Vector2 pixel(real_t(bounds[0]) + real_t(bounds[2]) * (x + 0.5) / 3,
						real_t(bounds[1]) + real_t(bounds[3]) * (y + 0.5) / 3);
				const Hit hit = rays.cast(pixel, target);
				if (!hit.target_hit) { continue; }
				samples++;
				if (hit.node != target) {
					blocked++;
					if (!blockers.has(hit.node)) { blockers.push_back(hit.node); }
				}
			}
		}
		row["samples"] = samples;
		row["blocked"] = blocked;
		row["blockers"] = blockers;
		row["occlusion"] = !samples ? "unknown" : !blocked ? "clear" : blocked == samples ? "blocked" : "partial";
	}
	return picks;
}
