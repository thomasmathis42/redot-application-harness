/**************************************************************************/
/*  rah_registry.cpp                                                      */
/**************************************************************************/
/*  Redot Application Harness (RAH). MIT License. See LICENSE.            */
/**************************************************************************/

#include "rah_registry.h"
#include "editor/editor_node.h"
#include "editor/editor_undo_redo_manager.h"
#include "editor/script/script_editor_plugin.h"
#include "editor/shader/shader_editor_plugin.h"

#include "rah_live.h"
#include "rah_game_tools.h"
#include "rah_log_capture.h"
#include "rah_mcp_server.h"
#include "rah_call_context.h"
#include "rah_write_tools.h"
#include "rah_generated_tools.h"
#include "rah_adapters.h"
#include "rah_action_bridge.h"

#include "servers/display/display_server.h"

#include "core/config/engine.h"
#include "core/config/project_settings.h"
#include "core/extension/gdextension_manager.h"
#include "core/object/class_db.h"
#include "core/object/script_language.h"
#include "core/io/config_file.h"
#include "core/io/file_access.h"
#include "core/io/resource.h"
#include "core/os/os.h"
#include "core/os/time.h"
#include "core/variant/variant.h"
#include "modules/gdscript/gdscript_function.h"

#include <cmath>
#include <initializer_list>

RAHRegistry *RAHRegistry::singleton = nullptr;

namespace {

const char *SCHEMA_KEYWORDS[] = { "type", "properties", "required", "items", "enum", "description", "default", "title", "additionalProperties" };
const char *SCHEMA_TYPES[] = { "object", "array", "string", "number", "integer", "boolean" };
const char *ANNOTATION_KEYS[] = { "readOnlyHint", "destructiveHint", "idempotentHint", "openWorldHint", "title" };
const char *CONTEXTS[] = { "data", "gpu", "live", "game" };
const char *REQUIRES[] = { "network", "external_process", "external_side_effects", "person", "gpu", "restart", "secrets" };

// Redot 26.3 OPCODE_AWAIT connects _signal_callback.bind(state), one-shot.
// Follow awaited function states before disconnecting anything. A state which
// already resumed can hide a later await through first_state: quarantine it.
bool sever_continuation(Object *p_object, bool p_disconnect = true) {
	Vector<Ref<GDScriptFunctionState>> states;
	HashSet<ObjectID> visited;
	Vector<Object *> pending;
	pending.push_back(p_object);
	while (!pending.is_empty()) {
		Object *object = pending[pending.size() - 1];
		pending.remove_at(pending.size() - 1);
		GDScriptFunctionState *state = Object::cast_to<GDScriptFunctionState>(object);
		if (!state || !state->is_valid()) { return false; }
		if (visited.has(state->get_instance_id())) { continue; }
		visited.insert(state->get_instance_id());
		states.push_back(Ref<GDScriptFunctionState>(state));
		List<Object::Connection> connections;
		state->get_signals_connected_to_this(&connections);
		if (connections.is_empty()) { return false; }
		for (const Object::Connection &connection : connections) {
			const Callable &callback = connection.callable;
			if (callback.get_method() != SNAME("_signal_callback") ||
					callback.get_bound_arguments_count() != 1 ||
					callback.get_bound_arguments()[0].get_validated_object() != state ||
					connection.flags != Object::CONNECT_ONE_SHOT) { return false; }
			Object *source = connection.signal.get_object();
			if (!source) { return false; }
			if (Object::cast_to<GDScriptFunctionState>(source)) {
				if (connection.signal.get_name() != SNAME("completed")) { return false; }
				pending.push_back(source);
			}
		}
	}
	if (!p_disconnect) { return true; }
	for (const Ref<GDScriptFunctionState> &state : states) { state->_clear_connections(); }
	// The engine destructor removes list entries but does not clear suspended
	// stack Variants. Use its existing cleanup after every wake connection is cut.
	for (const Ref<GDScriptFunctionState> &state : states) { state->_clear_stack(); }
	return true;
}

void observe_completion(Object *p_state, const Callable &p_callback) {
	List<MethodInfo> signals;
	p_state->get_signal_list(&signals);
	for (const MethodInfo &signal : signals) {
		if (signal.name != SNAME("completed")) { continue; }
		const Callable completion = p_callback.unbind(signal.arguments.size());
		if (!p_state->is_connected(SNAME("completed"), completion)) {
			p_state->connect(SNAME("completed"), completion, Object::CONNECT_ONE_SHOT);
		}
		break;
	}
}

// The action bridge waits for RAH's own deferred work to settle; an adapter's own button call is not such work.
bool bridge_pending() {
	RAHRegistry *registry = RAHRegistry::get_singleton();
	return registry && registry->has_deferred() && !registry->adapter_executing();
}

template <size_t N>
bool in_list(const String &p_value, const char *const (&p_list)[N]) {
	for (size_t i = 0; i < N; i++) {
		if (p_value == p_list[i]) {
			return true;
		}
	}
	return false;
}

String join_keys(const Dictionary &p_dict) {
	PackedStringArray keys;
	for (const Variant &k : p_dict.keys()) {
		keys.push_back(String(k));
	}
	keys.sort();
	return keys.is_empty() ? String("nothing") : String(", ").join(keys);
}

String type_name_of(const Variant &p_value) {
	switch (p_value.get_type()) {
		case Variant::NIL:
			return "null";
		case Variant::BOOL:
			return "boolean";
		case Variant::INT:
		case Variant::FLOAT:
			return "number";
		case Variant::STRING:
		case Variant::STRING_NAME:
			return "string";
		case Variant::DICTIONARY:
			return "object";
		case Variant::ARRAY:
			return "array";
		default:
			return Variant::get_type_name(p_value.get_type());
	}
}

// "arguments" at the top level, "argument 'a'" one level down, "field 'a.b[0]'" deeper.
String describe(const String &p_path) {
	if (p_path.is_empty()) {
		return "arguments";
	}
	bool single_component = !p_path.contains(".") && !p_path.contains("[");
	if (p_path.begins_with("[\"")) {
		for (int i = 2; i < p_path.length(); i++) {
			if (p_path[i] == '\\') {
				i++;
			} else if (p_path[i] == '"') {
				single_component = i + 2 == p_path.length() && p_path[i + 1] == ']';
				break;
			}
		}
	}
	if (single_component) {
		return "argument '" + p_path + "'";
	}
	return "field '" + p_path + "'";
}

String child_path(const String &p_path, const String &p_key) {
	if (p_key.contains(".") || p_key.contains("[") || p_key.contains("]") || p_key.contains("\"") || p_key.contains("\\") || p_key.is_empty()) {
		return p_path + "[\"" + p_key.json_escape() + "\"]";
	}
	return p_path.is_empty() ? p_key : p_path + "." + p_key;
}

bool json_equal(const Variant &p_a, const Variant &p_b) {
	const bool a_number = p_a.get_type() == Variant::INT || p_a.get_type() == Variant::FLOAT;
	const bool b_number = p_b.get_type() == Variant::INT || p_b.get_type() == Variant::FLOAT;
	if (a_number && b_number) {
		if (p_a.get_type() == p_b.get_type()) {
			return p_a == p_b;
		}
		const double f = p_a.get_type() == Variant::FLOAT ? double(p_a) : double(p_b);
		const int64_t i = p_a.get_type() == Variant::INT ? int64_t(p_a) : int64_t(p_b);
		// Avoid rounding native integers or converting out-of-range doubles.
		return std::isfinite(f) && std::floor(f) == f && f >= -9223372036854775808.0 && f < 9223372036854775808.0 && int64_t(f) == i;
	}
	if (p_a.get_type() != p_b.get_type()) {
		return false;
	}
	if (p_a.get_type() == Variant::ARRAY) {
		const Array a = p_a;
		const Array b = p_b;
		if (a.size() != b.size()) {
			return false;
		}
		for (int i = 0; i < a.size(); i++) {
			if (!json_equal(a[i], b[i])) {
				return false;
			}
		}
		return true;
	}
	if (p_a.get_type() == Variant::DICTIONARY) {
		const Dictionary a = p_a;
		const Dictionary b = p_b;
		if (a.size() != b.size()) {
			return false;
		}
		for (const Variant &key : a.keys()) {
			if (!b.has(key) || !json_equal(a[key], b[key])) {
				return false;
			}
		}
		return true;
	}
	return p_a == p_b;
}

} // namespace

bool RAHRegistry::_is_valid_name(const String &p_name) {
	if (p_name.is_empty() || p_name.length() > 64) {
		return false;
	}
	for (int i = 0; i < p_name.length(); i++) {
		const char32_t c = p_name[i];
		if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_')) {
			return false;
		}
	}
	return true;
}

