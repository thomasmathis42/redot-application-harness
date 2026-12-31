/**************************************************************************/
/*  rah_motion_3d.cpp                                                     */
/**************************************************************************/
/*  Redot Application Harness (RAH). MIT License. See LICENSE.            */
/**************************************************************************/

#include "rah_motion_3d.h"

#include "rah_physics_3d.h"

#include "scene/3d/node_3d.h"
#include "scene/main/node.h"

// The node's signed local Z axis in world space, normalized. Returns false for
// a zero-scale or broken basis, which has no direction to report.
static bool _rah_motion_facing(const Node3D *p_spatial, bool p_negate, Vector3 &r_facing) {
	Vector3 facing = p_spatial->get_global_transform().basis.get_column(2);
	if (p_negate) {
		facing = -facing;
	}
	const real_t length = facing.length();
	if (!facing.is_finite() || !Math::is_finite(length) || length <= CMP_EPSILON) {
		return false;
	}
	r_facing = facing / length;
	return true;
}

Dictionary RAHMotion3D::tick(Node *p_scene, const Dictionary &p_request, int p_frame, int p_fps, bool p_sample) {
	const Array nodes = p_request["nodes"];
	ERR_FAIL_COND_V(nodes.size() > 16, Dictionary());

	// Optional facing axis: 0 when absent or unrecognized.
	int axis_sign = 0;
	if (p_request.has("forward_axis")) {
		const String axis = p_request["forward_axis"];
		axis_sign = axis == "-z" ? -1 : (axis == "+z" ? 1 : 0);
	}
	const bool pursuing = p_request.has("stuck_distance");
	const double stuck_distance = pursuing ? double(p_request["stuck_distance"]) : 0.0;

	Array objects;
	for (int i = 0; i < nodes.size(); i++) {
		Track &track = tracks[i];
		if (!p_sample && !track.sampled && track.pursuit.start_frame < 0) { continue; }
		if (track.path.is_empty()) { track.path = NodePath(String(nodes[i])); }
		Node *node = p_scene ? p_scene->get_node_or_null(track.path) : nullptr;
		Node3D *spatial = Object::cast_to<Node3D>(node);
		bool present = false;
		Vector3 position;
		if (spatial && spatial->is_inside_tree()) {
			position = spatial->get_global_position();
			present = position.is_finite();
		}

		Vector3 facing;
		bool has_facing = false;
		if (present && axis_sign != 0 && (p_sample || track.sampled)) {
			has_facing = _rah_motion_facing(spatial, axis_sign < 0, facing);
		}

		if (track.sampled) {
			if (!present || track.id != spatial->get_instance_id()) {
				track.sampled = false;
			} else {
				const Vector3 step = position - track.last;
				const real_t step_length = step.length();
				track.distance += step_length;
				track.last = position;
				// Backward travel: nontrivial steps taken against the current facing.
				if (axis_sign != 0 && Math::is_finite(step_length) && step_length > 1e-5) {
					if (!has_facing) {
						track.backward_valid = false;
					} else if (facing.dot(step / step_length) < -0.5) {
						track.backward += step_length;
					}
				}
			}
		}

		if (!p_sample) {
			if (track.pursuit.start_frame >= 0) {
				track.pursuit.tick(node, p_frame, p_fps, stuck_distance, nullptr);
			}
			continue;
		}
		Dictionary object;
		object["node"] = nodes[i];
		if (!node) {
			object["status"] = "missing";
		} else if (spatial) {
			object["type"] = node->get_class();
			if (!present) {
				object["status"] = "unsupported";
			} else {
				object["status"] = "ok";
				object["position"] = rah_physics_vector(position);
				// Optional facing: the node's signed local Z axis in world space.
				if (has_facing) {
					object["facing"] = rah_physics_vector(facing);
				}
				if (has_facing && track.sampled) {
					const Vector3 travel = position - track.start;
					const real_t travelled = travel.length();
					if (Math::is_finite(travelled) && travelled > 1e-5) {
						const double facing_dot = CLAMP(double(facing.dot(travel / travelled)), -1.0, 1.0);
						object["facing_dot"] = facing_dot;
						object["moving_backward"] = facing_dot < -0.5;
					}
				}
				if (track.sampled) {
					const double elapsed = double(p_frame - track.start_frame) / p_fps;
					object["elapsed"] = elapsed;
					object["displacement"] = double(track.start.distance_to(position));
					object["distance"] = track.distance;
					object["speed"] = track.distance / elapsed;
					// Interval backward travel, unlike the net facing_dot above,
					// also catches out-and-back movement.
					if (axis_sign != 0 && track.backward_valid && Math::is_finite(track.distance) && track.distance > 1e-5) {
						object["backward_distance"] = track.backward;
						object["backward_fraction"] = CLAMP(track.backward / track.distance, 0.0, 1.0);
					}
					if (p_request.has("stuck_distance")) {
						object["stuck"] = track.distance <= stuck_distance;
					}
				}
				track.sampled = true;
				track.id = spatial->get_instance_id();
				track.last = position;
				track.start = position;
				track.start_frame = p_frame;
				track.distance = 0.0;
				track.backward = 0.0;
				track.backward_valid = true;
			}
		} else {
			if (!rah_motion_state(node, object)) {
				object["status"] = "unsupported";
			}
			object["type"] = node->get_class();
		}
		if (pursuing) {
			track.pursuit.tick(node, p_frame, p_fps, stuck_distance, &object);
		}
		objects.push_back(object);
	}

	if (!p_sample || !p_scene) {
		return Dictionary();
	}
	Dictionary result;
	result["status"] = "ok";
	result["objects"] = objects;
	return result;
}
