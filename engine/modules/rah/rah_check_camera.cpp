/**************************************************************************/
/*  Redot Application Harness (RAH). MIT License. See LICENSE.            */
/**************************************************************************/

#include "rah_checks_3d.h"

namespace {
// Bounds this wide or tall read as an extreme close-up.
const double FULL_SCREEN = 0.9;
// Bounds covering this share of the viewport area are oversized.
const double OVERSIZED = 0.5;
// view_3d casts a 3 by 3 grid of occlusion rays.
const int RAYS = 9;
// Slack in pixels for bounds that sit on the viewport edge.
const double EDGE = 0.01;

// Sampled views in a row where most sight lines to the subject are blocked.
// Nothing is known about the frames between samples.
struct Streak {
	int first_frame = 0;
	int samples = 0;
};

bool flag(const Dictionary &p_from, const char *p_key, bool &r_value) {
	const Variant value = p_from.get(p_key, Variant());
	r_value = value.get_type() == Variant::BOOL && bool(value);
	return value.get_type() == Variant::BOOL;
}

bool count(const Dictionary &p_from, const char *p_key, int64_t &r_value) {
	const Variant value = p_from.get(p_key, Variant());
	r_value = value.get_type() == Variant::INT ? int64_t(value) : 0;
	return value.get_type() == Variant::INT;
}

bool numbers(const Variant &p_value, int p_count, double *r_out) {
	if (p_value.get_type() != Variant::ARRAY) { return false; }
	const Array values = p_value;
	if (values.size() != p_count) { return false; }
	for (int i = 0; i < p_count; i++) {
		if (!RAHChecks3D::number(values[i])) { return false; }
		r_out[i] = values[i];
	}
	return true;
}

bool paths(const Variant &p_value, Array &r_paths) {
	if (p_value.get_type() != Variant::ARRAY) { return false; }
	r_paths = p_value;
	for (int i = 0; i < r_paths.size(); i++) {
		const Variant path = r_paths[i];
		if (path.get_type() != Variant::STRING || String(path).is_empty()) { return false; }
	}
	return true;
}

String joined(const Array &p_paths) {
	String text;
	for (int i = 0; i < p_paths.size(); i++) { text += (i ? ", " : "") + String(p_paths[i]); }
	return text;
}

int percent(double p_share) {
	return int(Math::round(p_share * 100.0));
}

// Every mesh the near plane cuts. False means the scan is missing, malformed
// or self-contradictory. A truncated scan is still usable but not complete.
bool clearance(const Dictionary &p_row, Array &r_cut, bool &r_truncated) {
	const Variant value = p_row.get("clearance", Variant());
	if (value.get_type() != Variant::DICTIONARY) { return false; }
	const Dictionary scan = value;
	int64_t total = 0;
	if (!paths(scan.get("nodes", Variant()), r_cut) || !flag(scan, "truncated", r_truncated) || !count(scan, "count", total)) { return false; }
	if (total < r_cut.size() || r_truncated != (total > r_cut.size())) { return false; }
	return String(scan.get("status", String())) == (total ? "intersecting" : "clear");
}

void subject_in_view(const Dictionary &p_object, const String &p_subject, int p_frame, const double *p_size, const Array &p_cut, bool p_cut_complete, Streak &r_streak, Array &r_findings) {
	double bounds[4];
	if (!numbers(p_object.get("bounds", Variant()), 4, bounds) || bounds[2] <= 0 || bounds[3] <= 0 || bounds[0] < 0 || bounds[1] < 0 || bounds[0] + bounds[2] > p_size[0] + EDGE || bounds[1] + bounds[3] > p_size[1] + EDGE) {
		RAHChecks3D::add(r_findings, "invalid_bounds", p_subject, p_frame, "The subject has no usable screen bounds inside the viewport.", true);
		return;
	}
	bool near = false, inside = false, clipped = false;
	const bool flags = flag(p_object, "near_clipped", near) && flag(p_object, "camera_inside_bounds", inside) && flag(p_object, "clipped", clipped);
	if (!flags) {
		RAHChecks3D::add(r_findings, "invalid_clipping", p_subject, p_frame, "The subject sample has no near_clipped, camera_inside_bounds and clipped flags.", true);
		return;
	}
	const double wide = bounds[2] / p_size[0];
	const double tall = bounds[3] / p_size[1];
	const double area = wide * tall;
	const Variant fraction = p_object.get("bounds_fraction", Variant());
	const String occlusion = p_object.get("occlusion", "");
	const String framing = near ? String("near_cut") : inside ? String("inside_bounds") : occlusion == "clear" ? String("visible") : occlusion;
	if ((p_cut_complete && near != p_cut.has(p_subject)) || !RAHChecks3D::number(fraction) || Math::abs(double(fraction) - area) > 1e-5 ||
			p_object.get("framing", "") != Variant(framing)) {
		RAHChecks3D::add(r_findings, "inconsistent_evidence", p_subject, p_frame, "Check the clearance scan, framing and measured screen bounds for disagreement.", true);
	}

	// Camera against the subject itself.
	if (near) {
		RAHChecks3D::add(r_findings, "camera_intrusion", p_subject, p_frame, "The camera near plane cuts through the subject.");
	} else if (inside) {
		RAHChecks3D::add(r_findings, "camera_intrusion", p_subject, p_frame, "The camera sits inside the subject's bounding box.");
	}

	// Size on screen. A subject that fills the screen is cut off by nature,
	// so the edge clip is only reported on its own.
	if (wide >= FULL_SCREEN || tall >= FULL_SCREEN || area >= OVERSIZED) {
		RAHChecks3D::add(r_findings, "screen_filled", p_subject, p_frame, vformat("The subject bounds span %d%% of the width, %d%% of the height and %d%% of the area of the view.", percent(wide), percent(tall), percent(area)));
	} else if (clipped && !near) {
		RAHChecks3D::add(r_findings, "clipped", p_subject, p_frame, "The subject is cut off at the edge of the view.");
	}

	// Line of sight, judged from the raw ray counts.
	int64_t samples = 0, blocked = 0;
	if (!count(p_object, "samples", samples) || !count(p_object, "blocked", blocked) || samples < 0 || samples > RAYS || blocked < 0 || blocked > samples) {
		RAHChecks3D::add(r_findings, "invalid_occlusion", p_subject, p_frame, "The subject sample has no usable occlusion ray counts.", true);
		return;
	}
	if (samples == 0) {
		RAHChecks3D::add(r_findings, "occlusion_unknown", p_subject, p_frame, "No occlusion ray reached the subject, so its line of sight is unknown.", true);
		return;
	}
	const String expected = !blocked ? "clear" : blocked == samples ? "blocked" : "partial";
	Array blockers;
	if (occlusion != expected || !paths(p_object.get("blockers", Variant()), blockers) || blockers.is_empty() != (blocked == 0) || blockers.size() > blocked || blockers.has(p_subject)) {
		RAHChecks3D::add(r_findings, "inconsistent_evidence", p_subject, p_frame, "The occlusion state, blockers and blocked ray counts disagree.", true);
		return;
	}
	if (blocked * 2 > samples) {
		RAHChecks3D::add(r_findings, "occluded", p_subject, p_frame, vformat("The subject is hidden on %d of %d sight lines by %s.", blocked, samples, joined(blockers)));
		if (r_streak.samples == 0) { r_streak.first_frame = p_frame; }
		r_streak.samples++;
		Dictionary finding = r_findings[r_findings.size() - 1];
		finding["blocked"] = blocked;
		finding["samples"] = samples;
		finding["blockers"] = blockers.duplicate();
		finding["first_frame"] = r_streak.first_frame;
		finding["consecutive_samples"] = r_streak.samples;
	}
}

void sample(const Dictionary &p_row, const String &p_subject, int p_frame, Streak &r_streak, Array &r_findings) {
	const String status = p_row.get("status", String());
	if (status != "ok") {
		RAHChecks3D::add(r_findings, "view_unavailable", p_subject, p_frame, vformat("The 3D view sample has status '%s'.", status), true);
		return;
	}
	double size[2];
	if (!numbers(p_row.get("size", Variant()), 2, size) || size[0] <= 0 || size[1] <= 0) {
		RAHChecks3D::add(r_findings, "view_unavailable", p_subject, p_frame, "The 3D view sample has no usable viewport size.", true);
		return;
	}

	// Camera against everything else in the scene.
	Array cut;
	bool truncated = false;
	const bool scanned = clearance(p_row, cut, truncated);
	if (!scanned) {
		cut = Array();
		RAHChecks3D::add(r_findings, "clearance_unavailable", p_subject, p_frame, "The sample has no usable clearance scan.", true);
	} else if (truncated) {
		RAHChecks3D::add(r_findings, "clearance_truncated", p_subject, p_frame, "The clearance scan lists only some of the meshes the camera cuts.", true);
	}
	for (int i = 0; i < cut.size(); i++) {
		const String node = cut[i];
		if (node != p_subject) {
			RAHChecks3D::add(r_findings, "camera_intrusion", node, p_frame, "The camera near plane cuts through this mesh. See clearance.nodes for all recorded cuts.");
			break;
		}
	}

	// The subject must be listed exactly once to be judged.
	Dictionary object;
	int matches = 0;
	const Variant listed = p_row.get("objects", Variant());
	const Array objects = listed.get_type() == Variant::ARRAY ? Array(listed) : Array();
	for (int i = 0; i < objects.size(); i++) {
		const Variant entry = objects[i];
		if (entry.get_type() != Variant::DICTIONARY || Dictionary(entry).get("node", Variant()) != Variant(p_subject)) { continue; }
		object = entry;
		matches++;
	}
	if (matches != 1) {
		RAHChecks3D::add(r_findings, "subject_not_sampled", p_subject, p_frame, vformat("The sample lists the subject %d times instead of once.", matches), true);
		return;
	}
	const String state = object.get("status", String());
	if (state == "in_view") {
		subject_in_view(object, p_subject, p_frame, size, cut, scanned && !truncated, r_streak, r_findings);
	} else if (state == "missing") {
		RAHChecks3D::add(r_findings, "subject_missing", p_subject, p_frame, "The subject node does not exist.");
	} else if (state == "outside" || state == "behind") {
		RAHChecks3D::add(r_findings, "off_camera", p_subject, p_frame, state == "behind" ? "The subject is behind the camera." : "The subject is outside the camera view.");
	} else if (state == "hidden" || state == "layer_masked" || state == "other_viewport") {
		RAHChecks3D::add(r_findings, "subject_hidden", p_subject, p_frame, vformat("The camera does not draw the subject (%s).", state));
	} else {
		// not_mesh, empty, invalid and anything a newer sampler may add.
		RAHChecks3D::add(r_findings, "subject_unmeasured", p_subject, p_frame, vformat("The subject could not be measured (status '%s').", state), true);
	}
}
} // namespace

void RAHChecks3D::camera(const Dictionary &p_check, const Array &p_rows, Array &r_findings) {
	const String subject = p_check["subject"];
	Streak streak;
	for (const Dictionary &row : p_rows) {
		const int previous = streak.samples;
		sample(row, subject, row["frame"], streak, r_findings);
		// Any sample that did not extend the streak ends it.
		if (streak.samples == previous) { streak = Streak(); }
	}
}