String RAHRegistry::_check_schema_definition(const Variant &p_schema, const String &p_path) {
	if (p_schema.get_type() != Variant::DICTIONARY) {
		return p_path + ": a schema must be an object";
	}
	const Dictionary schema = p_schema;
	for (const Variant &k : schema.keys()) {
		if (k.get_type() != Variant::STRING) {
			return p_path + ": schema keyword names must be strings";
		}
		if (!in_list(String(k), SCHEMA_KEYWORDS)) {
			return p_path + ": unsupported schema keyword '" + String(k) + "'";
		}
	}
	if (schema.has("type") && (schema["type"].get_type() != Variant::STRING || !in_list(String(schema["type"]), SCHEMA_TYPES))) {
		return p_path + ": unsupported type '" + String(schema["type"]) + "'";
	}
	for (const char *key : { "title", "description" }) {
		if (schema.has(key) && schema[key].get_type() != Variant::STRING) {
			return p_path + ": '" + key + "' must be a string";
		}
	}
	if (schema.has("properties")) {
		if (schema["properties"].get_type() != Variant::DICTIONARY) {
			return p_path + ": 'properties' must be an object";
		}
		const Dictionary props = schema["properties"];
		for (const Variant &k : props.keys()) {
			if (k.get_type() != Variant::STRING) {
				return p_path + ": property names must be strings";
			}
			const String err = _check_schema_definition(props[k], child_path(p_path, k));
			if (!err.is_empty()) {
				return err;
			}
		}
	}
	if (schema.has("items")) {
		const String err = _check_schema_definition(schema["items"], p_path + "[]");
		if (!err.is_empty()) {
			return err;
		}
	}
	if (schema.has("additionalProperties")) {
		const Variant ap = schema["additionalProperties"];
		if (ap.get_type() == Variant::DICTIONARY) {
			const String err = _check_schema_definition(ap, p_path + ".*");
			if (!err.is_empty()) {
				return err;
			}
		} else if (ap.get_type() != Variant::BOOL) {
			return p_path + ": 'additionalProperties' must be a boolean or a schema";
		}
	}
	if (schema.has("required") && schema["required"].get_type() != Variant::ARRAY) {
		return p_path + ": 'required' must be an array";
	}
	if (schema.has("required")) {
		const Array required = schema["required"];
		const Dictionary props = schema.get("properties", Dictionary());
		Array seen;
		for (const Variant &r : required) {
			if (r.get_type() != Variant::STRING || !props.has(r) || seen.has(r)) {
				return p_path + ": required entries must be unique strings naming declared properties";
			}
			seen.push_back(r);
		}
	}
	if (schema.has("enum") && schema["enum"].get_type() != Variant::ARRAY) {
		return p_path + ": 'enum' must be an array";
	}
	return String();
}

Dictionary RAHRegistry::_normalize_schema(const Dictionary &p_schema) {
	Dictionary schema = p_schema.duplicate(true);
	// The validator applies its strict object default even without a type keyword.
	if (!schema.has("additionalProperties")) {
		schema["additionalProperties"] = false;
	} else if (schema["additionalProperties"].get_type() == Variant::DICTIONARY) {
		schema["additionalProperties"] = _normalize_schema(schema["additionalProperties"]);
	}
	if (schema.has("properties")) {
		Dictionary props = schema["properties"];
		for (const Variant &key : props.keys()) {
			props[key] = _normalize_schema(props[key]);
		}
	}
	if (schema.has("items")) {
		schema["items"] = _normalize_schema(schema["items"]);
	}
	return schema;
}

String RAHRegistry::validate_value(const Variant &p_value, const Dictionary &p_schema, const String &p_path) {
	const String type = p_schema.get("type", "");
	if (!type.is_empty()) {
		bool ok = false;
		if (type == "object") {
			ok = p_value.get_type() == Variant::DICTIONARY;
		} else if (type == "array") {
			ok = p_value.get_type() == Variant::ARRAY;
		} else if (type == "string") {
			ok = p_value.get_type() == Variant::STRING || p_value.get_type() == Variant::STRING_NAME;
		} else if (type == "boolean") {
			ok = p_value.get_type() == Variant::BOOL;
		} else if (type == "number") {
			ok = p_value.get_type() == Variant::INT || p_value.get_type() == Variant::FLOAT;
		} else if (type == "integer") {
			if (p_value.get_type() == Variant::INT) {
				ok = true;
			} else if (p_value.get_type() == Variant::FLOAT) {
				const double d = p_value;
				ok = std::isfinite(d) && std::floor(d) == d;
			}
		}
		if (!ok) {
			if (type == "integer" && p_value.get_type() == Variant::FLOAT) {
				return describe(p_path) + " must be an integer, got a non-integer number (" + String(p_value) + ")";
			}
			return describe(p_path) + " must be " + (type == "integer" || type == "array" || type == "object" ? "an " : "a ") + type + ", got " + type_name_of(p_value);
		}
	}

	if (p_schema.has("enum")) {
		const Array options = p_schema["enum"];
		bool found = false;
		for (const Variant &o : options) {
			if (json_equal(o, p_value)) {
				found = true;
				break;
			}
		}
		if (!found) {
			PackedStringArray names;
			for (const Variant &o : options) {
				names.push_back(String(o));
			}
			return describe(p_path) + " must be one of: " + String(", ").join(names);
		}
	}

	if (p_value.get_type() == Variant::DICTIONARY) {
		const Dictionary value = p_value;
		const Dictionary props = p_schema.get("properties", Dictionary());
		const Variant additional = p_schema.get("additionalProperties", false);
		for (const Variant &k : value.keys()) {
			const String key = k;
			if (props.has(key)) {
				const String err = validate_value(value[k], props[key], child_path(p_path, key));
				if (!err.is_empty()) {
					return err;
				}
			} else if (additional.get_type() == Variant::DICTIONARY) {
				const String err = validate_value(value[k], additional, child_path(p_path, key));
				if (!err.is_empty()) {
					return err;
				}
			} else if (!(additional.get_type() == Variant::BOOL && bool(additional))) {
				// Strict by default: an undeclared argument is refused and named (design, section 7).
				const String where = p_path.is_empty() ? String("argument") : String("field");
				return "no " + where + " '" + child_path(p_path, key) + "' (it takes: " + join_keys(props) + ")";
			}
		}
		const Array required = p_schema.get("required", Array());
		for (const Variant &r : required) {
			if (!value.has(r)) {
				return "missing required " + describe(child_path(p_path, r));
			}
		}
	}

	if (p_value.get_type() == Variant::ARRAY && p_schema.has("items")) {
		const Array value = p_value;
		for (int i = 0; i < value.size(); i++) {
			const String err = validate_value(value[i], p_schema["items"], p_path + "[" + itos(i) + "]");
			if (!err.is_empty()) {
				return err;
			}
		}
	}
	return String();
}

Error RAHRegistry::_addon_id_for_folder(const String &p_folder, String &r_id) {
	// Folder names need not be valid tool prefixes (e.g. zylann.voxel).
	// Normalize only the fallback; an explicitly declared manifest id stays strict.
	r_id = p_folder.to_lower();
	for (int i = 0; i < r_id.length(); i++) {
		const char32_t c = r_id[i];
		if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_')) { r_id[i] = '_'; }
	}
	const String path = "res://addons/" + p_folder + "/rah_tools.cfg";
	if (FileAccess::exists(path)) {
		Ref<ConfigFile> config;
		config.instantiate();
		ERR_FAIL_COND_V_MSG(config->load(path) != OK, ERR_INVALID_DATA, "RAH: could not load " + path + ".");
		const Variant id = config->get_value("rah", "id", r_id);
		ERR_FAIL_COND_V_MSG(id.get_type() != Variant::STRING, ERR_INVALID_PARAMETER, "RAH: add-on id must be a string.");
		r_id = id;
	}
	ERR_FAIL_COND_V_MSG(!_is_valid_name(r_id), ERR_INVALID_PARAMETER, "RAH: add-on id must be [a-z0-9_].");
	return OK;
}

Error RAHRegistry::register_tool(const Dictionary &p_descriptor, const Callable &p_handler) {
	return _register_tool(p_descriptor, p_handler, false);
}

Error RAHRegistry::register_core_tool(const Dictionary &p_descriptor, const Callable &p_handler) {
	return _register_tool(p_descriptor, p_handler, true);
}

