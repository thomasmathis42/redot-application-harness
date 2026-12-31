/**************************************************************************/
/*  rah_call_context.cpp                                                  */
/**************************************************************************/
/*  Redot Application Harness (RAH). MIT License. See LICENSE.            */
/**************************************************************************/

#include "rah_call_context.h"

#include "core/object/class_db.h"
#include "core/math/math_funcs.h"
#include "core/string/print_string.h"
#include "editor/editor_undo_redo_manager.h"

void RAHCallContext::report_progress(double p_fraction, const String &p_message) {
	if (!Math::is_finite(p_fraction)) { return; }
	progress = CLAMP(p_fraction, 0.0, 1.0);
	message = p_message;
}

Object *RAHCallContext::get_undo_redo() const {
	return EditorUndoRedoManager::get_singleton();
}

void RAHCallContext::log(const String &p_message) const {
	print_line(p_message);
}

void RAHCallContext::_bind_methods() {
	ClassDB::bind_method(D_METHOD("report_progress", "fraction", "message"), &RAHCallContext::report_progress);
	ClassDB::bind_method(D_METHOD("is_cancelled"), &RAHCallContext::is_cancelled);
	ClassDB::bind_method(D_METHOD("get_tool_name"), &RAHCallContext::get_tool_name);
	ClassDB::bind_method(D_METHOD("get_undo_redo"), &RAHCallContext::get_undo_redo);
	ClassDB::bind_method(D_METHOD("log", "message"), &RAHCallContext::log);
}
