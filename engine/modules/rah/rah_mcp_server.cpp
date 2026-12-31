/**************************************************************************/
/*  rah_mcp_server.cpp                                                    */
/**************************************************************************/
/*  Redot Application Harness (RAH). MIT License. See LICENSE.            */
/**************************************************************************/

#include "rah_mcp_server.h"

#include "rah_build_info.gen.h"
#include "rah_game_tools.h"
#include "rah_registry.h"

#include "core/error/error_macros.h"
#include "core/io/json.h"
#include "core/os/os.h"
#include "core/os/thread.h"
#include "editor/editor_node.h"
#include "editor/file_system/editor_file_system.h"

#include <cmath>
#include <cstring>

namespace {

constexpr int MAX_LINE_BYTES = 16 * 1024 * 1024;
constexpr int MAX_HANDSHAKE_BYTES = 4096;
constexpr int MAX_FRAME_BYTES = 8 * 1024 * 1024;
constexpr int MAX_FRAME_LINES = 128;
constexpr int MAX_FRAME_REQUESTS = 128;
constexpr int MAX_REQUESTS = 1024;
constexpr uint64_t MAX_REQUEST_BYTES = 32 * 1024 * 1024;
constexpr uint64_t MAX_OUTBOUND_BYTES = 64 * 1024 * 1024;
constexpr uint64_t READY_TIMEOUT_MSEC = 600 * 1000;
constexpr uint64_t HANDSHAKE_TIMEOUT_MSEC = 10 * 1000;

const char *SUPPORTED_VERSIONS[] = { "2025-11-25", "2025-06-18" };

bool valid_id(const Variant &p_id) {
	if (p_id.get_type() == Variant::STRING) {
		return true;
	}
	if (p_id.get_type() == Variant::INT) {
		const int64_t id = p_id;
		return id >= -9007199254740991LL && id <= 9007199254740991LL;
	}
	if (p_id.get_type() == Variant::FLOAT) {
		const double id = p_id;
		return std::isfinite(id) && std::floor(id) == id && std::abs(id) <= 9007199254740991.0;
	}
	return false;
}

// Inspect the original decimal token too: a fractional id can round to an
// integral double even inside the safe integer range.
bool safe_integer_token(const String &p_token) {
	int exponent_at = p_token.find("e");
	if (exponent_at < 0) {
		exponent_at = p_token.find("E");
	}
	const int mantissa_end = exponent_at < 0 ? p_token.length() : exponent_at;
	const String mantissa = p_token.substr(0, mantissa_end);
	const int dot = mantissa.find(".");
	const int decimals = dot < 0 ? 0 : mantissa.length() - dot - 1;
	const String digits = mantissa.replace(".", "").trim_prefix("-");
	int first = 0;
	while (first < digits.length() && digits[first] == '0') {
		first++;
	}
	if (first == digits.length()) {
		return true;
	}
	int exponent = 0;
	if (exponent_at >= 0) {
		int i = exponent_at + 1;
		if (i >= p_token.length()) {
			return false;
		}
		const bool negative = p_token[i] == '-';
		if (p_token[i] == '-' || p_token[i] == '+') {
			i++;
		}
		for (; i < p_token.length(); i++) {
			exponent = MIN(exponent * 10 + int(p_token[i] - '0'), MAX_LINE_BYTES + 32);
		}
		if (negative) {
			exponent = -exponent;
		}
	}
	int shift = exponent - decimals;
	int end = digits.length();
	while (shift < 0 && end > first && digits[end - 1] == '0') {
		end--;
		shift++;
	}
	if (shift < 0 || end - first + shift > 16) {
		return false;
	}
	uint64_t value = 0;
	for (int i = first; i < end; i++) {
		value = value * 10 + (digits[i] - '0');
	}
	while (shift-- > 0) {
		value *= 10;
	}
	return value <= 9007199254740991ULL;
}

bool safe_numeric_id_in_line(const String &p_line) {
	int depth = 0;
	bool safe = false;
	for (int i = 0; i < p_line.length(); i++) {
		const char32_t c = p_line[i];
		if (c == '{' || c == '[') {
			depth++;
		} else if (c == '}' || c == ']') {
			depth--;
		} else if (c == '"') {
			const int start = i++;
			while (i < p_line.length() && p_line[i] != '"') {
				if (p_line[i] == '\\') {
					i++;
				}
				i++;
			}
			int next = i + 1;
			while (next < p_line.length() && p_line[next] <= ' ') {
				next++;
			}
			if (depth != 1 || next >= p_line.length() || p_line[next] != ':' ||
					JSON::parse_string(p_line.substr(start, i - start + 1)) != Variant("id")) {
				continue;
			}
			next++;
			while (next < p_line.length() && p_line[next] <= ' ') {
				next++;
			}
			int end = next;
			while (end < p_line.length() && (p_line[end] == '-' || p_line[end] == '+' || p_line[end] == '.' ||
					p_line[end] == 'e' || p_line[end] == 'E' || (p_line[end] >= '0' && p_line[end] <= '9'))) {
				end++;
			}
			// Duplicate object keys follow the engine parser's last-value rule.
			safe = end > next && safe_integer_token(p_line.substr(next, end - next));
		}
	}
	return safe;
}

Variant normalize_id(const Variant &p_id) {
	// Only validated, safely representable numeric ids reach this conversion.
	return p_id.get_type() == Variant::FLOAT ? Variant(int64_t(p_id)) : p_id;
}

bool valid_token(const String &p_token) {
	if (p_token.length() != 64) {
		return false;
	}
	for (int i = 0; i < 64; i++) {
		const char32_t c = p_token[i];
		if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F'))) {
			return false;
		}
	}
	return true;
}

