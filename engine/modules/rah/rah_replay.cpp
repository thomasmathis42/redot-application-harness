/**************************************************************************/
/*  rah_replay.cpp                                                        */
/**************************************************************************/
/*  Redot Application Harness (RAH). MIT License. See LICENSE.            */
/**************************************************************************/

#include "rah_replay.h"

#include "rah_adapters.h"
#include "rah_log_capture.h"
#include "rah_read_support.h"
#include "rah_registry.h"

#include "core/crypto/crypto_core.h"
#include "core/io/dir_access.h"
#include "core/io/file_access.h"
#include "core/os/os.h"
#include "editor/editor_data.h"
#include "editor/editor_node.h"
#include "editor/editor_undo_redo_manager.h"
#include "editor/file_system/editor_file_system.h"

using Read = RAHReadSupport;

namespace {

const char *LOG_ID = "rah-replay-run";
const int MAX_SETTLE_FRAMES = 1200;
const int MAX_BASELINE_FILES = 20000;
const int MAX_BASELINE_DEPTH = 24;
const uint64_t MAX_BASELINE_BYTES = 512ull * 1024 * 1024;

bool decode_base64(const String &p_text, Vector<uint8_t> &r_bytes) {
	const CharString source = p_text.ascii();
	if (source.length() == 0) {
		r_bytes.clear();
		return true;
	}
	const size_t capacity = size_t(source.length()) / 4 * 3 + 3;
	r_bytes.resize(capacity);
	size_t length = 0;
	if (CryptoCore::b64_decode(r_bytes.ptrw(), capacity, &length, (const uint8_t *)source.get_data(), source.length()) != OK) {
		r_bytes.clear();
		return false;
	}
	r_bytes.resize(length);
	return true;
}

String sha256_of(const Vector<uint8_t> &p_bytes) {
	unsigned char hash[32];
	static const uint8_t empty = 0;
	CryptoCore::sha256(p_bytes.is_empty() ? &empty : p_bytes.ptr(), p_bytes.size(), hash);
	return String::hex_encode_buffer(hash, 32);
}

bool store(const String &p_path, const Vector<uint8_t> &p_bytes) {
	if (DirAccess::make_dir_recursive_absolute(p_path.get_base_dir()) != OK) {
		return false;
	}
	Ref<FileAccess> file = FileAccess::open(p_path, FileAccess::WRITE);
	if (file.is_null()) {
		return false;
	}
	const bool stored = p_bytes.is_empty() || file->store_buffer(p_bytes);
	file->close();
	return stored && file->get_error() == OK;
}

// The bytes of a file. READ_FAILED when it cannot be opened or read to its end, READ_TOO_LARGE (nothing read) when it
// holds more than p_max_bytes.
enum ReadResult {
	READ_DONE,
	READ_FAILED,
	READ_TOO_LARGE,
};

ReadResult read_file(const String &p_path, uint64_t p_max_bytes, Vector<uint8_t> &r_bytes) {
	r_bytes.clear();
	Ref<FileAccess> file = FileAccess::open(p_path, FileAccess::READ);
	if (file.is_null()) {
		return READ_FAILED;
	}
	const uint64_t length = file->get_length();
	if (length > p_max_bytes) {
		return READ_TOO_LARGE;
	}
	if (length == 0) {
		return READ_DONE;
	}
	if (length > uint64_t(INT32_MAX) || r_bytes.resize(int64_t(length)) != OK) {
		r_bytes.clear();
		return READ_FAILED;
	}
	if (file->get_buffer(r_bytes.ptrw(), length) != length) {
		r_bytes.clear();
		return READ_FAILED;
	}
	return READ_DONE;
}

// True when the file is there, readable and holds exactly p_bytes.
bool file_holds(const String &p_path, const Vector<uint8_t> &p_bytes) {
	Vector<uint8_t> current;
	return read_file(p_path, uint64_t(p_bytes.size()), current) == READ_DONE && current == p_bytes;
}

// Every workspace file (without .godot, .git and .rah), as res:// labels. False when the list is not the whole
// workspace: a folder could not be opened or listed, a folder lies below the depth bound, or the file bound was reached.
// The files found so far are listed all the same.
bool list_workspace(const String &p_folder, Vector<String> &r_files, int p_depth = 0) {
	if (p_depth > MAX_BASELINE_DEPTH) {
		return false;
	}
	Ref<DirAccess> dir = DirAccess::open(p_folder);
	if (dir.is_null() || dir->list_dir_begin() != OK) {
		return false;
	}
	bool complete = true;
	for (String name = dir->get_next(); !name.is_empty(); name = dir->get_next()) {
		if (name == "." || name == ".." || name == ".godot" || name == ".git" || name == ".rah" || dir->is_link(name)) {
			continue;
		}
		const String path = p_folder.path_join(name);
		if (dir->current_is_dir()) {
			if (!list_workspace(path, r_files, p_depth + 1)) {
				complete = false;
			}
		} else if (r_files.size() < MAX_BASELINE_FILES) {
			r_files.push_back(path);
		} else {
			complete = false;
			break;
		}
	}
	dir->list_dir_end();
	return complete;
}

// The first pass's side effects with the second pass's added: every file change the second pass made (a path already
// listed keeps the later hash), its processes and its transient files. limited carries over.
Dictionary merge_side_effects(const Dictionary &p_first, const RAHSideEffects::Diff &p_again) {
	RAHSideEffects::Diff merged = RAHAdapters::diff_from_dictionary(p_first);
	const auto merge = [](RAHSideEffects::Section &r_into, const RAHSideEffects::Section &p_from) {
		const auto add = [](Vector<RAHSideEffects::Change> &r_list, const RAHSideEffects::Change &p_change) {
			for (int i = 0; i < r_list.size(); i++) {
				if (r_list[i].path == p_change.path) {
					r_list.write[i].after = p_change.after;
					return;
				}
			}
			r_list.push_back(p_change);
		};
		for (const RAHSideEffects::Change &change : p_from.added) {
			add(r_into.added, change);
		}
		for (const RAHSideEffects::Change &change : p_from.changed) {
			add(r_into.changed, change);
		}
		for (const RAHSideEffects::Change &change : p_from.deleted) {
			add(r_into.deleted, change);
		}
	};
	merge(merged.workspace, p_again.workspace);
	merge(merged.user, p_again.user);
	merge(merged.appdata, p_again.appdata);
	merge(merged.temp_persistent, p_again.temp_persistent);
	merged.limited = merged.limited || p_again.limited;
	merged.process.observed = merged.process.observed && p_again.process.observed;
	merged.process.started += p_again.process.started;
	merged.process.active_delta += p_again.process.active_delta;
	for (const String &image : p_again.process.images) {
		if (!merged.process.images.has(image)) {
			merged.process.images.push_back(image);
		}
	}
	merged.process.images.sort();
	merged.transient_observed = merged.transient_observed || p_again.transient_observed;
	merged.transient_count += p_again.transient_count;
	merged.transient_overflow = merged.transient_overflow || p_again.transient_overflow;
	return merged.to_dictionary();
}

Dictionary error_of(const Dictionary &p_error) {
	Dictionary error;
	error["message"] = p_error.get("message", "replay step failed");
	error["details"] = p_error.get("details", Dictionary());
	return error;
}

} // namespace

