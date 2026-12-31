# Minimal HTTP/1.1 server for the RAH bridge: 127.0.0.1 only, POST + JSON, polled from
# the plugin's _process. One request per connection; the response closes the connection.
#
# Limits: headers at most 16 KiB, bodies at most 32 MiB, at most MAX_CLIENTS open
# connections, and a request must be complete within REQUEST_TIMEOUT_MSEC of its first
# byte. The plugin's authorizer runs as soon as the headers are complete, before any body
# byte is read; a refused request is answered and closed without reading its body.
extends RefCounted

const MAX_BODY: int = 32 * 1024 * 1024
const MAX_HEADER: int = 16 * 1024
const MAX_CLIENTS: int = 4
const REQUEST_TIMEOUT_MSEC: int = 60000
const REASONS: Dictionary = {
	200: "OK", 400: "Bad Request", 401: "Unauthorized", 403: "Forbidden", 404: "Not Found",
	405: "Method Not Allowed", 411: "Length Required", 413: "Content Too Large",
	431: "Request Header Fields Too Large", 500: "Internal Server Error",
	503: "Service Unavailable",
}


class Client:
	var id: int = 0
	var peer: StreamPeerTCP
	var buffer: PackedByteArray = PackedByteArray()
	var headers_done: bool = false
	var method: String = ""
	var target: String = ""
	var headers: Dictionary = {}
	var content_length: int = 0
	var header_end: int = 0
	var delivered: bool = false
	var closing: bool = false
	var deadline: int = 0
	var got_bytes: bool = false
	var close_polls: int = 0


var port: int = 0
## Called with (method, target, headers) when the headers are complete; returns 0 to
## continue or an HTTP status code to refuse the request before its body is read.
var authorizer: Callable = Callable()
var _server: TCPServer
var _clients: Array[Client] = []
var _requests: Array[Dictionary] = []
var _next_id: int = 1


func start() -> Error:
	_server = TCPServer.new()
	var err: Error = _server.listen(0, "127.0.0.1")
	if err != OK:
		_server = null
		return err
	port = _server.get_local_port()
	return OK


func stop() -> void:
	for client: Client in _clients:
		client.peer.disconnect_from_host()
	_clients.clear()
	_requests.clear()
	if _server != null:
		_server.stop()
		_server = null


func is_running() -> bool:
	return _server != null and _server.is_listening()


## Accepts connections, reads bytes, parses complete requests and drops slow peers.
func poll() -> void:
	if _server == null:
		return
	var now: int = Time.get_ticks_msec()
	while _server.is_connection_available():
		var peer: StreamPeerTCP = _server.take_connection()
		if peer == null:
			break
		peer.set_no_delay(true)
		var client: Client = Client.new()
		client.id = _next_id
		_next_id += 1
		client.peer = peer
		client.deadline = now + REQUEST_TIMEOUT_MSEC
		if _clients.size() >= MAX_CLIENTS:
			# Refused: answered at once and closed on the next poll.
			_clients.append(client)
			_fail(client, 503, "too many open connections")
			continue
		_clients.append(client)
	for client: Client in _clients.duplicate():
		if client.closing:
			# Answered on an earlier poll: the peer has had a frame to read the response.
			if client.close_polls > 0:
				client.peer.disconnect_from_host()
				_clients.erase(client)
			client.close_polls += 1
			continue
		client.peer.poll()
		var status: StreamPeerTCP.Status = client.peer.get_status()
		if status != StreamPeerTCP.STATUS_CONNECTED:
			if status == StreamPeerTCP.STATUS_CONNECTING:
				continue
			_clients.erase(client)
			continue
		if client.delivered:
			continue
		if now >= client.deadline:
			_drop(client)
			continue
		var available: int = client.peer.get_available_bytes()
		if available > 0:
			var remaining: int = client.header_end + client.content_length - client.buffer.size() if client.headers_done else MAX_HEADER - client.buffer.size()
			var result: Array = client.peer.get_partial_data(mini(available, remaining))
			if result[0] != OK:
				_drop(client)
				continue
			if not client.got_bytes:
				client.got_bytes = true
				client.deadline = now + REQUEST_TIMEOUT_MSEC
			client.buffer.append_array(result[1])
			if client.buffer.size() > MAX_HEADER + MAX_BODY + 4096:
				_fail(client, 413, "request too large")
				continue
			_advance(client)