Error RAHRegistry::_register_tool(const Dictionary &p_descriptor, const Callable &p_handler, bool p_core) {
	ERR_FAIL_COND_V_MSG(p_descriptor.has("api") && (p_descriptor["api"].get_type() != Variant::INT || int64_t(p_descriptor["api"]) != 1), ERR_INVALID_PARAMETER, "RAH: unsupported descriptor api; expected integer 1.");
	for (const char *key : { "name", "addon_id", "title", "description" }) {
		ERR_FAIL_COND_V_MSG(p_descriptor.has(key) && p_descriptor[key].get_type() != Variant::STRING, ERR_INVALID_PARAMETER, String("RAH: '") + key + "' must be a string.");
	}
	for (const char *key : { "input_schema", "output_schema", "annotations" }) {
		ERR_FAIL_COND_V_MSG(p_descriptor.has(key) && p_descriptor[key].get_type() != Variant::DICTIONARY, ERR_INVALID_PARAMETER, String("RAH: '") + key + "' must be an object.");
	}
	for (const char *key : { "contexts", "requires" }) {
		ERR_FAIL_COND_V_MSG(p_descriptor.has(key) && p_descriptor[key].get_type() != Variant::ARRAY, ERR_INVALID_PARAMETER, String("RAH: '") + key + "' must be an array.");
	}
	ERR_FAIL_COND_V_MSG(p_descriptor.has("long_running") && p_descriptor["long_running"].get_type() != Variant::BOOL, ERR_INVALID_PARAMETER, "RAH: 'long_running' must be a boolean.");
	const String name = p_descriptor.get("name", "");
	ERR_FAIL_COND_V_MSG(!_is_valid_name(name), ERR_INVALID_PARAMETER, "RAH: tool name must be 1-64 characters of [a-z0-9_]: '" + name + "'.");
	ERR_FAIL_COND_V_MSG(tools.has(name), ERR_ALREADY_EXISTS, "RAH: a tool named '" + name + "' is already registered.");
	ERR_FAIL_COND_V_MSG(!p_handler.is_valid(), ERR_INVALID_PARAMETER, "RAH: tool '" + name + "' has no valid handler.");

	for (const Variant &k : p_descriptor.keys()) {
		ERR_FAIL_COND_V_MSG(k.get_type() != Variant::STRING, ERR_INVALID_PARAMETER, "RAH: descriptor keys must be strings.");
		static const char *known[] = { "name", "addon_id", "title", "description", "input_schema", "output_schema", "annotations", "contexts", "requires", "long_running", "api" };
		ERR_FAIL_COND_V_MSG(!in_list(String(k), known), ERR_INVALID_PARAMETER, "RAH: tool '" + name + "' has an unknown descriptor key '" + String(k) + "'.");
	}

	String addon_id = p_descriptor.get("addon_id", "");
	bool compiled_addon = false;
	if (!p_core) {
		Object *handler_object = p_handler.get_object();
		Ref<Script> handler_script;
		if (handler_object) {
			handler_script = handler_object->get_script();
		}
		if (handler_script.is_valid()) {
			const String path = handler_script->get_path().simplify_path();
			const String relative = path.trim_prefix("res://addons/");
			const int slash = relative.find("/");
			ERR_FAIL_COND_V_MSG(!path.begins_with("res://addons/") || slash <= 0, ERR_INVALID_PARAMETER, "RAH: a script handler must be under res://addons/<folder>/.");
			String detected;
			const Error error = _addon_id_for_folder(relative.substr(0, slash), detected);
			if (error != OK) {
				return error;
			}
			ERR_FAIL_COND_V_MSG(p_descriptor.has("addon_id") && addon_id != detected, ERR_INVALID_PARAMETER, "RAH: descriptor add-on id does not match its handler's add-on.");
			addon_id = detected;
		} else {
			compiled_addon = true;
			ERR_FAIL_COND_V_MSG(addon_id.is_empty(), ERR_INVALID_PARAMETER, "RAH: a compiled handler must declare addon_id for an enabled project add-on.");
			const HashMap<String, String> addon_folders = _project_addon_folders();
			ERR_FAIL_COND_V_MSG(!addon_folders.has(addon_id), ERR_INVALID_PARAMETER, "RAH: compiled handler addon_id must match an enabled project add-on.");
			// Extension handlers prove their folder through the library that registers their
			// class. Engine-module handlers stay declarative (section 9).
			const String owner = handler_object ? _extension_folder_for_class(handler_object->get_class_name()) : String();
			ERR_FAIL_COND_V_MSG(!owner.is_empty() && owner != addon_folders[addon_id], ERR_INVALID_PARAMETER, "RAH: compiled handler addon_id must name the add-on whose extension implements the handler.");
		}
	}
	if (!addon_id.is_empty()) {
		ERR_FAIL_COND_V_MSG(!_is_valid_name(addon_id), ERR_INVALID_PARAMETER, "RAH: add-on id must be [a-z0-9_]: '" + addon_id + "'.");
		ERR_FAIL_COND_V_MSG(!name.begins_with(addon_id + "_"), ERR_INVALID_PARAMETER, "RAH: tool '" + name + "' must start with its add-on id '" + addon_id + "_'.");
	}

	const String description = p_descriptor.get("description", "");
	ERR_FAIL_COND_V_MSG(description.strip_edges().is_empty(), ERR_INVALID_PARAMETER, "RAH: tool '" + name + "' needs a description.");

	Dictionary input_schema = Dictionary(p_descriptor.get("input_schema", Dictionary())).duplicate(true);
	if (!input_schema.has("type")) {
		input_schema["type"] = "object";
	}
	ERR_FAIL_COND_V_MSG(input_schema["type"].get_type() != Variant::STRING || String(input_schema["type"]) != "object", ERR_INVALID_PARAMETER, "RAH: tool '" + name + "': input_schema must be of type object.");
	String err = _check_schema_definition(input_schema, name + ".input_schema");
	ERR_FAIL_COND_V_MSG(!err.is_empty(), ERR_INVALID_PARAMETER, "RAH: " + err);
	if (p_descriptor.has("output_schema")) {
		err = _check_schema_definition(p_descriptor["output_schema"], name + ".output_schema");
		ERR_FAIL_COND_V_MSG(!err.is_empty(), ERR_INVALID_PARAMETER, "RAH: " + err);
		const Dictionary schema = p_descriptor["output_schema"];
		ERR_FAIL_COND_V_MSG(String(schema.get("type", "")) != "object", ERR_INVALID_PARAMETER, "RAH: output_schema must be of type object.");
	}

	const Dictionary annotations = p_descriptor.get("annotations", Dictionary());
	for (const Variant &k : annotations.keys()) {
		ERR_FAIL_COND_V_MSG(k.get_type() != Variant::STRING, ERR_INVALID_PARAMETER, "RAH: annotation names must be strings.");
		ERR_FAIL_COND_V_MSG(annotations[k].get_type() != (String(k) == "title" ? Variant::STRING : Variant::BOOL), ERR_INVALID_PARAMETER, "RAH: annotation '" + String(k) + "' has the wrong type.");
		ERR_FAIL_COND_V_MSG(!in_list(String(k), ANNOTATION_KEYS), ERR_INVALID_PARAMETER, "RAH: tool '" + name + "' has an unknown annotation '" + String(k) + "' (use MCP names such as destructiveHint).");
	}

	Array contexts = p_descriptor.get("contexts", Array());
	if (contexts.is_empty()) {
		contexts.push_back("data");
		contexts.push_back("gpu");
	}
	for (const Variant &c : contexts) {
		ERR_FAIL_COND_V_MSG(c.get_type() != Variant::STRING || !in_list(String(c), CONTEXTS), ERR_INVALID_PARAMETER, "RAH: tool '" + name + "' has an unknown context '" + String(c) + "'.");
	}
	const Array requirements = p_descriptor.get("requires", Array());
	for (const Variant &r : requirements) {
		const String requirement = r.get_type() == Variant::STRING ? String(r) : String();
		ERR_FAIL_COND_V_MSG(r.get_type() != Variant::STRING || (!in_list(requirement, REQUIRES) && !(requirement.begins_with("dependency:") && requirement.length() > 11)), ERR_INVALID_PARAMETER, "RAH: tool '" + name + "' has an unknown requirement '" + String(r) + "'.");
	}

	Tool tool;
	tool.name = name;
	tool.addon_id = addon_id;
	tool.core = p_core;
	tool.compiled_addon = compiled_addon;
	tool.handler = p_handler;
	if (p_descriptor.has("output_schema")) {
		tool.handler_output_schema = _normalize_schema(p_descriptor["output_schema"]);
	}
	Dictionary d = p_descriptor.duplicate(true);
	if (!addon_id.is_empty()) {
		d["addon_id"] = addon_id;
	}
	d["input_schema"] = _normalize_schema(input_schema);
	if (!bool(annotations.get("readOnlyHint", false))) {
		Dictionary output = d.get("output_schema", Dictionary());
		if (output.is_empty()) {
			output["type"] = "object";
			output["additionalProperties"] = true;
		}
		Dictionary props = output.get("properties", Dictionary());
		// Empty schemas allow null transaction and arbitrary nested engine reports.
		Dictionary pipeline_field;
		pipeline_field["additionalProperties"] = true;
		for (const String &key : { String("transaction"), String("new_warnings"), String("invariants"), String("invariant_warnings"), String("dependents_checked"), String("dependents_capped"), String("stale_scenes"), String("stale_scripts"), String("restart_recommended"), String("save_warnings") }) {
			props[key] = pipeline_field.duplicate();
		}
		output["properties"] = props;
		d["output_schema"] = output;
	}
	if (d.has("output_schema")) {
		Dictionary output = d["output_schema"];
		Dictionary properties = output.get("properties", Dictionary());
		Dictionary messages;
		messages["type"] = "array";
		Dictionary item;
		item["type"] = "object";
		item["additionalProperties"] = true;
		messages["items"] = item;
		if (!properties.has("notices")) { properties["notices"] = messages; }
		if (!properties.has("recommendations")) { properties["recommendations"] = messages; }
		output["properties"] = properties;
		d["output_schema"] = _normalize_schema(output);
	}
	d["contexts"] = contexts;
	d["requires"] = requirements;
	tool.descriptor = d;
	tools[name] = tool;
	order.push_back(name);
	revision++;
	emit_signal(SNAME("tools_changed"));
	return OK;
}

