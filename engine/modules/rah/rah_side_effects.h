/**************************************************************************/
/*  rah_side_effects.h                                                    */
/**************************************************************************/
/*  Redot Application Harness (RAH). MIT License. See LICENSE.            */
/**************************************************************************/

#pragma once

#include "core/string/ustring.h"
#include "core/templates/hash_map.h"
#include "core/templates/hash_set.h"
#include "core/templates/vector.h"
#include "core/variant/array.h"
#include "core/variant/dictionary.h"
#include "core/variant/variant.h"

// Measured side effects (M6D-D8, M6D-D9): what a call or an adapter step did outside the scene it was asked to edit.
// Shared by the generated-tool observer (M6a) and the adapter recorder (M6d). A plain class: nothing here is bound,
// so the extension API stays as it is.
//
// A Snapshot is taken before and after a window of work. diff() turns the pair into a structured Diff of the
// workspace (res://), the isolated user data (user://), the isolated APPDATA / LOCALAPPDATA / TEMP folders and the
// child processes the editor started. A Watcher running in the same window sees the temporary files that were
// created and removed again, which two snapshots cannot see. Every label a Diff carries is relative (res://..., user://...,
// APPDATA/..., TEMP/...): a host path never leaves this class.
class RAHSideEffects {
public:
	// Scan bounds. call_time() is M6a's bound for a call in a person's editor; replay() is the higher bound of a
	// recording run in the replay sandbox. A scan that hits a bound sets Snapshot::limited.
	struct Limits {
		int max_entries = 10000;
		uint64_t max_bytes = 64ull * 1024 * 1024;
		uint64_t max_file_bytes = 16ull * 1024 * 1024;
		static Limits call_time();
		static Limits replay();
	};

	struct Options {
		Limits limits = Limits::call_time();
		bool workspace = true; // res://, without .git, .rah and .godot (the .godot cache is counted apart).
		bool user = true; // user://.
		// APPDATA, LOCALAPPDATA and TEMP, each only when the variable is set. Ask for this only when those folders are
		// the replay sandbox's own: in a person's session they are the person's.
		bool env_folders = false;
	};

	enum Area {
		AREA_WORKSPACE,
		AREA_USER,
		AREA_APPDATA,
		AREA_TEMP,
	};

	// One child-process observation point (M6D-D8). On Windows it holds the Job Object's TotalProcesses, which counts even
	// a synchronous OS.execute child that has exited again by the time the second snapshot is taken.
	struct ProcessSnapshot {
		bool observed = false; // False where no process observation exists (not Windows).
		bool in_job = false; // The editor runs inside a Job Object, so total counts every process the job ever held.
		bool has_total = false;
		int64_t total = 0; // JOBOBJECT_BASIC_ACCOUNTING_INFORMATION::TotalProcesses.
		int64_t active = 0; // ActiveProcesses of the job, or the number of direct children when not in a job.
		HashMap<int64_t, String> images; // Process id -> image basename (never a full path).
	};

	struct ProcessDiff {
		bool observed = false;
		int started = 0; // Processes started in the window: the job's TotalProcesses delta, else the new direct children.
		int active_delta = 0;
		PackedStringArray images; // Basenames of the processes found running that were not there before, sorted.
		Dictionary to_dictionary() const;
	};

	struct Snapshot {
		bool limited = false; // A scan stopped at a bound; the Diff built from it is a lower bound.
		HashMap<String, String> workspace; // res:// label -> sha256 (or "size:<n>" for a file over the per-file bound).
		HashMap<String, String> user; // user:// label -> same.
		HashMap<String, String> appdata; // APPDATA/... and LOCALAPPDATA/... -> same.
		HashMap<String, String> temp; // TEMP/... -> same.
		HashMap<String, String> cache; // .godot/... -> size only.
		ProcessSnapshot process;
	};

	struct Change {
		String path;
		String before; // sha256 or size stamp; empty when the file did not exist.
		String after; // Empty when the file was deleted.
	};

	struct Section {
		Vector<Change> added;
		Vector<Change> changed;
		Vector<Change> deleted;
		bool is_empty() const { return added.is_empty() && changed.is_empty() && deleted.is_empty(); }
		int size() const { return added.size() + changed.size() + deleted.size(); }
		Dictionary to_dictionary() const;
	};

	struct Diff {
		bool limited = false;
		Section workspace;
		Section user; // user://...
		Section appdata; // APPDATA/..., LOCALAPPDATA/... relative labels.
		Section temp_persistent; // TEMP/... relative labels of files that are still there.
		int cache_added = 0; // .godot/ counts only: the editor's own cache.
		int cache_changed = 0;
		int cache_deleted = 0;
		bool transient_observed = false; // A Watcher ran in the window (Windows only).
		int transient_count = 0; // Files created and removed again in the window.
		bool transient_overflow = false; // The watcher's buffer overflowed: transient_count is a lower bound.
		ProcessDiff process;
		// True when nothing outside the cache changed and no process started.
		bool is_empty() const;
		// Persistent writes outside the workspace: user://, APPDATA and TEMP files that are still there.
		bool has_external_writes() const { return !user.is_empty() || !appdata.is_empty() || !temp_persistent.is_empty(); }
		// Overwritten or deleted files that existed before.
		bool has_destructive_changes() const;
		Dictionary to_dictionary() const;
	};