bool RAHReplay::requested() {
	OS *os = OS::get_singleton();
	return os && !os->get_environment("RAH_REPLAY_IO").is_empty() && !os->get_environment("RAH_REPLAY_ID").is_empty();
}

RAHReplay::RAHReplay() {
	OS *os = OS::get_singleton();
	io = os->get_environment("RAH_REPLAY_IO");
	id = uint64_t(MAX(int64_t(0), os->get_environment("RAH_REPLAY_ID").to_int()));
	run = MAX(1, int(os->get_environment("RAH_REPLAY_RUN").to_int()));
	runs_total = MAX(1, int(os->get_environment("RAH_REPLAY_RUNS").to_int()));
}

RAHReplay::~RAHReplay() {
	_release();
}

RAHSideEffects::Options RAHReplay::_options() {
	RAHSideEffects::Options options;
	options.limits = RAHSideEffects::Limits::replay();
	options.workspace = true;
	options.user = true;
	options.env_folders = true; // The replay sandbox's own APPDATA, LOCALAPPDATA and TEMP.
	return options;
}

bool RAHReplay::_files_idle() {
	EditorFileSystem *files = EditorFileSystem::get_singleton();
	return !(files && (files->is_scanning() || files->is_importing()));
}

Dictionary RAHReplay::_normalized(const RAHSideEffects::Snapshot &p_snapshot) {
	Dictionary result;
	int budget = 2048;
	for (const KeyValue<String, String> &file : p_snapshot.workspace) {
		const String extension = file.key.get_extension().to_lower();
		if ((extension == "tscn" || extension == "tres") && budget-- > 0) {
			result[file.key] = RAHAdapters::content_hash(file.key, true);
		}
	}
	return result;
}