int RAHRegistry::unregister_tools(const String &p_addon_id) {
	ERR_FAIL_COND_V_MSG(p_addon_id.is_empty(), 0, "RAH: unregister_tools needs an add-on id.");
	Vector<String> owned;
	for (const KeyValue<String, Job> &job : jobs) {
		if (job.value.owner == p_addon_id && job.value.state == "running") { owned.push_back(job.key); }
	}
	for (const String &id : owned) { _abort_job(id, "owner_unregistered"); }
	int removed = 0;
	for (int i = order.size() - 1; i >= 0; i--) {
		const String name = order[i];
		if (tools[name].addon_id == p_addon_id) {
			tools.erase(name);
			order.remove_at(i);
			removed++;
		}
	}
	if (removed > 0) {
		if (generated_tools) { generated_tools->forget(p_addon_id); }
		addon_paths.erase(p_addon_id);
		enabled_addons.erase(p_addon_id);
		revision++;
		emit_signal(SNAME("tools_changed"));
	}
	return removed;
}

bool RAHRegistry::has_tool(const String &p_name) const {
	return tools.has(p_name);
}

PackedStringArray RAHRegistry::get_denied_capabilities() const {
	PackedStringArray denied;
	for (const String &item : OS::get_singleton()->get_environment("RAH_DENY").split(",", false)) {
		const String capability = item.strip_edges();
		if (!capability.is_empty() && !denied.has(capability)) {
			denied.push_back(capability);
		}
	}
	return denied;
}

PackedStringArray RAHRegistry::get_tool_names() const {
	PackedStringArray names;
	for (const String &n : order) {
		names.push_back(n);
	}
	return names;
}

Dictionary RAHRegistry::get_tool_descriptor(const String &p_name) const {
	ERR_FAIL_COND_V(!tools.has(p_name), Dictionary());
	return tools[p_name].descriptor.duplicate(true);
}

Array RAHRegistry::get_addon_groups() const {
	Array groups;
	HashSet<String> seen;
	Vector<String> ids;
	for (const String &name : order) {
		if (!tools[name].core) { ids.push_back(tools[name].addon_id); }
	}
	for (const KeyValue<String, String> &entry : addon_paths) { ids.push_back(entry.key); }
	for (const String &id : ids) {
		if (seen.has(id)) {
			continue;
		}
		seen.insert(id);
		Array names;
		Array generated;
		for (const String &member : order) {
			if (!tools[member].core && tools[member].addon_id == id) {
				names.push_back(member);
				if (tools[member].generated) { generated.push_back(member); }
			}
		}
		Dictionary group;
		group["id"] = id;
		group["tools"] = names;
		group["enabled"] = enabled_addons.has(id);
		group["generated"] = generated;
		if (generated_tools) { group.merge(generated_tools->state(id), true); }
		if (adapters) {
			const Dictionary info = adapters->group_info(id);
			if (!info.is_empty()) { group["adapters"] = info; }
		}
		groups.push_back(group);
	}
	return groups;
}

Dictionary RAHRegistry::set_addons_enabled(const Array &p_addons, bool p_enabled) {
	refresh_generated_tools();
	const Array groups = get_addon_groups();
	for (const Variant &id : p_addons) {
		bool found = false;
		for (const Dictionary &group : groups) {
			found = found || group["id"] == id;
		}
		if (!found) {
			Dictionary details;
			details["code"] = "not_found";
			return make_error("unknown add-on group '" + String(id) + "'", details);
		}
	}
	bool changed = false;
	for (const String &id : p_addons) {
		if (enabled_addons.has(id) != p_enabled) {
			if (p_enabled) {
				enabled_addons.insert(id);
			} else {
				enabled_addons.erase(id);
			}
			changed = true;
		}
	}
	if (changed) {
		refresh_generated_tools();
		revision++;
		emit_signal(SNAME("tools_changed"));
	}
	Dictionary result;
	// M6D-D11: enabling an add-on with unverified adapter ops starts their verification in the background.
	if (p_enabled && adapters) {
		bool has_adapter = false;
		for (const Variant &id : p_addons) { has_adapter = has_adapter || !adapters->group_info(id).is_empty(); }
		if (has_adapter) { result["adapter_jobs"] = adapters->on_enabled(p_addons); }
	}
	return result;
}

Array RAHRegistry::get_mcp_tool_list() const {
	Array list;
	for (const String &n : order) {
		if (!tools[n].core && !enabled_addons.has(tools[n].addon_id)) {
			continue;
		}
		const Dictionary d = tools[n].descriptor;
		Dictionary t;
		t["name"] = n;
		if (d.has("title")) {
			t["title"] = d["title"];
		}
		t["description"] = d["description"];
		t["inputSchema"] = d["input_schema"];
		if (bool(d.get("long_running", false))) {
			Dictionary job_id;
			job_id["type"] = "string";
			Dictionary properties;
			properties["job"] = job_id;
			Dictionary messages;
			messages["type"] = "array";
			Dictionary item;
			item["type"] = "object";
			item["additionalProperties"] = true;
			messages["items"] = item;
			properties["notices"] = messages;
			properties["recommendations"] = messages;
			Dictionary acknowledgement;
			acknowledgement["type"] = "object";
			acknowledgement["properties"] = properties;
			acknowledgement["required"] = Array{ "job" };
			acknowledgement["additionalProperties"] = false;
			t["outputSchema"] = acknowledgement;
		} else if (d.has("output_schema")) {
			t["outputSchema"] = d["output_schema"];
		}
		if (d.has("annotations")) {
			t["annotations"] = d["annotations"];
		}
		Dictionary meta;
		meta["rah/contexts"] = d["contexts"];
		meta["rah/requires"] = d["requires"];
		meta["rah/long_running"] = d.get("long_running", false);
		if (adapters) { meta.merge(adapters->tool_meta(n), true); }
		t["_meta"] = meta;
		list.push_back(t);
	}
	return list;
}

Dictionary RAHRegistry::make_error(const String &p_message, const Dictionary &p_details) const {
	Dictionary e;
	e["__rah_error"] = true;
	e["message"] = p_message;
	if (!p_details.is_empty()) {
		e["details"] = p_details;
	}
	return e;
}

bool RAHRegistry::is_error(const Variant &p_value) {
	if (p_value.get_type() != Variant::DICTIONARY) {
		return false;
	}
	const Dictionary d = p_value;
	return d.has("__rah_error") && bool(d["__rah_error"]);
}

bool RAHRegistry::_live_context() const {
	if (live_override >= 0) {
		return live_override == 1;
	}
	Engine *engine = Engine::get_singleton();
	return engine && engine->is_editor_hint() && !engine->is_project_manager_hint() &&
			OS::get_singleton()->get_environment("RAH_STATE_DIR").is_empty() && !RAHMCPServer::is_active();
}

// Text tabs track their own saved versions. Public discovery must not
// invoke project plugins, even in the sandbox.
static bool has_unsaved_text() {
	if (!EditorNode::get_singleton()) { return false; }
	EditorData &data = EditorNode::get_editor_data();
	for (int i = 0; i < data.get_editor_plugin_count(); i++) {
		EditorPlugin *plugin = data.get_editor_plugin(i);
		if ((Object::cast_to<ScriptEditorPlugin>(plugin) || Object::cast_to<ShaderEditorPlugin>(plugin)) &&
				!plugin->get_unsaved_status().is_empty()) {
			return true;
		}
	}
	return false;
}