bool constant_time_equals(const String &p_a, const String &p_b) {
	if (!valid_token(p_a) || p_b.length() != 64) {
		return false;
	}
	volatile uint32_t diff = 0;
	for (int i = 0; i < 64; i++) {
		diff = diff | uint32_t(p_a[i] ^ p_b[i]);
	}
	return diff == 0;
}

// Validate before calling the engine decoder, whose API reports malformed bytes
// to the console and has no switch to suppress those diagnostics.
bool valid_utf8(const uint8_t *p_bytes, int p_size) {
	for (int i = 0; i < p_size;) {
		const uint8_t c = p_bytes[i++];
		if (c < 0x80) {
			if (c == 0) {
				return false; // Raw NUL cannot occur in a JSON line.
			}
			continue;
		}
		int rest;
		uint8_t low = 0x80;
		uint8_t high = 0xbf;
		if (c >= 0xc2 && c <= 0xdf) {
			rest = 1;
		} else if (c >= 0xe0 && c <= 0xef) {
			rest = 2;
			low = c == 0xe0 ? 0xa0 : low;
			high = c == 0xed ? 0x9f : high;
		} else if (c >= 0xf0 && c <= 0xf4) {
			rest = 3;
			low = c == 0xf0 ? 0x90 : low;
			high = c == 0xf4 ? 0x8f : high;
		} else {
			return false;
		}
		if (p_size - i < rest || p_bytes[i] < low || p_bytes[i] > high) {
			return false;
		}
		i++;
		while (--rest > 0) {
			if ((p_bytes[i++] & 0xc0) != 0x80) {
				return false;
			}
		}
	}
	return true;
}

String log_to_text(const Array &p_log) {
	String text;
	for (const Variant &e : p_log) {
		const Dictionary d = e;
		text += String(d.get("text", "")) + "\n";
	}
	return text;
}

} // namespace

RAHMCPServer *RAHMCPServer::active_server = nullptr;

String RAHMCPServer::_take_launcher_secret() {
	static bool taken = false;
	static String secret;
	if (!taken) {
		taken = true;
		OS *os = OS::get_singleton();
		if (os && os->has_environment("RAH_LAUNCHER_SECRET")) {
			secret = os->get_environment("RAH_LAUNCHER_SECRET");
			os->unset_environment("RAH_LAUNCHER_SECRET");
		}
	}
	return secret;
}

bool RAHMCPServer::private_line_authentic(const Dictionary &p_message, const String &p_secret) {
	if (p_secret.is_empty()) {
		return false;
	}
	const Variant value = p_message.get("rah_secret", Variant());
	if (value.get_type() != Variant::STRING) {
		return false;
	}
	const String given = value;
	// Constant time over the expected length: the length alone says nothing about the secret's bytes.
	uint32_t diff = uint32_t(given.length() ^ p_secret.length());
	for (int i = 0; i < p_secret.length(); i++) {
		const char32_t c = i < given.length() ? given[i] : 0;
		diff |= uint32_t(c ^ p_secret[i]);
	}
	return diff == 0;
}

Error RAHMCPServer::start(int p_port, const String &p_token) {
	ERR_FAIL_COND_V_MSG(!valid_token(p_token), ERR_INVALID_PARAMETER, "RAH: the session token must be 64 hex characters.");
	stop();
	token = p_token;
	launcher_secret = _take_launcher_secret();
	OS *os = OS::get_singleton();
	upgrade_token = os->get_environment("RAH_UPGRADE_TOKEN");
	os->unset_environment("RAH_UPGRADE_TOKEN");
	active_server = this;
	server.instantiate();
	// Local only (design, section 15).
	const Error err = server->listen(p_port, IPAddress("127.0.0.1"));
	ERR_FAIL_COND_V_MSG(err != OK, err, vformat("RAH: could not listen on 127.0.0.1:%d.", p_port));
	return OK;
}

void RAHMCPServer::stop() {
	if (active_server == this) { active_server = nullptr; }
	_drop_peer();
	if (server.is_valid()) {
		server->stop();
		server.unref();
	}
}

