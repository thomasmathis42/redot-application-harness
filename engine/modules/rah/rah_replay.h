/**************************************************************************/
/*  rah_replay.h                                                          */
/**************************************************************************/
/*  Redot Application Harness (RAH). MIT License. See LICENSE.            */
/**************************************************************************/

#pragma once

#include "rah_action_bridge.h"
#include "rah_side_effects.h"

#include "core/string/ustring.h"
#include "core/templates/hash_map.h"
#include "core/variant/array.h"
#include "core/variant/dictionary.h"

// The replay editor of verified adapters (M6D-D4). The launcher starts it with RAH_REPLAY_IO, RAH_REPLAY_ID,
// RAH_REPLAY_RUN and RAH_REPLAY_RUNS and without RAH_PORT, so no MCP server runs. Once the editor is ready and its first
// scan is done, it reads <RAH_REPLAY_IO>/requests/<id>.json, runs the planned sub-runs frame by frame (driven by
// RAHEditorPlugin's process notification), writes <RAH_REPLAY_IO>/results/<id>.json atomically and asks the editor to
// exit with code 0. A plain class: nothing here is bound.
//
// isolation "reset" runs every sub-run in this one editor and puts the workspace bytes back between runs; "restart"
// runs sub-run RAH_REPLAY_RUN (1-based) only, writes results/<id>-run-<r>.json, and the last run also writes the final
// results/<id>.json from all the partial ones.
//
// A sub-run is {name, kind: calibration | button | method, op, sample, args, fixtures, editor_state, steps?, dialogs?,
// ui?, undo_check?, idempotence?, timeout_s?, binding?, arguments?}. Its result is {name, kind, op, sample, ok, error?,
// outcome: {files, history, undo_check, settings, log, dialogs_seen, save_failures?, idempotent?, call?}, side_effects
// (raw), ui?, pre_hashes}. save_failures lists the scenes that could not be saved after the steps (of either application
// when idempotence is measured). idempotent is true only when the second application was measured whole and changed
// nothing: no file kept or created and removed again, no child process, no setting, no undo action, with the
// temporary-file watcher and the process observation running and every scene saved after both applications.
//
// After the last step a button run settles: late dialogs are answered by the run's handlers, and the run fails (never
// captures) when a dialog fails, or when a window the steps opened is still visible once the editor is idle or the
// settle frame limit ran out.
class RAHReplay {
	friend struct RAHReplayTestAccess;

public:
	// True when this editor was started as a replay editor.
	static bool requested();

	RAHReplay();
	~RAHReplay();

	// Advances the replay by one frame. Re-entrant calls (a ProgressDialog iterating the main loop inside a step) return
	// at once.
	void tick(bool p_editor_ready);
	bool is_finished() const { return finished; }
	int get_exit_code() const { return exit_code; }

	// The sub-runs this editor executes: all of them for reset, sub-run p_run (1-based) for restart. An empty result
	// means success.
	static Dictionary plan(const Dictionary &p_request, int p_run, int p_runs, Array &r_runs);
	// Writes fixture bytes from the request's blobs ({sha256: base64}). An empty result means success.
	static Dictionary materialize(const Array &p_fixtures, const Dictionary &p_blobs);
	// Collects results/<id>-run-1..n.json into one run list.
	static Dictionary aggregate(const String &p_io, uint64_t p_id, int p_runs, Array &r_runs);

private:
	enum Phase {
		PHASE_WAIT_READY,
		PHASE_NEXT_RUN,
		PHASE_SETTLE_FILES,
		PHASE_STEPS,
		PHASE_SETTLE,
		PHASE_WRITE,
		PHASE_DONE,
	};

	String io;
	uint64_t id = 0;
	int run = 1;
	int runs_total = 1;
	Dictionary request;
	String addon;
	String folder;
	bool reset = true;
	Array runs;
	Array results;
	int current = -1;
	Phase phase = PHASE_WAIT_READY;
	bool ticking = false;
	bool finished = false;
	int exit_code = 0;
	Dictionary fatal;

	// The workspace as it was before the first sub-run (reset isolation). baseline_limited: the baseline is not the whole
	// workspace (a file, byte or depth bound was reached, a folder could not be opened or listed, or a file could not be
	// read), so files it does not hold are neither deleted nor restored and the reset is incomplete. restore_failed: the
	// reset could not list the whole workspace again, or a delete or a write of it failed (a written file is read back).
	// Either is reported in the result and fails the record or verify job.
	HashMap<String, Vector<uint8_t>> baseline;
	bool baseline_limited = false;
	bool restore_failed = false;

	// The current sub-run.
	Dictionary spec;
	Dictionary result;
	String kind;
	Dictionary args;
	Array steps;
	Array dialogs;
	int step = -1;
	RAHActionBridge::StepState state;
	RAHActionBridge::DialogSession *session = nullptr;
	RAHActionBridge::ModalWatchdog *watchdog = nullptr;
	RAHSideEffects::Watcher *watcher = nullptr;
	RAHSideEffects::Snapshot before;
	Dictionary normalized_before;
	Dictionary settings_before;
	Dictionary history_before;
	bool capturing_log = false;
	bool second_pass = false;
	// The second (idempotence) pass measures everything the first one does: files in every area, processes, settings
	// and undo history.
	RAHSideEffects::Snapshot second_before;
	Dictionary second_settings_before;
	Dictionary second_history_before;
	int frames = 0;
	int idle = 0;
	uint64_t deadline_msec = 0;

	static RAHSideEffects::Options _options();
	static Dictionary _normalized(const RAHSideEffects::Snapshot &p_snapshot);
	static bool _same_workspace(const RAHSideEffects::Snapshot &p_expected, const Dictionary &p_expected_normalized, const RAHSideEffects::Snapshot &p_actual);
	static bool _files_idle();

	void _load();
	void _take_baseline();
	void _restore_baseline();
	void _begin_run();
	void _activate();
	void _start_steps();
	void _capture();
	String _undo_check(const Dictionary &p_history, const RAHSideEffects::Snapshot &p_after);
	void _fail_run(const Dictionary &p_error);
	void _finish_run();
	void _release();
	void _write();
};
