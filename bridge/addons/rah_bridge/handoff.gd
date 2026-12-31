# Handoff check, apply, revert, staging and the restore store. A handoff is atomic: every
# entry is checked first; if any entry is refused nothing is written. The write phase makes
# a restore point first, then uses a verified temp and an aside
# rename with restoration on failed placement, logs every action in
# the restore manifest before and after it runs, and rolls back by the current hash of every
# planned path if one fails.
extends RefCounted

const EditorState := preload("editor_state.gd")

const MANIFEST_FORMAT: int = 3
const OPS: PackedStringArray = ["add", "change", "delete", "move"]
const SIDECARS: PackedStringArray = [".uid", ".import"]
const PROJECT_FILE: String = "res://project.godot"
const PRESETS_FILE: String = "res://export_presets.cfg"
const SELF_PREFIX: String = "res://addons/rah_bridge/"
const REFUSED_FOLDERS: PackedStringArray = [".godot", ".git", ".svn", ".hg"]
const STOCK_OPEN_DETAIL: String = "save or close it in the editor, then apply again"
const STAGE_CHUNK_MAX: int = 16 * 1024 * 1024
const STAGE_HANDOFF_MAX: int = 2 * 1024 * 1024 * 1024
const STAGE_TOTAL_MAX: int = 4 * 1024 * 1024 * 1024
const STAGE_MAX_AGE_SEC: int = 24 * 3600
const COPY_CHUNK: int = 16 * 1024 * 1024
const RETRY_TOTAL_MSEC: int = 2000
const RETRY_FIRST_MSEC: int = 10
const SHADER_LIKE: PackedStringArray = ["gdshader", "gdshaderinc", "tres", "res"]
const NO_DEPENDENCY_EXTENSIONS: PackedStringArray = ["gd", "gdc", "uid", "import", "txt", "md", "json", "cfg", "csv", "ini", "godot"]
## Text files searched for the exact res:// path or uid:// text of a deleted or moved file.
const TEXT_EXTENSIONS: PackedStringArray = ["gd", "gdshader", "gdshaderinc", "cfg", "json", "tscn", "tres", "godot", "import", "txt", "csv", "md"]
const TEMP_PREFIX: String = ".rah-tmp-"
const ASIDE_MARK: String = ".rah-old-"
const OUTCOMES_DIR: String = "outcomes"
## InputEvent classes an input action may hold, with the documented properties the bridge
## copies when it rebuilds each event. Everything else in the text is refused.
const INPUT_EVENT_PROPERTIES: Dictionary = {
	"InputEventKey": ["device", "window_id", "alt_pressed", "shift_pressed", "ctrl_pressed", "meta_pressed", "command_or_control_autoremap", "pressed", "keycode", "physical_keycode", "key_label", "unicode", "location", "echo"],
	"InputEventMouseButton": ["device", "window_id", "alt_pressed", "shift_pressed", "ctrl_pressed", "meta_pressed", "command_or_control_autoremap", "button_mask", "position", "global_position", "factor", "button_index", "canceled", "pressed", "double_click"],
	"InputEventJoypadButton": ["device", "button_index", "pressure", "pressed"],
	"InputEventJoypadMotion": ["device", "axis", "axis_value"],
	"InputEventScreenTouch": ["device", "window_id", "index", "position", "canceled", "pressed", "double_tap"],
}

var _state: EditorState
var _restore_root: String
var _staging_root: String
var _project_id: String
var _instance_id: String
var _project_root: String
var _case_insensitive: bool = false
var _active_manifest: Dictionary = {}
var _rng: Crypto = Crypto.new()
var _hex64: RegEx = RegEx.create_from_string("^[0-9a-f]{64}$")
var _id_pattern: RegEx = RegEx.create_from_string("^[A-Za-z0-9_-]{1,80}$")
var _base64_pattern: RegEx = RegEx.create_from_string("^[A-Za-z0-9+/]*={0,2}$")
var _short_name_pattern: RegEx = RegEx.create_from_string("~[0-9]")
var _resource_extensions: Dictionary = {}
var _listing_cache: Dictionary = {}
var _outcomes: Dictionary = {}
var _replace_count: int = 0
var _done_count: int = 0
var _recovery_sidecars: Array[Dictionary] = []

# Test hooks, armed by the plugin only when the editor runs with RAH_BRIDGE_TEST=1.
var test_force_aside: bool = false
var test_after_write: Dictionary = {}
var test_delay_msec: int = 0
var test_delay_phase: String = "respond"
var test_fail_write: Dictionary = {}
var test_crash_after: int = -1
var test_before_replace: Dictionary = {}
var test_corrupt_nth: int = 0
var test_fail_outcome: bool = false
var _active_corrupt_nth: int = 0
var _active_fail_write: Dictionary = {}
var _active_crash_after: int = -1


func _init(state: EditorState, data_dir: String, project_id: String, instance_id: String) -> void:
	_state = state
	_project_id = project_id
	_instance_id = instance_id
	_restore_root = data_dir.path_join("restore").path_join(project_id)
	_staging_root = data_dir.path_join("staging").path_join(project_id)
	_project_root = ProjectSettings.globalize_path("res://").replace("\\", "/").simplify_path().rstrip("/")
	var dir: DirAccess = DirAccess.open("res://")
	_case_insensitive = OS.get_name() in ["Windows", "macOS"] or (dir != null and not dir.is_case_sensitive("res://"))
	for extension: String in ResourceLoader.get_recognized_extensions_for_type(""):
		if not (extension in NO_DEPENDENCY_EXTENSIONS):
			_resource_extensions[extension.to_lower()] = true


# --- Public entry points ------------------------------------------------------------------

## Housekeeping at enable: deletes staging folders older than 24 h, settles restore points
## a crashed editor left in the write or finish phase, resolves recorded leftover temp and
## aside files in the project, reports unrecorded ones, and lists restore points that are
## incomplete or only partially reverted.
func on_enable() -> Dictionary:
	var removed: int = 0
	var now: int = int(Time.get_unix_time_from_system())
	if DirAccess.dir_exists_absolute(_staging_root):
		for name: String in _list_dirs(_staging_root):
			var folder: String = _staging_root.path_join(name)
			var stamp_file: String = folder.path_join("stamp")
			var created: int = 0
			if FileAccess.file_exists(stamp_file):
				created = FileAccess.get_file_as_string(stamp_file).strip_edges().to_int()
			else:
				created = int(FileAccess.get_modified_time(folder))
			if now - created > STAGE_MAX_AGE_SEC:
				_remove_tree(folder)
				removed += 1
	var manifests: Array = _all_manifests()
	var interrupted: Array = []
	var recovery_errors: Array = []
	for manifest: Dictionary in manifests:
		if manifest.get("phase", "final") != "final":
			if _settle_interrupted(manifest):
				interrupted.append(manifest["restore_id"])
			else:
				recovery_errors.append(manifest["restore_id"])
	var leftovers: Dictionary = _resolve_leftovers(manifests)
	for manifest: Dictionary in manifests:
		if manifest.get("sidecar_restore_pending", false) or manifest.get("generated_recovery_pending", false):
			_recovery_sidecars.append(manifest)
	var pending: Array = []
	for point: Dictionary in list_restore_points()["restore_points"]:
		if point["state"] == "incomplete" or point["state"] == "partially_reverted":
			pending.append(point["restore_id"])
	return {
		"staging_removed": removed, "pending_restore_points": pending, "interrupted": interrupted,
		"leftovers_resolved": leftovers["resolved"], "leftovers_unresolved": leftovers["unresolved"],
		"leftovers_unrecorded": leftovers["unrecorded"], "recovery_errors": recovery_errors,
	}


func recovery_pending() -> bool:
	return not _recovery_sidecars.is_empty()


## Startup imports can finish after enable. Settle sidecars once that scan finishes,
## before accepting a new write; completed final points never enter this queue.
func finish_recovery() -> bool:
	for manifest: Dictionary in _recovery_sidecars:
		if manifest.get("generated_recovery_pending", false):
			_record_generated(manifest, true)
			manifest["generated_recovery_pending"] = false
			if not _write_manifest(manifest):
				return false
		if manifest.get("sidecar_restore_pending", false) and not _restore_preserved_sidecars(manifest):
			return false
	_recovery_sidecars.clear()
	return true


## Per-entry verdicts apply would give; writes nothing.
func check(body: Dictionary) -> Dictionary:
	if not (body.get("changes") is Array):
		return {"error": "changes must be an array"}
	var plan: Dictionary = _evaluate(body["changes"], str(body.get("handoff_id", "")))
	var refused: Array = plan["refused"]
	return {
		"status": "refused" if not refused.is_empty() else "ok",
		"verdicts": plan["verdicts"], "refused": refused, "warnings": plan["warnings"],
	}


## Returns {"response": Dictionary} when finished, or {"job": Job} to poll each frame.
## Every accepted handoff_id gets a recorded outcome: a restore point once the write phase
## starts, or an outcome record (state refused or failed) when nothing was written.
func apply(body: Dictionary, local_version: Dictionary) -> Dictionary:
	var handoff_id: String = str(body.get("handoff_id", ""))
	if not (body.get("handoff_id") is String) or _id_pattern.search(handoff_id) == null:
		return {"response": {"error": "handoff_id must be 1-80 letters, digits, '-' or '_'"}}
	if not (body.get("changes") is Array):
		return _outcome_response(handoff_id, "refused", _result("refused", [], [{"path": null, "reason": "invalid", "detail": "changes must be an array"}], null, []))
	var warnings: Array = []
	if not _versions_match(local_version, body.get("version_info"), warnings):
		var mismatch: Dictionary = _result("version_mismatch", [], [], null, warnings)
		return _outcome_response(handoff_id, "refused", mismatch)
	var plan: Dictionary = _evaluate(body["changes"], handoff_id)
	warnings.append_array(plan["warnings"])
	if not plan["refused"].is_empty():
		var refusal: Dictionary = _result("refused", [], plan["refused"], null, warnings)
		return _outcome_response(handoff_id, "refused", refusal)
	_arm_write_hooks()
	var manifest: Dictionary = _make_manifest(handoff_id, plan["actions"])
	manifest["warnings"] = warnings
	var saved: String = _save_restore_point(manifest)
	if not saved.is_empty():
		var response: Dictionary = _result("failed", [], [{"path": null, "reason": "write_failed", "detail": saved}], null, warnings)
		var failed_paths: Array = _before_failures(manifest)
		response["rollback"] = {"complete": failed_paths.is_empty(), "failed": failed_paths}
		return _outcome_response(handoff_id, "failed", response)
	_clear_outcome(handoff_id)
	_crash_if_armed()
	var failure: Dictionary = _perform(plan["actions"], manifest)
	if not failure.is_empty():
		var rollback: Dictionary = _rollback(manifest)
		var detail: String = str(failure["detail"])
		detail += "; rolled back" if rollback["complete"] else "; rollback incomplete, revert the restore point again"
		var changed: bool = str(failure["detail"]).begins_with("changed_during_apply")
		var response: Dictionary = _result("refused" if changed else "failed", [], [{"path": failure["path"], "reason": "changed_during_apply" if changed else "write_failed", "detail": detail}], manifest["restore_id"], warnings)
		manifest["status"] = response["status"]
		manifest["refused"] = response["refused"]
		if not _write_manifest(manifest):
			response["status"] = "failed"
		response["rollback"] = rollback
		return {"response": response}
	manifest["complete"] = true
	if not _write_manifest(manifest):
		return {"response": _manifest_failure(manifest, warnings)}
	_run_test_after_write()
	var job: Job = Job.new(self, manifest, plan, warnings, false, test_delay_msec, test_delay_phase)
	test_delay_msec = 0
	test_delay_phase = "respond"
	return {"job": job}


## Restores a restore point. Refuses (writing nothing) when a planned path is neither in
## its before nor in its after state, when another resource depends on a file it would
## remove, or when an affected file is open and unsafe to touch, unless `force` is true. A
## forced revert first saves the current state of everything it touches as a new restore
## point (`pre_revert_restore_id`).
func revert(body: Dictionary) -> Dictionary:
	var restore_id: String = str(body.get("restore_id", ""))
	var force: bool = bool(body.get("force", false))
	if not _valid_restore_id(restore_id):
		return {"response": {"error": "restore_id is required"}}
	var manifest: Dictionary = _read_manifest(restore_id)
	if manifest.is_empty():
		return {"response": _result("refused", [], [{"path": null, "reason": "not_found", "detail": "no restore point " + restore_id}], restore_id, [])}
	if manifest.get("reverted", false):
		return {"response": _result("refused", [], [{"path": null, "reason": "already_reverted", "detail": "restore point was reverted already"}], restore_id, [])}
	if _state_of(manifest) == "finishing":
		return {"response": _result("refused", [], [{"path": null, "reason": "finishing", "detail": "the handoff is still finishing; revert it once its state is final"}], restore_id, [])}
	var warnings: Array = []
	var refused: Array = _revert_conflicts(manifest, force, warnings)
	if not refused.is_empty():
		return {"response": _result("refused", [], refused, restore_id, warnings)}
	var missing: Array = _verify_restore_copies(manifest)
	if not missing.is_empty():
		var response: Dictionary = _result("failed", [], missing, restore_id, warnings)
		response["state"] = _state_of(manifest)
		return {"response": response}
	if not _save_sidecar_survivors(manifest):
		return {"response": _result("failed", [], [{"path": null, "reason": "write_failed", "detail": "could not preserve pre-existing sidecars before the revert scan"}], restore_id, warnings)}
	_arm_write_hooks()
	var extra: Dictionary = {}
	var pre_revert: Dictionary = {}
	if force:
		pre_revert = _save_pre_revert_point(manifest)
		if pre_revert.has("error"):
			return {"response": _result("failed", [], [{"path": null, "reason": "write_failed", "detail": pre_revert["error"]}], restore_id, warnings)}
		extra["pre_revert_restore_id"] = pre_revert["restore_id"]
	manifest["instance_id"] = _instance_id
	manifest["phase"] = "reverting"
	manifest["sidecar_restore_pending"] = true
	if not _write_manifest(manifest):
		return {"response": _result("failed", [], [{"path": null, "reason": "write_failed", "detail": "could not journal the revert before writing"}], restore_id, warnings)}
	_crash_if_armed()
	var outcome: Dictionary = _restore(manifest, force)
	manifest["reverted"] = outcome["failed"].is_empty()
	manifest["partially_reverted"] = not manifest["reverted"]
	manifest["reverted_time"] = int(Time.get_unix_time_from_system())
	if not outcome["failed"].is_empty():
		manifest["phase"] = "final"
	var recorded: bool = _write_manifest(manifest)
	if not pre_revert.is_empty():
		if not _seal_pre_revert_point(pre_revert):
			recorded = false
	if outcome["settings_restored_by_key"]:
		extra["settings_restored_by_key"] = true
		warnings.append({"code": "settings_restored_by_key", "path": PROJECT_FILE, "detail": "project.godot changed after the apply; only the handed-off keys were restored"})
	for leftover: String in outcome["leftovers"]:
		_warn(warnings, "leftover_file", leftover, "a temporary or aside file could not be removed; the bridge removes it at the next enable")
	if not outcome["failed"].is_empty() or not recorded:
		var detail: String = "could not restore: " + ", ".join(PackedStringArray(outcome["failed"])) if not outcome["failed"].is_empty() else "the restore point manifest could not be updated"
		var response: Dictionary = _result("failed", outcome["restored"], [{"path": null, "reason": "write_failed", "detail": detail}], restore_id, warnings)
		response["state"] = "partially_reverted" if not outcome["failed"].is_empty() else _state_of(manifest)
		response.merge(extra)
		return {"response": response}
	var plan: Dictionary = {
		"touched": outcome["touched"], "reimport": outcome["reimport"],
		"scene_reloads": outcome["scene_reloads"], "script_reloads": outcome["script_reloads"],
		"cached_scripts": outcome["cached_scripts"], "restored": outcome["restored"], "extra": extra,
	}
	var job: Job = Job.new(self, manifest, plan, warnings, true, 0, "respond")
	return {"job": job}


## Restore points (newest last) followed by the outcome records of handoffs that were
## refused or failed before any write (`restore_id` null).
func list_restore_points() -> Dictionary:
	var points: Array = []
	for manifest: Dictionary in _all_manifests():
		points.append(_summary(manifest))
	points.sort_custom(func(a: Dictionary, b: Dictionary) -> bool: return int(a["time"]) < int(b["time"]))
	var outcomes: Array = []
	var records: Dictionary = _outcomes.duplicate()
	var outcomes_dir: String = _restore_root.path_join(OUTCOMES_DIR)
	if DirAccess.dir_exists_absolute(outcomes_dir):
		for name: String in DirAccess.get_files_at(outcomes_dir):
			var base: String = name.get_slice(".json", 0)
			if _id_pattern.search(base) == null:
				continue
			var path: String = outcomes_dir.path_join(base + ".json")
			var candidates: Array = [path, path + ".tmp"]
			if name.begins_with(base + ".json" + ASIDE_MARK):
				candidates.append(outcomes_dir.path_join(name))
			for candidate: String in candidates:
				if not FileAccess.file_exists(candidate):
					continue
				var json: JSON = JSON.new()
				if json.parse(FileAccess.get_file_as_string(candidate)) == OK and json.data is Dictionary:
					if not records.has(base):
						records[base] = json.data
					break
	for id: String in records:
		var has_manifest: bool = false
		for point: Dictionary in points:
			if point["handoff_id"] == id:
				has_manifest = true
		if has_manifest:
			continue
		var record: Dictionary = records[id]
		outcomes.append({
			"restore_id": null, "handoff_id": record.get("handoff_id", ""), "time": record.get("time", 0),
			"time_text": record.get("time_text", ""), "state": record.get("state", "refused"), "kind": "outcome",
			"pre_revert_of": null, "applied": [], "status": record.get("status"), "warnings": record.get("warnings", []),
			"refused": record.get("refused", []), "complete": false, "reverted": false,
		})
	outcomes.sort_custom(func(a: Dictionary, b: Dictionary) -> bool: return int(a["time"]) < int(b["time"]))
	points.append_array(outcomes)
	return {"restore_points": points}