void RAHMCPServer::_drop_peer() {
	if (peer.is_valid()) {
		peer->disconnect_from_host();
		peer.unref();
	}
	deferred_reply = false;
	state = HANDSHAKE;
	connected_msec = 0;
	negotiated_version = String();
	seen_registry_revision = 0;
	buffer.clear();
	input_size = 0;
	input_offset = 0;
	requests.clear();
	request_bytes = 0;
	outbound.clear();
	outbound_bytes = 0;
	outbound_offset = 0;
	last_drain_msec = 0;
	quit_requested = false;
	hold_for_upgrade = false;
}

void RAHMCPServer::_send(const Dictionary &p_message) {
	if (peer.is_null()) {
		return;
	}
	const CharString line = (JSON::stringify(p_message, "", false) + "\n").utf8();
	if (uint64_t(line.length()) > MAX_OUTBOUND_BYTES - outbound_bytes) {
		_drop_peer();
		return;
	}
	if (outbound.is_empty()) {
		last_drain_msec = OS::get_singleton()->get_ticks_msec();
	}
	outbound.push_back(line);
	outbound_bytes += line.length();
}

void RAHMCPServer::_flush_output(bool p_enforce_deadline) {
	if (peer.is_null() || outbound.is_empty()) {
		return;
	}
	const uint64_t now = OS::get_singleton()->get_ticks_msec();
	if (p_enforce_deadline && now - last_drain_msec >= write_timeout_msec) {
		_drop_peer();
		return;
	}
	int budget = MAX_FRAME_BYTES;
	int writes = MAX_FRAME_REQUESTS;
	while (peer.is_valid() && !outbound.is_empty() && budget > 0 && writes-- > 0) {
		const CharString &line = outbound.front()->get();
		int sent = 0;
		const Error err = peer->put_partial_data((const uint8_t *)line.get_data() + outbound_offset, MIN(line.length() - outbound_offset, budget), sent);
		if (err != OK) {
			_drop_peer();
			return;
		}
		if (sent <= 0) {
			break;
		}
		last_drain_msec = OS::get_singleton()->get_ticks_msec();
		outbound_offset += sent;
		budget -= sent;
		if (outbound_offset == line.length()) {
			outbound_bytes -= line.length();
			outbound.pop_front();
			outbound_offset = 0;
		}
	}
}

void RAHMCPServer::_send_result(const Variant &p_id, const Variant &p_result) {
	Dictionary msg;
	msg["jsonrpc"] = "2.0";
	msg["id"] = normalize_id(p_id);
	msg["result"] = p_result;
	_send(msg);
}

void RAHMCPServer::_send_error(const Variant &p_id, int p_code, const String &p_message) {
	Dictionary err;
	err["code"] = p_code;
	err["message"] = p_message;
	Dictionary msg;
	msg["jsonrpc"] = "2.0";
	msg["id"] = normalize_id(p_id);
	msg["error"] = err;
	_send(msg);
}

void RAHMCPServer::_drain_requests(bool p_ready, int &r_budget) {
	const uint64_t now = OS::get_singleton()->get_ticks_msec();
	while (peer.is_valid() && !requests.is_empty() && r_budget > 0 && !quit_requested) {
		RAHRegistry *pending_registry = RAHRegistry::get_singleton();
		if (pending_registry && pending_registry->has_deferred()) {
			// Only the explicit run allow-list bypasses queued calls.
			if (!pending_registry->accepts_run_control()) { return; }
			bool handled = false;
			for (List<Pending>::Element *e = requests.front(); e; e = e->next()) {
				const Dictionary message = e->get().request;
				const String method = message.get("method", "");
				const Variant params_value = message.get("params", Dictionary());
				bool allowed = method == "ping";
				if (method == "tools/call" && params_value.get_type() == Variant::DICTIONARY) {
					const Variant name = Dictionary(params_value).get("name", Variant());
					allowed = name.get_type() == Variant::STRING && pending_registry->accepts_during_run(name);
				}
				if (!message.has("id") || !allowed) { continue; }
				const String id_error = e->get().id_error;
				request_bytes -= e->get().bytes;
				requests.erase(e);
				r_budget--;
				if (!id_error.is_empty()) { _send_error(Variant(), -32600, id_error); }
				else { _handle_request(message); }
				handled = true;
				break;
			}
			if (!handled) { return; }
			continue;
		}
		const Pending &front = requests.front()->get();
		const Dictionary msg = front.request;
		const String id_error = front.id_error;
		const String method = msg.get("method", "");
		const bool needs_ready = id_error.is_empty() && msg.has("id") && state == OPERATIONAL && (method == "tools/list" || method == "tools/call");
		const Variant params_value = msg.get("params", Dictionary());
		const Dictionary params = params_value.get_type() == Variant::DICTIONARY ? Dictionary(params_value) : Dictionary();
		RAHRegistry *registry = RAHRegistry::get_singleton();
		const Variant name_value = params.get("name", "");
		const String name = name_value.get_type() == Variant::STRING ? String(name_value) : String();
		const Dictionary descriptor = method == "tools/call" && registry && registry->has_tool(name) ? registry->get_tool_descriptor(name) : Dictionary();
		const bool write_call = !descriptor.is_empty() && !bool(Dictionary(descriptor.get("annotations", Dictionary())).get("readOnlyHint", false));
		const uint64_t timeout = write_call ? 30 * 1000 : READY_TIMEOUT_MSEC;
		if (needs_ready && !p_ready && now - front.queued_msec < timeout) {
			break;
		}
		const bool timed_out = needs_ready && !p_ready;
		request_bytes -= front.bytes;
		requests.pop_front();
		r_budget--;
		if (!id_error.is_empty()) {
			_send_error(Variant(), -32600, id_error);
		} else if (timed_out) {
			if (write_call) {
				Dictionary result;
				Dictionary text;
				text["type"] = "text";
				text["text"] = "editor filesystem remained busy for 30 seconds\ndetails: {\"code\":\"busy\"}";
				result["content"] = Array{ text };
				Dictionary meta;
				meta["rah/log"] = Array();
				result["_meta"] = meta;
				result["isError"] = true;
				_send_result(msg["id"], result);
			} else {
				_send_error(msg["id"], -32603, "the editor did not become ready in time");
			}
		} else {
			_handle_request(msg);
			if (hold_for_upgrade) {
				// Keep the final host_info and the launcher's shutdown in this editor
				// frame. Forwarded discovery cancels the handoff. Service only the
				// transport while waiting, with a watchdog beyond the 30 s probe.
				hold_for_upgrade = false;
				OS *os = OS::get_singleton();
				const uint64_t deadline = os->get_ticks_msec() + 45000;
				while (_connected() && requests.is_empty() && os->get_ticks_msec() < deadline) {
					_service_transport();
					if (requests.is_empty()) { os->delay_usec(1000); }
				}
				// Even at the dispatch budget boundary, handle the decision now.
				r_budget = MAX(r_budget, 1);
			}
		}
	}
}

