@tool
# RAH bridge: lets a Redot Application Harness sandbox hand its work off into this project
# through the running editor. Listens on 127.0.0.1 only, with a per-session token, and
# writes the connection details to <editor data dir>/rah/bridge-<project id>.json.
extends EditorPlugin

const BRIDGE_VERSION: String = "0.4.0"
const HttpServer := preload("http_server.gd")
const EditorState := preload("editor_state.gd")
const Handoff := preload("handoff.gd")
## Requests answered while a handoff job is still finishing (they write nothing).
const READ_ONLY_TARGETS: PackedStringArray = ["/v1/hello", "/v1/handoff/list", "/v1/live/status"]
const MAX_TEST_DELAY_MSEC: int = 180000
const HELLO_BODY_MAX: int = 4096
## Live mode (M6C-D44): a call carries one small edit; the status request carries a call id.
const LIVE_CALL_BODY_MAX: int = 256 * 1024
const LIVE_STATUS_BODY_MAX: int = 4096
const LIVE_OUTCOME_RING: int = 64
const SECOND_EDITOR_WARNING: String = "another editor already runs the RAH bridge for this project; handoff can't see unsaved edits in this editor"

var _server: HttpServer = null
var _state: EditorState = null
var _handoff: Handoff = null
var _crypto: Crypto = Crypto.new()
var _nonce_pattern: RegEx = RegEx.create_from_string("^[0-9a-fA-F]{64}$")
var _token: String = ""
var _project_id: String = ""
var _bridge_file: String = ""
var _test_hooks: bool = false
var _version_override: Dictionary = {}
var _pending_client: int = 0
var _pending_job: Handoff.Job = null
var _queued: Array[Dictionary] = []
var _held_resources: Dictionary = {}
var _instance_id: String = ""
var _lock_dir: String = ""
var _drop_endpoint: String = ""
var _pending_endpoint: String = ""
var _test_reenable: bool = false
var _test_live_busy: bool = false
var _live_outcomes: Dictionary = {}
var _live_order: Array[String] = []
var _live_seq: int = 0
## Every call id whose outcome left the ring, kept for this bridge instance's whole life (an id is at most 64 characters):
## a retry of one of them is refused, never run a second time, however many calls came after it.
var _live_evicted_ids: Dictionary = {}
var _test_native_node: Node = null
var _live_id_pattern: RegEx = RegEx.create_from_string("^[A-Za-z0-9_-]{1,64}$")


func _enter_tree() -> void:
	# Inside a RAH sandbox the editor is the agent's workspace, not the person's project.
	if not OS.get_environment("RAH_STATE_DIR").is_empty():
		return
	_test_hooks = OS.get_environment("RAH_BRIDGE_TEST") == "1"
	_instance_id = _crypto.generate_random_bytes(16).hex_encode()
	_project_id = _compute_project_id()
	var data_dir: String = EditorInterface.get_editor_paths().get_data_dir().path_join("rah")
	var bridge_file: String = data_dir.path_join("bridge-%s.json" % _project_id)
	# Acquire ownership before discovery, recovery, or opening a listener.
	if not _take_lock(data_dir):
		push_warning(SECOND_EDITOR_WARNING)
		return
	_bridge_file = bridge_file
	_state = EditorState.new()
	_handoff = Handoff.new(_state, data_dir, _project_id, _instance_id)
	_server = HttpServer.new()
	_server.authorizer = _authorize
	var error: Error = _server.start()
	if error != OK:
		push_error("RAH bridge: could not listen on 127.0.0.1 (%s)" % error_string(error))
		_server = null
		_release_lock()
		return
	_token = _crypto.generate_random_bytes(32).hex_encode()
	if not _write_bridge_file(data_dir):
		push_error("RAH bridge: could not write the bridge file in the editor data folder")
		_shutdown()
		return
	set_process(true)
	print("RAH bridge: listening on 127.0.0.1:%d for project %s" % [_server.port, _project_id])
	var housekeeping: Dictionary = _handoff.on_enable()
	var pending: Array = housekeeping["pending_restore_points"]
	if not pending.is_empty():
		print("RAH bridge: %d restore point(s) are incomplete or partially reverted and can be reverted: %s" % [pending.size(), ", ".join(PackedStringArray(pending))])
	var interrupted: Array = housekeeping["interrupted"]
	if not interrupted.is_empty():
		print("RAH bridge: %d handoff(s) were interrupted by an editor exit: %s" % [interrupted.size(), ", ".join(PackedStringArray(interrupted))])
	var resolved: Array = housekeeping["leftovers_resolved"]
	if not resolved.is_empty():
		print("RAH bridge: resolved leftover files from an interrupted handoff: %s" % ", ".join(PackedStringArray(resolved)))
	if not housekeeping["recovery_errors"].is_empty():
		push_error("RAH bridge: could not persist interrupted restore points: " + ", ".join(PackedStringArray(housekeeping["recovery_errors"])))
	var unresolved: Array = housekeeping["leftovers_unresolved"]
	unresolved.append_array(housekeeping["leftovers_unrecorded"])
	if not unresolved.is_empty():
		push_warning("RAH bridge: leftover temporary or aside files in the project were left alone (check them, then delete them by hand): %s" % ", ".join(PackedStringArray(unresolved)))