Dictionary RAHRegistry::call_tool(const String &p_name, const Variant &p_arguments) {
	poll_jobs();
	Dictionary out;
	out["ok"] = false;
	out["protocol_error"] = false;
	// M6C-D38: a person's editor runs the live policy. It never scans add-ons or collects add-on notices.
	const bool live = _live_context();
	if (!live && !has_deferred() && write_job.is_empty()) { refresh_generated_tools(); }
	if (generated_tools && !live) {
		const Array notices = generated_tools->take_notices();
		if (!notices.is_empty()) { out["notices"] = notices; }
	}
	if (adapters && !live) {
		const Array notices = adapters->take_notices();
		if (!notices.is_empty()) {
			Array all = out.get("notices", Array());
			all.append_array(notices);
			out["notices"] = all;
		}
	}

	const Tool *tool = tools.getptr(p_name);
	if (tool && !tool->core && !live && !enabled_addons.has(tool->addon_id)) {
		out["error"] = "add-on '" + tool->addon_id + "' is hidden; use addons_enable to enable its tools";
		Dictionary details;
		details["code"] = "not_enabled";
		details["addon"] = tool->addon_id;
		out["details"] = details;
		return out;
	}
	// M6D-D11..D13: an adapter tool, or a generated tool an adapter verified, runs only while it is verified.
	if (tool && adapters && !live && adapters->gate(p_name, out)) {
		return out;
	}

	if (has_deferred() && !accepts_during_run(p_name)) {
		out["error"] = "a native editor operation is awaiting the next frame";
		Dictionary details;
		details["code"] = "busy";
		out["details"] = details;
		return out;
	}

	if (!tools.has(p_name)) {
		if (generated_tools && generated_tools->stale_call(p_name, out)) { return out; }
		if (generated_tools && out.has("notices")) { generated_tools->restore_notices(out["notices"]); out.erase("notices"); }
		out["protocol_error"] = true;
		out["error"] = "unknown tool '" + p_name + "'";
		return out;
	}
	Variant args_v = p_arguments;
	if (args_v.get_type() != Variant::DICTIONARY) {
		if (generated_tools && out.has("notices")) { generated_tools->restore_notices(out["notices"]); out.erase("notices"); }
		out["protocol_error"] = true;
		out["error"] = "arguments must be an object";
		return out;
	}
	// User handlers can unregister this entry during dispatch.
	const Callable handler = tools[p_name].handler;
	const Dictionary descriptor = tools[p_name].descriptor.duplicate(true);
	const Dictionary output_schema = tools[p_name].handler_output_schema.duplicate(true);
	const PackedStringArray denied = get_denied_capabilities();
	// M6D-D9: a verified method route also needs what its adapter op measured, so RAH_DENY blocks the bound tool too.
	Array requirements = Array(descriptor.get("requires", Array())).duplicate();
	if (adapters) { requirements.append_array(adapters->required_capabilities(p_name)); }
	for (const Variant &requirement : requirements) {
		if (denied.has(requirement)) {
			out["error"] = "capability '" + String(requirement) + "' is denied for this session";
			Dictionary details;
			details["code"] = "denied";
			details["capability"] = requirement;
			out["details"] = details;
			return out;
		}
	}
	const String err = validate_value(args_v, descriptor["input_schema"], "");
	if (!err.is_empty()) {
		if (generated_tools && out.has("notices")) { generated_tools->restore_notices(out["notices"]); out.erase("notices"); }
		out["protocol_error"] = true;
		out["error"] = p_name + ": " + err;
		return out;
	}
	// M6C-D38..D43: live calls bypass the write pipeline and the GPU switch; the policy decides everything else.
	if (live) {
		return RAHLive::call(this, p_name, args_v, tools[p_name].core, handler, descriptor, output_schema, out);
	}

	const bool game_gpu = p_name == "game_run" && RAHGamePlan::needs_gpu(args_v);
	// Between interactive requests the game still owns the debugger and workspace.
	if (RAHGameTools *games = RAHGameTools::get_singleton(); games && games->interactive() &&
			!accepts_during_run(p_name) && (p_name != "game_run" || game_gpu)) {
		out["error"] = "stop the interactive game before other editor operations";
		Dictionary details;
		details["code"] = "busy";
		out["details"] = details;
		return out;
	}
	const Array contexts = descriptor["contexts"];
	const bool gpu_only = Array(descriptor["requires"]).has("gpu") || (contexts.has("gpu") && !contexts.has("data"));
	if ((gpu_only || game_gpu) && (!DisplayServer::get_singleton() || DisplayServer::get_singleton()->get_name() == "headless")) {
		const Array blockers = _switch_blockers();
		const bool dirty = has_unsaved_text();
		if (dirty || !blockers.is_empty()) {
			out["error"] = dirty ? "save or discard unsaved text before switching to GPU mode" :
					"tool requires GPU mode, but switching is refused while jobs are running or have an uncollected result; finish them and fetch job_result first";
			Dictionary details;
			details["code"] = "mode_switch_blocked";
			details["mode"] = "gpu";
			details["jobs"] = blockers;
			details["unsaved"] = dirty;
			out["details"] = details;
			return out;
		}
		out["error"] = "tool requires GPU mode";
		Dictionary details;
		details["code"] = "mode_required";
		details["mode"] = "gpu";
		out["details"] = details;
		out["mode_required"] = "gpu";
		return out;
	}

	const bool mutating = !bool(Dictionary(descriptor.get("annotations", Dictionary())).get("readOnlyHint", false));
	if ((mutating || p_name == "game_run" || p_name == "game_run_template" || p_name == "project_export") && !write_job.is_empty()) {
		out["error"] = "a write job holds the write lock";
		Dictionary details;
		details["code"] = "busy";
		details["job"] = write_job;
		if (const Job *holder = jobs.getptr(write_job); holder && !holder->quarantine_reason.is_empty()) {
			out["error"] = "aborted job '" + write_job + "' quarantines writes: " + holder->quarantine_reason;
			details["quarantine"] = true;
			details["reason"] = holder->quarantine_reason;
		}
		out["details"] = details;
		return out;
	}
	if (bool(descriptor.get("long_running", false))) {
		uint8_t random[16];
		if (OS::get_singleton()->get_entropy(random, sizeof(random)) != OK) {
			out["error"] = "could not allocate a random job id";
			return out;
		}
		const String id = "job-" + String::hex_encode_buffer(random, sizeof(random));
		Job job;
		job.tool = p_name;
		job.owner = tools[p_name].addon_id;
		job.handler = handler;
		job.arguments = args_v;
		job.schema = output_schema;
		job.context.instantiate();
		job.context->set_tool_name(p_name);
		job.started = Time::get_singleton()->get_unix_time_from_system();
		job.write = write_pipeline && mutating;
		jobs[id] = job;
		// Reserve before returning the acknowledgement, including before dispatch.
		if (mutating) { write_job = id; }
		callable_mp(this, &RAHRegistry::_start_job).call_deferred(id);
		Dictionary result;
		result["job"] = id;
		out["ok"] = true;
		out["result"] = result;
		return out;
	}

	Ref<RAHCallContext> ctx;
	ctx.instantiate();
	ctx->set_tool_name(p_name);
	const Variant *argptrs[2] = { &args_v, nullptr };
	Variant ctx_v = ctx;
	argptrs[1] = &ctx_v;
	bool count_valid = false;
	const int argc = handler.get_argument_count(&count_valid) >= 2 ? 2 : 1;

	// Allow-listed calls preserve the pending run's capture and transaction.
	if (accepts_run_control()) {
		Variant ret;
		Callable::CallError ce;
		handler.callp(argptrs, argc, ret, ce);
		if (ce.error != Callable::CallError::CALL_OK) { ret = make_error("concurrent run handler failed"); }
		return _finish_call(p_name, args_v, ret, output_schema, false, out, false);
	}

	RAHLogCapture *capture = RAHLogCapture::get_singleton();
	if (capture) {
		out["late_log"] = capture->take_late();
		capture->begin();
	}

	Variant ret;
	Callable::CallError ce;
	// Delivery publishes outside the workspace. Its exclusive rename is the commit point.
	const bool delivery = p_name == "project_snapshot" || p_name == "project_materialize" || p_name == "project_package" || p_name == "artifact_collect";
	const bool write = write_pipeline && !delivery && p_name != "handoff_apply" && p_name != "handoff_revert" && p_name != "live_call" && !bool(Dictionary(descriptor.get("annotations", Dictionary())).get("readOnlyHint", false));
	Dictionary failure;
	if (write) {
		failure = write_pipeline->begin(p_name);
	}
	if (failure.is_empty()) {
		handler.callp(argptrs, argc, ret, ce);
	} else {
		ret = failure;
	}
	if (ce.error != Callable::CallError::CALL_OK) {
		ret = make_error("the tool's handler could not be called: " + Variant::get_callable_error_text(handler, argptrs, argc, ce));
	}
	if (has_deferred() && !is_error(ret)) {
		deferred_tool = p_name;
		deferred_arguments = args_v;
		deferred_schema = output_schema;
		// Dictionary assignment shares storage. Keep the outgoing deferred marker
		// out of the final envelope, or MCP will keep waiting after completion.
		deferred_output = out.duplicate();
		deferred_write = write && failure.is_empty();
		out["deferred"] = true;
		return out;
	}
	return _finish_call(p_name, args_v, ret, output_schema, write && failure.is_empty(), out);
}