void RAHMCPServer::_credit_blocked_time(uint64_t p_msec) {
	// Time inside a synchronous tool call is server work, not client backpressure.
	if (p_msec == 0 || outbound.is_empty()) { return; }
	last_drain_msec = MIN(OS::get_singleton()->get_ticks_msec(), last_drain_msec + p_msec);
}

void RAHMCPServer::_service_transport() {
	// A nested main-loop iteration (export or import progress) polls while a request is
	// being dispatched. It keeps the connection healthy by writing queued replies and
	// reading new requests, but it never dispatches: the outer poll owns request order.
	if (peer.is_null() || peer->get_status() != StreamPeerTCP::STATUS_CONNECTED) { return; }
	peer->poll();
	if (peer->get_status() != StreamPeerTCP::STATUS_CONNECTED) { return; }
	_flush_output(false);
	if (peer.is_valid()) { _read_input(); }
}

void RAHMCPServer::poll(bool p_ready) {
	if (polling) {
		_service_transport();
		return;
	}
	struct Guard {
		bool &flag;
		explicit Guard(bool &p_flag) : flag(p_flag) { flag = true; }
		~Guard() { flag = false; }
	} guard(polling);
	if (RAHGameTools *games = RAHGameTools::get_singleton()) { games->poll_session(); }
	RAHRegistry *registry = RAHRegistry::get_singleton();
	if (registry && registry->has_deferred()) {
		const Dictionary call = registry->complete_deferred();
		if (deferred_reply && !bool(call.get("deferred", false))) {
			bool sent = false;
			const Dictionary result = _tool_result(deferred_id, call, sent);
			if (!sent) {
				_send_result(deferred_id, result);
			}
		}
		if (!bool(call.get("deferred", false))) { deferred_reply = false; }
	}

	if (server.is_null()) {
		return;
	}
	// Bound connection acceptance as well as traffic from the current connection.
	for (int i = 0; i < 8 && server->is_connection_available(); i++) {
		Ref<StreamPeerTCP> incoming = server->take_connection();
		if (peer.is_valid() && peer->get_status() == StreamPeerTCP::STATUS_CONNECTED) {
			incoming->disconnect_from_host();
			continue;
		}
		_drop_peer();
		peer = incoming;
		peer->set_no_delay(true);
		connected_msec = OS::get_singleton()->get_ticks_msec();
	}
	if (peer.is_null()) {
		return;
	}
	peer->poll();
	if (peer->get_status() != StreamPeerTCP::STATUS_CONNECTED ||
			(state == HANDSHAKE && OS::get_singleton()->get_ticks_msec() - connected_msec >= HANDSHAKE_TIMEOUT_MSEC)) {
		_drop_peer();
		return;
	}
	_flush_output();
	int dispatch_budget = MAX_FRAME_REQUESTS;
	uint64_t dispatch_start = OS::get_singleton()->get_ticks_msec();
	_drain_requests(p_ready, dispatch_budget);
	_credit_blocked_time(OS::get_singleton()->get_ticks_msec() - dispatch_start);

	_read_input();
	dispatch_start = OS::get_singleton()->get_ticks_msec();
	_drain_requests(p_ready, dispatch_budget);
	_credit_blocked_time(OS::get_singleton()->get_ticks_msec() - dispatch_start);
	if (peer.is_null()) {
		return;
	}
	_notify_tools_changed();
}