func _take_lock(data_dir: String) -> bool:
	if DirAccess.make_dir_recursive_absolute(data_dir) != OK:
		return false
	var folder: String = data_dir.path_join("bridge-%s.lock" % _project_id)
	for attempt: int in 2:
		if DirAccess.make_dir_absolute(folder) == OK:
			_lock_dir = folder
			var text: String = JSON.stringify({"pid": OS.get_process_id(), "instance_id": _instance_id})
			var file: FileAccess = FileAccess.open(folder.path_join("owner.json"), FileAccess.WRITE_READ)
			if file == null:
				DirAccess.remove_absolute(folder)
				_lock_dir = ""
				return false
			file.store_string(text)
			file.close()
			if FileAccess.get_sha256(folder.path_join("owner.json")) != text.sha256_text():
				DirAccess.remove_absolute(folder.path_join("owner.json"))
				DirAccess.remove_absolute(folder)
				_lock_dir = ""
				return false
			return true
		if attempt != 0:
			return false
		var owner: Dictionary = _lock_owner(folder)
		if not _handoff_integer(owner.get("pid")) or int(owner["pid"]) <= 0 or _pid_alive(int(owner["pid"])):
			return false
		# Only one contender may reap a dead owner's folder. Missing/unreadable owners
		# stay locked, including the brief interval between mkdir and owner publication.
		var reap: String = folder.path_join("reaping")
		if DirAccess.make_dir_absolute(reap) != OK:
			return false
		if _lock_owner(folder) != owner:
			DirAccess.remove_absolute(reap)
			return false
		if DirAccess.remove_absolute(folder.path_join("owner.json")) != OK:
			DirAccess.remove_absolute(reap)
			return false
		DirAccess.remove_absolute(reap)
		if DirAccess.remove_absolute(folder) != OK:
			return false
	return false


func _lock_owner(folder: String) -> Dictionary:
	var path: String = folder.path_join("owner.json")
	if not FileAccess.file_exists(path):
		return {}
	var json: JSON = JSON.new()
	return json.data if json.parse(FileAccess.get_file_as_string(path)) == OK and json.data is Dictionary else {}


func _release_lock() -> void:
	if not _lock_dir.is_empty() and _lock_owner(_lock_dir).get("instance_id") == _instance_id:
		DirAccess.remove_absolute(_lock_dir.path_join("owner.json"))
		DirAccess.remove_absolute(_lock_dir)
	_lock_dir = ""


## Stock 26.3 only checks child PIDs in is_process_running on Windows. Query the OS
## for this unrelated editor instead; an unavailable query conservatively keeps us off.
func _pid_alive(pid: int) -> bool:
	if OS.get_name() == "Windows":
		var output: Array = []
		if OS.execute("tasklist", ["/FI", "PID eq %d" % pid, "/FO", "CSV", "/NH"], output) != 0:
			return true
		return (",\"%d\"," % pid) in "".join(output)
	var output: Array = []
	return OS.execute("kill", ["-0", str(pid)], output, false) == 0


func _handoff_integer(value: Variant) -> bool:
	return (value is int or value is float) and is_finite(float(value)) and float(value) == floor(float(value))


func _exit_tree() -> void:
	_shutdown()


func _notification(what: int) -> void:
	# Normally _exit_tree already stopped everything; this covers deletion without it.
	if what == NOTIFICATION_PREDELETE and _server != null:
		_shutdown()


func _shutdown() -> void:
	if _server != null:
		_server.stop()
		_server = null
	_pending_job = null
	_queued.clear()
	_held_resources.clear()
	_clear_native_busy()
	if not _bridge_file.is_empty() and FileAccess.file_exists(_bridge_file):
		var discovery: JSON = JSON.new()
		if discovery.parse(FileAccess.get_file_as_string(_bridge_file)) == OK and discovery.data is Dictionary and discovery.data.get("token") == _token and int(discovery.data.get("pid", 0)) == OS.get_process_id():
			_handoff._retry(func() -> bool: return not FileAccess.file_exists(_bridge_file) or DirAccess.remove_absolute(_bridge_file) == OK)
	_token = ""
	_release_lock()


func _process(_delta: float) -> void:
	if _server == null:
		return
	if _handoff.recovery_pending() and not EditorInterface.get_resource_filesystem().is_scanning():
		if not _handoff.finish_recovery():
			push_error("RAH bridge: could not finish interrupted sidecar recovery; the bridge is staying off")
			_shutdown()
			return
	_server.poll()
	if _pending_job != null:
		if _test_reenable and _pending_endpoint == "apply":
			_test_reenable = false
			_reenable_for_test.call_deferred()
			return
		if _pending_job.poll():
			_respond_handoff(_pending_client, _pending_endpoint, _pending_job.result)
			_pending_job = null
		else:
			# Read-only requests are answered while the job finishes; the rest wait.
			var request: Dictionary = _server.take_request()
			while not request.is_empty():
				# A live call never waits behind a handoff: it is refused at once, so a retry is the agent's call.
				if _target_of(request) in READ_ONLY_TARGETS or _target_of(request) == "/v1/live/call":
					_handle(request)
				else:
					_queued.append(request)
				request = _server.take_request()
			return
	while not _queued.is_empty() and _pending_job == null:
		_handle(_queued.pop_front())
	if _pending_job != null:
		return
	var request: Dictionary = _server.take_request()
	while not request.is_empty():
		_handle(request)
		if _pending_job != null:
			return
		request = _server.take_request()


func _respond_handoff(client: int, endpoint: String, response: Dictionary) -> void:
	if _drop_endpoint == endpoint and not endpoint.is_empty():
		_drop_endpoint = ""
		_server.drop_response(client)
	else:
		_server.respond(client, 200, response)


func _reenable_for_test() -> void:
	# Deferred enable survives deletion of this plugin instance on disable.
	EditorInterface.set_plugin_enabled.call_deferred("rah_bridge", false)
	EditorInterface.set_plugin_enabled.call_deferred("rah_bridge", true)


# --- Identity -----------------------------------------------------------------------------

## sha256 of the project folder (forward slashes, no trailing slash, lower-case on
## Windows), first 16 hex characters. The launcher computes the same from its side.
func _compute_project_id() -> String:
	var root: String = ProjectSettings.globalize_path("res://").replace("\\", "/").rstrip("/")
	if OS.get_name() == "Windows":
		root = root.to_lower()
	return root.sha256_text().substr(0, 16)


