/**************************************************************************/
/*  test_rah_live.h                                                       */
/**************************************************************************/
/*  Redot Application Harness (RAH). MIT License. See LICENSE.            */
/**************************************************************************/

#pragma once

#include "tests/test_macros.h"

#include "../rah_animation_tools.h"
#include "../rah_art_tools.h"
#include "../rah_build_info.gen.h"
#include "../rah_core_tools.h"
#include "../rah_file_tools.h"
#include "../rah_handoff_tools.h"
#include "../rah_live.h"
#include "../rah_live_tools.h"
#include "../rah_node_tools.h"
#include "../rah_read_tools.h"
#include "../rah_registry.h"
#include "../rah_tile_tools.h"
#include "../rah_write_tools.h"
#include "test_rah_doc_tools.h"

#include "core/config/project_settings.h"
#include "core/io/dir_access.h"
#include "core/io/file_access.h"
#include "core/object/script_language.h"
#include "core/object/undo_redo.h"
#include "editor/editor_undo_redo_manager.h"
#include "scene/main/node.h"
#include "scene/resources/packed_scene.h"

#ifdef WINDOWS_ENABLED
#include <windows.h>
#include <bcrypt.h>
#endif

struct RAHLiveTestAccess {
	static void force(RAHRegistry &p_registry, int p_value) { p_registry.live_override = p_value; }
	static void running(bool p_value) { RAHLive::active = p_value; }
	static void clear_owned() { RAHLive::owned.clear(); }
	static void own(int p_history, uint64_t p_version, double p_stamp) { RAHLive::_own(p_history, p_version, p_stamp); }
	static bool owns(int p_history, uint64_t p_version, double p_stamp) { return RAHLive::_owns(p_history, p_version, p_stamp); }
	static Dictionary property_value(const String &p_property, Variant &r_value) { return RAHWriteTools::_property_value(p_property, Variant::NIL, r_value); }
	static void person_changed() { RAHLive::_person_changed(); }
	static int epoch() { return RAHLive::epoch; }
	static bool restored(const RAHLive::HistoryState &p_before, const RAHLive::HistoryState &p_now) { return RAHLive::_restored(p_before, p_now); }
	static String named_script_path(const StringName &p_name, bool p_base) { return RAHLive::_named_script_path(p_name, p_base); }
	static HashMap<String, String> watched(const String &p_scene, const Dictionary &p_args) { return RAHLive::_watched(p_scene, p_args); }
	static String file_stamp(const String &p_path) { return RAHLive::_file_stamp(p_path); }
#ifdef BCRYPT_SHA256_ALG_HANDLE
	static String windows_sha256(const String &p_path) { return RAHLive::_windows_sha256(p_path); }
#endif
	static bool files_changed(const HashMap<String, String> &p_before) { return RAHLive::_files_changed(p_before); }
	static void set_test_track(bool p_enabled, const RAHLive::HistoryState &p_state = RAHLive::HistoryState(), bool p_unsaved = false) {
		RAHLive::test_track = p_enabled;
		RAHLive::test_before_state = p_state;
		RAHLive::test_before_unsaved = p_unsaved;
	}
	static void clear_touched() { RAHLive::touched_histories.clear(); }
	static bool touched(int p_id) { return RAHLive::touched_histories.has(p_id); }
	static void set_deferred(RAHRegistry &p_registry, const Callable &p_cb) { p_registry.deferred_completion = p_cb; }
	static Dictionary prepare(const String &p_tool, const Dictionary &p_descriptor, Dictionary &r_args) {
		int index = -1;
		return RAHLive::_prepare(p_tool, RAHLive::policy(p_tool, true), p_descriptor, r_args, index);
	}
};

struct RAHLiveToolsTestAccess {
	static Dictionary support(const Dictionary &p_hello, const Dictionary &p_version) { return RAHLiveTools::_support(p_hello, p_version); }
	static Dictionary unsupported(const Dictionary &p_problem) { return RAHLiveTools::_unsupported(p_problem); }
	static Variant outcome(const Dictionary &p_reply, bool p_sent, int p_code, const String &p_id) { return RAHLiveTools::_outcome(p_reply, p_sent, p_code, p_id, "node_add"); }
	static bool call_id(const Variant &p_value) { return RAHLiveTools::_call_id(p_value); }
	static Dictionary call(const Dictionary &p_args) { return RAHLiveTools::_live_call(p_args); }
	static Dictionary versions(const Dictionary &p_version) { return RAHLiveTools::_versions(p_version); }
	static Dictionary bridge_error(const Dictionary &p_reply, const String &p_id) { return RAHLiveTools::_bridge_error(p_reply, p_id); }
};