void RAHMCPServer::_notify_tools_changed() {
	RAHRegistry *reg = RAHRegistry::get_singleton();
	if (state == OPERATIONAL && reg && reg->get_revision() != seen_registry_revision) {
		seen_registry_revision = reg->get_revision();
		Dictionary note;
		note["jsonrpc"] = "2.0";
		note["method"] = "notifications/tools/list_changed";
		_send(note);
	}
}

void RAHMCPServer::_read_input() {
	int byte_budget = MAX_FRAME_BYTES;
	int line_budget = MAX_FRAME_LINES;
	while (peer.is_valid() && byte_budget > 0 && line_budget > 0) {
		if (input_offset == input_size) {
			const int available = peer->get_available_bytes();
			if (available <= 0) {
				break;
			}
			input_offset = 0;
			input_size = 0;
			const int want = MIN(MIN(available, int(sizeof(input_chunk))), byte_budget);
			if (peer->get_partial_data(input_chunk, want, input_size) != OK) {
				_drop_peer();
				return;
			}
			if (input_size <= 0) {
				break;
			}
		}
		const int remaining = MIN(input_size - input_offset, byte_budget);
		const uint8_t *begin = input_chunk + input_offset;
		const uint8_t *newline = (const uint8_t *)memchr(begin, '\n', remaining);
		const int length = newline ? int(newline - begin) : remaining;
		const int limit = state == HANDSHAKE ? MAX_HANDSHAKE_BYTES : MAX_LINE_BYTES;
		// Check before growing the line, decoding it, or parsing JSON.
		if (length > limit - buffer.size()) {
			_drop_peer();
			return;
		}
		if (length > 0) {
			const int old = buffer.size();
			buffer.resize(old + length);
			memcpy(buffer.ptrw() + old, begin, length);
		}
		const int consumed = length + (newline ? 1 : 0);
		input_offset += consumed;
		byte_budget -= consumed;
		if (!newline) {
			continue;
		}
		line_budget--; // Empty lines, invalid messages and notifications count too.
		if (!valid_utf8(buffer.ptr(), buffer.size())) {
			_send_error(Variant(), -32700, "parse error: invalid UTF-8");
		} else {
			String line;
			if (buffer.is_empty() || line.append_utf8((const char *)buffer.ptr(), buffer.size()) == OK) {
				if (!line.strip_edges().is_empty()) {
					_handle_line(line, buffer.size());
				}
			} else {
				_send_error(Variant(), -32700, "parse error: invalid UTF-8");
			}
		}
		buffer.clear();
	}
}

bool RAHMCPServer::_bridge_reply(const Dictionary &p_message, uint64_t p_sequence) {
	const Variant id = p_message.get("rah_bridge_reply", Variant());
	if (!valid_id(id) || (id.get_type() != Variant::INT && id.get_type() != Variant::FLOAT) || uint64_t(id) != p_sequence ||
			p_message.get("found", Variant()).get_type() != Variant::BOOL ||
			p_message.get("project_id", Variant()).get_type() != Variant::STRING) {
		return false;
	}
	if (!bool(p_message["found"])) { return true; }
	const Variant port = p_message.get("port", Variant());
	return valid_id(port) && (port.get_type() == Variant::INT || port.get_type() == Variant::FLOAT) && int64_t(port) > 0 && int64_t(port) <= 65535 &&
			p_message.get("token", Variant()).get_type() == Variant::STRING && valid_token(p_message["token"]);
}

bool RAHMCPServer::_replay_reply(const Dictionary &p_message) {
	const Variant id = p_message.get("rah_replay_reply", Variant());
	const Variant status = p_message.get("status", Variant());
	if (!valid_id(id) || (id.get_type() != Variant::INT && id.get_type() != Variant::FLOAT) || int64_t(id) <= 0 || status.get_type() != Variant::STRING) {
		return false;
	}
	const String text = status;
	if (text != "done" && text != "timeout" && text != "crashed" && text != "cancelled" && text != "error") {
		return false;
	}
	if (replay_replies.size() >= 256) {
		return false; // Nobody is collecting them; never grow without bound.
	}
	replay_replies[uint64_t(int64_t(id))] = p_message.duplicate();
	return true;
}

bool RAHMCPServer::_connected() {
	RAHMCPServer *self = active_server;
	return self && self->state == OPERATIONAL && self->peer.is_valid() && self->peer->get_status() == StreamPeerTCP::STATUS_CONNECTED;
}

bool RAHMCPServer::replay_available() {
	// Without the launcher's secret no reply could ever be accepted: the replay sandbox counts as unavailable.
	return _connected() && !active_server->launcher_secret.is_empty();
}

bool RAHMCPServer::send_private(const Dictionary &p_line) {
	if (!_connected()) {
		return false;
	}
	active_server->_send(p_line);
	return active_server->peer.is_valid();
}

