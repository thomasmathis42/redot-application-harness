/**************************************************************************/
/*  rah_adapters.h                                                        */
/**************************************************************************/
/*  Redot Application Harness (RAH). MIT License. See LICENSE.            */
/**************************************************************************/

#pragma once

#include "rah_side_effects.h"

#include "core/object/object.h"
#include "core/string/ustring.h"
#include "core/templates/hash_map.h"
#include "core/templates/hash_set.h"
#include "core/templates/vector.h"
#include "core/variant/array.h"
#include "core/variant/dictionary.h"
#include "core/variant/variant.h"

class RAHRegistry;

// Verified adapters (M6D-D1..D19): recorded button operations of an add-on, replayed in the launcher's replay sandbox,
// routed to the add-on's own bound method when both are equivalent and to the button otherwise. A plain C++ class: it
// derives from Object only so native callables can point at it; it has no GDCLASS, nothing is bound and it is not a
// singleton, so the extension API stays as it is.
//
// Layout (API 1). A project adapter lives in res://rah/adapters/<id>/, a shipped one in res://addons/<folder>/rah_adapter/;
// both hold .gdignore, adapter.cfg, blobs/<sha256> and <op>/<sample>.json. Verification state lives in
// <state>/adapters/ and never in the project tree.
class RAHAdapters : public Object {
	friend struct RAHAdaptersTestAccess;

public:
	static constexpr int API = 1;
	static constexpr const char *RECORDING_FORMAT = "rah.adapter.recording";
	static constexpr const char *STAGING_FORMAT = "rah.adapter.staging";
	static constexpr const char *REQUEST_FORMAT = "rah.adapter.replay_request";
	static constexpr const char *RESULT_FORMAT = "rah.adapter.replay_result";
	static constexpr int MAX_LOG_LINES = 200;
	static constexpr int MAX_DIFFERENCES = 32;

	// One [op.<key>] section of adapter.cfg.
	struct Op {
		String key;
		String description;
		String binding; // The bound generated tool (<id>_<key>), or empty.
		String route_policy = "auto"; // auto | button
		String route = "button"; // method | button (derived by recording)
		String mode = "data"; // data | gpu
		String base = "project"; // project | minimal
		String isolation = "reset"; // reset | restart
		int timeout_s = 60;
		Dictionary inputs; // name -> JSON schema of one argument.
		Dictionary arg_kinds; // name -> res_path | scene_path | node_address | plain.
		Dictionary method_args; // The bound method's arguments, with whole-value @arg:<name> tokens.
		Array declared_requires;
		Dictionary equivalence_ignore; // editor_history | log | settings | side_effects -> reason.
		Array samples; // Sample names, in order.
		Dictionary compare; // glob -> bytes | normalized | exists | ignore.
		Array derived_requires; // [op] requires: derived (M6D-D9). (requires is a C++20 keyword.)
		Dictionary annotations; // Derived: readOnlyHint, destructiveHint, idempotentHint.
		String ui_fingerprint;
		Dictionary to_dictionary() const;
		static Dictionary from_dictionary(const Dictionary &p_value, const String &p_id, Op &r_op);
	};

	struct Config {
		int api = API;
		String id;
		String plugin_version;
		String addon_hash;
		String redot;
		String rah;
		Vector<Op> ops; // Sorted by key.
		const Op *find(const String &p_key) const;
		int index_of(const String &p_key) const;
	};

	// ---- API 1 format ---------------------------------------------------------------------------------------------

	// Strict parse of adapter.cfg. An empty result means success; else a bad_argument error naming the fault.
	static Dictionary parse_config(const String &p_text, Config &r_config);
	static String write_config(const Config &p_config);
	static Dictionary validate_op(const Op &p_op, const String &p_id);
	// Strict parse of <op>/<sample>.json. p_addon, p_op and p_sample, when not empty, must match.
	static Dictionary parse_recording(const String &p_text, Dictionary &r_recording, const String &p_addon = String(), const String &p_op = String(), const String &p_sample = String());
	static Dictionary validate_recording(const Dictionary &p_recording, const String &p_addon, const String &p_op, const String &p_sample);
	// A method-route op needs method evidence in every sample: {binding: the op's binding, arguments: the op's
	// method_args with the sample's args, outcome}. Empty for a button-route op or valid evidence.
	static Dictionary validate_method_evidence(const Op &p_op, const Dictionary &p_recording);
	// The op's method_args with whole-value @arg: tokens taken from p_args, canonical.
	static Dictionary method_arguments(const Op &p_op, const Dictionary &p_args, Dictionary &r_error);
	static String write_recording(const Dictionary &p_recording);
	// The step keys RAHActionBridge::execute_step reads: action, target, item, value, submit, index, text, column, frames,
	// until, timeout_frames, timeout_s.
	static Dictionary validate_step(const Dictionary &p_step);
	static PackedStringArray step_keys();
	static bool is_valid_key(const String &p_key);

