/**************************************************************************/
/*  test_rah_mcp_server.h                                                 */
/**************************************************************************/
/*  Redot Application Harness (RAH). MIT License. See LICENSE.            */
/**************************************************************************/

#pragma once

#include "tests/test_macros.h"

#include "../rah_mcp_server.h"
#include "../rah_registry.h"
#include "core/config/project_settings.h"

#include "core/io/json.h"
#include "core/os/os.h"

#include <initializer_list>

// Exercise the real queue, dispatcher and serialized output without opening sockets.
struct RAHMCPServerTestAccess {
	static Dictionary result(RAHMCPServer &p_server, const Dictionary &p_call) { bool sent = false; return p_server._tool_result(1, p_call, sent); }
	static void notify(RAHMCPServer &p_server) { p_server._notify_tools_changed(); }
	static Dictionary discovered(const RAHMCPServer &p_server) { return p_server.bridge_reply; }
	static void sequence(RAHMCPServer &p_server, uint64_t p_sequence) { p_server.bridge_sequence = p_sequence; p_server.state = RAHMCPServer::OPERATIONAL; }
	static bool bridge(const Dictionary &p_message, uint64_t p_sequence) { return RAHMCPServer::_bridge_reply(p_message, p_sequence); }
	static void attach(RAHMCPServer &p_server) {
		p_server._drop_peer();
		p_server.peer.instantiate();
		p_server.token = "0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef";
	}

	static void feed(RAHMCPServer &p_server, const String &p_line) {
		p_server._handle_line(p_line, p_line.utf8().length());
	}

	static void drain(RAHMCPServer &p_server, bool p_ready = true) {
		int budget = 128;
		p_server._drain_requests(p_ready, budget);
	}

	static Array replies(RAHMCPServer &p_server) {
		Array result;
		for (const CharString &line : p_server.outbound) {
			result.push_back(JSON::parse_string(String::utf8(line.get_data(), line.length())));
		}
		p_server.outbound.clear();
		p_server.outbound_bytes = 0;
		p_server.outbound_offset = 0;
		return result;
	}

	static bool operational(const RAHMCPServer &p_server) { return p_server.state == RAHMCPServer::OPERATIONAL; }
	static Variant pending_id(const RAHMCPServer &p_server) { return p_server.deferred_id; }
	static String version(const RAHMCPServer &p_server) { return p_server.negotiated_version; }
	static int queued(const RAHMCPServer &p_server) { return p_server.requests.size(); }
	static void age_front(RAHMCPServer &p_server, uint64_t p_age) { p_server.requests.front()->get().queued_msec = OS::get_singleton()->get_ticks_msec() - p_age; }
	static bool attached(const RAHMCPServer &p_server) { return p_server.peer.is_valid(); }
	static void reset(RAHMCPServer &p_server) { p_server._drop_peer(); }
	static void set_polling(RAHMCPServer &p_server, bool p_polling) { p_server.polling = p_polling; }
	static bool polling(const RAHMCPServer &p_server) { return p_server.polling; }
	static int listen(RAHMCPServer &p_server) {
		p_server.token = "0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef";
		p_server.server.instantiate();
		REQUIRE(p_server.server->listen(0, IPAddress("127.0.0.1")) == OK);
		return p_server.server->get_local_port();
	}
	static void set_write_timeout(RAHMCPServer &p_server, uint64_t p_msec) { p_server.write_timeout_msec = p_msec; }
	static void set_launcher_secret(RAHMCPServer &p_server, const String &p_secret) { p_server.launcher_secret = p_secret; }
	static int replay_reply_count(const RAHMCPServer &p_server) { return p_server.replay_replies.size(); }
	static Dictionary replay_reply(const RAHMCPServer &p_server, uint64_t p_id) { return p_server.replay_replies.has(p_id) ? p_server.replay_replies[p_id] : Dictionary(); }
};