## Receives one chunk of a file's contents into the staging folder (never the project).
func stage(body: Dictionary) -> Dictionary:
	var handoff_id: String = str(body.get("handoff_id", ""))
	if not (body.get("handoff_id") is String) or _id_pattern.search(handoff_id) == null:
		return {"_code": 400, "error": "handoff_id must be 1-80 letters, digits, '-' or '_'"}
	if not _valid_res_path(body.get("path")):
		return {"_code": 400, "error": "path must be a res:// path"}
	var sha: String = str(body.get("sha256", "")).to_lower()
	if not (body.get("sha256") is String) or _hex64.search(sha) == null:
		return {"_code": 400, "error": "sha256 must be 64 hex characters"}
	if not _is_integral(body.get("size")) or not _is_integral(body.get("offset")):
		return {"_code": 400, "error": "size and offset must be integers"}
	var size: int = int(body["size"])
	var offset: int = int(body["offset"])
	if size > STAGE_HANDOFF_MAX:
		return {"_code": 413, "error": "a staged file may hold at most 2 GiB"}
	if size < 0 or offset < 0 or offset > size:
		return {"_code": 400, "error": "size or offset out of range"}
	var data: Variant = body.get("data")
	if not (data is String):
		return {"_code": 400, "error": "data (base64) is required"}
	var text: String = data
	if text.length() % 4 != 0 or (not text.is_empty() and _base64_pattern.search(text) == null):
		return {"_code": 400, "error": "data is not valid base64"}
	if text.length() > (STAGE_CHUNK_MAX / 3 + 1) * 4:
		return {"_code": 400, "error": "a chunk may hold at most 16 MiB"}
	var bytes: PackedByteArray = Marshalls.base64_to_raw(text) if not text.is_empty() else PackedByteArray()
	if bytes.size() > STAGE_CHUNK_MAX:
		return {"_code": 400, "error": "a chunk may hold at most 16 MiB"}
	if offset + bytes.size() > size:
		return {"_code": 400, "error": "the chunk runs past size"}
	var folder: String = _staging_root.path_join(handoff_id)
	if DirAccess.make_dir_recursive_absolute(folder) != OK:
		return {"_code": 500, "error": "could not create the staging folder"}
	var part: String = folder.path_join(sha + ".part")
	var final: String = folder.path_join(sha)
	# Caps: 2 GiB per handoff, 4 GiB in total (bytes already held plus this chunk).
	var held_here: int = _tree_size(folder) - _file_size(part) - (_file_size(final) if offset == 0 else 0)
	var held_total: int = _tree_size(_staging_root) - _tree_size(folder) + held_here
	if held_here + size > STAGE_HANDOFF_MAX:
		return {"_code": 413, "error": "staging holds more than 2 GiB for this handoff"}
	if held_total + size > STAGE_TOTAL_MAX:
		return {"_code": 413, "error": "staging holds more than 4 GiB in total; abort old handoffs first"}
	var stamp: String = folder.path_join("stamp")
	if not FileAccess.file_exists(stamp):
		var stamp_file: FileAccess = FileAccess.open(stamp, FileAccess.WRITE)
		if stamp_file != null:
			stamp_file.store_string(str(int(Time.get_unix_time_from_system())))
			stamp_file.close()
	var file: FileAccess
	if offset == 0:
		if FileAccess.file_exists(final):
			DirAccess.remove_absolute(final)
		if FileAccess.file_exists(part):
			DirAccess.remove_absolute(part)
		file = FileAccess.open(part, FileAccess.WRITE_READ)
	else:
		if not FileAccess.file_exists(part):
			return {"_code": 400, "error": "no staged chunks for this sha256; start at offset 0"}
		file = FileAccess.open(part, FileAccess.READ_WRITE)
		if file != null and file.get_length() != offset:
			var have: int = file.get_length()
			file.close()
			return {"_code": 400, "error": "offset does not match the bytes received", "received": have}
		if file != null:
			file.seek_end()
	if file == null:
		return {"_code": 500, "error": "could not open the staging file"}
	file.store_buffer(bytes)
	var error: Error = file.get_error()
	var received: int = file.get_length()
	file.close()
	if error != OK:
		return {"_code": 500, "error": "could not write the staging file"}
	if received < size:
		return {"received": received, "complete": false}
	if FileAccess.get_sha256(part) != sha:
		DirAccess.remove_absolute(part)
		return {"_code": 400, "error": "staged contents do not match sha256", "received": received, "complete": true}
	if DirAccess.rename_absolute(part, final) != OK:
		return {"_code": 500, "error": "could not finish the staged file"}
	return {"received": received, "complete": true}


## Deletes a handoff's staging folder.
func abort(body: Dictionary) -> Dictionary:
	var handoff_id: String = str(body.get("handoff_id", ""))
	if not (body.get("handoff_id") is String) or _id_pattern.search(handoff_id) == null:
		return {"_code": 400, "error": "handoff_id must be 1-80 letters, digits, '-' or '_'"}
	var folder: String = _staging_root.path_join(handoff_id)
	var existed: bool = DirAccess.dir_exists_absolute(folder)
	if existed:
		_remove_tree(folder)
	return {"aborted": existed}


# --- Multi-frame job: wait for the file-system scan, then reload ------------------------

class Job:
	extends RefCounted
	var result: Dictionary = {}
	var _owner: RefCounted
	var _manifest: Dictionary
	var _plan: Dictionary
	var _warnings: Array
	var _is_revert: bool
	var _refresh: EditorState.Refresh
	var _delay: int
	var _scan_delay: int
	var _scanned_at: int = 0
	var _done: bool = false
	var _finished_at: int = 0

	func _init(owner: RefCounted, manifest: Dictionary, plan: Dictionary, warnings: Array, is_revert: bool, delay_msec: int, phase: String) -> void:
		_owner = owner
		_manifest = manifest
		_plan = plan
		_warnings = warnings
		_is_revert = is_revert
		_delay = delay_msec if phase == "respond" else 0
		_scan_delay = delay_msec if phase == "scan" else 0
		_refresh = EditorState.Refresh.new(plan["touched"], plan["reimport"])

	func poll() -> bool:
		if not _done:
			if not _refresh.poll():
				return false
			if _scanned_at == 0:
				_scanned_at = Time.get_ticks_msec()
				if not _is_revert:
					_owner.call("_record_generated", _manifest)
					if not _owner.call("_write_manifest", _manifest):
						result = _owner.call("_manifest_failure", _manifest, _warnings)
						_done = true
						_finished_at = Time.get_ticks_msec()
						return true
			if Time.get_ticks_msec() - _scanned_at < _scan_delay:
				return false
			if _refresh.timed_out:
				_warnings.append({"code": "scan_timeout", "path": null, "detail": "the editor's file-system scan was still running after %d seconds" % (EditorState.SCAN_WAIT_MSEC / 1000)})
			result = _owner.call("_finish", _manifest, _plan, _warnings, _is_revert)
			_done = true
			_finished_at = Time.get_ticks_msec()
		return Time.get_ticks_msec() - _finished_at >= _delay


func _finish(manifest: Dictionary, plan: Dictionary, warnings: Array, is_revert: bool) -> Dictionary:
	if is_revert and not _restore_preserved_sidecars(manifest):
		manifest["reverted"] = false
		manifest["partially_reverted"] = true
		manifest["phase"] = "final"
		_write_manifest(manifest)
		return _result("failed", plan["restored"], [{"path": null, "reason": "write_failed", "detail": "could not restore a pre-existing sidecar removed by the editor scan"}], manifest["restore_id"], warnings)
	var restart: Array = []
	for path: String in plan["script_reloads"]:
		var allow: bool = not _state.is_tool_or_addon_script(path, FileAccess.get_file_as_string(path))
		if not allow:
			restart.append(path)
		match _state.reload_tab(path, allow):
			"stale":
				_warn(warnings, "stale_tab", path, "the script tab was edited while the handoff finished; it was not reloaded")
			"not_open":
				_state.refresh_cached_script(path, allow)
			"unknown":
				_warn(warnings, "stale_tab", path, "the script tab could not be mapped after the write; it was not reloaded")
	for path: String in plan["cached_scripts"]:
		var allow: bool = not _state.is_tool_or_addon_script(path, FileAccess.get_file_as_string(path))
		if allow:
			_state.refresh_cached_script(path, true)
		elif not (path in restart):
			restart.append(path)
	var tool_scripts: Dictionary = {}
	for path: String in restart:
		tool_scripts[_fold(path)] = true
	for path: String in plan["scene_reloads"]:
		if _state.can_check_scene_unsaved() and _state.is_scene_unsaved(path):
			_warn(warnings, "stale_tab", path, "the scene was edited while the handoff finished; it was not reloaded")
			continue
		var tool_dependency: String = _scene_uses_any(path, tool_scripts)
		if not tool_dependency.is_empty():
			_warn(warnings, "restart_recommended", path, "the open scene uses %s, a tool or add-on script this handoff wrote; it was not reloaded, restart the editor to run the new code" % tool_dependency)
			continue
		_state.reload_scene(path)
	if not restart.is_empty():
		_warn(warnings, "restart_recommended", null, "tool or add-on scripts were written but not hot-reloaded; restart the editor to run the new code: " + ", ".join(PackedStringArray(restart)))
	if not is_revert:
		for entry: Dictionary in manifest["files"]:
			if not entry.get("performed", false) or entry["after_sha256"] == null or entry["kind"] == "settings_file":
				continue
			var current: String = _file_hash(entry["path"])
			if current != entry["after_sha256"]:
				entry["overwritten"] = true
				_warn(warnings, "overwritten_during_apply", entry["path"], "the file was written by someone else while the handoff finished; the handoff's bytes are in the restore point only as the expected state")
		for record: Dictionary in manifest["log"]:
			if record.get("leftover", false) and record.has("aside") and FileAccess.file_exists(str(record["aside"])):
				_warn(warnings, "leftover_file", record["aside"], "the aside copy of the replaced file could not be removed; the bridge removes it at the next enable")
		var status: String = "applied" if warnings.is_empty() else "applied_with_warnings"
		manifest["status"] = status
		manifest["warnings"] = warnings
		manifest["phase"] = "final"
		if not _write_manifest(manifest):
			return _manifest_failure(manifest, warnings)
		_remove_tree(_staging_root.path_join(str(manifest["handoff_id"])))
		return _result(status, manifest["applied"], [], manifest["restore_id"], warnings)
	manifest["phase"] = "final"
	manifest["revert_warnings"] = warnings
	if not _write_manifest(manifest):
		return _result("failed", plan["restored"], [{"path": null, "reason": "write_failed", "detail": "could not record the final revert outcome"}], manifest["restore_id"], warnings)
	var response: Dictionary = _result("reverted", plan["restored"], [], manifest["restore_id"], warnings)
	response["state"] = _state_of(manifest)
	response.merge(plan["extra"])
	return response


## The apply reached the project but its restore point manifest could not be updated.
func _manifest_failure(manifest: Dictionary, warnings: Array) -> Dictionary:
	var rollback: Dictionary = _rollback(manifest)
	var response: Dictionary = _result("failed", [], [{"path": null, "reason": "write_failed", "detail": "could not update the restore point manifest; rollback was attempted, check rollback.complete and rollback.failed"}], manifest["restore_id"], warnings)
	response["rollback"] = rollback
	return response


func _warn(warnings: Array, code: String, path: Variant, detail: String) -> void:
	warnings.append({"code": code, "path": path, "detail": detail})


## The path of the first dependency of `scene` (recursively) that is one of `targets`
## (folded paths), or "".
func _scene_uses_any(scene: String, targets: Dictionary) -> String:
	if targets.is_empty():
		return ""
	var open: Dictionary = _state.open_scene_references().get(scene, {})
	if open.has("*"):
		return str(targets.keys()[0])
	for reference: String in open:
		if targets.has(_fold(reference)):
			return reference
	var visited: Dictionary = {}
	var pending: Array = [scene]
	while not pending.is_empty():
		var current: String = pending.pop_back()
		if visited.has(current):
			continue
		visited[current] = true
		for dep: String in _state.dependencies(current):
			if not dep.begins_with("res://"):
				continue
			var owner: String = dep.get_slice("::", 0)
			if targets.has(_fold(owner)):
				return owner
			if owner.get_extension().to_lower() in ["tscn", "scn", "tres", "res"] and not visited.has(owner):
				pending.append(owner)
	return ""


# --- Version check ------------------------------------------------------------------------

func _versions_match(local: Dictionary, remote: Variant, warnings: Array) -> bool:
	if not (remote is Dictionary):
		_warn(warnings, "no_version_info", null, "the request carried no version_info")
		return false
	var remote_info: Dictionary = remote
	for key: String in ["major", "minor", "patch"]:
		var mine: Variant = local.get(key)
		var theirs: Variant = remote_info.get(key)
		if not _is_integral(mine) or not _is_integral(theirs) or int(mine) != int(theirs):
			return false
	if not (local.get("status") is String) or not (remote_info.get("status") is String) or str(local["status"]) != str(remote_info["status"]):
		return false
	var local_hash: String = _hash_text(local.get("hash"))
	var remote_hash: String = _hash_text(remote_info.get("hash"))
	if local_hash.is_empty() or remote_hash.is_empty():
		_warn(warnings, "no_hash", null, "one side reports no commit hash; only major.minor.patch.status were compared")
		return true
	return local_hash == remote_hash


func _hash_text(value: Variant) -> String:
	if not (value is String):
		return ""
	var text: String = value
	return "" if text == "unknown" else text


func _is_integral(value: Variant) -> bool:
	if value is int:
		return true
	if value is float:
		var number: float = value
		return is_finite(number) and floor(number) == number
	return false


# --- Check phase --------------------------------------------------------------------------

## Validates every entry against the project and the editor. Result keys: verdicts,
## refused, warnings, actions (the write plan; meaningful only when refused is empty),
## touched, reimport, scene_reloads, script_reloads, cached_scripts.
func _evaluate(changes: Array, handoff_id: String) -> Dictionary:
	_listing_cache.clear()
	var verdicts: Array = []
	var refused: Array = []
	var warnings: Array = []
	var actions: Array[Dictionary] = []
	var seen: Dictionary = {}
	var listed: Dictionary = {}
	var folded: Dictionary = {}
	var case_conflicts: Dictionary = {}
	for index: int in changes.size():
		var raw: Variant = changes[index]
		if not (raw is Dictionary):
			continue
		var entry: Dictionary = raw
		for key: String in ["path", "from"]:
			var value: Variant = entry.get(key)
			if not _valid_res_path(value):
				continue
			var path: String = value
			listed[path] = entry
			if _case_insensitive:
				var low: String = path.to_lower()
				# A case-only rename inside one entry is judged by the move rule, not here.
				if folded.has(low) and folded[low]["path"] != path and folded[low]["index"] != index:
					case_conflicts[path] = true
					case_conflicts[folded[low]["path"]] = true
				elif not folded.has(low):
					folded[low] = {"path": path, "index": index}
	for raw: Variant in changes:
		var verdict: Dictionary = _evaluate_entry(raw, handoff_id, seen, listed, case_conflicts, actions)
		verdicts.append(verdict)
		if verdict["verdict"] == "refused":
			refused.append({"path": verdict["path"], "reason": verdict["reason"], "detail": verdict["detail"]})
	_check_sidecar_actions(changes, listed, verdicts, refused)
	if refused.is_empty():
		_check_import_side_effects(actions, verdicts, refused)
	# Dependents before open files: a dependent refusal stands even once the scene is closed.
	if refused.is_empty():
		_check_apply_dependents(actions, listed, verdicts, refused)
	var reloads: Dictionary = {"scene_reloads": [], "script_reloads": [], "cached_scripts": []}
	if refused.is_empty():
		reloads = _check_open_files(actions, verdicts, refused, warnings)
	var touched: PackedStringArray = PackedStringArray()
	var reimport: PackedStringArray = PackedStringArray()
	for action: Dictionary in actions:
		if action["kind"] == "setting":
			continue
		touched.append(action["path"])
		if action.has("from"):
			touched.append(action["from"])
		if action["kind"] != "delete" or str(action["path"]).ends_with(".import"):
			reimport.append(_asset_of(action["path"]))
		if action.has("from") and str(action["from"]).ends_with(".import"):
			reimport.append(_asset_of(action["from"]))
	return {
		"verdicts": verdicts, "refused": refused, "warnings": warnings, "actions": actions,
		"touched": touched, "reimport": reimport, "scene_reloads": reloads["scene_reloads"],
		"script_reloads": reloads["script_reloads"], "cached_scripts": reloads["cached_scripts"],
	}


## A listed sidecar must follow its asset out of the old path, even if it is absent
## on disk or the asset operation would otherwise be a no-op.
func _check_sidecar_actions(changes: Array, listed: Dictionary, verdicts: Array, refused: Array) -> void:
	for raw: Variant in changes:
		if not (raw is Dictionary) or not (raw.get("op") in ["delete", "move"]):
			continue
		var op: String = raw["op"]
		var asset: Variant = raw.get("from") if op == "move" else raw.get("path")
		if not _valid_res_path(asset) or not _valid_res_path(raw.get("path")):
			continue
		for suffix: String in SIDECARS:
			var side: String = str(asset) + suffix
			if not listed.has(side):
				continue
			var entry: Dictionary = listed[side]
			var target: String = str(raw["path"]) + suffix
			if entry.get("op") == op and entry.get("path") == target:
				if op == "delete" or entry.get("from") == side:
					continue
			for verdict: Dictionary in verdicts:
				if verdict["path"] == entry.get("path"):
					verdict.merge(_verdict(verdict["path"], entry.get("op"), "refused", "invalid", "sidecar_action"), true)
			refused.append({"path": side, "reason": "invalid", "detail": "sidecar_action", "asset": asset, "expected_path": target})


func _verdict(path: Variant, op: Variant, verdict: String, reason: String = "", detail: String = "") -> Dictionary:
	return {"path": path, "op": op, "verdict": verdict, "reason": reason, "detail": detail}