	// ---- Arguments --------------------------------------------------------------------------------------------------

	// {type: object, properties: inputs + save (boolean, default true), required, additionalProperties: false}.
	static Dictionary input_schema(const Op &p_op);
	// Validates p_args (without save) against inputs and arg_kinds. Empty means valid.
	static Dictionary validate_arguments(const Op &p_op, const Dictionary &p_args);
	static Variant canonical(const Variant &p_value);
	static String canonical_text(const Variant &p_value);

	// ---- Outcomes, comparison and routing (M6D-D10) ---------------------------------------------------------------

	// p_path is res://...; the mode a compare glob gives, else normalized for .tscn/.tres and bytes for the rest.
	static String compare_mode(const Op &p_op, const String &p_path);
	// p_expected and p_actual are {outcome, side_effects}, the side effects already reduced by their calibration run
	// (subtract_noise_dictionary); p_noise the calibration side effects, used only as a label filter and never as a
	// second process-count allowance. Routing passes the button run as expected and the method run as actual;
	// verification passes the recording and the replay (p_verify: editor history, dialogs and the undo check always
	// count). Returns {equivalent, differences}.
	static Dictionary compare_outcomes(const Op &p_op, const Dictionary &p_expected, const Dictionary &p_actual, const Dictionary &p_noise, bool p_verify);
	// method only when route_policy is auto, a binding exists and every comparison is equivalent.
	static String decide_route(const Op &p_op, const Array &p_comparisons);
	static String fingerprint(const Dictionary &p_parts);

	// ---- Measurement helpers shared with RAHReplay -------------------------------------------------------------------

	static String state_dir();
	static String content_hash(const String &p_path, bool p_normalized);
	// {added: [{path, raw, normalized?}], changed: [...], deleted: [{path}]}.
	static Dictionary files_outcome(const RAHSideEffects::Section &p_workspace);
	// {errors: [...], warnings: [...], truncated?}: redacted, sorted, at most MAX_LOG_LINES in all.
	static Dictionary log_outcome(const Array &p_lines);
	// {<history label>: {actions: [names], unsaved}}: the global history and every open scene's.
	static Dictionary history_snapshot();
	// {<label>: {added: [names], count, unsaved}} for histories that gained actions or changed their unsaved flag.
	static Dictionary history_diff(const Dictionary &p_before, const Dictionary &p_after);
	static int history_added_count(const Dictionary &p_history);
	// {"project/<key>": value text, "editor/<key>": value text} with the restart flag kept apart.
	static Dictionary settings_snapshot();
	static Array settings_diff(const Dictionary &p_before, const Dictionary &p_after);
	// Saves every open scene with unsaved changes. Returns the paths that failed.
	static Array save_open_scenes();
	static RAHSideEffects::Diff diff_from_dictionary(const Dictionary &p_value);
	static Dictionary subtract_noise_dictionary(const Dictionary &p_effects, const Dictionary &p_noise);
	static bool write_json_atomic(const String &p_path, const Variant &p_value);
	static Dictionary read_json(const String &p_path, Variant &r_value);
	static Dictionary error(const String &p_code, const String &p_message, const Dictionary &p_details = Dictionary());

	// ---- Tool surface -----------------------------------------------------------------------------------------------

	// The four core tools (M6D-D15), all contexts [data, gpu]: addons_adapter_draft, _record, _save, _verify.
	static Array tool_descriptors();
	// The native tool <id>_<op> of a button-route op; requires is the union of the op's declared and derived requires
	// (the registered tool adds the replaced manifest entry's requires).
	static Dictionary adapter_tool_descriptor(const String &p_id, const Op &p_op);

