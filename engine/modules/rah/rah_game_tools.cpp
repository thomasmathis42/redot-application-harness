/**************************************************************************/
/*  Redot Application Harness (RAH). MIT License. See LICENSE.            */
/**************************************************************************/

#include "rah_game_tools.h"

#include "rah_checks_3d.h"
#include "rah_debug_capture.h"
#include "rah_export_tools.h"
#include "rah_registry.h"
#include "rah_write_tools.h"
#include "core/config/project_settings.h"
#include "core/io/dir_access.h"
#include "core/io/file_access.h"
#include "core/io/resource_uid.h"
#include "core/os/os.h"
#include "editor/debugger/editor_debugger_node.h"
#include "editor/debugger/script_editor_debugger.h"
#include "editor/editor_node.h"
#include "editor/run/editor_run_bar.h"
#include "servers/display/display_server.h"

#ifdef WINDOWS_ENABLED
#include <windows.h>
#include <tlhelp32.h>
#endif

using Read = RAHReadSupport;

RAHGameTools *RAHGameTools::singleton = nullptr;

RAHGameTools::RAHGameTools() { singleton = this; }

RAHGameTools::~RAHGameTools() {
	for (RAHGameInstance &game : games) { game.abort(); }
	singleton = nullptr;
}

void RAHGameInstance::abort() {
	if (active) {
		_kill("stopped");
		_wait_for_exit();
	}
	release();
}

void RAHGameInstance::release() {
	if (name.is_empty() && pid) {
		runner.forget_child_process(pid);
		runner.stop();
	}
	_close_process();
	active = false;
	pid = 0;
	if (root.is_empty()) { return; }
	// Never follow a junction created by a game during cleanup.
	bool complete = false;
	bool clean = !cleanup_failed && RAHExportTools::first_link_component(root).is_empty() &&
			RAHExportTools::first_link_below(root, complete).is_empty() && complete;
	if (clean) {
		Ref<DirAccess> dir = DirAccess::open(root);
		clean = dir.is_valid() && dir->erase_contents_recursive() == OK;
		dir.unref();
		clean = clean && DirAccess::remove_absolute(root) == OK;
	}
	if (!clean) { _warning("cleanup_failed", "private game files retained in the session state directory"); }
	root = String();
}

bool RAHGameInstance::_supervise_process() {
#ifdef WINDOWS_ENABLED
	process_handle = OpenProcess(SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION | PROCESS_TERMINATE | PROCESS_SET_QUOTA, FALSE, DWORD(pid));
	if (!process_handle) {
		process_handle = OpenProcess(SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION, FALSE, DWORD(pid));
	}
#else
	_warning("containment_unverified", "game process handle unavailable; process cleanup cannot be confirmed");
#endif
	return _assign_job();
}

bool RAHGameInstance::_assign_job() {
#ifdef WINDOWS_ENABLED
	if (!process_handle) {
		_warning("containment_unverified", "game process handle unavailable; process cleanup cannot be confirmed");
		return false;
	}
	if (!_process_running()) { return true; }
	job_handle = CreateJobObjectW(nullptr, nullptr);
	JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits = {};
	limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
	if (!job_handle || !process_handle || !SetInformationJobObject(job_handle, JobObjectExtendedLimitInformation, &limits, sizeof(limits)) || !AssignProcessToJobObject(job_handle, process_handle)) {
		if (job_handle) { CloseHandle(job_handle); }
		job_handle = nullptr;
		if (!_process_running()) { return true; }
		_warning("containment", "game job assignment failed; cleanup will find descendants by parent process id");
		return false;
	}
#endif
	return true;
}

int64_t RAHGameInstance::_process_exit_code() const {
	if (_process_running()) { return -1; }
#ifdef WINDOWS_ENABLED
	DWORD code = 0;
	if (process_handle && GetExitCodeProcess(process_handle, &code)) { return code; }
#endif
	return OS::get_singleton()->get_process_exit_code(pid);
}

bool RAHGameInstance::_process_running() const {
#ifdef WINDOWS_ENABLED
	if (process_handle) { return WaitForSingleObject(process_handle, 0) != WAIT_OBJECT_0; }
#endif
	return pid && OS::get_singleton()->is_process_running(pid);
}

bool RAHGameInstance::_tree_running() const {
#ifdef WINDOWS_ENABLED
	if (job_handle) {
		JOBOBJECT_BASIC_ACCOUNTING_INFORMATION info = {};
		// Failed queries cannot establish that cleanup completed.
		if (!QueryInformationJobObject(job_handle, JobObjectBasicAccountingInformation, &info, sizeof(info), nullptr) || info.ActiveProcesses) { return true; }
	}
	for (const Descendant &child : descendants) {
		if (WaitForSingleObject(child.handle, 0) != WAIT_OBJECT_0) { return true; }
	}
#endif
	return _process_running();
}

void RAHGameInstance::_warning(const String &p_code, const String &p_message, const String &p_path) {
	Dictionary warning;
	warning["code"] = p_code;
	warning["message"] = p_message;
	if (!p_path.is_empty()) { warning["path"] = p_path; }
	Array warnings = result.get("warnings", Array());
	warnings.push_back(warning);
	result["warnings"] = warnings;
	if (!failure.is_empty()) {
		Dictionary details = failure.get("details", Dictionary());
		details["warnings"] = warnings;
		failure["details"] = details;
	}
}

void RAHGameInstance::_find_descendants() {
#ifdef WINDOWS_ENABLED
	if (!pid || !process_handle || job_handle) { return; }
	HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
	if (snapshot == INVALID_HANDLE_VALUE) { return; }
	HashMap<int64_t, int64_t> parents;
	PROCESSENTRY32W entry = {};
	entry.dwSize = sizeof(entry);
	if (Process32FirstW(snapshot, &entry)) {
		do { parents[entry.th32ProcessID] = entry.th32ParentProcessID; } while (Process32NextW(snapshot, &entry));
	}
	CloseHandle(snapshot);
	HashMap<int64_t, void *> family;
	family[pid] = process_handle;
	for (const Descendant &child : descendants) { family[child.pid] = child.handle; }
	bool found = true;
	while (found) {
		found = false;
		for (const KeyValue<int64_t, int64_t> &entry : parents) {
			if (family.has(entry.key) || !family.has(entry.value)) { continue; }
			HANDLE handle = OpenProcess(SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION | PROCESS_TERMINATE, FALSE, DWORD(entry.key));
			if (!handle) { continue; }
			FILETIME parent_created, parent_exited, child_created, exited, kernel, user;
			HANDLE parent = family[entry.value];
			const bool parent_done = parent && WaitForSingleObject(parent, 0) == WAIT_OBJECT_0;
			// A child's creation must fall within the retained parent's lifetime, even after PID reuse.
			if (parent && (!GetProcessTimes(parent, &parent_created, &parent_exited, &kernel, &user) || !GetProcessTimes(handle, &child_created, &exited, &kernel, &user) || CompareFileTime(&child_created, &parent_created) < 0 || (parent_done && CompareFileTime(&child_created, &parent_exited) > 0))) {
				CloseHandle(handle);
				continue;
			}
			Descendant child;
			child.pid = entry.key;
			child.handle = handle;
			descendants.push_back(child);
			family[child.pid] = handle;
			found = true;
		}
	}
#endif
}