func _evaluate_entry(raw: Variant, handoff_id: String, seen: Dictionary, listed: Dictionary, case_conflicts: Dictionary, actions: Array[Dictionary]) -> Dictionary:
	if not (raw is Dictionary):
		return _verdict(null, null, "refused", "invalid", "entry is not an object")
	var entry: Dictionary = raw
	var path: Variant = entry.get("path")
	var op: Variant = entry.get("op")
	if not _valid_res_path(path):
		return _verdict(path, op, "refused", "invalid", "path must be a res:// path inside the project without '..' segments, trailing dots or spaces, or 8.3 short names")
	var res_path: String = path
	if not (op is String) or not (op in OPS):
		return _verdict(path, op, "refused", "invalid", "op must be add, change, delete or move")
	if seen.has(res_path):
		return _verdict(path, op, "refused", "invalid", "path appears twice in the change set")
	seen[res_path] = true
	var from_value: Variant = entry.get("from")
	var from_path: String = from_value if from_value is String else ""
	if case_conflicts.has(res_path) or (not from_path.is_empty() and case_conflicts.has(from_path)):
		return _verdict(path, op, "refused", "case_conflict", "another entry's path differs from this one only by case")
	for candidate: String in [res_path, from_path]:
		if candidate.is_empty():
			continue
		var protected: Dictionary = _protected(candidate)
		if not protected.is_empty():
			return _verdict(path, op, "refused", protected["reason"], protected["detail"])
	if not from_path.is_empty() and _same_path(from_path, PROJECT_FILE):
		return _verdict(path, op, "refused", "unsupported", "project.godot is never moved")
	if _same_path(res_path, PROJECT_FILE):
		return _evaluate_settings(entry, actions)
	if op == "move":
		if not _valid_res_path(from_value) or from_path == res_path:
			return _verdict(path, op, "refused", "invalid", "move entries need a different res:// from path")
		if seen.has(from_path):
			return _verdict(path, op, "refused", "invalid", "move source appears twice in the change set")
		seen[from_path] = true
		if _case_insensitive and from_path.to_lower() == res_path.to_lower():
			return _verdict(path, op, "refused", "unsupported", "a rename that only changes case is not handed off; rename it in the editor")
	for candidate: String in [res_path, from_path]:
		if candidate.is_empty():
			continue
		var link: String = _link_problem(candidate)
		if not link.is_empty():
			return _verdict(path, op, "refused", "link", link)
		if _case_insensitive and not _disk_case_ok(candidate):
			return _verdict(path, op, "refused", "case_conflict", "the project has a file or folder whose name differs from %s only by case" % candidate)
	match op:
		"add":
			return _evaluate_add(entry, handoff_id, actions)
		"change":
			return _evaluate_change(entry, handoff_id, actions)
		"delete":
			return _evaluate_delete(entry, listed, actions)
		"move":
			return _evaluate_move(entry, handoff_id, listed, actions)
	return _verdict(path, op, "refused", "invalid", "unknown op")


## Paths the bridge never writes: export presets (later milestone), the .godot and
## version-control folders, and the add-on itself.
func _protected(path: String) -> Dictionary:
	if _same_path(path, PRESETS_FILE):
		return {"reason": "unsupported", "detail": "export presets are handed off in a later milestone"}
	for segment: String in path.trim_prefix("res://").split("/"):
		var name: String = segment.to_lower() if _case_insensitive else segment
		if name in REFUSED_FOLDERS:
			return {"reason": "unsupported", "detail": "the .godot folder and version-control folders are never handed off"}
	if _starts_with(path, SELF_PREFIX):
		return {"reason": "unsupported", "detail": "the bridge add-on cannot replace itself while it is running"}
	return {}


func _same_path(a: String, b: String) -> bool:
	return a == b or (_case_insensitive and a.to_lower() == b.to_lower())


func _fold(path: String) -> String:
	return path.to_lower() if _case_insensitive else path


func _starts_with(path: String, prefix: String) -> bool:
	return path.begins_with(prefix) or (_case_insensitive and path.to_lower().begins_with(prefix.to_lower()))


## "" when no segment of the path is a symbolic link, junction or other reparse point and
## the resolved path stays inside the project; otherwise the reason.
func _link_problem(res_path: String) -> String:
	var dir: DirAccess = DirAccess.open("res://")
	if dir == null:
		return "the project folder could not be opened"
	var segments: PackedStringArray = res_path.trim_prefix("res://").split("/")
	var current: String = "res://"
	for i: int in segments.size():
		current = ("res://" + segments[i]) if i == 0 else (current + "/" + segments[i])
		if (dir.file_exists(current) or dir.dir_exists(current)) and dir.is_link(current):
			return "%s is a link; the bridge does not write through links" % current
	var absolute: String = ProjectSettings.globalize_path(res_path).replace("\\", "/").simplify_path()
	if not absolute.begins_with(_project_root + "/"):
		return "the path resolves outside the project"
	return ""


## On a case-insensitive file system: false when some component of the path exists under
## a different case than the entry spells it.
func _disk_case_ok(res_path: String) -> bool:
	var segments: PackedStringArray = res_path.trim_prefix("res://").split("/")
	var folder: String = "res://"
	for i: int in segments.size():
		var name: String = segments[i]
		var names: PackedStringArray = _listing(folder)
		if name in names:
			folder = ("res://" + name) if i == 0 else (folder + "/" + name)
			continue
		var low: String = name.to_lower()
		for existing: String in names:
			if existing.to_lower() == low:
				return false
		return true
	return true


func _listing(folder: String) -> PackedStringArray:
	if _listing_cache.has(folder):
		return _listing_cache[folder]
	var names: PackedStringArray = PackedStringArray()
	var dir: DirAccess = DirAccess.open(folder)
	if dir != null:
		dir.include_hidden = true
		dir.list_dir_begin()
		var name: String = dir.get_next()
		while not name.is_empty():
			if name != "." and name != "..":
				names.append(name)
			name = dir.get_next()
		dir.list_dir_end()
	_listing_cache[folder] = names
	return names


func _evaluate_add(entry: Dictionary, handoff_id: String, actions: Array[Dictionary]) -> Dictionary:
	var path: String = entry["path"]
	var staged: Dictionary = _staged_file(entry, handoff_id)
	if staged.has("error"):
		return _verdict(path, "add", "refused", staged.get("reason", "invalid"), staged["error"])
	var new_hash: String = staged["sha256"]
	var current: String = _file_hash(path)
	if not current.is_empty():
		if current == new_hash:
			return _verdict(path, "add", "noop", "", "the project already has this file with the same bytes")
		return _verdict(path, "add", "refused", "conflict", "the project already has a different file at this path")
	actions.append({"kind": "write", "path": path, "source": staged["file"], "before_sha256": null, "after_sha256": new_hash})
	return _verdict(path, "add", "write")


func _evaluate_change(entry: Dictionary, handoff_id: String, actions: Array[Dictionary]) -> Dictionary:
	var path: String = entry["path"]
	var staged: Dictionary = _staged_file(entry, handoff_id)
	if staged.has("error"):
		return _verdict(path, "change", "refused", staged.get("reason", "invalid"), staged["error"])
	var origin: Variant = entry.get("origin_sha256")
	if not (origin is String) or str(origin).is_empty():
		return _verdict(path, "change", "refused", "invalid", "change entries need origin_sha256")
	var current: String = _file_hash(path)
	if current.is_empty():
		return _verdict(path, "change", "refused", "conflict", "the project file was deleted since the session started")
	var new_hash: String = staged["sha256"]
	if current == new_hash:
		return _verdict(path, "change", "noop", "", "the project file already has these bytes")
	if current != origin:
		return _verdict(path, "change", "refused", "conflict", "the project file changed since the session started")
	actions.append({"kind": "write", "path": path, "source": staged["file"], "before_sha256": current, "after_sha256": new_hash})
	return _verdict(path, "change", "write")


func _evaluate_delete(entry: Dictionary, listed: Dictionary, actions: Array[Dictionary]) -> Dictionary:
	var path: String = entry["path"]
	var origin: Variant = entry.get("origin_sha256")
	if not (origin is String) or str(origin).is_empty():
		return _verdict(path, "delete", "refused", "invalid", "delete entries need origin_sha256")
	var current: String = _file_hash(path)
	if current.is_empty():
		return _verdict(path, "delete", "noop", "", "the project file is already gone")
	if current != origin:
		return _verdict(path, "delete", "refused", "conflict", "the project file changed since the session started")
	var sidecar: String = _missing_sidecar(path, listed)
	if not sidecar.is_empty():
		return _verdict(path, "delete", "refused", "sidecar_missing", "the project has %s but the change set does not list it" % sidecar)
	actions.append({"kind": "delete", "path": path, "before_sha256": current, "after_sha256": null})
	return _verdict(path, "delete", "write")


func _evaluate_move(entry: Dictionary, handoff_id: String, listed: Dictionary, actions: Array[Dictionary]) -> Dictionary:
	var path: String = entry["path"]
	var from_path: String = entry["from"]
	var origin: Variant = entry.get("origin_sha256")
	if not (origin is String) or str(origin).is_empty():
		return _verdict(path, "move", "refused", "invalid", "move entries need origin_sha256")
	var new_value: Variant = entry.get("new_sha256")
	var changed: bool = new_value is String and not str(new_value).is_empty() and str(new_value) != origin
	var target_hash: String = origin
	var source: String = ""
	if changed:
		var staged: Dictionary = _staged_file(entry, handoff_id)
		if staged.has("error"):
			return _verdict(path, "move", "refused", staged.get("reason", "invalid"), staged["error"])
		target_hash = staged["sha256"]
		source = staged["file"]
	elif path.ends_with(".import"):
		var side_effect: String = _import_side_effect(ProjectSettings.globalize_path(from_path))
		if not side_effect.is_empty():
			return _verdict(path, "move", "refused", "unsupported", side_effect)
	var from_current: String = _file_hash(from_path)
	var to_current: String = _file_hash(path)
	if from_current.is_empty():
		if to_current == target_hash:
			return _verdict(path, "move", "noop", "", "the project already has the moved file")
		return _verdict(path, "move", "refused", "conflict", "the move source is gone from the project")
	if from_current != origin:
		return _verdict(path, "move", "refused", "conflict", "the move source changed since the session started")
	if not to_current.is_empty():
		return _verdict(path, "move", "refused", "conflict", "the project already has a file at the move target")
	var sidecar: String = _missing_sidecar(from_path, listed)
	if not sidecar.is_empty():
		return _verdict(path, "move", "refused", "sidecar_missing", "the project has %s but the change set does not list it" % sidecar)
	var action: Dictionary = {"kind": "move", "path": path, "from": from_path, "before_sha256": from_current, "after_sha256": target_hash}
	if changed:
		action["source"] = source
	actions.append(action)
	return _verdict(path, "move", "write")


## The first .uid/.import sidecar of `path` that exists in the project but is not an
## entry of the change set, or "". The bridge never moves or deletes sidecars implicitly.
func _missing_sidecar(path: String, listed: Dictionary) -> String:
	for suffix: String in SIDECARS:
		var side: String = path + suffix
		if not listed.has(side) and not _file_hash(side).is_empty():
			return side
	return ""


## Locates an entry's staged contents by new_sha256 and verifies them.
## Returns {file, sha256} or {error, reason}.
func _staged_file(entry: Dictionary, handoff_id: String) -> Dictionary:
	var sha_value: Variant = entry.get("new_sha256")
	if not (sha_value is String) or _hex64.search(str(sha_value).to_lower()) == null:
		return {"error": "new_sha256 (64 hex characters) is required to name the staged contents"}
	var sha: String = str(sha_value).to_lower()
	if handoff_id.is_empty() or _id_pattern.search(handoff_id) == null:
		return {"error": "handoff_id is required to find the staged contents"}
	var file: String = _staging_root.path_join(handoff_id).path_join(sha)
	if not FileAccess.file_exists(file):
		return {"error": "the staged contents for new_sha256 are missing; stage the file first"}
	if FileAccess.get_sha256(file) != sha:
		return {"error": "the staged contents do not match new_sha256"}
	var size: Variant = entry.get("size")
	if _is_integral(size):
		if _file_size(file) != int(size):
			return {"error": "the staged contents do not match size"}
	if str(entry["path"]).ends_with(".import"):
		var side_effect: String = _import_side_effect(file)
		if not side_effect.is_empty():
			return {"error": side_effect, "reason": "unsupported"}
	return {"file": file, "sha256": sha}


## Every asset the handoff makes the editor reimport is checked against the .import that
## will be in effect afterwards: the handed-off one, or the person's existing one.
func _check_import_side_effects(actions: Array[Dictionary], verdicts: Array, refused: Array) -> void:
	var by_path: Dictionary = {}
	for action: Dictionary in actions:
		if action["kind"] != "setting":
			by_path[action["path"]] = action
	for action: Dictionary in actions:
		if action["kind"] in ["delete", "move"]:
			var removed: String = str(action.get("from", action["path"]))
			if removed.ends_with(".csv.import"):
				var asset: String = removed.trim_suffix(".import")
				var source_removed: bool = by_path.has(asset) and by_path[asset]["kind"] in ["delete", "move"]
				if FileAccess.file_exists(asset) and not source_removed:
					_refuse(action["path"], "unsupported", "removing the CSV import settings activates the translation importer; import it in the editor instead", verdicts, refused)
	for action: Dictionary in actions:
		if action["kind"] == "setting" or action["kind"] == "delete":
			continue
		var path: String = action["path"]
		if path.ends_with(".import"):
			continue
		var import_path: String = path + ".import"
		var file: String = ""
		if by_path.has(import_path):
			var side: Dictionary = by_path[import_path]
			if side["kind"] == "delete":
				if path.get_extension().to_lower() == "csv":
					_refuse(path, "unsupported", "the default CSV importer writes translation files; import it in the editor instead", verdicts, refused)
				continue
			file = str(side["source"]) if side.has("source") else ProjectSettings.globalize_path(side["from"])
		elif FileAccess.file_exists(import_path):
			file = ProjectSettings.globalize_path(import_path)
		if file.is_empty():
			if path.get_extension().to_lower() == "csv":
				_refuse(path, "unsupported", "the default CSV importer writes translation files; import it in the editor instead", verdicts, refused)
			continue
		var side_effect: String = _import_side_effect(file)
		if not side_effect.is_empty():
			_refuse(path, "unsupported", side_effect, verdicts, refused)


## Importers that write files into res:// beyond the .godot cache cannot be handed off:
## they would create files no restore point covers. Returns the refusal text or "".
func _import_side_effect(file: String) -> String:
	var config: ConfigFile = ConfigFile.new()
	var text: String = FileAccess.get_file_as_string(file)
	if FileAccess.get_open_error() != OK:
		return "the .import file could not be read; import it in the editor instead"
	if _object_free_text(text, false).has("error"):
		return "the .import file holds objects or resource constructors; import it in the editor instead"
	if config.parse(text) != OK:
		return "the .import file could not be parsed; import it in the editor instead"
	var importer: String = str(config.get_value("remap", "importer", ""))
	if importer == "csv_translation":
		return "the csv_translation importer writes .translation files next to the source; import it in the editor instead"
	if config.has_section("params"):
		for key: String in config.get_section_keys("params"):
			var value: Variant = config.get_value("params", key)
			if key == "import_script/path" and (not (value is String) or not str(value).is_empty()):
				return "the .import file runs an import script; import it in the editor instead"
			if _saves_to_file(key, value):
				return "the import settings save sub-resources to files in the project; import it in the editor instead"
	return ""


func _saves_to_file(key: String, value: Variant) -> bool:
	if key.ends_with("save_to_file/enabled"):
		return not (value is bool) or value
	if value is Dictionary:
		for sub_key: Variant in (value as Dictionary).keys():
			if _saves_to_file(str(sub_key), (value as Dictionary)[sub_key]):
				return true
	elif value is Array:
		for item: Variant in (value as Array):
			if _saves_to_file("", item):
				return true
	return false


# --- Settings -----------------------------------------------------------------------------

func _evaluate_settings(entry: Dictionary, actions: Array[Dictionary]) -> Dictionary:
	var op: Variant = entry.get("op")
	if op != "change" or not (entry.get("settings") is Array):
		return _verdict(PROJECT_FILE, op, "refused", "unsupported", "project.godot is handed off per setting: send a change entry with settings")
	var keys: Dictionary = {}
	var key_verdicts: Array = []
	var pending: Array[Dictionary] = []
	var any_refused: bool = false
	var any_write: bool = false
	for raw: Variant in entry["settings"]:
		var item: Dictionary = _evaluate_setting(raw, keys, pending)
		key_verdicts.append(item)
		if item["verdict"] == "refused":
			any_refused = true
		elif item["verdict"] == "write":
			any_write = true
	var verdict: Dictionary
	if any_refused:
		var reasons: PackedStringArray = PackedStringArray()
		var reason: String = "conflict"
		for item: Dictionary in key_verdicts:
			if item["verdict"] == "refused":
				reasons.append(str(item["key"]) + ": " + str(item["detail"]))
				if item["reason"] != "conflict":
					reason = item["reason"]
		verdict = _verdict(PROJECT_FILE, op, "refused", reason, "; ".join(reasons))
	elif any_write:
		# The whole file is re-saved, so every key on disk must still match the editor.
		var differences: Array = _external_differences()
		if differences.is_empty():
			actions.append_array(pending)
			verdict = _verdict(PROJECT_FILE, op, "write")
		else:
			verdict = _verdict(PROJECT_FILE, op, "refused", "external_change", "project.godot on disk differs from the editor's settings (someone changed the file outside this editor); reload the project, then apply again: " + ", ".join(PackedStringArray(differences)))
	else:
		verdict = _verdict(PROJECT_FILE, op, "noop", "", "every setting already has the requested value")
	verdict["settings"] = key_verdicts
	return verdict