namespace TestRAHLive {

// Every core tool that is registered without a running editor or game.
struct Tools {
	RAHRegistry registry;
	RAHCoreTools core;
	RAHReadTools read;
	RAHWriteTools write;
	RAHNodeTools node;
	RAHFileTools file;
	RAHAnimationTools animation;
	RAHArtTools art;
	RAHTileTools tile;
	RAHHandoffTools handoff;
	Tools() {
		core.register_tools(&registry);
		read.register_tools(&registry);
		write.register_tools(&registry);
		node.register_tools(&registry);
		file.register_tools(&registry);
		animation.register_tools(&registry);
		art.register_tools(&registry);
		tile.register_tools(&registry);
		handoff.register_tools(&registry);
		RAHLiveTools::register_tools(&registry);
	}
};

static String code_of(const Dictionary &p_reply) {
	return Dictionary(p_reply.get("details", Dictionary())).get("code", "");
}

static String reason_of(const Dictionary &p_reply) {
	return Dictionary(p_reply.get("details", Dictionary())).get("reason", "");
}

static Dictionary hello(bool p_rah, bool p_live) {
	Dictionary result;
	result["rah_build"] = p_rah;
	result["version_info"] = Engine::get_singleton()->get_version_info();
	if (p_live) {
		Dictionary live;
		live["api"] = 1;
		live["rah_version"] = RAH_VERSION;
		live["patch_series"] = RAH_PATCH_SERIES;
		result["live"] = live;
	}
	return result;
}

TEST_CASE("[RAH] Live policy: every registered core tool is live exactly when the table says so") {
	Tools tools;
	const PackedStringArray allowed = RAHLive::allowed_tools();
	CHECK(allowed.size() == 43);
	for (const String &name : tools.registry.get_tool_names()) {
		const RAHLive::Policy policy = RAHLive::policy(name, true);
		const bool live = Array(tools.registry.get_tool_descriptor(name)["contexts"]).has("live");
		INFO(name);
		CHECK(live == (policy.kind != RAHLive::REFUSED));
		CHECK(live == allowed.has(name));
		CHECK(policy.reason.is_empty() == (policy.kind != RAHLive::REFUSED));
		// Every tool refused in live mode keeps its data and gpu contexts.
		CHECK(Array(tools.registry.get_tool_descriptor(name)["contexts"]).has("data"));
		if (policy.kind == RAHLive::WRITE || policy.kind == RAHLive::HISTORY) {
			const Dictionary descriptor = tools.registry.get_tool_descriptor(name);
			CHECK_FALSE(bool(Dictionary(descriptor["annotations"])["readOnlyHint"]));
			CHECK_FALSE(policy.scene_key.is_empty());
			// A write tool that can save declares the argument live mode forces off.
			CHECK(Dictionary(Dictionary(descriptor["input_schema"])["properties"]).has("save"));
		}
		if (policy.kind == RAHLive::READ && name != "host_info") {
			CHECK(bool(Dictionary(tools.registry.get_tool_descriptor(name)["annotations"])["readOnlyHint"]));
		}
	}
	for (const String &name : allowed) {
		INFO(name);
		CHECK(tools.registry.has_tool(name));
	}
}

TEST_CASE("[RAH] Live policy: refused tools carry the reason the agent can act on") {
	for (const String &name : { "file_move", "file_rename", "file_duplicate", "file_delete", "node_save_branch", "resource_create", "import_set_options", "settings_set", "project_export", "addons_manifest_save", "addons_manifest_pin", "addons_adapter_save" }) {
		INFO(name);
		CHECK(RAHLive::policy(name, true).reason == "files");
	}
	CHECK(RAHLive::policy("scene_save", true).reason == "save");
	// Tools that run or open project code, or load a file to answer, are the sandbox's, then a handoff.
	for (const String &name : { "config_warnings", "resource_read", "script_validate", "node_instance", "node_attach_script", "node_detach_script", "addons_adapter_draft", "addons_adapter_record", "addons_adapter_verify" }) {
		INFO(name);
		CHECK(RAHLive::policy(name, true).kind == RAHLive::REFUSED);
		CHECK(RAHLive::policy(name, true).reason == "project_code");
		CHECK_FALSE(RAHLive::allowed_tools().has(name));
		CHECK_FALSE(Array(RAHLive::contexts(name)).has("live"));
	}
	for (const String &name : { "scene_open", "scene_close", "check_invariants", "transaction_list", "transaction_revert", "handoff_prepare", "handoff_apply", "handoff_revert", "handoff_status", "live_status", "live_call", "game_run", "game_stop", "game_run_template", "debug_read", "debug_mark", "log_read", "log_mark", "job_status", "job_list", "job_result", "job_cancel", "addons_list", "addons_enable", "addons_disable", "addons_manifest_draft", "rah_test_write", "rah_test_block", "no_such_tool" }) {
		INFO(name);
		const RAHLive::Policy policy = RAHLive::policy(name, true);
		CHECK(policy.kind == RAHLive::REFUSED);
		CHECK(policy.reason == String("not_live"));
	}
	// An add-on, generated or compiled tool is never live, even under a core name.
	CHECK(RAHLive::policy("node_add", false).kind == RAHLive::REFUSED);
	CHECK(RAHLive::policy("node_add", false).reason == "addon");
	CHECK(RAHLive::policy("limbo_bt_create", false).reason == "addon");
}

TEST_CASE("[RAH] Live policy: a live context refuses without running the handler") {
	Tools tools;
	RAHLiveTestAccess::force(tools.registry, 1);
	Dictionary move;
	move["paths"] = Array{ "res://a.txt" };
	move["to"] = "res://b";
	Dictionary reply = tools.registry.call_tool("file_move", move);
	CHECK_FALSE(bool(reply["ok"]));
	CHECK(code_of(reply) == "unsupported");
	CHECK(reason_of(reply) == "files");
	Dictionary save;
	save["path"] = "res://main.tscn";
	reply = tools.registry.call_tool("scene_save", save);
	CHECK(code_of(reply) == "unsupported");
	CHECK(reason_of(reply) == "save");
	reply = tools.registry.call_tool("handoff_apply", Dictionary());
	CHECK(reason_of(reply) == "not_live");
	Dictionary forwarded;
	forwarded["tool"] = "node_add";
	reply = tools.registry.call_tool("live_call", forwarded);
	CHECK(reason_of(reply) == "not_live");
	// Argument validation still comes first, as a protocol error.
	reply = tools.registry.call_tool("node_add", Dictionary());
	CHECK(bool(reply["protocol_error"]));
}

TEST_CASE("[RAH] Live policy: save is rewritten to false and true is refused") {
	Tools tools;
	for (const String &name : RAHLive::allowed_tools()) {
		const RAHLive::Policy policy = RAHLive::policy(name, true);
		if (policy.kind == RAHLive::READ) {
			continue;
		}
		INFO(name);
		const Dictionary descriptor = tools.registry.get_tool_descriptor(name);
		Dictionary args;
		args["scene"] = "res://main.tscn";
		Dictionary failure = RAHLiveTestAccess::prepare(name, descriptor, args);
		// Rewritten before anything else is looked at, so a call that is refused later was not asked to save either.
		CHECK(args.has("save"));
		CHECK_FALSE(bool(args["save"]));
		args["save"] = true;
		failure = RAHLiveTestAccess::prepare(name, descriptor, args);
		CHECK(String(Dictionary(failure["details"])["code"]) == "unsupported");
		CHECK(reason_of(failure) == "save");
		args["save"] = false;
		failure = RAHLiveTestAccess::prepare(name, descriptor, args);
		CHECK_FALSE(reason_of(failure) == "save");
	}
}

TEST_CASE("[RAH] Live policy: arguments that reach beyond the open scene are refused") {
	Tools tools;
	Dictionary args;
	args["scene"] = "res://main.tscn";
	args["parent"] = ".";
	args["type"] = "HeroScriptClass";
	// A script class or custom type attaches a script, which may be a @tool script: only built-in node types are live.
	Dictionary failure = RAHLiveTestAccess::prepare("node_add", tools.registry.get_tool_descriptor("node_add"), args);
	CHECK(code_of(failure) == "unsupported");
	CHECK(reason_of(failure) == "project_code");
	failure = RAHLiveTestAccess::prepare("node_change_type", tools.registry.get_tool_descriptor("node_change_type"), args);
	CHECK(reason_of(failure) == "project_code");
	args["type"] = "Node2D";
	failure = RAHLiveTestAccess::prepare("node_add", tools.registry.get_tool_descriptor("node_add"), args);
	CHECK_FALSE(reason_of(failure) == "project_code");
	Dictionary history;
	history["scene"] = "res://main.tscn";
	history["resource"] = "res://a.tres";
	failure = RAHLiveTestAccess::prepare("editor_undo", tools.registry.get_tool_descriptor("editor_undo"), history);
	CHECK(reason_of(failure) == "resource_history");
	failure = RAHLiveTestAccess::prepare("editor_redo", tools.registry.get_tool_descriptor("editor_redo"), history);
	CHECK(reason_of(failure) == "resource_history");
	Dictionary listing;
	listing["resource"] = "res://a.tres";
	failure = RAHLiveTestAccess::prepare("property_list", tools.registry.get_tool_descriptor("property_list"), listing);
	CHECK(reason_of(failure) == "files");
}

TEST_CASE("[RAH] Live policy: without an open scene a scene edit is refused before the handler runs") {
	Tools tools;
	RAHLiveTestAccess::force(tools.registry, 1);
	Dictionary args;
	args["scene"] = "res://main.tscn";
	args["type"] = "Node2D";
	Dictionary reply = tools.registry.call_tool("node_add", args);
	CHECK_FALSE(bool(reply["ok"]));
	CHECK(code_of(reply) == "not_open");
	CHECK(reason_of(reply) == "no_scene");
	args = Dictionary();
	args["path"] = "res://main.tscn";
	args["sub_resource"] = "TileSet_1";
	args["property"] = "tile_size";
	args["value"] = Array{ 16, 16 };
	reply = tools.registry.call_tool("resource_set_property", args);
	CHECK_FALSE(bool(reply["ok"]));
	args = Dictionary();
	args["scene"] = "res://main.tscn";
	reply = tools.registry.call_tool("editor_undo", args);
	CHECK(reason_of(reply) == "no_scene");
}

TEST_CASE("[RAH] Live policy: one call at a time, and a read leaves the envelope clean") {
	Tools tools;
	RAHLiveTestAccess::force(tools.registry, 1);
	RAHLiveTestAccess::running(true);
	Dictionary reply = tools.registry.call_tool("guide", Dictionary());
	RAHLiveTestAccess::running(false);
	CHECK_FALSE(bool(reply["ok"]));
	CHECK(code_of(reply) == "busy");
	CHECK(reason_of(reply) == "in_flight");
	reply = tools.registry.call_tool("guide", Dictionary());
	CHECK(bool(reply["ok"]));
	CHECK_FALSE(reply.has("log"));
	CHECK_FALSE(reply.has("late_log"));
	CHECK_FALSE(bool(Dictionary(reply["live"])["changed"]));
	CHECK(String(Dictionary(reply["live"])["history"]) == "none");
	CHECK_FALSE(RAHLive::in_live_call());
}

TEST_CASE("[RAH] Live save blocker: a file write fails hard while a live call runs") {
	CHECK(RAHLive::disk_write_blocked().is_empty());
	RAHLiveTestAccess::running(true);
	const Dictionary blocked = RAHLive::disk_write_blocked();
	const Dictionary saved = RAHWriteTools::save_scene("res://main.tscn", 0);
	RAHLiveTestAccess::running(false);
	CHECK(RAHRegistry::is_error(blocked));
	CHECK(code_of(blocked) == "edit_failed");
	CHECK(reason_of(blocked) == "disk_write");
	CHECK(RAHRegistry::is_error(saved));
	CHECK(code_of(saved) == "edit_failed");
	CHECK(reason_of(saved) == "disk_write");
	CHECK(RAHLive::disk_write_blocked().is_empty());
}

TEST_CASE("[RAH] Live guard: scene history changes are classified as none, one action, merged or many") {
	using State = RAHLive::HistoryState;
	const auto state = [](uint64_t p_version, int p_undo, int p_redo) {
		State result;
		result.exists = true;
		result.version = p_version;
		result.undo = p_undo;
		result.redo = p_redo;
		return result;
	};
	const State base = state(5, 5, 0);
	CHECK(RAHLive::classify_commit(base, base, 0).is_empty());
	CHECK(RAHLive::classify_commit(base, state(6, 6, 0), 1).is_empty());
	// A person's redo stack is cleared by the commit; that is still one action.
	CHECK(RAHLive::classify_commit(state(5, 5, 2), state(6, 6, 0), 1).is_empty());
	// A tool that groups editor actions announces several commits and still leaves one action.
	CHECK(RAHLive::classify_commit(base, state(6, 6, 0), 3).is_empty());
	CHECK(RAHLive::classify_commit(base, state(7, 7, 0), 2) == "multiple_actions");
	CHECK(RAHLive::classify_commit(base, state(7, 7, 0), 0) == "multiple_actions");
	CHECK(RAHLive::classify_commit(base, state(6, 5, 0), 1) == "multiple_actions");
	CHECK(RAHLive::classify_commit(base, state(5, 6, 0), 1) == "multiple_actions");
	// Commits announced and nothing added: the edit merged into an earlier action.
	CHECK(RAHLive::classify_commit(base, base, 1) == "merged");
	CHECK(RAHLive::classify_commit(base, base, 2) == "merged");
	// A merge can also clear a replaceable live-owned redo branch (redo drops to 0 while version and undo stay fixed).
	CHECK(RAHLive::classify_commit(state(5, 5, 2), state(5, 5, 0), 1) == "merged");
	CHECK(RAHLive::classify_commit(state(5, 5, 2), state(5, 5, 0), 0) == "multiple_actions");
	CHECK(RAHLive::classify_commit(base, state(4, 4, 1), 0) == "multiple_actions");
	// One step back or forward.
	CHECK(RAHLive::classify_step(base, base, false).is_empty());
	CHECK(RAHLive::classify_step(base, state(4, 4, 1), false).is_empty());
	CHECK(RAHLive::classify_step(state(4, 4, 1), base, true).is_empty());
	CHECK(RAHLive::classify_step(base, state(3, 3, 2), false) == "multiple_actions");
	CHECK(RAHLive::classify_step(base, state(4, 4, 1), true) == "multiple_actions");
	CHECK(RAHLive::classify_step(base, state(6, 6, 0), false) == "multiple_actions");
	CHECK(State() == State());
	CHECK_FALSE(State() == base);
}

TEST_CASE("[RAH] Live guard: live actions are remembered by history, version and time stamp") {
	RAHLiveTestAccess::clear_owned();
	CHECK_FALSE(RAHLiveTestAccess::owns(3, 7, 1234.5));
	RAHLiveTestAccess::own(3, 7, 1234.5);
	CHECK(RAHLiveTestAccess::owns(3, 7, 1234.5));
	// The person's action at the same depth has another time stamp, another version or another history.
	CHECK_FALSE(RAHLiveTestAccess::owns(3, 7, 1234.75));
	CHECK_FALSE(RAHLiveTestAccess::owns(3, 8, 1234.5));
	CHECK_FALSE(RAHLiveTestAccess::owns(4, 7, 1234.5));
	RAHLiveTestAccess::clear_owned();
}

TEST_CASE("[RAH] Live guard: a new live action replaces the tracked actions at its version and above") {
	RAHLiveTestAccess::clear_owned();
	RAHLiveTestAccess::own(3, 5, 10.0);
	RAHLiveTestAccess::own(3, 6, 11.0);
	RAHLiveTestAccess::own(3, 7, 12.0);
	RAHLiveTestAccess::own(8, 6, 13.0);
	// A live undo left 6 and 7 as redo steps; a new live edit at version 6 replaces that branch, even at the same stamp.
	RAHLiveTestAccess::own(3, 6, 11.0);
	CHECK(RAHLiveTestAccess::owns(3, 5, 10.0));
	CHECK(RAHLiveTestAccess::owns(3, 6, 11.0));
	CHECK_FALSE(RAHLiveTestAccess::owns(3, 7, 12.0));
	CHECK(RAHLiveTestAccess::owns(8, 6, 13.0));
	RAHLiveTestAccess::own(3, 6, 20.0);
	CHECK_FALSE(RAHLiveTestAccess::owns(3, 6, 11.0));
	CHECK(RAHLiveTestAccess::owns(3, 6, 20.0));
	RAHLiveTestAccess::clear_owned();
}

TEST_CASE("[RAH] Live guard: a history change outside a live call takes every live action away from live mode") {
	RAHLiveTestAccess::clear_owned();
	RAHLiveTestAccess::own(3, 7, 1234.5);
	RAHLiveTestAccess::own(9, 2, 99.0);
	const int epoch = RAHLiveTestAccess::epoch();
	// The guard's own rollback changes histories too; that is not the person.
	RAHLiveTestAccess::running(true);
	RAHLiveTestAccess::person_changed();
	RAHLiveTestAccess::running(false);
	CHECK(RAHLiveTestAccess::owns(3, 7, 1234.5));
	CHECK(RAHLiveTestAccess::epoch() == epoch);
	// An Inspector edit that merged into a live action leaves the stack and the version as they were; the announcement is all there is.
	RAHLiveTestAccess::person_changed();
	CHECK_FALSE(RAHLiveTestAccess::owns(3, 7, 1234.5));
	CHECK_FALSE(RAHLiveTestAccess::owns(9, 2, 99.0));
	CHECK(RAHLiveTestAccess::epoch() == epoch + 1);
	RAHLiveTestAccess::clear_owned();
}

TEST_CASE("[RAH] Live guard: values that would build an object, load a file or run a script are refused in a live call only") {
	CHECK(RAHLive::object_value_blocked().is_empty());
	CHECK(RAHLive::scripted_blocked(nullptr).is_empty());
	CHECK(RAHLive::uncached_blocked("res://never_loaded.tscn").is_empty());
	CHECK(RAHLive::texture_blocked("res://not_an_image.tres").is_empty());
	CHECK(RAHLive::text_builds_object("Object(Node, \"name\": \"x\")"));
	CHECK(RAHLive::text_builds_object("[Object (Node)]"));
	CHECK(RAHLive::text_builds_object("ExtResource(\"1_a\")"));
	CHECK(RAHLive::text_builds_object("SubResource(\"a\")"));
	CHECK_FALSE(RAHLive::text_builds_object("Vector2(12, 34)"));
	CHECK_FALSE(RAHLive::text_builds_object("Color(0.5, 0.5, 0.5, 1)"));
	RAHLiveTestAccess::running(true);
	const Dictionary object = RAHLive::object_value_blocked();
	const Dictionary uncached = RAHLive::uncached_blocked("res://never_loaded.tscn");
	const Dictionary texture = RAHLive::texture_blocked("res://not_an_image.tres");
	RAHLiveTestAccess::running(false);
	CHECK(code_of(object) == "unsupported");
	CHECK(reason_of(object) == "object_value");
	CHECK(reason_of(uncached) == "not_cached");
	CHECK(reason_of(texture) == "object_value");
}

TEST_CASE("[RAH] Live guard: a value the object-free decoder refuses never reaches a property") {
	Dictionary text;
	text["type"] = "Object";
	text["text"] = "Object(Node, \"name\": \"x\")";
	Variant value = text;
	RAHLiveTestAccess::running(true);
	const Dictionary reply = RAHLiveTestAccess::property_value("position", value);
	RAHLiveTestAccess::running(false);
	CHECK(code_of(reply) == "unsupported");
	CHECK(reason_of(reply) == "object_value");
	// A text that builds nothing goes through the parser.
	Dictionary harmless;
	harmless["type"] = "Vector2";
	harmless["text"] = "Vector2(1, 2)";
	Variant parsed = harmless;
	CHECK(RAHLiveTestAccess::property_value("position", parsed).is_empty());
	CHECK(parsed == Variant(Vector2(1, 2)));
}

TEST_CASE("[RAH] Live guard: live class_docs refuses a project script class") {
	RAHReadTools read;
	RAHReadToolsTestAccess::without_docs(read);
	ScriptServer::add_global_class("RAHUnitScriptClass", "Node", "GDScript", "res://rah_unit_script_class.gd", false, false);
	Dictionary args;
	args["class"] = "RAHUnitScriptClass";
	RAHLiveTestAccess::running(true);
	const Dictionary reply = RAHReadToolsTestAccess::classes(read, args);
	RAHLiveTestAccess::running(false);
	ScriptServer::remove_global_class("RAHUnitScriptClass");
	CHECK(RAHRegistry::is_error(reply));
	CHECK(code_of(reply) == "unsupported");
	CHECK(reason_of(reply) == "project_code");
}

// A built-in class is answered in live mode too; that is checked in the real editor by the live gate (class_docs Node2D),
// because dumping a class needs the editor's own classes and defaults.

TEST_CASE("[RAH] Live guard: a live class_docs search does not list a project script class") {
	RAHReadTools read;
	RAHReadToolsTestAccess::without_docs(read);
	ScriptServer::add_global_class("RAHUnitScriptClass", "Node", "GDScript", "res://rah_unit_script_class.gd", false, false);
	Dictionary search;
	search["search"] = "RAHUnitScript";
	RAHLiveTestAccess::running(true);
	const Dictionary live = RAHReadToolsTestAccess::classes(read, search);
	RAHLiveTestAccess::running(false);
	const Dictionary sandbox = RAHReadToolsTestAccess::classes(read, search);
	ScriptServer::remove_global_class("RAHUnitScriptClass");
	CHECK(Array(live["classes"]).is_empty());
	CHECK(Array(sandbox["classes"]).size() == 1);
}

TEST_CASE("[RAH] Live guard: script_validate is a sandbox tool, refused as project code") {
	Tools tools;
	CHECK_FALSE(Array(tools.registry.get_tool_descriptor("script_validate")["contexts"]).has("live"));
	CHECK(Array(tools.registry.get_tool_descriptor("script_validate")["contexts"]).has("data"));
	RAHLiveTestAccess::force(tools.registry, 1);
	Dictionary args;
	args["source"] = "extends Node\nfunc ready():\n\tpass\n";
	args["path"] = "res://main.gd";
	Dictionary reply = tools.registry.call_tool("script_validate", args);
	CHECK_FALSE(bool(reply["ok"]));
	CHECK(code_of(reply) == "unsupported");
	CHECK(reason_of(reply) == "project_code");
}

TEST_CASE("[RAH] Live guard: a scene instance, however deep, is not copied in a live call") {
	Node *root = memnew(Node);
	Node *plain = memnew(Node);
	Node *inner = memnew(Node);
	Node *instance = memnew(Node);
	root->add_child(plain);
	plain->add_child(inner);
	inner->add_child(instance);
	instance->set_scene_file_path("res://player/player.tscn");
	Node *clean = memnew(Node);
	clean->add_child(memnew(Node));
	// Outside a live call nothing is refused here; the editor's own rules apply.
	CHECK(RAHLive::instance_blocked(root).is_empty());
	RAHLiveTestAccess::running(true);
	const Dictionary deep = RAHLive::instance_blocked(root);
	const Dictionary self = RAHLive::instance_blocked(instance);
	const Dictionary none = RAHLive::instance_blocked(clean);
	RAHLiveTestAccess::running(false);
	CHECK(code_of(deep) == "unsupported");
	CHECK(reason_of(deep) == "project_code");
	CHECK(reason_of(self) == "project_code");
	CHECK(none.is_empty());
	memdelete(root);
	memdelete(clean);
}

TEST_CASE("[RAH] Live guard: a scene is read from the editor's cache, never loaded") {
	Ref<Resource> found;
	CHECK(RAHLive::cached_resource("res://rah_unit_cached.tscn", found).is_empty());
	CHECK(found.is_null());
	RAHLiveTestAccess::running(true);
	Dictionary missing = RAHLive::cached_resource("res://rah_unit_cached.tscn", found);
	CHECK(reason_of(missing) == "not_cached");
	CHECK(found.is_null());
	Ref<PackedScene> scene;
	scene.instantiate();
	scene->set_path("res://rah_unit_cached.tscn");
	Dictionary hit = RAHLive::cached_resource("res://rah_unit_cached.tscn", found);
	RAHLiveTestAccess::running(false);
	CHECK(hit.is_empty());
	CHECK(found == Ref<Resource>(scene));
}

TEST_CASE("[RAH] Live guard: a rollback is complete only when the history is what the call found, redo steps included") {
	using State = RAHLive::HistoryState;
	const auto state = [](uint64_t p_version, int p_undo, int p_redo) {
		State result;
		result.exists = true;
		result.version = p_version;
		result.undo = p_undo;
		result.redo = p_redo;
		return result;
	};
	// No redo branch before the call: undoing the call's action and dropping the redo entry it left is a full rollback.
	CHECK(RAHLiveTestAccess::restored(state(5, 5, 0), state(5, 5, 0)));
	// A live-owned redo branch (a live edit that was undone) before the call: the commit erased it and a rollback cannot
	// bring it back, so the call must not report rolled_back, whatever the undo count and the version say.
	CHECK_FALSE(RAHLiveTestAccess::restored(state(5, 5, 1), state(5, 5, 0)));
	CHECK_FALSE(RAHLiveTestAccess::restored(state(5, 5, 2), state(5, 5, 0)));
	CHECK(RAHLiveTestAccess::restored(state(5, 5, 1), state(5, 5, 1)));
	CHECK_FALSE(RAHLiveTestAccess::restored(state(5, 5, 0), state(6, 6, 0)));
	CHECK_FALSE(RAHLiveTestAccess::restored(state(5, 5, 0), state(4, 4, 1)));
}

TEST_CASE("[RAH] Live file stamps match engine SHA-256 across read boundaries and detect same-size edits") {
	const String path = "user://rah_unit_live_stamp.bin";
	PackedByteArray data;
	data.resize(2 * 65536 + 17);
	for (int i = 0; i < data.size(); i++) {
		data.write[i] = uint8_t(i * 31);
	}
	for (int size : { 0, 1, 65535, 65536, 65537, 131072, 131089 }) {
		{
			Ref<FileAccess> file = FileAccess::open(path, FileAccess::WRITE);
			REQUIRE(file.is_valid());
			if (size) {
				REQUIRE(file->store_buffer(data.ptr(), size));
			}
		}
		const String stamp = RAHLiveTestAccess::file_stamp(path);
		REQUIRE(stamp.length() == 64);
		CHECK(stamp == FileAccess::get_sha256(path));
#ifdef BCRYPT_SHA256_ALG_HANDLE
		// A successful fallback would otherwise hide a provider or EOF regression.
		CHECK(RAHLiveTestAccess::windows_sha256(path) == stamp);
#endif
	}
	HashMap<String, String> before;
	before[path] = RAHLiveTestAccess::file_stamp(path);
	for (int offset : { 0, 65536, 131088 }) {
		for (int mask : { 1, 0 }) {
			{
				Ref<FileAccess> file = FileAccess::open(path, FileAccess::READ_WRITE);
				REQUIRE(file.is_valid());
				file->seek(offset);
				REQUIRE(file->store_8(data[offset] ^ mask));
			}
			CHECK(RAHLiveTestAccess::files_changed(before) == (mask != 0));
		}
	}
	REQUIRE(DirAccess::remove_absolute(path) == OK);
	CHECK(RAHLiveTestAccess::file_stamp(path) == "<absent>");
#ifdef BCRYPT_SHA256_ALG_HANDLE
	CHECK(RAHLiveTestAccess::windows_sha256(path).is_empty());
#endif
	CHECK(RAHLiveTestAccess::files_changed(before));
}

TEST_CASE("[RAH] Live script lookup follows only singleton GDScript bases after global classes") {
	ProjectSettings *settings = ProjectSettings::get_singleton();
	const StringName name = "RAHUnitBase";
	REQUIRE(!settings->has_autoload(name));
	REQUIRE(!ScriptServer::is_global_class(name));
	settings->add_autoload({ name, "res://kit.GD", true });
	CHECK(RAHLiveTestAccess::named_script_path(name, true) == "res://kit.GD");
	CHECK(RAHLiveTestAccess::named_script_path(name, false).is_empty());
	ScriptServer::add_global_class(name, "Node", "GDScript", "res://global.gd", false, false);
	CHECK(RAHLiveTestAccess::named_script_path(name, true) == "res://global.gd");
	CHECK(RAHLiveTestAccess::named_script_path(name, false) == "res://global.gd");
	ScriptServer::remove_global_class(name);
	settings->add_autoload({ name, "res://disabled.gd", false });
	CHECK(RAHLiveTestAccess::named_script_path(name, true).is_empty());
	for (const char *path : { "res://kit.tscn", "user://kit.gd", "uid://kit" }) {
		settings->add_autoload({ name, path, true });
		CHECK(RAHLiveTestAccess::named_script_path(name, true).is_empty());
	}
	settings->remove_autoload(name);
}

TEST_CASE("[RAH] Live guard: cached scene_read uses cached SceneState dependencies and watcher tracks transitive deps and new sidecars") {
	// Build an in-memory transitive dependency chain A.tscn -> B.tscn -> C.tres in the resource cache (never loaded from disk).
	const String path_c = "user://rah_unit_watch_c.tres";
	const String path_b = "user://rah_unit_watch_b.tscn";
	const String path_a = "user://rah_unit_watch_a.tscn";
	// Use res:// paths for the cached PackedScenes so Read::resource_path accepts them, and user:// for file mutation checks.
	Ref<Resource> res_c;
	res_c.instantiate();
	res_c->set_path("res://rah_unit_dep_c.tres");

	Node *root_b = memnew(Node);
	root_b->set_name("RootB");
	root_b->set_meta("dep", res_c);
	Ref<PackedScene> scene_b;
	scene_b.instantiate();
	REQUIRE(scene_b->pack(root_b) == OK);
	scene_b->set_path("res://rah_unit_dep_b.tscn");
	memdelete(root_b);

	Node *root_a = memnew(Node);
	root_a->set_name("RootA");
	Node *child_b = memnew(Node);
	child_b->set_name("ChildB");
	child_b->set_scene_file_path("res://rah_unit_dep_b.tscn");
	root_a->add_child(child_b);
	child_b->set_owner(root_a);
	Ref<PackedScene> scene_a;
	scene_a.instantiate();
	REQUIRE(scene_a->pack(root_a) == OK);
	scene_a->set_path("res://rah_unit_dep_a.tscn");
	memdelete(root_a);

	// indexed_dependencies reads directly from the cached SceneState without calling ResourceLoader::get_dependencies.
	const Array deps_a = RAHLive::indexed_dependencies("res://rah_unit_dep_a.tscn", scene_a->get_state());
	CHECK(deps_a.has("res://rah_unit_dep_b.tscn"));

	// _watched expands transitively through cached scenes (A -> B) and tracks absent .import / .uid sidecars too.
	Dictionary args;
	args["nested"] = Array{ Dictionary() };
	const HashMap<String, String> watched = RAHLiveTestAccess::watched("res://rah_unit_dep_a.tscn", args);
	CHECK(watched.has("res://rah_unit_dep_a.tscn"));
	CHECK(watched.has("res://rah_unit_dep_a.tscn.import"));
	CHECK(watched.has("res://rah_unit_dep_a.tscn.uid"));
	CHECK(watched.has("res://rah_unit_dep_b.tscn"));
	CHECK(watched.has("res://rah_unit_dep_b.tscn.import"));
	CHECK(watched.has("res://rah_unit_dep_c.tres"));
	CHECK(watched.has("res://rah_unit_dep_c.tres.import"));
	CHECK(watched.has("res://rah_unit_dep_c.tres.uid"));
	CHECK_FALSE(RAHLiveTestAccess::files_changed(watched));

	// Large dependency graphs (>512 paths) are not silently truncated: every path and its sidecars are watched.
	Vector<Ref<Resource>> many_refs;
	Array many_arr;
	for (int i = 0; i < 550; i++) {
		Ref<Resource> r;
		r.instantiate();
		r->set_path(vformat("res://rah_unit_many_%03d.tres", i));
		many_refs.push_back(r);
		many_arr.push_back(r);
	}
	Node *root_big = memnew(Node);
	root_big->set_name("RootBig");
	root_big->set_meta("deps", many_arr);
	Ref<PackedScene> scene_big;
	scene_big.instantiate();
	REQUIRE(scene_big->pack(root_big) == OK);
	scene_big->set_path("res://rah_unit_dep_big.tscn");
	memdelete(root_big);
	const HashMap<String, String> watched_big = RAHLiveTestAccess::watched("res://rah_unit_dep_big.tscn", Dictionary());
	CHECK(watched_big.has("res://rah_unit_many_000.tres"));
	CHECK(watched_big.has("res://rah_unit_many_549.tres"));
	CHECK(watched_big.has("res://rah_unit_many_549.tres.import"));
	CHECK(watched_big.has("res://rah_unit_many_549.tres.uid"));

	// Creating a previously absent sidecar or modifying a watched file flips _files_changed to true.
	const String temp_file = path_c;
	const String temp_import = temp_file + ".import";
	{
		Ref<FileAccess> f = FileAccess::open(temp_file, FileAccess::WRITE);
		REQUIRE(f.is_valid());
		f->store_string("initial");
	}
	if (FileAccess::exists(temp_import)) {
		DirAccess::remove_absolute(temp_import);
	}
	HashMap<String, String> local_watch;
	local_watch[temp_file] = FileAccess::get_sha256(temp_file);
	local_watch[temp_import] = "<absent>";
	CHECK_FALSE(RAHLiveTestAccess::files_changed(local_watch));
	{
		Ref<FileAccess> f = FileAccess::open(temp_import, FileAccess::WRITE);
		REQUIRE(f.is_valid());
		f->store_string("new-sidecar");
	}
	CHECK(RAHLiveTestAccess::files_changed(local_watch));
	DirAccess::remove_absolute(temp_import);
	CHECK_FALSE(RAHLiveTestAccess::files_changed(local_watch));
	{
		Ref<FileAccess> f = FileAccess::open(temp_file, FileAccess::WRITE);
		REQUIRE(f.is_valid());
		f->store_string("mutated");
	}
	CHECK(RAHLiveTestAccess::files_changed(local_watch));
	DirAccess::remove_absolute(temp_file);
	(void)path_b;
	(void)path_a;
}

TEST_CASE("[RAH] Live guard: merged commits force rolled_back=false across every rollback exit") {
	struct Faulty {
		static RAHRegistry *&target_reg() {
			static RAHRegistry *reg = nullptr;
			return reg;
		}
		static Variant merged_deferred(const Dictionary &) {
			RAHLive::note_commit();
			RAHLive::note_history_commit(1);
			RAHLiveTestAccess::set_deferred(*target_reg(), callable_mp_static(&Faulty::noop));
			Dictionary ok;
			ok["ok"] = true;
			return ok;
		}
		static Variant merged_save(const Dictionary &) {
			RAHLive::note_commit();
			RAHLive::note_history_commit(1);
			RAHLive::note_save();
			Dictionary ok;
			ok["ok"] = true;
			return ok;
		}
		static Variant merged_error(const Dictionary &) {
			RAHLive::note_commit();
			RAHLive::note_history_commit(1);
			Dictionary details;
			details["code"] = "conflict";
			return target_reg()->make_error("handler failed after merge", details);
		}
		static Variant merged_normal(const Dictionary &) {
			RAHLive::note_commit();
			RAHLive::note_history_commit(1);
			Dictionary ok;
			ok["ok"] = true;
			return ok;
		}
		static Variant global_only_deferred(const Dictionary &) {
			// A standalone global-history commit fires history_changed and GLOBAL_HISTORY's version_changed,
			// but leaves the current scene's UndoRedo untouched.
			RAHLive::note_commit();
			RAHLive::note_history_commit(EditorUndoRedoManager::GLOBAL_HISTORY);
			RAHLiveTestAccess::set_deferred(*target_reg(), callable_mp_static(&Faulty::noop));
			Dictionary ok;
			ok["ok"] = true;
			return ok;
		}
		static Variant clean_deferred(const Dictionary &) {
			RAHLiveTestAccess::set_deferred(*target_reg(), callable_mp_static(&Faulty::noop));
			Dictionary ok;
			ok["ok"] = true;
			return ok;
		}
		static void noop() {}
	};

	RAHRegistry registry(RAHRegistry::TestOnly{});
	Faulty::target_reg() = &registry;
	RAHLive::HistoryState already_unsaved;
	already_unsaved.exists = true;
	already_unsaved.version = 3;
	already_unsaved.undo = 1;
	already_unsaved.redo = 0;

	Dictionary descriptor;
	Dictionary schema;
	Dictionary props;
	Dictionary save_prop;
	save_prop["type"] = "boolean";
	props["save"] = save_prop;
	schema["properties"] = props;
	descriptor["input_schema"] = schema;

	Dictionary args;
	args["scene"] = "res://fake.tscn";
	args["type"] = "Node2D";

	RAHLiveTestAccess::set_test_track(true, already_unsaved, true);

	// 1. Merged edit + deferred guard -> rolled_back must be false.
	{
		Dictionary out = RAHLive::call(&registry, "node_add", args, true, callable_mp_static(&Faulty::merged_deferred), descriptor, Dictionary(), Dictionary());
		const Dictionary details = out["details"];
		CHECK(String(details["code"]) == "edit_failed");
		CHECK(String(details["reason"]) == "deferred");
		CHECK_FALSE(bool(details["rolled_back"]));
		CHECK(bool(details["merged"]));
	}
	// 2. Merged edit + disk_write guard -> rolled_back must be false.
	{
		Dictionary out = RAHLive::call(&registry, "node_add", args, true, callable_mp_static(&Faulty::merged_save), descriptor, Dictionary(), Dictionary());
		const Dictionary details = out["details"];
		CHECK(String(details["code"]) == "edit_failed");
		CHECK(String(details["reason"]) == "disk_write");
		CHECK_FALSE(bool(details["rolled_back"]));
		CHECK(bool(details["merged"]));
	}
	// 3. Merged edit + handler error -> rolled_back must be false, merged true.
	{
		Dictionary out = RAHLive::call(&registry, "node_add", args, true, callable_mp_static(&Faulty::merged_error), descriptor, Dictionary(), Dictionary());
		const Dictionary details = out["details"];
		CHECK(String(details["code"]) == "conflict");
		CHECK_FALSE(bool(details["rolled_back"]));
		CHECK(bool(details["merged"]));
	}
	// 4. Normal merge exit -> edit_failed/merged, rolled_back false, merged true.
	{
		Dictionary out = RAHLive::call(&registry, "node_add", args, true, callable_mp_static(&Faulty::merged_normal), descriptor, Dictionary(), Dictionary());
		const Dictionary details = out["details"];
		CHECK(String(details["code"]) == "edit_failed");
		CHECK(String(details["reason"]) == "merged");
		CHECK_FALSE(bool(details["rolled_back"]));
		CHECK(bool(details["merged"]));
	}
	// 5. Standalone global-history commit (scene untouched) -> NOT a scene merge; rolled_back stays true.
	{
		Dictionary out = RAHLive::call(&registry, "node_add", args, true, callable_mp_static(&Faulty::global_only_deferred), descriptor, Dictionary(), Dictionary());
		const Dictionary details = out["details"];
		CHECK(String(details["code"]) == "edit_failed");
		CHECK(String(details["reason"]) == "deferred");
		CHECK(bool(details["rolled_back"]));
		CHECK_FALSE(details.has("merged"));
	}
	// 6. Non-merged deferred guard (no commits) -> rolled_back is true.
	{
		Dictionary out = RAHLive::call(&registry, "node_add", args, true, callable_mp_static(&Faulty::clean_deferred), descriptor, Dictionary(), Dictionary());
		const Dictionary details = out["details"];
		CHECK(String(details["code"]) == "edit_failed");
		CHECK(String(details["reason"]) == "deferred");
		CHECK(bool(details["rolled_back"]));
		CHECK_FALSE(details.has("merged"));
	}

	// 7. Real UndoRedo signal check: a standalone global commit emits version_changed only on GLOBAL_HISTORY,
	// whereas a MERGE_ALL commit on the scene UndoRedo (including when clearing a live-owned redo branch)
	// emits version_changed on the scene history while keeping version and undo count unchanged.
	{
		UndoRedo *scene_ur = memnew(UndoRedo);
		UndoRedo *global_ur = memnew(UndoRedo);
		Node *target = memnew(Node);
		scene_ur->create_action("Edit", UndoRedo::MERGE_ALL);
		scene_ur->add_do_property(target, "name", "A");
		scene_ur->add_undo_property(target, "name", "Root");
		scene_ur->commit_action();

		const uint64_t ver_before = scene_ur->get_version();
		const int count_before = scene_ur->get_history_count();
		scene_ur->connect("version_changed", callable_mp_static(&RAHLive::note_history_commit).bind(1));
		global_ur->connect("version_changed", callable_mp_static(&RAHLive::note_history_commit).bind(int(EditorUndoRedoManager::GLOBAL_HISTORY)));

		// Standalone global commit leaves scene history untouched.
		RAHLiveTestAccess::clear_touched();
		global_ur->create_action("Global");
		global_ur->add_do_property(target, "name", "G");
		global_ur->add_undo_property(target, "name", "A");
		global_ur->commit_action();
		CHECK(RAHLiveTestAccess::touched(EditorUndoRedoManager::GLOBAL_HISTORY));
		CHECK_FALSE(RAHLiveTestAccess::touched(1));

		// Merged scene commit fires version_changed on scene history 1 with unchanged version and count.
		RAHLiveTestAccess::clear_touched();
		scene_ur->create_action("Edit", UndoRedo::MERGE_ALL);
		scene_ur->add_do_property(target, "name", "B");
		scene_ur->add_undo_property(target, "name", "A");
		scene_ur->commit_action();
		CHECK(RAHLiveTestAccess::touched(1));
		CHECK_FALSE(RAHLiveTestAccess::touched(EditorUndoRedoManager::GLOBAL_HISTORY));
		CHECK(scene_ur->get_version() == ver_before);
		CHECK(scene_ur->get_history_count() == count_before);

		// A merge that replaces an existing live-owned redo branch still classifies as "merged".
		scene_ur->create_action("LiveStep");
		scene_ur->add_do_property(target, "name", "C");
		scene_ur->add_undo_property(target, "name", "B");
		scene_ur->commit_action();
		REQUIRE(scene_ur->undo());
		RAHLive::HistoryState before_redo;
		before_redo.exists = true;
		before_redo.version = scene_ur->get_version();
		before_redo.undo = scene_ur->get_current_action() + 1;
		before_redo.redo = scene_ur->get_history_count() - before_redo.undo;
		REQUIRE(before_redo.redo == 1);

		RAHLiveTestAccess::clear_touched();
		scene_ur->create_action("Edit", UndoRedo::MERGE_ALL);
		scene_ur->add_do_property(target, "name", "D");
		scene_ur->add_undo_property(target, "name", "B");
		scene_ur->commit_action();
		RAHLive::HistoryState after_redo;
		after_redo.exists = true;
		after_redo.version = scene_ur->get_version();
		after_redo.undo = scene_ur->get_current_action() + 1;
		after_redo.redo = scene_ur->get_history_count() - after_redo.undo;
		CHECK(RAHLiveTestAccess::touched(1));
		CHECK(after_redo.redo == 0);
		CHECK(RAHLive::classify_commit(before_redo, after_redo, 1) == "merged");

		memdelete(target);
		memdelete(global_ur);
		memdelete(scene_ur);
	}

	Faulty::target_reg() = nullptr;
	RAHLiveTestAccess::set_test_track(false);
}

TEST_CASE("[RAH] Live forwarder: descriptors") {
	Tools tools;
	const Dictionary status = tools.registry.get_tool_descriptor("live_status");
	const Dictionary call = tools.registry.get_tool_descriptor("live_call");
	CHECK(bool(Dictionary(status["annotations"])["readOnlyHint"]));
	CHECK(bool(Dictionary(status["annotations"])["openWorldHint"]));
	CHECK_FALSE(bool(Dictionary(call["annotations"])["readOnlyHint"]));
	CHECK(bool(Dictionary(call["annotations"])["destructiveHint"]));
	CHECK(bool(Dictionary(call["annotations"])["openWorldHint"]));
	CHECK(Array(status["requires"]) == Array{ "network" });
	CHECK(Array(call["requires"]) == Array{ "network", "external_side_effects" });
	for (const Dictionary &descriptor : { status, call }) {
		CHECK(Array(descriptor["contexts"]) == Array{ "data", "gpu" });
	}
	CHECK(Array(Dictionary(call["input_schema"])["required"]) == Array{ "tool" });
	CHECK(Dictionary(Dictionary(call["input_schema"])["properties"]).has("call_id"));
	CHECK(Dictionary(Dictionary(status["input_schema"])["properties"]).has("call_id"));
}

TEST_CASE("[RAH] Live forwarder: the bridge must be a RAH editor of this release that speaks live mode") {
	const Dictionary version = Engine::get_singleton()->get_version_info();
	CHECK(RAHLiveToolsTestAccess::support(hello(true, true), version).is_empty());

	Dictionary problem = RAHLiveToolsTestAccess::support(Dictionary(), version);
	CHECK(problem["code"] == Variant("bridge_unavailable"));
	Dictionary detailed = hello(true, true);
	detailed["detail"] = "proof_failed";
	problem = RAHLiveToolsTestAccess::support(detailed, version);
	CHECK(problem["code"] == Variant("bridge_unavailable"));
	CHECK(problem["detail"] == Variant("proof_failed"));

	// Stock Redot: no RAH build, no live section. Never a request to /v1/live/*.
	problem = RAHLiveToolsTestAccess::support(hello(false, false), version);
	CHECK(problem["code"] == Variant("unsupported"));
	CHECK(problem["reason"] == Variant("stock_editor"));
	Dictionary error = RAHLiveToolsTestAccess::unsupported(problem);
	CHECK(code_of(error) == "unsupported");
	CHECK(reason_of(error) == "stock_editor");

	// A RAH editor whose bridge add-on predates live mode.
	problem = RAHLiveToolsTestAccess::support(hello(true, false), version);
	CHECK(problem["code"] == Variant("unsupported"));
	CHECK(problem["reason"] == Variant("bridge_version"));
	Dictionary future = hello(true, true);
	Dictionary live = future["live"];
	live["api"] = 2;
	problem = RAHLiveToolsTestAccess::support(future, version);
	CHECK(problem["reason"] == Variant("bridge_version"));
	live["api"] = "1";
	CHECK(RAHLiveToolsTestAccess::support(future, version)["reason"] == Variant("bridge_version"));

	// A different RAH build or patch series, and a different Redot release.
	Dictionary other = hello(true, true);
	Dictionary other_live = other["live"];
	other_live["rah_version"] = "0.0.0-other";
	problem = RAHLiveToolsTestAccess::support(other, version);
	CHECK(problem["code"] == Variant("version_mismatch"));
	CHECK(problem["reason"] == Variant("rah_version"));
	other_live["rah_version"] = RAH_VERSION;
	other_live["patch_series"] = "0000000000000000";
	CHECK(RAHLiveToolsTestAccess::support(other, version)["reason"] == Variant("rah_version"));
	Dictionary older = hello(true, true);
	Dictionary info = older["version_info"];
	info["major"] = int(info.get("major", 0)) + 1;
	problem = RAHLiveToolsTestAccess::support(older, version);
	CHECK(problem["code"] == Variant("version_mismatch"));
	CHECK(problem["reason"] == Variant("redot_version"));
}

TEST_CASE("[RAH] Live forwarder: every request carries the whole version contract") {
	const Dictionary version = Engine::get_singleton()->get_version_info();
	const Dictionary request = RAHLiveToolsTestAccess::versions(version);
	CHECK(Dictionary(request["version_info"]) == version);
	CHECK(int(request["live_api"]) == 1);
	CHECK(request["rah_version"] == Variant(String(RAH_VERSION)));
	CHECK(request["patch_series"] == Variant(String(RAH_PATCH_SERIES)));
	for (const String &key : { "major", "minor", "patch", "status", "hash" }) {
		INFO(key);
		CHECK(Dictionary(request["version_info"]).has(key));
	}
}

TEST_CASE("[RAH] Live forwarder: a refusal the editor answers keeps its own code") {
	Dictionary reply;
	reply["ok"] = false;
	reply["error"] = "the sandbox and this editor differ";
	Dictionary details;
	details["code"] = "version_mismatch";
	details["reason"] = "redot_version";
	reply["details"] = details;
	Dictionary error = RAHLiveToolsTestAccess::bridge_error(reply, String());
	CHECK(code_of(error) == "version_mismatch");
	CHECK(reason_of(error) == "redot_version");
	CHECK_FALSE(Dictionary(error["details"]).has("call_id"));
	error = RAHLiveToolsTestAccess::bridge_error(reply, "call-9");
	CHECK(Dictionary(error["details"])["call_id"] == Variant("call-9"));
	// A schema failure of the nested tool is a tool error, not a protocol one.
	Dictionary schema;
	schema["ok"] = false;
	schema["protocol_error"] = true;
	schema["error"] = "node_add: missing required argument 'type'";
	error = RAHLiveToolsTestAccess::bridge_error(schema, "call-10");
	CHECK(code_of(error) == "bad_argument");
	CHECK(reason_of(error) == "schema");
}

TEST_CASE("[RAH] Live forwarder: the outcome of a lost, refused or answered call") {
	// Nothing left this machine.
	Variant outcome = RAHLiveToolsTestAccess::outcome(Dictionary(), false, 0, "call-1");
	CHECK(code_of(outcome) == "bridge_unavailable");
	CHECK(Dictionary(Dictionary(outcome)["details"])["call_id"] == Variant("call-1"));
	// The request left and nothing came back: the edit may have happened.
	outcome = RAHLiveToolsTestAccess::outcome(Dictionary(), true, 0, "call-2");
	CHECK(code_of(outcome) == "unknown_outcome");
	CHECK(Dictionary(Dictionary(outcome)["details"])["call_id"] == Variant("call-2"));
	CHECK(Dictionary(Dictionary(outcome)["details"])["reconcile"] == Variant("live_status"));
	outcome = RAHLiveToolsTestAccess::outcome(Dictionary(), true, 200, "call-3");
	CHECK(code_of(outcome) == "unknown_outcome");
	// An HTTP refusal means the call did not run.
	for (const int status : { 401, 403, 404, 413, 503 }) {
		outcome = RAHLiveToolsTestAccess::outcome(Dictionary(), true, status, "call-4");
		CHECK(code_of(outcome) == "bridge_unavailable");
		CHECK(reason_of(outcome) == "not_applied");
	}
	// An answer that is not a live envelope may hide a run call.
	Dictionary odd;
	odd["fine"] = true;
	outcome = RAHLiveToolsTestAccess::outcome(odd, true, 200, "call-5");
	CHECK(code_of(outcome) == "unknown_outcome");

	Dictionary success;
	success["ok"] = true;
	Dictionary result;
	result["node"] = "Label";
	result["path"] = String("C") + ":/someone/project";
	success["result"] = result;
	Dictionary live;
	live["changed"] = true;
	success["live"] = live;
	success["log"] = Array{ "private" };
	outcome = RAHLiveToolsTestAccess::outcome(success, true, 200, "call-6");
	REQUIRE(outcome.get_type() == Variant::DICTIONARY);
	const Dictionary reply = outcome;
	CHECK(reply["call_id"] == Variant("call-6"));
	CHECK(Dictionary(reply["result"])["node"] == Variant("Label"));
	CHECK(String(Dictionary(reply["result"])["path"]).contains("<absolute path>"));
	CHECK(bool(Dictionary(reply["live"])["changed"]));
	CHECK_FALSE(reply.has("log"));

	Dictionary failure;
	failure["ok"] = false;
	failure["error"] = "node not found";
	Dictionary details;
	details["code"] = "not_found";
	details["reason"] = "node";
	failure["details"] = details;
	outcome = RAHLiveToolsTestAccess::outcome(failure, true, 200, "call-7");
	CHECK(code_of(outcome) == "not_found");
	CHECK(reason_of(outcome) == "node");
	CHECK(Dictionary(Dictionary(outcome)["details"])["call_id"] == Variant("call-7"));
	// A nested schema failure is a tool error, never a JSON-RPC one.
	Dictionary schema;
	schema["ok"] = false;
	schema["protocol_error"] = true;
	schema["error"] = "node_add: missing required argument 'type'";
	outcome = RAHLiveToolsTestAccess::outcome(schema, true, 200, "call-8");
	CHECK(code_of(outcome) == "bad_argument");
	CHECK(reason_of(outcome) == "schema");
}

TEST_CASE("[RAH] Live forwarder: call ids and arguments are checked before any request") {
	CHECK(RAHLiveToolsTestAccess::call_id("live-0123456789abcdef"));
	CHECK(RAHLiveToolsTestAccess::call_id("A_b-9"));
	CHECK_FALSE(RAHLiveToolsTestAccess::call_id(""));
	CHECK_FALSE(RAHLiveToolsTestAccess::call_id("has space"));
	CHECK_FALSE(RAHLiveToolsTestAccess::call_id(String("x").repeat(65)));
	CHECK_FALSE(RAHLiveToolsTestAccess::call_id(5));
	Dictionary args;
	args["tool"] = "file_move";
	Dictionary reply = RAHLiveToolsTestAccess::call(args);
	CHECK(code_of(reply) == "unsupported");
	CHECK(reason_of(reply) == "files");
	args["tool"] = "host_info";
	reply = RAHLiveToolsTestAccess::call(args);
	CHECK(reason_of(reply) == "not_live");
	args["tool"] = "node_add";
	args["call_id"] = "bad id";
	reply = RAHLiveToolsTestAccess::call(args);
	CHECK(code_of(reply) == "bad_argument");
	args["call_id"] = "ok-id";
	args["arguments"] = "not an object";
	reply = RAHLiveToolsTestAccess::call(args);
	CHECK(code_of(reply) == "bad_argument");
	// No bridge is running in a unit test: nothing was sent.
	args["arguments"] = Dictionary();
	reply = RAHLiveToolsTestAccess::call(args);
	CHECK(code_of(reply) == "bridge_unavailable");
	Dictionary big;
	big["text"] = String("x").repeat(300 * 1024);
	args["arguments"] = big;
	reply = RAHLiveToolsTestAccess::call(args);
	CHECK(code_of(reply) == "bad_argument");
	CHECK(reason_of(reply) == "too_large");
}

} // namespace TestRAHLive