namespace TestRAHMCPServer {

class BusyHandler : public Object {
public:
	int calls = 0;
	Dictionary invoke(const Dictionary &p_arguments) {
		calls++;
		return Dictionary();
	}
};

class PendingRun : public Object {
public:
	RAHRegistry *registry = nullptr;
	Dictionary run(const Dictionary &p_args) {
		if (registry->has_deferred()) {
			Dictionary details;
			details["code"] = "busy";
			return registry->make_error("run pending", details);
		}
		registry->defer_completion(callable_mp(this, &PendingRun::complete));
		return Dictionary();
	}
	Dictionary stop(const Dictionary &p_args) { return Dictionary(); }
	Dictionary complete() { return Dictionary(); }
};

void connect(RAHMCPServer &p_server) {
	RAHMCPServerTestAccess::attach(p_server);
	RAHMCPServerTestAccess::feed(p_server, "{\"rah_token\":\"0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef\"}");
	const Array replies = RAHMCPServerTestAccess::replies(p_server);
	REQUIRE(replies.size() == 1);
	CHECK(bool(Dictionary(replies[0])["rah_ok"]));
}

Array send(RAHMCPServer &p_server, const String &p_line, bool p_ready = true) {
	RAHMCPServerTestAccess::feed(p_server, p_line);
	RAHMCPServerTestAccess::drain(p_server, p_ready);
	return RAHMCPServerTestAccess::replies(p_server);
}

String initialize_line(const String &p_version = RAHMCPServer::PROTOCOL_VERSION) {
	Dictionary client;
	client["name"] = "test";
	Dictionary params;
	params["protocolVersion"] = p_version;
	params["capabilities"] = Dictionary();
	params["clientInfo"] = client;
	Dictionary message;
	message["jsonrpc"] = "2.0";
	message["id"] = 1;
	message["method"] = "initialize";
	message["params"] = params;
	return JSON::stringify(message);
}

void check_error(const Array &p_replies, int p_code) {
	REQUIRE(p_replies.size() == 1);
	const Dictionary error = Dictionary(p_replies[0])["error"];
	CHECK(int(error["code"]) == p_code);
}

TEST_CASE("[RAH] MCP emits tools list_changed for add-on group transitions") {
	struct PluginSetting {
		Variant previous = ProjectSettings::get_singleton()->get_setting("editor_plugins/enabled", Variant());
		PluginSetting() { ProjectSettings::get_singleton()->set_setting("editor_plugins/enabled", PackedStringArray{ "res://addons/rah_notification_test/plugin.cfg" }); }
		~PluginSetting() { ProjectSettings::get_singleton()->set_setting("editor_plugins/enabled", previous); }
	} plugins;
	RAHRegistry registry;
	BusyHandler handler;
	Dictionary descriptor;
	descriptor["name"] = "rah_notification_test_echo";
	descriptor["addon_id"] = "rah_notification_test";
	descriptor["description"] = "Notification test.";
	REQUIRE(registry.register_tool(descriptor, callable_mp(&handler, &BusyHandler::invoke)) == OK);
	RAHMCPServer server;
	connect(server);
	send(server, initialize_line());
	send(server, "{\"jsonrpc\":\"2.0\",\"method\":\"notifications/initialized\"}");
	RAHMCPServerTestAccess::notify(server);
	RAHMCPServerTestAccess::replies(server); // Registration's initial revision.
	for (bool enabled : { true, false }) {
		REQUIRE_FALSE(RAHRegistry::is_error(registry.set_addons_enabled(Array{ "rah_notification_test" }, enabled)));
		RAHMCPServerTestAccess::notify(server);
		const Array notes = RAHMCPServerTestAccess::replies(server);
		REQUIRE(notes.size() == 1);
		CHECK(Dictionary(notes[0])["method"] == Variant("notifications/tools/list_changed"));
		CHECK_FALSE(Dictionary(notes[0]).has("id"));
		RAHMCPServerTestAccess::notify(server);
		CHECK(RAHMCPServerTestAccess::replies(server).is_empty());
	}
}

TEST_CASE("[RAH] MCP requires the handshake and initialization notification in order") {
	RAHMCPServer server;
	RAHMCPServerTestAccess::attach(server);
	RAHMCPServerTestAccess::feed(server, "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"ping\"}");
	CHECK_FALSE(RAHMCPServerTestAccess::attached(server));
	connect(server);
	const Array ping = send(server, "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"ping\"}");
	REQUIRE(ping.size() == 1);
	CHECK(Dictionary(ping[0]).has("result"));
	check_error(send(server, "{\"jsonrpc\":\"2.0\",\"id\":2,\"method\":\"tools/list\"}"), -32600);
	CHECK(send(server, "{\"jsonrpc\":\"2.0\",\"method\":\"notifications/initialized\"}").is_empty());
	CHECK_FALSE(RAHMCPServerTestAccess::operational(server));
	const Array initialized = send(server, initialize_line());
	REQUIRE(initialized.size() == 1);
	CHECK(Dictionary(initialized[0]).has("result"));
	check_error(send(server, "{\"jsonrpc\":\"2.0\",\"id\":3,\"method\":\"tools/list\"}"), -32600);
	check_error(send(server, initialize_line()), -32600);
	CHECK(send(server, "{\"jsonrpc\":\"2.0\",\"method\":\"notifications/initialized\",\"params\":null}").is_empty());
	CHECK_FALSE(RAHMCPServerTestAccess::operational(server));
	CHECK(send(server, "{\"jsonrpc\":\"2.0\",\"method\":\"notifications/initialized\"}").is_empty());
	CHECK(RAHMCPServerTestAccess::operational(server));
	RAHMCPServerTestAccess::feed(server, "{\"jsonrpc\":\"2.0\",\"id\":4,\"method\":\"ping\"}");
	RAHMCPServerTestAccess::reset(server);
	CHECK(RAHMCPServerTestAccess::version(server).is_empty());
	CHECK(RAHMCPServerTestAccess::queued(server) == 0);
	CHECK(RAHMCPServerTestAccess::replies(server).is_empty());
	connect(server);
	check_error(send(server, "{\"jsonrpc\":\"2.0\",\"id\":5,\"method\":\"tools/list\"}"), -32600);
}

TEST_CASE("[RAH] MCP validates initialize and known method params before conversion") {
	RAHMCPServer server;
	connect(server);
	for (const char *params : { "null", "[]", "1", "{}", "{\"protocolVersion\":1,\"capabilities\":{},\"clientInfo\":{\"name\":\"test\"}}", "{\"protocolVersion\":\"2025-11-25\",\"capabilities\":[],\"clientInfo\":{\"name\":\"test\"}}", "{\"protocolVersion\":\"2025-11-25\",\"capabilities\":{},\"clientInfo\":{\"name\":1}}" }) {
		check_error(send(server, String("{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"initialize\",\"params\":") + params + "}"), -32602);
	}
	check_error(send(server, "{\"jsonrpc\":\"2.0\",\"id\":2,\"method\":\"ping\",\"params\":[]}"), -32602);
	check_error(send(server, "{\"jsonrpc\":\"2.0\",\"id\":3}"), -32600);
	CHECK(send(server, "{}").is_empty());
}

TEST_CASE("[RAH] MCP only negotiates the two supported batch-free versions") {
	for (const char *version : { "2025-11-25", "2025-06-18", "2025-03-26", "2024-11-05", "future" }) {
		RAHMCPServer server;
		connect(server);
		const Array replies = send(server, initialize_line(version));
		REQUIRE(replies.size() == 1);
		const Dictionary result = Dictionary(replies[0])["result"];
		CHECK(String(result["protocolVersion"]) == (String(version) == "2025-06-18" ? "2025-06-18" : "2025-11-25"));
		check_error(send(server, "[]"), -32600);
	}
}

TEST_CASE("[RAH] MCP rejects invalid and rounded numeric ids and preserves valid ids") {
	RAHMCPServer server;
	connect(server);
	for (const char *id : { "true", "null", "[]", "{}", "1.5", "1e20", "9007199254740992", "9007199254740993", "-9007199254740992", "9007199254740990.5", "1.00000000000000001" }) {
		const Array replies = send(server, String("{\"jsonrpc\":\"2.0\",\"method\":\"ping\",\"id\":") + id + "}");
		check_error(replies, -32600);
		REQUIRE(replies.size() == 1);
		CHECK(Dictionary(replies[0])["id"].get_type() == Variant::NIL);
	}
	for (const char *id : { "0", "-1", "1.0", "1e3", "9007199254740991", "-9007199254740991", "\"string-id\"" }) {
		const Array replies = send(server, String("{\"jsonrpc\":\"2.0\",\"method\":\"ping\",\"id\":") + id + "}");
		REQUIRE(replies.size() == 1);
		CHECK(Dictionary(replies[0]).has("result"));
		CHECK(Dictionary(replies[0])["id"] == JSON::parse_string(id));
	}
}

TEST_CASE("[RAH] MCP keeps readiness work in FIFO order and bounds queued requests") {
	RAHMCPServer server;
	connect(server);
	send(server, initialize_line());
	send(server, "{\"jsonrpc\":\"2.0\",\"method\":\"notifications/initialized\"}");
	CHECK(send(server, "{\"jsonrpc\":\"2.0\",\"id\":10,\"method\":\"tools/list\"}", false).is_empty());
	CHECK(send(server, "{\"jsonrpc\":\"2.0\",\"id\":11,\"method\":\"ping\"}", false).is_empty());
	RAHMCPServerTestAccess::feed(server, "{\"jsonrpc\":\"2.0\",\"id\":12,\"method\":\"ping\"}");
	RAHMCPServerTestAccess::drain(server);
	const Array replies = RAHMCPServerTestAccess::replies(server);
	REQUIRE(replies.size() == 3);
	CHECK(int(Dictionary(replies[0])["id"]) == 10);
	CHECK(int(Dictionary(replies[1])["id"]) == 11);
	CHECK(int(Dictionary(replies[2])["id"]) == 12);
	for (int i = 0; i < 1024; i++) {
		RAHMCPServerTestAccess::feed(server, "{\"jsonrpc\":\"2.0\",\"id\":20,\"method\":\"ping\"}");
	}
	CHECK(RAHMCPServerTestAccess::queued(server) == 1024);
	RAHMCPServerTestAccess::feed(server, "{\"jsonrpc\":\"2.0\",\"id\":21,\"method\":\"ping\"}");
	check_error(RAHMCPServerTestAccess::replies(server), -32000);
	CHECK(RAHMCPServerTestAccess::queued(server) == 1024);
}

TEST_CASE("[RAH] Writes time out as busy tool errors after 30 seconds of filesystem activity") {
	RAHRegistry registry;
	BusyHandler handler;
	Dictionary descriptor;
	descriptor["name"] = "busy_write";
	descriptor["description"] = "A write with no read-only annotation.";
	REQUIRE(registry.register_core_tool(descriptor, callable_mp(&handler, &BusyHandler::invoke)) == OK);
	RAHMCPServer server;
	connect(server);
	send(server, initialize_line());
	send(server, "{\"jsonrpc\":\"2.0\",\"method\":\"notifications/initialized\"}");
	CHECK(send(server, "{\"jsonrpc\":\"2.0\",\"id\":20,\"method\":\"tools/call\",\"params\":{\"name\":\"busy_write\",\"arguments\":{}}}", false).is_empty());
	REQUIRE(RAHMCPServerTestAccess::queued(server) == 1);
	RAHMCPServerTestAccess::age_front(server, 29000);
	RAHMCPServerTestAccess::drain(server, false);
	CHECK(RAHMCPServerTestAccess::replies(server).is_empty());
	RAHMCPServerTestAccess::age_front(server, 30001);
	RAHMCPServerTestAccess::drain(server, false);
	const Array replies = RAHMCPServerTestAccess::replies(server);
	REQUIRE(replies.size() == 1);
	const Dictionary result = Dictionary(replies[0])["result"];
	CHECK(bool(result["isError"]));
	CHECK(String(Dictionary(Array(result["content"])[0])["text"]).contains("\"code\":\"busy\""));
	CHECK(Dictionary(result["_meta"]).has("rah/log"));
	CHECK(handler.calls == 0);
	CHECK(RAHMCPServerTestAccess::queued(server) == 0);
}

TEST_CASE("[RAH] Run controls bypass queued calls without replacing the pending reply") {
	RAHRegistry registry;
	PendingRun handler;
	handler.registry = &registry;
	Dictionary descriptor;
	descriptor["name"] = "game_run";
	descriptor["description"] = "Pending run test.";
	REQUIRE(registry.register_core_tool(descriptor, callable_mp(&handler, &PendingRun::run)) == OK);
	descriptor["name"] = "game_stop";
	REQUIRE(registry.register_core_tool(descriptor, callable_mp(&handler, &PendingRun::stop)) == OK);
	RAHMCPServer server;
	connect(server);
	send(server, initialize_line());
	send(server, "{\"jsonrpc\":\"2.0\",\"method\":\"notifications/initialized\"}");
	CHECK(send(server, "{\"jsonrpc\":\"2.0\",\"id\":10,\"method\":\"tools/call\",\"params\":{\"name\":\"game_run\"}}").is_empty());
	CHECK(send(server, "{\"jsonrpc\":\"2.0\",\"id\":11,\"method\":\"tools/list\"}").is_empty());
	CHECK(send(server, "{\"jsonrpc\":\"2.0\",\"id\":12,\"method\":\"tools/call\",\"params\":{\"name\":\"game_run\"}}").is_empty());
	const Array stopped = send(server, "{\"jsonrpc\":\"2.0\",\"id\":13,\"method\":\"tools/call\",\"params\":{\"name\":\"game_stop\"}}");
	REQUIRE(stopped.size() == 1);
	CHECK(int(Dictionary(stopped[0])["id"]) == 13);
	CHECK(int(RAHMCPServerTestAccess::pending_id(server)) == 10);
	CHECK(registry.has_deferred());
	CHECK(RAHMCPServerTestAccess::queued(server) == 2);
	CHECK(bool(registry.complete_deferred()["ok"]));
	RAHMCPServerTestAccess::drain(server);
	const Array queued = RAHMCPServerTestAccess::replies(server);
	REQUIRE(queued.size() == 1);
	CHECK(int(Dictionary(queued[0])["id"]) == 11);
	CHECK(int(RAHMCPServerTestAccess::pending_id(server)) == 12);
	CHECK(registry.has_deferred());
}

TEST_CASE("[RAH] Pending runs answer only the explicit allow-list regardless of read-only hints") {
	RAHRegistry registry;
	PendingRun handler;
	handler.registry = &registry;
	BusyHandler reader;
	BusyHandler writer;
	Dictionary descriptor;
	descriptor["name"] = "game_run";
	descriptor["description"] = "Concurrent dispatch test.";
	REQUIRE(registry.register_core_tool(descriptor, callable_mp(&handler, &PendingRun::run)) == OK);
	descriptor["name"] = "write_test";
	REQUIRE(registry.register_core_tool(descriptor, callable_mp(&writer, &BusyHandler::invoke)) == OK);
	Dictionary annotations;
	annotations["readOnlyHint"] = true;
	descriptor["annotations"] = annotations;
	for (const String &name : { "debug_read", "host_info", "game_stop", "log_read", "transaction_list", "handoff_status", "job_status", "job_list", "config_warnings" }) {
		descriptor["name"] = name;
		REQUIRE(registry.register_core_tool(descriptor, callable_mp(&reader, &BusyHandler::invoke)) == OK);
	}
	RAHMCPServer server;
	connect(server);
	send(server, initialize_line());
	send(server, R"({"jsonrpc":"2.0","method":"notifications/initialized"})");
	CHECK(send(server, R"({"jsonrpc":"2.0","id":10,"method":"tools/call","params":{"name":"game_run"}})").is_empty());
	CHECK(send(server, R"({"jsonrpc":"2.0","id":11,"method":"tools/call","params":{"name":"write_test"}})").is_empty());
	CHECK(send(server, R"({"jsonrpc":"2.0","id":15,"method":"tools/call","params":{"name":"config_warnings"}})").is_empty());
	for (const String &name : { "debug_read", "host_info", "game_stop", "log_read", "transaction_list", "handoff_status", "job_status", "job_list" }) {
		const Array replies = send(server, String(R"({"jsonrpc":"2.0","id":12,"method":"tools/call","params":{"name":")") + name + R"("}})");
		REQUIRE(replies.size() == 1);
		CHECK(int(Dictionary(replies[0])["id"]) == 12);
		CHECK_FALSE(bool(Dictionary(Dictionary(replies[0])["result"]).get("isError", false)));
		CHECK(registry.has_deferred());
	}
	const Array ping = send(server, R"({"jsonrpc":"2.0","id":13,"method":"ping","params":null})");
	REQUIRE(ping.size() == 1);
	CHECK(Dictionary(ping[0]).has("error"));
	const Array valid_ping = send(server, R"({"jsonrpc":"2.0","id":14,"method":"ping"})");
	REQUIRE(valid_ping.size() == 1);
	CHECK(Dictionary(valid_ping[0]).has("result"));
	CHECK_FALSE(bool(registry.call_tool("write_test", Dictionary())["ok"]));
	CHECK_FALSE(bool(registry.call_tool("config_warnings", Dictionary())["ok"]));
	CHECK_FALSE(bool(registry.call_tool("game_run", Dictionary())["ok"]));
	CHECK(reader.calls == 8);
	CHECK(writer.calls == 0);
	CHECK(int(RAHMCPServerTestAccess::pending_id(server)) == 10);
	CHECK(RAHMCPServerTestAccess::queued(server) == 2);
	CHECK(bool(registry.complete_deferred()["ok"]));
	RAHMCPServerTestAccess::drain(server);
	CHECK(writer.calls == 1);
	CHECK(reader.calls == 9);
}

TEST_CASE("[RAH] MCP result metadata preserves handler-owned dictionaries and existing fields") {
	RAHMCPServer server;
	Dictionary owned;
	owned["value"] = 7;
	Dictionary notice;
	notice["kind"] = "manifest_missing";
	notice["addon"] = "sample";
	notice["message"] = "Draft a manifest.";
	notice["tool"] = "addons_manifest_draft";
	Dictionary call;
	call["ok"] = true;
	call["result"] = owned;
	call["notices"] = Array{ notice };
	const Dictionary result = RAHMCPServerTestAccess::result(server, call);
	CHECK_FALSE(owned.has("notices"));
	CHECK(Dictionary(result["structuredContent"])["notices"] == call["notices"]);
	CHECK(Dictionary(result["_meta"])["rah/notices"] == call["notices"]);
	owned["notices"] = "legacy field";
	const Dictionary legacy = RAHMCPServerTestAccess::result(server, call);
	CHECK(Dictionary(legacy["structuredContent"])["notices"] == Variant("legacy field"));
	CHECK(owned["notices"] == Variant("legacy field"));
}

} // namespace TestRAHMCPServer

namespace TestRAHBridgeProtocol {
TEST_CASE("[RAH] Bridge replies validate correlation, types, port and token") {
	Dictionary reply;
	reply["rah_bridge_reply"] = 7;
	reply["project_id"] = "project-id";
	reply["found"] = false;
	CHECK(RAHMCPServerTestAccess::bridge(reply, 7));
	CHECK_FALSE(RAHMCPServerTestAccess::bridge(reply, 8));
	reply["found"] = true;
	CHECK_FALSE(RAHMCPServerTestAccess::bridge(reply, 7));
	reply["port"] = 1234;
	reply["token"] = String("a").repeat(64);
	CHECK(RAHMCPServerTestAccess::bridge(reply, 7));
	reply["port"] = 65536;
	CHECK_FALSE(RAHMCPServerTestAccess::bridge(reply, 7));
	reply["port"] = 1.5;
	CHECK_FALSE(RAHMCPServerTestAccess::bridge(reply, 7));
	reply["port"] = "1234";
	CHECK_FALSE(RAHMCPServerTestAccess::bridge(reply, 7));
	reply["port"] = 1234;
	reply["token"] = String("a").repeat(63) + "\n";
	CHECK_FALSE(RAHMCPServerTestAccess::bridge(reply, 7));
	reply["rah_bridge_reply"] = "7";
	CHECK_FALSE(RAHMCPServerTestAccess::bridge(reply, 7));
}
}

namespace TestRAHBridgeWire {
TEST_CASE("[RAH] Bridge reply JSON stays outside the MCP queue") {
	RAHMCPServer server;
	RAHMCPServerTestAccess::attach(server);
	RAHMCPServerTestAccess::sequence(server, 3);
	RAHMCPServerTestAccess::feed(server, "{\"rah_bridge_reply\":2,\"found\":false,\"project_id\":\"id\"}");
	CHECK(RAHMCPServerTestAccess::discovered(server).is_empty());
	RAHMCPServerTestAccess::feed(server, "{\"rah_bridge_reply\":3,\"found\":false,\"project_id\":\"id\"}");
	CHECK_FALSE(RAHMCPServerTestAccess::discovered(server).is_empty());
	CHECK(RAHMCPServerTestAccess::queued(server) == 0);
	CHECK(RAHMCPServerTestAccess::replies(server).is_empty());
	RAHMCPServerTestAccess::reset(server);
}
}

namespace TestRAHMCPPolling {

// Blocks inside a tool call the way an export does: for a while, optionally iterating the
// main loop, which polls the server again.
struct Client;

class BlockingTool : public Object {
public:
	RAHMCPServer *server = nullptr;
	Client *client = nullptr;
	String inject; // Sent by the client once, while the call runs.
	uint64_t block_msec = 0;
	bool iterate = true;
	int nested_polls = 0;
	int queued_at_end = -1;
	Dictionary run(const Dictionary &p_args);
};

struct Client {
	Ref<StreamPeerTCP> peer;
	String pending;
	void write_line(const String &p_text) {
		const CharString line = (p_text + "\n").utf8();
		REQUIRE(peer->put_data((const uint8_t *)line.get_data(), line.length()) == OK);
	}
	// Reads lines until p_count arrived or the deadline passes, pumping the server meanwhile.
	Array read_lines(RAHMCPServer &p_server, int p_count, uint64_t p_msec) {
		Array lines;
		const uint64_t end = OS::get_singleton()->get_ticks_msec() + p_msec;
		while (lines.size() < p_count && OS::get_singleton()->get_ticks_msec() < end) {
			p_server.poll(true);
			peer->poll();
			const int available = peer->get_available_bytes();
			if (available > 0) {
				Vector<uint8_t> bytes;
				bytes.resize(available);
				int got = 0;
				REQUIRE(peer->get_partial_data(bytes.ptrw(), available, got) == OK);
				pending += String::utf8((const char *)bytes.ptr(), got);
			}
			int newline = pending.find("\n");
			while (newline >= 0) {
				lines.push_back(JSON::parse_string(pending.substr(0, newline)));
				pending = pending.substr(newline + 1);
				newline = pending.find("\n");
			}
			OS::get_singleton()->delay_usec(1000);
		}
		return lines;
	}
};

Dictionary BlockingTool::run(const Dictionary &p_args) {
	const uint64_t end = OS::get_singleton()->get_ticks_msec() + block_msec;
	if (!inject.is_empty()) {
		client->write_line(inject);
		inject = String();
	}
	while (OS::get_singleton()->get_ticks_msec() < end) {
		if (iterate) {
			server->poll(true);
			nested_polls++;
		}
		OS::get_singleton()->delay_usec(2000);
	}
	queued_at_end = RAHMCPServerTestAccess::queued(*server);
	return Dictionary();
}

TEST_CASE("[RAH] A nested poll services the transport without dispatching") {
	RAHRegistry registry;
	BlockingTool tool;
	Dictionary descriptor;
	descriptor["name"] = "block";
	descriptor["description"] = "Blocking test tool.";
	REQUIRE(registry.register_core_tool(descriptor, callable_mp(&tool, &BlockingTool::run)) == OK);
	RAHMCPServer server;
	tool.server = &server;
	const int port = RAHMCPServerTestAccess::listen(server);
	Client client;
	tool.client = &client;
	client.peer.instantiate();
	REQUIRE(client.peer->connect_to_host(IPAddress("127.0.0.1"), port) == OK);
	for (uint64_t end = OS::get_singleton()->get_ticks_msec() + 5000; client.peer->get_status() == StreamPeerTCP::STATUS_CONNECTING && OS::get_singleton()->get_ticks_msec() < end;) {
		server.poll(true);
		client.peer->poll();
		OS::get_singleton()->delay_usec(1000);
	}
	REQUIRE(client.peer->get_status() == StreamPeerTCP::STATUS_CONNECTED);
	client.write_line("{\"rah_token\":\"0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef\"}");
	Array lines = client.read_lines(server, 1, 5000);
	REQUIRE(lines.size() == 1);
	CHECK(bool(Dictionary(lines[0])["rah_ok"]));
	client.write_line(TestRAHMCPServer::initialize_line());
	lines = client.read_lines(server, 1, 5000);
	REQUIRE(lines.size() == 1);
	client.write_line("{\"jsonrpc\":\"2.0\",\"method\":\"notifications/initialized\"}");
	lines = client.read_lines(server, 0, 50);
	RAHMCPServerTestAccess::set_write_timeout(server, 300);

	SUBCASE("Queued replies are written while a call blocks and requests keep their order") {
		tool.block_msec = 800; // Well past the shortened write deadline.
		tool.iterate = true;
		// A ping, the blocking call and a second ping arrive together.
		client.write_line("{\"jsonrpc\":\"2.0\",\"id\":2,\"method\":\"ping\"}\n"
						  "{\"jsonrpc\":\"2.0\",\"id\":3,\"method\":\"tools/call\",\"params\":{\"name\":\"block\"}}\n"
						  "{\"jsonrpc\":\"2.0\",\"id\":4,\"method\":\"ping\"}");
		lines = client.read_lines(server, 3, 10000);
		REQUIRE(lines.size() == 3);
		CHECK(int(Dictionary(lines[0])["id"]) == 2);
		CHECK(int(Dictionary(lines[1])["id"]) == 3);
		CHECK(int(Dictionary(lines[2])["id"]) == 4);
		CHECK(tool.nested_polls > 10);
		CHECK(RAHMCPServerTestAccess::attached(server));
	}
	SUBCASE("Time inside a call is not counted as a stalled client") {
		tool.block_msec = 800;
		tool.iterate = false; // Nothing drains while the call runs.
		client.write_line("{\"jsonrpc\":\"2.0\",\"id\":2,\"method\":\"ping\"}\n"
						  "{\"jsonrpc\":\"2.0\",\"id\":3,\"method\":\"tools/call\",\"params\":{\"name\":\"block\"}}\n"
						  "{\"jsonrpc\":\"2.0\",\"id\":4,\"method\":\"ping\"}");
		lines = client.read_lines(server, 3, 10000);
		REQUIRE(lines.size() == 3);
		CHECK(int(Dictionary(lines[0])["id"]) == 2);
		CHECK(int(Dictionary(lines[2])["id"]) == 4);
		CHECK(RAHMCPServerTestAccess::attached(server));
	}
	SUBCASE("Nested polls queue requests that arrive during a call and never dispatch them") {
		tool.block_msec = 400;
		tool.iterate = true;
		tool.inject = "{\"jsonrpc\":\"2.0\",\"id\":5,\"method\":\"ping\"}";
		client.write_line("{\"jsonrpc\":\"2.0\",\"id\":3,\"method\":\"tools/call\",\"params\":{\"name\":\"block\"}}");
		lines = client.read_lines(server, 2, 10000);
		REQUIRE(lines.size() == 2);
		CHECK(int(Dictionary(lines[0])["id"]) == 3);
		CHECK(int(Dictionary(lines[1])["id"]) == 5);
		CHECK(tool.queued_at_end == 1); // Read by a nested poll, answered by the outer one.
	}
	server.stop();
}

TEST_CASE("[RAH] Polling is not re-entered while a poll runs") {
	RAHMCPServer server;
	RAHMCPServerTestAccess::attach(server);
	// A nested main-loop iteration (export or import progress) polls again; that poll only services the transport (nothing to service here).
	RAHMCPServerTestAccess::set_polling(server, true);
	server.poll(true);
	CHECK(RAHMCPServerTestAccess::attached(server));
	CHECK(RAHMCPServerTestAccess::polling(server));
	// An ordinary poll, even one that returns early, always clears the flag afterwards.
	RAHMCPServerTestAccess::set_polling(server, false);
	server.poll(true);
	CHECK_FALSE(RAHMCPServerTestAccess::polling(server));
	RAHMCPServerTestAccess::reset(server);
}
}