void RAHGameInstance::_terminate_tree() {
#ifdef WINDOWS_ENABLED
	if (job_handle) { TerminateJobObject(job_handle, 0); }
	else {
		_find_descendants();
		for (const Descendant &child : descendants) { TerminateProcess(child.handle, 0); }
		if (_process_running()) {
			if (process_handle) { TerminateProcess(process_handle, 0); }
		}
	}
#endif
}

bool RAHGameInstance::_cleanup_step() {
	const uint64_t now = OS::get_singleton()->get_ticks_msec();
	const bool running = _process_running();
	if (!cleanup_deadline_msec && (killed || final_received || !running)) {
		cleanup_deadline_msec = now + 10000;
		if (!killed && running && final_received && DisplayServer::get_singleton()->get_name() != "headless") {
			cleanup_deadline_msec = MAX(cleanup_deadline_msec, start_msec + uint64_t(plan.timeout * 1000) + 10000);
		}
	}
	if (killed || !running) { _terminate_tree(); }
	if (!_tree_running()) { return true; }
	if (cleanup_deadline_msec && now >= cleanup_deadline_msec) {
		if (!cleanup_failed) { _warning("cleanup_failed", "game process cleanup did not complete by its deadline (10 seconds after termination; the run timeout plus 10 seconds for a GPU window still closing)"); }
		cleanup_failed = true;
		return true;
	}
	return false;
}

void RAHGameInstance::_pump_debugger() {
	EditorDebuggerNode *node = EditorDebuggerNode::get_singleton();
	if (!node) { return; }
	// Service only debugger traffic while the synchronous stop reply waits.
	node->notification(Node::NOTIFICATION_PROCESS);
	if (RAHDebugCapture::get_singleton()) { RAHDebugCapture::get_singleton()->attach(); }
	for (int i = 0; node->get_debugger(i); i++) {
		node->get_debugger(i)->notification(Node::NOTIFICATION_PROCESS);
	}
}

bool RAHGameInstance::_wait_for_exit() {
	if (!cleanup_deadline_msec) { cleanup_deadline_msec = OS::get_singleton()->get_ticks_msec() + 10000; }
	while (!_cleanup_step()) {
		_pump_debugger();
		OS::get_singleton()->delay_usec(1000);
	}
	return !cleanup_failed;
}

void RAHGameInstance::_close_process() {
#ifdef WINDOWS_ENABLED
	if (job_handle) { CloseHandle(job_handle); job_handle = nullptr; }
	if (process_handle) { CloseHandle(process_handle); process_handle = nullptr; }
	for (const Descendant &child : descendants) { CloseHandle(child.handle); }
	descendants.clear();
#endif
}

void RAHGameTools::attach() {
	if (debugger_plugin.is_null()) {
		debugger_plugin.instantiate();
		EditorDebuggerNode::get_singleton()->add_debugger_plugin(debugger_plugin);
	}
}

Dictionary RAHGameTools::_control(const Dictionary &p_args) {
	const String op = p_args["interactive"];
	const String id = p_args.get("run_id", "");
	if (id.is_empty()) { return Read::error("bad_argument", "interactive control requires run_id"); }
	for (const String &key : p_args.keys()) {
		if (key == "interactive" || key == "run_id") { continue; }
		if (op == "step" && (key == "timeline" || key == "frames" || key == "capture")) { continue; }
		if (op == "inspect" && key == "paths" && Array(p_args[key]).size() <= 128) { continue; }
		return Read::error("bad_argument", "invalid field for " + op + ": " + key);
	}
	if (!interactive() || games[0].run_id != id) {
		if (op == "inspect" && last_session.get("run_id", "") == Variant(id)) { return last_session; }
		return Read::error("bad_argument", "run_id does not identify the active interactive game");
	}
	RAHGameInstance &game = games[0];
	if (game.final_received || game.killed) {
		registry->defer_completion(callable_mp(this, &RAHGameTools::_poll));
		return Dictionary();
	}
	if ((op == "step" || op == "resume") && game.session_state != "paused") {
		return Read::error("busy", "pause this run before stepping or resuming");
	}
	ScriptEditorDebugger *debugger = Object::cast_to<ScriptEditorDebugger>(ObjectDB::get_instance(game.debugger_id));
	if (!debugger || !debugger->is_session_active()) { return Read::error("busy", "game debugger is closing"); }
	call_offset = Array(game.result["calls"]).size();
	debugger->send_message("rah:control", Array{ id, p_args });
	registry->defer_completion(callable_mp(this, &RAHGameTools::_poll));
	return Dictionary();
}

Dictionary RAHGameTools::_end_session() {
	RAHGameInstance &game = games[0];
	EditorDebuggerNode::get_singleton()->stop();
	count = 0;
	if (!game.failure.is_empty()) {
		if (game.session_state == "starting") { return game.failure; }
		// A watched node can vanish between requests. Keep the reason for inspect.
		game.result["error"] = game.failure;
		game.result["ended_by"] = "invalid";
	}
	game.result["state"] = "finished";
	last_session = game.result;
	return last_session;
}

void RAHGameTools::poll_session() {
	// No MCP call is outstanding while paused or freely running. Keep the
	// original wall deadline, reap exits and retain the last terminal result.
	if (interactive() && !registry->has_deferred() && games[0].poll()) { _end_session(); }
}

