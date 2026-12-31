/**************************************************************************/
/*  Redot Application Harness (RAH). MIT License. See LICENSE.            */
/**************************************************************************/

#pragma once

#include "../rah_checks_3d.h"
#include "../rah_game.h"
#include "../rah_registry.h"
#include "tests/test_macros.h"

namespace TestRAHChecks3D {

// A 2 second run at 30 Hz. Hero walks 2 m along -Z toward Goal, then idles.
static Dictionary arguments() {
	Dictionary motion{ { "at", Array{ 2, 0.5, 0, 1.5, 1 } }, { "nodes", Array{ "Hero", "Hero/Anim", "Hero/Agent", "Goal" } }, { "forward_axis", "-z" }, { "stuck_distance", 0.1 } };
	Dictionary view{ { "at", Array{ 2, 0, 1 } }, { "nodes", Array{ "Hero/Mesh" } }, { "clearance", true } };
	Dictionary movement{ { "model", "Hero" }, { "player", "Hero/Anim" }, { "walk", "walk" }, { "idle", "idle" } };
	Dictionary pursuit{ { "target", "Goal" }, { "reach", 1.0 }, { "actors", Array{ Dictionary{ { "body", "Hero" }, { "agent", "Hero/Agent" } } } } };
	Dictionary checks{ { "movement", movement }, { "camera", Dictionary{ { "subject", "Hero/Mesh" } } }, { "pursuit", pursuit } };
	return Dictionary{ { "duration", 2 }, { "motion_3d", motion }, { "view_3d", view }, { "checks_3d", checks } };
}

static Dictionary motion_row(int p_frame, double p_z, const String &p_clip, double p_clip_at) {
	const bool walk = p_clip == "walk";
	Dictionary hero{ { "node", "Hero" }, { "status", "ok" }, { "position", Array{ 0, 0, p_z } }, { "facing", Array{ 0, 0, -1 } }, { "distance", walk ? 1.0 : 0.0 }, { "elapsed", 0.5 }, { "backward_fraction", 0.0 } };
	hero["stuck"] = !walk;
	Dictionary player{ { "type", "AnimationPlayer" }, { "node", "Hero/Anim" }, { "status", "ok" }, { "playing", true }, { "animation", p_clip }, { "position", p_clip_at }, { "length", walk ? 1.0 : 2.0 }, { "speed", 1.0 } };
	const Array destination{ 0, 0, -2.5 };
	Dictionary agent{ { "node", "Hero/Agent" }, { "type", "NavigationAgent3D" }, { "status", "ok" }, { "navigation_status", "following" },
		{ "target", destination }, { "final_position", destination }, { "path_size", 2 } };
	Dictionary goal{ { "node", "Goal" }, { "status", "ok" }, { "position", destination }, { "distance", 0.0 }, { "elapsed", 0.5 }, { "stuck", true } };
	return Dictionary{ { "frame", p_frame }, { "t", p_frame / 30.0 }, { "status", "ok" }, { "objects", Array{ hero, player, agent, goal } } };
}

static Dictionary view_row(int p_frame) {
	Dictionary mesh{ { "node", "Hero/Mesh" }, { "status", "in_view" }, { "bounds", Array{ 100, 100, 200, 200 } }, { "near_clipped", false }, { "camera_inside_bounds", false }, { "clipped", false }, { "samples", 9 }, { "blocked", 0 }, { "occlusion", "clear" }, { "blockers", Array() } };
	mesh["framing"] = "visible";
	mesh["bounds_fraction"] = 40000.0 / (1280 * 720);
	Dictionary clearance{ { "status", "clear" }, { "nodes", Array() }, { "count", 0 }, { "truncated", false } };
	return Dictionary{ { "frame", p_frame }, { "t", p_frame / 30.0 }, { "status", "ok" }, { "size", Array{ 1280, 720 } }, { "clearance", clearance }, { "objects", Array{ mesh } } };
}

// The walk clip wraps between frames 15 and 30.
static Dictionary evidence() {
	Array motion{ motion_row(0, 0, "walk", 0.0), motion_row(15, -1, "walk", 0.5), motion_row(30, -2, "walk", 0.0), motion_row(45, -2, "idle", 0.25), motion_row(60, -2, "idle", 0.75) };
	Array views{ view_row(0), view_row(30), view_row(60) };
	return Dictionary{ { "ended_by", "duration" }, { "exit_code", 0 }, { "frames", 60 }, { "errors", Array() }, { "warnings", Array() }, { "calls", Array() }, { "log", Array{ "Game ready." } }, { "motion_3d", motion }, { "views_3d", views } };
}

// Rows and objects share storage with the result, so writes through them edit the evidence.
static Dictionary row(const Dictionary &p_result, const char *p_rows, int p_row) { return Array(p_result[p_rows])[p_row]; }
static Dictionary object(const Dictionary &p_result, const char *p_rows, int p_row, int p_object = 0) { return Array(row(p_result, p_rows, p_row)["objects"])[p_object]; }
static String status(const Dictionary &p_report, const char *p_check) { return Dictionary(p_report[p_check])["status"]; }
static String code(const Dictionary &p_report, const char *p_check, int p_index = 0) {
	const Array findings = Dictionary(p_report[p_check])["findings"];
	return p_index < findings.size() ? String(Dictionary(findings[p_index])["code"]) : String();
}

TEST_CASE("[RAH] 3D checks pass a sorted 30 Hz schedule and leave the raw evidence unchanged") {
	RAHGamePlan plan;
	REQUIRE(RAHGamePlan::parse(arguments(), plan, 30).is_empty());
	CHECK(plan.frames == 60);
	CHECK(plan.motion_frames == Vector<int>{ 0, 15, 30, 45, 60 });
	CHECK(plan.view_frames == Vector<int>{ 0, 30, 60 });
	const Dictionary run = evidence();
	const Dictionary before = run.duplicate(true);
	const Dictionary report = RAHChecks3D::report(plan, run);
	CHECK(bool(report["passed"]));
	CHECK(report.size() == 4);
	for (const char *check : { "movement", "camera", "pursuit" }) {
		CAPTURE(check);
		CHECK(status(report, check) == "passed");
		CHECK(code(report, check).is_empty());
	}
	CHECK(run.recursive_equal(before, 0));
}

TEST_CASE("[RAH] 3D checks never pass an early, truncated or diagnosed run with valid samples") {
	RAHGamePlan plan;
	REQUIRE(RAHGamePlan::parse(arguments(), plan, 30).is_empty());
	for (int i = 0; i < 5; i++) {
		CAPTURE(i);
		Dictionary run = evidence();
		if (i == 0) { run["ended_by"] = "stopped"; }
		if (i == 1) { run["frames"] = 59; }
		if (i == 2) { run["exit_code"] = 1; }
		if (i == 3) { run["truncated"] = true; }
		if (i == 4) { Array(run["log"]).push_back("  ERROR: 2 resources still in use at exit."); }
		const Dictionary report = RAHChecks3D::report(plan, run);
		CHECK_FALSE(bool(report["passed"]));
		for (const char *check : { "movement", "camera", "pursuit" }) {
			CHECK(status(report, check) == "incomplete");
			CHECK(code(report, check) == "run_incomplete");
		}
	}
}

TEST_CASE("[RAH] 3D checks report a missing sample or frame as incomplete for its sampler only") {
	RAHGamePlan plan;
	REQUIRE(RAHGamePlan::parse(arguments(), plan, 30).is_empty());
	Dictionary run = evidence();
	Array(run["motion_3d"]).remove_at(2);
	Dictionary report = RAHChecks3D::report(plan, run);
	CHECK_FALSE(bool(report["passed"]));
	CHECK(status(report, "camera") == "passed");
	CHECK(status(report, "movement") == "incomplete");
	CHECK(code(report, "movement") == "missing_samples");
	CHECK(code(report, "pursuit") == "missing_samples");
	for (int i = 0; i < 2; i++) {
		run = evidence();
		row(run, "views_3d", 1)[i ? "t" : "frame"] = i ? Variant(1.5) : Variant(31);
		report = RAHChecks3D::report(plan, run);
		CHECK(status(report, "camera") == "incomplete");
		CHECK(code(report, "camera") == "missing_samples");
		CHECK(status(report, "movement") == "passed");
	}
}

TEST_CASE("[RAH] 3D checks fail observed defects and keep unusable evidence incomplete") {
	RAHGamePlan plan;
	REQUIRE(RAHGamePlan::parse(arguments(), plan, 30).is_empty());
	// The idle clip stops advancing, so no settled rest is ever observed.
	Dictionary run = evidence();
	object(run, "motion_3d", 4, 1)["position"] = 0.25;
	Dictionary report = RAHChecks3D::report(plan, run);
	CHECK(status(report, "movement") == "failed");
	CHECK(code(report, "movement") == "frozen_clip");
	CHECK(code(report, "movement", 1) == "no_rest");
	// The near plane cuts the subject while the clearance scan disagrees: the defect still fails.
	run = evidence();
	object(run, "views_3d", 1)["near_clipped"] = true;
	report = RAHChecks3D::report(plan, run);
	CHECK(status(report, "camera") == "failed");
	CHECK(code(report, "camera") == "inconsistent_evidence");
	CHECK(code(report, "camera", 1) == "camera_intrusion");
	// A moving target cannot judge the approach, and a body that stays put is out of reach.
	run = evidence();
	object(run, "motion_3d", 4, 3)["position"] = Array{ 2, 0, -2.5 };
	report = RAHChecks3D::report(plan, run);
	CHECK(status(report, "pursuit") == "incomplete");
	CHECK(code(report, "pursuit") == "target_moved");
	run = evidence();
	for (int i = 0; i < 5; i++) {
		object(run, "motion_3d", i, 3)["position"] = Array{ 0, 0, -4 };
		object(run, "motion_3d", i, 2)["target"] = Array{ 0, 0, -4 };
		object(run, "motion_3d", i, 2)["final_position"] = Array{ 0, 0, -4 };
	}
	report = RAHChecks3D::report(plan, run);
	CHECK(status(report, "pursuit") == "failed");
	CHECK(code(report, "pursuit") == "stalled");
	CHECK(status(report, "movement") == "passed");
}

TEST_CASE("[RAH] 3D checks distinguish unobservable loops, defects and unrelated routes") {
	RAHGamePlan plan;
	REQUIRE(RAHGamePlan::parse(arguments(), plan, 30).is_empty());
	Dictionary run = evidence();
	for (int i = 3; i < 5; i++) {
		Dictionary player = object(run, "motion_3d", i, 1);
		player["length"] = 0.5;
		player["position"] = 0.25;
	}
	Dictionary report = RAHChecks3D::report(plan, run);
	CHECK(status(report, "movement") == "incomplete");
	CHECK(code(report, "movement") == "no_rest");
	run = evidence();
	object(run, "motion_3d", 1)["backward_fraction"] = 1.0;
	object(run, "motion_3d", 4, 1)["playing"] = false;
	Array(run["log"]).push_back("WARNING: ObjectDB instances leaked at exit.");
	report = RAHChecks3D::report(plan, run);
	CHECK(status(report, "movement") == "failed");
	CHECK(code(report, "movement") == "run_incomplete");
	CHECK(code(report, "movement", 1) == "backward_travel");
	CHECK(code(report, "movement", 2) == "invalid_sample");
	run = evidence();
	object(run, "motion_3d", 0, 2)["target"] = Array{ 4, 0, 2 };
	report = RAHChecks3D::report(plan, run);
	CHECK(status(report, "pursuit") == "incomplete");
	CHECK(code(report, "pursuit") == "wrong_target");
	// A malformed clearance scan must never be cleared through a shared Array.
	Dictionary scan = row(run, "views_3d", 1)["clearance"];
	scan["nodes"] = Array{ "Wall" };
	const Dictionary before = run.duplicate(true);
	report = RAHChecks3D::report(plan, run);
	CHECK(status(report, "camera") == "incomplete");
	CHECK(run.recursive_equal(before, 0));
}

TEST_CASE("[RAH] 3D check plans require the evidence each check reads") {
	RAHGamePlan plan;
	Dictionary args = arguments();
	Dictionary motion = args["motion_3d"];
	motion.erase("forward_axis");
	CHECK(RAHRegistry::is_error(RAHGamePlan::parse(args, plan, 30)));
	motion["forward_axis"] = "-z";
	motion.erase("stuck_distance");
	CHECK(RAHRegistry::is_error(RAHGamePlan::parse(args, plan, 30)));
	motion["stuck_distance"] = 0.1;
	Dictionary view = args["view_3d"];
	view["at"] = Array{ 0, 2 };
	CHECK(RAHRegistry::is_error(RAHGamePlan::parse(args, plan, 30)));
	view["at"] = Array{ 2, 0, 1 };
	// Two actors also need both bodies in physics_3d on the motion_3d frames.
	Array(motion["nodes"]).append_array(Array{ "Ally", "Ally/Agent" });
	Array(Dictionary(Dictionary(args["checks_3d"])["pursuit"])["actors"]).push_back(Dictionary{ { "body", "Ally" }, { "agent", "Ally/Agent" } });
	CHECK(RAHRegistry::is_error(RAHGamePlan::parse(args, plan, 30)));
	Dictionary physics{ { "at", Array{ 0, 1, 2 } }, { "nodes", Array{ "Hero", "Ally" } } };
	args["physics_3d"] = physics;
	CHECK(RAHRegistry::is_error(RAHGamePlan::parse(args, plan, 30)));
	physics["at"] = motion["at"];
	CHECK(RAHGamePlan::parse(args, plan, 30).is_empty());
	CHECK(plan.physics_frames == plan.motion_frames);
}

static Dictionary at_row(const Array &p_rows, int p_index) { return p_rows[p_index]; }

// The base run with a shared hit counter probed on every motion frame.
static Dictionary hit_arguments() {
	Dictionary args = arguments();
	Dictionary checks = args["checks_3d"];
	Dictionary pursuit = checks["pursuit"];
	pursuit["hits"] = "attacks_landed";
	Dictionary probe;
	probe["path"] = "Hero:attacks_landed";
	probe["every"] = 0.5;
	Array probes;
	probes.push_back(probe);
	args["probes"] = probes;
	return args;
}

static Dictionary hit_evidence(const Array &p_hits) {
	Dictionary run = evidence();
	Array probes;
	for (int i = 0; i < p_hits.size(); i++) {
		Dictionary values;
		values["Hero:attacks_landed"] = p_hits[i];
		Dictionary sample;
		sample["frame"] = i * 15;
		sample["t"] = i * 0.5;
		sample["values"] = values;
		probes.push_back(sample);
	}
	run["probes"] = probes;
	return run;
}

// Hero waits half a metre from Goal for the whole run without a route.
static void start_in_reach(const Dictionary &p_run) {
	for (int i = 0; i < 5; i++) {
		object(p_run, "motion_3d", i)["position"] = Array{ 0, 0, -2 };
		Dictionary agent = object(p_run, "motion_3d", i, 2);
		agent["navigation_status"] = "no_path";
		agent["path_size"] = 0;
		agent.erase("final_position");
	}
}

TEST_CASE("[RAH] 3D pursuit judges new hits in reach and keeps the approach rules") {
	RAHGamePlan plan;
	REQUIRE(RAHGamePlan::parse(hit_arguments(), plan, 30).is_empty());
	// An approach and a start in reach without a route both pass on new hits.
	// A hit on the last sample counts, and other probe rows are ignored.
	for (int i = 0; i < 2; i++) {
		CAPTURE(i);
		Dictionary run = hit_evidence(Array{ 5, 5, 5, 5, 6 });
		if (i) { start_in_reach(run); }
		Dictionary values;
		values["Hero:health"] = 3;
		Dictionary extra;
		extra["frame"] = 15;
		extra["t"] = 0.5;
		extra["values"] = values;
		Array(run["probes"]).push_back(extra);
		const Dictionary before = run.duplicate(true);
		Dictionary report = RAHChecks3D::report(plan, run);
		CHECK(status(report, "pursuit") == "passed");
		CHECK(code(report, "pursuit").is_empty());
		CHECK(run.recursive_equal(before, 0));
		// Hits landed before the first sample earn no credit.
		run = hit_evidence(Array{ 5, 5, 5, 5, 5 });
		if (i) { start_in_reach(run); }
		report = RAHChecks3D::report(plan, run);
		CHECK(status(report, "pursuit") == "failed");
		CHECK(code(report, "pursuit") == "no_hits");
		CHECK(code(report, "pursuit", 1).is_empty());
		const Dictionary finding = Array(Dictionary(report["pursuit"])["findings"])[0];
		CHECK(finding["node"] == Variant("Hero"));
		CHECK(finding["frame"] == Variant(60));
	}
	// A start outside reach still needs a route.
	Dictionary run = hit_evidence(Array{ 0, 0, 1, 1, 2 });
	object(run, "motion_3d", 0, 2)["navigation_status"] = "no_path";
	Dictionary report = RAHChecks3D::report(plan, run);
	CHECK(status(report, "pursuit") == "incomplete");
	CHECK(code(report, "pursuit") == "not_following");
	// New hits do not excuse ending out of reach.
	run = hit_evidence(Array{ 0, 0, 1, 1, 2 });
	for (int i = 0; i < 5; i++) {
		object(run, "motion_3d", i, 3)["position"] = Array{ 0, 0, -4 };
		object(run, "motion_3d", i, 2)["target"] = Array{ 0, 0, -4 };
		object(run, "motion_3d", i, 2)["final_position"] = Array{ 0, 0, -4 };
	}
	report = RAHChecks3D::report(plan, run);
	CHECK(status(report, "pursuit") == "failed");
	CHECK(code(report, "pursuit") == "stalled");
	CHECK(code(report, "pursuit", 1).is_empty());

	// Without hits the counter is never read and a start in reach stays unusable.
	RAHGamePlan legacy;
	REQUIRE(RAHGamePlan::parse(arguments(), legacy, 30).is_empty());
	run = hit_evidence(Array{ 2, 1, "bad", 0, 0 });
	CHECK(status(RAHChecks3D::report(legacy, run), "pursuit") == "passed");
	start_in_reach(run);
	report = RAHChecks3D::report(legacy, run);
	CHECK(status(report, "pursuit") == "incomplete");
	CHECK(code(report, "pursuit") == "started_in_reach");
}

TEST_CASE("[RAH] 3D pursuit keeps missing, repeated, falling and malformed hit counts incomplete") {
	RAHGamePlan plan;
	REQUIRE(RAHGamePlan::parse(hit_arguments(), plan, 30).is_empty());
	for (int i = 0; i < 12; i++) {
		CAPTURE(i);
		Dictionary run = hit_evidence(Array{ 0, 0, 1, 1, 2 });
		Array probes = run["probes"];
		Dictionary values = at_row(probes, i == 4 ? 3 : i == 5 ? 0 : 2)["values"];
		const char *key = "Hero:attacks_landed";
		if (i == 0) { run.erase("probes"); }
		if (i == 1) { probes.remove_at(2); }
		if (i == 2) { values.erase(key); }
		if (i == 3) { probes.push_back(at_row(probes, 2).duplicate(true)); }
		if (i == 4) { values[key] = 0; }
		if (i == 5) { values[key] = -1; }
		if (i == 6) { values[key] = 0.5; }
		if (i == 7) { values[key] = INFINITY; }
		if (i == 8) { values[key] = NAN; }
		if (i == 9) { values[key] = "1"; }
		if (i == 10) { values[key] = true; }
		if (i == 11) { values[key] = Variant(); }
		const Dictionary report = RAHChecks3D::report(plan, run);
		CHECK_FALSE(bool(report["passed"]));
		CHECK(status(report, "movement") == "passed");
		CHECK(status(report, "pursuit") == "incomplete");
		CHECK(code(report, "pursuit") == "invalid_hits");
		CHECK(code(report, "pursuit", 1).is_empty());
		const Dictionary finding = Array(Dictionary(report["pursuit"])["findings"])[0];
		CHECK(finding["node"] == Variant("Hero"));
		CHECK(finding["frame"] == Variant(i == 0 || i == 5 ? 0 : i == 4 ? 45 : 30));
	}
}

TEST_CASE("[RAH] 3D pursuit reads the shared hit counter on each of two actors") {
	Dictionary args = hit_arguments();
	Dictionary motion = args["motion_3d"];
	Array(motion["nodes"]).append_array(Array{ "Ally", "Ally/Agent" });
	Array(Dictionary(Dictionary(args["checks_3d"])["pursuit"])["actors"]).push_back(Dictionary{ { "body", "Ally" }, { "agent", "Ally/Agent" } });
	args["physics_3d"] = Dictionary{ { "at", motion["at"] }, { "nodes", Array{ "Hero", "Ally" } } };
	Dictionary probe;
	probe["path"] = "Ally:attacks_landed";
	probe["every"] = 0.5;
	Array(args["probes"]).push_back(probe);
	RAHGamePlan plan;
	REQUIRE(RAHGamePlan::parse(args, plan, 30).is_empty());
	const char *statuses[] = { "passed", "failed", "incomplete" };
	const char *codes[] = { "", "no_hits", "invalid_hits" };
	for (int i = 0; i < 3; i++) {
		CAPTURE(i);
		Dictionary run = hit_evidence(Array{ 0, 0, 1, 1, 2 });
		Array physics;
		for (int j = 0; j < 5; j++) {
			Array objects = row(run, "motion_3d", j)["objects"];
			Dictionary ally = object(run, "motion_3d", j).duplicate(true);
			ally["node"] = "Ally";
			Dictionary agent = object(run, "motion_3d", j, 2).duplicate(true);
			agent["node"] = "Ally/Agent";
			objects.push_back(ally);
			objects.push_back(agent);
			Array bodies;
			for (const char *name : { "Hero", "Ally" }) {
				bodies.push_back(Dictionary{ { "node", name }, { "status", "ok" }, { "position", ally["position"] }, { "contact_status", "ok" }, { "contacts", Array() }, { "contact_count", 0 }, { "truncated", false } });
			}
			physics.push_back(Dictionary{ { "frame", j * 15 }, { "t", j * 0.5 }, { "status", "ok" }, { "objects", bodies } });
			// Ally lands one late hit, never hits, or has no counter.
			Dictionary values = row(run, "probes", j)["values"];
			if (i < 2) { values["Ally:attacks_landed"] = i == 0 && j == 4 ? 1 : 0; }
		}
		run["physics_3d"] = physics;
		const Dictionary report = RAHChecks3D::report(plan, run);
		CHECK(status(report, "pursuit") == statuses[i]);
		CHECK(code(report, "pursuit") == codes[i]);
		CHECK(code(report, "pursuit", 1).is_empty());
		if (i) {
			const Dictionary finding = Array(Dictionary(report["pursuit"])["findings"])[0];
			CHECK(finding["node"] == Variant("Ally"));
		}
	}
}

TEST_CASE("[RAH] 3D camera findings measure each run of mostly blocked samples") {
	Dictionary args = arguments();
	Dictionary view_args = args["view_3d"];
	view_args["at"] = Array{ 0, 0.2, 0.4, 0.6, 0.8, 1, 1.2, 1.4 };
	RAHGamePlan plan;
	REQUIRE(RAHGamePlan::parse(args, plan, 30).is_empty());
	REQUIRE(plan.view_frames.size() == 8);
	// The first four samples repeat the M10.20 obstruction. A clear sample and
	// an exact half each end a run. A change of blocker does not.
	const int blocked[] = { 3, 3, 4, 3, 0, 3, 2, 4 };
	const int consecutive[] = { 1, 2, 3, 4, 0, 1, 0, 1 };
	const int first[] = { 0, 0, 0, 0, 0, 5, 0, 7 };
	Dictionary run = evidence();
	Array views;
	for (int i = 0; i < 8; i++) {
		const Dictionary view = view_row(plan.view_frames[i]);
		Dictionary mesh = Array(view["objects"])[0];
		const String state = !blocked[i] ? "clear" : blocked[i] == 4 ? "blocked" : "partial";
		mesh["samples"] = 4;
		mesh["blocked"] = blocked[i];
		mesh["occlusion"] = state;
		mesh["framing"] = blocked[i] ? state : String("visible");
		if (blocked[i]) { mesh["blockers"] = i == 2 ? Array{ "Sentry1", "Wall" } : i == 3 ? Array{ "Wall" } : Array{ "Sentry1" }; }
		views.push_back(view);
	}
	run["views_3d"] = views;
	const Dictionary before = run.duplicate(true);
	const Dictionary report = RAHChecks3D::report(plan, run);
	CHECK(status(report, "camera") == "failed");
	const Array findings = Dictionary(report["camera"])["findings"];
	REQUIRE(findings.size() == 6);
	int next = 0;
	for (int i = 0; i < 8; i++) {
		if (!consecutive[i]) { continue; }
		CAPTURE(i);
		const Dictionary finding = findings[next++];
		CHECK(finding["code"] == Variant("occluded"));
		CHECK(finding["node"] == Variant("Hero/Mesh"));
		CHECK(finding["frame"] == Variant(plan.view_frames[i]));
		CHECK(finding["blocked"] == Variant(blocked[i]));
		CHECK(finding["samples"] == Variant(4));
		CHECK(finding["blockers"] == object(run, "views_3d", i)["blockers"]);
		CHECK(finding["first_frame"] == Variant(plan.view_frames[first[i]]));
		CHECK(finding["consecutive_samples"] == Variant(consecutive[i]));
	}
	CHECK(run.recursive_equal(before, 0));
}

TEST_CASE("[RAH] 3D pursuit plans accept only a single hit property name") {
	RAHGamePlan plan;
	Dictionary args = hit_arguments();
	CHECK(RAHGamePlan::parse(args, plan, 30).is_empty());
	Dictionary pursuit = Dictionary(args["checks_3d"])["pursuit"];
	for (const char *name : { "", " ", "stats:hits", "stats.hits", "Hero/hits", ":hits" }) {
		CAPTURE(name);
		pursuit["hits"] = name;
		CHECK(RAHRegistry::is_error(RAHGamePlan::parse(args, plan, 30)));
	}
	pursuit["hits"] = 3;
	CHECK(RAHRegistry::is_error(RAHGamePlan::parse(args, plan, 30)));
}

} // namespace TestRAHChecks3D
