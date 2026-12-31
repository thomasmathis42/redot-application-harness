/**************************************************************************/
/*  rah_live_tools.cpp                                                    */
/**************************************************************************/
/*  Redot Application Harness (RAH). MIT License. See LICENSE.            */
/**************************************************************************/

#include "rah_live_tools.h"

#include "rah_build_info.gen.h"
#include "rah_handoff_tools.h"
#include "rah_live.h"
#include "rah_mcp_server.h"
#include "rah_read_support.h"
#include "rah_registry.h"

#include "core/config/engine.h"
#include "core/crypto/crypto.h"
#include "core/io/json.h"

#include <cmath>

using Read = RAHReadSupport;

namespace {

Dictionary problem(const String &p_code, const String &p_reason, const String &p_message, const String &p_detail = String()) {
	Dictionary result;
	result["code"] = p_code;
	result["reason"] = p_reason;
	result["message"] = p_message;
	if (!p_detail.is_empty()) {
		result["detail"] = p_detail;
	}
	return result;
}

bool number_is(const Variant &p_value, double p_expected) {
	return (p_value.get_type() == Variant::INT || p_value.get_type() == Variant::FLOAT) && std::isfinite(double(p_value)) && double(p_value) == p_expected;
}

Dictionary field(const String &p_type, const String &p_description) {
	Dictionary result;
	result["type"] = p_type;
	result["description"] = p_description;
	return result;
}

void register_one(RAHRegistry *p_registry, const String &p_name, const String &p_description, const Dictionary &p_properties, const Array &p_required, bool p_read_only, const Callable &p_handler) {
	Dictionary descriptor, schema, annotations;
	schema["type"] = "object";
	schema["properties"] = p_properties;
	schema["required"] = p_required;
	descriptor["name"] = p_name;
	descriptor["description"] = p_description;
	descriptor["input_schema"] = schema;
	annotations["readOnlyHint"] = p_read_only;
	annotations["destructiveHint"] = !p_read_only;
	annotations["idempotentHint"] = p_read_only;
	annotations["openWorldHint"] = true;
	descriptor["annotations"] = annotations;
	// Sandbox tools only: the person's editor never runs them (M6C-D43).
	descriptor["contexts"] = RAHLive::contexts(p_name);
	descriptor["requires"] = p_read_only ? Array{ "network" } : Array{ "network", "external_side_effects" };
	p_registry->register_core_tool(descriptor, p_handler);
}

} // namespace

bool RAHLiveTools::_call_id(const Variant &p_value) {
	if (p_value.get_type() != Variant::STRING) {
		return false;
	}
	const String id = p_value;
	if (id.is_empty() || id.length() > 64) {
		return false;
	}
	for (int i = 0; i < id.length(); i++) {
		const char32_t c = id[i];
		if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '-' || c == '_')) {
			return false;
		}
	}
	return true;
}

// M6C-D45: the discovered bridge must be the RAH editor of the same Redot release, speak live mode, and be the same RAH build.
Dictionary RAHLiveTools::_support(const Dictionary &p_hello, const Dictionary &p_version) {
	if (p_hello.is_empty() || p_hello.has("detail")) {
		return problem("bridge_unavailable", "bridge_unavailable", "no bridge answered; the person's editor must be open with the RAH bridge enabled", String(p_hello.get("detail", "")));
	}
	if (!bool(p_hello.get("rah_build", false))) {
		return problem("unsupported", "stock_editor", "the person's editor is stock Redot; live mode needs the RAH editor (use handoff instead)");
	}
	Array warnings;
	if (!RAHHandoffTools::_compatible(p_version, p_hello.get("version_info", Dictionary()), warnings)) {
		return problem("version_mismatch", "redot_version", "the person's editor is a different Redot release");
	}
	const Variant live = p_hello.get("live", Variant());
	if (live.get_type() != Variant::DICTIONARY || !number_is(Dictionary(live).get("api", Variant()), 1)) {
		return problem("unsupported", "bridge_version", "the person's bridge add-on does not offer live mode; update it");
	}
	if (Dictionary(live).get("rah_version", Variant()) != Variant(String(RAH_VERSION)) || Dictionary(live).get("patch_series", Variant()) != Variant(String(RAH_PATCH_SERIES))) {
		return problem("version_mismatch", "rah_version", "the person's RAH editor is a different RAH build");
	}
	return Dictionary();
}

// M6C-D45: every POST states the whole contract it was made under, so the editor can refuse a different Redot release,
// live API or RAH build before it looks at anything else: the Redot version information and the three live fields.
Dictionary RAHLiveTools::_versions(const Dictionary &p_version) {
	Dictionary result;
	result["version_info"] = p_version;
	result["live_api"] = 1;
	result["rah_version"] = String(RAH_VERSION);
	result["patch_series"] = String(RAH_PATCH_SERIES);
	return result;
}