bool RAHMCPServer::send_call_deadline(int p_seconds) {
	RAHMCPServer *self = active_server;
	if (!_connected()) {
		return false;
	}
	const Variant id = self->has_current_call ? self->current_call_id : (self->deferred_reply ? self->deferred_id : Variant());
	if (id.get_type() != Variant::STRING && id.get_type() != Variant::INT && id.get_type() != Variant::FLOAT) {
		return false;
	}
	Dictionary line;
	line["rah_call_deadline"] = normalize_id(id);
	line["seconds"] = CLAMP(p_seconds, 5, 600);
	self->_send(line);
	return self->peer.is_valid();
}

bool RAHMCPServer::take_replay_reply(uint64_t p_id, Dictionary &r_reply) {
	RAHMCPServer *self = active_server;
	if (!self || !self->replay_replies.has(p_id)) {
		return false;
	}
	r_reply = self->replay_replies[p_id];
	self->replay_replies.erase(p_id);
	return true;
}

Dictionary RAHMCPServer::query_bridge() {
	RAHMCPServer *self = active_server;
	if (!self || self->state != OPERATIONAL || self->peer.is_null()) { return Dictionary(); }
	self->bridge_sequence++;
	self->bridge_reply.clear();
	Dictionary query;
	query["rah_bridge_query"] = int64_t(self->bridge_sequence);
	self->_send(query);
	const uint64_t deadline = OS::get_singleton()->get_ticks_msec() + 3000;
	while (self->peer.is_valid() && OS::get_singleton()->get_ticks_msec() < deadline) {
		self->_flush_output();
		self->peer->poll();
		if (self->peer->get_status() != StreamPeerTCP::STATUS_CONNECTED) { break; }
		self->_read_input(); // Queue MCP requests, never dispatch recursively.
		if (!self->bridge_reply.is_empty()) { return self->bridge_reply.duplicate(); }
		OS::get_singleton()->delay_usec(1000);
	}
	return Dictionary();
}

void RAHMCPServer::_handle_line(const String &p_line, int p_bytes) {
	Ref<JSON> json;
	json.instantiate();
	const Error err = json->parse(p_line);
	if (state == HANDSHAKE) {
		bool ok = false;
		if (err == OK && json->get_data().get_type() == Variant::DICTIONARY) {
			const Dictionary d = json->get_data();
			if (d.get("rah_token", Variant()).get_type() == Variant::STRING) {
				ok = constant_time_equals(d["rah_token"], token) && (launcher_secret.is_empty() || private_line_authentic(d, launcher_secret));
			}
		}
		if (!ok) {
			_drop_peer();
			return;
		}
		state = WAIT_INITIALIZE;
		Dictionary reply;
		reply["rah_ok"] = true;
		_send(reply);
		return;
	}
	if (err != OK) {
		_send_error(Variant(), -32700, "parse error: " + json->get_error_message());
		return;
	}
	const Variant data = json->get_data();
	if (data.get_type() != Variant::DICTIONARY) {
		_send_error(Variant(), -32600, data.get_type() == Variant::ARRAY ? "batch requests are not supported" : "a message must be a JSON object");
		return;
	}
	const Dictionary msg = data;
	if (msg.has("rah_bridge_reply") || msg.has("rah_bridge_query")) {
		if (launcher_secret.is_empty() || private_line_authentic(msg, launcher_secret)) {
			if (_bridge_reply(msg, bridge_sequence)) { bridge_reply = msg; }
			return;
		}
	}
	// The launcher's private replay lines are never JSON-RPC and never dispatched. Only a line that carries this
	// session's launcher secret is one; anything else with those keys (a client forging a reply through the relay) is
	// handled as an ordinary message below, which JSON-RPC refuses, and never reaches the replay reply buffer.
	if (msg.has("rah_replay_reply") || msg.has("rah_replay_request") || msg.has("rah_replay_cancel") || msg.has("rah_call_deadline")) {
		if (private_line_authentic(msg, launcher_secret)) {
			Dictionary line = msg.duplicate();
			line.erase("rah_secret");
			_replay_reply(line);
			return;
		}
	}
	const Variant raw_id = msg.get("id", Variant());
	const bool numeric_id = raw_id.get_type() == Variant::INT || raw_id.get_type() == Variant::FLOAT;
	String id_error;
	if (msg.has("id") && (!valid_id(raw_id) || (numeric_id && !safe_numeric_id_in_line(p_line)))) {
		id_error = numeric_id ? String("numeric ids must be integers within ") + String::chr(0x00b1) + "2^53; use string ids" : "request id must be a string or an integer";
	}
	if (requests.size() >= MAX_REQUESTS || uint64_t(p_bytes) > MAX_REQUEST_BYTES - request_bytes) {
		if (!id_error.is_empty()) {
			_send_error(Variant(), -32600, id_error);
		} else if (msg.has("id")) {
			_send_error(msg["id"], -32000, "server busy");
		}
		return;
	}
	Pending pending;
	pending.request = msg;
	pending.id_error = id_error;
	pending.queued_msec = OS::get_singleton()->get_ticks_msec();
	pending.bytes = p_bytes;
	requests.push_back(pending);
	request_bytes += p_bytes;
}