Dictionary RAHGameTools::_run(const Dictionary &p_args) {
	if (p_args.has("interactive") && String(p_args["interactive"]) != "start") { return _control(p_args); }
	if (is_active() || (EditorRunBar::get_singleton() && EditorRunBar::get_singleton()->is_playing())) { return Read::error("busy", "a game run is already active"); }
	RAHGamePlan plan;
	Dictionary error = RAHGamePlan::parse(p_args, plan, int(GLOBAL_GET("physics/common/physics_ticks_per_second")));
	if (!error.is_empty()) { return error; }
	if (!plan.host.is_empty() && registry->get_denied_capabilities().has("network")) {
		Dictionary details;
		details["capability"] = "network";
		return Read::error("denied", "capability 'network' is denied for this session", details);
	}
	int log_limit = 0;
	if (p_args.has("log_limit_bytes") && !Read::integer(p_args, "log_limit_bytes", 0, 1, 3 * 1024 * 1024, log_limit)) {
		return Read::error("bad_argument", "log_limit_bytes must be 1..3145728");
	}
	const Array names = p_args.get("instances", Array());
	const String workspace = ProjectSettings::get_singleton()->get_resource_path();
	if (log_limit || !names.is_empty()) {
		error = RAHExportTools::validate_state_root(OS::get_singleton()->get_environment("RAH_STATE_DIR"), workspace);
		if (!error.is_empty()) { return error; }
	}
	if (!names.is_empty()) {
#ifndef WINDOWS_ENABLED
		return Read::error("unsupported", "multiple game instances require Windows");
#endif
		bool complete = false;
		if (!RAHExportTools::first_link_component(workspace).is_empty() || !RAHExportTools::first_link_below(workspace, complete).is_empty() || !complete) {
			return Read::error("containment", "cannot isolate a linked or oversized workspace");
		}
	}
	if (RAHGamePlan::needs_gpu(p_args) && DisplayServer::get_singleton()->get_name() == "headless") {
		Dictionary details;
		details["mode"] = "gpu";
		return Read::error("mode_required", "screenshots require GPU mode", details);
	}
	const String main_loop = GLOBAL_GET("application/run/main_loop_type");
	if (!main_loop.is_empty() && main_loop != "SceneTree") { return Read::error("unsupported", "game_run requires the standard SceneTree main loop"); }
	String scene;
	String requested = p_args.get("scene", "");
	if (requested.is_empty()) { requested = ResourceUID::ensure_path(GLOBAL_GET("application/run/main_scene")); }
	if (requested.is_empty()) { return Read::error("bad_argument", "scene is required when the project has no main scene"); }
	error = Read::existing_path(requested, scene);
	if (!error.is_empty()) { return error; }
	if (!scene.ends_with(".tscn") && !scene.ends_with(".scn")) { return Read::error("bad_argument", "scene must be a PackedScene: " + scene); }
	error = Read::check_dependencies(scene);
	if (!error.is_empty()) { return error; }
	Dictionary save_result;
	if (registry->is_scene_unsaved(scene)) {
		if (!bool(p_args.get("save", false))) { return Read::error("unsaved", "scene has unsaved edits: " + scene); }
		RAHWriteTools *pipeline = registry->get_write_pipeline();
		if (!pipeline) { return Read::error("not_ready", "scene save pipeline is unavailable"); }
		error = pipeline->begin("scene_save");
		if (!error.is_empty()) { return error; }
		Dictionary save_args;
		save_args["path"] = scene;
		save_result = pipeline->finish("scene_save", save_args, RAHWriteTools::save_scene(scene, EditorNode::get_editor_data().get_edited_scene_from_path(scene)));
		if (RAHRegistry::is_error(save_result)) { return save_result; }
	}
	const int size = names.is_empty() ? 1 : names.size();
	String prefix = "run-";
	if (plan.interactive) {
		prefix += itos(OS::get_singleton()->get_process_id()) + "-";
		call_offset = 0;
	}
	network = Dictionary();
	host_index = names.find(plan.host);
	// Finish every copy before starting any game. A failed launch rolls back the group.
	for (int i = 0; i < size; i++) {
		error = games[i].prepare(p_args, plan, scene, prefix + itos(next_run++), names.is_empty() ? String() : String(names[i]), log_limit);
		if (!error.is_empty()) { break; }
	}
	if (error.is_empty()) {
		if (EditorDebuggerNode::get_singleton()->start() != OK) {
			error = Read::error("run_failed", "could not start the editor debugger");
		} else {
			for (int i = 0; i < size; i++) {
				if (host_index >= 0 && i != host_index) { continue; }
				if (games[i].launch(size) != OK) {
					error = Read::error("run_failed", "could not start the game subprocess");
					break;
				}
			}
		}
	}
	if (!error.is_empty()) {
		for (int i = 0; i < size; i++) { games[i].abort(); }
		EditorDebuggerNode::get_singleton()->stop();
		return error;
	}
	count = size;
	if (host_index >= 0) {
		network["host"] = plan.host;
		network["status"] = "starting";
		network_deadline = games[host_index].start_msec + MAX(uint64_t(1), uint64_t(plan.network_timeout * 1000));
	}
	if (!save_result.is_empty()) { games[0].result["save_result"] = save_result; }
	registry->defer_completion(callable_mp(this, &RAHGameTools::_poll));
	return Dictionary();
}

Dictionary RAHGameInstance::prepare(const Dictionary &p_args, const RAHGamePlan &p_plan, const String &p_scene, const String &p_id, const String &p_name, int p_log_limit) {
	run_id = p_id;
	name = p_name;
	plan = p_plan;
	checkpoint = Dictionary();
	session_state = "starting";
	log_limit = p_log_limit;
	game_log = String();
	arguments = p_args.duplicate();
	if (plan.checks.is_empty() && plan.reconnects.is_empty()) {
		arguments.erase("instances");
		arguments.erase("network");
	}
	arguments.erase("plans");
	for (const Dictionary &member : Array(p_args.get("plans", Array()))) {
		if (String(member["instance"]) != name) { continue; }
		for (const String &key : { "duration", "timeline", "probes", "screenshots", "audio" }) {
			if (member.has(key)) { arguments[key] = member[key]; }
		}
		break;
	}
	arguments = arguments.duplicate(true);
	ready = false;
	configured = false;
	result = Dictionary();
	failure = Dictionary();
	debugger_id = ObjectID();
	final_received = false;
	pending_ack = false;
	killed = false;
	exit_seen_msec = 0;
	cleanup_deadline_msec = 0;
	cleanup_failed = false;
	if (!plan.host.is_empty()) {
		result["role"] = name == plan.host ? "host" : "client";
		result["pid"] = Variant();
	}
	result["run_id"] = run_id;
	result["scene"] = p_scene;
	result["fps"] = plan.fps;
	result["physics_fps"] = plan.physics_fps;
	result["frames"] = 0;
	result["focus"] = false;
	result["seconds"] = 0.0;
	result["ended_by"] = "crash";
	result["exit_code"] = Variant();
	for (const String &key : { "probes", "errors", "warnings", "log", "calls", "game_tools", "screenshots" }) { result[key] = Array(); }
	result["until_value"] = Variant();
	if (p_args.has("view_3d")) { result["views_3d"] = Array(); }
	if (p_args.has("physics_3d")) { result["physics_3d"] = Array(); }
	if (p_args.has("motion_3d")) { result["motion_3d"] = Array(); }
	Dictionary marks;
	marks["start"] = RAHDebugCapture::get_singleton()->mark("game_run " + run_id + " start");
	result["debug_marks"] = marks;
	if (log_limit || !name.is_empty()) {
		const String state = OS::get_singleton()->get_environment("RAH_STATE_DIR").replace("\\", "/");
		const String folder = OS::get_singleton()->get_environment("RAH_PLAYER_DIR").replace("\\", "/");
		if (folder.get_base_dir() != state || !folder.get_file().begins_with("players-") ||
				!RAHExportTools::first_link_component(folder).is_empty()) {
			return Read::error("run_failed", "private player directory unavailable, check the launcher version");
		}
		uint8_t nonce[8];
		if (OS::get_singleton()->get_entropy(nonce, sizeof(nonce)) != OK) { return Read::error("run_failed", "no game nonce"); }
		const String base = folder.path_join("game-" + String::hex_encode_buffer(nonce, sizeof(nonce)));
		if (!name.is_empty()) {
			// The launcher holds the player folder for deletion. Windows cannot
			// make it the current directory, so use absolute paths from state.
			Ref<DirAccess> dir = DirAccess::open(state);
			if (dir.is_null() || dir->make_dir(base) != OK) { return Read::error("run_failed", "cannot create instance directory"); }
			root = base;
			for (const String &sub : { "appdata", "localappdata", "temp" }) {
				if (dir->make_dir(root.path_join(sub)) != OK) { return Read::error("run_failed", "cannot create instance profile"); }
			}
			if (dir->copy_dir(ProjectSettings::get_singleton()->get_resource_path(), root.path_join("project")) != OK) {
				return Read::error("run_failed", "cannot copy workspace for game instance");
			}
			result["instance"] = name;
		}
		if (log_limit) { game_log = root.is_empty() ? base + ".log" : root.path_join("game.log"); }
	}
	return Dictionary();
}

