/**************************************************************************/
/*  Redot Application Harness (RAH). MIT License. See LICENSE.            */
/**************************************************************************/

#include "rah_checks_3d.h"

namespace {
constexpr double STATIONARY = 0.3; // Maximum sampled horizontal target drift.
constexpr double MAX_FLOAT_HITS = 9007199254740991.0; // Largest exact whole count in a float property.

bool point(const Dictionary &p_object, const char *p_key, Vector2 &r_point) {
	Vector3 position;
	if (!RAHChecks3D::vector(p_object.get(p_key, Variant()), position)) { return false; }
	r_point = Vector2(position.x, position.z);
	return true;
}

bool tracked(const Dictionary &p_object, int p_index, Vector2 &r_point) {
	// A missing interval means the path changed instance or lost its position.
	return point(p_object, "position", r_point) && (p_index == 0 ||
			(RAHChecks3D::number(p_object.get("distance", Variant())) && RAHChecks3D::number(p_object.get("elapsed", Variant())) &&
					p_object.get("stuck", Variant()).get_type() == Variant::BOOL));
}

bool read_contacts(const Dictionary &p_row, const String &p_body, const Vector2 &p_position, const String &p_other, bool &r_touching) {
	const Dictionary body = RAHChecks3D::object(p_row, p_body);
	Vector2 position;
	if (p_row.get("status", "") != Variant("ok") || !point(body, "position", position) || position.distance_to(p_position) > 0.15 ||
			body.get("contact_status", "") != Variant("ok") || body.get("contacts", Variant()).get_type() != Variant::ARRAY ||
			body.get("truncated", true) != Variant(false) || bool(body.get("contact_count_at_engine_cap", false))) {
		return false;
	}
	const Array contacts = body["contacts"];
	if (body.get("contact_count", -1) != Variant(contacts.size())) { return false; }
	r_touching = false;
	for (const Dictionary &contact : contacts) {
		const String collider = contact.get("collider", "");
		if (collider.is_empty()) { return false; }
		if (collider == p_other || collider.begins_with(p_other + "/")) { r_touching = true; }
	}
	return true;
}

// Rows for one frame are merged before the checks, so a second one is ambiguous.
bool read_hits(const Array &p_probes, const String &p_path, int p_frame, int64_t &r_hits) {
	Variant value;
	int matches = 0;
	for (const Dictionary &row : p_probes) {
		if (row.get("frame", -1) != Variant(p_frame)) { continue; }
		const Dictionary values = row.get("values", Dictionary());
		if (!values.has(p_path)) { continue; }
		value = values[p_path];
		matches++;
	}
	if (matches != 1 || !RAHChecks3D::number(value)) { return false; }
	if (value.get_type() == Variant::FLOAT) {
		const double count = value;
		if (count < 0 || count > MAX_FLOAT_HITS || count != Math::floor(count)) { return false; }
	}
	r_hits = int64_t(value);
	return r_hits >= 0;
}
} // namespace