	explicit RAHAdapters(RAHRegistry *p_registry);
	~RAHAdapters();

	// Loads adapters and fingerprints; never replays. scan runs before the generated tools refresh (it decides what
	// adapters replace), sync after it (it registers the adapter tools).
	void scan(bool p_force = false);
	void sync();
	void poll();
	void shutdown();
	bool replaces(const String &p_tool) const { return replaced.has(p_tool); }
	bool is_executing() const { return exec != nullptr; }
	bool owns_job(const String &p_job) const { return job_replays.has(p_job); }
	void cancel_job(const String &p_job);
	Array take_notices();
	// Gate before dispatch: true when p_tool is an adapter tool or a verified binding that may not run now. r_out
	// receives error and details (adapter_unverified or adapter_mismatch) and a one-time notice.
	bool gate(const String &p_tool, Dictionary &r_out);
	Dictionary group_info(const String &p_addon) const;
	Dictionary tool_meta(const String &p_tool) const;
	// addons_enable: starts background verify jobs for unverified ops of the enabled add-ons.
	Array on_enabled(const Array &p_addons);

	// D18 call-time check around a generated (bound) tool call: the workspace delta of the call against the matching
	// recording's method outcome (compare "ignore" first, then expected files absent from the delta, of another kind or
	// with other content, and unexpected extra writes, changes and deletions, then the error state). An incomplete
	// (limited) workspace scan is a difference too, never a match.
	void before_call(const String &p_tool, const Dictionary &p_args);
	void after_call(const String &p_tool, const Variant &p_result, Dictionary &r_output);
	// p_expected_files: path -> {kind, raw, normalized?}; p_actual_files: path -> written | deleted (the call's delta).
	// Membership is checked both ways: an expected path must be in the delta with its kind (a matching file the call did
	// not touch does not count), and a delta path must be expected.
	static Array call_time_differences(const Op &p_op, const Dictionary &p_expected_files, const Dictionary &p_actual_files);
	// The capabilities a verified method route needs besides its descriptor's: the derived and declared requires of
	// every op bound to the tool.
	Array required_capabilities(const String &p_tool) const;

	// Core tool handlers.
	Dictionary draft(const Dictionary &p_args);
	Dictionary record(const Dictionary &p_args, const String &p_job);
	Dictionary save(const Dictionary &p_args);
	Dictionary verify(const Dictionary &p_args, const String &p_job);

private:
	struct OpState {
		String addon;
		String source; // shipped | project
		String root; // res:// folder of the adapter that supplies this op.
		Op op;
		Vector<Dictionary> recordings; // In samples order.
		Array recording_errors;
		String fingerprint;
		Dictionary pins; // What the fingerprint was built from.
		String state = "unverified";
		Dictionary diff;
		bool hung = false;
	};
	struct Adapter {
		String id;
		String folder;
		String version;
		String stamp;
		String source_stamp; // Sizes and times of the adapter folders and the add-on's manifests.
		String addon_hash;
		bool shipped = false;
		bool project = false;
		Array shadowed;
		Array errors;
		Vector<String> order;
		HashMap<String, OpState> ops;
	};
	struct Pending {
		uint64_t replay = 0;
		String job;
		String kind; // record | verify
		String addon;
		Vector<String> ops;
		Dictionary request;
		Dictionary context; // Record: the staged op, samples and blobs.
		HashMap<String, String> op_fingerprints; // Verify: op key -> fingerprint when the job started.
		bool background = false;
	};
	struct CallCheck {
		String key;
		String sample;
		Dictionary expected_files; // path -> {kind, raw, normalized}
		bool expected_errors = false;
		RAHSideEffects::Snapshot before; // The workspace before the call.
	};
	struct Exec;