bool RAHReplay::_same_workspace(const RAHSideEffects::Snapshot &p_expected, const Dictionary &p_expected_normalized, const RAHSideEffects::Snapshot &p_actual) {
	if (p_expected.workspace.size() != p_actual.workspace.size()) {
		return false;
	}
	for (const KeyValue<String, String> &file : p_expected.workspace) {
		const String *actual = p_actual.workspace.getptr(file.key);
		if (!actual) {
			return false;
		}
		if (*actual == file.value) {
			continue;
		}
		// Text resources compare normalized: a save may renumber generated ids.
		if (!p_expected_normalized.has(file.key) || String(p_expected_normalized[file.key]) != RAHAdapters::content_hash(file.key, true)) {
			return false;
		}
	}
	return true;
}

Dictionary RAHReplay::plan(const Dictionary &p_request, int p_run, int p_runs, Array &r_runs) {
	r_runs.clear();
	if (String(p_request.get("format", "")) != RAHAdapters::REQUEST_FORMAT) {
		return Read::error("bad_argument", "not a replay request");
	}
	const Array all = p_request.get("runs", Array());
	const String isolation = p_request.get("isolation", "reset");
	if (all.is_empty()) {
		return Read::error("bad_argument", "the replay request has no runs");
	}
	if (isolation == "restart") {
		if (p_runs != all.size() || p_run < 1 || p_run > all.size()) {
			return Read::error("bad_argument", "RAH_REPLAY_RUN and RAH_REPLAY_RUNS do not match the planned runs");
		}
		r_runs.push_back(all[p_run - 1]);
		return Dictionary();
	}
	if (isolation != "reset") {
		return Read::error("bad_argument", "isolation must be reset or restart");
	}
	r_runs = all.duplicate();
	return Dictionary();
}

Dictionary RAHReplay::materialize(const Array &p_fixtures, const Dictionary &p_blobs) {
	for (const Variant &item : p_fixtures) {
		const Dictionary fixture = item;
		const String path = fixture.get("path", "");
		const String blob = fixture.get("blob", "");
		String checked;
		if (!path.begins_with("res://") || !Read::path(path, checked).is_empty() || path.begins_with("res://.godot")) {
			return Read::error("bad_argument", "a fixture path must stay in the project");
		}
		Vector<uint8_t> bytes;
		if (!p_blobs.has(blob) || !decode_base64(p_blobs[blob], bytes) || sha256_of(bytes) != blob) {
			return Read::error("bad_argument", "a fixture blob is missing or damaged: " + path);
		}
		if (!store(checked, bytes)) {
			return Read::error("io_failed", "could not write fixture " + path);
		}
	}
	return Dictionary();
}

Dictionary RAHReplay::aggregate(const String &p_io, uint64_t p_id, int p_runs, Array &r_runs) {
	r_runs.clear();
	for (int index = 1; index <= p_runs; index++) {
		Variant value;
		const String path = p_io.path_join("results").path_join(itos(p_id) + "-run-" + itos(index) + ".json");
		const Dictionary failure = RAHAdapters::read_json(path, value);
		if (!failure.is_empty() || value.get_type() != Variant::DICTIONARY) {
			return Read::error("not_found", "partial result " + itos(index) + " is missing");
		}
		r_runs.push_back(Dictionary(value).get("result", Dictionary()));
	}
	return Dictionary();
}