## Returns the next complete request, or an empty Dictionary.
## Keys: client (int), method, target, headers (lower-case names), body (PackedByteArray).
func take_request() -> Dictionary:
	if _requests.is_empty():
		return {}
	return _requests.pop_front()


func respond(client_id: int, code: int, body: Dictionary) -> void:
	for client: Client in _clients:
		if client.id == client_id:
			_send(client, code, body)
			return


func drop_response(client_id: int) -> void:
	for client: Client in _clients:
		if client.id == client_id:
			_drop(client)
			return


func open_connections() -> int:
	return _clients.size()


func _drop(client: Client) -> void:
	client.peer.disconnect_from_host()
	_clients.erase(client)


func _send(client: Client, code: int, body: Dictionary) -> void:
	var payload: PackedByteArray = JSON.stringify(body).to_utf8_buffer()
	var head: String = "HTTP/1.1 %d %s\r\n" % [code, REASONS.get(code, "Error")]
	head += "Content-Type: application/json\r\n"
	head += "Content-Length: %d\r\n" % payload.size()
	head += "Cache-Control: no-store\r\n"
	if code == 401:
		head += "WWW-Authenticate: Bearer\r\n"
	head += "Connection: close\r\n\r\n"
	var bytes: PackedByteArray = head.to_ascii_buffer()
	bytes.append_array(payload)
	client.peer.put_data(bytes)
	# Close on the next poll so the peer can read the whole response first.
	client.closing = true
	client.delivered = true


func _fail(client: Client, code: int, message: String) -> void:
	_send(client, code, {"error": message})


func _advance(client: Client) -> void:
	if not client.headers_done:
		var limit: int = mini(client.buffer.size(), MAX_HEADER)
		var head: String = client.buffer.slice(0, limit).get_string_from_ascii()
		var end: int = head.find("\r\n\r\n")
		if end < 0:
			if client.buffer.size() >= MAX_HEADER:
				_fail(client, 431, "request headers too large")
			return
		if not _parse_head(client, head.substr(0, end)):
			return
		client.header_end = end + 4
		client.headers_done = true
		# Authorization happens here, before any body byte is consumed.
		if authorizer.is_valid():
			var code: int = int(authorizer.call(client.method, client.target, client.headers))
			if code != 0:
				_fail(client, code, "forbidden" if code == 403 else "unauthorized" if code == 401 else "refused")
				return
		if client.content_length > MAX_BODY:
			_fail(client, 413, "request body exceeds %d MiB" % (MAX_BODY / (1024 * 1024)))
			return
	if client.buffer.size() - client.header_end >= client.content_length:
		var body: PackedByteArray = client.buffer.slice(client.header_end, client.header_end + client.content_length)
		client.buffer = PackedByteArray()
		client.delivered = true
		_requests.append({
			"client": client.id, "method": client.method, "target": client.target,
			"headers": client.headers, "body": body,
		})


func _parse_head(client: Client, head: String) -> bool:
	var lines: PackedStringArray = head.split("\r\n")
	var request_line: PackedStringArray = lines[0].split(" ")
	if request_line.size() != 3 or not request_line[2].begins_with("HTTP/1."):
		_fail(client, 400, "malformed request line")
		return false
	client.method = request_line[0]
	client.target = request_line[1]
	for i: int in range(1, lines.size()):
		var line: String = lines[i]
		var colon: int = line.find(":")
		if colon <= 0:
			_fail(client, 400, "malformed header")
			return false
		var name: String = line.substr(0, colon).strip_edges().to_lower()
		var value: String = line.substr(colon + 1).strip_edges()
		if client.headers.has(name):
			client.headers[name] = str(client.headers[name]) + ", " + value
		else:
			client.headers[name] = value
	if client.headers.has("transfer-encoding"):
		_fail(client, 411, "Content-Length is required")
		return false
	var length_text: String = str(client.headers.get("content-length", "0"))
	if not length_text.is_valid_int() or length_text.to_int() < 0:
		_fail(client, 400, "invalid Content-Length")
		return false
	client.content_length = length_text.to_int()
	return true