void RAHMCPServer::_handle_request(const Dictionary &p_msg) {
	const bool is_request = p_msg.has("id");
	const Variant id = p_msg.get("id", Variant());
	if (p_msg.get("jsonrpc", Variant()).get_type() != Variant::STRING ||
			String(p_msg["jsonrpc"]) != "2.0" || p_msg.get("method", Variant()).get_type() != Variant::STRING) {
		if (is_request) {
			_send_error(id, -32600, "invalid request");
		}
		return;
	}
	const String method = p_msg["method"];
	const bool known = method == "initialize" || method == "ping" || method == "tools/list" ||
			method == "tools/call" || method == "notifications/initialized" || method == "rah/shutdown";
	if (known && p_msg.has("params") && p_msg["params"].get_type() != Variant::DICTIONARY) {
		if (is_request) {
			_send_error(id, -32602, "params must be an object");
		}
		return;
	}
	const Dictionary params = p_msg.get("params", Dictionary());
	if (!is_request) {
		if (method == "notifications/initialized" && state == WAIT_INITIALIZED) {
			state = OPERATIONAL;
			RAHRegistry *reg = RAHRegistry::get_singleton();
			seen_registry_revision = reg ? reg->get_revision() : 0;
		} else if (method == "rah/shutdown") {
			quit_requested = true;
		}
		return;
	}
	if (method == "initialize") {
		if (state != WAIT_INITIALIZE) {
			_send_error(id, -32600, "initialize is accepted once per connection");
			return;
		}
		const Variant info = params.get("clientInfo", Variant());
		if (params.get("protocolVersion", Variant()).get_type() != Variant::STRING ||
				params.get("capabilities", Variant()).get_type() != Variant::DICTIONARY ||
				info.get_type() != Variant::DICTIONARY ||
				Dictionary(info).get("name", Variant()).get_type() != Variant::STRING) {
			_send_error(id, -32602, "initialize requires string protocolVersion, object capabilities and object clientInfo with a string name");
			return;
		}
		state = WAIT_INITIALIZED;
		_send_result(id, _initialize(params));
		return;
	}
	if (method == "ping") {
		_send_result(id, Dictionary());
		return;
	}
	if (state != OPERATIONAL) {
		_send_error(id, -32600, "the server is not operational; send initialize and notifications/initialized first");
		return;
	}
	if (method == "tools/list" || method == "tools/call") {
		RAHRegistry *reg = RAHRegistry::get_singleton();
		if (!reg) {
			_send_error(id, -32603, "the tool registry is not available");
			return;
		}
		if (method == "tools/list") {
			Dictionary result;
			result["tools"] = reg->get_mcp_tool_list();
			_send_result(id, result);
			return;
		}
		bool sent = false;
		const Dictionary result = _tools_call(id, params, sent);
		if (!sent) {
			_send_result(id, result);
		}
		return;
	}
	_send_error(id, -32601, "method not found: " + method);
}

Dictionary RAHMCPServer::_initialize(const Dictionary &p_params) {
	const String requested = p_params.get("protocolVersion", "");
	negotiated_version = PROTOCOL_VERSION;
	for (const char *v : SUPPORTED_VERSIONS) {
		if (requested == v) {
			negotiated_version = requested;
			break;
		}
	}
	Dictionary tools_cap;
	tools_cap["listChanged"] = true;
	Dictionary caps;
	caps["tools"] = tools_cap;
	Dictionary server_info;
	server_info["name"] = "rah";
	server_info["title"] = "Redot Application Harness";
	server_info["version"] = RAH_VERSION;

	Dictionary result;
	result["protocolVersion"] = negotiated_version;
	result["capabilities"] = caps;
	result["serverInfo"] = server_info;
	result["instructions"] = "This is a Redot Application Harness (RAH) sandbox: the real Redot editor, working on its own copy of the project. "
							 "Call host_info first. Tool argument errors name the field at fault; tool errors carry the engine's own messages and log.";
	return result;
}