void RAHReplay::tick(bool p_editor_ready) {
	if (ticking || finished) {
		return;
	}
	struct Guard {
		bool &flag;
		explicit Guard(bool &p_flag) :
				flag(p_flag) { flag = true; }
		~Guard() { flag = false; }
	} guard(ticking);

	switch (phase) {
		case PHASE_WAIT_READY: {
			if (!p_editor_ready) {
				return;
			}
			_load();
		} break;
		case PHASE_NEXT_RUN: {
			current++;
			if (current >= runs.size()) {
				phase = PHASE_WRITE;
				return;
			}
			_begin_run();
		} break;
		case PHASE_SETTLE_FILES: {
			frames++;
			idle = _files_idle() ? idle + 1 : 0;
			if (idle >= 3 || frames > MAX_SETTLE_FRAMES) {
				_activate();
			}
		} break;
		case PHASE_STEPS: {
			if (OS::get_singleton()->get_ticks_msec() > deadline_msec) {
				_fail_run(Read::error("timeout", "the run did not finish within its timeout"));
				return;
			}
			if (step < 0 || !state.pending) {
				step++;
				if (step >= steps.size()) {
					frames = 0;
					idle = 0;
					phase = PHASE_SETTLE;
					return;
				}
				const Dictionary failure = RAHActionBridge::execute_step(addon, folder, steps[step], *session, state);
				if (RAHActionBridge::is_error(failure)) {
					_fail_run(failure);
				}
				return;
			}
			Dictionary step_result;
			if (RAHActionBridge::step_tick(*session, state, step_result) && RAHActionBridge::is_error(step_result)) {
				_fail_run(step_result);
			}
		} break;
		case PHASE_SETTLE: {
			frames++;
			if (session) {
				// As on the live route: a dialog that opens late, after the last step, is answered (or refused) by the
				// same handlers as during the steps.
				const Dictionary late = session->poll();
				if (!late.is_empty()) {
					_fail_run(late);
					return;
				}
			}
			const bool quiet = _files_idle() && !(session && session->has_unanswered());
			idle = quiet ? idle + 1 : 0;
			const int minimum = kind == "calibration" ? 10 : 3;
			const bool settled = frames >= minimum && idle >= 3;
			if (!settled && frames <= MAX_SETTLE_FRAMES) {
				return;
			}
			if (session) {
				// The final check, also when the frame limit ran out: a window the steps opened that is still visible
				// (answered or not) and a history with an open action fail the run. Nothing is captured around them.
				const Dictionary left = session->finish();
				if (!left.is_empty()) {
					_fail_run(left);
					return;
				}
			}
			_capture();
		} break;
		case PHASE_WRITE: {
			_write();
		} break;
		case PHASE_DONE:
			break;
	}
}

void RAHReplay::_load() {
	Variant value;
	Dictionary failure = RAHAdapters::read_json(io.path_join("requests").path_join(itos(id) + ".json"), value);
	if (failure.is_empty() && value.get_type() != Variant::DICTIONARY) {
		failure = Read::error("bad_argument", "the replay request is not an object");
	}
	if (failure.is_empty()) {
		request = value;
		if (RAHAdapters::canonical(request.get("id", Variant())) != Variant(int64_t(id))) {
			failure = Read::error("bad_argument", "the replay request id does not match RAH_REPLAY_ID");
		}
	}
	if (failure.is_empty()) {
		failure = plan(request, run, runs_total, runs);
	}
	if (!failure.is_empty()) {
		fatal = error_of(failure);
		phase = PHASE_WRITE;
		return;
	}
	addon = request.get("addon", "");
	folder = request.get("folder", "");
	reset = String(request.get("isolation", "reset")) != "restart";
	if (RAHRegistry *registry = RAHRegistry::get_singleton()) {
		registry->refresh_generated_tools();
		registry->set_addons_enabled(Array{ addon }, true);
	}
	if (reset && runs.size() > 1) {
		_take_baseline();
	}
	phase = PHASE_NEXT_RUN;
}

void RAHReplay::_take_baseline() {
	baseline.clear();
	Vector<String> files;
	// A baseline is whole only when every folder was listed and every file read to its end. A folder that could not be
	// opened or lies below the depth bound, the file or byte bound, and a file that could not be read all leave it
	// limited: the reset between runs is incomplete then, and the job says so instead of reporting a clean reset.
	baseline_limited = !list_workspace("res://", files);
	uint64_t bytes = 0;
	for (const String &path : files) {
		Vector<uint8_t> content;
		const ReadResult status = read_file(path, MAX_BASELINE_BYTES - bytes, content);
		if (status == READ_TOO_LARGE) {
			baseline_limited = true;
			break;
		}
		if (status == READ_FAILED) {
			baseline_limited = true; // Not held: the reset can neither restore it nor tell it from a new file.
			continue;
		}
		bytes += uint64_t(content.size());
		baseline[path] = content;
	}
}