Error RAHGameInstance::launch(int p_count, int p_port) {
	const String scene = result["scene"];
	Vector<String> args;
	if (log_limit) {
		args.push_back("--log-file");
		args.push_back(game_log);
	}
	if (arguments.has("audio")) { args.push_back("--rah-audio"); }
	const bool gpu = DisplayServer::get_singleton()->get_name() != "headless";
	// GPU games embed dialogs, popups, tooltips and secondary Windows in the hidden main window
	// (--single-window); only a Window with force_native can still open a native window.
	if (gpu) {
		args.push_back("--rah-background");
		args.push_back("--single-window");
	} else {
		args.push_back("--headless");
		// Embedded hover uses the injected position instead of querying the desktop cursor.
		if (plan.interactive) { args.push_back("--single-window"); }
		for (const Dictionary &event : Array(arguments.get("timeline", Array()))) {
			if (event.has("mouse_motion") || event.has("scroll") || event.has("touch") || event.has("touch_drag")) {
				args.push_back("--single-window");
				break;
			}
		}
	}
	for (const Variant &arg : Array{ "--audio-driver", "Dummy", "--fixed-fps", itos(plan.fps), "--quit-after", itos(plan.render_frames), "--skip-breakpoints", "--ignore-error-breaks", "--main-loop", "RAHGameTree", "--rah-game", run_id }) { args.push_back(arg); }
	start_msec = OS::get_singleton()->get_ticks_msec();
	if (name.is_empty()) {
		const Error err = runner.run_with_arguments(scene, args);
		pid = runner.get_current_process();
		if (err != OK || !pid) { return ERR_CANT_CREATE; }
		if (plan.interactive) {
			result["pid"] = pid;
			result["instance"] = "interactive";
		}
		_supervise_process();
	} else {
		const String project = root.path_join("project");
		for (const Variant &arg : Array{ "--path", project, "--remote-debug", EditorDebuggerNode::get_singleton()->get_server_uri(), "--editor-pid", itos(OS::get_singleton()->get_process_id()), "--scene", scene }) {
			args.push_back(arg);
		}
		Dictionary environment = RAHExportTools::isolated_environment(root);
		environment["RAH_INSTANCE"] = name;
		// Only capturing players need the persistent run folder outside their disposable copies.
		if (arguments.has("audio") || (arguments.has("screenshots") && !Array(Dictionary(arguments["screenshots"])["at"]).is_empty())) {
			environment["RAH_STATE_DIR"] = OS::get_singleton()->get_environment("RAH_STATE_DIR");
		}
		if (!plan.host.is_empty()) {
			args.push_back("--rah-network");
			environment["RAH_GAME_COUNT"] = itos(p_count);
			environment["RAH_GAME_ROLE"] = result["role"];
			environment["RAH_GAME_PORT"] = itos(p_port);
		}
		RAHChildProcess child;
		Vector<String> scrub;
		scrub.push_back("RAH_");
		const Error err = child.start(OS::get_singleton()->get_executable_path(), args, project, environment, scrub);
		if (err != OK) { return err; }
		// Transfer ownership of the suspended-at-creation job and process handles.
		pid = child.pid;
		job_handle = child.job;
		process_handle = child.process;
		result["pid"] = pid;
	}
	active = true;
	return OK;
}

bool RAHGameInstance::_kill(const String &p_reason) {
	if (killed) { return false; }
	result["ended_by"] = p_reason;
	killed = true;
	if (!cleanup_deadline_msec) { cleanup_deadline_msec = OS::get_singleton()->get_ticks_msec() + 10000; }
	_terminate_tree();
	return true;
}

Dictionary RAHGameTools::_stop(const Dictionary &p_args) {
	Dictionary response;
	response["stopped"] = false;
	const String target = p_args.get("instance", "");
	if (p_args.has("instance")) {
		bool found = false;
		for (int i = 0; i < count; i++) { found |= !target.is_empty() && games[i].name == target; }
		if (!found) { return Read::error("bad_argument", "instance must name a member of the pending group"); }
	}
	if (!count && RAHExportTools::get_singleton() && RAHExportTools::get_singleton()->is_active()) {
		response["stopped"] = RAHExportTools::get_singleton()->stop_run();
		return response;
	}
	if (!count) { return response; }
	if (network_deadline) {
		_abort_network("stopped", target);
		Array stopped;
		for (int i = 0; i < count; i++) {
			RAHGameInstance &game = games[i];
			if (target == game.name) { response["run_id"] = game.run_id; }
			if (!game.active) { continue; }
			game._wait_for_exit();
			stopped.push_back(game.name);
			if (game.cleanup_failed) { response["warnings"] = game.result["warnings"]; }
		}
		response["stopped"] = true;
		response["instances"] = stopped;
		return response;
	}
	bool requested[4] = {};
	bool sent[4] = {};
	for (int i = 0; i < count; i++) {
		const RAHGameInstance &game = games[i];
		requested[i] = (target.is_empty() || game.name == target) && game.active && !game.final_received && !game.killed;
	}
	// Broadcast before waiting so fast peers cannot finish while a slow one closes.
	OS *os = OS::get_singleton();
	const uint64_t deadline = os->get_ticks_msec() + 2000;
	while (os->get_ticks_msec() < deadline) {
		bool waiting = false;
		for (int i = 0; i < count; i++) {
			RAHGameInstance &game = games[i];
			if (!requested[i] || game.final_received) { continue; }
			waiting = true;
			ScriptEditorDebugger *debugger = Object::cast_to<ScriptEditorDebugger>(ObjectDB::get_instance(game.debugger_id));
			if (!sent[i] && debugger && debugger->is_session_active()) {
				debugger->send_message("rah:stop", Array{ game.run_id });
				sent[i] = true;
			}
		}
		if (!waiting) { break; }
		games[0]._pump_debugger();
		os->delay_usec(1000);
	}
	for (int i = 0; i < count; i++) {
		RAHGameInstance &game = games[i];
		if (requested[i] && !game.final_received && game._process_running()) { game._kill("stopped"); }
	}
	Array stopped;
	for (int i = 0; i < count; i++) {
		RAHGameInstance &game = games[i];
		if (!target.is_empty() && game.name != target) { continue; }
		if (count == 1 || !target.is_empty()) { response["run_id"] = game.run_id; }
		if (game.active) { game._wait_for_exit(); }
		if (requested[i] && game.result["ended_by"] == Variant("stopped")) {
			response["stopped"] = true;
			stopped.push_back(game.name);
		}
		if (game.cleanup_failed) { response["warnings"] = game.result["warnings"]; }
	}
	if (count > 1) { response["instances"] = stopped; }
	if (interactive() && !registry->has_deferred() && games[0].poll()) { response["result"] = _end_session(); }
	return response;
}

