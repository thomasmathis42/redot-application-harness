/**************************************************************************/
/*  Redot Application Harness (RAH). MIT License. See LICENSE.            */
/**************************************************************************/

#include "rah_checks_3d.h"

namespace {
struct MovementSample {
	int frame = -1;
	double time = 0;
	Dictionary body;
	Vector2 point;
	Vector2 facing;
	String clip;
	double position = 0;
	double length = 0;
	double speed = 0;
};

bool read_sample(const Dictionary &p_row, const String &p_model, const String &p_player, MovementSample &r_sample, Array &r_findings) {
	r_sample.frame = p_row["frame"];
	r_sample.time = p_row["t"];
	r_sample.body = RAHChecks3D::object(p_row, p_model);
	Vector3 position, facing;
	if (p_row.get("status", "") != Variant("ok") || !RAHChecks3D::vector(r_sample.body.get("position", Variant()), position) ||
			!RAHChecks3D::vector(r_sample.body.get("facing", Variant()), facing) || Vector2(facing.x, facing.z).length() < 0.5) {
		RAHChecks3D::add(r_findings, "invalid_sample", p_model, r_sample.frame, "Check the model path and its horizontal facing.", true);
		return false;
	}
	r_sample.point = Vector2(position.x, position.z);
	r_sample.facing = Vector2(facing.x, facing.z).normalized();

	const Dictionary player = RAHChecks3D::object(p_row, p_player);
	if (player.get("type", "") != Variant("AnimationPlayer") || player.get("playing", false) != Variant(true) ||
			player.get("animation", Variant()).get_type() != Variant::STRING || !RAHChecks3D::number(player.get("position", Variant())) ||
			!RAHChecks3D::number(player.get("length", Variant())) || !RAHChecks3D::number(player.get("speed", Variant()))) {
		RAHChecks3D::add(r_findings, "invalid_sample", p_player, r_sample.frame, "Sample an AnimationPlayer playing a clip directly.", true);
		return false;
	}
	r_sample.clip = player["animation"];
	r_sample.position = player["position"];
	r_sample.length = player["length"];
	r_sample.speed = player["speed"];
	if (r_sample.clip.is_empty() || r_sample.length <= 0 || r_sample.speed <= 0 || r_sample.position < 0 || r_sample.position > r_sample.length + 1e-6) {
		RAHChecks3D::add(r_findings, "invalid_sample", p_player, r_sample.frame, "Check clip length, position and positive playing speed.", true);
		return false;
	}
	return true;
}

// At whole-loop intervals a stationary clock is indistinguishable from a wrap.
// Count neither progress nor a defect unless a different sample resolves it.
bool progressed(const MovementSample &p_a, const MovementSample &p_b, const String &p_player, Array &r_findings) {
	if (!Math::is_equal_approx(p_a.length, p_b.length) || !Math::is_equal_approx(p_a.speed, p_b.speed)) {
		RAHChecks3D::add(r_findings, "clip_changed", p_player, p_b.frame, "Measure the same clip at a constant playback speed.", true);
		return false;
	}
	const double expected = (p_b.time - p_a.time) * p_a.speed;
	const double change = p_b.position - p_a.position;
	const double gap = Math::fposmod(change - expected, p_a.length);
	if (MIN(gap, p_a.length - gap) > 0.1) {
		RAHChecks3D::add(r_findings, "frozen_clip", p_player, p_b.frame, vformat("'%s' went from %.3f to %.3f s. Expected %.3f s of playback including wraps since frame %d.", p_b.clip, p_a.position, p_b.position, expected, p_a.frame));
		return false;
	}
	return MIN(Math::abs(change), Math::abs(p_a.length - Math::abs(change))) > 1e-5;
}
} // namespace

void RAHChecks3D::movement(const Dictionary &p_check, const Array &p_rows, Array &r_findings) {
	const String model = p_check["model"];
	const String player = p_check["player"];
	const String walk = p_check["walk"];
	const String idle = p_check["idle"];

	bool travelled = false, settled = false, valid = false;
	MovementSample current;
	for (const Dictionary &row : p_rows) {
		const MovementSample previous = current;
		const bool previous_valid = valid;
		valid = read_sample(row, model, player, current, r_findings);
		if (!previous_valid || !valid) { continue; }
		const Vector2 delta = current.point - previous.point;
		const double step = delta.length();
		const Variant distance = current.body.get("distance", Variant());
		const Variant elapsed = current.body.get("elapsed", Variant());
		if (!number(distance) || !number(elapsed) || double(distance) + 1e-4 < step ||
				Math::abs(double(elapsed) - (current.time - previous.time)) > 1e-4) {
			add(r_findings, "missing_motion", model, current.frame, "Keep the same model in the scene for the full interval.", true);
			continue;
		}
		// Do not mistake a turn, a clip transition or a round trip for settled travel or rest.
		if (step >= 0.5 && step >= 0.9 * double(distance)) {
			const Variant backward = current.body.get("backward_fraction", Variant());
			if (!number(backward) || double(backward) < 0 || double(backward) > 1) {
				add(r_findings, "missing_motion", model, current.frame, "The interval has no usable backward travel measurement.", true);
				continue;
			}
			const double dot = current.facing.dot(delta / step);
			const bool straight = previous.facing.dot(current.facing) >= 0.999;
			if ((straight && dot < -0.7) || double(backward) > 0.5) {
				add(r_findings, "backward_travel", model, current.frame, vformat("Facing dot %.2f, %.0f%% backward travel. Verify the forward axis and turn the model toward its velocity.", dot, double(backward) * 100));
			} else if (straight && dot < 0.7) {
				add(r_findings, "misaligned", model, current.frame, vformat("Facing dot %.2f is below 0.7. Align the model with its travel.", dot));
			}
			if (!straight || current.clip != previous.clip) { continue; }
			if (current.clip != walk) {
				add(r_findings, "travel_without_walk", player, current.frame, vformat("Travelled %.2f m playing '%s'. Expected '%s'.", step, current.clip, walk));
			} else if (progressed(previous, current, player, r_findings)) {
				travelled = true;
			}
		} else if (step < 0.02 && double(distance) < 0.05) {
			if (current.clip != idle) {
				add(r_findings, current.clip == walk ? "walking_at_rest" : "rest_without_idle", player, current.frame, vformat("Standing still while playing '%s'. Select '%s' from actual motion.", current.clip, idle));
			} else if (previous.clip == idle && progressed(previous, current, player, r_findings)) {
				settled = true;
			}
		}
	}
	if (!travelled) {
		add(r_findings, "no_travel", model, current.frame, vformat("Sample at least 0.5 m of straight travel with '%s' advancing. Avoid whole-loop intervals.", walk), true);
	}
	if (!settled) {
		add(r_findings, "no_rest", model, current.frame, vformat("Sample two stationary frames with '%s' advancing. Avoid whole-loop intervals.", idle), true);
	}
}