func _version_info() -> Dictionary:
	if not _version_override.is_empty():
		return _version_override.duplicate()
	var info: Dictionary = Engine.get_version_info()
	var result: Dictionary = {}
	for key: String in ["major", "minor", "patch", "hex", "status", "build", "hash", "timestamp", "string"]:
		if info.has(key):
			result[key] = info[key]
	return result


func _redot_version() -> String:
	var info: Dictionary = _version_info()
	if info.has("string"):
		return str(info["string"])
	return "%s.%s.%s.%s" % [info.get("major", 0), info.get("minor", 0), info.get("patch", 0), info.get("status", "")]


func _write_bridge_file(data_dir: String) -> bool:
	if DirAccess.make_dir_recursive_absolute(data_dir) != OK:
		return false
	var record: Dictionary = {
		"port": _server.port, "token": _token, "project_id": _project_id,
		"redot_version": _redot_version(), "bridge_version": BRIDGE_VERSION,
		"rah_build": _state.is_rah_build(), "pid": OS.get_process_id(), "instance_id": _instance_id,
	}
	var file: FileAccess = FileAccess.open(_bridge_file, FileAccess.WRITE)
	if file == null:
		return false
	file.store_string(JSON.stringify(record))
	file.close()
	return FileAccess.get_sha256(_bridge_file) == JSON.stringify(record).sha256_text()


# --- Requests -----------------------------------------------------------------------------

## True while an apply or revert is finishing or requests wait behind it: a handoff the
## sandbox cannot see in `list` yet may still be applied.
func _busy() -> bool:
	return _pending_job != null or not _queued.is_empty() or _handoff.recovery_pending()


func _target_of(request: Dictionary) -> String:
	var target: String = request["target"]
	var query: int = target.find("?")
	return target.substr(0, query) if query >= 0 else target


## Runs when a request's headers are complete, before its body is read. Returns 0 to
## continue or the HTTP status to refuse with.
func _authorize(_method: String, raw_target: String, headers: Dictionary) -> int:
	if headers.has("origin"):
		return 403
	if _server == null or str(headers.get("host", "")).to_lower() != "127.0.0.1:%d" % _server.port:
		return 403
	var query: int = raw_target.find("?")
	var target: String = raw_target.substr(0, query) if query >= 0 else raw_target
	if target == "/v1/hello":
		# Proof before token: hello needs no Authorization, and accepts at most 4 KiB.
		var length_text: String = str(headers.get("content-length", "0"))
		if length_text.is_valid_int() and length_text.to_int() > HELLO_BODY_MAX:
			return 413
		return 0
	var auth: String = str(headers.get("authorization", ""))
	if not auth.begins_with("Bearer "):
		return 401
	var given: PackedByteArray = auth.substr(7).strip_edges().to_utf8_buffer()
	var expected: PackedByteArray = _token.to_utf8_buffer()
	if _token.is_empty() or given.size() != expected.size() or not _crypto.constant_time_compare(given, expected):
		return 401
	if target.begins_with("/v1/live/"):
		# Stock Redot (and a RAH editor without live mode) has no such endpoint at all.
		if _state == null or not _state.can_live():
			return 404
		var live_limit: int = LIVE_CALL_BODY_MAX if target == "/v1/live/call" else LIVE_STATUS_BODY_MAX
		var live_length: String = str(headers.get("content-length", "0"))
		if live_length.is_valid_int() and live_length.to_int() > live_limit:
			return 413
	return 0


func _handle(request: Dictionary) -> void:
	var client: int = request["client"]
	if request["method"] != "POST":
		_server.respond(client, 405, {"error": "POST only"})
		return
	var target: String = _target_of(request)
	var body: Variant = _parse_body(request["body"])
	if not (body is Dictionary):
		_server.respond(client, 400, {"error": "the body must be a JSON object"})
		return
	var response: Dictionary = _dispatch(target, body)
	if response.has("_code"):
		var status: int = response["_code"]
		response.erase("_code")
		if target == "/v1/live/call" and _drop_endpoint == "call":
			# Test hook: the call ran, but its answer never leaves (a lost response).
			_drop_endpoint = ""
			_server.drop_response(client)
			return
		_server.respond(client, status, response)
	elif response.has("job"):
		_pending_client = client
		_pending_job = response["job"]
		_pending_endpoint = target.get_file()
	elif response.has("error"):
		_server.respond(client, 400, response)
	else:
		_respond_handoff(client, target.get_file() if target in ["/v1/handoff/apply", "/v1/handoff/revert"] else "", response)


func _parse_body(bytes: PackedByteArray) -> Variant:
	if bytes.is_empty():
		return {}
	var json: JSON = JSON.new()
	if json.parse(bytes.get_string_from_utf8()) != OK:
		return null
	return json.data


func _dispatch(target: String, body: Dictionary) -> Dictionary:
	if target.begins_with("/v1/live/"):
		return _dispatch_live(target, body)
	if _handoff.recovery_pending() and target not in READ_ONLY_TARGETS:
		return {"_code": 503, "error": "interrupted sidecar recovery is waiting for the editor scan"}
	match target:
		"/v1/hello":
			return _hello(body)
		"/v1/handoff/check":
			return _handoff.check(body)
		"/v1/handoff/stage":
			return _handoff.stage(body)
		"/v1/handoff/abort":
			return _handoff.abort(body)
		"/v1/handoff/apply":
			return _unwrap(_handoff.apply(body, _version_info()))
		"/v1/handoff/revert":
			return _unwrap(_handoff.revert(body))
		"/v1/handoff/list":
			var listing: Dictionary = _handoff.list_restore_points()
			listing["busy"] = _busy()
			return listing
	if target.begins_with("/v1/test/") and _test_hooks:
		return _test_hook(target.trim_prefix("/v1/test/"), body)
	return {"_code": 404, "error": "unknown endpoint"}


