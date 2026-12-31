/**************************************************************************/
/*  rah_mesh_collision.cpp                                                */
/**************************************************************************/
/*  Redot Application Harness (RAH). MIT License. See LICENSE.            */
/**************************************************************************/

#include "rah_mesh_collision.h"

#include "rah_read_support.h"

#include "scene/3d/mesh_instance_3d.h"
#include "scene/resources/mesh.h"

#ifndef PHYSICS_3D_DISABLED
#include "scene/3d/physics/collision_shape_3d.h"
#include "scene/3d/physics/static_body_3d.h"
#include "scene/resources/3d/concave_polygon_shape_3d.h"
#include "scene/resources/3d/convex_polygon_shape_3d.h"
#endif // PHYSICS_3D_DISABLED

namespace {

Dictionary refuse(const String &p_code, const String &p_reason, const String &p_kind, const String &p_message, Dictionary p_details = Dictionary()) {
	p_details["reason"] = p_reason;
	p_details["kind"] = p_kind;
	return RAHReadSupport::error(p_code, p_message, p_details);
}

#ifndef PHYSICS_3D_DISABLED

bool all_finite(const Vector<Vector3> &p_points) {
	for (const Vector3 &point : p_points) {
		if (!point.is_finite()) {
			return false;
		}
	}
	return true;
}

real_t extent(const Vector<Vector3> &p_points) {
	if (p_points.is_empty()) {
		return 0;
	}
	AABB bounds(p_points[0], Vector3());
	for (const Vector3 &point : p_points) {
		bounds.expand_to(point);
	}
	return bounds.get_longest_axis_size();
}

// True when the points span a volume, so a convex hull of them is a solid and not a point, line or flat sheet.
bool has_volume(const Vector<Vector3> &p_points) {
	const real_t scale = extent(p_points);
	if (p_points.size() < 4 || !Math::is_finite(scale) || scale <= real_t(1e-6)) {
		return false;
	}
	const real_t tolerance = scale * real_t(1e-5);
	const Vector3 first = p_points[0];
	Vector3 second = first;
	real_t best = 0;
	for (const Vector3 &point : p_points) {
		const real_t distance = first.distance_to(point);
		if (distance > best) {
			best = distance;
			second = point;
		}
	}
	if (best <= tolerance) {
		return false;
	}
	const Vector3 axis = (second - first) / best;
	Vector3 third = first;
	best = 0;
	for (const Vector3 &point : p_points) {
		const real_t distance = axis.cross(point - first).length();
		if (distance > best) {
			best = distance;
			third = point;
		}
	}
	if (best <= tolerance) {
		return false;
	}
	const Vector3 normal = axis.cross(third - first).normalized();
	for (const Vector3 &point : p_points) {
		if (Math::abs(normal.dot(point - first)) > tolerance) {
			return true;
		}
	}
	return false;
}

// Checks the surfaces before the engine reads them, so bad data is refused here and not logged as engine errors.
Dictionary scan_surfaces(const Ref<Mesh> &p_mesh, const String &p_kind, Vector<Vector3> &r_points, int64_t &r_triangles) {
	r_triangles = 0;
	for (int i = 0; i < p_mesh->get_surface_count(); i++) {
		Dictionary details;
		details["surface"] = i;
		const Array arrays = p_mesh->surface_get_arrays(i);
		if (arrays.size() != Mesh::ARRAY_MAX) {
			return refuse("bad_argument", "malformed_geometry", p_kind, "a mesh surface has no readable arrays", details);
		}
		const Variant vertex_data = arrays[Mesh::ARRAY_VERTEX];
		if (vertex_data.get_type() == Variant::NIL) {
			continue;
		}
		if (vertex_data.get_type() != Variant::PACKED_VECTOR3_ARRAY) {
			return refuse("bad_argument", "malformed_geometry", p_kind, "a mesh surface does not hold 3D vertices", details);
		}
		const Vector<Vector3> vertices = vertex_data;
		if (!all_finite(vertices)) {
			return refuse("bad_argument", "non_finite", p_kind, "a mesh surface holds vertices that are not finite numbers", details);
		}
		int64_t length = vertices.size();
		const Variant index_data = arrays[Mesh::ARRAY_INDEX];
		if (index_data.get_type() != Variant::NIL) {
			if (index_data.get_type() != Variant::PACKED_INT32_ARRAY) {
				return refuse("bad_argument", "malformed_geometry", p_kind, "a mesh surface has an unreadable index array", details);
			}
			const Vector<int> indices = index_data;
			for (const int index : indices) {
				if (index < 0 || index >= vertices.size()) {
					return refuse("bad_argument", "malformed_geometry", p_kind, "a mesh surface indexes a vertex it does not have", details);
				}
			}
			length = indices.size();
		}
		const Mesh::PrimitiveType primitive = p_mesh->surface_get_primitive_type(i);
		if (primitive == Mesh::PRIMITIVE_TRIANGLES) {
			if (length % 3 != 0) {
				return refuse("bad_argument", "malformed_geometry", p_kind, "a triangle surface has a count that is not a multiple of three", details);
			}
			r_triangles += length / 3;
		} else if (primitive == Mesh::PRIMITIVE_TRIANGLE_STRIP) {
			if (length != 0 && length < 3) {
				return refuse("bad_argument", "malformed_geometry", p_kind, "a triangle strip surface has fewer than three vertices", details);
			}
			r_triangles += length == 0 ? 0 : length - 2;
		}
		r_points.append_array(vertices);
	}
	return Dictionary();
}

// Returns an empty string when the built body is what the caller may insert, and the fault otherwise.
String check_body(Node *p_built, const String &p_kind) {
	StaticBody3D *body = Object::cast_to<StaticBody3D>(p_built);
	if (!body) {
		return "the engine did not return a StaticBody3D";
	}
	if (body->get_parent() || body->is_inside_tree()) {
		return "the engine returned a body that already has a parent";
	}
	const int count = body->get_child_count(true);
	if (count < 1 || (p_kind != "multiple_convex" && count != 1) || count > RAH_MESH_COLLISION_MAX_HULLS) {
		return vformat("the engine returned %d collision shapes", count);
	}
	body->set_transform(Transform3D());
	for (int i = 0; i < count; i++) {
		CollisionShape3D *node = Object::cast_to<CollisionShape3D>(body->get_child(i, true));
		if (!node || node->get_child_count(true) != 0) {
			return "the engine returned a child that is not a plain CollisionShape3D";
		}
		const Ref<Shape3D> shape = node->get_shape();
		if (p_kind == "trimesh") {
			const Ref<ConcavePolygonShape3D> concave = shape;
			if (concave.is_null()) {
				return "the engine returned a shape that is not a ConcavePolygonShape3D";
			}
			const Vector<Vector3> faces = concave->get_faces();
			if (faces.size() < 3 || faces.size() % 3 != 0 || !all_finite(faces)) {
				return "the engine returned a triangle shape without usable faces";
			}
		} else {
			const Ref<ConvexPolygonShape3D> convex = shape;
			if (convex.is_null()) {
				return "the engine returned a shape that is not a ConvexPolygonShape3D";
			}
			const Vector<Vector3> points = convex->get_points();
			if (!all_finite(points) || !has_volume(points)) {
				return "the engine returned a convex shape that encloses no volume";
			}
		}
		node->set_transform(Transform3D());
		// The engine's own readable serial names: CollisionShape3D, CollisionShape3D2, CollisionShape3D3.
		const String name = i == 0 ? String("CollisionShape3D") : "CollisionShape3D" + itos(i + 1);
		if (String(node->get_name()) != name) {
			node->set_name(name);
		}
		if (String(node->get_name()) != name) {
			return "a collision shape could not be given a stable name";
		}
	}
	return String();
}

#endif // PHYSICS_3D_DISABLED

} // namespace

