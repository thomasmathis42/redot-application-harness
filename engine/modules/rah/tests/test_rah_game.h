/**************************************************************************/
/*  Redot Application Harness (RAH). MIT License. See LICENSE.            */
/**************************************************************************/

#pragma once

#include "../rah_call_context.h"

#include "../rah_game.h"
#include "../rah_game_registry.h"
#include "../rah_game_tools.h"
#include "../rah_registry.h"
#include "tests/test_macros.h"

#include "core/config/engine.h"
#include "core/input/input.h"
#include "core/io/json.h"
#include "modules/gdscript/gdscript.h"
#include "scene/3d/node_3d.h"
#include "scene/main/window.h"

#include <limits>
#ifdef WINDOWS_ENABLED
#include <windows.h>
#endif

struct RAHGameTestAccess {
	static void registry(RAHGame *p_agent, RAHGameRegistry *p_registry) { p_agent->registry = p_registry; }
	static Dictionary call(RAHGame *p_agent, const Dictionary &p_event, int p_frame) { return p_agent->_call(p_event, p_frame); }
	static Dictionary observe(RAHGame *p_agent, int p_frame) {
		p_agent->frame = p_frame;
		return p_agent->_check_replication();
	}
	static int frame(RAHGame *p_agent) { return p_agent->frame.load(); }
	static Dictionary step(RAHGame *p_agent, int p_frame, const Dictionary &p_args) {
		p_agent->frame = p_frame;
		return p_agent->_step(p_args);
	}
	static const Array &events(RAHGame *p_agent) { return p_agent->plan.timeline; }
	static void before_frame(RAHGame *p_agent) { p_agent->_before_frame(); }
	static void configure(RAHGame *p_agent, const Dictionary &p_args) { p_agent->_configure(p_args); }
	static int physics_fps(RAHGame *p_agent) { return p_agent->plan.physics_fps; }
	static void attach(RAHGameTree *p_tree, RAHGame *p_agent) {
		p_tree->agent = p_agent;
		p_agent->configured = true;
		p_agent->plan.frames = 1;
		p_tree->get_root()->add_child(p_agent);
	}
	static void startup_check(RAHGameTree *p_tree, RAHGame *p_agent) { p_tree->agent = p_agent; p_tree->_finish_startup(); p_tree->agent = nullptr; }
	static bool finished(RAHGame *p_agent) { return p_agent->finished; }
	static void finish(RAHGame *p_agent, const String &p_reason) { p_agent->_finish(p_reason); }
	static void exiting(RAHGame *p_agent) {
		Dictionary result;
		result["exit_code"] = 7;
		p_agent->_send_final("exiting", result);
	}
	static Error stop(RAHGame *p_agent) {
		bool captured = false;
		return RAHGame::_capture(p_agent, "stop", Array{ String() }, captured);
	}
	static Dictionary final(RAHGame *p_agent) { return p_agent->final_result; }
	static bool output_directory(const String &p_state_root, const String &p_run, String &r_directory) { return RAHGame::_output_directory(p_state_root, p_run, r_directory); }
	static void watch(RAHGame *p_agent, Window *p_window) { p_agent->_watch_window(p_window); }
	static bool had_focus(RAHGame *p_agent) { return p_agent->had_focus; }
	static int native_reports(RAHGame *p_agent) { return p_agent->native_reported.size(); }
	static void check_native(RAHGame *p_agent, Window *p_window) { p_agent->_check_native(p_window); }
	static String message(RAHGame *p_agent) { return p_agent->final_message; }
};

struct RAHGameToolsTestAccess {
	static bool supervise(RAHGameTools &p_tools, int64_t p_pid) {
		p_tools.games[0].pid = p_pid;
		p_tools.count = 1;
		p_tools.games[0].active = true;
		p_tools.games[0].result["ended_by"] = "duration";
		return p_tools.games[0]._supervise_process();
	}
	static Dictionary stop(RAHGameTools &p_tools) { return p_tools._stop(Dictionary()); }
	static bool running(RAHGameTools &p_tools) { return p_tools.games[0]._tree_running(); }
	static void final(RAHGameTools &p_tools) { p_tools.games[0].final_received = true; }
	static String reason(RAHGameTools &p_tools) { return p_tools.games[0].result["ended_by"]; }
	static bool timeout(RAHGameTools &p_tools) { return p_tools.games[0]._kill("timeout") && p_tools.games[0]._wait_for_exit(); }
	static void *job(RAHGameTools &p_tools) { return p_tools.games[0].job_handle; }
	static int64_t exit_code(RAHGameTools &p_tools) { return p_tools.games[0]._process_exit_code(); }
	static bool assign(RAHGameTools &p_tools, int64_t p_pid, void *p_handle) {
		p_tools.games[0].pid = p_pid;
		p_tools.games[0].process_handle = p_handle;
		p_tools.count = 1;
		p_tools.games[0].active = true;
		return p_tools.games[0]._assign_job();
	}
	static void terminate(RAHGameTools &p_tools) { p_tools.games[0]._terminate_tree(); }
	static void find_descendants(RAHGameTools &p_tools) { p_tools.games[0]._find_descendants(); }
	static int descendant_count(RAHGameTools &p_tools) { return p_tools.games[0].descendants.size(); }
	static bool cleanup(RAHGameTools &p_tools) { return p_tools.games[0]._cleanup_step(); }
	static bool wait(RAHGameTools &p_tools) { return p_tools.games[0]._wait_for_exit(); }
	static uint64_t deadline(RAHGameTools &p_tools) { return p_tools.games[0].cleanup_deadline_msec; }
	static void expire_cleanup(RAHGameTools &p_tools) { p_tools.games[0].cleanup_deadline_msec = 1; }
	static Array warnings(RAHGameTools &p_tools) { return p_tools.games[0].result.get("warnings", Array()); }
	static void failed_job_query(RAHGameTools &p_tools, void *p_handle) { p_tools.games[0].job_handle = p_handle; }
	static Dictionary failed_cleanup(RAHGameTools &p_tools) {
		p_tools.games[0].failure = RAHReadSupport::error("bad_argument", "invalid probe");
		p_tools.games[0]._warning("cleanup_failed", "game process cleanup did not complete within 10 seconds");
		return p_tools.games[0].failure;
	}
};

