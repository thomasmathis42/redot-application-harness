/**************************************************************************/
/*  rah_debug_capture.h                                                   */
/**************************************************************************/
/*  Redot Application Harness (RAH). MIT License. See LICENSE.            */
/**************************************************************************/

#pragma once

#include "core/object/class_db.h"
#include <deque>

class Node;
class RAHRegistry;
class ScriptEditorDebugger;

class RAHDebugCapture : public Object {
	GDCLASS(RAHDebugCapture, Object);
	friend struct RAHDebugCaptureTestAccess;
	struct Record {
		int64_t seq = 0;
		Vector<uint8_t> encoded;
	};
	static RAHDebugCapture *singleton;
	static constexpr size_t MAX_RECORDS = 5000;
	static constexpr uint64_t MAX_BYTES = 64 * 1024 * 1024;
	std::deque<Record> ring;
	uint64_t bytes = 0;
	int64_t next_seq = 1;
	int64_t dropped_through = 0;
	HashMap<ObjectID, int64_t> remote_pids;
	bool capture_all = false;
	void _append(int p_session, const String &p_message, const Array &p_data);
	void _observe(Node *p_node);
	void _data(const String &p_message, const Array &p_data, ScriptEditorDebugger *p_debugger);
	void _started(ScriptEditorDebugger *p_debugger);
	void _stopped(ScriptEditorDebugger *p_debugger);
	Dictionary _read(const Dictionary &p_args);
	Dictionary _mark(const Dictionary &p_args);

protected:
	static void _bind_methods() {}

public:
	static RAHDebugCapture *get_singleton() { return singleton; }
	void attach();
	int64_t mark(const String &p_label);
	void register_tools(RAHRegistry *p_registry);
	RAHDebugCapture();
	~RAHDebugCapture();
};
