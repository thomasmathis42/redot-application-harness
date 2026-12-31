/**************************************************************************/
/*  Redot Application Harness (RAH). MIT License. See LICENSE.            */
/**************************************************************************/

#pragma once

#include "rah_motion_3d.h"
#include "rah_read_support.h"
#include "core/error/error_macros.h"
#include "core/io/file_access.h"
#include "scene/main/node.h"
#include "scene/main/scene_tree.h"
#include "scene/main/window.h"

#include <atomic>

class RAHGameRegistry;

// Parsing is shared by the editor, game agent and unit tests. No project code runs here.
struct RAHGamePlan {
	bool interactive = false;
	int fps = 60;
	int physics_fps = 60;
	int render_frames = 302;
	int frames = 300;
	double timeout = 35;
	String host;
	double network_timeout = 10;
	Array checks;
	Array reconnects;
	Array timeline;
	Array probes;
	Array screenshots;
	bool capture_audio = false;
	Array audio_checks;
	Dictionary until;
	// Optional view_3d request: sampler input {nodes?, points?} and physics frames.
	Dictionary view_3d;
	Vector<int> view_frames;
	Dictionary physics_3d;
	Vector<int> physics_frames;
	Dictionary motion_3d;
	Vector<int> motion_frames;
	Dictionary checks_3d;
	static Dictionary schema();
	static bool needs_gpu(const Dictionary &p_args);
	static Dictionary parse(const Dictionary &p_args, RAHGamePlan &r_plan, int p_physics_fps = 60);
	static Dictionary split_path(const String &p_path, String &r_node, Vector<StringName> &r_properties);
	static bool read_path(Node *p_scene, Node *p_root, const String &p_path, Variant &r_value);
};

class RAHGameAudio {
	Ref<FileAccess> file;
	String path;
	Array checks;
	int rate = 0;
	int fps = 0;
	int peak = 0;
	int64_t squares = 0;
	int64_t written = 0;
	int64_t at_frame(int p_frame) const { return (int64_t(p_frame) * rate + fps / 2) / fps; }

public:
	static void prepare_driver();
	static void drain_stopped_playbacks();
	bool begin(const String &p_folder, const RAHGamePlan &p_plan);
	bool mix(int p_frame);
	bool finish(Dictionary &r_result);
};

class RAHGame : public Node {
	GDCLASS(RAHGame, Node);
	friend class RAHGameTree;
	friend struct RAHGameTestAccess;
	String run_id;
	bool offline = false;
	bool more_plans = false; // A batch moves on to its next plan instead of quitting.
	String record_prefix;
	std::atomic<uint64_t> record_bytes{ 0 };
	RAHGamePlan plan;
	RAHMotion3D motion;
	RAHGameAudio audio;
	bool _capture_folder(String &r_root) const;
	RAHReadSupport::Encoder encoder;
	RAHGameRegistry *registry = nullptr; // Owned by the instrumented main loop.
	bool configured = false;
	bool start_received = false;
	bool finished = false;
	bool signal_fired = false;
	bool acknowledged = false;
	String final_message;
	Dictionary final_result;
	uint64_t paced_start_usec = 0;
	String instance_name;
	int server_port = 0;
	ObjectID managed_peer;
	Dictionary last_membership;
	void _network_frame(int p_frame);
	Dictionary _check_replication();
	// A paused game pumps the debugger at a physics boundary without advancing the tree.
	int pause_frame = 0; // -1 while running in real time
	int event_count = 0;
	HashSet<int> active_touches;
	Dictionary command;
	void _interactive_frame();
	Dictionary _step(const Dictionary &p_args);
	Dictionary _snapshot(const Array &p_paths);
	Dictionary _validate_events(const Array &p_events) const;
	int timeline_index = 0;
	int last_mouse_frame = -1;
	Vector2 last_mouse_position;
	HashMap<int, Vector2> touch_positions;
	int screenshot_index = 0;
	bool screenshot_pending = false;
	bool had_focus = false;
	String finish_after_screenshot;
	Variant until_after_screenshot;
	void _capture_screenshots();
	// Every game-owned Window (the root and each Window added later) reports OS-level focus
	// and natively shown windows; embedded subwindows never take OS focus or a native surface.
	Vector<ObjectID> watched_windows;
	HashSet<ObjectID> native_reported;
	void _watch_window(Window *p_window);
	void _node_added(Node *p_node);
	void _window_focused(ObjectID p_window);
	void _window_visibility_changed(ObjectID p_window);
	void _check_native(Window *p_window);
	// Validates the state root and each output segment before any write.
	static bool _output_directory(const String &p_state_root, const String &p_run_directory, String &r_directory);
	std::atomic<int> frame{ 0 };
	ObjectID initial_scene;
	ErrorHandlerList error_handler;
	static Error _capture(void *p_user, const String &p_message, const Array &p_args, bool &r_captured);
	static void _error(void *p_user, const char *p_function, const char *p_file, int p_line, const char *p_error, const char *p_description, bool p_editor_notify, ErrorHandlerType p_type);
	void _send(const String &p_message, const Variant &p_data);
	void _send_final(const String &p_message, const Dictionary &p_data);
	void _configure(const Dictionary &p_args);
	void _signal() { signal_fired = true; }
	void _input(const Dictionary &p_event);
	Dictionary _call(const Dictionary &p_event, int p_frame);
	int last_view_frame = -1;
	void _sample_view();
	void _sample_physics(int p_frame);
	void _sample(bool p_final);
	void _finish(const String &p_reason, const Variant &p_until = Variant());
	void _before_frame();
	void _after_frame();

protected:
	static void _bind_methods() {}
	void _notification(int p_what);

public:
	static String argument_run_id();
	explicit RAHGame(const String &p_run_id = String(), bool p_offline = false);
	~RAHGame();
};

// A module-only bootstrap hook. All simulation still delegates to SceneTree. The
// explicit main-loop argument avoids a runtime patch and starts before physics frame 1.
class RAHGameTree : public SceneTree {
	GDCLASS(RAHGameTree, SceneTree);
	friend struct RAHGameTestAccess;
	RAHGame *agent = nullptr;
	RAHGameRegistry *registry = nullptr;
	bool holding_physics = false;
	Variant offline_plan;
	void _finish_startup();
	void _create_agent(const String &p_id, bool p_offline);
	void _start_offline(Dictionary p_args);
	// An offline JSON array runs its plans in order, each on a new instance of the main
	// scene. This is not a sandbox: state that cannot be restored ends the process with a
	// nonzero exit code, and the caller must then run every plan in its own process.
	Array batch;
	int batch_index = 0;
	int batch_steps = 0; // Physics steps in this main loop iteration.
	int batch_wait = 0; // Iterations left before the next plan starts.
	bool batch_failed = false;
	String batch_scene;
	Array batch_state;
	PackedStringArray batch_files;
	String _batch_setup_problem() const;
	String _batch_leftovers() const;
	Array _batch_state() const;
	void _start_batch_plan(Node *p_scene);
	void _clear_batch_plan();
	void _next_batch_plan();
	void _fail_batch(const String &p_reason);
	static void _batch_iteration_end(void *p_tree);

protected:
	static void _bind_methods() {}

public:
	RAHGameTree();
	~RAHGameTree();
	void initialize() override;
	bool physics_process(double p_time) override;
	bool process(double p_time) override;
	void iteration_end() override;
	void finalize() override;
};
