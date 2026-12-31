/**************************************************************************/
/*  rah_mcp_server.h                                                      */
/**************************************************************************/
/*  Redot Application Harness (RAH). MIT License. See LICENSE.            */
/**************************************************************************/

#pragma once

#include "core/io/stream_peer_tcp.h"
#include "core/io/tcp_server.h"
#include "core/templates/hash_map.h"
#include "core/templates/list.h"
#include "core/variant/dictionary.h"

// MCP over a local socket (design, sections 5 and 7). The launcher connects, proves it
// knows the session token, and then relays newline-delimited JSON-RPC between the agent's
// MCP client and this server.
//
// M0 simplification: the socket is polled on the main thread once per frame, so every
// call (including ping) waits for the frame. A dedicated I/O thread comes later.
class RAHMCPServer {
	friend struct RAHMCPServerTestAccess; // tests/test_rah_mcp_server.h

public:
	static constexpr const char *PROTOCOL_VERSION = "2025-11-25";

private:
	static RAHMCPServer *active_server;
	uint64_t bridge_sequence = 0;
	Dictionary bridge_reply;
	void _read_input();
	void _notify_tools_changed();
	static bool _bridge_reply(const Dictionary &p_message, uint64_t p_sequence);
	// Launcher replies to replay requests (M6D-D4), by request id, until the adapters take them.
	HashMap<uint64_t, Dictionary> replay_replies;
	bool _replay_reply(const Dictionary &p_message);
	// The per-session secret the launcher puts into RAH_LAUNCHER_SECRET and into every private line it sends. Read once
	// and removed from this process's environment, so nothing the sandbox runs later can read it.
	String launcher_secret;
	String upgrade_token;
	bool hold_for_upgrade = false;
	static String _take_launcher_secret();
	static bool _connected();
	// The JSON-RPC id of the tools/call being dispatched, for rah_call_deadline (M6D-D7).
	Variant current_call_id;
	bool has_current_call = false;
	Ref<TCPServer> server;
	Ref<StreamPeerTCP> peer;
	String token;
	enum ConnectionState {
		HANDSHAKE,
		WAIT_INITIALIZE,
		WAIT_INITIALIZED,
		OPERATIONAL,
	};
	ConnectionState state = HANDSHAKE;
	uint64_t connected_msec = 0;
	String negotiated_version;
	PackedByteArray buffer; // Only the current, size-checked line.
	uint8_t input_chunk[16384];
	int input_size = 0;
	int input_offset = 0;
	List<CharString> outbound;
	uint64_t outbound_bytes = 0;
	int outbound_offset = 0;
	uint64_t last_drain_msec = 0;
	uint64_t seen_registry_revision = 0;

	struct Pending {
		Variant request;
		String id_error;
		uint64_t queued_msec = 0;
		int bytes = 0;
	};
	List<Pending> requests;
	uint64_t request_bytes = 0;

	bool quit_requested = false;
	bool deferred_reply = false;
	// Set while poll runs. Editor operations that show progress iterate the main loop
	// (export, import); a nested poll services the transport but never dispatches.
	bool polling = false;
	// How long queued replies may sit unwritten before the client counts as stalled.
	uint64_t write_timeout_msec = 30 * 1000;
	Variant deferred_id;

	void _drop_peer();
	void _send(const Dictionary &p_message);
	void _flush_output(bool p_enforce_deadline = true);
	void _credit_blocked_time(uint64_t p_msec);
	void _service_transport();
	void _drain_requests(bool p_ready, int &r_budget);
	void _send_result(const Variant &p_id, const Variant &p_result);
	void _send_error(const Variant &p_id, int p_code, const String &p_message);
	void _handle_line(const String &p_line, int p_bytes);
	void _handle_request(const Dictionary &p_msg);
	Dictionary _initialize(const Dictionary &p_params);
	Dictionary _tools_call(const Variant &p_id, const Dictionary &p_params, bool &r_sent);
	Dictionary _tool_result(const Variant &p_id, const Dictionary &p_call, bool &r_sent);

public:
	// True only when p_secret is set and p_message carries "rah_secret" equal to it (constant-time comparison). A private
	// launcher line without it is never accepted as one: it is handled as ordinary JSON-RPC and refused there.
	static bool private_line_authentic(const Dictionary &p_message, const String &p_secret);
	static Dictionary query_bridge();
	// Private launcher lines (verified adapters). Each is false when no launcher is connected and operational;
	// replay_available is also false without a launcher secret, since no reply could be accepted.
	static bool replay_available();
	// Sends one {"rah_replay_request": ...} or {"rah_replay_cancel": ...} line.
	static bool send_private(const Dictionary &p_line);
	// {"rah_call_deadline": <id of the call being dispatched>, "seconds": n}: the launcher may only shorten its deadline.
	static bool send_call_deadline(int p_seconds);
	// Hands out (and forgets) the launcher's {"rah_replay_reply": id, "status", "exit_code"} line for p_id.
	static bool take_replay_reply(uint64_t p_id, Dictionary &r_reply);
	// True while a server is listening for a launcher (the editor is a sandbox, not a person's editor).
	static bool is_active() { return active_server != nullptr; }
	Error start(int p_port, const String &p_token);
	void stop();
	void poll(bool p_ready);
	bool is_quit_requested() const { return quit_requested; }
	bool is_listening() const { return server.is_valid() && server->is_listening(); }
};
