/**************************************************************************/
/*  rah_registry.h                                                        */
/**************************************************************************/
/*  Redot Application Harness (RAH). MIT License. See LICENSE.            */
/**************************************************************************/

#pragma once

#include "core/object/object.h"
#include "rah_call_context.h"
#include "core/templates/hash_map.h"
#include "core/templates/hash_set.h"
#include "core/variant/callable.h"
#include "core/variant/dictionary.h"

class RAHWriteTools;
class RAHGeneratedTools;
class RAHLive;
class RAHAdapters;

// The tool registry (design, section 9). Engine code, editor code and add-ons register
// agent tools here. Add-ons find it at runtime with Engine.has_singleton("RAHRegistry"),
// so they still load in stock Redot.
class RAHRegistry : public Object {
	GDCLASS(RAHRegistry, Object);
	friend struct RAHJobsTestAccess;
	friend class RAHGeneratedTools;
	friend class RAHGameRegistry;
	friend struct RAHGeneratedToolsTestAccess;
	friend class RAHLive;
	friend struct RAHLiveTestAccess;
	friend class RAHAdapters;
	friend struct RAHAdaptersTestAccess;

	struct Tool {
		String name;
		String addon_id;
		bool core = false;
		bool generated = false;
		bool compiled_addon = false;
		Dictionary descriptor; // As registered, normalised.
		Dictionary handler_output_schema;
		Callable handler;
	};

	struct Job {
		String tool;
		String owner;
		String state = "running";
		Callable handler;
		Dictionary arguments;
		Dictionary schema;
		Ref<RAHCallContext> context;
		Variant coroutine;
		Dictionary output;
		double started = 0;
		double finished = 0;
		bool write = false;
		bool begun = false;
		bool transaction_open = false;
		bool settling = false;
		bool executing = false;
		bool native_pending = false; // A native handler answers later through complete_native_job.
		String abort_code;
		bool abort_cancelled = false;
		mutable bool collected = false; // A terminal result handed out by job_result.
		ObjectID quarantined_state;
		String quarantine_reason;
	};
	HashMap<String, Job> jobs;
	String write_job;
	// Jobs a sandbox restart would lose: running, or finished with a result nobody fetched.
	Array _switch_blockers() const;
	void _start_job(const String &p_id);
	void _complete_job(const Variant &p_result, const String &p_id);
	void _abort_job(const String &p_id, const String &p_code, bool p_cancelled = false);
	void _settle_abort(const String &p_id);

	static RAHRegistry *singleton;
	HashMap<String, Tool> tools;
	Vector<String> order;
	HashSet<String> enabled_addons;
	HashMap<String, String> addon_paths;
	RAHGeneratedTools *generated_tools = nullptr;
	// Verified adapters (M6D). Created on first use; never in the replay editor, which replays recordings itself.
	RAHAdapters *adapters = nullptr;
	bool adapters_disabled = false;
	String starting_job; // The job whose handler is running in _start_job.
	bool polling_jobs = false; // poll_jobs is not re-entered by nested main-loop iterations (ProgressDialog).
	uint64_t revision = 0;
	RAHWriteTools *write_pipeline = nullptr;
	Callable deferred_completion;
	String deferred_tool;
	Dictionary deferred_arguments;
	Dictionary deferred_schema;
	Dictionary deferred_output;
	bool deferred_write = false;
	// M6C-D38: -1 derives the live context from the environment; 0 or 1 is forced by RAHLiveTestAccess only.
	int live_override = -1;
	// True in a person's editor: editor hint, not the project manager, no sandbox state folder and no MCP server.
	bool _live_context() const;
	Dictionary _finish_call(const String &p_name, const Dictionary &p_args, Variant p_result, const Dictionary &p_schema, bool p_write, Dictionary p_output, bool p_end_capture = true);

	void _watch_project_settings();
	void _project_settings_changed();
	static HashSet<String> _enabled_project_addons();
	// id -> res://addons/<folder>, from enabled plugins and loaded GDExtensions;
	// r_plugin_configs receives id -> plugin.cfg for plugin-backed add-ons.
	static HashMap<String, String> _project_addon_folders(HashMap<String, String> *r_plugin_configs = nullptr);
	// res://addons/<folder> of the loaded GDExtension that registers p_class, or empty.
	static String _extension_folder_for_class(const StringName &p_class);