namespace TestRAHGame {

struct GameHandler : Object {
	RAHGameRegistry *registry = nullptr;
	int score = 0;
	bool pressed = false;
	Variant invoke(const Dictionary &p_args) {
		const int amount = p_args["amount"];
		if (amount == -1) { return registry->make_error("handler refused"); }
		if (amount == -2) { ERR_PRINT("game handler failure"); return Variant(); }
		if (amount == -3) { return 7; }
		if (amount == -4) { WARN_PRINT("game handler warning"); return Variant(); }
		score += amount;
		Dictionary result;
		result["score"] = score;
		pressed = Input::get_singleton() && Input::get_singleton()->is_action_pressed("ui_accept");
		return result;
	}
};

static Dictionary game_descriptor() {
	Dictionary amount;
	amount["type"] = "integer";
	Dictionary props;
	props["amount"] = amount;
	Dictionary schema;
	schema["type"] = "object";
	schema["properties"] = props;
	schema["required"] = Array{ "amount" };
	Dictionary descriptor;
	descriptor["name"] = "demo_score_add";
	descriptor["description"] = "Add to the game score.";
	descriptor["input_schema"] = schema;
	return descriptor;
}

static Dictionary game_event(int p_amount, double p_time = 0) {
	Dictionary args;
	args["amount"] = p_amount;
	Dictionary event;
	event["t"] = p_time;
	event["call"] = "demo_score_add";
	event["args"] = args;
	return event;
}

TEST_CASE("[RAH] Game registry validates descriptors with the editor schema rules") {
	RAHGameRegistry registry;
	GameHandler handler;
	const Callable callable = callable_mp(&handler, &GameHandler::invoke);
	const Dictionary good = game_descriptor();
	ERR_PRINT_OFF;
	for (const String &field : { "name", "description", "input_schema", "requires", "annotations", "long_running" }) {
		Dictionary bad = good.duplicate(true);
		bad[field] = 42;
		CHECK(registry.register_game_tool(bad, callable) == ERR_INVALID_PARAMETER);
	}
	Dictionary bad = good.duplicate(true);
	bad["typo"] = true;
	CHECK(registry.register_game_tool(bad, callable) == ERR_INVALID_PARAMETER);
	bad = good.duplicate(true);
	Dictionary schema = bad["input_schema"];
	schema["required"] = Array{ "missing" };
	CHECK(registry.register_game_tool(bad, callable) == ERR_INVALID_PARAMETER);
	bad = good.duplicate(true);
	bad["long_running"] = true;
	CHECK(registry.register_game_tool(bad, callable) == ERR_INVALID_PARAMETER);
	bad = good.duplicate(true);
	bad["requires"] = Array{ "unknown" };
	CHECK(registry.register_game_tool(bad, callable) == ERR_INVALID_PARAMETER);
	bad = good.duplicate(true);
	bad["addon_id"] = "other";
	CHECK(registry.register_game_tool(bad, callable) == ERR_INVALID_PARAMETER);
	CHECK(registry.register_game_tool(good, Callable()) == ERR_INVALID_PARAMETER);
	ERR_PRINT_ON;
	CHECK(registry.get_tool_names().is_empty());
	REQUIRE(registry.register_game_tool(good, callable) == OK);
	ERR_PRINT_OFF;
	CHECK(registry.register_game_tool(good, callable) == ERR_ALREADY_EXISTS);
	ERR_PRINT_ON;
	CHECK(registry.get_tool_names() == PackedStringArray{ "demo_score_add" });
	Dictionary args;
	args["amount"] = 3;
	CHECK(registry.validate_call("demo_score_add", args).is_empty());
	args["extra"] = 0;
	CHECK(RAHRegistry::is_error(registry.validate_call("demo_score_add", args)));
	args.erase("extra");
	args["amount"] = 1.5;
	CHECK(RAHRegistry::is_error(registry.validate_call("demo_score_add", args)));
	CHECK(RAHRegistry::is_error(registry.validate_call("demo_score_add", Dictionary())));
	CHECK(registry.call_tool("demo_score_add", args).has("error"));
	CHECK(handler.score == 0);
}

TEST_CASE("[RAH] Game registry derives add-on prefixes where the handler path identifies one") {
	RAHGameRegistry registry;
	GameHandler handler;
	Ref<GDScript> script;
	script.instantiate();
	script->set_path("res://addons/demo/handler.gd");
	handler.set_script(script);
	const Callable callable = callable_mp(&handler, &GameHandler::invoke);
	Dictionary descriptor = game_descriptor();
	ERR_PRINT_OFF;
	descriptor["name"] = "other_score_add";
	CHECK(registry.register_game_tool(descriptor, callable) == ERR_INVALID_PARAMETER);
	descriptor["name"] = "demo_score_add";
	descriptor["addon_id"] = "other";
	CHECK(registry.register_game_tool(descriptor, callable) == ERR_INVALID_PARAMETER);
	ERR_PRINT_ON;
	descriptor.erase("addon_id");
	CHECK(registry.register_game_tool(descriptor, callable) == OK);
}

TEST_CASE("[RAH] View samples round once to unique physics frames") {
	RAHGamePlan plan;
	Dictionary view;
	view["at"] = Array{ 0.25 };
	view["nodes"] = Array{ ".", "Rig/Box" };
	Dictionary args;
	args["duration"] = 1;
	args["view_3d"] = view;
	CHECK(RAHGamePlan::parse(args, plan, 30).is_empty());
	REQUIRE(plan.view_frames.size() == 1);
	CHECK(plan.view_frames[0] == 8);
	view["at"] = Array{ 0.25, 0.26 };
	RAHGamePlan duplicate;
	CHECK(RAHRegistry::is_error(RAHGamePlan::parse(args, duplicate, 30)));
}

TEST_CASE("[RAH] Clearance can scan alone and motion requires an explicit signed Z axis for facing") {
	Dictionary view{ { "at", Array{ 0 } }, { "clearance", true } };
	Dictionary motion{ { "at", Array{ 0, 1 } }, { "nodes", Array{ "." } }, { "forward_axis", "-z" } };
	Dictionary args{ { "duration", 1 }, { "view_3d", view }, { "motion_3d", motion } };
	RAHGamePlan plan;
	REQUIRE(RAHGamePlan::parse(args, plan).is_empty());
	CHECK(bool(plan.view_3d["clearance"]));
	CHECK(String(plan.motion_3d["forward_axis"]) == "-z");
	view["clearance"] = false;
	RAHGamePlan empty;
	CHECK(RAHRegistry::is_error(RAHGamePlan::parse(args, empty)));
	view["clearance"] = true;
	motion["forward_axis"] = "x";
	RAHGamePlan invalid;
	CHECK(RAHRegistry::is_error(RAHGamePlan::parse(args, invalid)));
}

TEST_CASE("[RAH] Physics inspection schedules and ray filters are independent of the camera") {
	RAHGamePlan plan;
	Dictionary ray;
	ray["from"] = Array{ 1, 2, 3 };
	ray["to"] = Array{ 1, 0, 3 };
	ray["collision_mask"] = int64_t(UINT32_MAX);
	Dictionary request;
	request["at"] = Array{ 0, 0.25, 1 };
	request["rays"] = Array{ ray };
	Dictionary args;
	args["duration"] = 1;
	args["physics_3d"] = request;
	args["view_3d"] = Dictionary{ { "at", Array{ 0.5 } }, { "nodes", Array{ "Box" } } };
	CHECK(RAHGamePlan::parse(args, plan, 30).is_empty());
	REQUIRE(plan.physics_frames.size() == 3);
	CHECK(plan.physics_frames[0] == 0);
	CHECK(plan.physics_frames[1] == 8);
	CHECK(plan.physics_frames[2] == 30);
	REQUIRE(plan.view_frames.size() == 1);
	CHECK(plan.view_frames[0] == 15);
	ray["collision_mask"] = int64_t(UINT32_MAX) + 1;
	CHECK(RAHRegistry::is_error(RAHGamePlan::parse(args, plan)));
	ray["collision_mask"] = 1;
	ray["to"] = ray["from"];
	CHECK(RAHRegistry::is_error(RAHGamePlan::parse(args, plan)));
	ray["to"] = Array{ 0, Math::NaN, 0 };
	CHECK(RAHRegistry::is_error(RAHGamePlan::parse(args, plan)));
}

TEST_CASE("[RAH] Motion intervals use sorted physics frames and a finite distance threshold") {
	RAHGamePlan plan;
	Dictionary request{ { "at", Array{ 0.25, 0, 1 } }, { "nodes", Array{ "." } }, { "stuck_distance", 0 } };
	Dictionary args{ { "duration", 1 }, { "fps", 60 }, { "motion_3d", request } };
	CHECK(RAHGamePlan::parse(args, plan, 30).is_empty());
	REQUIRE(plan.motion_frames.size() == 3);
	CHECK(plan.motion_frames[0] == 0);
	CHECK(plan.motion_frames[1] == 8);
	CHECK(plan.motion_frames[2] == 30);
	request["stuck_distance"] = Math::NaN;
	RAHGamePlan invalid;
	CHECK(RAHRegistry::is_error(RAHGamePlan::parse(args, invalid)));
}

TEST_CASE("[SceneTree][RAH] Motion accumulates each physics tick and breaks at a missing scene") {
	Node3D *actor = memnew(Node3D);
	SceneTree::get_singleton()->get_root()->add_child(actor);
	RAHMotion3D tracker;
	Dictionary request{ { "nodes", Array{ "." } }, { "stuck_distance", 0.5 } };
	auto sample = [&](int p_frame) {
		const Dictionary row = tracker.tick(actor, request, p_frame, 30, true);
		return Dictionary(Array(row["objects"])[0]);
	};
	CHECK(!sample(0).has("distance"));
	actor->set_position(Vector3(3, 4, 0));
	CHECK(tracker.tick(actor, request, 1, 30, false).is_empty());
	actor->set_position(Vector3());
	const Dictionary round_trip = sample(2);
	CHECK(double(round_trip["distance"]) == 10);
	CHECK(double(round_trip["displacement"]) == 0);
	CHECK(double(round_trip["speed"]) == 150);
	CHECK(!bool(round_trip["stuck"]));
	CHECK(tracker.tick(nullptr, request, 3, 30, true).is_empty());
	CHECK(!sample(4).has("distance"));
	CHECK(bool(sample(5)["stuck"]));
	memdelete(actor);
}

TEST_CASE("[RAH] Timeline call shapes stay strict and allow tool-specific nested arguments") {
	RAHGamePlan plan;
	Dictionary event = game_event(3, 0.1);
	Dictionary args;
	args["timeline"] = Array{ event };
	CHECK(RAHGamePlan::parse(args, plan).is_empty());
	CHECK(Dictionary(plan.timeline[0])["frame"] == Variant(6));
	for (const String &key : { "action", "key", "pressed", "strength", "position", "device", "typo" }) {
		Dictionary bad = event.duplicate(true);
		bad[key] = key == "action" || key == "key" ? Variant("ui_accept") : Variant(true);
		args["timeline"] = Array{ bad };
		CHECK(RAHRegistry::is_error(RAHGamePlan::parse(args, plan)));
	}
	for (const Variant &value : { Variant(), Variant(7), Variant(Array()) }) {
		Dictionary bad = event.duplicate(true);
		bad["args"] = value;
		args["timeline"] = Array{ bad };
		CHECK(RAHRegistry::is_error(RAHGamePlan::parse(args, plan)));
	}
	event.erase("args");
	args["timeline"] = Array{ event };
	CHECK(RAHRegistry::is_error(RAHGamePlan::parse(args, plan)));
	event = game_event(3);
	event.erase("call");
	event["action"] = "ui_accept";
	args["timeline"] = Array{ event };
	CHECK(RAHRegistry::is_error(RAHGamePlan::parse(args, plan)));
}

TEST_CASE("[RAH] Game timeline rows carry results and errors and keep running") {
	RAHGameRegistry registry;
	GameHandler handler;
	handler.registry = &registry;
	REQUIRE(registry.register_game_tool(game_descriptor(), callable_mp(&handler, &GameHandler::invoke)) == OK);
	RAHGame agent;
	RAHGameTestAccess::registry(&agent, &registry);
	const Dictionary first = RAHGameTestAccess::call(&agent, game_event(3), 0);
	CHECK(first["t"] == Variant(0.0));
	CHECK(first["frame"] == Variant(0));
	CHECK(first["tool"] == Variant("demo_score_add"));
	CHECK(Dictionary(first["result"])["score"] == Variant(3));
	CHECK_FALSE(first.has("error"));
	const Dictionary refused = RAHGameTestAccess::call(&agent, game_event(-1), 0);
	CHECK(Dictionary(refused["error"])["message"] == Variant("handler refused"));
	CHECK_FALSE(refused.has("result"));
	ERR_PRINT_OFF;
	const Dictionary logged = RAHGameTestAccess::call(&agent, game_event(-2), 0);
	const Dictionary warning = RAHGameTestAccess::call(&agent, game_event(-4), 0);
	ERR_PRINT_ON;
	const Dictionary failure = logged["error"];
	CHECK(String(failure["message"]).contains("null after logging an error"));
	CHECK(Array(failure["errors"]).size() == 1);
	CHECK_FALSE(Dictionary(warning["error"]).has("errors"));
	CHECK(Array(Dictionary(warning["error"])["warnings"]).size() == 1);
	CHECK(Dictionary(registry.call_tool("demo_score_add", Dictionary(game_event(-3)["args"]))["error"])["code"] == Variant("unsupported"));
	const Dictionary second = RAHGameTestAccess::call(&agent, game_event(5, 0.1), 6);
	CHECK(second["t"] == Variant(0.1));
	CHECK(second["frame"] == Variant(6));
	CHECK(Dictionary(second["result"])["score"] == Variant(8));
}

TEST_CASE("[SceneTree][RAH] Unknown game calls reject the complete timeline before frame zero") {
	SceneTree *tree = SceneTree::get_singleton();
	Node *scene = memnew(Node);
	tree->get_root()->add_child(scene);
	tree->set_current_scene(scene);
	RAHGameRegistry registry;
	GameHandler handler;
	RAHGame *agent = memnew(RAHGame);
	tree->get_root()->add_child(agent);
	RAHGameTestAccess::registry(agent, &registry);
	// Represents registration in an autoload's _ready, before configure arrives.
	REQUIRE(registry.register_game_tool(game_descriptor(), callable_mp(&handler, &GameHandler::invoke)) == OK);
	Dictionary unknown = game_event(5, 0.1);
	unknown["call"] = "missing_game_tool";
	Dictionary args;
	args["timeline"] = Array{ game_event(3), unknown };
	RAHGameTestAccess::configure(agent, args);
	CHECK(RAHGameTestAccess::message(agent) == "invalid");
	const Dictionary failure = RAHGameTestAccess::final(agent);
	CHECK(Dictionary(failure["details"])["code"] == Variant("bad_argument"));
	CHECK(String(failure["message"]).contains("missing_game_tool"));
	RAHGameTestAccess::before_frame(agent);
	CHECK(RAHGameTestAccess::frame(agent) == 0);
	CHECK(handler.score == 0);
}

TEST_CASE("[SceneTree][RAH] Game calls share physics scheduling and timeline order with inputs") {
	SceneTree *tree = SceneTree::get_singleton();
	Node *scene = memnew(Node);
	tree->get_root()->add_child(scene);
	tree->set_current_scene(scene);
	RAHGameRegistry registry;
	GameHandler handler;
	REQUIRE(registry.register_game_tool(game_descriptor(), callable_mp(&handler, &GameHandler::invoke)) == OK);
	RAHGame *agent = memnew(RAHGame);
	tree->get_root()->add_child(agent);
	RAHGameTestAccess::registry(agent, &registry);
	Dictionary press;
	press["t"] = 0;
	press["action"] = "ui_accept";
	Dictionary args;
	args["timeline"] = Array{ press, game_event(3), game_event(5, 0.1) };
	RAHGameTestAccess::configure(agent, args);
	CHECK_FALSE(RAHGameTestAccess::finished(agent));
	RAHGameTestAccess::before_frame(agent);
	CHECK(handler.score == 3);
	CHECK(handler.pressed);
	CHECK(Input::get_singleton()->is_action_pressed("ui_accept"));
	for (int i = 1; i < 6; i++) { RAHGameTestAccess::before_frame(agent); }
	CHECK(handler.score == 3);
	RAHGameTestAccess::before_frame(agent);
	CHECK(handler.score == 8);
	Input::get_singleton()->action_release("ui_accept");
}

TEST_CASE("[RAH] The explicit game main loop is publicly instantiable") {
	CHECK(ClassDB::is_class_exposed("RAHGameTree"));
	CHECK(ClassDB::can_instantiate("RAHGameTree"));
}

TEST_CASE("[RAH] Game errors do not require an editor registry") {
	CHECK(RAHRegistry::get_singleton() == nullptr);
	const Dictionary error = RAHReadSupport::error("bad_argument", "invalid probe");
	CHECK(RAHRegistry::is_error(error));
	CHECK(Dictionary(error["details"])["code"] == Variant("bad_argument"));
	CHECK(error["message"] == Variant("invalid probe"));
}

struct Continuation : Object {
	RAHRegistry *registry = nullptr;
	int steps = 0;
	Dictionary start(const Dictionary &p_args) {
		registry->defer_completion(callable_mp(this, &Continuation::step));
		return Dictionary();
	}
	Dictionary stop(const Dictionary &p_args) {
		Dictionary result;
		result["stopped"] = true;
		return result;
	}
	Dictionary step() {
		steps++;
		if (steps < 3) { registry->defer_completion(callable_mp(this, &Continuation::step)); }
		Dictionary result;
		result["steps"] = steps;
		return result;
	}
};

TEST_CASE("[RAH] Native continuations retain their call until the final frame") {
	RAHRegistry registry(RAHRegistry::TestOnly{});
	Continuation handler;
	handler.registry = &registry;
	Dictionary descriptor;
	descriptor["name"] = "game_run";
	descriptor["description"] = "continuation test";
	Dictionary schema;
	schema["type"] = "object";
	schema["properties"] = Dictionary();
	descriptor["input_schema"] = schema;
	Dictionary hints;
	hints["readOnlyHint"] = true;
	descriptor["annotations"] = hints;
	REQUIRE(registry.register_core_tool(descriptor, callable_mp(&handler, &Continuation::start)) == OK);
	descriptor["name"] = "game_stop";
	REQUIRE(registry.register_core_tool(descriptor, callable_mp(&handler, &Continuation::stop)) == OK);
	CHECK(bool(registry.call_tool("game_run", Dictionary())["deferred"]));
	CHECK(bool(registry.complete_deferred()["deferred"]));
	CHECK(bool(registry.call_tool("game_stop", Dictionary())["ok"]));
	CHECK(registry.has_deferred());
	CHECK(bool(registry.complete_deferred()["deferred"]));
	const Dictionary result = registry.complete_deferred();
	CHECK(bool(result["ok"]));
	CHECK_FALSE(bool(result.get("deferred", false)));
	CHECK(Dictionary(result["result"])["steps"] == Variant(3));
	CHECK_FALSE(registry.has_deferred());
}

struct ContextRead : Object {
	bool invalid = false;
	Dictionary read(const Dictionary &p_args, const Ref<RAHCallContext> &p_context) {
		Dictionary result;
		result["tool"] = invalid ? Variant(7) : Variant(p_context->get_tool_name());
		return result;
	}
};

TEST_CASE("[RAH] Allow-listed reads retain context arguments and output validation") {
	RAHRegistry registry(RAHRegistry::TestOnly{});
	Continuation handler;
	handler.registry = &registry;
	Dictionary descriptor;
	descriptor["name"] = "game_run";
	descriptor["description"] = "Pending run.";
	REQUIRE(registry.register_core_tool(descriptor, callable_mp(&handler, &Continuation::start)) == OK);
	ContextRead reader;
	descriptor["name"] = "host_info";
	Dictionary annotations;
	annotations["readOnlyHint"] = true;
	descriptor["annotations"] = annotations;
	Dictionary field;
	field["type"] = "string";
	Dictionary properties;
	properties["tool"] = field;
	Dictionary output;
	output["type"] = "object";
	output["properties"] = properties;
	output["required"] = Array{ "tool" };
	descriptor["output_schema"] = output;
	REQUIRE(registry.register_core_tool(descriptor, callable_mp(&reader, &ContextRead::read)) == OK);
	CHECK(bool(registry.call_tool("game_run", Dictionary())["deferred"]));
	const Dictionary reply = registry.call_tool("host_info", Dictionary());
	CHECK(bool(reply["ok"]));
	CHECK(Dictionary(reply["result"])["tool"] == Variant("host_info"));
	reader.invalid = true;
	CHECK_FALSE(bool(registry.call_tool("host_info", Dictionary())["ok"]));
	CHECK(registry.has_deferred());
	CHECK(bool(registry.complete_deferred()["deferred"]));
	CHECK(bool(registry.complete_deferred()["deferred"]));
	CHECK(bool(registry.complete_deferred()["ok"]));
}

TEST_CASE("[RAH] Audio plans validate time windows without requiring GPU mode") {
	RAHGamePlan plan;
	Dictionary args, audio, window, player;
	CHECK(RAHGamePlan::parse(args, plan).is_empty());
	CHECK_FALSE(plan.capture_audio);
	args["audio"] = audio;
	args["duration"] = 1;
	CHECK(RAHGamePlan::parse(args, plan).is_empty());
	CHECK(plan.capture_audio);
	CHECK_FALSE(RAHGamePlan::needs_gpu(args));
	window["from"] = 0;
	window["to"] = 1;
	window["expect"] = "sound";
	audio["checks"] = Array{ window };
	CHECK(RAHGamePlan::parse(args, plan).is_empty());
	CHECK(plan.audio_checks.size() == 1);
	for (double end : { -0.1, 0.0, 1.1, std::numeric_limits<double>::quiet_NaN() }) {
		window["to"] = end;
		CHECK(RAHRegistry::is_error(RAHGamePlan::parse(args, plan)));
	}
	window["to"] = 0.5;
	window["expect"] = "unknown";
	CHECK(RAHRegistry::is_error(RAHGamePlan::parse(args, plan)));
	window["expect"] = "silence";
	args.erase("audio");
	args["instances"] = Array{ "one", "two" };
	player["instance"] = "two";
	player["audio"] = audio;
	args["plans"] = Array{ player };
	CHECK(RAHGamePlan::parse(args, plan).is_empty());
	CHECK_FALSE(plan.capture_audio);
	Array windows;
	audio["checks"] = windows;
	CHECK(RAHRegistry::is_error(RAHGamePlan::parse(args, plan)));
	for (int i = 0; i < 16; i++) { windows.push_back(window); }
	CHECK(RAHGamePlan::parse(args, plan).is_empty());
	windows.push_back(window);
	CHECK(RAHRegistry::is_error(RAHGamePlan::parse(args, plan)));
}

TEST_CASE("[RAH] Player screenshot overrides select GPU mode and reserve enough draws") {
	RAHGamePlan plan;
	Dictionary args, member, shots, shared;
	args["instances"] = Array{ "host", "guest" };
	args["duration"] = 1.0;
	CHECK_FALSE(RAHGamePlan::needs_gpu(args));
	member["instance"] = "guest";
	shots["at"] = Array{ 1.0, 0.25, 0.5 };
	member["screenshots"] = shots;
	args["plans"] = Array{ member };
	CHECK(RAHGamePlan::needs_gpu(args));
	CHECK(RAHGamePlan::parse(args, plan).is_empty());
	CHECK(plan.screenshots.is_empty());
	CHECK(plan.render_frames == 65);
	CHECK(Array(shots["at"])[0] == Variant(1.0));
	shared["at"] = Array{ 0.75 };
	args["screenshots"] = shared;
	CHECK(RAHGamePlan::parse(args, plan).is_empty());
	CHECK(plan.screenshots.size() == 1);
	CHECK(plan.render_frames == 65);
	shots["at"] = Array{};
	CHECK(RAHGamePlan::parse(args, plan).is_empty());
	CHECK(plan.render_frames == 63);
	shots["at"] = Array{ 1.01 };
	Dictionary error = RAHGamePlan::parse(args, plan);
	CHECK(RAHRegistry::is_error(error));
	CHECK(String(error["message"]).contains("plans[0] (guest)"));
	Array times;
	for (int i = 0; i < 128; i++) { times.push_back(0.25); }
	shots["at"] = times;
	CHECK(RAHGamePlan::parse(args, plan).is_empty());
	CHECK(plan.render_frames == 190);
	times.push_back(0.5);
	CHECK(RAHRegistry::is_error(RAHGamePlan::parse(args, plan)));
	shots.erase("at");
	CHECK(RAHRegistry::is_error(RAHGamePlan::parse(args, plan)));
}

TEST_CASE("[RAH] Screenshot times are bounded and sorted") {
	RAHGamePlan plan;
	Dictionary args;
	args["duration"] = 1.0;
	Dictionary screenshots;
	screenshots["at"] = Array{ 1.0, 0.0, 0.5 };
	args["screenshots"] = screenshots;
	CHECK(RAHGamePlan::parse(args, plan).is_empty());
	CHECK(plan.screenshots.size() == 3);
	CHECK(plan.screenshots[0] == Variant(0.0));
	CHECK(plan.screenshots[2] == Variant(1.0));
	CHECK(plan.render_frames == 65); // Three captures have extra render-iteration allowance.
	for (const Array &times : { Array{ -0.1 }, Array{ 1.1 }, Array{ std::numeric_limits<double>::quiet_NaN() } }) {
		screenshots["at"] = times;
		args["screenshots"] = screenshots;
		CHECK(RAHRegistry::is_error(RAHGamePlan::parse(args, plan)));
	}
	screenshots.erase("at");
	args["screenshots"] = screenshots;
	CHECK(RAHRegistry::is_error(RAHGamePlan::parse(args, plan)));
}

TEST_CASE("[RAH] Game timing defaults and frame quantization are bounded") {
	RAHGamePlan plan;
	CHECK(RAHGamePlan::parse(Dictionary(), plan).is_empty());
	CHECK(plan.fps == 60);
	CHECK(plan.frames == 300);
	CHECK(plan.timeout == 35);
	Dictionary args;
	args["fps"] = 120;
	args["duration"] = 1.001;
	CHECK(RAHGamePlan::parse(args, plan).is_empty());
	CHECK(plan.frames == 61);
	CHECK(plan.render_frames == 124);
	for (const Variant &value : { Variant(0), Variant(-1), Variant(601), Variant(std::numeric_limits<double>::infinity()) }) {
		args["duration"] = value;
		CHECK(RAHRegistry::is_error(RAHGamePlan::parse(args, plan)));
	}
	args = Dictionary();
	for (const int fps : { 0, 1001 }) {
		args["fps"] = fps;
		CHECK(RAHRegistry::is_error(RAHGamePlan::parse(args, plan)));
	}
	args["fps"] = 59.5;
	CHECK(RAHRegistry::is_error(RAHGamePlan::parse(args, plan)));
	args = Dictionary();
	args["timeout"] = 0.01;
	CHECK(RAHGamePlan::parse(args, plan).is_empty());
	args["timeout"] = 901;
	CHECK(RAHRegistry::is_error(RAHGamePlan::parse(args, plan)));
}

TEST_CASE("[RAH] Game frame counts reject 32-bit overflow") {
	RAHGamePlan plan;
	Dictionary args;
	args["duration"] = 2;
	Dictionary error = RAHGamePlan::parse(args, plan, std::numeric_limits<int>::max());
	CHECK(RAHRegistry::is_error(error));
	CHECK(String(error["message"]).contains("duration/fps"));
	args["duration"] = 1;
	error = RAHGamePlan::parse(args, plan, std::numeric_limits<int>::max());
	CHECK(RAHRegistry::is_error(error));
	CHECK(String(error["message"]).contains("duration/fps"));
}

TEST_CASE("[RAH] Game fps accepts the full project physics rate range") {
	RAHGamePlan plan;
	for (const int fps : { 1, 240, 241, 500, 1000 }) {
		CHECK(RAHGamePlan::parse(Dictionary(), plan, fps).is_empty());
		CHECK(plan.fps == fps);
		CHECK(plan.physics_fps == fps);
		CHECK(plan.frames == 5 * fps);
		Dictionary args;
		args["fps"] = fps;
		CHECK(RAHGamePlan::parse(args, plan, 30).is_empty());
		CHECK(plan.fps == fps);
		CHECK(plan.physics_fps == 30);
		CHECK(plan.render_frames == 5 * fps + 2);
	}
	// Redot's 1..1000 setting hint is not an upper clamp on project defaults.
	CHECK(RAHGamePlan::parse(Dictionary(), plan, 1001).is_empty());
	CHECK(plan.fps == 1001);
	CHECK(plan.physics_fps == 1001);
}

struct FailedCleanup : Object {
	RAHGameTools tools;
	Dictionary run(const Dictionary &p_args) { return RAHGameToolsTestAccess::failed_cleanup(tools); }
};

TEST_CASE("[RAH] Cleanup warnings survive the error envelope for an invalid run") {
	RAHRegistry registry(RAHRegistry::TestOnly{});
	FailedCleanup handler;
	Dictionary descriptor;
	descriptor["name"] = "failed_cleanup";
	descriptor["description"] = "Invalid run with a cleanup warning.";
	REQUIRE(registry.register_core_tool(descriptor, callable_mp(&handler, &FailedCleanup::run)) == OK);
	const Dictionary reply = registry.call_tool("failed_cleanup", Dictionary());
	CHECK_FALSE(bool(reply["ok"]));
	const Dictionary details = reply["details"];
	CHECK(details["code"] == Variant("bad_argument"));
	const Array warnings = details["warnings"];
	REQUIRE(warnings.size() == 1);
	CHECK(Dictionary(warnings[0])["code"] == Variant("cleanup_failed"));
}

TEST_CASE("[RAH] Timeline endpoints reject rounded frames outside the run") {
	RAHGamePlan plan;
	Dictionary event;
	event["action"] = "move_right";
	Dictionary args;
	args["duration"] = 1;
	args["timeline"] = Array{ event };
	for (const double t : { 1.0, 0.999, 59.5 / 60.0 }) {
		event["t"] = t;
		const Dictionary error = RAHGamePlan::parse(args, plan);
		CHECK(RAHRegistry::is_error(error));
		CHECK(String(error["message"]).contains("timeline[0].t"));
	}
	event["t"] = 59.0 / 60.0;
	CHECK(RAHGamePlan::parse(args, plan).is_empty());
	CHECK(Dictionary(plan.timeline[0])["frame"] == Variant(59));
	args["duration"] = 1.001;
	event["t"] = 1.001;
	CHECK(RAHGamePlan::parse(args, plan).is_empty());
	CHECK(Dictionary(plan.timeline[0])["frame"] == Variant(60));
}

TEST_CASE("[RAH] Timeline time errors carry the offending times, accepted range and a correction") {
	RAHGamePlan plan;
	Array timeline;
	for (const double t : { 0.0, 0.5, 0.5, 1.0 }) {
		Dictionary event;
		event["t"] = t;
		event["action"] = "move_right";
		timeline.push_back(event);
	}
	Dictionary args;
	args["duration"] = 2;
	args["timeline"] = timeline;
	REQUIRE(RAHGamePlan::parse(args, plan).is_empty());
	// Equal times keep their list order.
	CHECK(Dictionary(plan.timeline[1])["frame"] == Variant(30));
	CHECK(Dictionary(plan.timeline[2])["frame"] == Variant(30));

	// Two misplaced events are reported together. The caller's list stays as it was.
	Array unordered = timeline.duplicate(true);
	for (const double t : { 0.5, 1.5, 1.25 }) {
		Dictionary event;
		event["t"] = t;
		event["action"] = "move_left";
		unordered.push_back(event);
	}
	args["timeline"] = unordered;
	Dictionary error = RAHGamePlan::parse(args, plan);
	REQUIRE(RAHRegistry::is_error(error));
	CHECK(String(error["message"]) == "invalid timeline[4].t (ordered, within duration)");
	Dictionary details = error["details"];
	CHECK(details["code"] == Variant("bad_argument"));
	CHECK(details["reason"] == Variant("unordered"));
	CHECK(details["argument"] == Variant("timeline[4].t"));
	CHECK(details["index"] == Variant(4));
	CHECK(double(details["t"]) == 0.5);
	CHECK(double(details["previous_t"]) == 1.0);
	CHECK(double(details["min"]) == 1.0);
	CHECK(double(details["max"]) == doctest::Approx(119.5 / 60));
	CHECK(bool(details["max_exclusive"]));
	CHECK(double(details["duration"]) == 2.0);
	CHECK(details["move_before"] == Variant(3)); // After the events at the same time.
	CHECK(details["unordered_count"] == Variant(2));
	CHECK(details["unordered_indices"] == Variant(Array{ 4, 6 }));
	CHECK(String(details["guidance"]).contains("Move timeline[4] before timeline[3]"));
	CHECK(double(Dictionary(unordered[4])["t"]) == 0.5);

	// Following the correction for both events gives a valid plan.
	Variant moved = unordered[4];
	unordered.remove_at(4);
	unordered.insert(3, moved);
	details = Dictionary(RAHGamePlan::parse(args, plan))["details"];
	CHECK(details["index"] == Variant(6));
	CHECK(details["move_before"] == Variant(5));
	CHECK(details["unordered_count"] == Variant(1));
	moved = unordered[6];
	unordered.remove_at(6);
	unordered.insert(5, moved);
	CHECK(RAHGamePlan::parse(args, plan).is_empty());
}

TEST_CASE("[RAH] Timeline bounds errors distinguish the duration from the last frame") {
	RAHGamePlan plan;
	Dictionary event;
	event["action"] = "move_right";
	Dictionary args;
	args["duration"] = 1;
	args["timeline"] = Array{ event };
	for (const double t : { -0.25, 1.5 }) {
		event["t"] = t;
		const Dictionary error = RAHGamePlan::parse(args, plan);
		REQUIRE(RAHRegistry::is_error(error));
		CHECK(String(error["message"]) == "invalid timeline[0].t (ordered, within duration)");
		const Dictionary details = error["details"];
		CHECK(details["reason"] == Variant("outside_duration"));
		CHECK(double(details["t"]) == t);
		CHECK_FALSE(details.has("previous_t"));
		CHECK_FALSE(details.has("move_before"));
		CHECK(double(details["min"]) == 0.0);
		CHECK(double(details["max"]) == doctest::Approx(59.5 / 60));
		CHECK(String(details["guidance"]).contains("increase duration") == (t > 0));
	}
	event["t"] = 1.0;
	Dictionary error = RAHGamePlan::parse(args, plan);
	REQUIRE(RAHRegistry::is_error(error));
	CHECK(String(error["message"]) == "invalid timeline[0].t (frame outside run)");
	Dictionary details = error["details"];
	CHECK(details["reason"] == Variant("outside_frames"));
	CHECK(details["frame"] == Variant(60));
	CHECK(details["frames"] == Variant(60));
	// The suggested duration is sufficient.
	args["duration"] = 61.0 / 60;
	CHECK(RAHGamePlan::parse(args, plan).is_empty());
	// A partial last frame can make the whole duration available.
	args["duration"] = 1.001;
	event["t"] = 1.01;
	details = Dictionary(RAHGamePlan::parse(args, plan))["details"];
	CHECK(double(details["max"]) == 1.001);
	CHECK_FALSE(bool(details["max_exclusive"]));
	event["t"] = 1.001;
	CHECK(RAHGamePlan::parse(args, plan).is_empty());
	// Non-finite values stay readable in JSON.
	event["t"] = std::numeric_limits<double>::infinity();
	details = Dictionary(RAHGamePlan::parse(args, plan))["details"];
	CHECK(details["reason"] == Variant("outside_duration"));
	CHECK(details["t"] == Variant("inf"));
}

TEST_CASE("[RAH] Player plan errors identify the member and the schedule to edit") {
	RAHGamePlan plan;
	Dictionary args, member, late, early;
	late["t"] = 0.4;
	late["action"] = "move_right";
	early["t"] = 0.2;
	early["action"] = "move_left";
	args["duration"] = 1;
	args["instances"] = Array{ "alice", "bob" };
	member["instance"] = "bob";
	member["timeline"] = Array{ late, early };
	args["plans"] = Array{ member };
	Dictionary error = RAHGamePlan::parse(args, plan);
	REQUIRE(RAHRegistry::is_error(error));
	CHECK(String(error["message"]) == "plans[0] (bob): invalid timeline[1].t (ordered, within duration)");
	Dictionary details = error["details"];
	CHECK(details["code"] == Variant("bad_argument"));
	CHECK(details["argument"] == Variant("plans[0].timeline[1].t"));
	CHECK(details["plan_index"] == Variant(0));
	CHECK(details["instance"] == Variant("bob"));
	CHECK_FALSE(bool(details["inherited"]));
	// A shorter member can fail on an event from the shared timeline.
	member.erase("timeline");
	member["duration"] = 0.3;
	args["timeline"] = Array{ early, late };
	details = Dictionary(RAHGamePlan::parse(args, plan))["details"];
	CHECK(details["reason"] == Variant("outside_duration"));
	CHECK(details["argument"] == Variant("timeline[1].t"));
	CHECK(bool(details["inherited"]));
	CHECK(double(details["duration"]) == 0.3);
	CHECK(String(details["guidance"]).contains("give plans[0] its own timeline"));
}

TEST_CASE("[RAH] Probe schedule errors carry the offending value and range") {
	RAHGamePlan plan;
	Dictionary args, first, probe;
	first["path"] = "GameState.result";
	probe["path"] = "GameState.frames";
	args["duration"] = 1;
	args["probes"] = Array{ first, probe };
	probe["at"] = Array{ 1, 0.5 }; // Probe times can be in any order.
	CHECK(RAHGamePlan::parse(args, plan).is_empty());
	probe["at"] = Array{ 0.5, 1.5 };
	Dictionary error = RAHGamePlan::parse(args, plan);
	REQUIRE(RAHRegistry::is_error(error));
	CHECK(String(error["message"]) == "invalid probe at: GameState.frames");
	Dictionary details = error["details"];
	CHECK(details["code"] == Variant("bad_argument"));
	CHECK(details["reason"] == Variant("outside_duration"));
	CHECK(details["argument"] == Variant("probes[1].at[1]"));
	CHECK(details["index"] == Variant(1));
	CHECK(details["at_index"] == Variant(1));
	CHECK(double(details["value"]) == 1.5);
	CHECK(double(details["max"]) == 1.0);
	probe["every"] = 0.25;
	details = Dictionary(RAHGamePlan::parse(args, plan))["details"];
	CHECK(details["reason"] == Variant("every_and_at"));
	probe.erase("at");
	for (const int fps : { 30, 60, 144 }) {
		probe["every"] = 0.001;
		details = Dictionary(RAHGamePlan::parse(args, plan, fps))["details"];
		CHECK(details["reason"] == Variant("outside_range"));
		CHECK(double(details["value"]) == 0.001);
		// The reported minimum is accepted as one tick.
		probe["every"] = details["min"];
		REQUIRE(RAHGamePlan::parse(args, plan, fps).is_empty());
		CHECK(Dictionary(plan.probes[1])["interval"] == Variant(1));
	}
	probe["path"] = first["path"];
	details = Dictionary(RAHGamePlan::parse(args, plan))["details"];
	CHECK(details["reason"] == Variant("duplicate_path"));
	CHECK(details["argument"] == Variant("probes[1].path"));
	CHECK(details["first_index"] == Variant(0));
}

TEST_CASE("[RAH] Physics scheduling is independent of fixed render fps") {
	RAHGamePlan plan;
	Dictionary args;
	args["duration"] = 1;
	Dictionary event;
	event["t"] = 0.5;
	event["action"] = "move_right";
	args["timeline"] = Array{ event };
	Dictionary probe;
	probe["path"] = "GameState.frames";
	probe["every"] = 0.1;
	args["probes"] = Array{ probe };
	CHECK(RAHGamePlan::parse(args, plan, 30).is_empty());
	CHECK(plan.fps == 30);
	for (const int fps : { 1, 30, 120, 240 }) {
		args["fps"] = fps;
		CHECK(RAHGamePlan::parse(args, plan, 30).is_empty());
		CHECK(plan.physics_fps == 30);
		CHECK(plan.frames == 30);
		CHECK(plan.render_frames == fps + 2);
		CHECK(Dictionary(plan.timeline[0])["frame"] == Variant(15));
		CHECK(Dictionary(plan.probes[0])["interval"] == Variant(3));
	}
}

TEST_CASE("[SceneTree][RAH] Configuring a game preserves the engine physics rate") {
	SceneTree *tree = SceneTree::get_singleton();
	Node *scene = memnew(Node);
	tree->get_root()->add_child(scene);
	tree->set_current_scene(scene);
	RAHGame *agent = memnew(RAHGame);
	tree->get_root()->add_child(agent);
	const int original = Engine::get_singleton()->get_physics_ticks_per_second();
	Engine::get_singleton()->set_physics_ticks_per_second(30);
	Dictionary args;
	args["fps"] = 120;
	RAHGameTestAccess::configure(agent, args);
	CHECK(Engine::get_singleton()->get_physics_ticks_per_second() == 30);
	CHECK(RAHGameTestAccess::physics_fps(agent) == 30);
	Engine::get_singleton()->set_physics_ticks_per_second(original);
}

TEST_CASE("[SceneTree][RAH] Game quit on the duration frame wins over agent finish") {
	SceneTree::get_singleton()->finalize();
	memdelete(SceneTree::get_singleton());
	RAHGameTree *tree = memnew(RAHGameTree);
	tree->initialize();
	RAHGame *agent = memnew(RAHGame);
	RAHGameTestAccess::attach(tree, agent);
	const int original = OS::get_singleton()->get_exit_code();
	// Request exit from the base loop on the same step that reaches duration.
	tree->connect("physics_frame", callable_mp(static_cast<SceneTree *>(tree), &SceneTree::quit).bind(7));
	CHECK(tree->physics_process(1.0 / 60.0));
	CHECK_FALSE(RAHGameTestAccess::finished(agent));
	CHECK(OS::get_singleton()->get_exit_code() == 7);
	OS::get_singleton()->set_exit_code(original);
}

TEST_CASE("[SceneTree][RAH] Stop retains the agent final outcome even before editor receipt") {
	RAHGame *agent = memnew(RAHGame);
	SceneTree::get_singleton()->get_root()->add_child(agent);
	SUBCASE("Unconfigured agent stops with a successful exit") {
		const int original = OS::get_singleton()->get_exit_code();
		OS::get_singleton()->set_exit_code(0);
		CHECK(RAHGameTestAccess::stop(agent) == OK);
		CHECK(RAHGameTestAccess::final(agent)["ended_by"] == Variant("stopped"));
		RAHGameTree *tree = memnew(RAHGameTree);
		RAHGameTestAccess::startup_check(tree, agent);
		CHECK(OS::get_singleton()->get_exit_code() == 0);
		memdelete(tree);
		OS::get_singleton()->set_exit_code(original);
	}
	SUBCASE("Live agent stops") {
		CHECK(RAHGameTestAccess::stop(agent) == OK);
		CHECK(RAHGameTestAccess::final(agent)["ended_by"] == Variant("stopped"));
	}
	SUBCASE("Duration finished but not acknowledged") {
		RAHGameTestAccess::finish(agent, "duration");
		const Dictionary expected = RAHGameTestAccess::final(agent).duplicate(true);
		CHECK(RAHGameTestAccess::stop(agent) == OK);
		CHECK(RAHGameTestAccess::message(agent) == "finished");
		CHECK(RAHGameTestAccess::final(agent) == expected);
	}
	SUBCASE("Game exit is already finalizing") {
		RAHGameTestAccess::exiting(agent);
		CHECK(RAHGameTestAccess::stop(agent) == OK);
		CHECK(RAHGameTestAccess::message(agent) == "exiting");
		CHECK(RAHGameTestAccess::final(agent)["exit_code"] == Variant(7));
		CHECK_FALSE(RAHGameTestAccess::final(agent).has("ended_by"));
	}
	CHECK(RAHGameTestAccess::finished(agent));
}

#ifdef WINDOWS_ENABLED
struct ProcessFixture {
	PROCESS_INFORMATION process = {};
	RAHGameTools tools;
	bool start(const wchar_t *p_command, bool p_supervise = true) {
		STARTUPINFOW startup = {};
		startup.cb = sizeof(startup);
		wchar_t command[256];
		wcscpy_s(command, p_command);
		if (!CreateProcessW(nullptr, command, nullptr, nullptr, FALSE, CREATE_SUSPENDED | CREATE_NO_WINDOW, nullptr, nullptr, &startup, &process)) { return false; }
		if (p_supervise && !RAHGameToolsTestAccess::supervise(tools, process.dwProcessId)) { return false; }
		return ResumeThread(process.hThread) != DWORD(-1);
	}
	~ProcessFixture() {
		if (process.hProcess) {
			TerminateProcess(process.hProcess, 0);
			WaitForSingleObject(process.hProcess, 5000);
			CloseHandle(process.hProcess);
			CloseHandle(process.hThread);
		}
	}
};

TEST_CASE("[RAH] Windows stop preserves naturally exited and final received runs") {
	SUBCASE("Exited before stop") {
		ProcessFixture child;
		REQUIRE(child.start(L"cmd.exe /d /c exit 7"));
		REQUIRE(WaitForSingleObject(child.process.hProcess, 5000) == WAIT_OBJECT_0);
		CHECK_FALSE(bool(RAHGameToolsTestAccess::stop(child.tools)["stopped"]));
		CHECK(RAHGameToolsTestAccess::reason(child.tools) == "duration");
		DWORD code = 0;
		CHECK(GetExitCodeProcess(child.process.hProcess, &code));
		CHECK(code == 7);
	}
	SUBCASE("Final message before process exits") {
		ProcessFixture child;
		REQUIRE(child.start(L"cmd.exe /d /c ping -n 2 127.0.0.1 >nul"));
		RAHGameToolsTestAccess::final(child.tools);
		CHECK_FALSE(bool(RAHGameToolsTestAccess::stop(child.tools)["stopped"]));
		CHECK_FALSE(RAHGameToolsTestAccess::running(child.tools));
		CHECK(RAHGameToolsTestAccess::reason(child.tools) == "duration");
	}
}

TEST_CASE("[RAH] Windows stop and timeout wait for the whole game job") {
	for (const bool timeout : { false, true }) {
		ProcessFixture child;
		REQUIRE(child.start(L"cmd.exe /d /c ping -n 60 127.0.0.1 >nul"));
		JOBOBJECT_BASIC_ACCOUNTING_INFORMATION info = {};
		const uint64_t deadline = OS::get_singleton()->get_ticks_msec() + 5000;
		do {
			REQUIRE(QueryInformationJobObject(RAHGameToolsTestAccess::job(child.tools), JobObjectBasicAccountingInformation, &info, sizeof(info), nullptr));
			if (info.ActiveProcesses >= 2) { break; }
			OS::get_singleton()->delay_usec(1000);
		} while (OS::get_singleton()->get_ticks_msec() < deadline);
		REQUIRE(info.ActiveProcesses >= 2);
		if (timeout) { CHECK(RAHGameToolsTestAccess::timeout(child.tools)); }
		else {
			const uint64_t started = OS::get_singleton()->get_ticks_msec();
			CHECK(bool(RAHGameToolsTestAccess::stop(child.tools)["stopped"]));
			// This child has no game agent: force is allowed only after the grace period.
			CHECK(OS::get_singleton()->get_ticks_msec() - started >= 2000);
		}
		CHECK_FALSE(RAHGameToolsTestAccess::running(child.tools));
		CHECK(WaitForSingleObject(child.process.hProcess, 0) == WAIT_OBJECT_0);
		CHECK(RAHGameToolsTestAccess::reason(child.tools) == (timeout ? "timeout" : "stopped"));
		CHECK_FALSE(bool(RAHGameToolsTestAccess::stop(child.tools)["stopped"]));
	}
}

TEST_CASE("[RAH] Windows exit before job assignment preserves the process exit code") {
	for (const int code : { 7, 259 }) {
		ProcessFixture child;
		REQUIRE(child.start(code == 7 ? L"cmd.exe /d /c exit 7" : L"cmd.exe /d /c exit 259", false));
		REQUIRE(WaitForSingleObject(child.process.hProcess, 5000) == WAIT_OBJECT_0);
		CHECK(RAHGameToolsTestAccess::supervise(child.tools, child.process.dwProcessId));
		CHECK(RAHGameToolsTestAccess::exit_code(child.tools) == code);
		CHECK(RAHGameToolsTestAccess::job(child.tools) == nullptr);
		CHECK(RAHGameToolsTestAccess::warnings(child.tools).is_empty());
		CHECK_FALSE(bool(RAHGameToolsTestAccess::stop(child.tools)["stopped"]));
		CHECK(RAHGameToolsTestAccess::exit_code(child.tools) == code);
	}
}

TEST_CASE("[RAH] Windows missing process handle never terminates by pid") {
	ProcessFixture child;
	REQUIRE(child.start(L"cmd.exe /d /c ping -n 60 127.0.0.1 >nul", false));
	CHECK_FALSE(RAHGameToolsTestAccess::assign(child.tools, child.process.dwProcessId, nullptr));
	const Array warnings = RAHGameToolsTestAccess::warnings(child.tools);
	REQUIRE(warnings.size() == 1);
	CHECK(Dictionary(warnings[0])["code"] == Variant("containment_unverified"));
	RAHGameToolsTestAccess::find_descendants(child.tools);
	CHECK(RAHGameToolsTestAccess::descendant_count(child.tools) == 0);
	RAHGameToolsTestAccess::terminate(child.tools);
	CHECK(WaitForSingleObject(child.process.hProcess, 0) == WAIT_TIMEOUT);
	TerminateProcess(child.process.hProcess, 0);
	WaitForSingleObject(child.process.hProcess, 5000);
}

TEST_CASE("[RAH] Windows failed job assignment warns and cleans descendants by parent id") {
	ProcessFixture child;
	REQUIRE(child.start(L"cmd.exe /d /c ping -n 60 127.0.0.1 >nul", false));
	// Missing SET_QUOTA makes assignment fail without changing process launch behavior.
	HANDLE handle = OpenProcess(SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION | PROCESS_TERMINATE, FALSE, child.process.dwProcessId);
	REQUIRE(handle != nullptr);
	CHECK_FALSE(RAHGameToolsTestAccess::assign(child.tools, child.process.dwProcessId, handle));
	CHECK(RAHGameToolsTestAccess::job(child.tools) == nullptr);
	const Array warnings = RAHGameToolsTestAccess::warnings(child.tools);
	REQUIRE(warnings.size() == 1);
	CHECK(Dictionary(warnings[0])["code"] == Variant("containment"));
	const uint64_t deadline = OS::get_singleton()->get_ticks_msec() + 5000;
	do {
		RAHGameToolsTestAccess::find_descendants(child.tools);
		if (RAHGameToolsTestAccess::descendant_count(child.tools)) { break; }
		OS::get_singleton()->delay_usec(1000);
	} while (OS::get_singleton()->get_ticks_msec() < deadline);
	REQUIRE(RAHGameToolsTestAccess::descendant_count(child.tools) >= 1);
	CHECK(RAHGameToolsTestAccess::timeout(child.tools));
	CHECK_FALSE(RAHGameToolsTestAccess::running(child.tools));
	CHECK(WaitForSingleObject(child.process.hProcess, 0) == WAIT_OBJECT_0);
}

TEST_CASE("[RAH] Windows cleanup deadline releases failed job queries with one warning") {
	RAHGameTools tools;
	// A valid non-job handle makes QueryInformationJobObject fail deterministically.
	HANDLE event = CreateEventW(nullptr, TRUE, FALSE, nullptr);
	REQUIRE(event != nullptr);
	RAHGameToolsTestAccess::failed_job_query(tools, event);
	const uint64_t started = OS::get_singleton()->get_ticks_msec();
	CHECK_FALSE(RAHGameToolsTestAccess::cleanup(tools));
	CHECK(RAHGameToolsTestAccess::deadline(tools) >= started + 10000);
	CHECK(RAHGameToolsTestAccess::deadline(tools) <= OS::get_singleton()->get_ticks_msec() + 10000);
	CHECK(RAHGameToolsTestAccess::warnings(tools).is_empty());
	RAHGameToolsTestAccess::expire_cleanup(tools);
	CHECK(RAHGameToolsTestAccess::cleanup(tools));
	CHECK_FALSE(RAHGameToolsTestAccess::wait(tools));
	CHECK(RAHGameToolsTestAccess::deadline(tools) == 1);
	const Array warnings = RAHGameToolsTestAccess::warnings(tools);
	REQUIRE(warnings.size() == 1);
	CHECK(Dictionary(warnings[0])["code"] == Variant("cleanup_failed"));
}
#endif

TEST_CASE("[RAH] Timeline validation rejects ambiguous inputs before simulation") {
	RAHGamePlan plan;
	Dictionary args;
	Dictionary event;
	event["t"] = 0;
	event["action"] = "move_right";
	args["timeline"] = Array{ event };
	CHECK(RAHGamePlan::parse(args, plan).is_empty());
	CHECK_FALSE(event.has("frame"));
	CHECK(Dictionary(plan.timeline[0])["frame"] == Variant(0));
	event["key"] = "A";
	CHECK(RAHRegistry::is_error(RAHGamePlan::parse(args, plan)));
	event.erase("key");
	event["strength"] = 1.1;
	CHECK(RAHRegistry::is_error(RAHGamePlan::parse(args, plan)));
	event.erase("strength");
	event["presssed"] = true;
	CHECK(RAHRegistry::is_error(RAHGamePlan::parse(args, plan)));
	event.erase("presssed");
	event["t"] = 0.25;
	CHECK(RAHGamePlan::parse(args, plan).is_empty());
	CHECK(Dictionary(plan.timeline[0])["frame"] == Variant(15));
	Dictionary earlier = event.duplicate();
	earlier["t"] = 0;
	args["timeline"] = Array{ event, earlier };
	CHECK(RAHRegistry::is_error(RAHGamePlan::parse(args, plan)));
	event.erase("action");
	event["key"] = "NotAKey";
	args["timeline"] = Array{ event };
	CHECK(RAHRegistry::is_error(RAHGamePlan::parse(args, plan)));
}

TEST_CASE("[RAH] Mouse and joypad inputs validate their device and position") {
	RAHGamePlan plan;
	Dictionary event;
	event["t"] = 0;
	event["mouse_button"] = 1;
	event["position"] = Array{ 10, 20 };
	Dictionary args;
	args["timeline"] = Array{ event };
	CHECK(RAHGamePlan::parse(args, plan).is_empty());
	event["position"] = Array{ 10 };
	CHECK(RAHRegistry::is_error(RAHGamePlan::parse(args, plan)));
	event.erase("mouse_button");
	event.erase("position");
	event["joy_button"] = 0;
	event["device"] = 2;
	CHECK(RAHGamePlan::parse(args, plan).is_empty());
	event["device"] = -1;
	CHECK(RAHRegistry::is_error(RAHGamePlan::parse(args, plan)));
}

TEST_CASE("[RAH] Mouse coordinate spaces are opt-in and validated in shared and player timelines") {
	RAHGamePlan plan;
	Dictionary event;
	event["t"] = 0;
	event["mouse_button"] = 1;
	event["position"] = Array{ -10, 20 };
	Dictionary args;
	args["timeline"] = Array{ event };
	for (const String &space : { "window", "viewport" }) {
		event["position_space"] = space;
		CHECK(RAHGamePlan::parse(args, plan).is_empty());
	}
	event["position_space"] = "world";
	CHECK(RAHRegistry::is_error(RAHGamePlan::parse(args, plan)));
	event["position_space"] = "normalized";
	for (const Array &point : { Array{ -0.01, 0 }, Array{ 0.5, 1.01 } }) {
		event["position"] = point;
		CHECK(RAHRegistry::is_error(RAHGamePlan::parse(args, plan)));
	}
	event["position"] = Array{ 0, 1 };
	CHECK(RAHGamePlan::parse(args, plan).is_empty());
	Dictionary member;
	member["instance"] = "guest";
	member["timeline"] = args["timeline"];
	args.erase("timeline");
	args["instances"] = Array{ "host", "guest" };
	args["plans"] = Array{ member };
	CHECK(RAHGamePlan::parse(args, plan).is_empty());
	event.erase("mouse_button");
	event.erase("position");
	event["key"] = "Enter";
	CHECK(RAHRegistry::is_error(RAHGamePlan::parse(args, plan)));
}

TEST_CASE("[RAH] Motion and scroll require a position and reject conflicting fields") {
	RAHGamePlan plan;
	Dictionary event;
	event["t"] = 0;
	event["mouse_motion"] = true;
	Dictionary args;
	args["timeline"] = Array{ event };
	CHECK(RAHRegistry::is_error(RAHGamePlan::parse(args, plan)));
	event["position"] = Array{ 0.25, 0.75 };
	event["position_space"] = "normalized";
	CHECK(RAHGamePlan::parse(args, plan).is_empty());
	event["mouse_motion"] = false;
	CHECK(RAHRegistry::is_error(RAHGamePlan::parse(args, plan)));
	event["mouse_motion"] = true;
	event["pressed"] = false;
	CHECK(RAHRegistry::is_error(RAHGamePlan::parse(args, plan)));
	event.erase("pressed");
	event["factor"] = 0.5;
	CHECK(RAHRegistry::is_error(RAHGamePlan::parse(args, plan)));
	event["scroll"] = "down";
	CHECK(RAHRegistry::is_error(RAHGamePlan::parse(args, plan)));
	event.erase("mouse_motion");
	for (const String &direction : { "up", "down", "left", "right" }) {
		event["scroll"] = direction;
		CHECK(RAHGamePlan::parse(args, plan).is_empty());
	}
	event["factor"] = 0;
	CHECK(RAHRegistry::is_error(RAHGamePlan::parse(args, plan)));
	event.erase("factor");
	event["scroll"] = "forward";
	CHECK(RAHRegistry::is_error(RAHGamePlan::parse(args, plan)));
}

TEST_CASE("[RAH] Touch contacts are validated independently for each player") {
	RAHGamePlan plan;
	Dictionary down;
	down["t"] = 0;
	down["position"] = Array{ 30, 40 };
	down["touch"] = 0;
	Dictionary other = down.duplicate();
	other["touch"] = 1;
	Dictionary up = down.duplicate();
	up["pressed"] = false;
	Dictionary drag = down.duplicate();
	drag.erase("touch");
	drag["touch_drag"] = 0;
	Dictionary args;
	args["timeline"] = Array{ down, other, drag, up, down };
	CHECK(RAHGamePlan::parse(args, plan).is_empty());
	for (const Array &bad : { Array{ up }, Array{ down, down }, Array{ other, drag }, Array{ down, up, drag } }) {
		args["timeline"] = bad;
		CHECK(RAHRegistry::is_error(RAHGamePlan::parse(args, plan)));
	}
	args["timeline"] = Array{ down };
	down["touch"] = 32;
	CHECK(RAHRegistry::is_error(RAHGamePlan::parse(args, plan)));
	down["touch"] = 0;
	Dictionary member;
	member["instance"] = "guest";
	member["timeline"] = Array{ drag };
	args["instances"] = Array{ "host", "guest" };
	args["plans"] = Array{ member };
	CHECK(RAHRegistry::is_error(RAHGamePlan::parse(args, plan)));
	member["timeline"] = Array{ down, drag, up };
	CHECK(RAHGamePlan::parse(args, plan).is_empty());
}

TEST_CASE("[RAH] Interactive starts are bounded and distinct from ordinary runs and control requests") {
	Dictionary args;
	RAHGamePlan plan;
	args["interactive"] = "start";
	REQUIRE(RAHGamePlan::parse(args, plan, 30).is_empty());
	CHECK(plan.interactive);
	CHECK(plan.frames == 1800);
	CHECK(plan.timeout == 300);
	args["instances"] = Array{ "one", "two" };
	CHECK(RAHRegistry::is_error(RAHGamePlan::parse(args, plan)));
	args.erase("instances");
	args["timeline"] = Array();
	CHECK(RAHRegistry::is_error(RAHGamePlan::parse(args, plan)));
	args.erase("timeline");
	args["interactive"] = "resume";
	CHECK(RAHRegistry::is_error(RAHGamePlan::parse(args, plan)));
	args.erase("interactive");
	for (const String &field : { "frames", "capture", "run_id", "paths" }) {
		if (field == "frames") { args[field] = 1; }
		if (field == "capture") { args[field] = true; }
		if (field == "run_id") { args[field] = "old"; }
		if (field == "paths") { args[field] = Array(); }
		CHECK(RAHRegistry::is_error(RAHGamePlan::parse(args, plan)));
		args.erase(field);
	}
}

TEST_CASE("[RAH] Interactive steps validate atomically and carry held touches between segments") {
	RAHGame agent;
	Dictionary down;
	down["t"] = 0;
	down["touch"] = 0;
	down["position"] = Array{ 10, 20 };
	Dictionary drag = down.duplicate();
	drag.erase("touch");
	drag["touch_drag"] = 0;
	Dictionary step;
	step["frames"] = 6;
	step["timeline"] = Array{ down, down };
	CHECK(RAHRegistry::is_error(RAHGameTestAccess::step(&agent, 12, step)));
	step["timeline"] = Array{ drag };
	CHECK(RAHRegistry::is_error(RAHGameTestAccess::step(&agent, 12, step)));
	step["timeline"] = Array{ down };
	REQUIRE(RAHGameTestAccess::step(&agent, 12, step).is_empty());
	CHECK(int(Dictionary(RAHGameTestAccess::events(&agent)[0])["frame"]) == 12);
	drag["t"] = 0.1;
	step["timeline"] = Array{ drag };
	const Dictionary refused = RAHGameTestAccess::step(&agent, 18, step);
	CHECK(RAHRegistry::is_error(refused));
	const String guidance = Dictionary(refused["details"])["guidance"];
	CHECK(guidance.contains("increase frames to at least 7"));
	CHECK(guidance.contains("start of this step"));
	drag["t"] = 0.05;
	REQUIRE(RAHGameTestAccess::step(&agent, 18, step).is_empty());
	CHECK(int(Dictionary(RAHGameTestAccess::events(&agent)[0])["frame"]) == 21);
	CHECK(!drag.has("frame"));
	CHECK(RAHRegistry::is_error(RAHGameTestAccess::step(&agent, 299, step)));
}

TEST_CASE("[RAH] Probe addresses distinguish scene nodes and autoloads") {
	String node;
	Vector<StringName> properties;
	CHECK(RAHGamePlan::split_path("Player:position:x", node, properties).is_empty());
	CHECK(node == "Player");
	REQUIRE(properties.size() == 2);
	CHECK(properties[1] == StringName("x"));
	CHECK(RAHGamePlan::split_path("GameState.result", node, properties).is_empty());
	CHECK(node == "/root/GameState");
	CHECK(RAHGamePlan::split_path("/root/Main/Player:position:x", node, properties).is_empty());
	for (const String &path : { "Player", "../Player:position", "/other:property", "Player::x", "Player:position:", "Player\\Child:x" }) {
		CHECK(RAHRegistry::is_error(RAHGamePlan::split_path(path, node, properties)));
	}
}

TEST_CASE("[RAH] Probe schedules and until conditions refuse invalid combinations") {
	RAHGamePlan plan;
	Dictionary args;
	Dictionary probe;
	probe["path"] = "GameState.result";
	probe["at"] = Array{ 0, 0.5, 1 };
	args["probes"] = Array{ probe };
	CHECK(RAHGamePlan::parse(args, plan).is_empty());
	CHECK(Array(Dictionary(plan.probes[0])["at"])[1] == Variant(30));
	CHECK(Array(probe["at"])[1] == Variant(0.5));
	probe["every"] = 0.25;
	CHECK(RAHRegistry::is_error(RAHGamePlan::parse(args, plan)));
	probe.erase("at");
	probe["every"] = 0;
	CHECK(RAHRegistry::is_error(RAHGamePlan::parse(args, plan)));
	probe["every"] = 0.25;
	Dictionary until;
	until["path"] = "GameState.result";
	until["op"] = "!=";
	until["value"] = "";
	args["until"] = until;
	CHECK(RAHGamePlan::parse(args, plan).is_empty());
	until["op"] = "contains";
	CHECK(RAHRegistry::is_error(RAHGamePlan::parse(args, plan)));
	until["op"] = "!=";
	until["signal"] = ".:done";
	CHECK(RAHRegistry::is_error(RAHGamePlan::parse(args, plan)));
	until.clear();
	until["scene_changed"] = false;
	CHECK(RAHRegistry::is_error(RAHGamePlan::parse(args, plan)));
}

TEST_CASE("[RAH] A one-tick probe interval survives JSON parsing") {
	Dictionary probe;
	probe["path"] = "GameState.frames";
	probe["every"] = JSON::parse_string("0.016666666666666666");
	Dictionary args;
	args["probes"] = Array{ probe };
	RAHGamePlan plan;
	REQUIRE(RAHGamePlan::parse(args, plan, 60).is_empty());
	CHECK(Dictionary(plan.probes[0])["interval"] == Variant(1));
	probe["every"] = JSON::parse_string("0.0166666666");
	CHECK(RAHRegistry::is_error(RAHGamePlan::parse(args, plan, 60)));
}

TEST_CASE("[RAH] Group playtests require two to four unique ASCII identifiers") {
	RAHGamePlan plan;
	Dictionary args;
	for (const Array &names : { Array{}, Array{ "solo" }, Array{ "a", "a" }, Array{ "a", "b", "c", "d", "e" },
			 Array{ "a", "" }, Array{ "a", "../b" }, Array{ "a", 1 }, Array{ "a", String("x").repeat(33) } }) {
		args["instances"] = names;
		CHECK(RAHRegistry::is_error(RAHGamePlan::parse(args, plan)));
	}
	args["instances"] = Array{ "host", "client_1", "client_2", "client_3" };
	CHECK(RAHGamePlan::parse(args, plan).is_empty());
}

TEST_CASE("[RAH] Short offline replays validate inherited schedules against their own frame limit") {
	RAHGamePlan plan;
	Dictionary args, member, event, probe, network;
	args["instances"] = Array{ "short_run", "long_run" };
	args["duration"] = 1;
	member["instance"] = "short_run";
	args["plans"] = Array{ member };
	member["duration"] = 0;
	CHECK(RAHRegistry::is_error(RAHGamePlan::parse(args, plan)));
	member["duration"] = 0.5;
	CHECK(RAHGamePlan::parse(args, plan).is_empty());
	CHECK(plan.frames == 60);
	network["host"] = "long_run";
	args["network"] = network;
	CHECK(RAHRegistry::is_error(RAHGamePlan::parse(args, plan)));
	args.erase("network");
	probe["path"] = "GameState.frames";
	probe["at"] = Array{ 0.75 };
	args["probes"] = Array{ probe };
	CHECK(RAHRegistry::is_error(RAHGamePlan::parse(args, plan)));
	member["probes"] = Array{};
	event["t"] = 0.49;
	event["action"] = "move_left";
	args["timeline"] = Array{ event };
	CHECK(RAHRegistry::is_error(RAHGamePlan::parse(args, plan, 30)));
	CHECK(RAHGamePlan::parse(args, plan, 60).is_empty());
	CHECK(double(Array(probe["at"])[0]) == 0.75);
}

TEST_CASE("[RAH] Player plans validate named overrides with the shared physics clock") {
	RAHGamePlan plan;
	Dictionary args, member, event, probe;
	args["instances"] = Array{ "alice", "bob" };
	args["duration"] = 1;
	args["plans"] = Array{};
	CHECK(RAHRegistry::is_error(RAHGamePlan::parse(args, plan)));
	args["plans"] = Array{ member };
	CHECK(RAHRegistry::is_error(RAHGamePlan::parse(args, plan)));
	member["instance"] = "bob";
	CHECK(RAHRegistry::is_error(RAHGamePlan::parse(args, plan)));
	member["timeline"] = Array{};
	CHECK(RAHGamePlan::parse(args, plan).is_empty());
	args["plans"] = Array{ member, member };
	CHECK(RAHRegistry::is_error(RAHGamePlan::parse(args, plan)));
	args["plans"] = Array{ member };
	member["instance"] = "Bob";
	CHECK(RAHRegistry::is_error(RAHGamePlan::parse(args, plan)));
	member["instance"] = "bob";
	member["duration"] = 2;
	CHECK(RAHRegistry::is_error(RAHGamePlan::parse(args, plan)));
	member.erase("duration");
	event["action"] = "move_left";
	event["t"] = 0.99;
	member["timeline"] = Array{ event };
	CHECK(RAHGamePlan::parse(args, plan, 60).is_empty());
	CHECK_FALSE(event.has("frame"));
	Dictionary error = RAHGamePlan::parse(args, plan, 30);
	CHECK(RAHRegistry::is_error(error));
	CHECK(String(error["message"]).contains("plans[0] (bob)"));
	event["typo"] = true;
	CHECK(RAHRegistry::is_error(RAHGamePlan::parse(args, plan)));
	event.erase("typo");
	probe["path"] = "GameState.frames";
	probe["at"] = Array{ 0.25 };
	member["probes"] = Array{ probe };
	CHECK(RAHGamePlan::parse(args, plan).is_empty());
	CHECK(plan.timeline.is_empty());
	CHECK(plan.probes.is_empty());
	CHECK(double(Array(probe["at"])[0]) == 0.25);
	member["probes"] = Array{ probe, probe };
	CHECK(RAHRegistry::is_error(RAHGamePlan::parse(args, plan)));
	member["probes"] = Array{};
	args.erase("instances");
	CHECK(RAHRegistry::is_error(RAHGamePlan::parse(args, plan)));
}

TEST_CASE("[RAH] Network playtests require a named group host and bounded local setup") {
	RAHGamePlan plan;
	Dictionary args, network;
	args["network"] = network;
	CHECK(RAHRegistry::is_error(RAHGamePlan::parse(args, plan)));
	network["host"] = "server";
	CHECK(RAHRegistry::is_error(RAHGamePlan::parse(args, plan)));
	args["instances"] = Array{ "guest", "other" };
	CHECK(RAHRegistry::is_error(RAHGamePlan::parse(args, plan)));
	args["instances"] = Array{ "guest", "server" };
	CHECK(RAHGamePlan::parse(args, plan).is_empty());
	CHECK(plan.host == "server");
	CHECK(plan.network_timeout == 10);
	for (const String &key : { "address", "port" }) {
		network[key] = 1;
		CHECK(RAHRegistry::is_error(RAHGamePlan::parse(args, plan)));
		network.erase(key);
	}
	for (double value : { 0.0, 60.1 }) {
		network["timeout"] = value;
		CHECK(RAHRegistry::is_error(RAHGamePlan::parse(args, plan)));
	}
	network["timeout"] = 60;
	args["timeout"] = 3;
	CHECK(RAHGamePlan::parse(args, plan).is_empty());
	CHECK(plan.network_timeout == 3);
}

TEST_CASE("[RAH] Client outages must fit distinct ordered physics frames") {
	RAHGamePlan plan;
	Dictionary args, network, cycle;
	args["duration"] = 2;
	args["instances"] = Array{ "server", "a", "b" };
	network["host"] = "server";
	args["network"] = network;
	network["reconnects"] = Array{};
	CHECK(RAHRegistry::is_error(RAHGamePlan::parse(args, plan)));
	network["reconnects"] = Array{ cycle };
	cycle["instance"] = "a";
	cycle["disconnect"] = 0.1;
	CHECK(RAHRegistry::is_error(RAHGamePlan::parse(args, plan)));
	cycle["reconnect"] = 0.3;
	REQUIRE(RAHGamePlan::parse(args, plan, 30).is_empty());
	const Dictionary parsed = plan.reconnects[0];
	CHECK(parsed["disconnect_frame"] == Variant(3));
	CHECK(parsed["reconnect_frame"] == Variant(9));
	CHECK(parsed["by_frame"] == Variant(60));
	CHECK_FALSE(cycle.has("by_frame"));
	for (const String &name : { "server", "absent", "A" }) {
		cycle["instance"] = name;
		CHECK(RAHRegistry::is_error(RAHGamePlan::parse(args, plan)));
	}
	cycle["instance"] = "a";
	for (double when : { -1.0, 0.0, 0.1, 0.101, 2.0, 3.0 }) {
		cycle["reconnect"] = when;
		CHECK(RAHRegistry::is_error(RAHGamePlan::parse(args, plan)));
	}
	cycle["reconnect"] = 0.3;
	cycle["by"] = 0.3;
	CHECK(RAHRegistry::is_error(RAHGamePlan::parse(args, plan)));
	cycle["by"] = 0.8;
	Dictionary later = cycle.duplicate();
	later["instance"] = "b";
	later["disconnect"] = 0.8;
	later["reconnect"] = 1.2;
	later.erase("by");
	network["reconnects"] = Array{ cycle, later };
	CHECK(RAHRegistry::is_error(RAHGamePlan::parse(args, plan)));
	later["disconnect"] = 0.9;
	CHECK(RAHGamePlan::parse(args, plan).is_empty());
	later["port"] = 9999;
	CHECK(RAHRegistry::is_error(RAHGamePlan::parse(args, plan)));
}

TEST_CASE("[RAH] Replication checks require unique scalar targets and reachable deadlines") {
	Dictionary args, network, check;
	RAHGamePlan plan;
	args["instances"] = Array{ "server", "player" };
	network["host"] = "server";
	args["network"] = network;
	args["duration"] = 1;
	network["checks"] = Array{};
	CHECK(RAHRegistry::is_error(RAHGamePlan::parse(args, plan)));
	check["path"] = ".:score";
	network["checks"] = Array{ check };
	CHECK(RAHRegistry::is_error(RAHGamePlan::parse(args, plan)));
	for (const Variant &value : Array{ Variant(), Array{}, Dictionary(), String("a").repeat(257), int64_t(9007199254740992LL) }) {
		check["expected"] = value;
		CHECK(RAHRegistry::is_error(RAHGamePlan::parse(args, plan)));
	}
	for (const Variant &value : Array{ false, 1, 0.25, "won" }) {
		check["expected"] = value;
		CHECK(RAHGamePlan::parse(args, plan, 30).is_empty());
		CHECK(Dictionary(plan.checks[0])["by_frame"] == Variant(30));
	}
	for (double by : { -1.0, 0.001, 1.1 }) {
		check["by"] = by;
		CHECK(RAHRegistry::is_error(RAHGamePlan::parse(args, plan)));
	}
	check["by"] = 0.25;
	CHECK(RAHGamePlan::parse(args, plan, 30).is_empty());
	CHECK(Dictionary(plan.checks[0])["by_frame"] == Variant(8));
	CHECK_FALSE(check.has("by_frame"));
	network["checks"] = Array{ check, check };
	CHECK(RAHRegistry::is_error(RAHGamePlan::parse(args, plan)));
	network["checks"] = Array{ check };
	check["path"] = "missing_property";
	CHECK(RAHRegistry::is_error(RAHGamePlan::parse(args, plan)));
}

TEST_CASE("[SceneTree][RAH] Replication requires a transition and the last uninterrupted match") {
	SceneTree *tree = SceneTree::get_singleton();
	Node *scene = memnew(Node);
	tree->get_root()->add_child(scene);
	tree->set_current_scene(scene);
	RAHGame *agent = memnew(RAHGame);
	tree->get_root()->add_child(agent);
	Dictionary args, network, check;
	check["path"] = ".:process_priority";
	check["expected"] = 1.0;
	check["by"] = 2.0 / Engine::get_singleton()->get_physics_ticks_per_second();
	network["host"] = "a";
	network["checks"] = Array{ check };
	args["instances"] = Array{ "a", "b" };
	args["network"] = network;
	int initial = 0, second = 1, last = 1;
	String status;
	SUBCASE("stable") { status = "passed"; }
	SUBCASE("already equal") { initial = 1; status = "already_matched"; }
	SUBCASE("lost the change") { last = 0; status = "mismatch"; }
	SUBCASE("matched early but recovered too late") { second = 0; status = "late"; }
	scene->set_process_priority(initial);
	RAHGameTestAccess::configure(agent, args);
	REQUIRE_FALSE(RAHGameTestAccess::finished(agent));
	scene->set_process_priority(1);
	CHECK(RAHGameTestAccess::observe(agent, 1).is_empty());
	scene->set_process_priority(second);
	CHECK(RAHGameTestAccess::observe(agent, 2).is_empty());
	scene->set_process_priority(last);
	CHECK(RAHGameTestAccess::observe(agent, 3).is_empty());
	RAHGameTestAccess::finish(agent, "duration");
	const Dictionary result = Array(RAHGameTestAccess::final(agent)["replication"])[0];
	CHECK(result["status"] == Variant(status));
	CHECK(result["initial"] == Variant(initial));
	CHECK(result["actual"] == Variant(last));
	CHECK(result["settled_frame"] == (status == "passed" ? Variant(1) : status == "late" ? Variant(3) : Variant()));
}

TEST_CASE("[RAH] Game tools advertise strict nested schemas and project read-only hints") {
	RAHRegistry registry(RAHRegistry::TestOnly{});
	RAHGameTools tools;
	tools.register_tools(&registry);
	const Dictionary descriptor = registry.get_tool_descriptor("game_run");
	const Dictionary hints = descriptor["annotations"];
	CHECK(Array(descriptor["requires"]) == Array{ "external_process" });
	CHECK(bool(hints["readOnlyHint"]));
	CHECK_FALSE(bool(hints["openWorldHint"]));
	CHECK_FALSE(bool(hints["idempotentHint"]));
	Dictionary args;
	Dictionary event;
	event["t"] = 0;
	event["action"] = "move_right";
	event["typo"] = 1;
	args["timeline"] = Array{ event };
	CHECK_FALSE(RAHRegistry::validate_value(args, descriptor["input_schema"], "").is_empty());
	args = Dictionary();
	args["run_id"] = "unexpected";
	CHECK_FALSE(RAHRegistry::validate_value(args, registry.get_tool_descriptor("game_stop")["input_schema"], "").is_empty());
}

#ifdef WINDOWS_ENABLED
static bool make_junction(const String &p_link, const String &p_target) {
	List<String> args;
	args.push_back("/c");
	args.push_back("mklink");
	args.push_back("/J");
	args.push_back(p_link.replace("/", "\\"));
	args.push_back(p_target.replace("/", "\\"));
	String output;
	int status = -1;
	return OS::get_singleton()->execute("cmd.exe", args, &output, &status, true) == OK && status == 0;
}

static void remove_junction(const String &p_link) {
	List<String> args;
	args.push_back("/c");
	args.push_back("rmdir");
	args.push_back(p_link.replace("/", "\\"));
	String output;
	int status = -1;
	OS::get_singleton()->execute("cmd.exe", args, &output, &status, true);
}
#endif

TEST_CASE("[RAH] Screenshot output directories fail closed on bad roots and links") {
	const String base = OS::get_singleton()->get_temp_path().path_join("rah-shot-test-" + itos(OS::get_singleton()->get_ticks_usec()));
	const String state = base.path_join("state");
	REQUIRE(DirAccess::make_dir_recursive_absolute(state) == OK);
	String directory;
	CHECK(RAHGameTestAccess::output_directory(state, "run-1-7", directory));
	CHECK(directory == state.path_join("runs").path_join("run-1-7"));
	CHECK(DirAccess::dir_exists_absolute(directory));
	// Missing, empty and relative roots, and run names that are not one plain segment, are refused.
	String untouched = "kept";
	for (const String &root : { String(), String("state"), state.path_join("missing") }) {
		CHECK_FALSE(RAHGameTestAccess::output_directory(root, "run-1-7", untouched));
	}
	for (const String &run : { String(), String(".."), String("a/b"), String("a\b") }) {
		CHECK_FALSE(RAHGameTestAccess::output_directory(state, run, untouched));
	}
	CHECK(untouched == "kept");
	CHECK_FALSE(DirAccess::dir_exists_absolute(state.path_join("missing")));
#ifdef WINDOWS_ENABLED
	// A runs junction redirects writes elsewhere (for example into a workspace): nothing is created there.
	const String target = base.path_join("target");
	REQUIRE(DirAccess::make_dir_recursive_absolute(target) == OK);
	REQUIRE(DirAccess::remove_absolute(state.path_join("runs").path_join("run-1-7")) == OK);
	REQUIRE(DirAccess::remove_absolute(state.path_join("runs")) == OK);
	REQUIRE(make_junction(state.path_join("runs"), target));
	CHECK_FALSE(RAHGameTestAccess::output_directory(state, "run-2-7", untouched));
	CHECK(DirAccess::get_files_at(target).is_empty());
	CHECK(DirAccess::get_directories_at(target).is_empty());
	remove_junction(state.path_join("runs"));
	// A run directory junction and a redirected state root are refused too.
	REQUIRE(DirAccess::make_dir_recursive_absolute(state.path_join("runs")) == OK);
	REQUIRE(make_junction(state.path_join("runs").path_join("run-3-7"), target));
	CHECK_FALSE(RAHGameTestAccess::output_directory(state, "run-3-7", untouched));
	remove_junction(state.path_join("runs").path_join("run-3-7"));
	const String linked_state = base.path_join("linked-state");
	REQUIRE(make_junction(linked_state, state));
	CHECK_FALSE(RAHGameTestAccess::output_directory(linked_state, "run-4-7", untouched));
	CHECK_FALSE(DirAccess::dir_exists_absolute(state.path_join("runs").path_join("run-4-7")));
	remove_junction(linked_state);
	// Directories below a redirected ancestor fail the canonical check as well.
	REQUIRE(make_junction(base.path_join("alias"), base));
	CHECK_FALSE(RAHGameTestAccess::output_directory(base.path_join("alias").path_join("state"), "run-5-7", untouched));
	remove_junction(base.path_join("alias"));
	CHECK(RAHGameTestAccess::output_directory(state, "run-6-7", directory));
#endif
	CHECK(untouched == "kept");
	// Best-effort cleanup of the scratch folder (non-empty folders are left behind).
	for (const String &path : { state.path_join("runs").path_join("run-6-7"), state.path_join("runs"), state, base.path_join("target"), base }) {
		DirAccess::remove_absolute(path);
	}
}

TEST_CASE("[SceneTree][RAH] Focus covers added windows but not embedded subwindows") {
	SceneTree *tree = SceneTree::get_singleton();
	Window *root = tree->get_root();
	const bool embedding = root->is_embedding_subwindows();
	RAHGame *agent = memnew(RAHGame);
	root->add_child(agent);
	// The root is an OS-level window; the headless test display server reports it as focused.
	RAHGameTestAccess::watch(agent, root);
	CHECK_FALSE(RAHGameTestAccess::had_focus(agent));
	root->emit_signal("focus_entered");
	CHECK(RAHGameTestAccess::had_focus(agent));
	RAHGame *second = memnew(RAHGame);
	root->add_child(second);
	root->set_embedding_subwindows(true);
	Window *embedded = memnew(Window);
	embedded->set_visible(false);
	root->add_child(embedded);
	CHECK(embedded->is_embedded());
	RAHGameTestAccess::watch(second, embedded);
	embedded->emit_signal("focus_entered");
	CHECK_FALSE(RAHGameTestAccess::had_focus(second));
	RAHGameTestAccess::check_native(second, embedded);
	CHECK(RAHGameTestAccess::native_reports(second) == 0);
	// Watching the same window again must not connect a second handler.
	RAHGameTestAccess::watch(second, embedded);
	List<Object::Connection> connections;
	embedded->get_signal_connection_list("focus_entered", &connections);
	CHECK(connections.size() == 1);
	root->remove_child(embedded);
	memdelete(embedded);
	root->set_embedding_subwindows(embedding);
	root->remove_child(second);
	memdelete(second);
	root->remove_child(agent);
	memdelete(agent);
}

} // namespace TestRAHGame
