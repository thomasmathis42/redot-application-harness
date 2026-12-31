/**************************************************************************/
/*  rah_call_context.h                                                    */
/**************************************************************************/
/*  Redot Application Harness (RAH). MIT License. See LICENSE.            */
/**************************************************************************/

#pragma once

#include "core/object/ref_counted.h"

class RAHCallContext : public RefCounted {
	GDCLASS(RAHCallContext, RefCounted);

	String tool_name;
	bool cancelled = false;
	double progress = 0.0;
	String message;

protected:
	static void _bind_methods();

public:
	void set_tool_name(const String &p_name) { tool_name = p_name; }
	void report_progress(double p_fraction, const String &p_message);
	bool is_cancelled() const { return cancelled; }
	void cancel() { cancelled = true; }
	double get_progress() const { return progress; }
	String get_message() const { return message; }
	String get_tool_name() const { return tool_name; }
	Object *get_undo_redo() const;
	void log(const String &p_message) const;
};