	Error _register_tool(const Dictionary &p_descriptor, const Callable &p_handler, bool p_core);
	static Error _addon_id_for_folder(const String &p_folder, String &r_id);
	static bool _is_valid_name(const String &p_name);
	static String _check_schema_definition(const Variant &p_schema, const String &p_path);
	static Dictionary _normalize_schema(const Dictionary &p_schema);

protected:
	static void _bind_methods();

public:
	bool is_scene_unsaved(const String &p_path) const;
	bool is_resource_unsaved(const String &p_path) const;
	static RAHRegistry *get_singleton() { return singleton; }

	// Result of validate_arguments(): an empty string means valid.
	static String validate_value(const Variant &p_value, const Dictionary &p_schema, const String &p_path);

	Error register_tool(const Dictionary &p_descriptor, const Callable &p_handler);
	// Internal native route; deliberately not bound to scripts.
	Error register_core_tool(const Dictionary &p_descriptor, const Callable &p_handler);
	Array get_addon_groups() const;
	Dictionary set_addons_enabled(const Array &p_addons, bool p_enabled);
	// Native editor polling; not bound to the add-on API.
	void refresh_generated_tools();
	Dictionary manifest_draft(const Dictionary &p_args);
	Dictionary manifest_save(const Dictionary &p_args);
	Dictionary manifest_pin(const Dictionary &p_args);
	int unregister_tools(const String &p_addon_id);
	bool has_tool(const String &p_name) const;
	PackedStringArray get_tool_names() const;
	Dictionary get_tool_descriptor(const String &p_name) const;
	Array get_mcp_tool_list() const;
	uint64_t get_revision() const { return revision; }
	PackedStringArray get_denied_capabilities() const;
	void set_write_pipeline(RAHWriteTools *p_pipeline) { write_pipeline = p_pipeline; }
	RAHWriteTools *get_write_pipeline() const { return write_pipeline; }

	// Marks a handler's return value as a tool error (design, section 7).
	Dictionary make_error(const String &p_message, const Dictionary &p_details = Dictionary()) const;
	static bool is_error(const Variant &p_value);

	// Calls a tool after validating its arguments. Returns:
	// { "ok": bool, "result": Variant, "error": String, "protocol_error": bool, "log": Array }
	Dictionary call_tool(const String &p_name, const Variant &p_arguments);
	// Native frame continuation; not exposed to scripts or add-on handlers.
	void defer_completion(const Callable &p_completion) { deferred_completion = p_completion; }
	bool has_deferred() const { return deferred_completion.is_valid(); }
	Dictionary complete_deferred();
	bool accepts_during_run(const String &p_name) const;
	bool accepts_run_control() const { return has_deferred() && (deferred_tool == "game_run" || deferred_tool == "game_run_template"); }

	Dictionary job_status(const Dictionary &p_args) const;
	Dictionary check_project_switch() const;
	Array job_list(const Dictionary &p_args) const;
	Variant job_result(const Dictionary &p_args) const;
	Dictionary job_cancel(const Dictionary &p_args);
	// Internal lifecycle hooks, not bound to scripts.
	void poll_jobs();
	void shutdown_jobs();
	// Native long-running jobs (verified adapters); none of these is bound.
	RAHAdapters *get_adapters();
	void shutdown_adapters();
	bool adapter_executing() const;
	String current_job() const { return starting_job; }
	// Starts a read-only long-running tool as a job without a client call. Returns the job id, or empty.
	String start_native_job(const String &p_tool, const Dictionary &p_args);
	// Completes a job whose native handler returned {"__rah_pending_job": true}. False when it is no longer waiting.
	bool complete_native_job(const String &p_id, const Dictionary &p_result);
	bool is_job_running(const String &p_id) const;

	RAHRegistry();
	// An isolated registry for unit tests; it never becomes the singleton. (TESTS_ENABLED is
	// defined per module in Redot, so it can't guard a declaration shared with tests/.)
	struct TestOnly {};
	explicit RAHRegistry(TestOnly) { _watch_project_settings(); }
	~RAHRegistry();
};
