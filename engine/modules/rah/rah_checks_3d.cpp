/**************************************************************************/
/*  Redot Application Harness (RAH). MIT License. See LICENSE.            */
/**************************************************************************/

#include "rah_checks_3d.h"
#include "rah_game.h"

bool RAHChecks3D::number(const Variant &p_value) {
	return p_value.is_num() && Math::is_finite(double(p_value));
}

bool RAHChecks3D::vector(const Variant &p_value, Vector3 &r_vector) {
	if (p_value.get_type() != Variant::ARRAY) { return false; }
	const Array values = p_value;
	if (values.size() != 3 || !number(values[0]) || !number(values[1]) || !number(values[2])) { return false; }
	r_vector = Vector3(values[0], values[1], values[2]);
	return r_vector.is_finite();
}

Dictionary RAHChecks3D::object(const Dictionary &p_row, const String &p_node) {
	Dictionary found;
	for (const Dictionary &entry : Array(p_row.get("objects", Array()))) {
		if (entry.get("node", "") != Variant(p_node)) { continue; }
		if (!found.is_empty()) { return Dictionary(); }
		found = entry;
	}
	return found.get("status", "") == Variant("ok") ? found : Dictionary();
}

void RAHChecks3D::add(Array &r_findings, const String &p_code, const String &p_node, int p_frame, const String &p_message, bool p_incomplete) {
	Dictionary item;
	item["code"] = p_code;
	item["node"] = p_node;
	item["frame"] = p_frame;
	item["message"] = p_message.left(1024);
	if (p_incomplete) { item["incomplete"] = true; }
	r_findings.push_back(item);
}

namespace {
// Shutdown diagnostics can arrive in the child's log after its final debugger message.
bool diagnostic(const String &p_text) {
	for (const String &line : p_text.split("\n", false)) {
		const String text = line.strip_edges().to_lower();
		if (text.begins_with("error:") || text.begins_with("warning:") || text.begins_with("fatal:") ||
				text.begins_with("script error:") || text.begins_with("shader error:") || text.begins_with("parse error:") ||
				text.begins_with("user error:") || text.begins_with("user warning:") ||
				text.contains("objectdb instances leaked") || text.contains("still in use at exit")) { return true; }
	}
	return false;
}

String run_problem(const RAHGamePlan &p_plan, const Dictionary &p_result) {
	if (p_result.get("ended_by", "") != Variant("duration") || p_result.get("exit_code", Variant()) != Variant(0) ||
			p_result.get("frames", -1) != Variant(p_plan.frames)) {
		return "A complete duration run with exit code zero is required. Inspect ended_by, frames and exit_code.";
	}
	if (bool(p_result.get("truncated", false)) || bool(p_result.get("encoder_truncated", false)) || p_result.has("missing_probes")) {
		return "Evidence was truncated or a probe went missing. Reduce the request or correct the probe paths.";
	}
	if (!Array(p_result.get("errors", Array())).is_empty() || !Array(p_result.get("warnings", Array())).is_empty()) {
		return "Resolve the reported game errors or warnings before accepting the run.";
	}
	for (const Dictionary &call : Array(p_result.get("calls", Array()))) {
		if (call.has("error")) { return "A game call failed. Inspect calls before accepting the run."; }
	}
	for (const String &line : Array(p_result.get("log", Array()))) {
		if (diagnostic(line)) { return "The game log contains diagnostics. Inspect the log including shutdown."; }
	}
	return String();
}

bool complete(const Array &p_rows, const Vector<int> &p_frames, int p_fps) {
	if (p_rows.size() != p_frames.size() || p_rows.size() < 3) { return false; }
	for (int i = 0; i < p_rows.size(); i++) {
		if (p_rows[i].get_type() != Variant::DICTIONARY) { return false; }
		const Dictionary row = p_rows[i];
		const Variant time = row.get("t", Variant());
		if (row.get("frame", -1) != Variant(p_frames[i]) || !RAHChecks3D::number(time) ||
				Math::abs(double(time) - double(p_frames[i]) / p_fps) > 0.00001) { return false; }
	}
	return true;
}
} // namespace

Dictionary RAHChecks3D::report(const RAHGamePlan &p_plan, const Dictionary &p_result) {
	const String problem = run_problem(p_plan, p_result);
	const Array motion_rows = p_result.get("motion_3d", Array());
	const Array views = p_result.get("views_3d", Array());
	const Array physics = p_result.get("physics_3d", Array());
	Dictionary result;
	bool passed = true;
	for (const String &key : p_plan.checks_3d.keys()) {
		const Dictionary check = p_plan.checks_3d[key];
		const bool view = key == "camera";
		const bool pair = key == "pursuit" && Array(check["actors"]).size() == 2;
		Array findings;
		if (!problem.is_empty()) {
			add(findings, "run_incomplete", ".", -1, problem, true);
		}
		if (!complete(view ? views : motion_rows, view ? p_plan.view_frames : p_plan.motion_frames, p_plan.physics_fps) ||
				(pair && !complete(physics, p_plan.physics_frames, p_plan.physics_fps))) {
			add(findings, "missing_samples", ".", -1, "The recorded frames do not match the requested schedule.", true);
		} else if (view) {
			camera(check, views, findings);
		} else if (key == "movement") {
			movement(check, motion_rows, findings);
		} else {
			pursuit(check, motion_rows, physics, p_result.get("probes", Array()), findings);
		}
		// A directly observed defect remains a failure even if another sample is missing.
		String status = findings.is_empty() ? "passed" : "incomplete";
		for (Dictionary finding : findings) {
			if (!finding.erase("incomplete")) { status = "failed"; }
		}
		Dictionary section;
		section["status"] = status;
		section["findings"] = findings;
		result[key] = section;
		passed &= findings.is_empty();
	}
	result["passed"] = passed;
	return result;
}
