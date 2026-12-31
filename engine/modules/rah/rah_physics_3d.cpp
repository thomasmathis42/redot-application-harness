/**************************************************************************/
/*  rah_physics_3d.cpp                                                    */
/**************************************************************************/
/*  Redot Application Harness (RAH). MIT License. See LICENSE.            */
/**************************************************************************/

#include "rah_physics_3d.h"

#include "scene/3d/physics/collision_object_3d.h"
#include "scene/main/scene_tree.h"
#include "scene/main/window.h"
#include "scene/resources/3d/world_3d.h"
#include "servers/physics_3d/physics_server_3d.h"

Variant rah_physics_path(Node *p_scene, Object *p_object) {
	const Node *node = Object::cast_to<Node>(p_object);
	return node && node->is_inside_tree() ? Variant(String(p_scene->get_path_to(node))) : Variant();
}

namespace {
Vector3 to_vector(const Array &p_values) {
	return Vector3(real_t(p_values[0]), real_t(p_values[1]), real_t(p_values[2]));
}

// Read-only query: the direct space state is only asked for one closest hit.
Dictionary cast_ray(Node *p_scene, PhysicsDirectSpaceState3D *p_space, const Dictionary &p_ray) {
	Dictionary row;
	PhysicsDirectSpaceState3D::RayParameters query;
	// An exclude that cannot be resolved must fail loudly: skipping it would
	// let the ray report the very object the caller asked to ignore.
	for (const Variant &entry : Array(p_ray.get("exclude", Array()))) {
		const String path = entry;
		const CollisionObject3D *object = Object::cast_to<CollisionObject3D>(p_scene->get_node_or_null(NodePath(path)));
		if (!object || object->get_world_3d() != p_scene->get_tree()->get_root()->get_world_3d()) {
			row["status"] = "invalid_exclude";
			row["exclude"] = path;
			return row;
		}
		query.exclude.insert(object->get_rid());
	}
	if (!p_space) {
		row["status"] = "unavailable";
		return row;
	}
	query.from = to_vector(p_ray["from"]);
	query.to = to_vector(p_ray["to"]);
	query.collision_mask = uint32_t(int64_t(p_ray.get("collision_mask", int64_t(UINT32_MAX))));
	query.collide_with_bodies = p_ray.get("bodies", true);
	query.collide_with_areas = p_ray.get("areas", false);

	PhysicsDirectSpaceState3D::RayResult hit;
	if (!p_space->intersect_ray(query, hit)) {
		row["status"] = "miss";
		return row;
	}
	row["status"] = "hit";
	// Colliders without a scene node (server-only bodies) report a null path.
	row["collider"] = rah_physics_path(p_scene, hit.collider);
	row["position"] = rah_physics_vector(hit.position);
	row["normal"] = rah_physics_vector(hit.normal);
	row["shape"] = hit.shape;
	// Layers are only known for CollisionObject3D; other colliders (soft
	// bodies, CSG, grid maps) name their class instead of guessing.
	if (const CollisionObject3D *object = Object::cast_to<CollisionObject3D>(hit.collider)) {
		row["collision_layer"] = object->get_collision_layer();
		row["collision_mask"] = object->get_collision_mask();
	} else {
		row["collision_layer"] = Variant();
		row["collision_mask"] = Variant();
		row["collider_class"] = hit.collider ? hit.collider->get_class() : String();
	}
	return row;
}
} // namespace

Dictionary rah_physics_sample(Node *p_scene, const Dictionary &p_request) {
	Array objects;
	for (const Variant &path : Array(p_request.get("nodes", Array()))) {
		objects.push_back(rah_physics_object(p_scene, path));
	}

	Array rays;
	const Array requested = p_request.get("rays", Array());
	if (!requested.is_empty()) {
		PhysicsDirectSpaceState3D *space = nullptr;
		if (p_scene->is_inside_tree()) {
			const Ref<World3D> world = p_scene->get_tree()->get_root()->get_world_3d();
			if (world.is_valid()) { space = world->get_direct_space_state(); }
		}
		for (const Variant &ray : requested) {
			rays.push_back(cast_ray(p_scene, space, ray));
		}
	}

	Dictionary result;
	result["status"] = "ok";
	result["objects"] = objects;
	result["rays"] = rays;
	return result;
}