// An answer {ok: false, error, details} from the bridge, as the tool error it stands for.
Dictionary RAHLiveTools::_bridge_error(const Dictionary &p_reply, const String &p_call_id) {
	Dictionary details;
	if (!p_call_id.is_empty()) {
		details["call_id"] = p_call_id;
	}
	Dictionary bridge_details = Dictionary(_public(p_reply.get("details", Dictionary()))).duplicate();
	const String code = bridge_details.get("code", "failed");
	for (const Variant &key : bridge_details.keys()) {
		if (String(key) != "code") {
			details[key] = bridge_details[key];
		}
	}
	String message = Read::safe_text(p_reply.get("error", "the live call failed"));
	if (bool(p_reply.get("protocol_error", false))) {
		details["reason"] = "schema";
		return Read::error("bad_argument", message, details);
	}
	return Read::error(code, message, details);
}

Dictionary RAHLiveTools::_unsupported(const Dictionary &p_problem) {
	Dictionary details;
	details["reason"] = p_problem["reason"];
	if (p_problem.has("detail")) {
		details["detail"] = p_problem["detail"];
	}
	return Read::error(p_problem["code"], p_problem["message"], details);
}

Variant RAHLiveTools::_public(const Variant &p_value, int p_depth) {
	if (p_depth > 64) {
		return Variant();
	}
	if (p_value.get_type() == Variant::STRING) {
		return Read::safe_text(p_value);
	}
	if (p_value.get_type() == Variant::ARRAY) {
		Array out;
		for (const Variant &item : Array(p_value)) {
			out.push_back(_public(item, p_depth + 1));
		}
		return out;
	}
	if (p_value.get_type() == Variant::DICTIONARY) {
		Dictionary out;
		const Dictionary input = p_value;
		for (const Variant &key : input.keys()) {
			const String name = key;
			if (name != "token" && name != "port" && name != "project_id" && name != "log" && name != "late_log") {
				out[name] = _public(input[key], p_depth + 1);
			}
		}
		return out;
	}
	return p_value;
}

Variant RAHLiveTools::_outcome(const Dictionary &p_reply, bool p_sent, int p_code, const String &p_call_id, const String &p_tool) {
	Dictionary details;
	details["call_id"] = p_call_id;
	if (p_reply.is_empty()) {
		if (!p_sent) {
			details["reason"] = "bridge_unavailable";
			return Read::error("bridge_unavailable", "the bridge could not be reached; nothing was sent", details);
		}
		if ((p_code >= 400 && p_code < 500) || p_code == 503) {
			// Refused before the call ran.
			details["reason"] = "not_applied";
			details["http_status"] = p_code;
			return Read::error("bridge_unavailable", "the bridge refused the request; the call did not run", details);
		}
		details["reason"] = "lost_response";
		details["reconcile"] = "live_status";
		return Read::error("unknown_outcome", "the bridge may have run the call but no answer arrived; ask live_status with this call_id before retrying, and if it reports found false, read the scene and its history before any new call (found false does not mean the call did not run)", details);
	}
	const Variant ok = p_reply.get("ok", Variant());
	if (ok.get_type() != Variant::BOOL) {
		details["reason"] = "bad_reply";
		details["reconcile"] = "live_status";
		return Read::error("unknown_outcome", "the bridge answered with something that is not a live reply; ask live_status with this call_id before retrying", details);
	}
	if (!bool(ok)) {
		return _bridge_error(p_reply, p_call_id);
	}
	Dictionary result;
	result["call_id"] = p_call_id;
	result["tool"] = p_tool;
	result["result"] = _public(p_reply.get("result", Variant()));
	result["live"] = _public(p_reply.get("live", Dictionary()));
	if (p_reply.has("notices")) {
		result["notices"] = _public(p_reply["notices"]);
	}
	if (bool(p_reply.get("replayed", false))) {
		result["replayed"] = true;
	}
	return result;
}

Dictionary RAHLiveTools::_live_status(const Dictionary &p_args) {
	if (p_args.has("call_id") && !_call_id(p_args["call_id"])) {
		Dictionary details;
		details["reason"] = "call_id";
		return Read::error("bad_argument", "call_id must be 1-64 characters of letters, digits, '-' and '_'", details);
	}
	const Dictionary connection = RAHMCPServer::query_bridge();
	const Dictionary hello = RAHHandoffTools::_hello(connection);
	const Dictionary version = Engine::get_singleton()->get_version_info();
	const Dictionary unsupported = _support(hello, version);
	Dictionary bridge;
	bridge["found"] = !hello.is_empty() && !hello.has("detail");
	bridge["rah_build"] = bool(hello.get("rah_build", false));
	bridge["bridge_version"] = hello.get("bridge_version", Variant());
	bridge["redot_version"] = hello.get("redot_version", Variant());
	bridge["live"] = unsupported.is_empty();
	Dictionary result;
	result["bridge"] = _public(bridge);
	result["supported"] = unsupported.is_empty();
	if (!unsupported.is_empty()) {
		result["reason"] = unsupported["reason"];
		result["message"] = unsupported["message"];
		return result;
	}
	Dictionary request = _versions(version);
	if (p_args.has("call_id")) {
		request["call_id"] = p_args["call_id"];
	}
	bool sent = false;
	int code = 0;
	const Dictionary reply = RAHHandoffTools::_http(connection, "/v1/live/status", request, true, &sent, &code);
	if (!reply.is_empty() && reply.get("ok", Variant()).get_type() == Variant::BOOL && !bool(reply["ok"])) {
		// The editor answered and refused (a different release, say): its reason is the answer.
		return _bridge_error(reply, String());
	}
	if (reply.is_empty() || !bool(reply.get("ok", false))) {
		Dictionary details;
		details["reason"] = "bridge_unavailable";
		if (code != 0) {
			details["http_status"] = code;
		}
		return Read::error("bridge_unavailable", "the bridge did not answer the live status request", details);
	}
	const Dictionary status = _public(reply.get("result", Dictionary()));
	result.merge(status, true);
	return result;
}

