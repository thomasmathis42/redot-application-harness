/**************************************************************************/
/*  test_rah_jobs.h                                                       */
/**************************************************************************/
/*  Redot Application Harness (RAH). MIT License. See LICENSE.            */
/**************************************************************************/

#pragma once

#include "test_rah_registry.h"
#include "test_rah_log_capture.h"
#include "test_rah_transactions.h"
#include "core/object/message_queue.h"
#include "modules/gdscript/gdscript.h"
#include "scene/main/node.h"

struct RAHJobsTestAccess {
	static void start(RAHRegistry &p_registry, const String &p_id) { p_registry._start_job(p_id); }
	static void complete(RAHRegistry &p_registry, const String &p_id, const Variant &p_result) { p_registry._complete_job(p_result, p_id); }
	static Ref<RAHCallContext> context(RAHRegistry &p_registry, const String &p_id) { return p_registry.jobs[p_id].context; }
	static void remove_entry(RAHRegistry &p_registry, const String &p_name) {
		p_registry.tools.erase(p_name);
		p_registry.order.erase(p_name);
	}
	static void seed_suspended_write(RAHRegistry &p_registry, const String &p_id) {
		p_registry.jobs[p_id].write = false; // begin is seeded; dispatch the real script.
		p_registry.jobs[p_id].transaction_open = true;
	}
	// The unit runner has no EditorNode/filesystem; the integration gate exercises
	// real begin(). Here seed its existing store/baseline before exercising finish().
	static void arm_write(RAHRegistry &p_registry, const String &p_id) {
		p_registry.jobs[p_id].begun = true;
		p_registry.jobs[p_id].write = true;
		p_registry.jobs[p_id].transaction_open = true;
	}
};