Array RAHGameTools::instance_status() const {
	Array rows;
	if (count < 2 && !interactive()) { return rows; }
	for (int i = 0; i < count; i++) {
		const RAHGameInstance &game = games[i];
		Dictionary row;
		for (const String &key : { "instance", "pid", "run_id", "frames" }) { row[key] = game.result[key]; }
		row["state"] = !game.active ? "finished" : (game.final_received || game.killed) ? "closing" : game.configured ? "running" : "starting";
		if (interactive() && !game.final_received && !game.killed) { row["state"] = game.session_state; }
		if (game.result.has("role")) {
			row["role"] = game.result["role"];
			if (game.result.has("peer_id")) { row["peer_id"] = game.result["peer_id"]; }
			const Array history = game.result.get("membership", Array());
			if (!history.is_empty()) {
				const Dictionary latest = history[history.size() - 1];
				row["connection"] = latest["state"];
				row["peer_id"] = latest.get("peer_id", Variant());
			}
			if (network_deadline) { row["state"] = !game.active ? "waiting" : game.configured ? "validated" : game.ready ? "connecting" : "starting"; }
		}
		rows.push_back(row);
	}
	return rows;
}

void RAHGameTools::debug_data(const String &p_message, const Array &p_data, ScriptEditorDebugger *p_debugger) {
	for (int i = 0; i < count; i++) {
		games[i].debug_data(p_message, p_data, p_debugger);
	}
}

void RAHGameInstance::_ack(ScriptEditorDebugger *p_debugger) {
	p_debugger->send_message("rah:ack", Array{ run_id });
}

void RAHGameInstance::debug_data(const String &p_message, const Array &p_data, ScriptEditorDebugger *p_debugger) {
	if (!active) { return; }
	// The debugger announces its process before the agent's ready handshake.
	// Associate it now so startup output and _ready diagnostics are not lost.
	if (p_message == "set_pid" && p_data.size() == 1 && p_data[0] == Variant(pid)) {
		debugger_id = p_debugger->get_instance_id();
	}
	if (p_message.begins_with("rah:") && p_data.size() == 2 && p_data[0] == Variant(run_id)) {
		if (p_message == "rah:ready" && int64_t(p_data[1]) == pid) {
			debugger_id = p_debugger->get_instance_id();
			ready = true;
			if (plan.host.is_empty()) { p_debugger->send_message("rah:configure", Array{ run_id, arguments }); }
		}
		if (p_debugger->get_instance_id() != debugger_id) { return; }
		if (p_message == "rah:listening" && ready && name == plan.host && !plan.host.is_empty()) {
			const int port = p_data[1];
			if (port > 0 && port <= 65535) { result["port"] = port; }
		} else if (p_message == "rah:joined" && ready && !plan.host.is_empty() && !result.has("peer_id")) {
			const Dictionary membership = p_data[1];
			result["peer_id"] = membership["peer_id"];
			result["peers"] = membership["peers"];
			p_debugger->send_message("rah:configure", Array{ run_id, arguments });
		} else if (p_message == "rah:membership" && configured && !plan.reconnects.is_empty()) {
			if (!result.has("membership")) { result["membership"] = Array(); }
			Array history = result["membership"];
			if (history.size() < 128) { history.push_back(p_data[1]); }
			else { result["membership_truncated"] = true; }
		} else if (p_message == "rah:network_error" && !plan.host.is_empty()) {
			result["network_error"] = Dictionary(p_data[1]).get("reason", "startup_failed");
			final_received = true;
			_ack(p_debugger);
		} else if (p_message == "rah:configured") { configured = true; }
		else if (p_message == "rah:checkpoint" && plan.interactive && !final_received && !killed) {
			checkpoint = p_data[1];
			if (checkpoint.has("state")) { session_state = checkpoint["state"]; }
		}
		else if (p_message == "rah:focus") { result["focus"] = true; }
		else if (p_message == "rah:native_window") {
			const String path = Dictionary(p_data[1]).get("path", String());
			_warning("native_window_shown", "game window shown natively (force_native Window): " + path, path);
		}
		else if (p_message == "rah:screenshot") { Array rows = result["screenshots"]; rows.push_back(p_data[1]); }
		else if (p_message == "rah:game_tools") { result["game_tools"] = p_data[1]; }
		else if (p_message == "rah:call") {
			Array rows = result["calls"];
			rows.push_back(p_data[1]); // The plan limits calls to 10000.
			if (bool(Dictionary(p_data[1]).get("encoder_truncated", false))) { result["encoder_truncated"] = true; }
		} else if (p_message == "rah:tick") { result["frames"] = p_data[1]; }
		else if ((p_message == "rah:view_3d" && result.has("views_3d")) ||
				(p_message == "rah:physics_3d" && result.has("physics_3d")) ||
				(p_message == "rah:motion_3d" && result.has("motion_3d"))) {
			Array rows = result[p_message == "rah:view_3d" ? "views_3d" : p_message.trim_prefix("rah:")];
			if (rows.size() < 8) { rows.push_back(p_data[1]); }
			if (bool(Dictionary(p_data[1]).get("encoder_truncated", false))) { result["encoder_truncated"] = true; }
		} else if (p_message == "rah:probe") {
			Dictionary row = p_data[1];
			Array rows = result["probes"];
			if (!rows.is_empty() && Dictionary(rows[rows.size() - 1])["frame"] == row["frame"]) {
				Dictionary previous = rows[rows.size() - 1];
				Dictionary values = previous["values"];
				values.merge(row["values"], true);
			} else if (rows.size() < 20000) { rows.push_back(row); }
			else { result["truncated"] = true; }
			if (bool(row.get("encoder_truncated", false))) { result["encoder_truncated"] = true; }
		} else if (p_message == "rah:diagnostic") {
			Dictionary diagnostic = p_data[1];
			const bool warning = diagnostic.get("warning", false);
			diagnostic.erase("warning");
			Array rows = result[warning ? "warnings" : "errors"];
			if (rows.size() < 1000) { rows.push_back(diagnostic); }
			else { result["truncated"] = true; }
		} else if (p_message == "rah:invalid") {
			failure = p_data[1];
			if (!Array(result["warnings"]).is_empty()) {
				Dictionary details = failure.get("details", Dictionary());
				details["warnings"] = result["warnings"];
				failure["details"] = details;
			}
			final_received = true;
			_ack(p_debugger);
		} else if (p_message == "rah:finished" || p_message == "rah:exiting") {
			const Dictionary final = p_data[1];
			const String termination = result["ended_by"];
			result.merge(final, true);
			if (p_message == "rah:exiting") { result["ended_by"] = "exited"; }
			// Buffered final messages cannot undo forced termination.
			if (killed) { result["ended_by"] = termination; }
			final_received = true;
			pending_ack = !plan.host.is_empty() && (result["ended_by"] == Variant("duration") || result["ended_by"] == Variant("until"));
			if (!pending_ack) { _ack(p_debugger); }
		}
	} else if (!log_limit && p_debugger->get_instance_id() == debugger_id && p_message == "output" && p_data.size() >= 1) {
		const PackedStringArray lines = p_data[0];
		Array log = result["log"];
		for (const String &line : lines) {
			if (log.size() >= 2000) { result["truncated"] = true; break; }
			if (line.length() > 16384) { result["truncated"] = true; }
			log.push_back(Read::safe_text(line).left(16384));
		}
	}
}