func _evaluate_setting(raw: Variant, keys: Dictionary, pending: Array[Dictionary]) -> Dictionary:
	if not (raw is Dictionary):
		return {"key": null, "verdict": "refused", "reason": "invalid", "detail": "setting entry is not an object"}
	var item: Dictionary = raw
	var key: Variant = item.get("key")
	if not (key is String) or str(key).is_empty() or str(key).begins_with("/") or str(key).find("/") < 0 or "\n" in str(key) or " " in str(key):
		return {"key": key, "verdict": "refused", "reason": "invalid", "detail": "key must be a setting name of the form section/name"}
	var name: String = key
	if keys.has(name):
		return {"key": key, "verdict": "refused", "reason": "invalid", "detail": "key appears twice"}
	keys[name] = true
	var origin: Variant = item.get("origin")
	var value: Variant = item.get("value")
	if origin != null and not (origin is String):
		return {"key": key, "verdict": "refused", "reason": "invalid", "detail": "origin must be text or null"}
	if value != null and not (value is String):
		return {"key": key, "verdict": "refused", "reason": "invalid", "detail": "value must be text or null"}
	var parsed: Dictionary = {}
	if value != null:
		parsed = _parse_setting_text(name, value)
		if parsed.has("error"):
			return {"key": key, "verdict": "refused", "reason": "invalid", "detail": parsed["error"]}
	var state: Dictionary = _setting_state(name)
	var exists: bool = state["in_file"]
	var current_text: Variant = state["text"]
	if (value == null and not exists) or (value != null and current_text != null and _same_setting(name, current_text, value)):
		return {"key": key, "verdict": "noop", "reason": "", "detail": "already has the requested value"}
	if (origin == null and exists) or (origin != null and not exists) or (origin != null and exists and not _same_setting(name, current_text, origin)):
		return {"key": key, "verdict": "refused", "reason": "conflict", "detail": "the setting changed since the session started"}
	var before: Variant = current_text if exists else null
	pending.append({"kind": "setting", "path": PROJECT_FILE, "key": name, "before": before, "after": value, "after_value": parsed.get("value")})
	return {"key": key, "verdict": "write", "reason": "", "detail": ""}


## Parses setting text. Input-map keys may hold InputEvents of the allow-listed classes
## with their documented properties only; the events are rebuilt from those properties,
## never used as deserialised. Every other key must be object-free. Returns {value} or
## {error}.
func _parse_setting_text(key: String, text: String, native_defaults: bool = false) -> Dictionary:
	var transformed: Dictionary = _object_free_text(text, key.begins_with("input/"))
	if transformed.has("error"):
		return transformed
	# Object constructors have been replaced with inert dictionaries. The engine's
	# object-disabled parser never instantiates or loads sender-controlled resources.
	var value: Variant = str_to_var(transformed["text"]) if text.strip_edges() != "null" else null
	if value == null and text.strip_edges() != "null":
		return {"error": "value is not valid setting text"}
	if not key.begins_with("input/"):
		return {"value": value}
	if not (value is Dictionary) or value.size() != 2 or not value.has("deadzone") or not value.has("events"):
		return {"error": "an input action must have exactly deadzone and events"}
	if not (value["deadzone"] is float or value["deadzone"] is int) or not is_finite(float(value["deadzone"])) or not (value["events"] is Array):
		return {"error": "deadzone must be finite and events must be an Array"}
	var events: Array = []
	for encoded: Variant in value["events"]:
		if not (encoded is Dictionary) or encoded.size() != 2 or not encoded.has("__rah_class") or not (encoded.get("__rah_properties") is Dictionary):
			return {"error": "events may only hold allow-listed InputEvent objects"}
		var cls: String = str(encoded["__rah_class"])
		if not INPUT_EVENT_PROPERTIES.has(cls):
			return {"error": "unsupported input event class"}
		var fresh: InputEvent = ClassDB.instantiate(cls)
		for property: Variant in encoded["__rah_properties"]:
			var property_value: Variant = encoded["__rah_properties"][property]
			if native_defaults and ((property == "script" and property_value == null) or (property == "resource_name" and property_value == "") or (property == "resource_local_to_scene" and property_value == false)):
				continue
			if not (property is String) or not (property in INPUT_EVENT_PROPERTIES[cls]):
				return {"error": "input event property is not allow-listed: " + str(property)}
			if typeof(property_value) != typeof(fresh.get(property)):
				return {"error": "input event property has the wrong type: " + property}
			fresh.set(property, property_value)
		events.append(fresh)
	return {"value": {"deadzone": float(value["deadzone"]), "events": events}}


## Tokenize outside quoted strings, turning Object(InputEventClass, properties) into
## inert dictionaries. Resource constructors and all other object classes are refused
## before parsing, including whitespace-separated spellings and escaped property names.
func _object_free_text(text: String, input: bool) -> Dictionary:
	var out: String = ""
	var closers: Array = []
	var i: int = 0
	while i < text.length():
		var c: String = text[i]
		if c == "\"" or c == "'":
			var start: int = i
			var quote: String = c
			i += 1
			while i < text.length():
				if text[i] == "\\":
					i += 2
				elif text[i] == quote:
					i += 1
					break
				else:
					i += 1
			out += text.substr(start, i - start)
			continue
		if c == "_" or (c >= "A" and c <= "Z") or (c >= "a" and c <= "z"):
			var start: int = i
			while i < text.length() and (text[i] == "_" or text[i].is_valid_identifier() or text[i].is_valid_int()):
				i += 1
			var word: String = text.substr(start, i - start)
			var next: int = i
			while next < text.length() and text[next] in [" ", "\t", "\r", "\n"]:
				next += 1
			if word in ["Resource", "SubResource", "ExtResource"] and next < text.length() and text[next] == "(":
				return {"error": "resource constructors are forbidden"}
			if word == "Object":
				if not input or next >= text.length() or text[next] != "(":
					return {"error": "objects are only allowed as input events"}
				i = next + 1
				var comma: int = text.find(",", i)
				if comma < 0:
					return {"error": "input event needs a class and properties"}
				var cls: String = text.substr(i, comma - i).strip_edges()
				if not INPUT_EVENT_PROPERTIES.has(cls):
					return {"error": "unsupported input event class: " + cls}
				out += "{\"__rah_class\":\"%s\",\"__rah_properties\": {" % cls
				closers.append({"token": ")", "text": "}}"})
				i = comma + 1
				continue
			out += word
			continue
		if c in ["(", "[", "{"]:
			var closing: String = {"(": ")", "[": "]", "{": "}"}[c]
			closers.append({"token": closing, "text": closing})
		elif c in [")", "]", "}"]:
			if closers.is_empty() or closers.back()["token"] != c:
				return {"error": "unbalanced setting text"}
			out += str(closers.pop_back()["text"])
			i += 1
			continue
		out += c
		i += 1
	if not closers.is_empty():
		return {"error": "unbalanced setting text"}
	return {"text": out}


## Every key where project.godot on disk disagrees with the editor's live settings (keys
## present on one side only included), or one entry when the file cannot be read. Empty
## when the file matches, which is the only case in which the bridge re-saves it.
func _external_differences() -> Array:
	var disk: ConfigFile = ConfigFile.new()
	if disk.load(PROJECT_FILE) != OK:
		return ["project.godot could not be read"]
	var differences: Array = []
	var on_disk: Dictionary = {}
	for section: String in disk.get_sections():
		for name: String in disk.get_section_keys(section):
			if section.is_empty() and name == "config_version":
				continue
			var key: String = name if section.is_empty() else section + "/" + name
			on_disk[key] = true
			if not ProjectSettings.has_setting(key):
				differences.append(key + " (only on disk)")
				continue
			var live: Dictionary = _setting_state(key)
			if not _same_setting(key, live["text"], _var_text(disk.get_value(section, name))):
				differences.append(key)
	for info: Dictionary in ProjectSettings.get_property_list():
		var key: String = str(info.get("name", ""))
		if key.is_empty() or (int(info.get("usage", 0)) & PROPERTY_USAGE_STORAGE) == 0 or not ProjectSettings.has_setting(key):
			continue
		if on_disk.has(key):
			continue
		if _setting_state(key)["in_file"]:
			differences.append(key + " (only in the editor)")
	return differences


## After project.godot's bytes were put back, makes the editor's live settings agree with
## the file again for the keys the engine itself rewrites on every save (for example
## application/config/features), so the whole-file check stays true. Keys the file has are
## set to the file's values; keys only the editor holds go back to their defaults.
func _sync_live_settings_to_disk() -> void:
	var disk: ConfigFile = ConfigFile.new()
	if disk.load(PROJECT_FILE) != OK:
		return
	var on_disk: Dictionary = {}
	for section: String in disk.get_sections():
		for name: String in disk.get_section_keys(section):
			if section.is_empty() and name == "config_version":
				continue
			var key: String = name if section.is_empty() else section + "/" + name
			on_disk[key] = true
			var value: Variant = disk.get_value(section, name)
			var live: Dictionary = _setting_state(key)
			if not ProjectSettings.has_setting(key) or not _same_setting(key, live["text"], _var_text(value)):
				if key.begins_with("input/") and _holds_object(value):
					# Rebuild the person's own events through the allow-list; leave the key
					# alone if its text falls outside it (the check will then report it).
					var parsed: Dictionary = _parse_setting_text(key, _var_text(value))
					if parsed.has("error"):
						continue
					value = parsed["value"]
				elif _holds_object(value):
					continue
				ProjectSettings.set_setting(key, value)
	for info: Dictionary in ProjectSettings.get_property_list():
		var key: String = str(info.get("name", ""))
		if key.is_empty() or (int(info.get("usage", 0)) & PROPERTY_USAGE_STORAGE) == 0 or not ProjectSettings.has_setting(key) or on_disk.has(key):
			continue
		if _setting_state(key)["in_file"]:
			_erase_setting(key)


## How a setting looks from project.godot's point of view: `in_file` is false when the
## key is absent or a built-in setting at its default (the engine does not save those);
## `text` is the live value as Variant text, or null when the key is absent.
func _setting_state(key: String) -> Dictionary:
	if not ProjectSettings.has_setting(key):
		return {"in_file": false, "text": null}
	var value: Variant = ProjectSettings.get_setting(key)
	var text: String = _var_text(value)
	var initial: Variant = ProjectSettings.property_get_revert(key)
	if initial != null and _var_text(initial) == text:
		return {"in_file": false, "text": text}
	return {"in_file": true, "text": text}


## Variant text: the object-capable form only when the value holds objects.
func _var_text(value: Variant) -> String:
	if value is Dictionary and value.has("deadzone") and value.get("events") is Array:
		var events: Array[String] = []
		for event: Variant in value["events"]:
			if not (event is InputEvent) or not INPUT_EVENT_PROPERTIES.has(event.get_class()):
				return var_to_str_with_objects(value)
			if event.get_script() != null or event.resource_local_to_scene or not event.resource_name.is_empty():
				# Do not hide personal script/resource metadata from conflict comparisons.
				return var_to_str_with_objects(value)
			var properties: Array[String] = []
			for property: String in INPUT_EVENT_PROPERTIES[event.get_class()]:
				properties.append(var_to_str(property) + ":" + var_to_str(event.get(property)))
			events.append("Object(%s,%s)" % [event.get_class(), ",".join(properties)])
		return "{\"deadzone\":%s,\"events\":[%s]}" % [var_to_str(value["deadzone"]), ",".join(events)]
	return var_to_str_with_objects(value) if _holds_object(value) else var_to_str(value)


func _holds_object(value: Variant) -> bool:
	if value is Object:
		return true
	if value is Array:
		for item: Variant in (value as Array):
			if _holds_object(item):
				return true
	elif value is Dictionary:
		for item_key: Variant in (value as Dictionary).keys():
			if _holds_object(item_key) or _holds_object((value as Dictionary)[item_key]):
				return true
	return false


## Removes a setting from project.godot: built-in settings go back to their default
## (clearing them would make the editor warn about a missing property); custom keys are
## cleared.
func _erase_setting(key: String) -> void:
	if not ProjectSettings.has_setting(key):
		return
	var initial: Variant = ProjectSettings.property_get_revert(key)
	if initial != null:
		ProjectSettings.set_setting(key, initial)
	else:
		ProjectSettings.clear(key)


## Compares a live setting (as Variant text) with text from the change set, the disk or a
## manifest. Object-free text is re-serialized so formatting does not count; input-action
## text is rebuilt through the allow-list and compared as the engine would write it.
func _same_setting(key: String, current_text: Variant, text: Variant) -> bool:
	if current_text == null or text == null:
		return current_text == text
	var a: String = str(current_text)
	var b: String = str(text)
	if a == b:
		return true
	var left: Dictionary = _parse_setting_text(key, a, true)
	var right: Dictionary = _parse_setting_text(key, b, true)
	return not left.has("error") and not right.has("error") and _var_text(left["value"]) == _var_text(right["value"])


# --- Open files ---------------------------------------------------------------------------

## Refuses writes that touch open scenes (stock), unsaved scenes and resources (RAH build),
## resources open in the inspector or the shader editor, text tabs, unsaved script tabs and
## script tabs whose file is removed; collects the clean open scenes and script tabs to
## reload afterwards.
func _check_open_files(actions: Array[Dictionary], verdicts: Array, refused: Array, warnings: Array) -> Dictionary:
	var written: Dictionary = {}
	var removed: Dictionary = {}
	for action: Dictionary in actions:
		if action["kind"] == "setting":
			continue
		written[action["path"]] = true
		if action.has("from"):
			written[action["from"]] = true
			removed[action["from"]] = true
		if action["kind"] == "delete":
			removed[action["path"]] = true
	var scene_reloads: Array = []
	var script_reloads: Array = []
	var cached_scripts: Array = []
	var empty: Dictionary = {"scene_reloads": scene_reloads, "script_reloads": script_reloads, "cached_scripts": cached_scripts}
	if written.is_empty():
		return empty
	var open_scenes: PackedStringArray = _state.open_scenes()
	for path: String in written.keys():
		if path in open_scenes:
			if removed.has(path):
				_refuse(path, "open_scene", "the scene is open in the editor and the handoff removes it; close it, then apply again", verdicts, refused)
			elif not _state.can_check_scene_unsaved():
				_refuse(path, "open_scene", "the scene is open in the editor; " + STOCK_OPEN_DETAIL, verdicts, refused)
			elif _state.is_scene_unsaved(path):
				_refuse(path, "unsaved", "the open scene has unsaved edits; save or close it, then apply again", verdicts, refused)
			else:
				scene_reloads.append(path)
	if _state.can_check_resource_unsaved():
		for path: String in written.keys():
			if not (path in open_scenes) and _state.is_resource_unsaved(path):
				_refuse(path, "unsaved", "the resource has unsaved edits in the editor; save or close it, then apply again", verdicts, refused)
	var inspected: Dictionary = _state.inspector_paths()
	for path: String in written.keys():
		if inspected.has(path) and not (path in open_scenes):
			_refuse(path, "open_resource", "the resource is open in the inspector; close it (select something else), then apply again", verdicts, refused)
	var shaders: Dictionary = _state.shader_editor_paths()
	for path: String in written.keys():
		if shaders["paths"].has(path):
			_refuse(path, "open_resource", "the shader is open in the shader editor; close it, then apply again", verdicts, refused)
		elif not shaders["ok"] and path.get_extension().to_lower() in SHADER_LIKE:
			_refuse(path, "unknown_editor_state", "the shader editor's open files could not be read; close the shader editor's tabs, then apply again", verdicts, refused)
	var mapping: Dictionary = _state.open_tabs()
	if not mapping["ok"]:
		for path: String in written.keys():
			_refuse(path, "unknown_editor_state", str(mapping["detail"]), verdicts, refused)
	else:
		for tab: Dictionary in mapping["tabs"]:
			var tab_path: String = tab["path"]
			var owner: String = tab_path.get_slice("::", 0)
			if not written.has(owner):
				continue
			if tab["script"] == null:
				_refuse(owner, "open_resource", "the file is open in a script-editor text tab; close it, then apply again", verdicts, refused)
			elif tab["unsaved"]:
				_refuse(owner, "unsaved", "the script is open with unsaved edits; save or close it, then apply again", verdicts, refused)
			elif owner != tab_path:
				continue  # A built-in script of a written scene; the scene rules apply.
			elif removed.has(owner):
				_refuse(owner, "open_script", "the script is open in a tab and the handoff removes or moves it; close the tab, then apply again", verdicts, refused)
			else:
				script_reloads.append(owner)
	for action: Dictionary in actions:
		if action["kind"] == "setting" or action["kind"] == "delete":
			continue
		var path: String = action["path"]
		if path.get_extension().to_lower() == "gd" and not (path in script_reloads):
			cached_scripts.append(path)
	# Open scenes that use a written scene or resource keep the old instance until they
	# are reopened or reloaded.
	for scene: String in open_scenes:
		if scene.is_empty() or written.has(scene):
			continue
		for dep: String in _state.dependencies(scene):
			if not written.has(dep) or dep.ends_with(".gd"):
				continue
			if _state.can_check_scene_unsaved() and not _state.is_scene_unsaved(scene):
				if not (scene in scene_reloads):
					scene_reloads.append(scene)
			else:
				_warn(warnings, "dependent_open_scene", scene, "open scene %s uses %s; reopen it to see the change" % [scene, dep])
			break
	return {"scene_reloads": scene_reloads, "script_reloads": script_reloads, "cached_scripts": cached_scripts}


## Records one refusal per path: the first reason found stands.
func _refuse(path: String, reason: String, detail: String, verdicts: Array, refused: Array) -> void:
	for existing: Dictionary in refused:
		if existing["path"] == path:
			return
	for verdict: Dictionary in verdicts:
		if verdict["path"] == path or verdict.get("from") == path:
			verdict["verdict"] = "refused"
			verdict["reason"] = reason
			verdict["detail"] = detail
	refused.append({"path": path, "reason": reason, "detail": detail})


# --- Dependents ---------------------------------------------------------------------------

## Apply: files the handoff deletes or moves away must not be used by anything outside the
## change set.
func _check_apply_dependents(actions: Array[Dictionary], listed: Dictionary, verdicts: Array, refused: Array) -> void:
	var targets: Array = []
	for action: Dictionary in actions:
		if action["kind"] == "delete":
			targets.append(action["path"])
		elif action["kind"] == "move":
			targets.append(action["from"])
	if targets.is_empty():
		return
	var effective: Dictionary = {}
	var disk: ConfigFile = ConfigFile.new()
	var changed_settings: bool = false
	if disk.load(PROJECT_FILE) == OK:
		for action: Dictionary in actions:
			if action["kind"] != "setting":
				continue
			changed_settings = true
			var key: String = action["key"]
			var slash: int = key.find("/")
			var section: String = key.substr(0, slash) if slash >= 0 else ""
			var name: String = key.substr(slash + 1) if slash >= 0 else key
			disk.set_value(section, name, action.get("after_value") if action["after"] != null else null)
		if changed_settings:
			effective[PROJECT_FILE] = disk.encode_to_text(true)
	var dependents: Dictionary = _dependents(targets, listed, effective)
	for target: String in dependents.keys():
		var users: PackedStringArray = PackedStringArray(dependents[target])
		var entry_path: String = target
		for action: Dictionary in actions:
			if action["kind"] == "move" and action["from"] == target:
				entry_path = action["path"]
		_refuse(entry_path, "dependent", "%s is used by %s; update or remove those first" % [target, ", ".join(users)], verdicts, refused)