## Identity plus, when the body carries a 64-hex-character nonce, a proof that this
## listener holds the token: hex(HMAC-SHA256(key = token UTF-8, message = nonce UTF-8)).
func _hello(body: Dictionary) -> Dictionary:
	var response: Dictionary = {
		"redot_version": _redot_version(), "version_info": _version_info(),
		"bridge_version": BRIDGE_VERSION, "rah_build": _state.is_rah_build(),
		"project_id": _project_id, "instance_id": _instance_id, "test_hooks": _test_hooks,
		"ready": not EditorInterface.get_resource_filesystem().is_scanning() and not _handoff.recovery_pending(),
		"busy": _busy(),
	}
	# Additive: only a RAH editor that runs live calls says so. The sandbox compares the build before it sends one.
	if _state.can_live():
		response["live"] = _state.live_info()
		response["live"]["bridge_instance_id"] = _instance_id
	if body.has("nonce"):
		var nonce: Variant = body["nonce"]
		if not (nonce is String) or _nonce_pattern.search(nonce) == null:
			return {"_code": 400, "error": "nonce must be 64 hex characters"}
		var digest: PackedByteArray = _crypto.hmac_digest(HashingContext.HASH_SHA256, _token.to_utf8_buffer(), str(nonce).to_utf8_buffer())
		response["proof"] = digest.hex_encode()
	return response


func _unwrap(outcome: Dictionary) -> Dictionary:
	if outcome.has("job"):
		return outcome
	return outcome["response"]


# --- Live mode (RAH editors only) --------------------------------------------------------

## Live replies always travel as HTTP 200 with a JSON envelope, so a lost or refused request is never
## mistaken for a failed edit: {ok, result, live} or {ok: false, error, details, protocol_error?}.
func _live_reply(envelope: Dictionary) -> Dictionary:
	envelope["_code"] = 200
	return envelope


func _live_error(code: String, reason: String, message: String, extra: Dictionary = {}) -> Dictionary:
	var details: Dictionary = extra.duplicate()
	details["code"] = code
	details["reason"] = reason
	return _live_reply({"ok": false, "error": message, "details": details})


func _dispatch_live(target: String, body: Dictionary) -> Dictionary:
	if _state == null or not _state.can_live():
		return {"_code": 404, "error": "unknown endpoint"}
	if target != "/v1/live/status" and target != "/v1/live/call":
		return {"_code": 404, "error": "unknown endpoint"}
	# The whole contract first, before a replay is looked up and before anything is dispatched.
	var problem: Dictionary = _live_version_problem(body)
	if not problem.is_empty():
		return problem
	if target == "/v1/live/status":
		return _live_status(body)
	return _live_call(body)


## True for a JSON number that is a whole number: 26 and 26.0 are, 26.5 and NaN are not.
func _whole_number(value: Variant) -> bool:
	return (value is int or value is float) and is_finite(float(value)) and float(value) == floorf(float(value))


## An error reply when the request does not state this editor's exact contract: the same Redot release (major, minor and
## patch whole numbers, the status, the commit when both know it), live API 1 and this RAH build. {} when it does.
func _live_version_problem(body: Dictionary) -> Dictionary:
	var remote: Variant = body.get("version_info")
	var reason: String = "redot_version"
	var matches: bool = remote is Dictionary
	if matches:
		var local: Dictionary = _version_info()
		for key: String in ["major", "minor", "patch"]:
			if not _whole_number(remote.get(key)) or float(remote[key]) != float(local.get(key, -1)):
				matches = false
		if not (remote.get("status") is String) or str(remote["status"]) != str(local.get("status", "")):
			matches = false
		var local_hash: String = str(local.get("hash", ""))
		var remote_hash: Variant = remote.get("hash", "")
		if not (remote_hash is String):
			matches = false
		elif local_hash != "unknown" and remote_hash != "unknown" and not local_hash.is_empty() and not str(remote_hash).is_empty() and local_hash != str(remote_hash):
			matches = false
	if matches:
		var info: Dictionary = _state.live_info()
		if not _whole_number(body.get("live_api")) or int(body["live_api"]) != int(info.get("api", 0)):
			matches = false
			reason = "live_api"
		elif not (body.get("rah_version") is String) or not (body.get("patch_series") is String) \
				or body["rah_version"] != info.get("rah_version") or body["patch_series"] != info.get("patch_series"):
			matches = false
			reason = "rah_version"
	if matches:
		return {}
	return _live_error("version_mismatch", reason, "the sandbox and this editor differ in Redot release, live API or RAH build")


## The call's identity: its tool and arguments with sorted keys and every number exactly: an integer in full and a float as the
## shortest text that reads back as the same double, so 1.0000001 and 1.0000002, or 9007199254740991 and 9007199254740990, are two
## calls. (JSON.stringify rounds a float of 15 or more integer digits even at full precision, so it is not used for numbers.)
func _live_fingerprint(tool: String, arguments: Dictionary) -> String:
	return _live_canonical({"tool": tool, "arguments": arguments}).sha256_text()


func _live_canonical(value: Variant) -> String:
	match typeof(value):
		TYPE_DICTIONARY:
			var keys: Array = value.keys()
			keys.sort()
			var parts: PackedStringArray = PackedStringArray()
			for key: Variant in keys:
				parts.append(JSON.stringify(str(key)) + ":" + _live_canonical(value[key]))
			return "{" + ",".join(parts) + "}"
		TYPE_ARRAY:
			var items: PackedStringArray = PackedStringArray()
			for item: Variant in value:
				items.append(_live_canonical(item))
			return "[" + ",".join(items) + "]"
		TYPE_FLOAT:
			return var_to_str(value)
		TYPE_INT:
			return str(value)
	return JSON.stringify(value)


