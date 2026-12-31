/**************************************************************************/
/*  test_rah_mesh_collision.h                                             */
/**************************************************************************/
/*  Redot Application Harness (RAH). MIT License. See LICENSE.            */
/**************************************************************************/

#pragma once

#include "../rah_mesh_collision.h"

#include "scene/3d/mesh_instance_3d.h"
#include "scene/resources/mesh.h"
#include "tests/test_macros.h"

#ifndef PHYSICS_3D_DISABLED

#include "scene/3d/physics/collision_shape_3d.h"
#include "scene/3d/physics/static_body_3d.h"
#include "scene/resources/3d/concave_polygon_shape_3d.h"
#include "scene/resources/3d/convex_polygon_shape_3d.h"

namespace TestRAHMeshCollision {

static void add_surface(const Ref<ArrayMesh> &p_mesh, const Vector<Vector3> &p_vertices, Mesh::PrimitiveType p_primitive = Mesh::PRIMITIVE_TRIANGLES) {
	Array arrays;
	arrays.resize(Mesh::ARRAY_MAX);
	arrays[Mesh::ARRAY_VERTEX] = p_vertices;
	p_mesh->add_surface_from_arrays(p_primitive, arrays);
}

// Twelve triangles of an axis-aligned cube with the given minimum corner and edge length.
static Vector<Vector3> cube(const Vector3 &p_from, real_t p_size) {
	static const int corners[36] = {
		0, 2, 1, 1, 2, 3, 4, 5, 6, 5, 7, 6, 0, 1, 4, 1, 5, 4,
		2, 6, 3, 3, 6, 7, 0, 4, 2, 2, 4, 6, 1, 3, 5, 3, 7, 5
	};
	Vector<Vector3> vertices;
	for (const int corner : corners) {
		vertices.push_back(p_from + Vector3(corner & 1, (corner >> 1) & 1, (corner >> 2) & 1) * p_size);
	}
	return vertices;
}

static MeshInstance3D *instance(const Vector<Vector3> &p_vertices, Mesh::PrimitiveType p_primitive = Mesh::PRIMITIVE_TRIANGLES) {
	Ref<ArrayMesh> mesh;
	mesh.instantiate();
	add_surface(mesh, p_vertices, p_primitive);
	MeshInstance3D *node = memnew(MeshInstance3D);
	node->set_mesh(mesh);
	return node;
}

static String reason(const Dictionary &p_result) {
	return Dictionary(p_result.get("details", Dictionary())).get("reason", "");
}

static String code(const Dictionary &p_result) {
	return Dictionary(p_result.get("details", Dictionary())).get("code", "");
}

// Every refusal is a RAH error that leaves no body behind.
static void check_refused(MeshInstance3D *p_mesh, const String &p_kind, const String &p_code, const String &p_reason) {
	Node *body = reinterpret_cast<Node *>(uintptr_t(1));
	const Dictionary result = rah_build_mesh_collision(p_mesh, p_kind, body);
	CHECK_MESSAGE(result.get("__rah_error", false) == Variant(true), vformat("%s %s", p_kind, p_reason));
	CHECK_MESSAGE(code(result) == p_code, vformat("%s %s", p_kind, p_reason));
	CHECK_MESSAGE(reason(result) == p_reason, vformat("%s %s", p_kind, p_reason));
	CHECK(body == nullptr);
}

// Returns the shape count after checking what every caller relies on, then frees the body.
static int check_built(MeshInstance3D *p_mesh, const String &p_kind) {
	Node *built = nullptr;
	const Dictionary result = rah_build_mesh_collision(p_mesh, p_kind, built);
	CHECK(result.is_empty());
	StaticBody3D *body = Object::cast_to<StaticBody3D>(built);
	REQUIRE(body);
	CHECK(body->get_parent() == nullptr);
	CHECK(body->get_owner() == nullptr);
	CHECK(body->get_transform() == Transform3D());
	CHECK(p_mesh->get_child_count(true) == 0);
	const int count = body->get_child_count(true);
	for (int i = 0; i < count; i++) {
		CollisionShape3D *shape = Object::cast_to<CollisionShape3D>(body->get_child(i, true));
		REQUIRE(shape);
		CHECK(String(shape->get_name()) == (i == 0 ? String("CollisionShape3D") : "CollisionShape3D" + itos(i + 1)));
		CHECK(shape->get_transform() == Transform3D());
		CHECK(shape->get_owner() == nullptr);
		if (p_kind == "trimesh") {
			const Ref<ConcavePolygonShape3D> concave = shape->get_shape();
			REQUIRE(concave.is_valid());
			CHECK(concave->get_faces().size() >= 3);
			CHECK(concave->get_faces().size() % 3 == 0);
		} else {
			const Ref<ConvexPolygonShape3D> convex = shape->get_shape();
			REQUIRE(convex.is_valid());
			CHECK(convex->get_points().size() >= 4);
		}
	}
	memdelete(body);
	return count;
}

TEST_CASE("[SceneTree][RAH] Mesh collision builds detached bodies with stable shape names") {
	MeshInstance3D *mesh = instance(cube(Vector3(), 2));
	CHECK(check_built(mesh, "trimesh") == 1);
	CHECK(check_built(mesh, "convex") == 1);

	Node *built = nullptr;
	CHECK(rah_build_mesh_collision(mesh, "trimesh", built).is_empty());
	REQUIRE(built);
	const Ref<ConcavePolygonShape3D> concave = Object::cast_to<CollisionShape3D>(built->get_child(0))->get_shape();
	CHECK(concave->get_faces().size() == 36);
	memdelete(built);

	built = nullptr;
	CHECK(rah_build_mesh_collision(mesh, "convex", built).is_empty());
	REQUIRE(built);
	const Ref<ConvexPolygonShape3D> convex = Object::cast_to<CollisionShape3D>(built->get_child(0))->get_shape();
	// The hull of a cube is its eight corners, not the 36 repeated input vertices.
	CHECK(convex->get_points().size() == 8);
	memdelete(built);

	// The mesh node's own transform never reaches the body.
	mesh->set_transform(Transform3D(Basis().scaled(Vector3(2, 3, 4)), Vector3(5, 6, 7)));
	CHECK(check_built(mesh, "trimesh") == 1);
	memdelete(mesh);
}

TEST_CASE("[SceneTree][RAH] Mesh collision decomposition stays within the engine's hull bound") {
	Vector<Vector3> vertices = cube(Vector3(), 1);
	vertices.append_array(cube(Vector3(4, 0, 0), 1));
	MeshInstance3D *mesh = instance(vertices);
	if (Mesh::convex_decomposition_function) {
		const int count = check_built(mesh, "multiple_convex");
		CHECK(count >= 2);
		CHECK(count <= RAH_MESH_COLLISION_MAX_HULLS);
	} else {
		check_refused(mesh, "multiple_convex", "unsupported", "no_decomposition");
	}
	memdelete(mesh);
}

TEST_CASE("[SceneTree][RAH] Mesh collision refuses missing and empty geometry") {
	check_refused(nullptr, "trimesh", "bad_argument", "not_mesh");

	MeshInstance3D *mesh = memnew(MeshInstance3D);
	for (const String &kind : { "trimesh", "convex", "multiple_convex" }) {
		check_refused(mesh, kind, "bad_argument", "no_mesh");
	}
	Ref<ArrayMesh> empty;
	empty.instantiate();
	mesh->set_mesh(empty);
	for (const String &kind : { "trimesh", "convex", "multiple_convex" }) {
		check_refused(mesh, kind, "bad_argument", "empty_geometry");
	}
	memdelete(mesh);

	mesh = instance(cube(Vector3(), 1));
	for (const String &kind : { "", "Trimesh", "box", "trimesh " }) {
		check_refused(mesh, kind, "bad_argument", "kind");
	}
	memdelete(mesh);

	// Lines carry vertices but no triangles: a hull is still possible, a triangle shape is not.
	mesh = instance({ Vector3(0, 0, 0), Vector3(1, 0, 0), Vector3(0, 1, 0), Vector3(0, 0, 1) }, Mesh::PRIMITIVE_LINES);
	check_refused(mesh, "trimesh", "bad_argument", "empty_geometry");
	check_refused(mesh, "multiple_convex", "bad_argument", "empty_geometry");
	CHECK(check_built(mesh, "convex") == 1);
	memdelete(mesh);
}

TEST_CASE("[SceneTree][RAH] Mesh collision refuses degenerate and non-finite geometry") {
	// A flat quad is a valid triangle shape but encloses no volume.
	MeshInstance3D *mesh = instance({ Vector3(0, 0, 0), Vector3(1, 0, 0), Vector3(0, 0, 1), Vector3(1, 0, 0), Vector3(1, 0, 1), Vector3(0, 0, 1) });
	CHECK(check_built(mesh, "trimesh") == 1);
	check_refused(mesh, "convex", "bad_argument", "degenerate");
	if (Mesh::convex_decomposition_function) {
		check_refused(mesh, "multiple_convex", "bad_argument", "degenerate");
	}
	memdelete(mesh);

	// Collinear and repeated vertices give triangles without area.
	mesh = instance({ Vector3(0, 0, 0), Vector3(1, 0, 0), Vector3(2, 0, 0), Vector3(3, 3, 3), Vector3(3, 3, 3), Vector3(3, 3, 3) });
	check_refused(mesh, "trimesh", "bad_argument", "degenerate");
	check_refused(mesh, "convex", "bad_argument", "degenerate");
	if (Mesh::convex_decomposition_function) {
		check_refused(mesh, "multiple_convex", "bad_argument", "degenerate");
	}
	memdelete(mesh);

	mesh = instance({ Vector3(0, 0, 0), Vector3(0, 0, 0), Vector3(0, 0, 0) });
	check_refused(mesh, "trimesh", "bad_argument", "degenerate");
	check_refused(mesh, "convex", "bad_argument", "degenerate");
	memdelete(mesh);

	Vector<Vector3> broken = cube(Vector3(), 1);
	broken.write[5].y = Math::NaN;
	mesh = instance(broken);
	for (const String &kind : { "trimesh", "convex", "multiple_convex" }) {
		check_refused(mesh, kind, "bad_argument", "non_finite");
	}
	memdelete(mesh);

	broken = cube(Vector3(), 1);
	broken.write[7].x = Math::INF;
	mesh = instance(broken);
	check_refused(mesh, "trimesh", "bad_argument", "non_finite");
	memdelete(mesh);
}

} // namespace TestRAHMeshCollision

#endif // PHYSICS_3D_DISABLED