// Debugger output is throttled before it reaches the editor. For large test
// traces, read complete lines directly from this child's private file instead.
void RAHGameInstance::_read_game_log() {
	if (!RAHExportTools::first_link_component(game_log).is_empty()) {
		result["truncated"] = true;
		return;
	}
	Ref<FileAccess> file = FileAccess::open(game_log, FileAccess::READ);
	if (file.is_null()) {
		result["truncated"] = true;
		return;
	}
	const uint64_t size = file->get_length();
	result["log_bytes"] = int64_t(size);
	const Vector<uint8_t> bytes = file->get_buffer(MIN(size, uint64_t(log_limit)));
	file.unref();
	DirAccess::remove_absolute(game_log);
	int end = bytes.size();
	if (uint64_t(end) != size) {
		result["truncated"] = true;
		while (end && bytes[end - 1] != '\n') { end--; }
	}
	if (!end) { return; }
	Array lines = result["log"];
	const String text = String::utf8((const char *)bytes.ptr(), end);
	for (const String &line : text.split("\n", false, 2001)) {
		if (lines.size() >= 2000) { result["truncated"] = true; break; }
		lines.push_back(Read::safe_text(line.trim_suffix("\r")));
	}
}

bool RAHGameInstance::poll() {
	OS *os = OS::get_singleton();
	const uint64_t now = os->get_ticks_msec();
	const bool running = _process_running();
	if (running && !killed && now - start_msec >= uint64_t(plan.timeout * 1000)) {
		if (final_received && DisplayServer::get_singleton()->get_name() != "headless") {
			_warning("gpu_close_stall", "game process exceeded its timeout while closing the GPU window");
		}
		if (!final_received || DisplayServer::get_singleton()->get_name() != "headless") { _kill("timeout"); }
	}
	if (!_cleanup_step()) {
		return false;
	}
	// Let the debugger drain messages already received before stopping its peer.
	if (!exit_seen_msec) { exit_seen_msec = now; }
	if (!cleanup_failed && !final_received && !killed && now - exit_seen_msec < 250) {
		return false;
	}
	const int64_t exit_code = _process_exit_code();
	result["exit_code"] = _process_running() ? Variant() : Variant(exit_code);
	if (!final_received && !killed) { result["ended_by"] = exit_code >= 0 && uint64_t(exit_code) < 0x80000000ULL ? "exited" : "crash"; }
	result["seconds"] = double(int(result["frames"])) / plan.physics_fps;
	Dictionary marks = result["debug_marks"];
	marks["end"] = RAHDebugCapture::get_singleton()->mark("game_run " + run_id + " end");
	if (log_limit && !cleanup_failed) { _read_game_log(); }
	if (failure.is_empty() && RAHExportTools::get_singleton()) {
		RAHExportTools::get_singleton()->remember_captures(run_id, pid, result);
	}
	release();
	return true;
}

void RAHGameTools::_abort_network(const String &p_reason, const String &p_member) {
	network_deadline = 0;
	network["status"] = "failed";
	network["reason"] = p_reason;
	if (!p_member.is_empty()) { network["instance"] = p_member; }
	for (int i = 0; i < count; i++) {
		RAHGameInstance &game = games[i];
		if (game.active) {
			game._kill(p_reason == "stopped" ? "stopped" : "network_failed");
		} else if (!game.root.is_empty()) {
			game.result["ended_by"] = "not_started";
			game.release();
		}
	}
}

void RAHGameTools::_network_step() {
	if (OS::get_singleton()->get_ticks_msec() >= network_deadline) { return _abort_network("timeout"); }
	RAHGameInstance &host = games[host_index];
	const bool launched = network.has("port");
	bool ready = true;
	for (int i = 0; i < count; i++) {
		if (!launched && i != host_index) { continue; }
		const RAHGameInstance &game = games[i];
		if (!game.failure.is_empty()) { return _abort_network("invalid", game.name); }
		if (game.result.has("network_error")) { return _abort_network(game.result["network_error"], game.name); }
		if (game.final_received || game.killed || !game.active || !game._process_running()) { return _abort_network("startup_failed", game.name); }
		ready &= game.configured;
	}
	if (!launched) {
		if (!host.result.has("port")) { return; }
		network["port"] = host.result["port"];
		network["status"] = "connecting";
		for (int i = 0; i < count; i++) {
			if (i != host_index && games[i].launch(count, network["port"]) != OK) { return _abort_network("launch_failed", games[i].name); }
		}
		return;
	}
	if (!ready) { return; }
	// Every debugger must still be live and agree on the same complete peer set.
	Array ids;
	ScriptEditorDebugger *sessions[4] = {};
	for (int i = 0; i < count; i++) {
		const RAHGameInstance &game = games[i];
		const int id = game.result.get("peer_id", 0);
		if (id <= 0 || ids.has(id) || (id == 1) != (i == host_index)) { return _abort_network("membership_mismatch", game.name); }
		ids.push_back(id);
		sessions[i] = Object::cast_to<ScriptEditorDebugger>(ObjectDB::get_instance(game.debugger_id));
		if (!sessions[i] || !sessions[i]->is_session_active()) { return _abort_network("disconnected", game.name); }
	}
	ids.sort();
	for (int i = 0; i < count; i++) {
		Array expected = ids.duplicate();
		expected.erase(games[i].result["peer_id"]);
		if (expected != Array(games[i].result["peers"])) { return _abort_network("membership_mismatch", games[i].name); }
	}
	for (int i = 0; i < count; i++) { sessions[i]->send_message("rah:start", Array{ games[i].run_id }); }
	network["status"] = "ready";
	network_deadline = 0;
}