void RAHReplay::_restore_baseline() {
	HashSet<String> touched;
	bool failed = false;
	// With a limited baseline a file the baseline does not hold may be one the project had all along: never deleted.
	if (!baseline_limited) {
		Vector<String> files;
		if (!list_workspace("res://", files)) {
			// A folder that could not be listed (or lies below a bound) may hold a file a run added: it stays, so the
			// reset is not complete.
			failed = true;
		}
		for (const String &path : files) {
			if (!baseline.has(path)) {
				if (DirAccess::remove_absolute(path) != OK || FileAccess::exists(path)) {
					failed = true;
				}
				touched.insert(path);
			}
		}
	}
	for (const KeyValue<String, Vector<uint8_t>> &file : baseline) {
		// A file that is missing, cannot be read or holds other bytes is written again, and read back.
		if (!file_holds(file.key, file.value)) {
			if (!store(file.key, file.value) || !file_holds(file.key, file.value)) {
				failed = true;
			}
			touched.insert(file.key);
		}
	}
	if (failed) {
		restore_failed = true;
	}
	if (EditorNode *editor = EditorNode::get_singleton()) {
		EditorData &data = EditorNode::get_editor_data();
		for (int i = 0; i < data.get_edited_scene_count(); i++) {
			const String path = data.get_scene_path(i);
			if (!path.is_empty() && touched.has(path) && FileAccess::exists(path)) {
				editor->reload_scene(path);
			}
		}
	}
	if (EditorUndoRedoManager *manager = EditorUndoRedoManager::get_singleton()) {
		manager->clear_history(EditorUndoRedoManager::INVALID_HISTORY, false);
	}
	if (EditorFileSystem *file_system = EditorFileSystem::get_singleton()) {
		file_system->scan_changes();
	}
}

void RAHReplay::_begin_run() {
	spec = runs[current];
	kind = spec.get("kind", "");
	args = spec.get("args", Dictionary());
	result = Dictionary();
	result["name"] = spec.get("name", "");
	result["kind"] = kind;
	result["op"] = spec.get("op", "");
	result["sample"] = spec.get("sample", "");
	if (kind == "method") {
		result["binding"] = spec.get("binding", "");
		result["arguments"] = spec.get("arguments", Dictionary());
	}
	result["ok"] = false;
	second_pass = false;
	if (kind != "calibration" && kind != "button" && kind != "method") {
		_fail_run(Read::error("bad_argument", "unknown run kind '" + kind + "'"));
		return;
	}
	if (reset && current > 0) {
		_restore_baseline();
		if (restore_failed) {
			result["restore_failed"] = true;
		}
		if (baseline_limited) {
			result["baseline_limited"] = true;
		}
	}
	const Dictionary failure = materialize(spec.get("fixtures", Array()), request.get("blobs", Dictionary()));
	if (!failure.is_empty()) {
		_fail_run(failure);
		return;
	}
	if (EditorFileSystem *file_system = EditorFileSystem::get_singleton()) {
		file_system->scan_changes();
	}
	frames = 0;
	idle = 0;
	phase = PHASE_SETTLE_FILES;
}