void RAHRegistry::_start_job(const String &p_id) {
	Job *job = jobs.getptr(p_id);
	if (!job || job->state != "running" || job->begun) { return; }
	const Tool *tool = tools.getptr(job->tool);
	if (!tool || tool->addon_id != job->owner || tool->handler != job->handler) {
		_abort_job(p_id, "not_found");
		return;
	}
	if (!tool->core && !enabled_addons.has(tool->addon_id)) {
		_abort_job(p_id, "not_enabled");
		return;
	}
	const PackedStringArray denied = get_denied_capabilities();
	Array requirements = Array(tool->descriptor.get("requires", Array())).duplicate();
	if (adapters) { requirements.append_array(adapters->required_capabilities(job->tool)); }
	for (const Variant &requirement : requirements) {
		if (denied.has(String(requirement))) { _abort_job(p_id, "denied"); return; }
	}
	if (!job->handler.is_valid()) { _abort_job(p_id, "owner_unregistered"); return; }
	job->begun = true;
	if (RAHLogCapture *capture = RAHLogCapture::get_singleton()) { capture->begin_job(p_id); }
	// Begin and handlers can run editor callbacks which rehash the maps.
	const Callable handler = job->handler;
	const Variant args = job->arguments;
	const Variant ctx = job->context;
	const String tool_name = job->tool;
	const bool write = job->write;
	Variant result;
	jobs[p_id].executing = true; // begin can pump owner-unregistration callbacks.
	if (write) {
		const Dictionary failure = write_pipeline->begin(tool_name);
		if (!failure.is_empty()) {
			jobs[p_id].executing = false;
			_complete_job(failure, p_id);
			return;
		}
		jobs[p_id].transaction_open = true;
	}
	if (!jobs[p_id].abort_code.is_empty()) {
		jobs[p_id].executing = false;
		_settle_abort(p_id);
		return;
	}
	const Variant *argptrs[2] = { &args, &ctx };
	bool valid = false;
	const int argc = handler.get_argument_count(&valid) >= 2 ? 2 : 1;
	Callable::CallError error;
	starting_job = p_id;
	handler.callp(argptrs, argc, result, error);
	starting_job = String();
	jobs[p_id].executing = false;
	if (jobs[p_id].state != "running") { return; }
	if (error.error != Callable::CallError::CALL_OK) {
		result = make_error("the job's handler could not be called: " + Variant::get_callable_error_text(handler, argptrs, argc, error));
	}
	Object *object = result.get_type() == Variant::OBJECT ? (Object *)result : nullptr;
	if (object) {
		jobs[p_id].coroutine = result;
	}
	if (!jobs[p_id].abort_code.is_empty()) {
		_settle_abort(p_id);
		return;
	}
	if (object) {
		if (object->get_class_name() != SNAME("GDScriptFunctionState")) {
			_abort_job(p_id, "unsupported");
			return;
		}
		if (object->connect(SNAME("completed"), callable_mp(this, &RAHRegistry::_complete_job).bind(p_id), CONNECT_ONE_SHOT) == OK) {
			return;
		}
		_abort_job(p_id, "unsupported");
		return;
	}
	if (result.get_type() == Variant::DICTIONARY && Dictionary(result).has("__rah_pending_job")) {
		// A native handler (adapter record or verify) answers when the launcher's replay ends.
		jobs[p_id].native_pending = true;
		return;
	}
	_complete_job(result, p_id);
}

void RAHRegistry::_complete_job(const Variant &p_result, const String &p_id) {
	Job *job = jobs.getptr(p_id);
	if (!job) { return; }
	if (job->state != "running") {
		// A quarantined continuation has now returned; its writes were external.
		job->quarantined_state = ObjectID();
		job->quarantine_reason = String();
		if (write_job == p_id) { write_job = String(); }
		return;
	}
	if (!job->abort_code.is_empty() && !job->settling) {
		job->coroutine = Variant(); // Completion proves the segment returned.
		_settle_abort(p_id);
		return;
	}
	if (job->settling) { return; }
	job->settling = true;
	Variant result = p_result;
	RAHLogCapture *capture = RAHLogCapture::get_singleton();
	if (result.get_type() != Variant::DICTIONARY) {
		result = make_error(result.get_type() == Variant::NIL ? "job handler returned no result" : "job handler must return a Dictionary");
	}
	Dictionary output;
	output["ok"] = false;
	output["protocol_error"] = false;
	// Copy metadata: finishing a write can pump editor callbacks and rehash jobs.
	const String tool_name = job->tool;
	const Dictionary arguments = job->arguments;
	const Dictionary schema = job->schema;
	const bool write = job->transaction_open;
	job->transaction_open = false; // Claim cleanup before finish pumps callbacks.
	output = _finish_call(tool_name, arguments, result, schema, write, output, false);
	if (capture) { output["log"] = capture->end_job(p_id); }
	output["log_scope"] = "window, not attributed";
	Job &completed = jobs[p_id];
	completed.output = output;
	completed.state = completed.context->is_cancelled() ? "cancelled" : bool(output["ok"]) ? "done" : "failed";
	completed.finished = Time::get_singleton()->get_unix_time_from_system();
	if (completed.state == "done") { completed.context->report_progress(1.0, completed.context->get_message()); }
	completed.handler = Callable();
	completed.coroutine = Variant();
	if (write_job == p_id && completed.quarantine_reason.is_empty()) { write_job = String(); }
}

void RAHRegistry::_abort_job(const String &p_id, const String &p_code, bool p_cancelled) {
	Job *job = jobs.getptr(p_id);
	if (!job || job->state != "running" || job->settling || !job->abort_code.is_empty()) { return; }
	job->abort_code = p_code;
	job->abort_cancelled = p_cancelled;
	if (p_cancelled) { job->context->cancel(); }
	if (job->executing) { return; } // Self-unregistration: settle after callp returns.
	Object *state = job->coroutine.get_validated_object();
	if (state && (job->write || job->transaction_open || write_job == p_id) && !sever_continuation(state, false)) {
		// An unobservable chain may currently be executing a resumed segment.
		observe_completion(state, callable_mp(this, &RAHRegistry::_complete_job).bind(Variant(), p_id));
		callable_mp(this, &RAHRegistry::_settle_abort).bind(p_id).call_deferred();
		return;
	}
	_settle_abort(p_id);
}

void RAHRegistry::_settle_abort(const String &p_id) {
	Job *job = jobs.getptr(p_id);
	if (!job || job->state != "running" || job->settling || job->executing || job->abort_code.is_empty()) { return; }
	const String code = job->abort_code;
	const bool cancelled = job->abort_cancelled;
	const Variant continuation = job->coroutine; // Only until disconnection/settlement.
	Object *state = continuation.get_validated_object();
	if (state && !sever_continuation(state)) {
		job->quarantined_state = state->get_instance_id();
		job->quarantine_reason = "continuation cannot be verified as a suspended GDScript signal-await chain";
		// Quarantined awaitables can declare completed with zero or many args.
		// Ignore their payload; only terminal completion releases the reservation.
		observe_completion(state, callable_mp(this, &RAHRegistry::_complete_job).bind(Variant(), p_id));
	}
	Dictionary details;
	details["code"] = code;
	job->abort_code = String(); // Allow _complete_job to settle exactly once.
	_complete_job(make_error("job aborted: " + code, details), p_id);
	// Owner loss/shutdown is a failure even after a cooperative cancel request.
	if (!cancelled) { jobs[p_id].state = "failed"; }
}

void RAHRegistry::poll_jobs() {
	// A nested main-loop iteration (a ProgressDialog during a step or a save) must not poll again.
	if (polling_jobs) { return; }
	polling_jobs = true;
	Vector<String> orphaned;
	for (KeyValue<String, Job> &job : jobs) {
		if (job.value.state == "running" && !job.value.handler.is_valid()) { orphaned.push_back(job.key); }
		if (!job.value.quarantine_reason.is_empty() && !ObjectDB::get_instance(job.value.quarantined_state)) {
			job.value.quarantined_state = ObjectID();
			job.value.quarantine_reason = String();
			if (write_job == job.key) { write_job = String(); }
		}
	}
	for (const String &id : orphaned) { _abort_job(id, "owner_unregistered"); }
	if (adapters) { adapters->poll(); }
	polling_jobs = false;
}

void RAHRegistry::shutdown_jobs() {
	Vector<String> running;
	for (const KeyValue<String, Job> &job : jobs) {
		if (job.value.state == "running") { running.push_back(job.key); }
	}
	for (const String &id : running) { _abort_job(id, "owner_unregistered"); }
}

Dictionary RAHRegistry::job_status(const Dictionary &p_args) const {
	const String id = p_args["job"];
	const Job *job = jobs.getptr(id);
	if (!job) {
		Dictionary details;
		details["code"] = "not_found";
		return make_error("unknown job '" + id + "'", details);
	}
	Dictionary status;
	status["job"] = id;
	status["tool"] = job->tool;
	status["state"] = job->state;
	if (!job->quarantine_reason.is_empty()) {
		Dictionary quarantine;
		quarantine["job"] = id;
		quarantine["reason"] = job->quarantine_reason;
		status["quarantine"] = quarantine;
	}
	status["progress"] = job->context->get_progress();
	status["message"] = job->context->get_message();
	status["started"] = job->started;
	status["finished"] = job->state == "running" ? Variant() : Variant(job->finished);
	return status;
}

