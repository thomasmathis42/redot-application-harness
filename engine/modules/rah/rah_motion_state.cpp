/**************************************************************************/
/*  rah_motion_state.cpp                                                  */
/**************************************************************************/
/*  Redot Application Harness (RAH). MIT License. See LICENSE.            */
/**************************************************************************/

#include "rah_motion_3d.h"
#include "rah_physics_3d.h"

#include "scene/animation/animation_node_state_machine.h"
#include "scene/animation/animation_player.h"
#include "scene/animation/animation_tree.h"
#include "scene/main/node.h"

#ifndef NAVIGATION_3D_DISABLED
#include "scene/3d/navigation/navigation_agent_3d.h"
#include "scene/3d/node_3d.h"
#include "servers/navigation_3d/navigation_path_query_result_3d.h"
#endif // NAVIGATION_3D_DISABLED

namespace {

void rah_animation_player_state(const AnimationPlayer *p_player, Dictionary &r_object) {
	const bool playing = p_player->is_playing();
	const StringName assigned = p_player->get_assigned_animation();
	const bool known = assigned != StringName() && p_player->has_animation(assigned);

	r_object["status"] = "ok";
	r_object["playing"] = playing;
	r_object["animation"] = String(assigned);
	// The engine's position getter logs an error once the player has been stopped, and a stopped player cannot be
	// told apart from a paused one from outside. So the position is only read while playing, and is null otherwise.
	r_object["position"] = playing && known ? Variant(p_player->get_current_animation_position()) : Variant();
	// Read from the animation itself: the player's own length getter logs when nothing is current.
	Variant length;
	if (known) {
		const Ref<Animation> animation = p_player->get_animation(assigned);
		if (animation.is_valid()) {
			length = double(animation->get_length());
		}
	}
	r_object["length"] = length;
	// Player speed scale times the custom speed of the current play call; 0 when not playing.
	r_object["speed"] = double(p_player->get_playing_speed());
}

void rah_animation_tree_state(const AnimationTree *p_tree, Dictionary &r_object) {
	r_object["status"] = "ok";
	r_object["active"] = p_tree->is_active();

	// Only inspect the root playback on active trees. Reading a dirty parameter
	// cache can refresh the property list, just as an explicit property probe can.
	if (!p_tree->is_active() || !p_tree->is_inside_tree()) {
		return;
	}
	const Ref<AnimationNodeStateMachine> machine = p_tree->get_root_animation_node();
	if (machine.is_null()) {
		return; // Only a state machine at the root has one current state.
	}
	bool valid = false;
	const Variant value = p_tree->get(SNAME("parameters/playback"), &valid);
	if (!valid) {
		return;
	}
	const Ref<AnimationNodeStateMachinePlayback> playback = value;
	if (playback.is_null()) {
		return;
	}
	r_object["state"] = String(playback->get_current_node());
	r_object["state_playing"] = playback->is_playing();
}

#ifndef NAVIGATION_3D_DISABLED

// Same point and test as the agent's reachability check, without advancing the route.
bool cached_target(const NavigationAgent3D *p_agent, Vector3 &r_final) {
	const Vector<Vector3> &path = p_agent->get_current_navigation_path();
	if (path.is_empty()) { return false; }
	r_final = path[path.size() - 1] - Vector3(0, p_agent->get_path_height_offset(), 0);
	return p_agent->get_target_desired_distance() >= r_final.distance_to(p_agent->get_target_position());
}

// Navigation queries like get_final_position() update the route and emit signals.
// Only inspect the existing result and the agent's cached arrival flag.
void rah_navigation_agent_state(const NavigationAgent3D *p_agent, Dictionary &r_object) {
	const Vector3 target = p_agent->get_target_position();
	r_object["status"] = "ok";
	// The agent does not say whether a target was ever set; an unset target reads as the origin.
	r_object["target"] = rah_physics_vector(target);

	const Node3D *parent = Object::cast_to<Node3D>(p_agent->get_parent());
	const bool placed = parent && parent->is_inside_tree();
	r_object["target_distance"] = placed ? Variant(double(parent->get_global_position().distance_to(target))) : Variant();

	const Vector<Vector3> &path = p_agent->get_current_navigation_path();
	r_object["path_size"] = path.size();
	r_object["path_index"] = path.is_empty() ? 0 : p_agent->get_current_navigation_path_index();

	Vector3 final_position;
	const bool final_near_target = cached_target(p_agent, final_position);
	if (!path.is_empty()) {
		r_object["final_position"] = rah_physics_vector(final_position);
	}

	String status;
	if (!placed) {
		status = "unavailable"; // The agent cannot navigate without a Node3D parent in the tree.
	} else if (p_agent->is_target_reached()) {
		status = "reached"; // Set by the agent itself; cleared when a new target is given.
	} else if (path.is_empty()) {
		// No target given yet, a target given but not yet queried, or a query that found no route.
		status = "no_path";
	} else if (!final_near_target) {
		status = "unreachable"; // The path ends short of the target.
	} else {
		status = "following";
	}
	r_object["navigation_status"] = status;
}

#endif // NAVIGATION_3D_DISABLED

} // namespace

void RAHMotion3D::Pursuit::tick(Node *p_node, int p_frame, int p_fps, double p_threshold, Dictionary *r_sample) {
#ifndef NAVIGATION_3D_DISABLED
	const NavigationAgent3D *agent = Object::cast_to<NavigationAgent3D>(p_node);
	const Node3D *parent = agent ? Object::cast_to<Node3D>(agent->get_parent()) : nullptr;
	Vector3 final_position;
	if (!parent || !parent->is_inside_tree() || !agent->is_inside_tree() || !agent->can_process() ||
			!parent->can_process() || agent->is_target_reached() || !cached_target(agent, final_position)) {
		start_frame = -1;
		return;
	}
	const Vector3 position = parent->get_global_position();
	if (!position.is_finite()) {
		start_frame = -1;
		return;
	}
	if (agent_id != agent->get_instance_id() || parent_id != parent->get_instance_id()) {
		start_frame = -1;
	}
	if (start_frame >= 0) {
		distance += last.distance_to(position);
		if (r_sample && Math::is_finite(distance)) {
			(*r_sample)["pursuit_elapsed"] = double(p_frame - start_frame) / p_fps;
			(*r_sample)["pursuit_distance"] = distance;
			(*r_sample)["pursuit_stalled"] = distance <= p_threshold;
		}
	}
	last = position;
	if (r_sample) {
		agent_id = agent->get_instance_id();
		parent_id = parent->get_instance_id();
		start_frame = p_frame;
		distance = 0.0;
	}
#endif
}

bool rah_motion_state(Node *p_node, Dictionary &r_object) {
	if (!p_node) {
		return false;
	}
	if (const AnimationPlayer *player = Object::cast_to<AnimationPlayer>(p_node)) {
		rah_animation_player_state(player, r_object);
		return true;
	}
	if (const AnimationTree *tree = Object::cast_to<AnimationTree>(p_node)) {
		rah_animation_tree_state(tree, r_object);
		return true;
	}
#ifndef NAVIGATION_3D_DISABLED
	if (const NavigationAgent3D *agent = Object::cast_to<NavigationAgent3D>(p_node)) {
		rah_navigation_agent_state(agent, r_object);
		return true;
	}
#endif // NAVIGATION_3D_DISABLED
	return false;
}