void RAHReplay::_activate() {
	Dictionary failure;
	Dictionary substitution_error;
	steps = RAHActionBridge::substitute_args(spec.get("steps", Array()), args, substitution_error);
	dialogs = RAHActionBridge::substitute_args(spec.get("dialogs", Array()), args, substitution_error);
	if (!substitution_error.is_empty()) {
		_fail_run(substitution_error);
		return;
	}
	failure = RAHActionBridge::apply_editor_state(spec.get("editor_state", Dictionary()), args);
	if (!failure.is_empty()) {
		_fail_run(failure);
		return;
	}
	if (kind == "button") {
		if (spec.has("ui") && !Dictionary(spec["ui"]).is_empty()) {
			failure = RAHActionBridge::verify_ui_pins(addon, folder, spec["ui"]);
			if (!failure.is_empty()) {
				_fail_run(failure);
				return;
			}
			result["ui"] = spec["ui"];
		} else {
			// Recording: pin the roots and controls the steps name, before anything is activated.
			const RAHActionBridge::Discovery discovery = RAHActionBridge::discover(addon, folder);
			Dictionary roots;
			Array controls;
			for (const Variant &item : steps) {
				const Dictionary entry = item;
				if (String(entry.get("action", "")) == "wait") {
					continue;
				}
				const Dictionary target = entry.get("target", Dictionary());
				Node *node = nullptr;
				Array candidates;
				failure = RAHActionBridge::resolve_locator(addon, folder, target, node, candidates);
				if (!failure.is_empty()) {
					_fail_run(failure);
					return;
				}
				const String root_id = target.get("root", "");
				if (const RAHActionBridge::Root *root = discovery.find_root(root_id)) {
					roots[root_id] = root->fingerprint;
				}
				Dictionary pin;
				pin["locator"] = target;
				pin["fingerprint"] = root_id == "tool_menu" && String(target.get("path", ".")) != "." ? ("tool_menu_item|" + String(target["path"])).sha256_text() : RAHActionBridge::control_fingerprint(node);
				controls.push_back(pin);
			}
			Dictionary ui;
			ui["roots"] = roots;
			ui["controls"] = controls;
			result["ui"] = ui;
		}
	}
	Dictionary pre_hashes;
	for (const Variant &item : Array(spec.get("fixtures", Array()))) {
		const String path = Dictionary(item).get("path", "");
		pre_hashes[path] = RAHAdapters::content_hash(path, false);
	}
	result["pre_hashes"] = pre_hashes;
	before = RAHSideEffects::snapshot(_options());
	normalized_before = _normalized(before);
	watcher = memnew(RAHSideEffects::Watcher);
	settings_before = RAHAdapters::settings_snapshot();
	history_before = RAHAdapters::history_snapshot();
	if (RAHLogCapture *capture = RAHLogCapture::get_singleton()) {
		capture->begin_job(LOG_ID);
		capturing_log = true;
	}
	deadline_msec = OS::get_singleton()->get_ticks_msec() + uint64_t(MAX(int64_t(1), int64_t(spec.get("timeout_s", 60)))) * 1000;
	frames = 0;
	idle = 0;
	if (kind == "calibration") {
		phase = PHASE_SETTLE; // Idle frames only: nothing is activated.
	} else if (kind == "method") {
		if (session) {
			memdelete(session);
		}
		// Monitor method runs too: a method is not allowed to leave a window or an undo action open when it settles.
		session = memnew(RAHActionBridge::DialogSession(addon, folder, Array()));
		RAHRegistry *registry = RAHRegistry::get_singleton();
		Dictionary call;
		if (!registry) {
			call["ok"] = false;
			call["error"] = "no registry";
		} else {
			const Dictionary output = registry->call_tool(spec.get("binding", ""), spec.get("arguments", Dictionary()));
			call["ok"] = output.get("ok", false);
			if (!bool(call["ok"])) {
				call["error"] = RAHSideEffects::redact_log_line(output.get("error", "tool error"));
				call["code"] = Dictionary(output.get("details", Dictionary())).get("code", "");
			}
		}
		result["call"] = call;
		phase = PHASE_SETTLE;
	} else {
		_start_steps();
	}
}

void RAHReplay::_start_steps() {
	if (session) {
		memdelete(session);
	}
	if (watchdog) {
		memdelete(watchdog);
	}
	session = memnew(RAHActionBridge::DialogSession(addon, folder, dialogs));
	watchdog = memnew(RAHActionBridge::ModalWatchdog(5000));
	step = -1;
	state = RAHActionBridge::StepState();
	phase = PHASE_STEPS;
}