void RAHChecks3D::pursuit(const Dictionary &p_check, const Array &p_motion, const Array &p_physics, const Array &p_probes, Array &r_findings) {
	const String target = p_check["target"];
	const double reach = p_check["reach"];
	const Array actors = p_check["actors"];
	const String hits_property = p_check.get("hits", "");
	const bool check_hits = p_check.has("hits");
	Vector<Vector2> goals;
	for (int i = 0; i < p_motion.size(); i++) {
		const Dictionary row = p_motion[i];
		Vector2 goal;
		if (row.get("status", "") != Variant("ok") || !tracked(object(row, target), i, goal)) {
			add(r_findings, "missing_target", target, row["frame"], "Keep the same target in the scene for every motion sample.", true);
			return;
		}
		if (i && goal.distance_to(goals[0]) > STATIONARY) {
			add(r_findings, "target_moved", target, row["frame"], vformat("The target moved %.2f m horizontally. Sample a stationary target within %.2f m of its start.", goal.distance_to(goals[0]), STATIONARY), true);
			return;
		}
		goals.push_back(goal);
	}

	for (int index = 0; index < actors.size(); index++) {
		const Dictionary actor = actors[index];
		const String body_path = actor["body"];
		const String agent_path = actor["agent"];
		const String other = actors.size() == 2 ? String(Dictionary(actors[1 - index])["body"]) : String();
		const String hits_path = body_path + ":" + hits_property;
		bool valid_hits = check_hits;
		int64_t first_hits = 0, last_hits = 0;
		int touches = 0;
		for (int i = 0; i < p_motion.size(); i++) {
			const Dictionary row = p_motion[i];
			const int frame = row["frame"];
			const Dictionary body = object(row, body_path);
			const Dictionary agent = object(row, agent_path);
			Vector2 position, destination, endpoint;
			if (!tracked(body, i, position)) {
				add(r_findings, "missing_actor", body_path, frame, "Track the same body for the whole approach.", true);
				break;
			}
			const String navigation = agent.get("navigation_status", "");
			if (agent.get("type", "") != Variant("NavigationAgent3D") || !point(agent, "target", destination) ||
					navigation.is_empty() || navigation == "unavailable") {
				add(r_findings, "invalid_agent", agent_path, frame, "Sample a NavigationAgent3D with a body in the scene.", true);
				break;
			}
			const double distance = position.distance_to(goals[i]);
			// With a hit count, an actor may start in reach and need no route.
			if (i == 0 && distance <= reach && !check_hits) {
				add(r_findings, "started_in_reach", body_path, frame, "Start outside reach to measure an approach.", true);
				break;
			}
			if (i == 0 && distance > reach && navigation != "following") {
				add(r_findings, "not_following", agent_path, frame, vformat("The agent began with status '%s'. Sample after it starts following a route.", navigation), true);
				break;
			}
			if (navigation == "following" && (int(agent.get("path_size", 0)) < 1 || !point(agent, "final_position", endpoint) ||
					destination.distance_to(goals[i]) > reach + STATIONARY || endpoint.distance_to(goals[i]) > reach + STATIONARY)) {
				add(r_findings, "wrong_target", agent_path, frame, "Check that both the requested destination and the cached route end within reach of the sampled target.", true);
				break;
			}
			if (!other.is_empty()) {
				bool touching = false;
				if (!read_contacts(p_physics[i], body_path, position, other, touching)) {
					add(r_findings, "incomplete_contacts", body_path, frame, "Check the physics position and enable complete, uncapped body contacts on the same frames.", true);
					break;
				}
				touches = touching ? touches + 1 : 0;
			}
			if (valid_hits) {
				int64_t hits = 0;
				if (!read_hits(p_probes, hits_path, frame, hits) || (i && hits < last_hits)) {
					add(r_findings, "invalid_hits", body_path, frame, vformat("Probe '%s' once at every motion sample. It must be a whole number from zero that never decreases.", hits_path), true);
					// A missing counter cannot erase a measured failure to reach the target.
					valid_hits = false;
				} else {
					if (i == 0) { first_hits = hits; }
					last_hits = hits;
				}
			}

			// Earlier delays and waiting in range at the deadline are both allowed.
			if (i != p_motion.size() - 1) { continue; }
			if (distance <= reach) {
				if (valid_hits && last_hits <= first_hits) {
					add(r_findings, "no_hits", body_path, frame, vformat("In reach at the deadline, but '%s' stayed at %d. Check for cover blocking the attack, its cooldown and the time allowed.", hits_path, last_hits));
				}
				continue;
			}
			const String gap = vformat("Still %.2f m from the target with %.2f m reach. ", distance, reach);
			if (touches >= 2) {
				add(r_findings, "teammate_blocked", body_path, frame, gap + vformat("Repeated contact with '%s'. Check avoidance and approach spacing.", other));
			} else if (bool(body["stuck"]) || bool(agent.get("pursuit_stalled", false))) {
				add(r_findings, "stalled", body_path, frame, gap + vformat("Little movement with navigation '%s'. Check obstacles and velocity handling.", navigation));
			} else {
				add(r_findings, "out_of_reach", body_path, frame, gap + vformat("Navigation is '%s'. Check the route and time allowed.", navigation));
			}
		}
	}
}
