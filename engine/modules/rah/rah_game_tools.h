/**************************************************************************/
/*  Redot Application Harness (RAH). MIT License. See LICENSE.            */
/**************************************************************************/

#pragma once

#include "rah_game.h"
#include "core/object/script_language.h"
#include "editor/debugger/editor_debugger_plugin.h"
#include "editor/run/editor_run.h"

class RAHRegistry;
class ScriptEditorDebugger;

// debug_data does the work; the plugin claims rah:* so stock dispatch accepts it.
class RAHGameDebuggerPlugin : public EditorDebuggerPlugin {
	GDCLASS(RAHGameDebuggerPlugin, EditorDebuggerPlugin);
protected:
	static void _bind_methods() {}
public:
	bool has_capture(const String &p_capture) const override { return p_capture == "rah"; }
	bool capture(const String &p_message, const Array &p_data, int p_session) override { return p_message.begins_with("rah:"); }
};

// One debugger peer and one supervised process tree. Only the coordinator owns
// the shared debugger server and the pending MCP request.
class RAHGameInstance {
	friend class RAHGameTools;
	friend struct RAHGameToolsTestAccess;
	String name;
	String root;
	bool ready = false;
	bool configured = false;
	EditorRun runner;
	ObjectID debugger_id;
	String run_id;
	Dictionary arguments;
	Dictionary result;
	Dictionary failure;
	Dictionary checkpoint;
	String session_state;
	RAHGamePlan plan;
	int log_limit = 0;
	String game_log;
	void _read_game_log();
	bool active = false;
	bool final_received = false;
	bool pending_ack = false;
	bool killed = false;
	uint64_t start_msec = 0;
	uint64_t exit_seen_msec = 0;
	uint64_t cleanup_deadline_msec = 0;
	bool cleanup_failed = false;
	int64_t pid = 0;
	void *process_handle = nullptr;
	void *job_handle = nullptr;
	struct Descendant {
		int64_t pid = 0;
		void *handle = nullptr;
	};
	Vector<Descendant> descendants;
	bool _supervise_process();
	bool _assign_job();
	int64_t _process_exit_code() const;
	bool _process_running() const;
	bool _tree_running() const;
	bool _wait_for_exit();
	bool _cleanup_step();
	void _terminate_tree();
	void _find_descendants();
	void _pump_debugger();
	void _warning(const String &p_code, const String &p_message, const String &p_path = String());
	void _close_process();
	bool _kill(const String &p_reason);
	void _ack(ScriptEditorDebugger *p_debugger);
	void debug_data(const String &p_message, const Array &p_data, ScriptEditorDebugger *p_debugger);
	Dictionary prepare(const Dictionary &p_args, const RAHGamePlan &p_plan, const String &p_scene, const String &p_id, const String &p_name, int p_log_limit);
	Error launch(int p_count, int p_port = 0);
	bool poll();
	void release();
	void abort();
};

class RAHGameTools : public Object {
	GDCLASS(RAHGameTools, Object);
	friend struct RAHGameToolsTestAccess;
	static RAHGameTools *singleton;
	RAHRegistry *registry = nullptr;
	Ref<RAHGameDebuggerPlugin> debugger_plugin;
	RAHGameInstance games[4];
	int count = 0;
	int host_index = -1;
	uint64_t network_deadline = 0;
	Dictionary network;
	void _network_step();
	void _abort_network(const String &p_reason, const String &p_member = String());
	uint64_t next_run = 1;
	Dictionary last_session;
	int call_offset = 0;
	Dictionary _control(const Dictionary &p_args);
	Dictionary _end_session();
	Dictionary _run(const Dictionary &p_args);
	Dictionary _stop(const Dictionary &p_args);
	Dictionary _poll();

protected:
	static void _bind_methods() {}

public:
	static RAHGameTools *get_singleton() { return singleton; }
	bool is_active() const { return count > 0; }
	static void report_replication(Dictionary &r_network, const Array &p_rows, int p_check_count);
	bool interactive() const { return count == 1 && games[0].plan.interactive; }
	void poll_session();
	Array instance_status() const;
	void attach();
	void debug_data(const String &p_message, const Array &p_data, ScriptEditorDebugger *p_debugger);
	void register_tools(RAHRegistry *p_registry);
	RAHGameTools();
	~RAHGameTools();
};