	RAHRegistry *registry = nullptr;
	HashMap<String, Adapter> adapters;
	HashSet<String> replaced;
	HashMap<String, String> adapter_tools; // tool -> addon/op
	// generated tool -> addon/op of every method-route op bound to it, sorted. One op per method binding: a tool bound
	// by more than one op is gated as a mismatch and never called through any of them.
	HashMap<String, Vector<String>> bindings;
	HashMap<String, String> previous_replaced_owner;
	Dictionary persisted; // addon/op -> {fingerprint, state, diff}
	bool persisted_loaded = false;
	HashMap<uint64_t, Pending> pending;
	HashMap<String, uint64_t> job_replays;
	HashMap<String, String> verify_requested; // addon/op|fingerprint -> job id (empty when none could start)
	HashMap<String, String> adapter_tool_text; // tool -> canonical descriptor it was registered with
	HashSet<String> noticed;
	HashSet<String> hung_tools;
	Array notices;
	uint64_t next_replay = 0;
	uint64_t last_scan_msec = 0;
	bool scanning = false;
	bool inflight_checked = false;
	Exec *exec = nullptr;
	HashMap<String, CallCheck> call_checks;
	String test_state_dir; // RAHAdaptersTestAccess only.

	String _state_dir() const;
	void _load_persisted();
	bool _save_persisted();
	void _set_state(OpState &r_state, const String &p_state, const Dictionary &p_diff = Dictionary(), bool p_notice = true);
	void _notice(const String &p_kind, const OpState &p_state, const String &p_message);
	void _check_inflight();
	Adapter _load_adapter(const String &p_id, const String &p_folder, const Adapter *p_previous, bool p_force = false);
	Dictionary _load_source(const String &p_root, const String &p_id, Config &r_config, HashMap<String, Vector<Dictionary>> &r_recordings, HashMap<String, String> &r_bytes, Array &r_errors);
	static String _tree_stamp(const Vector<String> &p_roots);
	static String _addon_hash(const String &p_folder, String &r_stamp, const String &p_previous_stamp, const String &p_previous_hash);
	static String _plugin_version(const String &p_folder);
	static String _binding_pin(const String &p_id, const String &p_folder, const String &p_binding);
	// sha256 of the bound tool's registered descriptor, "missing" when it is not registered, empty without a binding.
	String _binding_descriptor(const String &p_binding) const;
	// {plugin_version, addon_hash, binding_pin, binding_descriptor} of the add-on and binding as they are now.
	Dictionary _record_pins(const String &p_addon, const String &p_folder, const String &p_binding) const;
	OpState *_find(const String &p_key);
	const OpState *_find(const String &p_key) const;
	String _folder_of(const String &p_addon) const;
	bool _addon_enabled(const String &p_addon) const;
	String _start_background_verify(const String &p_addon, const String &p_op);
	// The addon/op bound to p_tool; empty when no op or more than one op is bound to it.
	String _bound_op(const String &p_tool) const;
	// What a method run of p_binding needs: its registered descriptor's requires and its manifest entry's.
	Array _binding_requires(const String &p_addon, const String &p_binding) const;
	// The tool of a button-route op: adapter_tool_descriptor plus the requires of the manifest entry it replaces.
	Dictionary _button_descriptor(const OpState &p_state) const;

	Dictionary _send_request(Pending &r_pending, const Dictionary &p_request, int p_runs, const String &p_mode, const String &p_base, const String &p_folder, int p_deadline_s);
	void _finish_pending(Pending &r_pending, const Dictionary &p_reply);
	Dictionary _finish_record(Pending &r_pending, const Dictionary &p_result);
	Dictionary _finish_verify(Pending &r_pending, const Dictionary &p_result, const String &p_status);
	static Dictionary _run_by_name(const Array &p_runs, const String &p_name);
	Dictionary _record_plan(const Dictionary &p_args, Op &r_op, Array &r_samples, Dictionary &r_blobs);
	Dictionary _verify_plan(const OpState &p_state, Array &r_runs, Dictionary &r_blobs);

	Dictionary _invoke_button(const Dictionary &p_args, const String &p_tool);
	Dictionary _continue_button();
	Dictionary _end_button(const Dictionary &p_failure);
	// Saves the open scenes this call changed (undo version moved, or clean before and unsaved now). A scene unsaved
	// before the call is never saved; when the call changed it too it is listed in r_left_unsaved. Returns the failures.
	static Array _save_changed_scenes(const HashMap<String, uint64_t> &p_versions_before, const HashSet<String> &p_pre_unsaved, Array &r_left_unsaved);
	// After a failed call: closes open undo actions, undoes the actions the call added (per history, back to
	// p_undo_counts) and reloads every scene that was clean before the call from its file.
	static Dictionary _unwind_button(const HashSet<String> &p_pre_unsaved, const HashMap<int, int> &p_undo_counts);
};
