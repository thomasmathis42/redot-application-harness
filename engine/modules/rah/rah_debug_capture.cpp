/**************************************************************************/
/*  rah_debug_capture.cpp                                                 */
/**************************************************************************/
/*  Redot Application Harness (RAH). MIT License. See LICENSE.            */
/**************************************************************************/

#include "rah_debug_capture.h"
#include "rah_live.h"

#include "rah_read_support.h"
#include "rah_registry.h"
#include "rah_game_tools.h"
#include "core/io/marshalls.h"
#include "core/os/os.h"
#include "editor/debugger/editor_debugger_node.h"
#include "editor/debugger/script_editor_debugger.h"
#include "scene/gui/tab_container.h"

#include <climits>
#include <cmath>

using Read = RAHReadSupport;

RAHDebugCapture *RAHDebugCapture::singleton = nullptr;

RAHDebugCapture::RAHDebugCapture() {
	singleton = this;
	capture_all = OS::get_singleton()->get_environment("RAH_DEBUG_CAPTURE_ALL") == "1";
}

RAHDebugCapture::~RAHDebugCapture() {
	if (singleton == this) {
		singleton = nullptr;
	}
}

void RAHDebugCapture::_append(int p_session, const String &p_message, const Array &p_data) {
	if (!capture_all && (p_message.begins_with("servers:profile_") || p_message.begins_with("performance:profile_") || p_message.begins_with("visual:profile_") || p_message == "servers:memory_usage" || p_message == "servers:drawn")) {
		return;
	}
	const int64_t seq = next_seq;
	Dictionary value;
	value["seq"] = seq;
	value["msec"] = OS::get_singleton()->get_ticks_msec();
	value["session"] = p_session;
	value["msg"] = p_message;
	value["data"] = p_data;
	int length = 0;
	if (encode_variant(value, nullptr, length) != OK) {
		return;
	}
	next_seq++;
	if (uint64_t(length) > MAX_BYTES) {
		// Even an individually oversized reply advances the loss cursor.
		ring.clear();
		bytes = 0;
		dropped_through = seq;
		return;
	}
	Record record;
	record.seq = seq;
	record.encoded.resize(length);
	if (encode_variant(value, record.encoded.ptrw(), length) != OK) {
		return;
	}
	ring.push_back(record);
	bytes += record.encoded.size();
	while (ring.size() > MAX_RECORDS || bytes > MAX_BYTES) {
		dropped_through = ring.front().seq;
		bytes -= ring.front().encoded.size();
		ring.pop_front();
	}
}

Dictionary RAHDebugCapture::_read(const Dictionary &p_args) {
	int limit;
	int session;
	const Variant since_value = p_args.get("since", int64_t(0));
	const bool integer = since_value.get_type() == Variant::INT && int64_t(since_value) >= 0;
	// The pinned JSON parser represents incoming JSON numbers as doubles.
	const bool json_integer = since_value.get_type() == Variant::FLOAT && std::isfinite(double(since_value)) && double(since_value) >= 0 && double(since_value) <= 9007199254740991.0 && std::floor(double(since_value)) == double(since_value);
	if ((!integer && !json_integer) || !Read::integer(p_args, "limit", 200, 1, 2000, limit) || !Read::integer(p_args, "session", -1, -1, INT_MAX, session)) {
		return Read::error("bad_argument", "debug_read needs since >= 0, session >= -1 and limit in 1..2000");
	}
	const int64_t since = since_value;
	const Array messages = p_args.get("messages", Array());
	for (const Variant &message : messages) {
		if (message.get_type() != Variant::STRING) {
			return Read::error("bad_argument", "messages must contain strings");
		}
	}
	Array records;
	int64_t next = MAX(since, next_seq);
	Read::Encoder encoder;
	for (const Record &record : ring) {
		const int64_t seq = record.seq;
		if (seq < since) {
			continue;
		}
		Variant decoded;
		if (decode_variant(decoded, record.encoded.ptr(), record.encoded.size()) != OK) {
			continue;
		}
		Dictionary value = decoded;
		if ((session < 0 || int(value["session"]) == session) && (messages.is_empty() || messages.has(value["msg"]))) {
			if (records.size() == limit) {
				next = seq;
				break;
			}
			value["msg"] = Read::safe_text(value["msg"]);
			value["data"] = encoder.encode(value["data"]);
			records.push_back(value);
		}
	}
	Dictionary result;
	result["records"] = records;
	result["next"] = next;
	result["truncated"] = dropped_through >= MAX(int64_t(1), since);
	return encoder.finish(result);
}