// A reconnect call only starts the handshake. Require independent evidence
// of the departure and of the complete replacement roster from every game.
static Dictionary recovery_report(const Array &p_cycles, const Array &p_rows) {
	Dictionary ids, histories;
	bool passed = true;
	for (const Dictionary &row : p_rows) {
		const String name = row["instance"];
		ids[name] = row.get("peer_id", 0);
		histories[name] = row.get("membership", Array());
		const String reason = row["ended_by"];
		passed &= (reason == "duration" || reason == "until") && row["exit_code"] == Variant(0) &&
				Array(row["errors"]).is_empty() && !bool(row.get("membership_truncated", false));
	}
	Array events;
	int previous = -1;
	for (const Dictionary &cycle : p_cycles) {
		Dictionary event = cycle.duplicate();
		const String target = cycle["instance"];
		const int old_id = ids[target];
		int new_id = 0;
		bool dropped = false;
		for (const Dictionary &sample : Array(histories[target])) {
			const String action = sample.get("action", "");
			if (action == "disconnect" && sample["frame"] == cycle["disconnect_frame"]) { dropped = true; }
			if (action == "reconnect" && sample["frame"] == cycle["reconnect_frame"]) { new_id = sample.get("peer_id", 0); }
		}
		event["old_peer_id"] = old_id ? Variant(old_id) : Variant();
		event["new_peer_id"] = new_id ? Variant(new_id) : Variant();
		const bool fresh = new_id > 1 && !ids.values().has(new_id);
		ids[target] = new_id;
		Dictionary left, joined;
		bool late = false;
		for (const Variant &name : ids.keys()) {
			Array expected = ids.values();
			expected.erase(ids[name]);
			expected.sort();
			Array away = expected.duplicate();
			away.erase(new_id);
			for (const Dictionary &sample : Array(histories[name])) {
				const int at = sample["frame"];
				if (at <= previous) { continue; }
				const bool connected = sample["state"] == Variant("connected") && sample.get("peer_id", 0) == ids[name];
				if (!left.has(name)) {
					if (name == Variant(target) ? at == int(cycle["disconnect_frame"]) && sample["state"] == Variant("disconnected") :
							connected && Array(sample["peers"]) == away) { left[name] = at; }
				} else if (connected && Array(sample["peers"]) == expected) {
					joined[name] = at;
					late |= at > int(cycle["by_frame"]);
					break;
				}
			}
		}
		event["left_frames"] = left;
		event["joined_frames"] = joined;
		const String status = !dropped ? "not_disconnected" : !fresh ? "not_reconnected" :
				joined.size() != p_rows.size() ? "incomplete" : late ? "late" : "passed";
		event["status"] = status;
		passed &= status == "passed";
		events.push_back(event);
		previous = cycle["by_frame"];
	}
	Dictionary report;
	report["passed"] = passed;
	report["events"] = events;
	return report;
}

void RAHGameTools::report_replication(Dictionary &r_network, const Array &p_rows, int p_check_count) {
	if (p_check_count) {
		Array failed;
		for (const Dictionary &row : p_rows) {
			const String reason = row["ended_by"];
			const Array checks = row.get("replication", Array());
			bool ok = r_network["status"] == Variant("ready") && (reason == "duration" || reason == "until") &&
					row["exit_code"] == Variant(0) && Array(row["errors"]).is_empty() && checks.size() == p_check_count;
			for (const Dictionary &check : checks) { ok &= check.get("status", "") == Variant("passed"); }
			for (const Dictionary &call : Array(row.get("calls", Array()))) { ok &= !call.has("error"); }
			if (!ok) { failed.push_back(row["instance"]); }
		}
		Dictionary replication;
		replication["passed"] = failed.is_empty();
		replication["failed_instances"] = failed;
		r_network["replication"] = replication;
	}
}

Dictionary RAHGameTools::_poll() {
	if (interactive()) {
		RAHGameInstance &game = games[0];
		if (game.poll()) { return _end_session(); }
		if (!game.checkpoint.is_empty() && !game.final_received && !game.killed) {
			Dictionary row = game.checkpoint;
			game.checkpoint = Dictionary();
			if (RAHRegistry::is_error(row)) { return row; }
			for (const String &key : { "run_id", "pid", "physics_fps", "game_tools", "screenshots", "errors", "warnings", "save_result" }) {
				if (game.result.has(key)) { row[key] = game.result[key]; }
			}
			row["calls"] = Array(game.result["calls"]).slice(call_offset);
			return row;
		}
		registry->defer_completion(callable_mp(this, &RAHGameTools::_poll));
		return Dictionary();
	}
	if (network_deadline) { _network_step(); }
	bool pending = false;
	bool all_finished = true;
	for (int i = 0; i < count; i++) {
		RAHGameInstance &game = games[i];
		if (game.active && !game.poll()) {
			pending = true;
			if (!game.final_received && !game.killed) { all_finished = false; }
		}
	}
	// Keep ENet peers alive through the slowest final capture. The game
	// bounds its wait for this acknowledgment to two seconds in finalize().
	if (host_index >= 0 && all_finished) {
		for (int i = 0; i < count; i++) {
			RAHGameInstance &game = games[i];
			if (!game.active || !game.pending_ack) { continue; }
			game.pending_ack = false;
			ScriptEditorDebugger *debugger = Object::cast_to<ScriptEditorDebugger>(ObjectDB::get_instance(game.debugger_id));
			if (debugger && debugger->is_session_active()) { game._ack(debugger); }
		}
	}
	if (pending || network_deadline) {
		registry->defer_completion(callable_mp(this, &RAHGameTools::_poll));
		return Dictionary();
	}
	EditorDebuggerNode::get_singleton()->stop();
	const int size = count;
	count = 0;
	if (size == 1) {
		RAHGameInstance &game = games[0];
		if (!game.failure.is_empty()) { return game.failure; }
		if (!game.plan.checks_3d.is_empty()) {
			game.result["checks_3d"] = RAHChecks3D::report(game.plan, game.result);
		}
		return game.result;
	}
	Dictionary response;
	Array rows;
	for (int i = 0; i < size; i++) {
		RAHGameInstance &game = games[i];
		if (!game.failure.is_empty()) {
			game.result["error"] = game.failure;
			game.result["ended_by"] = "invalid";
		} else if (!game.ready && game.result["ended_by"] == Variant("exited")) {
			game.result["ended_by"] = "startup_failed";
		}
		rows.push_back(game.result);
	}
	if (!games[0].plan.reconnects.is_empty()) {
		network["recovery"] = recovery_report(games[0].plan.reconnects, rows);
	}
	const int check_count = games[0].plan.checks.size();
	report_replication(network, rows, check_count);
	if (!network.is_empty()) { response["network"] = network; }
	response["instances"] = rows;
	return response;
}

