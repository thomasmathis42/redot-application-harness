/**************************************************************************/
/*  Redot Application Harness (RAH). MIT License. See LICENSE.            */
/**************************************************************************/

#include "rah_game_registry.h"

#include "rah_read_support.h"
#include "core/object/script_language.h"

namespace {
struct CallLog {
	Array errors;
	Array warnings;
	static void capture(void *p_user, const char *p_function, const char *p_file, int p_line, const char *p_error, const char *p_description, bool p_editor_notify, ErrorHandlerType p_type) {
		CallLog *self = static_cast<CallLog *>(p_user);
		Array &rows = p_type == ERR_HANDLER_WARNING ? self->warnings : self->errors;
		if (rows.size() >= 500) { return; }
		const String description = String::utf8(p_description);
		rows.push_back(RAHReadSupport::safe_text(description.is_empty() ? String::utf8(p_error) : description).left(16384));
	}
};
}

Error RAHGameRegistry::register_game_tool(const Dictionary &p_descriptor, const Callable &p_handler) {
	ERR_FAIL_COND_V_MSG(p_descriptor.has("long_running") && p_descriptor["long_running"] != Variant(false), ERR_INVALID_PARAMETER, "RAH: game tools must complete synchronously.");
	bool valid = false;
	const int count = p_handler.get_argument_count(&valid);
	ERR_FAIL_COND_V_MSG(!valid || count != 1, ERR_INVALID_PARAMETER, "RAH: game handlers take one arguments Dictionary.");
	Dictionary descriptor = p_descriptor.duplicate(true);
	Object *object = p_handler.get_object();
	const Ref<Script> handler_script = object ? Ref<Script>(object->get_script()) : Ref<Script>();
	if (handler_script.is_valid() && handler_script->get_path().simplify_path().begins_with("res://addons/")) {
		const String folder = handler_script->get_path().simplify_path().trim_prefix("res://addons/").get_slice("/", 0);
		String id;
		const Error error = RAHRegistry::_addon_id_for_folder(folder, id);
		if (error != OK) { return error; }
		ERR_FAIL_COND_V_MSG(descriptor.has("addon_id") && descriptor["addon_id"] != Variant(id), ERR_INVALID_PARAMETER, "RAH: descriptor add-on id does not match its handler's add-on.");
		descriptor["addon_id"] = id;
	}
	return registry.register_core_tool(descriptor, p_handler);
}

Dictionary RAHGameRegistry::make_error(const String &p_message, const Dictionary &p_details) const {
	return registry.make_error(p_message, p_details);
}

Dictionary RAHGameRegistry::validate_call(const String &p_name, const Dictionary &p_args) const {
	const RAHRegistry::Tool *tool = registry.tools.getptr(p_name);
	if (!tool) { return RAHReadSupport::error("bad_argument", "unknown game tool '" + RAHReadSupport::safe_text(p_name) + "'"); }
	const String error = RAHRegistry::validate_value(p_args, tool->descriptor["input_schema"], "");
	if (!error.is_empty()) { return RAHReadSupport::error("bad_argument", RAHReadSupport::safe_text(p_name + ": " + error)); }
	return Dictionary();
}

Dictionary RAHGameRegistry::call_tool(const String &p_name, const Dictionary &p_args) {
	Variant result = validate_call(p_name, p_args);
	if (Dictionary(result).is_empty()) {
		// Copy before dispatch: handlers may register more tools and rehash the map.
		const RAHRegistry::Tool tool = registry.tools[p_name];
		for (const Variant &requirement : Array(tool.descriptor["requires"])) {
			if (registry.get_denied_capabilities().has(requirement)) {
				result = RAHReadSupport::error("denied", "capability '" + String(requirement) + "' is denied for this session");
				break;
			}
		}
		if (!RAHRegistry::is_error(result)) {
			CallLog log;
			ErrorHandlerList capture;
			capture.errfunc = &CallLog::capture;
			capture.userdata = &log;
			add_error_handler(&capture);
			const Variant args = p_args.duplicate(true);
			const Variant *argv[] = { &args };
			Callable::CallError error;
			tool.handler.callp(argv, 1, result, error);
			remove_error_handler(&capture);
			if (error.error != Callable::CallError::CALL_OK) {
				result = make_error("game tool handler could not be called");
			} else if (result.get_type() == Variant::NIL && !log.errors.is_empty()) {
				result = make_error("handler returned null after logging an error");
			} else if (result.get_type() != Variant::DICTIONARY) {
				result = RAHReadSupport::error("unsupported", "game tool handlers must return a Dictionary synchronously");
			} else if (!RAHRegistry::is_error(result) && !tool.handler_output_schema.is_empty()) {
				const String failure = RAHRegistry::validate_value(result, tool.handler_output_schema, "result");
				if (!failure.is_empty()) { result = make_error(failure); }
			}
			if (RAHRegistry::is_error(result)) {
				Dictionary failure = result;
				Dictionary details = failure.get("details", Dictionary());
				if (!log.errors.is_empty()) { details["errors"] = log.errors; }
				if (!log.warnings.is_empty()) { details["warnings"] = log.warnings; }
				failure["details"] = details;
			}
		}
	}
	Dictionary row;
	if (RAHRegistry::is_error(result)) {
		Dictionary failure = result;
		Dictionary error = failure.get("details", Dictionary());
		error = error.duplicate(true);
		error["message"] = failure.get("message", "game tool error");
		row["error"] = error;
	} else { row["result"] = result; }
	return row;
}

void RAHGameRegistry::_bind_methods() {
	ClassDB::bind_method(D_METHOD("register_game_tool", "descriptor", "handler"), &RAHGameRegistry::register_game_tool);
	ClassDB::bind_method(D_METHOD("make_error", "message", "details"), &RAHGameRegistry::make_error, DEFVAL(Dictionary()));
}