Dictionary RAHLiveTools::_live_call(const Dictionary &p_args) {
	const String tool = p_args["tool"];
	const Variant arguments = p_args.get("arguments", Dictionary());
	if (arguments.get_type() != Variant::DICTIONARY) {
		Dictionary details;
		details["reason"] = "schema";
		return Read::error("bad_argument", "arguments must be an object", details);
	}
	if (p_args.has("call_id") && !_call_id(p_args["call_id"])) {
		Dictionary details;
		details["reason"] = "call_id";
		return Read::error("bad_argument", "call_id must be 1-64 characters of letters, digits, '-' and '_'", details);
	}
	// Tools live mode never runs are refused here, without a round trip; the editor refuses them again.
	const RAHLive::Policy policy = RAHLive::policy(tool, true);
	if (policy.kind == RAHLive::REFUSED || tool == "host_info") {
		Dictionary details;
		details["reason"] = tool == "host_info" ? String("not_live") : policy.reason;
		details["tool"] = tool;
		return Read::error("unsupported", tool + " is not a live tool; live_status lists the live tools", details);
	}
	String call_id = p_args.get("call_id", "");
	if (call_id.is_empty()) {
		Ref<Crypto> crypto = Crypto::create();
		const PackedByteArray random = crypto.is_valid() ? crypto->generate_random_bytes(16) : PackedByteArray();
		if (random.size() != 16) {
			return Read::error("not_ready", "could not make a call id");
		}
		call_id = "live-" + String::hex_encode_buffer(random.ptr(), random.size());
	}
	const Dictionary version = Engine::get_singleton()->get_version_info();
	Dictionary request = _versions(version);
	request["call_id"] = call_id;
	request["tool"] = tool;
	request["arguments"] = arguments;
	if (JSON::stringify(request).utf8().length() > MAX_BODY_BYTES) {
		Dictionary details;
		details["reason"] = "too_large";
		return Read::error("bad_argument", "the call is larger than 256 KiB; live calls are small edits", details);
	}
	const Dictionary connection = RAHMCPServer::query_bridge();
	const Dictionary hello = RAHHandoffTools::_hello(connection);
	const Dictionary unsupported = _support(hello, version);
	if (!unsupported.is_empty()) {
		return _unsupported(unsupported);
	}
	bool sent = false;
	int code = 0;
	const Dictionary reply = RAHHandoffTools::_http(connection, "/v1/live/call", request, true, &sent, &code, true);
	const Variant outcome = _outcome(reply, sent, code, call_id, tool);
	return outcome;
}

void RAHLiveTools::register_tools(RAHRegistry *p_registry) {
	Dictionary status_properties;
	status_properties["call_id"] = field("string", "A call id from an earlier live_call: reports whether the editor ran it and what it answered.");
	register_one(p_registry, "live_status",
			"Ask the person's RAH editor, through its bridge, whether live mode is available, which scene is current, the live tools, and the current scene's undo history. With call_id, also report the outcome of that live_call (use it after an unknown_outcome). Stock Redot reports supported false.",
			status_properties, Array(), true, callable_mp_static(&RAHLiveTools::_live_status));
	Dictionary call_properties;
	call_properties["tool"] = field("string", "A live tool name (see live_status). Live mode edits the person's open, current scene as one undo action per call and never saves.");
	Dictionary arguments = field("object", "The tool's arguments, validated by the person's editor. Omitted save is false; save true is refused.");
	arguments["additionalProperties"] = true;
	call_properties["arguments"] = arguments;
	call_properties["call_id"] = field("string", "Optional idempotency key (1-64 letters, digits, '-' or '_'). Repeating a call_id returns the first outcome and never repeats the edit.");
	register_one(p_registry, "live_call",
			"Run one editing tool on the scene open in the person's own RAH editor: one undo step, the scene marked unsaved, never saved, current scene tab only. Refused: files, saves, add-on tools, other scenes, a busy editor. The person's undo history stays theirs; live_call editor_undo steps only live edits. Stock Redot answers unsupported.",
			call_properties, Array{ "tool" }, false, callable_mp_static(&RAHLiveTools::_live_call));
}