	// Watches TEMP, APPDATA and LOCALAPPDATA for files that are created and removed again during its lifetime (Windows:
	// ReadDirectoryChangesW on a background thread; elsewhere a no-op with transient_observed() == false). The
	// destructor stops the thread and releases every handle; stop() may be called earlier and again.
	class Watcher {
		struct Impl;
		Impl *impl = nullptr;
		Watcher(const Watcher &) = delete;
		Watcher &operator=(const Watcher &) = delete;

	public:
		Watcher();
		~Watcher();
		// Stops watching and joins the thread. The counts are final afterwards.
		void stop();
		bool transient_observed() const;
		int transient_count() const;
		bool overflowed() const;
	};

	// Two overloads rather than a default argument: a nested type with default member initializers cannot be a default
	// argument inside its own enclosing class.
	static Snapshot snapshot(const Options &p_options);
	static Snapshot snapshot();
	// p_watcher, when given, supplies the transient counts (call stop() on it first, or it is stopped here).
	static Diff diff(const Snapshot &p_before, const Snapshot &p_after, Watcher *p_watcher = nullptr);

	static ProcessSnapshot process_snapshot();
	// Windows: puts this process into a new nested Job Object with no limits, so TotalProcesses counts the children it
	// starts from now on (a process the launcher did not start in a job, such as the unit test runner). True when the
	// process is in a job afterwards; false elsewhere. The job handle stays open for the life of the process.
	static bool ensure_job();
	static ProcessDiff process_diff(const ProcessSnapshot &p_before, const ProcessSnapshot &p_after);

	// The editor's own bookkeeping, and nothing else, each only at the place the editor keeps it: the .godot/editor/ and
	// editor_data/cache/ folders; editor_layout.cfg, project_metadata.cfg, script_editor_cache.cfg and filesystem_cache10
	// directly inside the editor's own folder (Redot or Godot directly inside APPDATA, LOCALAPPDATA or TEMP), not in a
	// subfolder of it and not in user://; that folder's thumbnails/ folder; and, directly inside user://logs/, the
	// engine's log godot.log or redot.log and its rotated copies <base><YYYY-MM-DD>T<HH.MM.SS>.log. An add-on's own
	// notes.log, logs/godot_addon.log, cache/editor_layout.cfg or preview.thumb is never noise. Labels are the relative
	// ones a Diff carries.
	static bool is_editor_noise(const String &p_label);
	// Removes the allowlisted labels and every label that p_calibration (the same work with no operation) changed in the
	// same way; the process counts of p_calibration are subtracted too.
	static void subtract_noise(Diff &r_diff, const Diff &p_calibration);
	static void subtract_noise(Diff &r_diff);

	// M6D-D9. p_diffs holds one noise-subtracted Diff per sample; p_settings_diffs one Dictionary per changed editor
	// or project setting ({key, before, after, restart}); p_undo_actions the editor undo actions the operation
	// recorded. Returns {requires: Array of String, annotations: {readOnlyHint, destructiveHint, idempotentHint}}.
	// readOnlyHint is true only when p_declared_read_only and nothing changed in the workspace, settings, undo history,
	// user data, APPDATA, TEMP or processes. A measurement that was incomplete proves neither read-only nor idempotent:
	// both hints are false when a Diff has limited set, and both are false when a Diff could not observe child
	// processes (process.observed false), whatever p_idempotent_ok says.
	static Dictionary derive_capabilities(const Array &p_declared_requires, const String &p_mode, const Vector<Diff> &p_diffs, const Array &p_settings_diffs, const Array &p_undo_actions, bool p_idempotent_ok, bool p_destructive, bool p_declared_read_only = false);

	// Text resources: the same normalization as tools/rah_diff.py normalize_tscn (without an original), so two saves of the
	// same work compare equal. p_extension is "tscn" or "tres" (a leading dot is ignored); anything else is returned
	// unchanged. Generated uid="uid://..." values, bare uid://... tokens and time-seeded ext/sub resource ids are
	// replaced by numbered placeholders in declaration order.
	static String normalize_text_resource(const String &p_text, const String &p_extension);

	// Path hygiene (M6D-D16): drive letters, Users\ , /home/, UNC and /x/ drive mounts.
	static bool contains_local_path(const String &p_text);
	// The same check on raw bytes (fixture blobs): their ASCII / UTF-8 reading and both alignments of their UTF-16LE
	// reading. Never decodes through the engine's UTF-8 parser, so malformed bytes print nothing.
	static bool bytes_contain_local_path(const Vector<uint8_t> &p_bytes);
	// Replaces local paths with <abs>, hex addresses with <addr>, object ids (Class#123456) and @Class@123 auto-name
	// suffixes with placeholders.
	static String redact_log_line(const String &p_line);

	static String file_sha256(const String &p_abs_path);
	static String text_sha256(const String &p_text);
};