// Only a final upgrade probe may ask project plugins about unsaved work.
// Snapshot IDs and paths because a plugin can change the editor during a callback.
static bool plugins_allow_upgrade() {
	if (!EditorNode::get_singleton()) { return false; }
	EditorData &data = EditorNode::get_editor_data();
	Vector<ObjectID> plugins;
	for (int i = 0; i < data.get_editor_plugin_count(); i++) {
		plugins.push_back(data.get_editor_plugin(i)->get_instance_id());
	}
	Vector<String> paths;
	for (int i = 0; i < data.get_edited_scene_count(); i++) {
		Node *root = data.get_edited_scene_root(i);
		if (root && !root->get_scene_file_path().is_empty()) { paths.push_back(root->get_scene_file_path()); }
	}
	paths.push_back(String()); // Global quit check after the per-scene checks.
	// A failed hook can return an empty string even with error printing muted.
	// Observe the callback directly and leave visible diagnostics for host_info.
	bool allowed = true;
	ErrorHandlerList handler;
	handler.userdata = &allowed;
	handler.errfunc = [](void *p_data, const char *, const char *, int, const char *, const char *, bool, ErrorHandlerType p_type) {
		if (Thread::is_main_thread() && p_type != ERR_HANDLER_WARNING) { *static_cast<bool *>(p_data) = false; }
	};
	add_error_handler(&handler);
	for (const String &path : paths) {
		for (ObjectID id : plugins) {
			EditorPlugin *plugin = Object::cast_to<EditorPlugin>(ObjectDB::get_instance(id));
			if (!plugin || !plugin->get_unsaved_status(path).is_empty() || !allowed) {
				allowed = false;
				break;
			}
		}
		if (!allowed) { break; }
	}
	remove_error_handler(&handler);
	EditorFileSystem *fs = EditorFileSystem::get_singleton();
	return allowed && fs && !fs->is_scanning() && !fs->is_importing();
}

Dictionary RAHMCPServer::_tools_call(const Variant &p_id, const Dictionary &p_params, bool &r_sent) {
	r_sent = false;
	RAHRegistry *reg = RAHRegistry::get_singleton();
	if (p_params.get("name", Variant()).get_type() != Variant::STRING) {
		_send_error(p_id, -32602, "tools/call needs a tool name");
		r_sent = true;
		return Dictionary();
	}
	const Variant meta = p_params.get("_meta", Variant());
	const Variant given = meta.get_type() == Variant::DICTIONARY ? Dictionary(meta).get("rah/upgrade", Variant()) : Variant();
	const bool upgrade = !upgrade_token.is_empty() && requests.is_empty() && String(p_params["name"]) == "host_info" &&
			given.get_type() == Variant::STRING && constant_time_equals(given, upgrade_token);
	const bool allowed = upgrade && !reg->has_deferred() && reg->check_project_switch().is_empty() && plugins_allow_upgrade();
	current_call_id = p_id;
	has_current_call = true;
	const Dictionary call = reg->call_tool(p_params["name"], p_params.get("arguments", Dictionary()));
	has_current_call = false;
	current_call_id = Variant();
	if (bool(call.get("deferred", false))) {
		deferred_id = p_id;
		deferred_reply = true;
		r_sent = true;
		return Dictionary();
	}
	// Recheck native state after the hooks. Set readiness before serializing
	// so both text and structured content reflect a veto.
	if (upgrade && bool(call.get("ok", false))) {
		Dictionary info = call["result"];
		if (!allowed || !requests.is_empty()) { info["upgrade_ready"] = false; }
		hold_for_upgrade = bool(info.get("upgrade_ready", false));
	}
	Dictionary result = _tool_result(p_id, call, r_sent);
	if (hold_for_upgrade) {
		Dictionary reply_meta = result["_meta"];
		reply_meta["rah/upgrade_held"] = true;
	}
	return result;
}

Dictionary RAHMCPServer::_tool_result(const Variant &p_id, const Dictionary &call, bool &r_sent) {
	if (bool(call.get("protocol_error", false))) {
		_send_error(p_id, -32602, call.get("error", "invalid params"));
		r_sent = true;
		return Dictionary();
	}

	const Array log = call.get("log", Array());
	const Array late_log = call.get("late_log", Array());
	Dictionary meta;
	meta["rah/log"] = log;
	if (call.has("mode_required")) { meta["rah/mode_required"] = call["mode_required"]; }
	if (call.has("log_scope")) { meta["rah/log_scope"] = call["log_scope"]; }
	if (!late_log.is_empty()) {
		meta["rah/late_log"] = late_log;
	}

	for (const String &key : { String("notices"), String("recommendations") }) {
		if (call.has(key)) { meta["rah/" + key] = call[key]; }
	}
	Dictionary result;
	Array content;
	Dictionary text;
	text["type"] = "text";
	if (bool(call.get("ok", false))) {
		const Variant value = call.get("result", Variant());
		Dictionary structured;
		if (value.get_type() == Variant::DICTIONARY) {
			structured = Dictionary(value).duplicate();
		} else {
			structured["value"] = value;
		}
		for (const String &key : { String("notices"), String("recommendations") }) { if (call.has(key) && !structured.has(key)) { structured[key] = call[key]; } }
		text["text"] = JSON::stringify(structured, "", false);
		result["structuredContent"] = structured;
		result["isError"] = false;
	} else {
		String message = call.get("error", "tool error");
		if (call.has("details")) {
			message += "\ndetails: " + JSON::stringify(call["details"], "", false);
		}
		if (!log.is_empty()) {
			message += "\nlog:\n" + log_to_text(log);
		}
		for (const String &key : { String("notices"), String("recommendations") }) { if (call.has(key)) { message += "\n" + key + ": " + JSON::stringify(call[key], "", false); } }
		text["text"] = message;
		result["isError"] = true;
	}
	content.push_back(text);
	result["content"] = content;
	result["_meta"] = meta;
	return result;
}
