/**************************************************************************/
/*  Redot Application Harness (RAH). MIT License. See LICENSE.            */
/**************************************************************************/

#include "rah_view_3d.h"

#include "core/math/aabb.h"
#include "core/math/face3.h"
#include "core/math/projection.h"
#include "core/math/transform_3d.h"
#include "scene/3d/camera_3d.h"
#include "scene/3d/mesh_instance_3d.h"
#include "scene/resources/mesh.h"

namespace {
// Clip homogeneous coordinates before dividing by w. A triangle gains at
// most one vertex per plane, including when the camera is inside a mesh.
real_t plane_distance(const Vector4 &p_vertex, int p_plane) {
	const real_t component = p_vertex[p_plane / 2];
	return p_vertex.w + (p_plane % 2 ? -component : component);
}

int clip_plane(const Vector4 *p_in, int p_count, Vector4 *r_out, int p_plane, bool &r_clipped) {
	int count = 0;
	Vector4 prev = p_in[p_count - 1];
	real_t from = plane_distance(prev, p_plane);
	for (int i = 0; i < p_count; i++) {
		const Vector4 &cur = p_in[i];
		const real_t to = plane_distance(cur, p_plane);
		if ((from < 0 && to > 0) || (from > 0 && to < 0)) {
			r_out[count++] = prev.lerp(cur, from / (from - to));
		}
		if (to >= 0) {
			r_out[count++] = cur;
		} else {
			r_clipped = true;
		}
		prev = cur;
		from = to;
	}
	return count;
}
} // namespace

Dictionary rah_view_bounds(Camera3D *p_camera, MeshInstance3D *p_mesh, const Vector2 &p_size) {
	const Vector<Face3> faces = p_mesh->get_mesh()->get_faces();
	if (faces.is_empty()) { return Dictionary{ { "status", "empty" } }; }
	const Projection projection = p_camera->get_camera_projection();
	const Transform3D to_view = p_camera->get_camera_transform().affine_inverse() * p_mesh->get_global_transform();
	bool in_front = false, clipped = false, visible = false, near_clipped = false;
	AABB local_bounds(faces[0].vertex[0], Vector3());
	Vector2 low = p_size, high;
	Vector4 buffers[2][9];
	for (const Face3 &face : faces) {
		for (int i = 0; i < 3; i++) {
			local_bounds.expand_to(face.vertex[i]);
			const Vector3 v = to_view.xform(face.vertex[i]);
			in_front |= v.z < 0;
			buffers[0][i] = projection.xform(Vector4(v.x, v.y, v.z, 1));
			if (!buffers[0][i].is_finite()) { return Dictionary{ { "status", "invalid" } }; }
		}
		// Plane 4 is the near plane (clip z + w), which also holds for
		// orthographic projections. It runs after the side planes, so a cut
		// here only counts when part of the triangle survives every plane.
		int count = 3;
		bool face_near = false;
		for (int plane = 0; plane < 6 && count >= 3; plane++) {
			count = clip_plane(buffers[plane % 2], count, buffers[1 - plane % 2], plane, plane == 4 ? face_near : clipped);
		}
		clipped |= face_near;
		if (count < 3) { continue; }
		near_clipped |= face_near;
		for (int i = 0; i < count; i++) {
			const Vector4 &v = buffers[0][i];
			if (v.w <= 0) { continue; }
			const Vector2 pixel = (Vector2(v.x, -v.y) / v.w + Vector2(1, 1)) * 0.5 * p_size;
			low = low.min(pixel);
			high = high.max(pixel);
			visible = true;
		}
	}
	if (!visible) { return Dictionary{ { "status", in_front ? "outside" : "behind" } }; }
	low = low.max(Vector2());
	high = high.min(p_size);
	const Vector2 extent = high - low;
	Dictionary result;
	result["status"] = "in_view";
	result["bounds"] = Array{ low.x, low.y, extent.x, extent.y };
	result["clipped"] = clipped;
	// Warning heuristic only: the camera sits inside the undeformed local
	// vertex box, which does not prove it is inside the mesh surface.
	const Vector3 camera_local = to_view.affine_inverse().xform(Vector3());
	const bool camera_inside_bounds = local_bounds.has_point(camera_local);
	result["near_clipped"] = near_clipped;
	result["camera_inside_bounds"] = camera_inside_bounds;
	result["camera_clip_risk"] = near_clipped || (camera_inside_bounds && extent.x >= p_size.x * 0.9 && extent.y >= p_size.y * 0.9);
	return result;
}
