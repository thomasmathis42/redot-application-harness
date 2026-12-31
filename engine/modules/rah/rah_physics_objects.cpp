/**************************************************************************/
/*  Redot Application Harness (RAH). MIT License. See LICENSE.            */
/**************************************************************************/

#include "rah_physics_3d.h"

#include "core/object/object.h"
#include "core/variant/typed_array.h"
#include "scene/3d/physics/area_3d.h"
#include "scene/3d/physics/character_body_3d.h"
#include "scene/3d/physics/rigid_body_3d.h"
#include "servers/physics_3d/physics_server_3d.h"

namespace {

constexpr int RAH_PHYSICS_LIST_LIMIT = 16;

Dictionary rah_contact(Node *p_scene, Object *p_collider, const Vector3 &p_pos, const Vector3 &p_normal) {
	Dictionary c;
	c["collider"] = rah_physics_path(p_scene, p_collider);
	c["position"] = rah_physics_vector(p_pos);
	c["normal"] = rah_physics_vector(p_normal);
	return c;
}

// Sorted, capped list of scene-relative paths; writes truncated flag into p_out.
template <typename T>
void rah_path_list(Node *p_scene, const TypedArray<T> &p_nodes, Dictionary &p_out, const String &p_key) {
	Array paths;
	for (int i = 0; i < p_nodes.size(); i++) {
		Object *obj = p_nodes[i];
		paths.push_back(rah_physics_path(p_scene, obj));
	}
	paths.sort();
	p_out[p_key] = paths.slice(0, RAH_PHYSICS_LIST_LIMIT);
	p_out[p_key + "_count"] = paths.size();
	p_out[p_key + "_truncated"] = paths.size() > RAH_PHYSICS_LIST_LIMIT;
}

} // namespace

Dictionary rah_physics_object(Node *p_scene, const String &p_path) {
	Dictionary out;
	out["node"] = p_path;
	Node *node = p_scene ? p_scene->get_node_or_null(NodePath(p_path)) : nullptr;
	if (!node) {
		out["status"] = "missing";
		return out;
	}
	CollisionObject3D *co = Object::cast_to<CollisionObject3D>(node);
	if (!co) {
		out["status"] = "not_collision_object";
		out["type"] = node->get_class();
		return out;
	}
	out["status"] = "ok";
	out["type"] = node->get_class();
	out["position"] = rah_physics_vector(co->get_global_position());
	out["collision_layer"] = co->get_collision_layer();
	out["collision_mask"] = co->get_collision_mask();

	Array contacts;
	if (RigidBody3D *rb = Object::cast_to<RigidBody3D>(node)) {
		const int max_reported = rb->get_max_contacts_reported();
		out["max_contacts_reported"] = max_reported;
		out["contact_monitor"] = rb->is_contact_monitor_enabled();
		out["sleeping"] = rb->is_sleeping();
		PhysicsDirectBodyState3D *state = max_reported > 0 ? PhysicsServer3D::get_singleton()->body_get_direct_state(rb->get_rid()) : nullptr;
		if (max_reported == 0) {
			out["contact_status"] = "disabled";
		} else if (!state) {
			out["contact_status"] = "unavailable";
		} else {
			out["contact_status"] = "ok";
			const int count = state->get_contact_count();
			for (int i = 0; i < count && i < RAH_PHYSICS_LIST_LIMIT; i++) {
				contacts.push_back(rah_contact(p_scene, state->get_contact_collider_object(i), state->get_contact_local_position(i), state->get_contact_local_normal(i)));
			}
			out["contacts"] = contacts;
			out["contact_count"] = count;
			// The engine stops recording at max_contacts_reported, so more contacts may exist.
			out["contact_count_at_engine_cap"] = count >= max_reported;
			out["truncated"] = count > RAH_PHYSICS_LIST_LIMIT;
		}
	} else if (CharacterBody3D *cb = Object::cast_to<CharacterBody3D>(node)) {
		out["contact_status"] = "ok";
		int total = 0;
		const int slides = cb->get_slide_collision_count();
		for (int s = 0; s < slides; s++) {
			const PhysicsServer3D::MotionResult r = cb->get_slide_collision(s);
			for (int j = 0; j < r.collision_count; j++) {
				const PhysicsServer3D::MotionCollision &mc = r.collisions[j];
				if (total < RAH_PHYSICS_LIST_LIMIT) {
					contacts.push_back(rah_contact(p_scene, ObjectDB::get_instance(mc.collider_id), mc.position, mc.normal));
				}
				total++;
			}
		}
		out["contacts"] = contacts;
		out["contact_count"] = total;
		out["truncated"] = total > RAH_PHYSICS_LIST_LIMIT;
	} else if (Area3D *area = Object::cast_to<Area3D>(node)) {
		out["monitoring"] = area->is_monitoring();
		out["monitorable"] = area->is_monitorable();
		if (!area->is_monitoring()) {
			out["overlap_status"] = "disabled";
		} else {
			out["overlap_status"] = "ok";
			rah_path_list(p_scene, area->get_overlapping_bodies(), out, "overlapping_bodies");
			rah_path_list(p_scene, area->get_overlapping_areas(), out, "overlapping_areas");
		}
	}
	return out;
}