String RAHReplay::_undo_check(const Dictionary &p_history, const RAHSideEffects::Snapshot &p_after) {
	const int added = RAHAdapters::history_added_count(p_history);
	EditorUndoRedoManager *manager = EditorUndoRedoManager::get_singleton();
	if (added == 0 || !manager) {
		return "n/a";
	}
	RAHSideEffects::Options options = _options();
	options.user = false;
	options.env_folders = false;
	const Dictionary normalized_after = _normalized(p_after);
	for (int i = 0; i < added; i++) {
		manager->undo();
	}
	RAHAdapters::save_open_scenes();
	const bool undone = _same_workspace(before, normalized_before, RAHSideEffects::snapshot(options));
	for (int i = 0; i < added; i++) {
		manager->redo();
	}
	RAHAdapters::save_open_scenes();
	const bool redone = _same_workspace(p_after, normalized_after, RAHSideEffects::snapshot(options));
	return undone && redone ? "restores" : "differs";
}

void RAHReplay::_capture() {
	if (second_pass) {
		// Idempotence: a second application of the same steps changes nothing more, anywhere the first is measured:
		// no file in the workspace, user data, APPDATA or TEMP (kept, or created and removed again), no child process,
		// no setting and no undo action. It is claimed only from a whole measurement: a scan that stopped at a bound,
		// a temporary-file watcher that did not run or overflowed, unobserved child processes, or a scene that could
		// not be saved after either application all leave it unproven.
		const Dictionary again_history = RAHAdapters::history_diff(second_history_before, RAHAdapters::history_snapshot());
		const Array again_save_failures = RAHAdapters::save_open_scenes();
		RAHSideEffects::Diff again = RAHSideEffects::diff(second_before, RAHSideEffects::snapshot(_options()), watcher);
		if (watcher) {
			memdelete(watcher);
			watcher = nullptr;
		}
		RAHSideEffects::subtract_noise(again); // The static allowlist of the editor's own bookkeeping only.
		const Array again_settings = RAHAdapters::settings_diff(second_settings_before, RAHAdapters::settings_snapshot());
		Dictionary outcome = result.get("outcome", Dictionary());
		Array save_failures = Array(outcome.get("save_failures", Array())).duplicate();
		const bool saved = save_failures.is_empty() && again_save_failures.is_empty();
		const bool files_unchanged = again.workspace.is_empty() && again.user.is_empty() && again.appdata.is_empty() && again.temp_persistent.is_empty();
		const bool transient_clean = again.transient_observed && again.transient_count == 0 && !again.transient_overflow;
		const bool processes_clean = again.process.observed && again.process.started == 0;
		// An unsaved flag alone is not counted: the save between the two applications cleared it, so a second
		// application that marks the scene unsaved again only puts back what the first one left.
		const bool editor_unchanged = again_settings.is_empty() && RAHAdapters::history_added_count(again_history) == 0;
		outcome["idempotent"] = files_unchanged && transient_clean && processes_clean && editor_unchanged && saved && !again.limited;
		// A scene the second application left unsaveable is reported with the first application's.
		for (const Variant &path : again_save_failures) {
			if (!save_failures.has(path)) {
				save_failures.push_back(path);
			}
		}
		if (!save_failures.is_empty()) {
			outcome["save_failures"] = save_failures;
		}
		result["outcome"] = outcome;
		// What the second pass did is part of what the operation can do: it joins the sample's measured side effects.
		result["side_effects"] = merge_side_effects(result.get("side_effects", Dictionary()), again);
		_finish_run();
		return;
	}
	// History before the save, so the unsaved flags say what the operation left.
	const Dictionary history = RAHAdapters::history_diff(history_before, RAHAdapters::history_snapshot());
	const Array save_failures = RAHAdapters::save_open_scenes();
	const RAHSideEffects::Snapshot after = RAHSideEffects::snapshot(_options());
	const RAHSideEffects::Diff diff = RAHSideEffects::diff(before, after, watcher);
	memdelete(watcher);
	watcher = nullptr;
	Dictionary outcome;
	outcome["files"] = RAHAdapters::files_outcome(diff.workspace);
	outcome["history"] = history;
	outcome["settings"] = RAHAdapters::settings_diff(settings_before, RAHAdapters::settings_snapshot());
	Array lines;
	if (capturing_log) {
		if (RAHLogCapture *capture = RAHLogCapture::get_singleton()) {
			lines = capture->end_job(LOG_ID);
		}
		capturing_log = false;
	}
	outcome["log"] = RAHAdapters::log_outcome(lines);
	outcome["dialogs_seen"] = session ? session->dialogs_seen() : Array();
	if (!save_failures.is_empty()) {
		outcome["save_failures"] = save_failures;
	}
	if (kind == "method") {
		outcome["call"] = result.get("call", Dictionary());
	}
	outcome["undo_check"] = kind == "button" && bool(spec.get("undo_check", false)) ? _undo_check(history, after) : String("n/a");
	result["outcome"] = outcome;
	result["side_effects"] = diff.to_dictionary();
	if (diff.limited) {
		result["limited"] = true;
	}
	result["ok"] = kind != "method" || bool(Dictionary(result.get("call", Dictionary())).get("ok", false));
	if (kind == "method" && !bool(result["ok"])) {
		result["error"] = Read::error("method_failed", Dictionary(result["call"]).get("error", "the bound method failed"));
	}
	if (kind == "button" && bool(spec.get("idempotence", false))) {
		second_pass = true;
		second_settings_before = RAHAdapters::settings_snapshot();
		second_history_before = RAHAdapters::history_snapshot();
		second_before = RAHSideEffects::snapshot(_options());
		watcher = memnew(RAHSideEffects::Watcher);
		frames = 0;
		idle = 0;
		_start_steps();
		return;
	}
	_finish_run();
}