void RAHGameTools::register_tools(RAHRegistry *p_registry) {
	registry = p_registry;
	for (const String &name : { "game_run", "game_stop" }) {
		Dictionary descriptor;
		descriptor["name"] = name;
		descriptor["description"] = name == "game_run" ? "Interactive single game: interactive=start pauses before frame one (default duration=60, timeout=300 including pauses, no initial timeline). Reuse run_id with interactive=inspect (optional paths), step (frames default 1, relative timeline, optional GPU capture), resume (real time), pause. Stop with game_stop. Optional log_limit_bytes (1..3145728) reads complete lines from a private game log after exit to avoid debugger clipping. Check truncated and log_bytes. Run a saved scene with Dummy audio, a physics-frame input/call timeline, probes and an optional until condition. Optional audio:{} captures the final stereo mix in data or GPU mode to audio.wav. Optional audio.checks [{from, to, expect: sound or silence}] in seconds, up to 16. Inspect audio.passed, checks, peak, rms and silent (-60 dBFS peak). Collect by run_id. GPU mode supports screenshots {at: [seconds]} and reports screenshot paths, sizes and hashes; data mode returns mode_required for screenshots. Results include whether the game window had focus. Optional view_3d {at: [seconds], nodes?: [scene-relative MeshInstance3D paths], points?: [[x, y]], clearance?: bool} (single noninteractive run only) samples the 3D view at 1..8 distinct physics frames within the run, with at most 16 nodes and 16 points. Supply nodes, points or clearance:true. Clearance scans all eligible meshes for near-plane cuts, returning count and up to 16 paths; returns views_3d rows with frame, t, camera, viewport size, clipped bounds, sampled occlusion, nearest mesh picks and camera_clip_risks (requested meshes cut by the near plane or surrounding the camera in their vertex box and spanning at least 90% of both viewport dimensions). With clearance enabled, check framing and bounds_fraction on requested in-view meshes. A near_cut or inside_bounds warning takes priority over visibility. Confirm risks with GPU frames. Uses the main viewport and current scene only, with undeformed mesh triangles ignoring materials. physics_3d {at: [seconds], nodes?: [collision object paths], rays?: [{from: [x,y,z], to: [x,y,z], collision_mask?, bodies?, areas?, exclude?}]} samples 1..8 distinct frames of a single noninteractive run. Returns physics_3d rows with layers, masks, reported contacts, area overlaps and world-space hits. Up to 16 nodes and 16 rays per sample. motion_3d {at: [seconds], nodes: [scene-relative paths], stuck_distance?: number, forward_axis?: -z or +z} samples 1..16 nodes at 1..8 distinct physics frames of a single noninteractive run. Returns motion_3d rows with Node3D world positions and interval distances, cached navigation agent paths and animation state. Set forward_axis for world facing and alignment with net travel (moving_backward when facing_dot < -0.5). Also inspect backward_distance and backward_fraction across physics steps, even for round trips. Set stuck_distance for a spatial stuck flag and for pursuit_elapsed, pursuit_distance and pursuit_stalled on continuously following agents. Check deliberate waits separately. Defaults: duration=5 (max 600), fps=project physics rate (explicit fps 1..1000), timeout=duration+30 (max 900), save=false. Unsaved scenes require save=true, recorded as a scene_save transaction. Paths are Scene/Node:property:component or Autoload.field. fps sets fixed rendering only; physics timing keeps the project rate (physics_fps in results). Times round to physics frames; duration rounds up. Timeline frames must be below the duration frame count. Pointer events: mouse_button (hold across motion to drag), mouse_motion:true, scroll (up/down/left/right, optional positive factor), touch (finger 0..31, pressed:false to lift), touch_drag (active finger). Each takes position [x, y] and optional position_space: window (default), viewport or normalized (0..1). Calls use {t, call, args}; game tools register before validation after scene readiness. Unknown tools or invalid arguments return bad_argument before simulation. Results include game_tools and calls [{t, frame, tool, result | error}]; handler errors do not stop the timeline. Probes include the final frame on orderly termination; forced termination retains received samples. Windows data or GPU mode: instances (2..4 unique ASCII identifiers) launches private project and user copies. Optional plans [{instance, duration?, timeline?, probes?, screenshots?, audio?}] override shared schedules by name, once per member. Offline only, set a shorter duration per member to batch independent replays. Missing fields inherit, empty arrays clear. GPU screenshots.at accepts up to 128 times per player. Use each player run_id with artifact_collect. Works offline or with network. Read RAH_INSTANCE in each game. Returns instances in input order with individual outcomes. Check host_info.game_instances while pending. Optional network {host, timeout?, checks?, reconnects?} requires network permission. The named host binds loopback ENet. All peers must connect and validate before frame one (default 10 seconds). Check network.status, role, peer_id and peers. Optional network.checks [{path, expected, by?}] paces physics at real time and checks a change to an expected scalar on every peer by the specified simulation second through run end. Inspect network.replication.passed and each instance replication row. Optional network.reconnects [{instance, disconnect, reconnect, by?}] schedules ordered client outages in simulation seconds, paced in real time. Check network.recovery.passed, events and each member membership history. Games must restore their own state. One run or group per sandbox; further calls wait except ping, host_info, debug_read, game_stop, log_read, transaction_list, handoff_status, job_status, job_list, job_cancel and job_result. Windows runs use a job for descendants, with parent-id cleanup and a containment warning if assignment fails; other platforms track only the child. Cleanup waits at most 10 seconds after termination, then reports cleanup_failed; in GPU mode a game that sent its final message but is still closing its window may take until the run timeout plus 10 seconds, and is killed at the timeout with a gpu_close_stall warning. GPU games and the GPU sandbox editor run with --single-window, so dialogs, popups, tooltips and secondary Windows embed in the hidden main window; a Window with force_native cannot be embedded, so its appearance is reported as warning native_window_shown with the node path (it can show on the desktop). The focus result is true if the main window or any non-embedded game Window had OS focus; embedded subwindow focus does not count. Requires the standard SceneTree main loop. Returns busy while a write job holds the lock. Project files are read-only apart from an explicit save; project code can write as usual." : "For a pending group, stop all or supply instance to stop only that member. During network startup any stop cancels the entire group. Ask the game agent to stop; an already finished run keeps its natural outcome and stopped is false. Force termination only if no final message arrives within 2 seconds. Wait for process cleanup, at most 10 seconds with a cleanup_failed warning, before replying. Available while game_run is pending. It also terminates a pending game_run_template (ended_by stopped) unless that run already exited on its own.";
		if (name == "game_run") {
			descriptor["description"] = String(descriptor["description"]) +
					" Optional checks_3d validates movement {model,player,walk,idle}, camera {subject} or pursuit {target,reach,actors:[{body,agent}],hits?:property} over 3..8 scheduled samples in a single duration run. "
					"Camera occlusion findings identify blockers and consecutive samples. With pursuit.hits, probe each body's landed-hit counter at every motion sample. Actors can start in reach and each counter must increase. "
					"Use motion_3d with forward_axis for movement, view_3d with clearance for camera, motion_3d with stuck_distance for pursuit plus matching physics_3d body contacts for two actors. "
					"Inspect checks_3d.passed and each status and findings. Raw samples are retained.";
		}
		descriptor["input_schema"] = RAHGamePlan::schema();
		if (name == "game_stop") {
			Dictionary empty;
			empty["type"] = "object";
			Dictionary instance;
			instance["type"] = "string";
			Dictionary props;
			props["instance"] = instance;
			empty["properties"] = props;
			descriptor["input_schema"] = empty;
		}
		descriptor["contexts"] = Array{ "data", "gpu" };
		descriptor["requires"] = Array{ "external_process" };
		Dictionary annotations;
		annotations["readOnlyHint"] = true;
		annotations["destructiveHint"] = false;
		annotations["idempotentHint"] = false;
		annotations["openWorldHint"] = false;
		descriptor["annotations"] = annotations;
		registry->register_core_tool(descriptor, name == "game_run" ? callable_mp(this, &RAHGameTools::_run) : callable_mp(this, &RAHGameTools::_stop));
	}
}