## The fields a sandbox may see. The editor's own log lines are the person's, never the agent's.
func _live_envelope(reply: Dictionary) -> Dictionary:
	var envelope: Dictionary = {"ok": bool(reply.get("ok", false))}
	for key: String in ["result", "error", "details", "protocol_error", "live"]:
		if reply.has(key):
			envelope[key] = reply[key]
	return envelope


## Every call that reached the editor ends here, whatever it answered: a success, a refusal or a failure that may have
## changed the scene (a merge, a rollback that did not complete). The ring keeps the last LIVE_OUTCOME_RING; an id that
## leaves it is remembered as evicted for as long as this bridge runs, so a retry is refused instead of run again.
func _remember_live(call_id: String, fingerprint: String, envelope: Dictionary) -> void:
	_live_seq += 1
	_live_outcomes[call_id] = {"fingerprint": fingerprint, "seq": _live_seq, "reply": envelope.duplicate(true)}
	_live_order.erase(call_id)
	_live_order.append(call_id)
	while _live_order.size() > LIVE_OUTCOME_RING:
		var gone: String = _live_order.pop_front()
		_live_outcomes.erase(gone)
		_live_evicted_ids[gone] = true


## What the status request says about the ring: this bridge instance, how many outcomes it keeps and which.
func _live_ring() -> Dictionary:
	var oldest: int = 0
	if not _live_order.is_empty():
		oldest = int(_live_outcomes[_live_order[0]]["seq"])
	return {"capacity": LIVE_OUTCOME_RING, "count": _live_order.size(), "oldest_seq": oldest, "latest_seq": _live_seq}


## The recorded outcome of one call: found true with the exact answer, or found false with ambiguous true (this bridge has
## no record: the call never arrived, its record was evicted, or the editor restarted), which never says it did not run.
func _live_outcome(call_id: String) -> Dictionary:
	if _live_outcomes.has(call_id):
		var recorded: Dictionary = _live_outcomes[call_id]
		var reply: Dictionary = recorded["reply"].duplicate(true)
		var details: Dictionary = reply.get("details", {}) if reply.get("details") is Dictionary else {}
		return {
			"found": true, "bridge_instance_id": _instance_id, "seq": recorded["seq"], "fingerprint": recorded["fingerprint"],
			"ok": bool(reply.get("ok", false)), "error": reply.get("error"), "code": details.get("code"), "reason": details.get("reason"),
			"rolled_back": details.get("rolled_back"), "reply": reply,
		}
	return {
		"found": false, "ambiguous": true, "status": "unknown", "evicted": _live_evicted_ids.has(call_id),
		"message": "this editor has no record of the call: it may never have arrived, its record may have been evicted or the editor may have restarted; read the scene and its history before trying again, with a new call_id",
	}


func _live_status(body: Dictionary) -> Dictionary:
	var info: Dictionary = _state.live_status_info()
	info["bridge_instance_id"] = _instance_id
	info["ring"] = _live_ring()
	var outcome: Variant = null
	if body.has("call_id"):
		var call_id: Variant = body["call_id"]
		if not (call_id is String) or _live_id_pattern.search(call_id) == null:
			return _live_error("bad_argument", "call_id", "call_id must be 1-64 characters of letters, digits, '-' and '_'")
		outcome = _live_outcome(call_id)
	info["outcome"] = outcome
	return _live_reply({"ok": true, "result": info})


func _live_call(body: Dictionary) -> Dictionary:
	var call_id: Variant = body.get("call_id")
	if not (call_id is String) or _live_id_pattern.search(call_id) == null:
		return _live_error("bad_argument", "call_id", "call_id must be 1-64 characters of letters, digits, '-' and '_'")
	var tool: Variant = body.get("tool")
	var arguments: Variant = body.get("arguments", {})
	if not (tool is String) or str(tool).is_empty() or not (arguments is Dictionary):
		return _live_error("bad_argument", "schema", "a live call needs a tool name and an arguments object", {"call_id": call_id})
	var fingerprint: String = _live_fingerprint(tool, arguments)
	if _live_outcomes.has(call_id):
		var recorded: Dictionary = _live_outcomes[call_id]
		if recorded["fingerprint"] != fingerprint:
			return _live_error("conflict", "call_id_reused", "this call_id ran a different call; use a new call_id", {"call_id": call_id})
		var replay: Dictionary = recorded["reply"].duplicate(true)
		replay["replayed"] = true
		return _live_reply(replay)
	if _live_evicted_ids.has(call_id):
		return _live_error("conflict", "call_id_evicted", "this call_id reached the editor earlier and its record is gone; the call may have run, so read the scene and its history and use a new call_id", {"call_id": call_id})
	# Handoff and recovery write the project through this editor; nothing edits the open scene meanwhile.
	if _pending_job != null or _handoff.recovery_pending():
		return _live_error("busy", "handoff_finishing", "a handoff is finishing in this editor; try again when it is done", {"call_id": call_id})
	if _test_live_busy:
		return _live_error("busy", "test", "the live busy test hook is on", {"call_id": call_id})
	if tool == "host_info":
		# The bridge's own question to the registry; the sandbox has host_info of its own.
		return _live_error("unsupported", "not_live", "host_info is not a live tool", {"call_id": call_id})
	var envelope: Dictionary = _live_envelope(_state.live_call(tool, arguments))
	if not envelope["ok"] and envelope.has("details") and envelope["details"] is Dictionary:
		envelope["details"]["call_id"] = call_id
	_remember_live(call_id, fingerprint, envelope)
	return _live_reply(envelope)