## Everything in the project (outside `exclude`) that uses any of `targets`: resources
## whose dependency list names the path or its UID, text files that contain the exact
## res:// path or uid:// text (scripts, shaders, configuration, data, project.godot), and
## the scenes open in the editor (instanced scenes and resources they reference, saved or
## not). False positives are accepted. Result {target: [dependent descriptions]}.
func _dependents(targets: Array, exclude: Dictionary, effective: Dictionary = {}) -> Dictionary:
	var keys: Dictionary = {}
	for target: String in targets:
		keys[_fold(target)] = target
		if FileAccess.file_exists(target):
			var uid: int = ResourceLoader.get_resource_uid(target)
			if uid != ResourceUID.INVALID_ID:
				keys[_fold(ResourceUID.id_to_text(uid))] = target
	var result: Dictionary = {}
	var files: Dictionary = _project_files()
	for file: String in files["unreadable"]:
		for target: String in targets:
			_add_dependent(result, target, file + " (dependency scan unavailable)")
	for file: String in files["resources"]:
		if exclude.has(file) or keys.has(_fold(file)):
			continue
		for dep: String in _state.dependencies(file):
			if keys.has(_fold(dep)):
				_add_dependent(result, keys[_fold(dep)], file)
	for file: String in files["text"]:
		if (exclude.has(file) and not effective.has(file)) or keys.has(_fold(file)):
			continue
		var text: String = FileAccess.get_file_as_string(file)
		if FileAccess.get_open_error() != OK:
			for target: String in targets:
				_add_dependent(result, target, file + " (unreadable)")
			continue
		if effective.has(file):
			text = effective[file]
		text = _fold(text)
		for key: String in keys.keys():
			if text.find(key) >= 0:
				_add_dependent(result, keys[key], file)
		if file.get_extension().to_lower() == "gd":
			var relative: RegEx = RegEx.create_from_string("(?:\\b(?:preload|load)\\s*\\(\\s*|\\bextends\\s+)[\"']([^\"']+)[\"']")
			for found: RegExMatch in relative.search_all(text):
				var reference: String = found.get_string(1)
				if not reference.begins_with("res://") and not reference.begins_with("uid://"):
					reference = file.get_base_dir().path_join(reference).simplify_path()
				if keys.has(_fold(reference)):
					_add_dependent(result, keys[_fold(reference)], file)
	var open_references: Dictionary = _state.open_scene_references()
	for scene: String in open_references.keys():
		if exclude.has(scene) or keys.has(_fold(scene)):
			continue
		if open_references[scene].has("*"):
			for target: String in targets:
				_add_dependent(result, target, scene + " (reference scan limit)")
		for reference: String in open_references[scene].keys():
			if keys.has(_fold(reference)):
				_add_dependent(result, keys[_fold(reference)], scene + " (open in the editor)")
	return result


func _add_dependent(result: Dictionary, target: String, user: String) -> void:
	if not result.has(target):
		result[target] = []
	if not (user in result[target]):
		result[target].append(user)


## Every file in the project, skipping the .godot and version-control folders and
## links: {"resources": [paths with a dependency-carrying extension], "text": [text files]}.
func _project_files() -> Dictionary:
	var resources: Array = []
	var text: Array = []
	var unreadable: Array = []
	var pending: Array = ["res://"]
	while not pending.is_empty():
		var folder: String = pending.pop_back()
		var dir: DirAccess = DirAccess.open(folder)
		if dir == null:
			unreadable.append(folder)
			continue
		dir.include_hidden = true
		if dir.list_dir_begin() != OK:
			unreadable.append(folder)
			continue
		var name: String = dir.get_next()
		while not name.is_empty():
			if name == "." or name == "..":
				name = dir.get_next()
				continue
			var path: String = ("res://" + name) if folder == "res://" else (folder + "/" + name)
			if dir.is_link(path):
				unreadable.append(path + " (link)")
			elif dir.current_is_dir():
				var lowered: String = name.to_lower()
				if not (lowered in REFUSED_FOLDERS) and not dir.is_link(path):
					pending.append(path)
			else:
				var extension: String = name.get_extension().to_lower()
				if _resource_extensions.has(extension):
					resources.append(path)
				if extension in TEXT_EXTENSIONS:
					text.append(path)
			name = dir.get_next()
		dir.list_dir_end()
	return {"resources": resources, "text": text, "unreadable": unreadable}


# --- Write phase --------------------------------------------------------------------------

func _new_restore_id() -> String:
	var now: int = int(Time.get_unix_time_from_system())
	# Unix time is UTC; the stamp is "YYYYMMDD-HHMMSS".
	var time_text: String = Time.get_datetime_string_from_unix_time(now)
	var stamp: String = time_text.replace(":", "").replace("-", "").replace("T", "-")
	return "restore-%s-%s" % [stamp, _rng.generate_random_bytes(4).hex_encode()]


func _make_manifest(handoff_id: String, actions: Array[Dictionary]) -> Dictionary:
	var now: int = int(Time.get_unix_time_from_system())
	var files: Array = []
	var settings: Array = []
	var applied: Array = []
	for action: Dictionary in actions:
		match action["kind"]:
			"write":
				var kind: String = "created" if action["before_sha256"] == null else "overwritten"
				action["file_index"] = files.size()
				files.append(_file_entry(action["path"], kind, action["before_sha256"], action["after_sha256"]))
			"delete":
				action["file_index"] = files.size()
				files.append(_file_entry(action["path"], "deleted", action["before_sha256"], null))
			"move":
				action["file_index"] = files.size()
				var entry: Dictionary = _file_entry(action["path"], "moved", action["before_sha256"], action["after_sha256"])
				entry["from"] = action["from"]
				for suffix: String in SIDECARS:
					var side: String = str(action["from"]) + suffix
					entry["sidecars_before"][side] = {"exists": FileAccess.file_exists(side), "sha256": _file_hash(side)}
				files.append(entry)
			"setting":
				settings.append({"key": action["key"], "before": action["before"], "after": action["after"]})
		applied.append(action["path"] if action["kind"] != "setting" else PROJECT_FILE + "#" + str(action["key"]))
	if not settings.is_empty():
		# The bytes of project.godot before the apply, so a revert can restore them exactly
		# when nothing else touched the file afterwards.
		files.append(_file_entry(PROJECT_FILE, "settings_file", _file_hash(PROJECT_FILE), null))
	return {
		"format": MANIFEST_FORMAT, "kind": "handoff", "restore_id": _new_restore_id(), "handoff_id": handoff_id,
		"pre_revert_of": null, "project_id": _project_id, "instance_id": _instance_id, "phase": "writing", "time": now,
		"time_text": Time.get_datetime_string_from_unix_time(now) + "Z",
		"files": files, "settings": settings, "settings_performed": false, "settings_in_progress": false,
		"settings_reverted": false, "log": [], "generated": [], "applied": applied, "complete": false,
		"reverted": false, "partially_reverted": false, "reverted_time": null, "status": null, "warnings": [],
	}


func _file_entry(path: String, kind: String, before: Variant, after: Variant) -> Dictionary:
	var sidecars: Dictionary = {}
	for suffix: String in SIDECARS:
		var side: String = path + suffix
		sidecars[side] = {"exists": FileAccess.file_exists(side), "sha256": _file_hash(side)}
	return {"path": path, "kind": kind, "before_sha256": before, "after_sha256": after, "sidecars_before": sidecars, "performed": false, "in_progress": false, "reverted": false}


## Copies every file the apply will overwrite, delete or move into the restore point and
## writes the manifest. Returns an error text, or "" on success.
func _save_restore_point(manifest: Dictionary) -> String:
	var dir: String = _restore_dir(manifest["restore_id"])
	if DirAccess.make_dir_recursive_absolute(dir.path_join("files")) != OK:
		return "could not create the restore point folder"
	for entry: Dictionary in manifest["files"]:
		if entry["before_sha256"] == null:
			continue
		var source: String = entry["from"] if entry["kind"] == "moved" else entry["path"]
		var target: String = _restore_file(manifest["restore_id"], source)
		if DirAccess.make_dir_recursive_absolute(target.get_base_dir()) != OK:
			_remove_tree(dir)
			return "could not create a restore point folder for " + source
		if DirAccess.copy_absolute(ProjectSettings.globalize_path(source), target) != OK:
			_remove_tree(dir)
			return "could not copy " + source + " into the restore point"
		if FileAccess.get_sha256(target) != entry["before_sha256"]:
			_remove_tree(dir)
			return "restore point copy of " + source + " does not match"
	if not _save_sidecar_survivors(manifest):
		return "could not preserve pre-existing sidecars"
	if not _write_manifest(manifest):
		_remove_tree(dir)
		return "could not write the restore point manifest"
	return ""


## EditorFileSystem removes a removed asset's sidecars implicitly. Keep unlisted,
## pre-existing sidecars across that scan, including their latest personal contents.
func _save_sidecar_survivors(manifest: Dictionary) -> bool:
	var listed: Dictionary = {}
	for entry: Dictionary in manifest["files"]:
		listed[entry["path"]] = true
		if entry.has("from"):
			listed[entry["from"]] = true
	var survivors: Dictionary = manifest.get("sidecar_survivors", {})
	for entry: Dictionary in manifest["files"]:
		for side: String in entry.get("sidecars_before", {}):
			if listed.has(side) or not entry["sidecars_before"][side]["exists"] or not FileAccess.file_exists(side):
				continue
			var digest: String = _file_hash(side)
			var relative: String = "sidecars/" + side.sha256_text() + "-" + digest
			var target: String = _restore_dir(manifest["restore_id"]).path_join(relative)
			if DirAccess.make_dir_recursive_absolute(target.get_base_dir()) != OK or DirAccess.copy_absolute(ProjectSettings.globalize_path(side), target) != OK or FileAccess.get_sha256(target) != digest:
				return false
			survivors[side] = {"copy": relative, "sha256": digest}
	manifest["sidecar_survivors"] = survivors
	return _write_manifest(manifest)


func _restore_preserved_sidecars(manifest: Dictionary) -> bool:
	_active_manifest = manifest
	for side: String in manifest.get("sidecar_survivors", {}):
		if FileAccess.file_exists(side):
			continue
		var saved: Dictionary = manifest["sidecar_survivors"][side]
		var source: String = _restore_dir(manifest["restore_id"]).path_join(saved["copy"])
		if not _link_problem(side).is_empty() or not FileAccess.file_exists(source) or FileAccess.get_sha256(source) != saved["sha256"]:
			return false
		var record: Dictionary = _log_record(manifest, "preserve_sidecar", side, null, manifest["restore_id"])
		_name_temp_files(record, side, manifest["restore_id"], saved["sha256"])
		if not _write_manifest(manifest) or not _write_file(side, source, saved["sha256"], record).is_empty():
			return false
		record["state"] = "done"
		if not _write_manifest(manifest):
			return false
	manifest["sidecar_restore_pending"] = false
	return _write_manifest(manifest)


## Performs the write plan in order. Every action gets an in_progress log record (with
## the temp and aside names it may create) written to the manifest before it runs and a
## done record after. Returns {} on success or {path, detail} on the first failure; the
## failed action's record stays in_progress and the rollback decides it by hash.
func _perform(actions: Array[Dictionary], manifest: Dictionary) -> Dictionary:
	_active_manifest = manifest
	var settings: Array[Dictionary] = []
	var tag: String = manifest["restore_id"]
	for action: Dictionary in actions:
		if action["kind"] == "setting":
			settings.append(action)
			continue
		var entry: Dictionary = manifest["files"][action["file_index"]]
		var record: Dictionary = _log_record(manifest, action["kind"], action["path"], action.get("from"), tag)
		if action["kind"] != "delete":
			_name_temp_files(record, action["path"], tag, action["after_sha256"])
			record["validated_sha256"] = action["before_sha256"] if action["kind"] != "move" else null
		entry["in_progress"] = true
		if not _write_manifest(manifest):
			return {"path": action["path"], "detail": "could not write the restore point manifest"}
		var error: String = ""
		match action["kind"]:
			"write":
				error = _write_file(action["path"], action["source"], action["after_sha256"], record)
			"delete":
				error = _delete_file(action["path"], action["before_sha256"], true)
			"move":
				error = _move_file(action["from"], action["path"], action.get("source"), action["after_sha256"], record)
		if not error.is_empty():
			if error.begins_with("changed_during_apply") and not record.get("installed", false):
				entry["in_progress"] = false
				record["state"] = "not_performed"
			return {"path": action["path"], "detail": error}
		entry["in_progress"] = false
		entry["performed"] = true
		record["state"] = "done"
		if not _write_manifest(manifest):
			return {"path": action["path"], "detail": "could not write the restore point manifest"}
		_count_done()
	if settings.is_empty():
		return {}
	var settings_record: Dictionary = _log_record(manifest, "settings", PROJECT_FILE, null, tag)
	settings_record["validated_sha256"] = _settings_file_entry(manifest)["before_sha256"]
	manifest["settings_in_progress"] = true
	if not _write_manifest(manifest):
		return {"path": PROJECT_FILE, "detail": "could not write the restore point manifest"}
	var differences: Array = _external_differences()
	if not differences.is_empty():
		settings_record["state"] = "not_performed"
		manifest["settings_in_progress"] = false
		return {"path": PROJECT_FILE, "detail": "external_change: " + ", ".join(PackedStringArray(differences))}
	for action: Dictionary in settings:
		if action["after"] == null:
			_erase_setting(action["key"])
		else:
			ProjectSettings.set_setting(action["key"], action["after_value"])
	var save_error: String = _save_settings_file(manifest, settings_record)
	if not save_error.is_empty():
		if save_error.begins_with("changed_during_apply") and not settings_record.get("installed", false):
			settings_record["state"] = "not_performed"
			manifest["settings_in_progress"] = false
		for action: Dictionary in settings:
			_set_setting_text(action["key"], action["before"])
		return {"path": PROJECT_FILE, "detail": save_error}
	manifest["settings_in_progress"] = false
	manifest["settings_performed"] = true
	settings_record["state"] = "done"
	for entry: Dictionary in manifest["files"]:
		if entry["kind"] == "settings_file":
			entry["after_sha256"] = _file_hash(PROJECT_FILE)
			entry["in_progress"] = false
			entry["performed"] = true
	if not _write_manifest(manifest):
		return {"path": PROJECT_FILE, "detail": "could not write the restore point manifest"}
	_count_done()
	return {}


## save_custom uses the same serializer as save() in 26.3. Render outside the project,
## journal the actual after hash, then replace project.godot with the aside algorithm.
func _save_settings_file(manifest: Dictionary, record: Dictionary) -> String:
	var rendered: String = _restore_dir(manifest["restore_id"]).path_join("settings.godot")
	if ProjectSettings.save_custom(rendered) != OK:
		return "could not render project settings"
	var expected: String = FileAccess.get_sha256(rendered)
	_name_temp_files(record, PROJECT_FILE, manifest["restore_id"], expected)
	if record["action"] == "settings":
		_settings_file_entry(manifest)["after_sha256"] = expected
	if not _write_manifest(manifest):
		return "could not journal project settings replacement"
	return _write_file(PROJECT_FILE, rendered, expected, record)


## Rollback success requires every planned path to have its before bytes or absence,
## independently of performed/reverted flags (including the action that failed).
func _before_failures(manifest: Dictionary) -> Array:
	var failed: Array = []
	for entry: Dictionary in manifest["files"]:
		var path: String = entry["from"] if entry["kind"] == "moved" else entry["path"]
		var current: String = _file_hash(path)
		if (entry["before_sha256"] == null and (FileAccess.file_exists(path) or DirAccess.dir_exists_absolute(ProjectSettings.globalize_path(path)))) or (entry["before_sha256"] != null and current != entry["before_sha256"]):
			failed.append(path)
		if entry["kind"] == "moved" and FileAccess.file_exists(entry["path"]):
			failed.append(entry["path"])
	for item: Dictionary in manifest.get("generated", []):
		if FileAccess.file_exists(item["path"]) or DirAccess.dir_exists_absolute(ProjectSettings.globalize_path(item["path"])):
			failed.append(item["path"])
	return failed


func _log_record(manifest: Dictionary, action: String, path: String, from: Variant, tag: String) -> Dictionary:
	var record: Dictionary = {"action": action, "path": path, "state": "in_progress", "time": int(Time.get_unix_time_from_system()), "tag": tag, "index": manifest["log"].size()}
	if from != null:
		record["from"] = from
	manifest["log"].append(record)
	return record


## The temporary and aside names a replacement of `path` may create, with their hashes:
## the temp holds `expected`, the aside holds whatever `path` holds now.
func _name_temp_files(record: Dictionary, path: String, tag: String, expected: Variant) -> void:
	var identity: String = str(_active_manifest.get("handoff_id", ""))
	if identity.is_empty():
		identity = tag
	var unique: String = identity + "-" + str(record["index"]) + "-" + _rng.generate_random_bytes(6).hex_encode()
	record["write_path"] = path
	record["temp"] = path.get_base_dir() + "/" + TEMP_PREFIX + unique
	record["temp_sha256"] = expected
	var current: String = _file_hash(path)
	if not record.has("validated_sha256"):
		record["validated_sha256"] = current if not current.is_empty() else null
	if not current.is_empty():
		record["aside"] = path + ASIDE_MARK + unique
		record["aside_sha256"] = current


## Sets a live setting from manifest text (null erases). Returns "" or an error.
func _set_setting_text(key: String, text: Variant) -> String:
	if text == null:
		_erase_setting(key)
		return ""
	var parsed: Dictionary = _parse_setting_text(key, str(text), true)
	if parsed.has("error"):
		return parsed["error"]
	ProjectSettings.set_setting(key, parsed["value"])
	return ""