Array RAHRegistry::_switch_blockers() const {
	Vector<String> ids;
	for (const KeyValue<String, Job> &job : jobs) {
		if (job.value.state == "running" || !job.value.collected) { ids.push_back(job.key); }
	}
	ids.sort();
	Array blockers;
	for (const String &id : ids) { blockers.push_back(id); }
	return blockers;
}

Dictionary RAHRegistry::check_project_switch() const {
	if (RAHGameTools *games = RAHGameTools::get_singleton(); games && games->interactive()) {
		Dictionary details;
		details["code"] = "project_switch_blocked";
		return make_error("stop the interactive game before switching projects", details);
	}
	const Array blockers = _switch_blockers();
	EditorUndoRedoManager *manager = EditorUndoRedoManager::get_singleton();
	EditorData &data = EditorNode::get_editor_data();
	bool dirty = manager->has_history(EditorUndoRedoManager::GLOBAL_HISTORY) && manager->is_history_unsaved(EditorUndoRedoManager::GLOBAL_HISTORY);
	for (int i = 0; i < data.get_edited_scene_count() && !dirty; i++) {
		dirty = manager->is_history_unsaved(data.get_scene_history_id(i));
	}
	dirty = dirty || has_unsaved_text();
	if (dirty || !blockers.is_empty()) {
		Dictionary details;
		details["code"] = "project_switch_blocked";
		details["jobs"] = blockers;
		details["unsaved"] = dirty;
		return make_error(dirty ? "save or discard unsaved changes before switching projects" : "finish jobs and fetch job_result before switching projects", details);
	}
	return Dictionary();
}

Array RAHRegistry::job_list(const Dictionary &p_args) const {
	Array list;
	for (const KeyValue<String, Job> &job : jobs) {
		Dictionary args;
		args["job"] = job.key;
		list.push_back(job_status(args));
	}
	return list;
}

Variant RAHRegistry::job_result(const Dictionary &p_args) const {
	const String id = p_args["job"];
	const Job *job = jobs.getptr(id);
	if (!job) { return job_status(p_args); }
	if (job->state == "running") {
		Dictionary details;
		details["code"] = "busy";
		return make_error("job is still running; use job_status", details);
	}
	job->collected = true;
	if (bool(job->output["ok"])) { return job->output["result"]; }
	return make_error(job->output["error"], job->output.get("details", Dictionary()));
}

Dictionary RAHRegistry::job_cancel(const Dictionary &p_args) {
	const String id = p_args["job"];
	Job *job = jobs.getptr(id);
	if (!job) { return job_status(p_args); }
	if (job->state == "running") {
		job->context->cancel();
		// An adapter job's replay editor is stopped by the launcher; its reply completes the job.
		if (adapters && adapters->owns_job(id)) { adapters->cancel_job(id); }
		if (bool(p_args.get("force", false))) { _abort_job(id, "cancelled", true); }
	}
	return job_status(p_args);
}

Dictionary RAHRegistry::complete_deferred() {
	const Callable completion = deferred_completion;
	deferred_completion = Callable();
	Variant result;
	Callable::CallError error;
	completion.callp(nullptr, 0, result, error);
	if (error.error != Callable::CallError::CALL_OK) {
		result = make_error("native deferred completion failed");
	}
	if (has_deferred() && error.error == Callable::CallError::CALL_OK && !is_error(result)) {
		Dictionary pending;
		pending["deferred"] = true;
		return pending;
	}
	deferred_completion = Callable();
	Dictionary output = _finish_call(deferred_tool, deferred_arguments, result, deferred_schema, deferred_write, deferred_output);
	deferred_tool = String();
	deferred_arguments = Dictionary();
	deferred_schema = Dictionary();
	deferred_output = Dictionary();
	deferred_write = false;
	return output;
}

Dictionary RAHRegistry::_finish_call(const String &p_name, const Dictionary &p_args, Variant p_result, const Dictionary &p_schema, bool p_write, Dictionary p_output, bool p_end_capture) {
	if (p_end_capture && p_result.get_type() == Variant::NIL) {
		RAHLogCapture *capture = RAHLogCapture::get_singleton();
		if (capture && capture->has_captured_error()) {
			p_result = make_error("handler returned null after logging an error");
		}
	}
	if (p_result.get_type() == Variant::OBJECT) {
		Object *object = p_result;
		if (object && object->get_class_name() == StringName("GDScriptFunctionState")) {
			Dictionary details;
			details["code"] = "unsupported";
			p_result = make_error("coroutine handlers require long_running jobs; later writes are recorded as external transactions", details);
		}
	}
	if (!is_error(p_result) && !p_schema.is_empty()) {
		if (p_result.get_type() != Variant::DICTIONARY) {
			p_result = make_error("result must be an object because the tool declares output_schema");
		} else {
			const String output_error = validate_value(p_result, p_schema, "result");
			if (!output_error.is_empty()) {
				p_result = make_error(p_name + ": " + output_error);
			}
		}
	}
	if (p_write) {
		p_result = write_pipeline->finish(p_name, p_args, p_result);
	}
	if (generated_tools) { generated_tools->finish(p_name, p_result, p_output); }
	if (p_end_capture) {
		if (RAHLogCapture *capture = RAHLogCapture::get_singleton()) {
			p_output["log"] = capture->end();
		}
	}
	if (p_name == "job_result" && tools.has(p_name) && tools[p_name].core) {
		const Job *job = jobs.getptr(p_args.get("job", ""));
		if (job && job->state != "running") {
			p_output["log"] = job->output.get("log", Array());
			p_output["log_scope"] = "window, not attributed";
		}
	}
	if (is_error(p_result)) {
		const Dictionary error = p_result;
		p_output["error"] = error.get("message", "tool error");
		if (error.has("details")) {
			p_output["details"] = error["details"];
		}
		return p_output;
	}
	p_output["ok"] = true;
	p_output["result"] = p_result;
	return p_output;
}

bool RAHRegistry::is_resource_unsaved(const String &p_path) const {
	EditorUndoRedoManager *manager = EditorUndoRedoManager::get_singleton();
	if (!EditorNode::get_singleton() || !manager || !manager->has_history(EditorUndoRedoManager::GLOBAL_HISTORY)) { return false; }
	const Ref<Resource> resource = ResourceCache::get_ref(p_path);
	return resource.is_valid() && resource->is_edited() && manager->is_history_unsaved(EditorUndoRedoManager::GLOBAL_HISTORY);
}

bool RAHRegistry::is_scene_unsaved(const String &p_path) const {
	if (!EditorNode::get_singleton() || !EditorUndoRedoManager::get_singleton()) { return false; }
	EditorData &data = EditorNode::get_editor_data();
	for (int i = 0; i < data.get_edited_scene_count(); i++) {
		if (data.get_scene_path(i) == p_path) {
			return EditorUndoRedoManager::get_singleton()->is_history_unsaved(data.get_scene_history_id(i));
		}
	}
	return false;
}

void RAHRegistry::_bind_methods() {
	ClassDB::bind_method(D_METHOD("is_scene_unsaved", "path"), &RAHRegistry::is_scene_unsaved);
	ClassDB::bind_method(D_METHOD("is_resource_unsaved", "path"), &RAHRegistry::is_resource_unsaved);
	ClassDB::bind_method(D_METHOD("register_tool", "descriptor", "handler"), &RAHRegistry::register_tool);
	ClassDB::bind_method(D_METHOD("unregister_tools", "addon_id"), &RAHRegistry::unregister_tools);
	ClassDB::bind_method(D_METHOD("has_tool", "name"), &RAHRegistry::has_tool);
	ClassDB::bind_method(D_METHOD("get_tool_names"), &RAHRegistry::get_tool_names);
	ClassDB::bind_method(D_METHOD("get_tool_descriptor", "name"), &RAHRegistry::get_tool_descriptor);
	ClassDB::bind_method(D_METHOD("make_error", "message", "details"), &RAHRegistry::make_error, DEFVAL(Dictionary()));
	ClassDB::bind_method(D_METHOD("call_tool", "name", "arguments"), &RAHRegistry::call_tool);

	ADD_SIGNAL(MethodInfo("tools_changed"));
}