# --- Test hooks (only with RAH_BRIDGE_TEST=1 in the editor's environment) ----------------

func _test_hook(name: String, body: Dictionary) -> Dictionary:
	match name:
		"write_before_replace":
			if not _handoff._valid_res_path(body.get("path")) or not (body.get("text") is String):
				return {"error": "path must be a res:// path and text must be a string"}
			_handoff.test_before_replace = {"path": body["path"], "text": body["text"]}
			return {"armed": true}
		"corrupt_next_write":
			if not _handoff_integer(body.get("nth")) or int(body["nth"]) < 1:
				return {"error": "nth must be a positive integer"}
			_handoff.test_corrupt_nth = int(body["nth"])
			return {"armed": true}
		"drop_response":
			if body.get("endpoint") not in ["apply", "revert", "call"]:
				return {"error": "endpoint must be apply, revert or call"}
			_drop_endpoint = body["endpoint"]
			return {"armed": true}
		"reenable_plugin":
			_test_reenable = true
			return {"armed": true}
		"fail_outcome_store":
			_handoff.test_fail_outcome = true
			return {"armed": true}
		"force_aside":
			_handoff.test_force_aside = bool(body.get("enabled", false))
			return {"enabled": _handoff.test_force_aside}
		"open_scene":
			var path: String = str(body.get("path", ""))
			if not ResourceLoader.exists(path, "PackedScene"):
				return {"error": "no scene at " + path}
			EditorInterface.open_scene_from_path(path)
			return {"path": path, "open": _state.is_scene_open(path), "properties": _state.describe_scene(path)}
		"close_scene":
			var path: String = str(body.get("path", ""))
			if not _state.is_scene_open(path):
				return {"path": path, "closed": false}
			EditorInterface.open_scene_from_path(path)
			var closed: bool = EditorInterface.close_scene() == OK
			return {"path": path, "closed": closed, "open": _state.is_scene_open(path)}
		"mark_unsaved":
			var path: String = str(body.get("path", ""))
			if not _state.is_scene_open(path):
				return {"error": "scene is not open: " + path}
			if not _state.make_test_scene_edit(path):
				return {"error": "could not make the scene current"}
			var unsaved: Variant = _state.is_scene_unsaved(path) if _state.can_check_scene_unsaved() else null
			return {"path": path, "unsaved": unsaved}
		"get_setting":
			var key: String = str(body.get("key", ""))
			var exists: bool = ProjectSettings.has_setting(key)
			var value: Variant = ProjectSettings.get_setting(key) if exists else null
			var text: Variant = _handoff._var_text(value) if exists else null
			var json_value: Variant = value if exists and not _handoff._holds_object(value) else text
			var root: EditorFileSystemDirectory = EditorInterface.get_resource_filesystem().get_filesystem()
			if root == null:
				return {"error": "editor file index unavailable"}
			return {"key": key, "exists": exists, "value": json_value, "text": text,
					"root_project_indexed": root.find_file_index("project.godot") >= 0}
		"version_override":
			var info: Variant = body.get("version_info")
			_version_override = info.duplicate() if info is Dictionary else {}
			return {"version_info": _version_info()}
		"open_script":
			var path: String = str(body.get("path", ""))
			if not ResourceLoader.exists(path, "Script"):
				return {"error": "no script at " + path}
			var script: Script = ResourceLoader.load(path, "Script") as Script
			if script == null:
				return {"error": "could not load " + path}
			EditorInterface.edit_script(script)
			return _script_status(path)
		"set_script_text":
			var path: String = str(body.get("path", ""))
			for tab: Dictionary in _state.open_tabs()["tabs"]:
				if tab["path"] != path:
					continue
				var base: ScriptEditorBase = tab["editor"]
				var text_edit: TextEdit = base.get_base_editor() as TextEdit
				text_edit.text = str(body.get("text", ""))
				if bool(body.get("saved", false)):
					text_edit.tag_saved_version()
				return _script_status(path)
			return {"error": "script is not open: " + path}
		"get_script_text":
			return _script_status(str(body.get("path", "")))
		"edit_after_write":
			var kind: String = str(body.get("kind", ""))
			if kind != "script" and kind != "file" and kind != "scene":
				return {"error": "kind must be script, file or scene"}
			_handoff.test_after_write = {"path": str(body.get("path", "")), "text": str(body.get("text", "")), "kind": kind}
			return {"armed": true, "path": _handoff.test_after_write["path"], "kind": kind}
		"delay_apply":
			var msec: Variant = body.get("milliseconds", 0)
			if not (msec is int or msec is float) or int(msec) < 0 or int(msec) > MAX_TEST_DELAY_MSEC:
				return {"error": "milliseconds must be between 0 and %d" % MAX_TEST_DELAY_MSEC}
			var phase: String = str(body.get("phase", "respond"))
			if phase != "respond" and phase != "scan":
				return {"error": "phase must be respond or scan"}
			_handoff.test_delay_msec = int(msec)
			_handoff.test_delay_phase = phase
			return {"armed": true, "milliseconds": int(msec), "phase": phase}
		"fail_next_write":
			var step: String = str(body.get("step", ""))
			var nth: Variant = body.get("nth", 1)
			if not (step in ["temp", "aside", "place"]):
				return {"error": "step must be temp, aside or place"}
			if not _handoff_integer(nth) or int(nth) < 1:
				return {"error": "nth must be a positive integer"}
			_handoff.test_fail_write = {"step": step, "nth": int(nth)}
			return {"armed": true, "step": step, "nth": int(nth)}
		"crash_after_actions":
			var count: Variant = body.get("count", 0)
			if not _handoff_integer(count) or int(count) < 0:
				return {"error": "count must be a non-negative integer"}
			_handoff.test_crash_after = int(count)
			return {"armed": true, "count": int(count)}
		"delete_restore_copy":
			var restore_id: String = str(body.get("restore_id", ""))
			var path: String = str(body.get("path", ""))
			var deleted: bool = _handoff.delete_restore_copy(restore_id, path)
			return {"restore_id": restore_id, "path": path, "deleted": deleted}
		"settings_diff":
			return {"differences": _handoff.external_differences()}
		"open_help":
			var topic: String = str(body.get("topic", "class_name:Node"))
			EditorInterface.get_script_editor().goto_help(topic)
			return {"topic": topic, "tabs_known": _state.open_tabs()["ok"], "detail": _state.open_tabs()["detail"]}
		"open_resource":
			var path: String = str(body.get("path", ""))
			if not ResourceLoader.exists(path):
				return {"error": "no resource at " + path}
			var resource: Resource = ResourceLoader.load(path)
			if resource == null:
				return {"error": "could not load " + path}
			_held_resources[path] = resource
			EditorInterface.edit_resource(resource)
			return {"path": path, "open": _state.inspector_paths().has(path) or _state.shader_editor_paths()["paths"].has(path)}
		"close_resource":
			var path: String = str(body.get("path", ""))
			EditorInterface.inspect_object(null)
			_close_shader_tab(path)
			_held_resources.erase(path)
			return {"path": path, "open": _state.inspector_paths().has(path) or _state.shader_editor_paths()["paths"].has(path)}
		"mark_resource_unsaved":
			var path: String = str(body.get("path", ""))
			var resource: Resource = _held_resources.get(path) if _held_resources.has(path) else ResourceLoader.load(path)
			if resource == null:
				return {"error": "could not load " + path}
			_held_resources[path] = resource
			var undo_redo: EditorUndoRedoManager = EditorInterface.get_editor_undo_redo()
			undo_redo.create_action("RAH bridge test resource edit", UndoRedo.MERGE_DISABLE, resource)
			undo_redo.add_do_property(resource, "resource_name", "RAH bridge test edit")
			undo_redo.add_undo_property(resource, "resource_name", resource.resource_name)
			undo_redo.commit_action()
			return {"path": path, "unsaved": _state.is_resource_unsaved(path), "supported": _state.can_check_resource_unsaved()}
		"is_resource_unsaved":
			var path: String = str(body.get("path", ""))
			return {"path": path, "unsaved": _state.is_resource_unsaved(path), "supported": _state.can_check_resource_unsaved()}
		"live_busy":
			_test_live_busy = bool(body.get("enabled", false))
			return {"enabled": _test_live_busy}
		"live_native_busy":
			return _native_busy_hook(str(body.get("kind", "clear")))
		"inspect_node":
			return _inspect_node_hook(str(body.get("scene", "")), str(body.get("node", ".")))
		"inspector_merge":
			return _inspector_merge_hook(body)
		"open_animation":
			return _open_animation_hook(str(body.get("scene", "")), str(body.get("player", "")), str(body.get("animation", "")), body)
		"person_undo":
			return _edit_menu_hook("Undo")
		"person_redo":
			return _edit_menu_hook("Redo")
		"save_scene":
			# The person saves, as the person would: the scene becomes current, then File > Save.
			var path: String = str(body.get("path", ""))
			if not _state.is_scene_open(path):
				return {"error": "scene is not open: " + path}
			EditorInterface.open_scene_from_path(path)
			# Without the preview thumbnail: the headless editor's dummy renderer has none to give.
			EditorInterface.save_scene_as(path, false)
			var unsaved: Variant = _state.is_scene_unsaved(path) if _state.can_check_scene_unsaved() else null
			return {"path": path, "saved": unsaved == false or unsaved == null, "sha256": FileAccess.get_sha256(path), "unsaved": unsaved}
		"quit":
			get_tree().quit.call_deferred()
			return {"quitting": true}
	return {"_code": 404, "error": "unknown test hook"}