## Writes a project file through the verified aside replacement. `source` is a staged file
## path, an absolute path or a PackedByteArray; `record` is the action's log record.
## Returns "" or the error text.
func _write_file(path: String, source: Variant, expected: String, record: Dictionary) -> String:
	var absolute: String = ProjectSettings.globalize_path(path)
	if DirAccess.make_dir_recursive_absolute(absolute.get_base_dir()) != OK:
		return "could not create the folder"
	return _replace_file(absolute, source, expected, record)


func _delete_file(path: String, expected: Variant = null, check_current: bool = false) -> String:
	var absolute: String = ProjectSettings.globalize_path(path)
	if DirAccess.dir_exists_absolute(absolute):
		return "a directory occupies the planned file path"
	if not FileAccess.file_exists(absolute):
		return ""
	return _retry_text(func() -> String:
		if check_current and not _matches_hash(path, expected):
			return "changed_during_apply: the target changed before deletion"
		return "" if DirAccess.remove_absolute(absolute) == OK else "could not delete the file")


## Writes the destination, then removes the source; if the source cannot be removed the
## destination is removed again and the entry fails.
func _move_file(from: String, to: String, source: Variant, expected: String, record: Dictionary) -> String:
	var from_absolute: String = ProjectSettings.globalize_path(from)
	var before: Variant = null
	for entry: Dictionary in _active_manifest["files"]:
		if entry.get("from") == from:
			before = entry["before_sha256"]
	var error: String = _write_file(to, source if source != null else from_absolute, expected, record)
	if not error.is_empty():
		return error
	error = _delete_file(from, before, true)
	if not error.is_empty():
		_delete_file(to, expected, true)
		return error
	return ""


## A closed and verified temp precedes the final target check. Native safe-save cannot
## expose a closed temp without committing it, so project writes use the aside scheme.
func _replace_file(absolute: String, source: Variant, expected: String, record: Dictionary) -> String:
	_replace_count += 1
	var fail_step: String = ""
	if not _active_fail_write.is_empty() and int(_active_fail_write.get("nth", 0)) == _replace_count:
		fail_step = str(_active_fail_write.get("step", ""))
	if not test_before_replace.is_empty() and record.get("write_path") == test_before_replace["path"]:
		var hook: Dictionary = test_before_replace
		test_before_replace = {}
		var file: FileAccess = FileAccess.open(absolute, FileAccess.WRITE_READ)
		if file == null:
			return "test writer could not open the target"
		file.store_string(hook["text"])
		file.close()
	var error: String = _replace_aside(absolute, source, expected, record, fail_step)
	if not error.is_empty() and not record.get("installed", false):
		return error
	if _active_corrupt_nth == _replace_count:
		_active_corrupt_nth = 0
		var bytes: PackedByteArray = FileAccess.get_file_as_bytes(absolute)
		var file: FileAccess = FileAccess.open(absolute, FileAccess.WRITE_READ)
		if file != null:
			file.store_buffer(bytes.slice(0, bytes.size() / 2))
			file.close()
	var installed: String = _file_hash(absolute)
	if installed != expected:
		# The path actually written can be `from` during a move revert.
		record["partial_path"] = record["write_path"]
		record["partial_sha256"] = installed
		if not _write_manifest(_active_manifest):
			return "could not journal the partial installed bytes"
		return "installed bytes do not match"
	return error


func _matches_hash(path: String, expected: Variant) -> bool:
	if expected == null:
		return not FileAccess.file_exists(path) and not DirAccess.dir_exists_absolute(ProjectSettings.globalize_path(path))
	return _file_hash(path) == expected


func _replace_aside(absolute: String, source: Variant, expected: String, record: Dictionary, fail_step: String) -> String:
	var temp: String = ProjectSettings.globalize_path(str(record["temp"]))
	var aside: String = ProjectSettings.globalize_path(str(record.get("aside", absolute + ASIDE_MARK + _rng.generate_random_bytes(8).hex_encode())))
	var error: String = _retry_text(func() -> String:
		if fail_step == "temp":
			return "could not create a temporary file in the target folder (injected)"
		var file: FileAccess = FileAccess.open(temp, FileAccess.WRITE_READ)
		if file == null:
			return "could not create a temporary file in the target folder"
		var copied: String = _copy_into(file, source)
		file.flush()
		file.close()
		# flush/close do not reliably set get_error in the Windows backend.
		if FileAccess.get_sha256(temp) != expected:
			copied = "closed temporary bytes do not match"
		return copied)
	if not error.is_empty():
		return error
	var prior: Variant = record.get("validated_sha256")
	var place: Callable = func() -> String:
		if not _matches_hash(absolute, prior):
			return "changed_during_apply: the target changed before replacement"
		if FileAccess.file_exists(aside):
			return "changed_during_apply: an aside copy already exists; copies retained"
		if prior != null:
			var writable: FileAccess = FileAccess.open(absolute, FileAccess.READ_WRITE)
			if writable == null:
				return "the existing file is not writable"
			writable.close()
			if not _matches_hash(absolute, prior):
				return "changed_during_apply: the target changed before replacement"
			if fail_step == "aside" or DirAccess.rename_absolute(absolute, aside) != OK:
				return "could not rename the existing file aside"
		if FileAccess.file_exists(absolute) or DirAccess.dir_exists_absolute(absolute):
			_preserve_displaced(aside, record)
			return "changed_during_apply: the target reappeared; both copies retained"
		if fail_step != "place" and DirAccess.rename_absolute(temp, absolute) == OK:
			record["installed"] = true
			if FileAccess.get_sha256(absolute) != expected:
				return "installed bytes do not match"
			if prior != null:
				if FileAccess.get_sha256(aside) != prior:
					if not _preserve_displaced(aside, record):
						return "could not preserve displaced bytes"
				elif not _retry(func() -> bool: return _file_hash(aside) == prior and DirAccess.remove_absolute(aside) == OK):
					record["leftover"] = true
			return ""
		if prior != null:
			var restored: String = _retry_text(func() -> String:
				if FileAccess.file_exists(absolute) or DirAccess.dir_exists_absolute(absolute):
					return "changed_during_apply: the target reappeared; both copies retained"
				return "" if DirAccess.rename_absolute(aside, absolute) == OK else "could not restore the aside; recovery copies retained")
			if not restored.is_empty():
				_preserve_displaced(aside, record)
				return restored
		return "could not move the written file into place"
	error = _retry_text(place)
	if not error.is_empty() and FileAccess.file_exists(temp):
		if FileAccess.get_sha256(temp) == expected:
			DirAccess.remove_absolute(temp)
	return error


## Retain unexpected aside bytes in the restore point; wire warnings name res:// only.
func _preserve_displaced(aside: String, record: Dictionary) -> bool:
	if not FileAccess.file_exists(aside):
		return true
	if _active_manifest.is_empty() or not record.has("write_path"):
		return false
	var digest: String = FileAccess.get_sha256(aside)
	var relative: String = "displaced/" + str(record["index"]) + "-" + _rng.generate_random_bytes(6).hex_encode()
	var saved: String = _restore_dir(_active_manifest["restore_id"]).path_join(relative)
	if DirAccess.make_dir_recursive_absolute(saved.get_base_dir()) != OK or DirAccess.copy_absolute(aside, saved) != OK or FileAccess.get_sha256(saved) != digest:
		return false
	if not _active_manifest.has("displaced"):
		_active_manifest["displaced"] = []
	_active_manifest["displaced"].append({"path": record["write_path"], "copy": relative, "sha256": digest})
	_warn(_active_manifest["warnings"], "displaced", record["write_path"], "unexpected aside bytes were retained in the restore point")
	return _write_manifest(_active_manifest)


## Copies `source` (PackedByteArray, or a file path) into an open FileAccess in chunks.
func _copy_into(file: FileAccess, source: Variant) -> String:
	if source is PackedByteArray:
		file.store_buffer(source)
		return "" if file.get_error() == OK else "write failed"
	var reader: FileAccess = FileAccess.open(str(source), FileAccess.READ)
	if reader == null:
		return "could not read the contents to write"
	while reader.get_position() < reader.get_length():
		var chunk: PackedByteArray = reader.get_buffer(mini(COPY_CHUNK, reader.get_length() - reader.get_position()))
		if reader.get_error() != OK and reader.get_error() != ERR_FILE_EOF:
			reader.close()
			return "could not read the contents to write"
		file.store_buffer(chunk)
		if file.get_error() != OK:
			reader.close()
			return "write failed"
	reader.close()
	return ""


## Calls `attempt` until it returns true, with backoff (10, 20, 40 ... ms) for up to 2 s.
func _retry(attempt: Callable) -> bool:
	return _retry_text(func() -> String: return "" if bool(attempt.call()) else "failed").is_empty()


## Calls `attempt` (returns "" on success or an error text) until it succeeds, with backoff
## (doubling from `first_pause`) for up to 2 s. Returns "" or the last error text.
func _retry_text(attempt: Callable, first_pause: int = RETRY_FIRST_MSEC) -> String:
	var waited: int = 0
	var pause: int = first_pause
	while true:
		var error: String = str(attempt.call())
		if error.is_empty():
			return ""
		if error.begins_with("changed_during_apply") or error.begins_with("installed bytes") or error.begins_with("could not restore the aside"):
			return error
		if waited >= RETRY_TOTAL_MSEC:
			return error
		var step: int = mini(pause, RETRY_TOTAL_MSEC - waited)
		OS.delay_msec(step)
		waited += step
		pause *= 2
	return "failed"


## Undoes a failed apply by the current hash of every planned path. Returns {complete,
## failed}; complete only when every planned path is back in its before state.
func _rollback(manifest: Dictionary) -> Dictionary:
	_active_fail_write = {}
	_active_crash_after = -1
	_active_corrupt_nth = 0
	var outcome: Dictionary = _restore(manifest, false)
	manifest["reverted"] = outcome["failed"].is_empty()
	manifest["partially_reverted"] = not manifest["reverted"]
	manifest["reverted_time"] = int(Time.get_unix_time_from_system())
	manifest["status"] = "failed"
	manifest["phase"] = "final"
	var failed: Array = outcome["failed"].duplicate()
	failed.append_array(_before_failures(manifest))
	manifest["reverted"] = failed.is_empty()
	manifest["partially_reverted"] = not manifest["reverted"]
	manifest["rollback"] = {"complete": failed.is_empty(), "failed": failed.duplicate()}
	if not _write_manifest(manifest):
		failed.append("restore point manifest")
	return {"complete": manifest["reverted"] and failed.is_empty(), "failed": failed}


## Records sidecars absent before apply and generated by the scan (with their hash) so
## a revert removes them unless the person changed them.
func _record_generated(manifest: Dictionary, recovery: bool = false) -> void:
	var known: Dictionary = {}
	for entry: Dictionary in manifest["files"]:
		known[entry["path"]] = true
	var generated: Array = manifest["generated"]
	var listed: Dictionary = {}
	for item: Dictionary in generated:
		listed[item["path"]] = true
	for entry: Dictionary in manifest["files"]:
		if entry["kind"] in ["deleted", "settings_file"] or (recovery and entry["kind"] not in ["created", "moved"]):
			continue
		for suffix: String in SIDECARS:
			var side: String = str(entry["path"]) + suffix
			if known.has(side) or listed.has(side):
				continue
			if entry.get("sidecars_before", {}).get(side, {}).get("exists", false):
				continue
			var digest: String = _file_hash(side)
			if not digest.is_empty():
				generated.append({"path": side, "sha256": digest})
				listed[side] = true


# --- Revert -------------------------------------------------------------------------------

## Planned file entries not yet back in their before state (settings_file excluded).
func _pending_entries(manifest: Dictionary) -> Array:
	var pending: Array = []
	for entry: Dictionary in manifest["files"]:
		if entry["kind"] != "settings_file":
			pending.append(entry)
	return pending


func _settings_pending(manifest: Dictionary) -> bool:
	if manifest.get("settings_reverted", false) or manifest["settings"].is_empty():
		return false
	for record: Dictionary in manifest.get("log", []):
		if record.get("action") == "settings" and record.get("state") == "not_performed":
			return false
	if manifest.get("settings_performed", false) or manifest.get("settings_in_progress", false):
		return true
	# Older manifests can have a save in progress before their performed flag was
	# persisted. The planned file hash, rather than that flag, decides recovery.
	var entry: Dictionary = _settings_file_entry(manifest)
	return not entry.is_empty() and _file_hash(PROJECT_FILE) != str(entry["before_sha256"])


func _settings_file_entry(manifest: Dictionary) -> Dictionary:
	for entry: Dictionary in manifest["files"]:
		if entry["kind"] == "settings_file":
			return entry
	return {}


## Settings revert mode: "none" when project.godot still holds its pre-apply bytes (only
## the live values need restoring), "bytes" when it is exactly what the apply left,
## "keys" otherwise (only the handed-off keys are restored and the file is re-saved).
func _settings_mode(manifest: Dictionary) -> String:
	var entry: Dictionary = _settings_file_entry(manifest)
	if entry.is_empty():
		return "keys"
	var current: String = _file_hash(PROJECT_FILE)
	if entry["before_sha256"] != null and current == entry["before_sha256"]:
		return "none"
	if entry["after_sha256"] != null and current == entry["after_sha256"]:
		return "bytes"
	if _unfinished_paths(manifest).has(PROJECT_FILE):
		return "bytes"
	return "keys"


## Only records already in progress on entry qualify as this bridge's partial writes.
## A refused replacement is explicitly not_performed and never qualifies.
func _unfinished_paths(manifest: Dictionary) -> Dictionary:
	var paths: Dictionary = {}
	for record: Dictionary in manifest.get("log", []):
		var path: String = str(record.get("write_path", record.get("path", "")))
		if record.get("state") == "in_progress":
			paths[path] = true
		elif record.get("state") == "done":
			paths.erase(path)
	return paths


## Where a planned entry's path stands now: "before", "after", "missing" or "other".
func _path_state(path: String, before: Variant, after: Variant) -> String:
	var current: String = _file_hash(path)
	if current.is_empty():
		return "other" if FileAccess.file_exists(path) or DirAccess.dir_exists_absolute(ProjectSettings.globalize_path(path)) else "missing"
	if before != null and current == before:
		return "before"
	if after != null and current == after:
		return "after"
	return "other"


func _revert_conflicts(manifest: Dictionary, force: bool, warnings: Array) -> Array:
	var refused: Array = []
	var unfinished: Dictionary = _unfinished_paths(manifest)
	var paths: Dictionary = {}
	var removed: Dictionary = {}
	var touched: Dictionary = {}
	for entry: Dictionary in _pending_entries(manifest):
		var path: String = entry["path"]
		paths[path] = true
		for candidate: String in ([path, entry["from"]] if entry["kind"] == "moved" else [path]):
			touched[candidate] = entry
			var link: String = _link_problem(candidate)
			if not link.is_empty():
				refused.append({"path": candidate, "reason": "link", "detail": link})
		var state: String = _path_state(path, entry["before_sha256"], entry["after_sha256"])
		match entry["kind"]:
			"created":
				removed[path] = entry
				if not force and not unfinished.has(path) and state == "other":
					refused.append({"path": path, "reason": "conflict", "detail": "the file changed since the apply"})
			"overwritten":
				if not force and not unfinished.has(path) and state == "other":
					refused.append({"path": path, "reason": "conflict", "detail": "the file changed since the apply"})
			"deleted":
				if not force and not unfinished.has(path) and state == "other":
					refused.append({"path": path, "reason": "conflict", "detail": "a file appeared at the deleted path since the apply"})
			"moved":
				removed[path] = entry
				paths[entry["from"]] = true
				if not force and not unfinished.has(path) and state == "other":
					refused.append({"path": path, "reason": "conflict", "detail": "the file changed since the apply"})
				var from_state: String = _path_state(entry["from"], entry["before_sha256"], null)
				if not force and not unfinished.has(entry["from"]) and from_state == "other":
					refused.append({"path": entry["from"], "reason": "conflict", "detail": "a different file appeared at the move source since the apply"})
	# Removing or reimporting an asset can delete or rewrite its current sidecars.
	# Explicit entries have their own checks; unlisted sidecars need ownership checks.
	var generated: Dictionary = {}
	for item: Dictionary in manifest.get("generated", []):
		generated[item["path"]] = item["sha256"]
	var checked_sidecars: Dictionary = {}
	for path: String in touched:
		for suffix: String in SIDECARS:
			var side: String = path + suffix
			if paths.has(side):
				continue
			var link: String = _link_problem(side)
			if not link.is_empty():
				refused.append({"path": side, "reason": "link", "detail": link})
				continue
			if not FileAccess.file_exists(side):
				continue
			paths[side] = true
			checked_sidecars[side] = true
			var current: String = _file_hash(side)
			var before: Dictionary = touched[path].get("sidecars_before", {}).get(side, {})
			var unchanged: bool = not current.is_empty() and (current == generated.get(side) or (before.get("exists", false) and current == before.get("sha256")))
			if not unchanged:
				if force:
					_warn(warnings, "sidecar_changed", side, "the current sidecar is saved in pre_revert_restore_id before reverting")
				else:
					refused.append({"path": side, "reason": "conflict", "detail": "sidecar_changed"})
	for item: Dictionary in manifest.get("generated", []):
		var side: String = item["path"]
		var current: String = _file_hash(side)
		if current.is_empty():
			continue
		paths[side] = true
		if current != item["sha256"] and not checked_sidecars.has(side):
			if force:
				_warn(warnings, "sidecar_changed", side, "the current sidecar is saved in pre_revert_restore_id before reverting")
			else:
				refused.append({"path": side, "reason": "conflict", "detail": "sidecar_changed"})
	if _settings_pending(manifest):
		paths[PROJECT_FILE] = true
		if _settings_mode(manifest) == "keys":
			for entry: Dictionary in manifest["settings"]:
				var key: String = entry["key"]
				var state: Dictionary = _setting_state(key)
				var current: Variant = state["text"] if state["in_file"] else null
				if not force and not _same_setting(key, current, entry["after"]) and not _same_setting(key, current, entry["before"]):
					refused.append({"path": PROJECT_FILE + "#" + key, "reason": "conflict", "detail": "the setting changed since the apply"})
		var differences: Array = [] if unfinished.has(PROJECT_FILE) else _external_differences()
		if not differences.is_empty():
			refused.append({"path": PROJECT_FILE, "reason": "external_change", "detail": "project.godot on disk differs from the editor's settings (someone changed the file outside this editor); reload the project, then revert again: " + ", ".join(PackedStringArray(differences))})
	# Files the revert removes must not be used by anything else.
	if not removed.is_empty():
		var exclude: Dictionary = paths.duplicate()
		var dependents: Dictionary = _dependents(removed.keys(), exclude)
		for target: String in dependents.keys():
			var users: PackedStringArray = PackedStringArray(dependents[target])
			if force:
				_warn(warnings, "dependent", target, "%s is used by %s" % [target, ", ".join(users)])
			else:
				refused.append({"path": target, "reason": "dependent", "detail": "%s is used by %s; update or remove those first" % [target, ", ".join(users)]})
	refused.append_array(_revert_import_problems(manifest))
	_revert_open_files(paths, removed, force, warnings, refused)
	var validated: Dictionary = {}
	for path: String in paths:
		var digest: String = _file_hash(path)
		validated[path] = digest if not digest.is_empty() else null
	manifest["validated_revert_hashes"] = validated
	return refused