int64_t RAHDebugCapture::mark(const String &p_label) {
	const int64_t seq = next_seq;
	_append(-1, "rah:mark", Array{ Read::safe_text(p_label) });
	return seq;
}

Dictionary RAHDebugCapture::_mark(const Dictionary &p_args) {
	const int64_t seq = mark(p_args["label"]);
	Dictionary result;
	result["seq"] = seq;
	return result;
}

void RAHDebugCapture::_data(const String &p_message, const Array &p_data, ScriptEditorDebugger *p_debugger) {
	if (p_message == "set_pid" && !p_data.is_empty() && p_data[0].get_type() == Variant::INT) {
		remote_pids[p_debugger->get_instance_id()] = p_data[0];
	}
	_append(p_debugger->get_index(), p_message, p_data);
	if (RAHGameTools::get_singleton()) {
		RAHGameTools::get_singleton()->debug_data(p_message, p_data, p_debugger);
	}
}

void RAHDebugCapture::_started(ScriptEditorDebugger *p_debugger) {
	remote_pids[p_debugger->get_instance_id()] = p_debugger->get_remote_pid();
	_append(p_debugger->get_index(), "rah:started", Array{ p_debugger->get_remote_pid() });
}

void RAHDebugCapture::_stopped(ScriptEditorDebugger *p_debugger) {
	const int64_t *pid = remote_pids.getptr(p_debugger->get_instance_id());
	_append(p_debugger->get_index(), "rah:stopped", Array{ pid ? *pid : p_debugger->get_remote_pid() });
	remote_pids.erase(p_debugger->get_instance_id());
}

void RAHDebugCapture::_observe(Node *p_node) {
	if (ScriptEditorDebugger *debugger = Object::cast_to<ScriptEditorDebugger>(p_node)) {
		const Callable data = callable_mp(this, &RAHDebugCapture::_data).bind(debugger);
		if (!debugger->is_connected("debug_data", data)) {
			debugger->connect("debug_data", data);
			debugger->connect("started", callable_mp(this, &RAHDebugCapture::_started).bind(debugger));
			debugger->connect("stopped", callable_mp(this, &RAHDebugCapture::_stopped).bind(debugger));
		}
		return;
	}
	if (Object::cast_to<TabContainer>(p_node)) {
		const Callable entered = callable_mp(this, &RAHDebugCapture::_observe);
		if (!p_node->is_connected("child_entered_tree", entered)) {
			p_node->connect("child_entered_tree", entered);
		}
	}
	for (int i = 0; i < p_node->get_child_count(true); i++) {
		_observe(p_node->get_child(i, true));
	}
}

void RAHDebugCapture::attach() {
	if (EditorDebuggerNode::get_singleton()) {
		_observe(EditorDebuggerNode::get_singleton());
	}
}

void RAHDebugCapture::register_tools(RAHRegistry *p_registry) {
	for (const String &name : { "debug_read", "debug_mark" }) {
		const bool read = name == "debug_read";
		Dictionary properties;
		if (read) {
			for (const String &key : { "since", "session", "limit" }) {
				Dictionary value;
				value["type"] = "integer";
				value["default"] = key == "since" ? 0 : key == "session" ? -1 : 200;
				properties[key] = value;
			}
			Dictionary messages;
			messages["type"] = "array";
			Dictionary items;
			items["type"] = "string";
			messages["items"] = items;
			messages["default"] = Array();
			properties["messages"] = messages;
		} else {
			Dictionary label;
			label["type"] = "string";
			properties["label"] = label;
		}
		Dictionary schema;
		schema["type"] = "object";
		schema["properties"] = properties;
		schema["required"] = read ? Array() : Array{ "label" };
		Dictionary descriptor;
		descriptor["name"] = name;
		descriptor["description"] = read ? "Read raw debugger messages captured before editor dispatch. Inclusive since cursor; next is past examined records. Filter session or message names; limit 1..2000. The ring retains at most 5000 records and 64 MiB; truncated reports loss or encoder truncation. Profiler/stat messages are excluded unless RAH_DEBUG_CAPTURE_ALL=1." : "Insert a labelled rah:mark debugger record and return its inclusive sequence cursor. The debugger ring is session-local and does not change project files.";
		descriptor["input_schema"] = schema;
		descriptor["contexts"] = RAHLive::contexts(name);
		Dictionary annotations;
		annotations["readOnlyHint"] = read;
		annotations["destructiveHint"] = false;
		annotations["idempotentHint"] = read;
		annotations["openWorldHint"] = false;
		descriptor["annotations"] = annotations;
		p_registry->register_core_tool(descriptor, read ? callable_mp(this, &RAHDebugCapture::_read) : callable_mp(this, &RAHDebugCapture::_mark));
	}
}