## Test hook: puts something in front of the editor that only the native idle check can see (the bridge's own busy flag stays
## off): a modal dialog, or a text field with the focus in a floating window. "clear" takes it away.
func _native_busy_hook(kind: String) -> Dictionary:
	_clear_native_busy()
	var base: Control = EditorInterface.get_base_control()
	if kind == "dialog":
		var dialog: AcceptDialog = AcceptDialog.new()
		dialog.dialog_text = "RAH gate"
		base.add_child(dialog)
		dialog.popup_centered()
		_test_native_node = dialog
		return {"kind": kind, "visible": dialog.visible}
	if kind == "text":
		var window: Window = Window.new()
		var edit: LineEdit = LineEdit.new()
		window.add_child(edit)
		window.size = Vector2i(240, 80)
		base.add_child(window)
		window.show()
		edit.grab_focus()
		_test_native_node = window
		return {"kind": kind, "visible": window.visible, "window_focus": window.has_focus(), "field_focus": edit.has_focus()}
	if kind != "clear":
		return {"error": "kind must be dialog, text or clear"}
	return {"kind": kind}


func _clear_native_busy() -> void:
	if _test_native_node != null and is_instance_valid(_test_native_node):
		if _test_native_node.get_parent() != null:
			_test_native_node.get_parent().remove_child(_test_native_node)
		_test_native_node.free()
	_test_native_node = null


## Test hook: the person's Edit > Undo or Redo, pressed in the editor's own menu.
func _edit_menu_hook(label: String) -> Dictionary:
	var base: Control = EditorInterface.get_base_control()
	var seen: Array[String] = []
	for child: Node in base.find_children("*", "PopupMenu", true, false):
		var menu: PopupMenu = child as PopupMenu
		if menu == null:
			continue
		for i: int in menu.item_count:
			if menu.get_item_text(i) == label:
				# The editor's own Edit menu is the one under the main menu bar.
				if menu.get_parent() is MenuBar or menu.name == &"Edit":
					menu.id_pressed.emit(menu.get_item_id(i))
					return {"pressed": label}
				seen.append("%s/%s" % [menu.get_parent().get_class() if menu.get_parent() != null else "", menu.name])
	return {"pressed": "", "detail": "no Edit menu item " + label + " (" + ", ".join(seen) + ")"}