func _revert_import_problems(manifest: Dictionary) -> Array:
	var restored: Dictionary = {}
	var assets: Dictionary = {}
	for entry: Dictionary in _pending_entries(manifest):
		var path: String = entry["from"] if entry["kind"] == "moved" else entry["path"]
		restored[path] = _restore_file(manifest["restore_id"], path) if entry["before_sha256"] != null else ""
		assets[_asset_of(path)] = true
		if entry["kind"] == "moved":
			restored[entry["path"]] = ""
			assets[_asset_of(entry["path"])] = true
	var refused: Array = []
	for asset: String in assets:
		if restored.get(asset, asset).is_empty():
			continue
		var side: String = str(restored.get(asset + ".import", asset + ".import"))
		if not side.is_empty() and FileAccess.file_exists(side):
			var problem: String = _import_side_effect(side)
			if not problem.is_empty():
				refused.append({"path": asset, "reason": "unsupported", "detail": problem})
		elif asset.get_extension().to_lower() == "csv":
			refused.append({"path": asset, "reason": "unsupported", "detail": "the default CSV importer writes translation files into res://; import it in the editor"})
	return refused


func _revert_open_files(paths: Dictionary, removed: Dictionary, force: bool, warnings: Array, refused: Array) -> void:
	var open_scenes: PackedStringArray = _state.open_scenes()
	var soft: Array = []
	for path: String in paths.keys():
		if path in open_scenes:
			if removed.has(path):
				soft.append({"path": path, "reason": "open_scene", "detail": "the scene is open in the editor and the revert removes it; close it, then revert again"})
			elif not _state.can_check_scene_unsaved():
				soft.append({"path": path, "reason": "open_scene", "detail": "the scene is open in the editor; " + STOCK_OPEN_DETAIL.replace("apply", "revert")})
			elif _state.is_scene_unsaved(path):
				soft.append({"path": path, "reason": "unsaved", "detail": "the open scene has unsaved edits; save or close it, then revert again"})
		elif _state.can_check_resource_unsaved() and _state.is_resource_unsaved(path):
			soft.append({"path": path, "reason": "unsaved", "detail": "the resource has unsaved edits in the editor; save or close it, then revert again"})
	var inspected: Dictionary = _state.inspector_paths()
	var shaders: Dictionary = _state.shader_editor_paths()
	for path: String in paths.keys():
		if path in open_scenes:
			continue
		if inspected.has(path):
			soft.append({"path": path, "reason": "open_resource", "detail": "the resource is open in the inspector; close it, then revert again"})
		if shaders["paths"].has(path):
			soft.append({"path": path, "reason": "open_resource", "detail": "the shader is open in the shader editor; close it, then revert again"})
		elif not shaders["ok"] and path.get_extension().to_lower() in SHADER_LIKE:
			soft.append({"path": path, "reason": "unknown_editor_state", "detail": "the shader editor's open files could not be read"})
	var mapping: Dictionary = _state.open_tabs()
	if not mapping["ok"]:
		for path: String in paths.keys():
			soft.append({"path": path, "reason": "unknown_editor_state", "detail": str(mapping["detail"])})
	else:
		for tab: Dictionary in mapping["tabs"]:
			var owner: String = str(tab["path"]).get_slice("::", 0)
			if not paths.has(owner):
				continue
			if tab["script"] == null:
				soft.append({"path": owner, "reason": "open_resource", "detail": "the file is open in a script-editor text tab; close it, then revert again"})
			elif tab["unsaved"]:
				soft.append({"path": owner, "reason": "unsaved", "detail": "the script is open with unsaved edits; save or close it, then revert again"})
			elif removed.has(owner) and owner == str(tab["path"]):
				soft.append({"path": owner, "reason": "open_script", "detail": "the script is open in a tab and the revert removes it; close the tab, then revert again"})
	var seen: Dictionary = {}
	for item: Dictionary in soft:
		if seen.has(item["path"]):
			continue
		seen[item["path"]] = true
		if force:
			_warn(warnings, "open_file_not_reloaded", item["path"], str(item["detail"]))
		else:
			refused.append(item)


## Every restore copy a revert may need must exist and match its recorded hash before
## anything is written. Returns refusals (empty when all copies check out).
func _verify_restore_copies(manifest: Dictionary) -> Array:
	var problems: Array = []
	var restore_id: String = manifest["restore_id"]
	for entry: Dictionary in manifest["files"]:
		if entry["before_sha256"] == null:
			continue
		if entry["kind"] == "settings_file" and (not _settings_pending(manifest) or _settings_mode(manifest) != "bytes"):
			continue
		var source: String = entry["from"] if entry["kind"] == "moved" else entry["path"]
		var copy: String = _restore_file(restore_id, source)
		if not FileAccess.file_exists(copy):
			problems.append({"path": source, "reason": "restore_copy_missing", "detail": "the restore point has no copy of this file"})
		elif FileAccess.get_sha256(copy) != entry["before_sha256"]:
			problems.append({"path": source, "reason": "restore_copy_missing", "detail": "the restore point's copy of this file does not match its recorded hash"})
	for side: String in manifest.get("sidecar_survivors", {}):
		var saved: Dictionary = manifest["sidecar_survivors"][side]
		var copy: String = _restore_dir(restore_id).path_join(saved["copy"])
		if not FileAccess.file_exists(copy) or FileAccess.get_sha256(copy) != saved["sha256"]:
			problems.append({"path": side, "reason": "restore_copy_missing", "detail": "the preserved sidecar copy is missing or does not match"})
	return problems


## Saves the current state of everything a forced revert will touch as a new restore
## point, so the revert of that point brings the discarded changes back.
func _save_pre_revert_point(manifest: Dictionary) -> Dictionary:
	var now: int = int(Time.get_unix_time_from_system())
	var files: Array = []
	var applied: Array = []
	var seen: Dictionary = {}
	var survivors: Dictionary = {}
	for entry: Dictionary in _pending_entries(manifest):
		match entry["kind"]:
			"created":
				_pre_revert_entry(files, seen, entry["path"], null)
			"overwritten", "deleted":
				_pre_revert_entry(files, seen, entry["path"], entry["before_sha256"])
			"moved":
				_pre_revert_entry(files, seen, entry["path"], null)
				_pre_revert_entry(files, seen, entry["from"], entry["before_sha256"])
	# The editor's scan can remove or rewrite sidecars without explicit bridge
	# actions. Capture them at every removed, restored or overwritten asset path.
	for entry: Dictionary in _pending_entries(manifest):
		for path: String in ([entry["path"], entry["from"]] if entry["kind"] == "moved" else [entry["path"]]):
			for suffix: String in SIDECARS:
				var side: String = path + suffix
				_pre_revert_entry(files, seen, side, null)
				if FileAccess.file_exists(side) and not FileAccess.file_exists(path):
					# Reverting this backup removes the restored asset. Its scan must
					# not discard the person's sidecar that was already an orphan.
					survivors[side] = {"copy": "files/" + side.trim_prefix("res://"), "sha256": _file_hash(side)}
	for item: Dictionary in manifest.get("generated", []):
		_pre_revert_entry(files, seen, item["path"], null)
	var settings: Array = []
	if _settings_pending(manifest):
		for entry: Dictionary in manifest["settings"]:
			var state: Dictionary = _setting_state(entry["key"])
			settings.append({"key": entry["key"], "before": state["text"] if state["in_file"] else null, "after": entry["before"]})
		# Seal the expected restore-copy hash before any restore can be interrupted.
		var current: String = _file_hash(PROJECT_FILE)
		var settings_entry: Dictionary = _file_entry(PROJECT_FILE, "settings_file", current if not current.is_empty() else null, _settings_file_entry(manifest).get("before_sha256"))
		settings_entry["performed"] = true
		files.append(settings_entry)
	for entry: Dictionary in files:
		applied.append(entry["path"])
	var pre: Dictionary = {
		"format": MANIFEST_FORMAT, "kind": "pre_revert", "restore_id": _new_restore_id(), "handoff_id": "",
		"pre_revert_of": manifest["restore_id"], "project_id": _project_id, "instance_id": _instance_id, "phase": "writing", "time": now,
		"time_text": Time.get_datetime_string_from_unix_time(now) + "Z",
		"files": files, "settings": settings, "settings_performed": not settings.is_empty(), "settings_in_progress": false,
		"settings_reverted": false, "log": [], "generated": [], "applied": applied, "complete": false, "reverted": false,
		"partially_reverted": false, "reverted_time": null, "status": "pre_revert", "warnings": [],
		"sidecar_survivors": survivors,
	}
	var error: String = _save_restore_point(pre)
	if not error.is_empty():
		return {"error": "could not save the pre-revert restore point: " + error}
	return pre


## One pre-revert entry describing what the forced revert does to `path`: the current
## state is the "before" copy; `after` is what the revert puts there (null = removes it).
func _pre_revert_entry(files: Array, seen: Dictionary, path: String, after: Variant) -> void:
	if seen.has(path):
		return
	seen[path] = true
	var current: String = _file_hash(path)
	var kind: String
	if current.is_empty():
		if after == null:
			return
		kind = "created"
	else:
		kind = "deleted" if after == null else "overwritten"
	var entry: Dictionary = _file_entry(path, kind, current if not current.is_empty() else null, after)
	entry["performed"] = true
	files.append(entry)


## After the forced revert ran, record the real on-disk state as the pre-revert point's
## "after" hashes (settings may have been restored by key).
func _seal_pre_revert_point(pre: Dictionary) -> bool:
	for entry: Dictionary in pre["files"]:
		var current: String = _file_hash(entry["path"])
		entry["after_sha256"] = current if not current.is_empty() else null
		if entry["kind"] == "created" and entry["after_sha256"] == null:
			entry["reverted"] = true
	pre["phase"] = "final"
	pre["complete"] = true
	return _write_manifest(pre)


## Puts a restore point back, newest action first, deciding every planned path by its
## current hash: missing or holding the after bytes -> restore from the copy (or remove a
## created file); holding the before bytes -> nothing to do; anything else -> failed
## (unless force). Marks each entry reverted once its path is in the before state. Returns
## {restored, failed, touched, reimport, scene_reloads, script_reloads, cached_scripts,
## settings_restored_by_key, leftovers}.
func _restore(manifest: Dictionary, force: bool) -> Dictionary:
	_active_manifest = manifest
	var unfinished: Dictionary = _unfinished_paths(manifest)
	var restored: Array = []
	var failed: Array = []
	var leftovers: Array = []
	var touched: PackedStringArray = PackedStringArray()
	var reimport: PackedStringArray = PackedStringArray()
	var restore_id: String = manifest["restore_id"]
	var by_key: bool = false
	for item: Dictionary in manifest.get("generated", []):
		var side: String = item["path"]
		if not FileAccess.file_exists(side):
			continue
		var record: Dictionary = _log_record(manifest, "revert_generated", side, null, restore_id)
		if not _write_manifest(manifest):
			failed.append(side + " (could not write in_progress manifest)")
			break
		var error: String = _undo_created(side, item["sha256"], force)
		if error.is_empty():
			item["reverted"] = true
			record["state"] = "done"
			touched.append(side)
		else:
			failed.append(side + " (" + error + ")")
		if not _write_manifest(manifest):
			failed.append(side + " (could not write done manifest)")
			break
		if error.is_empty():
			_count_done()
	var pending: Array = _pending_entries(manifest)
	pending.reverse()
	for entry: Dictionary in pending:
		var path: String = entry["path"]
		var error: String = ""
		var record: Dictionary = _log_record(manifest, "revert_" + str(entry["kind"]), path, entry.get("from"), restore_id)
		if entry["kind"] in ["overwritten", "deleted"]:
			_name_temp_files(record, path, restore_id, entry["before_sha256"])
		elif entry["kind"] == "moved":
			_name_temp_files(record, entry["from"], restore_id, entry["before_sha256"])
		if record.has("write_path") and manifest.get("validated_revert_hashes", {}).has(record["write_path"]):
			record["validated_sha256"] = manifest["validated_revert_hashes"][record["write_path"]]
		if not _write_manifest(manifest):
			failed.append(path + " (could not write in_progress manifest)")
			break
		match entry["kind"]:
			"created":
				error = _undo_created(path, entry["after_sha256"], force or unfinished.has(path))
			"overwritten", "deleted":
				error = _undo_written(restore_id, path, entry["before_sha256"], entry["after_sha256"], force or unfinished.has(path), record)
			"moved":
				error = _undo_written(restore_id, entry["from"], entry["before_sha256"], null, force or unfinished.has(entry["from"]), record)
				if error.is_empty():
					error = _undo_created(path, entry["after_sha256"], force or unfinished.has(path))
				touched.append(entry["from"])
				reimport.append(_asset_of(entry["from"]))
		touched.append(path)
		reimport.append(_asset_of(path))
		if error.is_empty():
			leftovers.append_array(_clean_recorded_files(manifest, entry))
		if error.is_empty():
			entry["reverted"] = true
			entry["in_progress"] = false
			record["state"] = "done"
			restored.append(path)
		else:
			if error.begins_with("conflict") or error.begins_with("changed_during_apply"):
				record["state"] = "not_performed"
			failed.append(path + " (" + error + ")")
		if not _write_manifest(manifest):
			failed.append(path + " (could not write done manifest)")
			break
		if error.is_empty():
			_count_done()
	if _settings_pending(manifest):
		var mode: String = _settings_mode(manifest)
		var error: String = ""
		var record: Dictionary = _log_record(manifest, "revert_settings", PROJECT_FILE, null, restore_id)
		var settings_entry: Dictionary = _settings_file_entry(manifest)
		if mode == "keys":
			var differences: Array = _external_differences()
			if not differences.is_empty():
				error = "external_change: " + ", ".join(PackedStringArray(differences))
		if mode == "bytes":
			_name_temp_files(record, PROJECT_FILE, restore_id, settings_entry["before_sha256"])
		if error.is_empty() and not _write_manifest(manifest):
			error = "could not write in_progress manifest"
		if error.is_empty():
			if mode == "bytes":
				error = _restore_bytes(restore_id, PROJECT_FILE, settings_entry["before_sha256"], record)
				if error.is_empty():
					_sync_live_settings_to_disk()
			elif mode == "none":
				_sync_live_settings_to_disk()
			else:
				by_key = true
				for entry: Dictionary in manifest["settings"]:
					var problem: String = _set_setting_text(entry["key"], entry["before"])
					if not problem.is_empty():
						error = str(entry["key"]) + ": " + problem
						break
				if error.is_empty():
					error = _save_settings_file(manifest, record)
				if not error.is_empty():
					_sync_live_settings_to_disk()
		touched.append(PROJECT_FILE)
		if error.is_empty():
			manifest["settings_reverted"] = true
			manifest["settings_in_progress"] = false
			settings_entry["reverted"] = true
			record["state"] = "done"
			restored.append(PROJECT_FILE)
		else:
			failed.append(PROJECT_FILE + " (" + error + ")")
		if not _write_manifest(manifest):
			failed.append(PROJECT_FILE + " (could not write done manifest)")
		elif error.is_empty():
			_count_done()
	var scene_reloads: Array = []
	var script_reloads: Array = []
	var cached_scripts: Array = []
	var open_scenes: PackedStringArray = _state.open_scenes()
	for path: String in touched:
		if path in open_scenes and _state.can_check_scene_unsaved() and not _state.is_scene_unsaved(path) and FileAccess.file_exists(path):
			if not (path in scene_reloads):
				scene_reloads.append(path)
	var mapping: Dictionary = _state.open_tabs()
	if mapping["ok"]:
		for tab: Dictionary in mapping["tabs"]:
			if tab["script"] != null and not tab["unsaved"] and tab["path"] in touched and FileAccess.file_exists(tab["path"]):
				script_reloads.append(tab["path"])
	for path: String in touched:
		if path.get_extension().to_lower() == "gd" and FileAccess.file_exists(path) and not (path in script_reloads) and not (path in cached_scripts):
			cached_scripts.append(path)
	return {"restored": restored, "failed": failed, "touched": touched, "reimport": reimport,
		"scene_reloads": scene_reloads, "script_reloads": script_reloads, "cached_scripts": cached_scripts,
		"settings_restored_by_key": by_key, "leftovers": leftovers}


## A created file (or a move destination) goes away: nothing if missing, delete if it
## holds the after bytes, otherwise a conflict unless force.
func _undo_created(path: String, after: Variant, force: bool) -> String:
	var state: String = _path_state(path, null, after)
	if state == "missing":
		return ""
	if state == "after" or force:
		return _delete_file(path)
	return "conflict: the file holds other bytes"


## An overwritten, deleted or moved-away file comes back: nothing if it holds the before
## bytes, restore from the copy if missing or holding the after bytes, otherwise a conflict
## unless force.
func _undo_written(restore_id: String, path: String, before: Variant, after: Variant, force: bool, record: Dictionary) -> String:
	var state: String = _path_state(path, before, after)
	if state == "before":
		return ""
	if state == "other" and not force:
		return "conflict: the file holds other bytes"
	return _restore_bytes(restore_id, path, before, record)