namespace TestRAHJobs {

Dictionary args(const String &p_id) {
	Dictionary result;
	result["job"] = p_id;
	return result;
}

String launch(RAHRegistry &p_registry, TestRAHRegistry::Handler &p_handler, const String &p_name = "sample_job", bool p_read = true) {
	Dictionary d = TestRAHRegistry::descriptor();
	d["name"] = p_name;
	d["long_running"] = true;
	Dictionary annotations;
	annotations["readOnlyHint"] = p_read;
	d["annotations"] = annotations;
	CHECK(p_registry.register_core_tool(d, callable_mp(&p_handler, &TestRAHRegistry::Handler::invoke)) == OK);
	const Dictionary call = p_registry.call_tool(p_name, Dictionary());
	CHECK(bool(call["ok"]));
	return Dictionary(call["result"])["job"];
}

TEST_CASE("[RAH] Jobs acknowledge before dispatch and keep status result and terminal state") {
	MessageQueue queue;
	RAHRegistry registry;
	RAHCoreTools core;
	core.register_tools(&registry);
	TestRAHRegistry::Handler handler;
	Dictionary result;
	result["done"] = true;
	handler.result = result;
	const String id = launch(registry, handler);
	CHECK(handler.calls == 0);
	Dictionary status = registry.job_status(args(id));
	CHECK(status["tool"] == Variant("sample_job"));
	CHECK(status["state"] == Variant("running"));
	CHECK(double(status["progress"]) == 0.0);
	CHECK(double(status["started"]) > 0);
	CHECK(status["finished"].get_type() == Variant::NIL);
	const Dictionary early = registry.call_tool("job_result", args(id));
	CHECK_FALSE(bool(early["ok"]));
	CHECK(Dictionary(early["details"])["code"] == Variant("busy"));
	RAHJobsTestAccess::start(registry, id);
	CHECK(handler.calls == 1);
	status = registry.job_status(args(id));
	CHECK(status["state"] == Variant("done"));
	CHECK(double(status["progress"]) == 1.0);
	CHECK(double(status["finished"]) >= double(status["started"]));
	CHECK(registry.job_result(args(id)) == Variant(result));
	CHECK(registry.job_list(Dictionary()).size() == 1);
	CHECK(registry.job_cancel(args(id))["state"] == Variant("done"));
	CHECK_FALSE(RAHJobsTestAccess::context(registry, id)->is_cancelled());
	RAHJobsTestAccess::start(registry, id);
	CHECK(handler.calls == 1);
	RAHJobsTestAccess::complete(registry, id, Variant());
	CHECK(registry.job_result(args(id)) == Variant(result));
	RAHRegistry restarted(RAHRegistry::TestOnly{});
	CHECK(Dictionary(restarted.job_status(args(id))["details"])["code"] == Variant("not_found"));
}

TEST_CASE("[RAH] Job acknowledgement schemas describe the id and declared schemas validate the final result") {
	MessageQueue queue;
	RAHRegistry registry;
	TestRAHRegistry::Handler handler;
	Dictionary d = TestRAHRegistry::descriptor();
	d["long_running"] = true;
	Dictionary annotations;
	annotations["readOnlyHint"] = true;
	d["annotations"] = annotations;
	Dictionary properties;
	properties["done"] = TestRAHRegistry::schema("boolean");
	Dictionary output = TestRAHRegistry::schema("object");
	output["properties"] = properties;
	output["required"] = Array{ "done" };
	d["output_schema"] = output;
	CHECK(registry.register_core_tool(d, callable_mp(&handler, &TestRAHRegistry::Handler::invoke)) == OK);
	const Dictionary acknowledgement = registry.call_tool("sample_tool", Dictionary())["result"];
	const Dictionary advertised = Dictionary(registry.get_mcp_tool_list()[0])["outputSchema"];
	CHECK(RAHRegistry::validate_value(acknowledgement, advertised, "").is_empty());
	CHECK_FALSE(RAHRegistry::validate_value(Dictionary(), advertised, "").is_empty());
	Dictionary result;
	result["done"] = true;
	handler.result = result;
	const String id = acknowledgement["job"];
	RAHJobsTestAccess::start(registry, id);
	CHECK(registry.job_status(args(id))["state"] == Variant("done"));
	CHECK(registry.job_result(args(id)) == Variant(result));
	handler.result = Dictionary();
	const String failed = Dictionary(registry.call_tool("sample_tool", Dictionary())["result"])["job"];
	RAHJobsTestAccess::start(registry, failed);
	CHECK(registry.job_status(args(failed))["state"] == Variant("failed"));
	CHECK(RAHRegistry::is_error(registry.job_result(args(failed))));
}

TEST_CASE("[RAH] Coroutine jobs report progress and cancel only when the handler returns") {
	MessageQueue queue;
	RAHRegistry registry;
	RAHCoreTools core;
	core.register_tools(&registry);
	TestRAHRegistry::Handler handler;
	Ref<GDScriptFunctionState> state;
	state.instantiate();
	handler.result = state;
	const String id = launch(registry, handler);
	RAHJobsTestAccess::start(registry, id);
	CHECK(registry.job_status(args(id))["state"] == Variant("running"));
	Ref<RAHCallContext> ctx = RAHJobsTestAccess::context(registry, id);
	ctx->report_progress(0.25, "Working");
	const Dictionary status = registry.call_tool("job_status", args(id))["result"];
	CHECK(double(status["progress"]) == 0.25);
	CHECK(status["message"] == Variant("Working"));
	ctx->report_progress(-1, "lower");
	CHECK(ctx->get_progress() == 0.0);
	ctx->report_progress(2, "upper");
	CHECK(ctx->get_progress() == 1.0);
	ctx->report_progress(0.25, "Working");
	CHECK(bool(registry.call_tool("job_cancel", args(id))["ok"]));
	CHECK(ctx->is_cancelled());
	CHECK(registry.job_status(args(id))["state"] == Variant("running"));
	Dictionary result;
	result["cancelled"] = true;
	CHECK(state->emit_signal("completed", result) == OK);
	CHECK(registry.job_status(args(id))["state"] == Variant("cancelled"));
	CHECK(registry.call_tool("job_result", args(id))["result"] == Variant(result));
	CHECK(double(registry.job_status(args(id))["progress"]) == 0.25);
	const String next = Dictionary(registry.call_tool("sample_job", Dictionary())["result"])["job"];
	CHECK(next != id);
	registry.job_cancel(args(next)); // Cancellation before dispatch also reaches the context.
	CHECK(RAHJobsTestAccess::context(registry, next)->is_cancelled());
	RAHJobsTestAccess::complete(registry, next, result);
	CHECK(registry.job_status(args(next))["state"] == Variant("cancelled"));
}

TEST_CASE("[RAH] Job failures retain errors and logs across intervening calls") {
	MessageQueue queue;
	RAHRegistry registry;
	RAHCoreTools core;
	core.register_tools(&registry);
	TestRAHRegistry::Handler handler;
	Ref<GDScriptFunctionState> state;
	state.instantiate();
	handler.result = state;
	RAHLogCapture *capture = RAHLogCapture::create_singleton();
	const String id = launch(registry, handler);
	RAHJobsTestAccess::start(registry, id);
	RAHLogCaptureTestAccess::write(*capture, true, "%s", "WARNING: job warning");
	CHECK(bool(registry.call_tool("job_status", args(id))["ok"]));
	RAHLogCaptureTestAccess::write(*capture, true, "%s", "ERROR: job failure");
	CHECK(state->emit_signal("completed", Variant()) == OK);
	CHECK(registry.job_status(args(id))["state"] == Variant("failed"));
	const Dictionary failure = registry.call_tool("job_result", args(id));
	CHECK_FALSE(bool(failure["ok"]));
	CHECK(String(failure["error"]).contains("job handler returned no result"));
	CHECK(Array(failure["log"]).size() == 2);
	// A dictionary return still succeeds with logged errors, like a sync call.
	const String second = Dictionary(registry.call_tool("sample_job", Dictionary())["result"])["job"];
	RAHJobsTestAccess::start(registry, second);
	RAHLogCaptureTestAccess::write(*capture, true, "%s", "ERROR: retained diagnostic");
	CHECK(state->emit_signal("completed", Dictionary()) == OK);
	CHECK(registry.job_status(args(second))["state"] == Variant("done"));
	CHECK(Array(registry.call_tool("job_result", args(second))["log"]).size() == 1);
	const String third = Dictionary(registry.call_tool("sample_job", Dictionary())["result"])["job"];
	RAHJobsTestAccess::start(registry, third);
	Dictionary details;
	details["code"] = "refused";
	CHECK(state->emit_signal("completed", registry.make_error("refusal", details)) == OK);
	CHECK(Dictionary(registry.call_tool("job_result", args(third))["details"])["code"] == Variant("refused"));
}

TEST_CASE("[RAH] Job core schemas are strict and unknown ids return not_found") {
	MessageQueue queue;
	RAHRegistry registry;
	RAHCoreTools core;
	core.register_tools(&registry);
	for (const String &name : { "job_status", "job_result", "job_cancel" }) {
		CHECK(Dictionary(registry.call_tool(name, args("absent"))["details"])["code"] == Variant("not_found"));
		CHECK(bool(registry.call_tool(name, Dictionary())["protocol_error"]));
		Dictionary wrong = args("absent");
		wrong["extra"] = true;
		CHECK(bool(registry.call_tool(name, wrong)["protocol_error"]));
		wrong["job"] = 1;
		wrong.erase("extra");
		CHECK(bool(registry.call_tool(name, wrong)["protocol_error"]));
	}
	CHECK(bool(registry.call_tool("job_list", args("extra"))["protocol_error"]));
	CHECK(Array(registry.call_tool("job_list", Dictionary())["result"]).is_empty());
}

TEST_CASE("[RAH] Read jobs do not lock writes and write jobs reserve until completion") {
	MessageQueue queue;
	RAHRegistry registry;
	TestRAHRegistry::Handler handler;
	Ref<GDScriptFunctionState> state;
	state.instantiate();
	handler.result = state;
	const String read = launch(registry, handler);
	Dictionary write = TestRAHRegistry::descriptor();
	CHECK(registry.register_core_tool(write, callable_mp(&handler, &TestRAHRegistry::Handler::with_context)) == OK);
	CHECK(bool(registry.call_tool("sample_tool", Dictionary())["ok"]));
	const String id = launch(registry, handler, "sample_write", false);
	Dictionary run = TestRAHRegistry::descriptor();
	run["name"] = "game_run";
	run.erase("addon_id");
	Dictionary hints;
	hints["readOnlyHint"] = true;
	run["annotations"] = hints;
	CHECK(registry.register_core_tool(run, callable_mp(&handler, &TestRAHRegistry::Handler::invoke)) == OK);
	CHECK(Dictionary(registry.call_tool("game_run", Dictionary())["details"])["code"] == Variant("busy"));
	const Dictionary busy = registry.call_tool("sample_tool", Dictionary());
	CHECK(Dictionary(busy["details"])["code"] == Variant("busy"));
	CHECK(Dictionary(busy["details"])["job"] == Variant(id));
	CHECK(Dictionary(registry.call_tool("sample_write", Dictionary())["details"])["code"] == Variant("busy"));
	RAHJobsTestAccess::start(registry, id);
	CHECK(Dictionary(registry.call_tool("sample_tool", Dictionary())["details"])["code"] == Variant("busy"));
	CHECK(Dictionary(registry.call_tool("game_run", Dictionary())["details"])["code"] == Variant("busy"));
	registry.job_cancel(args(id));
	CHECK(Dictionary(registry.call_tool("sample_tool", Dictionary())["details"])["code"] == Variant("busy"));
	CHECK(state->emit_signal("completed", Dictionary()) == OK);
	CHECK(bool(registry.call_tool("sample_tool", Dictionary())["ok"]));
	RAHJobsTestAccess::complete(registry, read, Dictionary());
}

TEST_CASE("[RAH] Force cancellation and job results are safe during a pending game run") {
	MessageQueue queue;
	RAHRegistry registry;
	RAHCoreTools core;
	core.register_tools(&registry);
	RAHLogCapture *capture = RAHLogCapture::create_singleton();
	TestRAHRegistry::Handler handler;
	Ref<GDScriptFunctionState> state;
	state.instantiate();
	handler.result = state;
	const String id = launch(registry, handler);
	RAHJobsTestAccess::start(registry, id);
	TestRAHRegistry::Handler game;
	game.registry = &registry;
	game.defer = true;
	Dictionary run = TestRAHRegistry::descriptor();
	run["name"] = "game_run";
	run.erase("addon_id");
	Dictionary hints;
	hints["readOnlyHint"] = true;
	run["annotations"] = hints;
	CHECK(registry.register_core_tool(run, callable_mp(&game, &TestRAHRegistry::Handler::invoke)) == OK);
	CHECK(bool(registry.call_tool("game_run", Dictionary())["deferred"]));
	RAHLogCaptureTestAccess::write(*capture, true, "%s", "WARNING: run window");
	Dictionary force = args(id);
	force["force"] = true;
	CHECK(registry.accepts_during_run("job_cancel"));
	CHECK(registry.accepts_during_run("job_result"));
	CHECK(Dictionary(registry.call_tool("job_cancel", force)["result"])["state"] == Variant("cancelled"));
	CHECK(Dictionary(registry.call_tool("job_result", args(id))["details"])["code"] == Variant("cancelled"));
	CHECK(registry.has_deferred());
	CHECK(state->emit_signal("completed", Dictionary()) == OK);
	const Dictionary completed = registry.complete_deferred();
	CHECK(bool(completed["ok"]));
	CHECK(Array(completed["log"]).size() == 1);
	CHECK(registry.job_status(args(id))["state"] == Variant("cancelled"));
}

TEST_CASE("[RAH] A failed write job begin releases its reservation without running the handler") {
	MessageQueue queue;
	RAHRegistry registry;
	RAHWriteTools pipeline;
	TestRAHRegistry::Handler handler;
	registry.set_write_pipeline(&pipeline);
	const String id = launch(registry, handler, "sample_write", false);
	RAHJobsTestAccess::start(registry, id);
	CHECK(handler.calls == 0);
	CHECK(registry.job_status(args(id))["state"] == Variant("failed"));
	CHECK(Dictionary(Dictionary(registry.job_result(args(id)))["details"])["code"] == Variant("busy"));
	CHECK(RAHWriteToolsTestAccess::store(pipeline).get_log().is_empty());
	CHECK(bool(registry.call_tool("sample_write", Dictionary())["ok"]));
}

TEST_CASE("[RAH] Write jobs use one existing transaction despite partial writes and history reads") {
	TestRAHTransactions::Workspace workspace;
	MessageQueue queue;
	RAHRegistry registry;
	RAHWriteTools pipeline;
	TestRAHRegistry::Handler handler;
	RAHTransactionStore &store = RAHWriteToolsTestAccess::store(pipeline);
	CHECK(store.open(workspace.state()) == OK);
	Dictionary before;
	CHECK(store.begin("sample_write", before) == OK);
	RAHWriteToolsTestAccess::before(pipeline, before);
	CHECK(RAHWriteToolsTestAccess::baseline(pipeline) == OK);
	const String id = launch(registry, handler, "sample_write", false);
	registry.set_write_pipeline(&pipeline);
	RAHJobsTestAccess::arm_write(registry, id);
	workspace.write("res://job.txt", "partial");
	CHECK(Array(RAHWriteToolsTestAccess::list(pipeline)["transactions"]).is_empty());
	CHECK(store.get_log().is_empty());
	workspace.write("res://job.txt", "complete");
	RAHJobsTestAccess::complete(registry, id, Dictionary());
	CHECK(registry.job_status(args(id))["state"] == Variant("done"));
	const Dictionary result = registry.job_result(args(id));
	CHECK(Dictionary(result["transaction"])["changed"] == Variant(Array{ "res://job.txt" }));
	CHECK(store.get_log().size() == 1);
	CHECK(Dictionary(store.get_log()[0])["tool"] == Variant("sample_write"));
	CHECK(store.restore(Dictionary(store.get_log()[0])["changes"]) == OK);
	CHECK_FALSE(FileAccess::exists("res://job.txt"));
}

TEST_CASE("[RAH] Queued add-on jobs revalidate enable registration and denial before dispatch") {
	TestRAHRegistry::AddonProject project;
	MessageQueue queue;
	RAHRegistry registry;
	TestRAHRegistry::Handler handler;
	Dictionary d = TestRAHRegistry::descriptor();
	d["long_running"] = true;
	d["requires"] = Array{ "network" };
	REQUIRE(registry.register_tool(d, callable_mp(&handler, &TestRAHRegistry::Handler::invoke)) == OK);
	for (const String &reason : { "not_enabled", "denied", "not_found", "owner_unregistered" }) {
		CHECK_FALSE(RAHRegistry::is_error(registry.set_addons_enabled(Array{ "sample" }, true)));
		const String id = Dictionary(registry.call_tool("sample_tool", Dictionary())["result"])["job"];
		const String previous = OS::get_singleton()->get_environment("RAH_DENY");
		if (reason == "not_enabled") { registry.set_addons_enabled(Array{ "sample" }, false); }
		if (reason == "denied") { OS::get_singleton()->set_environment("RAH_DENY", "network"); }
		if (reason == "not_found") { RAHJobsTestAccess::remove_entry(registry, "sample_tool"); }
		if (reason == "owner_unregistered") { registry.unregister_tools("sample"); }
		RAHJobsTestAccess::start(registry, id);
		OS::get_singleton()->set_environment("RAH_DENY", previous);
		CHECK(registry.job_status(args(id))["state"] == Variant("failed"));
		CHECK(Dictionary(Dictionary(registry.job_result(args(id)))["details"])["code"] == Variant(reason));
		CHECK(handler.calls == 0);
		// A new write can reserve the released lock.
		if (reason != "owner_unregistered") {
			if (reason == "not_found") { CHECK(registry.register_tool(d, callable_mp(&handler, &TestRAHRegistry::Handler::invoke)) == OK); }
			CHECK_FALSE(RAHRegistry::is_error(registry.set_addons_enabled(Array{ "sample" }, true)));
			const Dictionary next = registry.call_tool("sample_tool", Dictionary());
			CHECK(bool(next["ok"]));
			Dictionary force = args(Dictionary(next["result"])["job"]);
			force["force"] = true;
			registry.job_cancel(force);
		}
	}
}

TEST_CASE("[RAH] Overlapping job logs are window diagnostics and never decide handler success") {
	MessageQueue queue;
	RAHRegistry registry;
	RAHCoreTools core;
	core.register_tools(&registry);
	TestRAHRegistry::Handler handler;
	Ref<GDScriptFunctionState> state;
	state.instantiate();
	handler.result = state;
	RAHLogCapture *capture = RAHLogCapture::create_singleton();
	const String first = launch(registry, handler);
	const String second = Dictionary(registry.call_tool("sample_job", Dictionary())["result"])["job"];
	const String third = Dictionary(registry.call_tool("sample_job", Dictionary())["result"])["job"];
	for (const String &id : { first, second, third }) {
		state.instantiate();
		handler.result = state;
		// A real invocation returns its own state; each test window needs one too.
		RAHJobsTestAccess::start(registry, id);
	}
	for (int i = 0; i < 600; i++) { RAHLogCaptureTestAccess::write(*capture, false, "%s", "unrelated output"); }
	RAHLogCaptureTestAccess::write(*capture, true, "%s", "ERROR: unrelated error beyond the budget");
	RAHJobsTestAccess::complete(registry, first, Dictionary());
	RAHJobsTestAccess::complete(registry, second, Variant());
	RAHJobsTestAccess::complete(registry, third, 7);
	CHECK(registry.job_status(args(first))["state"] == Variant("done"));
	CHECK(registry.job_status(args(second))["state"] == Variant("failed"));
	CHECK(registry.job_status(args(third))["state"] == Variant("failed"));
	for (const String &id : { first, second }) {
		const Dictionary output = registry.call_tool("job_result", args(id));
		CHECK(Array(output["log"]).size() == 500);
		CHECK(output["log_scope"] == Variant("window, not attributed"));
	}
	CHECK(String(Dictionary(registry.job_result(args(second)))["message"]) == "job handler returned no result");
}

TEST_CASE("[RAH] Real suspended script write jobs roll back on unregister free force and shutdown") {
	for (const String &mode : { "unregister", "free", "force", "shutdown", "destructor", "nested", "self_unregister", "self_force", "advanced", "advanced_free" }) {
		TestRAHTransactions::Workspace workspace;
		MessageQueue queue;
		const Variant previous = ProjectSettings::get_singleton()->get_setting("editor_plugins/enabled", Variant());
		ProjectSettings::get_singleton()->set_setting("editor_plugins/enabled", PackedStringArray{ "res://addons/sample/plugin.cfg" });
		REQUIRE(DirAccess::make_dir_recursive_absolute("res://addons/sample") == OK);
		for (const String &name : { "Node", "FileAccess" }) {
			if (!GDScriptLanguage::get_singleton()->get_global_map().has(name)) {
				Ref<GDScriptNativeClass> type = memnew(GDScriptNativeClass(name));
				GDScriptLanguage::get_singleton()->add_global_constant(name, type);
			}
		}
		Ref<GDScript> script;
		script.instantiate();
		script->set_path("res://addons/sample/suspended_" + mode + ".gd");
		const String self_abort = mode == "self_unregister" ? "\tregistry.unregister_tools(\"sample\")\n" : mode == "self_force" ? "\tregistry.call_tool(\"job_cancel\", {\"job\": job, \"force\": true})\n" : "";
		const String wait = mode == "nested" ? "\tawait child()\n" : mode.begins_with("advanced") ? "\tawait wake\n\tawait wake\n" : "\tawait wake\n";
		script->set_source_code("@tool\nextends Node\nsignal wake\nvar registry\nvar job\nfunc child():\n\tawait wake\n\tvar file = FileAccess.open(\"res://child_late.txt\", FileAccess.WRITE)\n\tfile.store_string(\"old child\")\n\tfile.close()\nfunc invoke(_args, ctx):\n\tvar file = FileAccess.open(\"res://job.txt\", FileAccess.WRITE)\n\tfile.store_string(\"partial\")\n\tfile.close()\n\tctx.report_progress(0.25, \"suspended\")\n" + self_abort + "\tfile = FileAccess.open(\"res://segment.txt\", FileAccess.WRITE)\n\tfile.store_string(\"same segment\")\n\tfile.close()\n" + wait + "\tfile = FileAccess.open(\"res://old_late.txt\", FileAccess.WRITE)\n\tfile.store_string(\"old continuation\")\n\tfile.close()\n\treturn {\"late\": true}\n");
		REQUIRE(script->reload() == OK);
		Node *owner = memnew(Node);
		owner->set_script(script);
		RAHWriteTools pipeline;
		RAHRegistry *registry = memnew(RAHRegistry);
		RAHCoreTools core;
		core.register_tools(registry);
		Dictionary d = TestRAHRegistry::descriptor();
		d["long_running"] = true;
		REQUIRE(registry->register_tool(d, Callable(owner, "invoke")) == OK);
		CHECK_FALSE(RAHRegistry::is_error(registry->set_addons_enabled(Array{ "sample" }, true)));
		const String id = Dictionary(registry->call_tool("sample_tool", Dictionary())["result"])["job"];
		RAHTransactionStore &store = RAHWriteToolsTestAccess::store(pipeline);
		REQUIRE(store.open(workspace.state()) == OK);
		Dictionary before;
		REQUIRE(store.begin("sample_tool", before) == OK);
		RAHWriteToolsTestAccess::before(pipeline, before);
		REQUIRE(RAHWriteToolsTestAccess::baseline(pipeline) == OK);
		registry->set_write_pipeline(&pipeline);
		RAHJobsTestAccess::seed_suspended_write(*registry, id);
		owner->set("registry", registry);
		owner->set("job", id);
		RAHJobsTestAccess::start(*registry, id);
		const bool self = mode.begins_with("self_");
		if (!self) { CHECK(registry->job_status(args(id))["state"] == Variant("running")); }
		if (!self) { CHECK(FileAccess::get_file_as_string("res://job.txt") == "partial"); }
		// Disabling a group leaves a running job and its status/result controls intact.
		registry->set_addons_enabled(Array{ "sample" }, false);
		if (!self) { CHECK(Dictionary(registry->call_tool("job_status", args(id))["result"])["state"] == Variant("running")); }
		if (mode.begins_with("advanced")) {
			CHECK(owner->emit_signal("wake") == OK); // Advance beyond RAH's first state.
			registry->unregister_tools("sample");
			queue.flush();
		}
		if (mode == "unregister" || mode == "nested") { registry->unregister_tools("sample"); }
		if (mode == "free") { memdelete(owner); owner = nullptr; registry->poll_jobs(); }
		if (mode == "force") {
			Dictionary force = args(id);
			force["force"] = true;
			CHECK(bool(registry->call_tool("job_cancel", force)["ok"]));
		}
		if (mode == "shutdown") { registry->shutdown_jobs(); registry->shutdown_jobs(); }
		if (mode == "destructor") { memdelete(registry); registry = nullptr; }
		queue.flush(); // Unverified chains settle after any active segment returns.
		if (registry) { registry->poll_jobs(); }
		CHECK_FALSE(FileAccess::exists("res://job.txt"));
		Dictionary after;
		CHECK(store.scan(after, true) == OK);
		CHECK(after == before);
		CHECK(store.get_log().is_empty());
		if (!registry && owner) {
			// Also exercise a real late completion after registry destruction.
			CHECK(owner->emit_signal("wake") == OK);
			CHECK_FALSE(FileAccess::exists("res://old_late.txt"));
		}
		if (registry) {
			CHECK(registry->job_status(args(id))["state"] == Variant((mode == "force" || mode == "self_force") ? "cancelled" : "failed"));
			const Dictionary output = registry->call_tool("job_result", args(id));
			CHECK(Dictionary(output["details"])["code"] == Variant((mode == "force" || mode == "self_force") ? "cancelled" : "owner_unregistered"));
			if (mode.begins_with("advanced")) {
				REQUIRE(registry->job_status(args(id)).has("quarantine"));
				TestRAHRegistry::Handler blocked;
				Dictionary probe = TestRAHRegistry::descriptor();
				probe["name"] = "quarantine_write";
				probe.erase("addon_id");
				REQUIRE(registry->register_core_tool(probe, callable_mp(&blocked, &TestRAHRegistry::Handler::invoke)) == OK);
				const Dictionary busy = registry->call_tool("quarantine_write", Dictionary());
				CHECK(Dictionary(busy["details"])["job"] == Variant(id));
				CHECK(Dictionary(busy["details"])["quarantine"] == Variant(true));
				CHECK_FALSE(String(Dictionary(busy["details"])["reason"]).is_empty());
				if (mode == "advanced_free") { memdelete(owner); owner = nullptr; }
				else { CHECK(owner->emit_signal("wake") == OK); }
			}
			registry->poll_jobs();
			CHECK_FALSE(registry->job_status(args(id)).has("quarantine"));
			if (mode == "advanced") {
				CHECK(FileAccess::get_file_as_string("res://old_late.txt") == "old continuation");
				const Array external = RAHWriteToolsTestAccess::list(pipeline)["transactions"];
				REQUIRE(external.size() == 1);
				CHECK(Dictionary(external[0])["tool"] == Variant("external"));
			}
			const int previous_transactions = store.get_log().size();
			// Begin a second job before waking the aborted writer. Its transaction
			// must contain only its own bytes and restore the exact prior snapshot.
			TestRAHRegistry::Handler next;
			registry->set_write_pipeline(nullptr);
			const String second = launch(*registry, next, "sample_second_write", false);
			registry->set_write_pipeline(&pipeline);
			Dictionary second_before;
			REQUIRE(store.begin("sample_second_write", second_before) == OK);
			RAHWriteToolsTestAccess::before(pipeline, second_before);
			REQUIRE(RAHWriteToolsTestAccess::baseline(pipeline) == OK);
			RAHJobsTestAccess::arm_write(*registry, second);
			workspace.write("res://second.txt", "second bytes");
			if (owner) { CHECK(owner->emit_signal("wake") == OK); }
			if (mode != "advanced") { CHECK_FALSE(FileAccess::exists("res://old_late.txt")); }
			CHECK_FALSE(FileAccess::exists("res://child_late.txt"));
			RAHJobsTestAccess::complete(*registry, second, Dictionary());
			const Dictionary second_result = registry->job_result(args(second));
			CHECK(Dictionary(second_result["transaction"])["changed"] == Variant(Array{ "res://second.txt" }));
			REQUIRE(store.get_log().size() == previous_transactions + 1);
			CHECK(store.restore(Dictionary(store.get_log()[previous_transactions])["changes"]) == OK);
			Dictionary reverted;
			CHECK(store.scan(reverted, true) == OK);
			CHECK(reverted == second_before);
			CHECK(registry->call_tool("job_result", args(id))["details"] == output["details"]);
			// Reservation is free: a read-only game_run dispatches, and another write
			// reaches begin (which is busy without an EditorNode), not the job lock.
			TestRAHRegistry::Handler handler;
			d = TestRAHRegistry::descriptor();
			d["name"] = "game_run";
			d.erase("addon_id");
			Dictionary hints;
			hints["readOnlyHint"] = true;
			d["annotations"] = hints;
			CHECK(registry->register_core_tool(d, callable_mp(&handler, &TestRAHRegistry::Handler::invoke)) == OK);
			CHECK(bool(registry->call_tool("game_run", Dictionary())["ok"]));
			d.erase("annotations");
			d["name"] = "next_write";
			CHECK(registry->register_core_tool(d, callable_mp(&handler, &TestRAHRegistry::Handler::invoke)) == OK);
			CHECK_FALSE(Dictionary(registry->call_tool("next_write", Dictionary())["details"]).has("job"));
			if (owner) { memdelete(owner); owner = nullptr; registry->poll_jobs(); }
			memdelete(registry);
		}
		if (owner) { memdelete(owner); }
		ProjectSettings::get_singleton()->set_setting("editor_plugins/enabled", previous);
	}

}

TEST_CASE("[RAH] Unrecognised awaitables quarantine writes until completion or state destruction") {
	for (const bool complete : { true, false }) {
		MessageQueue queue;
		RAHRegistry registry;
		TestRAHRegistry::Handler handler;
		Ref<RefCounted> state;
		state.instantiate();
		state->add_user_signal(MethodInfo("completed"));
		handler.result = state;
		const String id = launch(registry, handler, "sample_native", false);
		RAHJobsTestAccess::start(registry, id);
		Dictionary force = args(id);
		force["force"] = true;
		registry.job_cancel(force);
		queue.flush();
		CHECK(registry.job_status(args(id))["state"] == Variant("failed"));
		REQUIRE(registry.job_status(args(id)).has("quarantine"));
		Dictionary d = TestRAHRegistry::descriptor();
		d.erase("addon_id");
		d["name"] = "game_run";
		Dictionary hints;
		hints["readOnlyHint"] = true;
		d["annotations"] = hints;
		REQUIRE(registry.register_core_tool(d, callable_mp(&handler, &TestRAHRegistry::Handler::invoke)) == OK);
		for (const String &tool : { "game_run", "sample_native" }) {
			const Dictionary busy = registry.call_tool(tool, Dictionary());
			CHECK(Dictionary(busy["details"])["code"] == Variant("busy"));
			CHECK(Dictionary(busy["details"])["job"] == Variant(id));
			CHECK(Dictionary(busy["details"])["quarantine"] == Variant(true));
		}
		const ObjectID state_id = state->get_instance_id();
		if (complete) { CHECK(state->emit_signal("completed") == OK); }
		handler.result = Variant();
		state.unref();
		CHECK(ObjectDB::get_instance(state_id) == nullptr); // No strong RAH reference.
		registry.poll_jobs();
		CHECK_FALSE(registry.job_status(args(id)).has("quarantine"));
		CHECK(registry.job_status(args(id))["state"] == Variant("failed"));
		handler.result = Dictionary();
		CHECK(bool(registry.call_tool("game_run", Dictionary())["ok"]));
	}
}

TEST_CASE("[RAH] A mode switch is refused while jobs run or hold an uncollected result") {
	MessageQueue queue;
	RAHRegistry registry;
	RAHCoreTools core;
	core.register_tools(&registry);
	TestRAHRegistry::Handler handler;
	handler.result = Dictionary();
	const String id = launch(registry, handler);
	Dictionary gpu = TestRAHRegistry::descriptor();
	gpu["name"] = "sample_gpu";
	gpu["contexts"] = Array{ "gpu" };
	REQUIRE(registry.register_core_tool(gpu, callable_mp(&handler, &TestRAHRegistry::Handler::invoke)) == OK);
	const int calls = handler.calls;
	// Running job: refused with the job id, no mode_required metadata, nothing aborted.
	Dictionary blocked = registry.call_tool("sample_gpu", Dictionary());
	CHECK_FALSE(bool(blocked["ok"]));
	CHECK_FALSE(blocked.has("mode_required"));
	CHECK(Dictionary(blocked["details"])["code"] == Variant("mode_switch_blocked"));
	CHECK(Array(Dictionary(blocked["details"])["jobs"]) == Array{ id });
	CHECK(handler.calls == calls);
	CHECK(registry.job_status(args(id))["state"] == Variant("running"));
	// Finished but not fetched: still refused, so the result handle survives.
	RAHJobsTestAccess::start(registry, id);
	CHECK(registry.job_status(args(id))["state"] == Variant("done"));
	blocked = registry.call_tool("sample_gpu", Dictionary());
	CHECK(Dictionary(blocked["details"])["code"] == Variant("mode_switch_blocked"));
	CHECK_FALSE(blocked.has("mode_required"));
	// Status alone does not collect; fetching the result does.
	registry.job_status(args(id));
	CHECK(Dictionary(registry.call_tool("sample_gpu", Dictionary())["details"])["code"] == Variant("mode_switch_blocked"));
	CHECK(bool(registry.call_tool("job_result", args(id))["ok"]));
	const Dictionary allowed = registry.call_tool("sample_gpu", Dictionary());
	CHECK(Dictionary(allowed["details"])["code"] == Variant("mode_required"));
	CHECK(allowed["mode_required"] == Variant("gpu"));
}

} // namespace TestRAHJobs