void RAHReplay::_fail_run(const Dictionary &p_error) {
	if (session) {
		// A failed run leaves no window behind for the next one: every dialog its steps opened that is still visible
		// is closed, as the live route does.
		session->close_opened();
	}
	if (second_pass) {
		// A failing second application is not idempotent; the recorded first application stands, and whatever the
		// second one did before it failed joins the measured side effects.
		RAHSideEffects::Diff again = RAHSideEffects::diff(second_before, RAHSideEffects::snapshot(_options()), watcher);
		if (watcher) {
			memdelete(watcher);
			watcher = nullptr;
		}
		RAHSideEffects::subtract_noise(again);
		result["side_effects"] = merge_side_effects(result.get("side_effects", Dictionary()), again);
		Dictionary outcome = result.get("outcome", Dictionary());
		outcome["idempotent"] = false;
		result["outcome"] = outcome;
		_finish_run();
		return;
	}
	result["ok"] = false;
	result["error"] = error_of(p_error);
	if (session) {
		result["dialogs_seen"] = session->dialogs_seen();
	}
	_finish_run();
}

void RAHReplay::_release() {
	if (session) {
		memdelete(session);
		session = nullptr;
	}
	if (watchdog) {
		memdelete(watchdog);
		watchdog = nullptr;
	}
	if (watcher) {
		memdelete(watcher);
		watcher = nullptr;
	}
	if (capturing_log) {
		if (RAHLogCapture *capture = RAHLogCapture::get_singleton()) {
			capture->end_job(LOG_ID);
		}
		capturing_log = false;
	}
}

void RAHReplay::_finish_run() {
	_release();
	results.push_back(RAHAdapters::canonical(result));
	if (!reset) {
		Dictionary partial;
		partial["run"] = run;
		partial["result"] = RAHAdapters::canonical(result);
		RAHAdapters::write_json_atomic(io.path_join("results").path_join(itos(id) + "-run-" + itos(run) + ".json"), partial);
	}
	phase = PHASE_NEXT_RUN;
}

void RAHReplay::_write() {
	_release();
	Dictionary output;
	output["format"] = RAHAdapters::RESULT_FORMAT;
	output["id"] = int64_t(id);
	if (!fatal.is_empty()) {
		output["status"] = "error";
		output["error"] = fatal;
		output["runs"] = results;
	} else if (!reset) {
		if (run < runs_total) {
			phase = PHASE_DONE;
			finished = true;
			exit_code = 0;
			return; // The last run writes the final result.
		}
		Array all;
		const Dictionary failure = aggregate(io, id, runs_total, all);
		output["status"] = failure.is_empty() ? "done" : "error";
		if (!failure.is_empty()) {
			output["error"] = error_of(failure);
		}
		output["runs"] = all;
	} else {
		output["status"] = "done";
		output["runs"] = results;
	}
	if (baseline_limited) {
		output["baseline_limited"] = true;
	}
	if (restore_failed) {
		output["restore_failed"] = true;
	}
	RAHAdapters::write_json_atomic(io.path_join("results").path_join(itos(id) + ".json"), output);
	phase = PHASE_DONE;
	finished = true;
	exit_code = 0;
}