func _restore_bytes(restore_id: String, path: String, expected: Variant, record: Dictionary) -> String:
	if expected == null:
		return ""
	var source: String = _restore_file(restore_id, path)
	if not FileAccess.file_exists(source):
		return "restore copy missing"
	if FileAccess.get_sha256(source) != expected:
		return "restore copy does not match"
	return _write_file(path, source, expected, record)


## Removes the temp and aside files the manifest's log recorded for `entry`'s paths when
## they hold the bytes the record expects; anything else stays and is reported. Returns
## the paths left behind.
func _clean_recorded_files(manifest: Dictionary, entry: Dictionary) -> Array:
	var left: Array = []
	var paths: Dictionary = {entry["path"]: true}
	if entry.has("from"):
		paths[entry["from"]] = true
	for record: Dictionary in manifest.get("log", []):
		if not paths.has(record.get("path", "")) and not paths.has(record.get("from", "")):
			continue
		var files: Dictionary = _recorded_copies(record)
		for file: String in files:
			if not FileAccess.file_exists(file):
				continue
			if _file_hash(file) != files[file]["expected"] or DirAccess.remove_absolute(ProjectSettings.globalize_path(file)) != OK:
				left.append(file)
	return left


func _recorded_copies(record: Dictionary) -> Dictionary:
	var files: Dictionary = {}
	for kind: String in ["temp", "aside"]:
		if record.has(kind):
			files[str(record[kind])] = {"kind": kind, "expected": record.get(kind + "_sha256")}
	for item: Dictionary in record.get("retained_temps", []):
		files[str(item["path"])] = {"kind": "temp", "expected": item["sha256"]}
	return files


# --- Enable-time recovery -------------------------------------------------------------------

## A restore point another editor process left in its write or finish phase: not all
## actions done -> stays incomplete; all done -> applied, with an `interrupted` warning
## because its reloads and checks never ran. Returns true when the manifest was changed.
func _settle_interrupted(manifest: Dictionary) -> bool:
	if manifest.get("phase", "final") == "final" or manifest.get("instance_id", "") == _instance_id:
		return false
	if manifest.get("phase") != "reverting" and manifest.get("kind", "handoff") == "handoff":
		_record_generated(manifest, true)
		manifest["generated_recovery_pending"] = true
	if manifest.get("phase") == "reverting":
		manifest["reverted"] = false
		manifest["partially_reverted"] = true
	manifest["phase"] = "final"
	if not manifest.get("partially_reverted", false) and manifest.get("complete", false) and manifest.get("status") == null:
		var warnings: Array = manifest.get("warnings", [])
		_warn(warnings, "interrupted", null, "the editor exited before the handoff's reloads and checks finished; open scenes and scripts may be stale")
		manifest["warnings"] = warnings
		manifest["status"] = "applied_with_warnings"
	return _write_manifest(manifest)


## Leftover `*.rah-old-*` and `.rah-tmp-*` files in the project. Those a manifest records
## are resolved: an aside whose target is missing is renamed back; asides and temps holding
## the bytes the record expects are removed. Everything else is reported and never deleted.
func _resolve_leftovers(manifests: Array) -> Dictionary:
	var recorded: Dictionary = {}
	var native_candidates: Array = []
	for manifest: Dictionary in manifests:
		for record: Dictionary in manifest.get("log", []):
			var files: Dictionary = _recorded_copies(record)
			for file: String in files:
				recorded[_fold(file)] = files[file]
			# A kill between native temp creation and journaling can leave an unnamed
			# engine temp. Report that family beside the journaled target; never delete it.
			var target: String = str(record.get("path", ""))
			if target.begins_with("res://") and _link_problem(target).is_empty():
				for name: String in DirAccess.get_files_at(target.get_base_dir()):
					if name.begins_with(target.get_file()) and name.ends_with(".tmp") and name.substr(target.get_file().length()).trim_suffix(".tmp").is_valid_int():
						native_candidates.append(target.get_base_dir().path_join(name))
	var resolved: Array = []
	var unresolved: Array = []
	var unrecorded: Array = []
	var candidates: Array = _leftover_files()
	candidates.append_array(native_candidates)
	for file: String in recorded:
		if FileAccess.file_exists(file) and not (file in candidates):
			candidates.append(file)
	for file: String in candidates:
		if not FileAccess.file_exists(file):
			continue
		if not _link_problem(file).is_empty():
			unresolved.append(file)
			continue
		var info: Dictionary = recorded.get(_fold(file), {})
		if info.is_empty():
			unrecorded.append(file)
			continue
		var current: String = _file_hash(file)
		var absolute: String = ProjectSettings.globalize_path(file)
		if current != info["expected"]:
			unresolved.append(file)
			continue
		if info["kind"] == "aside":
			var target: String = file.substr(0, file.rfind(ASIDE_MARK))
			if not FileAccess.file_exists(target):
				if _link_problem(target).is_empty() and _retry(func() -> bool: return not FileAccess.file_exists(target) and not DirAccess.dir_exists_absolute(ProjectSettings.globalize_path(target)) and DirAccess.rename_absolute(absolute, ProjectSettings.globalize_path(target)) == OK):
					resolved.append(file + " -> " + target)
				else:
					unresolved.append(file)
				continue
		if DirAccess.remove_absolute(absolute) == OK:
			resolved.append(file)
		else:
			unresolved.append(file)
	return {"resolved": resolved, "unresolved": unresolved, "unrecorded": unrecorded}


func _leftover_files() -> Array:
	var found: Array = []
	var pending: Array = ["res://"]
	while not pending.is_empty():
		var folder: String = pending.pop_back()
		var dir: DirAccess = DirAccess.open(folder)
		if dir == null:
			continue
		dir.include_hidden = true
		dir.list_dir_begin()
		var name: String = dir.get_next()
		while not name.is_empty():
			if name == "." or name == "..":
				name = dir.get_next()
				continue
			var path: String = ("res://" + name) if folder == "res://" else (folder + "/" + name)
			if dir.current_is_dir():
				if not (name.to_lower() in REFUSED_FOLDERS) and not dir.is_link(path):
					pending.append(path)
			elif not dir.is_link(path) and (name.begins_with(TEMP_PREFIX) or name.find(ASIDE_MARK) > 0):
				found.append(path)
			name = dir.get_next()
		dir.list_dir_end()
	return found


# --- Restore store ------------------------------------------------------------------------

func _restore_dir(restore_id: String) -> String:
	return _restore_root.path_join(restore_id)


func _restore_file(restore_id: String, res_path: String) -> String:
	return _restore_dir(restore_id).path_join("files").path_join(res_path.trim_prefix("res://"))


func _all_manifests() -> Array:
	var manifests: Array = []
	if DirAccess.dir_exists_absolute(_restore_root):
		for name: String in _list_dirs(_restore_root):
			if name == OUTCOMES_DIR:
				continue
			var manifest: Dictionary = _read_manifest(name)
			if not manifest.is_empty():
				manifests.append(manifest)
	return manifests


## Writes the manifest with the aside scheme: manifest.json.tmp, the old manifest renamed
## to a unique manifest.json.rah-old-* name, the temp installed, the old one removed. Each step
## retried for up to 2 s. Returns false when the manifest could not be written.
func _write_manifest(manifest: Dictionary) -> bool:
	var dir: String = _restore_dir(manifest["restore_id"])
	if not DirAccess.dir_exists_absolute(dir) and DirAccess.make_dir_recursive_absolute(dir) != OK:
		return false
	var path: String = dir.path_join("manifest.json")
	return _write_json(path, manifest)


func _write_json(path: String, value: Dictionary) -> bool:
	var temp: String = path + ".tmp"
	var identity: String = str(value.get("handoff_id", ""))
	if identity.is_empty():
		identity = str(value.get("restore_id", "record"))
	var aside: String = path + ASIDE_MARK + identity + "-" + str(value.get("log", []).size()) + "-" + _rng.generate_random_bytes(8).hex_encode()
	# A previous interrupted replacement may have left the only original in aside.
	if not FileAccess.file_exists(path):
		var fallback: String = temp
		for name: String in DirAccess.get_files_at(path.get_base_dir()):
			if name.begins_with(path.get_file() + ASIDE_MARK):
				fallback = path.get_base_dir().path_join(name)
				break
		if FileAccess.file_exists(fallback) and not _retry(func() -> bool: return not FileAccess.file_exists(path) and not DirAccess.dir_exists_absolute(path) and DirAccess.rename_absolute(fallback, path) == OK):
			return false
	var text: String = JSON.stringify(value, "  ")
	var prior: String = _file_hash(path)
	var record: Dictionary = {"temp": temp, "aside": aside, "validated_sha256": prior if not prior.is_empty() else null}
	return _replace_aside(path, text.to_utf8_buffer(), text.sha256_text(), record, "").is_empty()


## Reads a manifest; falls back to manifest.json.tmp and manifest.json.rah-old-* when
## manifest.json is missing (a crash between two renames).
func _read_manifest(restore_id: String) -> Dictionary:
	if not _valid_restore_id(restore_id):
		return {}
	var dir: String = _restore_dir(restore_id)
	var candidates: Array = [dir.path_join("manifest.json"), dir.path_join("manifest.json.tmp")]
	if DirAccess.dir_exists_absolute(dir):
		for name: String in DirAccess.get_files_at(dir):
			if name.begins_with("manifest.json" + ASIDE_MARK):
				candidates.append(dir.path_join(name))
	for path: String in candidates:
		if not FileAccess.file_exists(path):
			continue
		var json: JSON = JSON.new()
		if json.parse(FileAccess.get_file_as_string(path)) != OK or not (json.data is Dictionary):
			continue
		var manifest: Dictionary = json.data
		if not (int(manifest.get("format", 0)) in [2, MANIFEST_FORMAT]) or manifest.get("restore_id") != restore_id:
			continue
		if not (manifest.get("files") is Array) or not (manifest.get("settings") is Array) or not (manifest.get("log") is Array):
			continue
		return manifest
	return {}


func _state_of(manifest: Dictionary) -> String:
	if manifest.get("phase", "final") != "final" and manifest.get("instance_id", "") == _instance_id:
		return "finishing"
	if manifest.get("reverted", false):
		return "reverted"
	if manifest.get("partially_reverted", false):
		return "partially_reverted"
	return "complete" if manifest.get("complete", false) else "incomplete"


func _summary(manifest: Dictionary) -> Dictionary:
	var state: String = _state_of(manifest)
	return {
		"restore_id": manifest["restore_id"], "handoff_id": manifest.get("handoff_id", ""),
		"time": manifest.get("time", 0), "time_text": manifest.get("time_text", ""),
		"state": state, "kind": manifest.get("kind", "handoff"), "pre_revert_of": manifest.get("pre_revert_of"),
		"applied": manifest.get("applied", []), "status": manifest.get("status"),
		"warnings": manifest.get("warnings", []), "revert_warnings": manifest.get("revert_warnings", []), "refused": manifest.get("refused", []), "rollback": manifest.get("rollback"),
		"complete": manifest.get("complete", false), "reverted": state == "reverted",
	}


func _valid_restore_id(restore_id: String) -> bool:
	if restore_id.is_empty() or restore_id.length() > 64:
		return false
	for c: String in restore_id:
		var ok: bool = (c >= "a" and c <= "z") or (c >= "A" and c <= "Z") or (c >= "0" and c <= "9") or c == "-" or c == "_"
		if not ok:
			return false
	return true


## Records the outcome of an apply that wrote nothing (refused, or failed before the
## restore point existed) so `list` can answer for its handoff_id.
func _record_outcome(handoff_id: String, state: String, response: Dictionary) -> bool:
	var now: int = int(Time.get_unix_time_from_system())
	var record: Dictionary = {
		"handoff_id": handoff_id, "state": state, "status": response.get("status"), "time": now,
		"time_text": Time.get_datetime_string_from_unix_time(now) + "Z",
		"refused": response.get("refused", []), "warnings": response.get("warnings", []),
	}
	_outcomes[handoff_id] = record
	if test_fail_outcome:
		test_fail_outcome = false
		return false
	var dir: String = _restore_root.path_join(OUTCOMES_DIR)
	if DirAccess.make_dir_recursive_absolute(dir) != OK:
		return false
	return _write_json(dir.path_join(handoff_id + ".json"), record)


func _outcome_response(handoff_id: String, state: String, response: Dictionary) -> Dictionary:
	if not _record_outcome(handoff_id, state, response):
		response["status"] = "failed"
		response["refused"].append({"path": null, "reason": "write_failed", "detail": "could not persist the handoff outcome; list retains it until this editor exits"})
		_outcomes[handoff_id]["status"] = "failed"
		_outcomes[handoff_id]["state"] = "failed"
	return {"response": response}


func _clear_outcome(handoff_id: String) -> void:
	_outcomes.erase(handoff_id)
	if handoff_id.is_empty() or _id_pattern.search(handoff_id) == null:
		return
	var path: String = _restore_root.path_join(OUTCOMES_DIR).path_join(handoff_id + ".json")
	if FileAccess.file_exists(path):
		DirAccess.remove_absolute(path)


# --- Test hooks (armed only with RAH_BRIDGE_TEST=1) ------------------------------------

## The write-fault hooks arm the next apply or revert that reaches its write phase.
func _arm_write_hooks() -> void:
	_replace_count = 0
	_done_count = 0
	_active_fail_write = test_fail_write
	test_fail_write = {}
	_active_crash_after = test_crash_after
	test_crash_after = -1
	_active_corrupt_nth = test_corrupt_nth
	test_corrupt_nth = 0


func _count_done() -> void:
	_done_count += 1
	_crash_if_armed()


## Kills this editor process right after the armed number of done actions.
func _crash_if_armed() -> void:
	if _active_crash_after >= 0 and _done_count >= _active_crash_after:
		_active_crash_after = -1
		OS.kill(OS.get_process_id())


## Runs the armed edit after the write phase and before the scan and reloads.
func _run_test_after_write() -> void:
	if test_after_write.is_empty():
		return
	var hook: Dictionary = test_after_write
	test_after_write = {}
	var path: String = str(hook.get("path", ""))
	var text: String = str(hook.get("text", ""))
	match str(hook.get("kind", "")):
		"file":
			if _valid_res_path(path):
				var file: FileAccess = FileAccess.open(path, FileAccess.WRITE)
				if file != null:
					file.store_string(text)
					file.close()
		"scene":
			_state.make_test_scene_edit(path)
		"script":
			var mapping: Dictionary = _state.open_tabs()
			for tab: Dictionary in mapping.get("tabs", []):
				if tab["path"] == path:
					var base: ScriptEditorBase = tab["editor"]
					var text_edit: TextEdit = base.get_base_editor() as TextEdit
					if text_edit != null:
						text_edit.text = text
					return


## Deletes a restore copy (test hook). Returns whether a file was deleted.
func delete_restore_copy(restore_id: String, path: String) -> bool:
	if not _valid_restore_id(restore_id) or not _valid_res_path(path):
		return false
	var copy: String = _restore_file(restore_id, path)
	if not FileAccess.file_exists(copy):
		return false
	return DirAccess.remove_absolute(copy) == OK


## The whole-file settings comparison (test hook).
func external_differences() -> Array:
	return _external_differences()


# --- Helpers ------------------------------------------------------------------------------

func _result(status: String, applied: Array, refused: Array, restore_id: Variant, warnings: Array) -> Dictionary:
	return {"status": status, "applied": applied, "refused": refused, "restore_id": restore_id, "warnings": warnings}


func _valid_res_path(path: Variant) -> bool:
	if not (path is String):
		return false
	var text: String = path
	if not text.begins_with("res://"):
		return false
	var rel: String = text.substr(6)
	if rel.is_empty() or rel.begins_with("/") or rel.ends_with("/") or "\\" in rel or ":" in rel or "//" in rel:
		return false
	for segment: String in rel.split("/"):
		if segment == "." or segment == ".." or segment.is_empty() or segment.strip_edges() != segment:
			return false
		if segment.ends_with(".") or _short_name_pattern.search(segment) != null:
			return false
	return true


## The asset a path belongs to for reimport purposes: `x.png.import` -> `x.png`.
func _asset_of(path: String) -> String:
	return path.trim_suffix(".import") if path.ends_with(".import") else path


## sha256 of a project file, or "" when it does not exist.
func _file_hash(path: String) -> String:
	var absolute: String = ProjectSettings.globalize_path(path)
	if not FileAccess.file_exists(absolute):
		return ""
	return FileAccess.get_sha256(absolute)


func _file_size(path: String) -> int:
	if not FileAccess.file_exists(path):
		return 0
	var file: FileAccess = FileAccess.open(path, FileAccess.READ)
	if file == null:
		return 0
	var length: int = file.get_length()
	file.close()
	return length


## Bytes held by every file under `folder` (staging accounting).
func _tree_size(folder: String) -> int:
	var total: int = 0
	var pending: Array = [folder]
	while not pending.is_empty():
		var current: String = pending.pop_back()
		if not DirAccess.dir_exists_absolute(current):
			continue
		for name: String in DirAccess.get_directories_at(current):
			pending.append(current.path_join(name))
		for name: String in DirAccess.get_files_at(current):
			total += _file_size(current.path_join(name))
	return total


func _list_dirs(folder: String) -> PackedStringArray:
	var names: PackedStringArray = PackedStringArray()
	var dir: DirAccess = DirAccess.open(folder)
	if dir == null:
		return names
	dir.include_hidden = true
	dir.list_dir_begin()
	var name: String = dir.get_next()
	while not name.is_empty():
		if name != "." and name != ".." and dir.current_is_dir():
			names.append(name)
		name = dir.get_next()
	dir.list_dir_end()
	return names


## Deletes a folder tree under the editor data folder (staging and restore points only).
func _remove_tree(folder: String) -> void:
	if not DirAccess.dir_exists_absolute(folder):
		return
	var dir: DirAccess = DirAccess.open(folder)
	if dir == null:
		return
	dir.include_hidden = true
	dir.list_dir_begin()
	var name: String = dir.get_next()
	while not name.is_empty():
		if name != "." and name != "..":
			var child: String = folder.path_join(name)
			if dir.current_is_dir() and not dir.is_link(child):
				_remove_tree(child)
			else:
				DirAccess.remove_absolute(child)
		name = dir.get_next()
	dir.list_dir_end()
	DirAccess.remove_absolute(folder)