## Test hook: puts a node in the Inspector, the way a click in the Scene dock does.
func _inspect_node_hook(scene: String, node_path: String) -> Dictionary:
	var root: Node = EditorInterface.get_edited_scene_root()
	if root == null or root.scene_file_path != scene:
		return {"error": "the current scene is not " + scene}
	var node: Node = root.get_node_or_null(NodePath(node_path))
	if node == null:
		return {"error": "no node " + node_path}
	EditorInterface.edit_node(node)
	return {"scene": scene, "node": node_path}


## Test hook: the person opens an animation in the Animation panel, the way a click on the AnimationPlayer in the Scene dock
## and a choice in the panel's animation list do. The editor applies the animation's pose to the scene's nodes as it takes
## the player; that pose is the person's own, before any live call. Optional "pin" toggles the panel's pin button.
func _open_animation_hook(scene: String, player_path: String, animation: String, body: Dictionary = {}) -> Dictionary:
	var root: Node = EditorInterface.get_edited_scene_root()
	if root == null or root.scene_file_path != scene:
		return {"error": "the current scene is not " + scene}
	var player: AnimationPlayer = root.get_node_or_null(NodePath(player_path)) as AnimationPlayer
	if player == null:
		return {"error": "no AnimationPlayer " + player_path}
	if not player.has_animation(animation):
		return {"error": "no animation " + animation}
	player.assigned_animation = animation
	EditorInterface.edit_node(player)
	var pinned := false
	if body.has("pin"):
		var pin_button: Button = _find_animation_pin_button(EditorInterface.get_base_control())
		if pin_button == null:
			return {"error": "AnimationPlayerEditor pin button not found"}
		var want_pin := bool(body["pin"])
		if pin_button.button_pressed != want_pin:
			pin_button.button_pressed = want_pin
			pin_button.pressed.emit()
		pinned = pin_button.button_pressed
	return {"scene": scene, "player": player_path, "animation": animation, "assigned": player.assigned_animation, "pinned": pinned}


func _find_animation_pin_button(node: Node) -> Button:
	if node == null:
		return null
	if node is Button and (node as Button).tooltip_text == "Pin AnimationPlayer":
		return node as Button
	for child: Node in node.get_children():
		var found: Button = _find_animation_pin_button(child)
		if found != null:
			return found
	return null


## Test hook: a live node_set_property, then the person's edit of the same property through the real Inspector path (the
## property editor's changed signal, as a person's typing sends it), in one frame so the editor merges the two actions.
func _inspector_merge_hook(body: Dictionary) -> Dictionary:
	var scene: String = str(body.get("scene", ""))
	var node_path: String = str(body.get("node", "."))
	var property: String = str(body.get("property", ""))
	var root: Node = EditorInterface.get_edited_scene_root()
	if root == null or root.scene_file_path != scene:
		return {"error": "the current scene is not " + scene}
	var node: Node = root.get_node_or_null(NodePath(node_path))
	if node == null:
		return {"error": "no node " + node_path}
	var live: Dictionary = _live_envelope(_state.live_call("node_set_property", {"scene": scene, "node": node_path, "property": property, "value": body.get("live_value")}))
	if not live["ok"]:
		return {"error": "the live edit failed", "live": live}
	var edited: bool = false
	for child: Node in EditorInterface.get_inspector().find_children("*", "EditorProperty", true, false):
		var editor_property: EditorProperty = child as EditorProperty
		if editor_property != null and editor_property.get_edited_object() == node and str(editor_property.get_edited_property()) == property:
			editor_property.emit_changed(StringName(property), body.get("person_value"))
			edited = true
			break
	return {"live": live, "inspector_edited": edited, "value": node.get(property)}


## Closes a shader editor tab the way the editor's own file list does (middle click).
func _close_shader_tab(path: String) -> void:
	var base: Control = EditorInterface.get_base_control()
	if base == null or base.get_tree() == null:
		return
	var root: Node = base.get_tree().root
	var editors: Array[Node] = root.find_children("*", "TextShaderEditor", true, false)
	editors.append_array(root.find_children("*", "VisualShaderEditor", true, false))
	for editor: Node in editors:
		var tabs: Node = editor.get_parent()
		var column: Node = tabs.get_parent() if tabs != null else null
		var split: Node = column.get_parent() if column != null else null
		if split == null:
			continue
		for child: Node in split.get_children():
			var list: ItemList = child as ItemList
			if list == null:
				continue
			for i: int in list.item_count:
				if list.get_item_tooltip(i).get_slice("::", 0) == path:
					list.item_clicked.emit(i, Vector2.ZERO, MOUSE_BUTTON_MIDDLE)
					return


func _script_status(path: String) -> Dictionary:
	var mapping: Dictionary = _state.open_tabs()
	for tab: Dictionary in mapping["tabs"]:
		if tab["path"] != path:
			continue
		var result: Dictionary = {"path": path, "open": true, "unsaved": tab["unsaved"], "known": true}
		var base: ScriptEditorBase = tab["editor"]
		var text_edit: TextEdit = base.get_base_editor() as TextEdit
		if text_edit != null:
			result["text"] = text_edit.text
		var script: Script = tab["script"]
		if script != null:
			result["source_code"] = script.source_code
		return result
	return {"path": path, "open": false, "known": mapping["ok"], "detail": mapping["detail"]}