Dictionary rah_build_mesh_collision(MeshInstance3D *p_mesh, const String &p_kind, Node *&r_body) {
	r_body = nullptr;
	if (p_kind != "trimesh" && p_kind != "convex" && p_kind != "multiple_convex") {
		return refuse("bad_argument", "kind", p_kind, "kind must be trimesh, convex or multiple_convex");
	}
	if (!p_mesh) {
		return refuse("bad_argument", "not_mesh", p_kind, "node must be a MeshInstance3D");
	}
#ifdef PHYSICS_3D_DISABLED
	return refuse("unsupported", "no_physics", p_kind, "this build has no 3D physics");
#else
	const Ref<Mesh> mesh = p_mesh->get_mesh();
	if (mesh.is_null()) {
		return refuse("bad_argument", "no_mesh", p_kind, "the MeshInstance3D has no mesh resource");
	}
	if (mesh->get_surface_count() == 0) {
		return refuse("bad_argument", "empty_geometry", p_kind, "the mesh has no surfaces");
	}
	Vector<Vector3> points;
	int64_t triangles = 0;
	Dictionary failure = scan_surfaces(mesh, p_kind, points, triangles);
	if (!failure.is_empty()) {
		return failure;
	}
	if (points.is_empty()) {
		return refuse("bad_argument", "empty_geometry", p_kind, "the mesh has no vertices");
	}

	Node *built = nullptr;
	if (p_kind == "convex") {
		if (!has_volume(points)) {
			return refuse("bad_argument", "degenerate", p_kind, "the mesh vertices are a point, a line or flat, so they enclose no convex volume");
		}
		built = p_mesh->create_convex_collision_node(true, false);
	} else {
		if (triangles == 0) {
			return refuse("bad_argument", "empty_geometry", p_kind, "the mesh has no triangles");
		}
		Dictionary details;
		details["triangles"] = triangles;
		if (p_kind == "multiple_convex") {
			if (!Mesh::convex_decomposition_function) {
				return refuse("unsupported", "no_decomposition", p_kind, "this build has no convex decomposition");
			}
			if (triangles > RAH_MESH_COLLISION_MAX_DECOMPOSE_TRIANGLES) {
				details["limit"] = RAH_MESH_COLLISION_MAX_DECOMPOSE_TRIANGLES;
				return refuse("bad_argument", "too_large", p_kind, "the mesh has too many triangles to decompose. Use trimesh or convex, or a simpler mesh", details);
			}
		}
		const Vector<Face3> faces = mesh->get_faces();
		const real_t scale = extent(points);
		const real_t smallest = scale * scale * real_t(1e-12);
		Vector<Vector3> solid;
		for (const Face3 &face : faces) {
			if ((face.vertex[1] - face.vertex[0]).cross(face.vertex[2] - face.vertex[0]).length() > smallest) {
				solid.push_back(face.vertex[0]);
				solid.push_back(face.vertex[1]);
				solid.push_back(face.vertex[2]);
			}
		}
		if (solid.is_empty()) {
			return refuse("bad_argument", "degenerate", p_kind, "every triangle of the mesh has zero area", details);
		}
		if (p_kind == "trimesh") {
			built = p_mesh->create_trimesh_collision_node();
		} else {
			if (!has_volume(solid)) {
				return refuse("bad_argument", "degenerate", p_kind, "the mesh triangles are flat, so they enclose no volume to decompose", details);
			}
			// The mesh editor's own Create Multiple Convex settings; the hull count is the engine's upper bound.
			Ref<MeshConvexDecompositionSettings> settings;
			settings.instantiate();
			settings->set_max_convex_hulls(RAH_MESH_COLLISION_MAX_HULLS);
			settings->set_max_concavity(0.001);
			built = p_mesh->create_multiple_convex_collisions_node(settings);
		}
	}
	if (!built) {
		return refuse("bad_argument", "no_shape", p_kind, "the engine produced no collision shape from this mesh");
	}
	const String fault = check_body(built, p_kind);
	if (!fault.is_empty()) {
		memdelete(built);
		return refuse("internal", "malformed_result", p_kind, fault);
	}
	r_body = built;
	return Dictionary();
#endif // PHYSICS_3D_DISABLED
}