HashMap<String, String> RAHRegistry::_project_addon_folders(HashMap<String, String> *r_plugin_configs) {
	HashMap<String, String> folders;
	HashSet<String> conflicted;
	const PackedStringArray plugins = ProjectSettings::get_singleton()->get_setting("editor_plugins/enabled", PackedStringArray());
	for (const String &plugin : plugins) {
		const String path = plugin.simplify_path();
		if (!path.begins_with("res://addons/") || path.get_file() != "plugin.cfg") { continue; }
		const String folder = path.trim_prefix("res://addons/").get_slice("/", 0);
		String id;
		if (_addon_id_for_folder(folder, id) != OK) { continue; }
		if (folders.has(id) && folders[id] != "res://addons/" + folder) { conflicted.insert(id); }
		folders[id] = "res://addons/" + folder;
		if (r_plugin_configs) { (*r_plugin_configs)[id] = path; }
	}
	// A GDExtension under res://addons/<folder>/ is an add-on too, even without a
	// plugin.cfg (native editor plugins register themselves). It is enabled while loaded.
	if (GDExtensionManager *manager = GDExtensionManager::get_singleton()) {
		for (const String &extension : manager->get_loaded_extensions()) {
			const String path = extension.simplify_path();
			if (!path.begins_with("res://addons/") || path.trim_prefix("res://addons/").find_char('/') <= 0) { continue; }
			const String folder = path.trim_prefix("res://addons/").get_slice("/", 0);
			String id;
			if (_addon_id_for_folder(folder, id) != OK) { continue; }
			if (folders.has(id)) {
				// The same folder's plugin and extension are one add-on; two folders are not.
				if (folders[id] != "res://addons/" + folder) { conflicted.insert(id); }
				continue;
			}
			folders[id] = "res://addons/" + folder;
		}
	}
	static HashSet<String> reported;
	for (const String &id : conflicted) {
		folders.erase(id);
		if (r_plugin_configs) { r_plugin_configs->erase(id); }
		if (!reported.has(id)) {
			reported.insert(id);
			WARN_PRINT("RAH: add-on id '" + id + "' is claimed by more than one res://addons folder; it is ignored until one is renamed.");
		}
	}
	return folders;
}

String RAHRegistry::_extension_folder_for_class(const StringName &p_class) {
	GDExtensionManager *manager = GDExtensionManager::get_singleton();
	if (!manager) { return String(); }
	for (const String &extension : manager->get_loaded_extensions()) {
		List<StringName> classes;
		ClassDB::get_extension_class_list(manager->get_extension(extension), &classes);
		if (!classes.find(p_class)) { continue; }
		const String path = extension.simplify_path();
		if (!path.begins_with("res://addons/") || path.trim_prefix("res://addons/").find_char('/') <= 0) { return String("<outside>"); }
		return "res://addons/" + path.trim_prefix("res://addons/").get_slice("/", 0);
	}
	return String();
}

HashSet<String> RAHRegistry::_enabled_project_addons() {
	HashSet<String> ids;
	for (const KeyValue<String, String> &entry : _project_addon_folders()) { ids.insert(entry.key); }
	return ids;
}

void RAHRegistry::_watch_project_settings() {
	// Both constructors pass here; the probe reads the singleton, so a test registry never answers for another.
	RAHActionBridge::set_pending_probe(&bridge_pending);
	ProjectSettings::get_singleton()->connect(SNAME("settings_changed"), callable_mp(this, &RAHRegistry::_project_settings_changed));
	// Extension-backed add-ons appear and disappear with their libraries.
	if (GDExtensionManager *manager = GDExtensionManager::get_singleton()) {
		manager->connect(SNAME("extension_loaded"), callable_mp(this, &RAHRegistry::_project_settings_changed).unbind(1), CONNECT_DEFERRED);
		manager->connect(SNAME("extension_unloading"), callable_mp(this, &RAHRegistry::_project_settings_changed).unbind(1), CONNECT_DEFERRED);
		manager->connect(SNAME("extensions_reloaded"), callable_mp(this, &RAHRegistry::_project_settings_changed), CONNECT_DEFERRED);
	}
}

void RAHRegistry::_project_settings_changed() {
	const HashSet<String> enabled = _enabled_project_addons();
	HashSet<String> revoked;
	for (const KeyValue<String, Tool> &tool : tools) {
		if (!tool.value.compiled_addon) { continue; }
		Object *object = tool.value.handler.get_object();
		// An unloaded extension frees its handler objects and unregisters their classes.
		const bool implemented = object && ClassDB::class_exists(object->get_class_name());
		if (!enabled.has(tool.value.addon_id) || !implemented) { revoked.insert(tool.value.addon_id); }
	}
	// Use the normal group teardown: abort owned jobs and notify tool-list clients.
	for (const String &id : revoked) { unregister_tools(id); }
}

RAHRegistry::RAHRegistry() {
	ERR_FAIL_COND_MSG(singleton != nullptr, "RAH: a registry singleton already exists.");
	singleton = this;
	_watch_project_settings();
}

RAHRegistry::~RAHRegistry() {
	ProjectSettings *settings = ProjectSettings::get_singleton();
	const Callable changed = callable_mp(this, &RAHRegistry::_project_settings_changed);
	if (settings && settings->is_connected(SNAME("settings_changed"), changed)) {
		settings->disconnect(SNAME("settings_changed"), changed);
	}
	if (adapters) {
		adapters->shutdown();
		memdelete(adapters);
		adapters = nullptr;
	}
	shutdown_jobs();
	// No later frame is guaranteed at teardown. Settle deferred aborts while the
	// write pipeline still exists; quarantines end with this sandbox process.
	Vector<String> pending;
	for (const KeyValue<String, Job> &job : jobs) {
		if (!job.value.abort_code.is_empty()) { pending.push_back(job.key); }
	}
	for (const String &id : pending) { _settle_abort(id); }
	if (generated_tools) { memdelete(generated_tools); }
	if (RAHLogCapture *capture = RAHLogCapture::get_singleton()) {
		for (const KeyValue<String, Job> &job : jobs) { capture->end_job(job.key); }
	}
	if (singleton == this) {
		singleton = nullptr;
	}
}

void RAHRegistry::refresh_generated_tools() {
	if (!generated_tools) { generated_tools = memnew(RAHGeneratedTools(this)); }
	// Adapters decide which generated tools they replace before the refresh and register their own tools after it.
	RAHAdapters *adapter_set = get_adapters();
	if (adapter_set) { adapter_set->scan(); }
	generated_tools->refresh();
	if (adapter_set) { adapter_set->sync(); }
}

RAHAdapters *RAHRegistry::get_adapters() {
	if (adapters_disabled) { return nullptr; }
	if (!adapters) {
		// The replay editor runs recordings itself: no gating, no background verification, no adapter tools.
		if (!OS::get_singleton()->get_environment("RAH_REPLAY_IO").is_empty()) {
			adapters_disabled = true;
			return nullptr;
		}
		adapters = memnew(RAHAdapters(this));
	}
	return adapters;
}

void RAHRegistry::shutdown_adapters() {
	if (adapters) {
		adapters->shutdown();
		memdelete(adapters);
		adapters = nullptr;
	}
	adapters_disabled = true;
}

bool RAHRegistry::adapter_executing() const {
	return adapters && adapters->is_executing();
}

String RAHRegistry::start_native_job(const String &p_tool, const Dictionary &p_args) {
	const Tool *tool = tools.getptr(p_tool);
	if (!tool || !bool(tool->descriptor.get("long_running", false)) || !bool(Dictionary(tool->descriptor.get("annotations", Dictionary())).get("readOnlyHint", false))) {
		return String();
	}
	uint8_t random[16];
	if (OS::get_singleton()->get_entropy(random, sizeof(random)) != OK) { return String(); }
	const String id = "job-" + String::hex_encode_buffer(random, sizeof(random));
	Job job;
	job.tool = p_tool;
	job.owner = tool->addon_id;
	job.handler = tool->handler;
	job.arguments = p_args;
	job.schema = tool->handler_output_schema;
	job.context.instantiate();
	job.context->set_tool_name(p_tool);
	job.started = Time::get_singleton()->get_unix_time_from_system();
	jobs[id] = job;
	callable_mp(this, &RAHRegistry::_start_job).call_deferred(id);
	return id;
}

bool RAHRegistry::complete_native_job(const String &p_id, const Dictionary &p_result) {
	Job *job = jobs.getptr(p_id);
	if (!job || job->state != "running" || !job->native_pending) { return false; }
	job->native_pending = false;
	_complete_job(p_result, p_id);
	return true;
}

bool RAHRegistry::is_job_running(const String &p_id) const {
	const Job *job = jobs.getptr(p_id);
	return job && job->state == "running";
}

bool RAHRegistry::accepts_during_run(const String &p_name) const {
	const RAHGameTools *games = RAHGameTools::get_singleton();
	if (!accepts_run_control() && !(games && games->interactive())) { return false; }
	return p_name == "ping" || p_name == "host_info" || p_name == "debug_read" || p_name == "game_stop" || p_name == "log_read" || p_name == "transaction_list" || p_name == "handoff_status" || p_name == "job_status" || p_name == "job_list" || p_name == "job_cancel" || p_name == "job_result";
}

Dictionary RAHRegistry::manifest_draft(const Dictionary &p_args) { refresh_generated_tools(); return generated_tools->draft(p_args); }
Dictionary RAHRegistry::manifest_save(const Dictionary &p_args) { refresh_generated_tools(); return generated_tools->save(p_args); }
Dictionary RAHRegistry::manifest_pin(const Dictionary &p_args) { refresh_generated_tools(); return generated_tools->pin(p_args); }
