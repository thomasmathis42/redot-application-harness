/**************************************************************************/
/*  rah_adapters.cpp                                                      */
/**************************************************************************/
/*  Redot Application Harness (RAH). MIT License. See LICENSE.            */
/**************************************************************************/

#include "rah_adapters.h"
#include "rah_export_tools.h"

#include "rah_action_bridge.h"
#include "rah_atomic_file.h"
#include "rah_build_info.gen.h"
#include "rah_generated_tools.h"
#include "rah_log_capture.h"
#include "rah_mcp_server.h"
#include "rah_read_support.h"
#include "rah_registry.h"
#include "rah_write_tools.h"

#include "core/config/engine.h"
#include "core/config/project_settings.h"
#include "core/crypto/crypto_core.h"
#include "core/io/config_file.h"
#include "core/io/dir_access.h"
#include "core/io/file_access.h"
#include "core/io/json.h"
#include "core/os/os.h"
#include "core/os/time.h"
#include "core/variant/variant_parser.h"
#include "editor/editor_data.h"
#include "editor/editor_node.h"
#include "editor/editor_undo_redo_manager.h"
#include "editor/file_system/editor_file_system.h"
#include "editor/settings/editor_settings.h"

#include <initializer_list>

using Read = RAHReadSupport;

namespace {

const char *RAH_KEYS[] = { "api", "id", "plugin_version", "addon_hash", "redot", "rah" };
const char *OP_KEYS[] = { "description", "binding", "route_policy", "route", "mode", "base", "isolation", "timeout_s", "inputs", "arg_kinds", "method_args", "declared_requires", "equivalence_ignore", "samples", "compare", "requires", "annotations", "ui_fingerprint" };
const char *RECORDING_KEYS[] = { "format", "rah_api", "addon", "op", "sample", "args", "fixtures", "editor_state", "steps", "dialogs", "ui", "outcome", "side_effects", "noise", "method" };
const char *STEP_KEYS[] = { "action", "target", "item", "value", "submit", "index", "text", "column", "frames", "until", "timeout_frames", "timeout_s" };
const char *STEP_ACTIONS[] = { "press", "menu", "set", "select", "wait" };
const char *HANDLER_KEYS[] = { "class", "title", "text_contains", "owner", "max", "button", "path", "fields" };
const char *EDITOR_STATE_KEYS[] = { "scenes", "current", "selection", "edit", "main_screen", "files" };
const char *ARG_KINDS[] = { "res_path", "scene_path", "node_address", "plain" };
const char *COMPARE_MODES[] = { "bytes", "normalized", "exists", "ignore" };
const char *IGNORABLE[] = { "editor_history", "log", "settings", "side_effects" };
const char *REQUIREMENTS[] = { "network", "external_process", "external_side_effects", "person", "gpu", "restart", "secrets" };
const char *ANNOTATIONS[] = { "readOnlyHint", "destructiveHint", "idempotentHint" };
const char *FAILING_STATES[] = { "mismatch", "ui_changed", "unknown_dialog", "interrupted", "error", "hung" };

const int MAX_SAMPLES = 16;
const int MAX_STEPS = 64;
const int MAX_HASH_FILES = 4096;
const uint64_t MAX_HASH_BYTES = 256ull * 1024 * 1024;
const int MAX_DIFF_TEXT = 4096;

template <size_t N>
bool listed(const String &p_value, const char *const (&p_list)[N]) {
	for (size_t i = 0; i < N; i++) {
		if (p_value == p_list[i]) {
			return true;
		}
	}
	return false;
}

Dictionary bad(const String &p_message) {
	return Read::error("bad_argument", p_message);
}

// Path hygiene (M6D-D16) on the values themselves: JSON doubles every backslash, which hides a UNC share from a text scan.
bool has_local_path(const Variant &p_value, int p_depth = 0) {
	if (p_depth > 64) {
		return false;
	}
	switch (p_value.get_type()) {
		case Variant::STRING:
		case Variant::STRING_NAME:
			return RAHSideEffects::contains_local_path(p_value);
		case Variant::PACKED_STRING_ARRAY:
			for (const String &item : PackedStringArray(p_value)) {
				if (RAHSideEffects::contains_local_path(item)) {
					return true;
				}
			}
			return false;
		case Variant::ARRAY:
			for (const Variant &item : Array(p_value)) {
				if (has_local_path(item, p_depth + 1)) {
					return true;
				}
			}
			return false;
		case Variant::DICTIONARY: {
			const Dictionary dictionary = p_value;
			for (const Variant &key : dictionary.keys()) {
				if (has_local_path(key, p_depth + 1) || has_local_path(dictionary[key], p_depth + 1)) {
					return true;
				}
			}
			return false;
		}
		default:
			return false;
	}
}

bool integral(const Variant &p_value, int64_t &r_value) {
	if (p_value.get_type() == Variant::INT) {
		r_value = p_value;
		return true;
	}
	if (p_value.get_type() == Variant::FLOAT) {
		const double d = p_value;
		if (Math::is_finite(d) && Math::floor(d) == d && d > -9007199254740992.0 && d < 9007199254740992.0) {
			r_value = int64_t(d);
			return true;
		}
	}
	return false;
}

bool is_sha256(const String &p_text) {
	if (p_text.length() != 64) {
		return false;
	}
	for (int i = 0; i < p_text.length(); i++) {
		const char32_t c = p_text[i];
		if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'))) {
			return false;
		}
	}
	return true;
}

bool valid_requirement(const Variant &p_value) {
	if (p_value.get_type() != Variant::STRING) {
		return false;
	}
	const String text = p_value;
	return listed(text, REQUIREMENTS) || (text.begins_with("dependency:") && text.length() > 11);
}

bool text_resource(const String &p_path) {
	const String extension = p_path.get_extension().to_lower();
	return extension == "tscn" || extension == "tres";
}

Array to_array(const Variant &p_value) {
	if (p_value.get_type() == Variant::PACKED_STRING_ARRAY) {
		Array result;
		for (const String &item : PackedStringArray(p_value)) {
			result.push_back(item);
		}
		return result;
	}
	return p_value;
}

String bytes_sha256(const Vector<uint8_t> &p_bytes) {
	unsigned char hash[32];
	static const uint8_t empty = 0;
	CryptoCore::sha256(p_bytes.is_empty() ? &empty : p_bytes.ptr(), p_bytes.size(), hash);
	return String::hex_encode_buffer(hash, 32);
}

String b64_encode(const Vector<uint8_t> &p_bytes) {
	return p_bytes.is_empty() ? String() : CryptoCore::b64_encode_str(p_bytes.ptr(), p_bytes.size());
}

bool b64_decode(const String &p_text, Vector<uint8_t> &r_bytes) {
	const CharString source = p_text.ascii();
	if (source.length() == 0) {
		r_bytes.clear();
		return true;
	}
	const size_t capacity = size_t(source.length()) / 4 * 3 + 3;
	r_bytes.resize(capacity);
	size_t length = 0;
	if (CryptoCore::b64_decode(r_bytes.ptrw(), capacity, &length, (const uint8_t *)source.get_data(), source.length()) != OK) {
		r_bytes.clear();
		return false;
	}
	r_bytes.resize(length);
	return true;
}

bool write_bytes(const String &p_path, const Vector<uint8_t> &p_bytes) {
	if (DirAccess::make_dir_recursive_absolute(p_path.get_base_dir()) != OK) {
		return false;
	}
	Ref<FileAccess> file = FileAccess::open(p_path, FileAccess::WRITE);
	if (file.is_null()) {
		return false;
	}
	const bool stored = p_bytes.is_empty() || file->store_buffer(p_bytes);
	file->close();
	return stored && file->get_error() == OK;
}

bool write_text(const String &p_path, const String &p_text) {
	const CharString utf8 = p_text.utf8();
	Vector<uint8_t> bytes;
	bytes.resize(utf8.length());
	if (utf8.length() > 0) {
		memcpy(bytes.ptrw(), utf8.get_data(), utf8.length());
	}
	return write_bytes(p_path, bytes);
}

String redot_stamp() {
	const Dictionary info = Engine::get_singleton()->get_version_info();
	return String(info.get("string", "")) + "@" + String(info.get("hash", ""));
}

String rah_stamp() {
	return String(RAH_VERSION) + "/" + String(RAH_PATCH_SERIES);
}

Dictionary typed(const String &p_type, const String &p_description = String()) {
	Dictionary schema;
	schema["type"] = p_type;
	if (!p_description.is_empty()) {
		schema["description"] = p_description;
	}
	return schema;
}

Dictionary free_object(const String &p_description = String()) {
	Dictionary schema = typed("object", p_description);
	schema["additionalProperties"] = true;
	return schema;
}

Dictionary enumerated(const Array &p_values, const String &p_description = String()) {
	Dictionary schema = typed("string", p_description);
	schema["enum"] = p_values;
	return schema;
}

Dictionary string_map(const Dictionary &p_value_schema, const String &p_description) {
	Dictionary schema = typed("object", p_description);
	schema["additionalProperties"] = p_value_schema;
	return schema;
}

// Limits a diff to what a tool error may carry.
Dictionary bounded(const Dictionary &p_diff) {
	if (JSON::stringify(p_diff, "", true).length() <= MAX_DIFF_TEXT) {
		return p_diff;
	}
	Dictionary result = p_diff.duplicate(true);
	for (const Variant &key : result.keys()) {
		if (result[key].get_type() == Variant::ARRAY && Array(result[key]).size() > 8) {
			result[key] = Array(result[key]).slice(0, 8);
		}
	}
	result["truncated"] = true;
	if (JSON::stringify(result, "", true).length() > MAX_DIFF_TEXT) {
		Dictionary summary;
		summary["truncated"] = true;
		if (p_diff.has("reason")) {
			summary["reason"] = p_diff["reason"];
		}
		return summary;
	}
	return result;
}

// path -> {kind, raw, normalized}.
Dictionary files_index(const Dictionary &p_files) {
	Dictionary index;
	for (const char *kind : { "added", "changed", "deleted" }) {
		for (const Variant &item : Array(p_files.get(kind, Array()))) {
			const Dictionary entry = item;
			Dictionary value = entry.duplicate();
			value["kind"] = String(kind) == "deleted" ? "deleted" : "written";
			index[entry.get("path", "")] = value;
		}
	}
	return index;
}

// The relative labels of one side-effect section, kind|path|after.
HashSet<String> section_labels(const Dictionary &p_section) {
	HashSet<String> labels;
	for (const char *kind : { "added", "changed", "deleted" }) {
		for (const Variant &item : Array(p_section.get(kind, Array()))) {
			const Dictionary change = item;
			labels.insert(String(kind) + "|" + String(change.get("path", "")) + "|" + String(change.get("after", "")));
		}
	}
	return labels;
}

Dictionary area_of(const Dictionary &p_effects, const String &p_area) {
	if (p_area == "temp") {
		return Dictionary(p_effects.get("temp", Dictionary())).get("persistent", Dictionary());
	}
	return p_effects.get(p_area, Dictionary());
}

RAHSideEffects::Section section_from(const Dictionary &p_value) {
	RAHSideEffects::Section section;
	const auto fill = [](const Array &p_items, Vector<RAHSideEffects::Change> &r_changes) {
		for (const Variant &item : p_items) {
			const Dictionary entry = item;
			RAHSideEffects::Change change;
			change.path = entry.get("path", "");
			change.before = entry.get("before", "");
			change.after = entry.get("after", "");
			r_changes.push_back(change);
		}
	};
	fill(p_value.get("added", Array()), section.added);
	fill(p_value.get("changed", Array()), section.changed);
	fill(p_value.get("deleted", Array()), section.deleted);
	return section;
}

bool requirement_list(const Variant &p_value, Array &r_list) {
	if (p_value.get_type() != Variant::ARRAY && p_value.get_type() != Variant::PACKED_STRING_ARRAY) {
		return false;
	}
	r_list = to_array(p_value);
	for (const Variant &item : r_list) {
		if (!valid_requirement(item)) {
			return false;
		}
	}
	return true;
}

String random_hex(int p_bytes) {
	uint8_t buffer[32];
	const int count = MIN(p_bytes, 32);
	if (OS::get_singleton()->get_entropy(buffer, count) != OK) {
		return String();
	}
	return String::hex_encode_buffer(buffer, count);
}

int64_t integer_of(const Variant &p_value, int64_t p_default) {
	int64_t value = p_default;
	return integral(p_value, value) ? value : p_default;
}

// An optional container key: absent is fine, present must be exactly that type (never coerced).
bool optional_type(const Dictionary &p_value, const char *p_key, Variant::Type p_type) {
	return !p_value.has(p_key) || p_value[p_key].get_type() == p_type;
}

// A whole-value @arg:<name> token (validated later by substitute_args).
bool arg_token(const Variant &p_value) {
	return p_value.get_type() == Variant::STRING && String(p_value).begins_with("@arg:");
}

// A dialog handler: known keys, a class, owner addon or stock_picker (stock_picker only for the editor's file pickers),
// a res:// or user:// path and fields [{path, value}] whose relative paths stay inside the dialog (M6D-D5, D16).
Dictionary validate_handler(const Variant &p_handler) {
	if (p_handler.get_type() != Variant::DICTIONARY) {
		return bad("a dialog handler must be an object");
	}
	const Dictionary handler = p_handler;
	for (const Variant &key : handler.keys()) {
		if (key.get_type() != Variant::STRING || !listed(String(key), HANDLER_KEYS)) {
			return bad("unknown dialog handler key '" + String(key) + "'");
		}
	}
	if (handler.get("class", Variant()).get_type() != Variant::STRING || String(handler["class"]).is_empty()) {
		return bad("a dialog handler needs a class");
	}
	for (const char *name : { "title", "text_contains", "button" }) {
		if (!optional_type(handler, name, Variant::STRING)) {
			return bad(String("dialog handler ") + name + " must be a string");
		}
	}
	const String owner = handler.get("owner", "addon");
	if (!optional_type(handler, "owner", Variant::STRING) || (owner != "addon" && owner != "stock_picker")) {
		return bad("dialog handler owner must be addon or stock_picker");
	}
	const String cls = handler["class"];
	if (owner == "stock_picker" && cls != "FileDialog" && cls != "EditorFileDialog") {
		return bad("owner stock_picker only answers FileDialog or EditorFileDialog");
	}
	if (handler.has("max")) {
		int64_t max = 0;
		if (!integral(handler["max"], max) || max < 1 || max > 64) {
			return bad("dialog handler max must be an integer from 1 to 64");
		}
	}
	if (handler.has("path") && !arg_token(handler["path"])) {
		const Variant value = handler["path"];
		const String path = value.get_type() == Variant::STRING ? String(value) : String();
		if ((!path.begins_with("res://") && !path.begins_with("user://")) || path.contains("..") || RAHSideEffects::contains_local_path(path)) {
			return bad("a dialog handler path must be a res:// or user:// path without ..");
		}
	}
	if (handler.has("fields")) {
		if (handler["fields"].get_type() != Variant::ARRAY) {
			return bad("dialog handler fields must be an array");
		}
		const bool file_dialog = cls == "FileDialog" || cls == "EditorFileDialog";
		for (const Variant &item : Array(handler["fields"])) {
			if (item.get_type() != Variant::DICTIONARY) {
				return bad("a dialog field must be {path, value}");
			}
			const Dictionary field = item;
			for (const Variant &key : field.keys()) {
				if (String(key) != "path" && String(key) != "value") {
					return bad("a dialog field has only path and value");
				}
			}
			if (field.get("path", Variant()).get_type() != Variant::STRING || !RAHActionBridge::dialog_field_path_valid(field["path"])) {
				return bad("a dialog field path must be a relative node path inside the dialog (no /..., .. or :)");
			}
			if (!field.has("value")) {
				return bad("a dialog field needs a value");
			}
			if (file_dialog && field["value"].get_type() == Variant::STRING && !arg_token(field["value"]) && !RAHActionBridge::file_dialog_value_valid(field["value"])) {
				return bad("a file dialog field takes a res:// or user:// path or a bare file name");
			}
		}
	}
	return Dictionary();
}

// Fixture content as bytes, refusing a host path in either the UTF-8 or the UTF-16LE reading of the bytes.
Dictionary fixture_bytes(const Dictionary &p_fixture, const String &p_path, Vector<uint8_t> &r_bytes) {
	r_bytes.clear();
	if (p_fixture.has("base64") && p_fixture.has("text")) {
		return bad("a fixture has text or base64, not both: " + p_path);
	}
	if (p_fixture.has("base64")) {
		if (p_fixture["base64"].get_type() != Variant::STRING || !b64_decode(p_fixture["base64"], r_bytes)) {
			return bad("fixture base64 could not be decoded: " + p_path);
		}
	} else {
		if (!optional_type(p_fixture, "text", Variant::STRING)) {
			return bad("fixture text must be a string: " + p_path);
		}
		const CharString utf8 = String(p_fixture.get("text", "")).utf8();
		r_bytes.resize(utf8.length());
		if (utf8.length() > 0) {
			memcpy(r_bytes.ptrw(), utf8.get_data(), utf8.length());
		}
	}
	if (RAHSideEffects::bytes_contain_local_path(r_bytes)) {
		return Read::error("local_path", "fixture " + p_path + " contains a local system path; fixtures are never recorded with one");
	}
	return Dictionary();
}

// The capabilities RAH_DENY forbids among p_lists. Empty when none.
Array denied_of(const PackedStringArray &p_denied, std::initializer_list<Array> p_lists) {
	Array result;
	for (const Array &list : p_lists) {
		for (const Variant &item : list) {
			if (p_denied.has(String(item)) && !result.has(item)) {
				result.push_back(item);
			}
		}
	}
	return result;
}

Dictionary denied_error(const Array &p_capabilities) {
	Dictionary details;
	details["capabilities"] = p_capabilities;
	details["capability"] = p_capabilities.is_empty() ? Variant() : p_capabilities[0];
	return Read::error("denied", "capability '" + String(p_capabilities.is_empty() ? Variant("") : p_capabilities[0]) + "' is denied for this session", details);
}

// The requires of [tool.<p_key>] in the add-on's manifest (the shipped rah_tools.cfg, else the project overlay, the
// order the generated tools use), valid entries only. Empty when there is no such entry.
Array manifest_requires(const String &p_id, const String &p_folder, const String &p_key) {
	Array result;
	if (p_key.is_empty()) {
		return result;
	}
	String path = p_folder.path_join("rah_tools.cfg");
	if (!FileAccess::exists(path)) {
		path = "res://rah/addons/" + p_id + "/rah_tools.cfg";
	}
	if (!FileAccess::exists(path)) {
		return result;
	}
	Ref<ConfigFile> config;
	config.instantiate();
	const String section = "tool." + p_key;
	if (config->load(path) != OK || !config->has_section_key(section, "requires")) {
		return result;
	}
	const Variant value = config->get_value(section, "requires", Array());
	if (value.get_type() != Variant::ARRAY) {
		return result;
	}
	for (const Variant &item : Array(value)) {
		if (valid_requirement(item) && !result.has(item)) {
			result.push_back(item);
		}
	}
	return result;
}

// p_into gains the entries of p_from it does not hold yet.
void append_unique(Array &r_into, const Array &p_from) {
	for (const Variant &item : p_from) {
		if (!r_into.has(item)) {
			r_into.push_back(item);
		}
	}
}

// One open scene and its undo history, for the button route's save and unwind bookkeeping.
struct SceneMark {
	String path;
	int index = -1;
	int history = 0;
	uint64_t version = 0;
	bool unsaved = false;
};

Vector<SceneMark> open_scene_marks() {
	Vector<SceneMark> marks;
	EditorUndoRedoManager *manager = EditorUndoRedoManager::get_singleton();
	if (!EditorNode::get_singleton() || !manager) {
		return marks;
	}
	EditorData &data = EditorNode::get_editor_data();
	for (int i = 0; i < data.get_edited_scene_count(); i++) {
		SceneMark mark;
		mark.path = data.get_scene_path(i);
		mark.index = i;
		mark.history = data.get_scene_history_id(i);
		if (mark.path.is_empty() || !manager->has_history(mark.history)) {
			continue;
		}
		UndoRedo *undo_redo = manager->get_history_undo_redo(mark.history);
		mark.version = undo_redo ? undo_redo->get_version() : 0;
		mark.unsaved = manager->is_history_unsaved(mark.history);
		marks.push_back(mark);
	}
	return marks;
}

// Every editor history id that exists: global, remote and each open scene's.
Vector<int> history_ids() {
	Vector<int> ids;
	EditorUndoRedoManager *manager = EditorUndoRedoManager::get_singleton();
	if (!EditorNode::get_singleton() || !manager) {
		return ids;
	}
	ids.push_back(EditorUndoRedoManager::GLOBAL_HISTORY);
	ids.push_back(EditorUndoRedoManager::REMOTE_HISTORY);
	EditorData &data = EditorNode::get_editor_data();
	for (int i = 0; i < data.get_edited_scene_count(); i++) {
		ids.push_back(data.get_scene_history_id(i));
	}
	Vector<int> existing;
	for (const int id : ids) {
		if (manager->has_history(id) && !existing.has(id)) {
			existing.push_back(id);
		}
	}
	return existing;
}

} // namespace

// ---- Op and config ------------------------------------------------------------------------------------------------

Dictionary RAHAdapters::Op::to_dictionary() const {
	Dictionary result;
	result["key"] = key;
	result["description"] = description;
	result["binding"] = binding;
	result["route_policy"] = route_policy;
	result["route"] = route;
	result["mode"] = mode;
	result["base"] = base;
	result["isolation"] = isolation;
	result["timeout_s"] = timeout_s;
	result["inputs"] = inputs;
	result["arg_kinds"] = arg_kinds;
	result["method_args"] = method_args;
	result["declared_requires"] = declared_requires;
	result["equivalence_ignore"] = equivalence_ignore;
	result["samples"] = samples;
	result["compare"] = compare;
	result["requires"] = derived_requires;
	result["annotations"] = annotations;
	result["ui_fingerprint"] = ui_fingerprint;
	return result;
}

Dictionary RAHAdapters::Op::from_dictionary(const Dictionary &p_value, const String &p_id, Op &r_op) {
	for (const Variant &key : p_value.keys()) {
		if (key.get_type() != Variant::STRING || (!listed(String(key), OP_KEYS) && String(key) != "key")) {
			return bad("op '" + r_op.key + "': unknown key '" + String(key) + "'");
		}
	}
	if (p_value.has("key")) {
		if (p_value["key"].get_type() != Variant::STRING) {
			return bad("op key must be a string");
		}
		r_op.key = p_value["key"];
	}
	const String where = "op '" + r_op.key + "': ";
	const auto text = [&](const char *p_name, String &r_text, bool p_required) -> String {
		if (!p_value.has(p_name)) {
			return p_required ? String(p_name) + " is required" : String();
		}
		if (p_value[p_name].get_type() != Variant::STRING) {
			return String(p_name) + " must be a string";
		}
		r_text = p_value[p_name];
		return String();
	};
	const auto dict = [&](const char *p_name, Dictionary &r_dict) -> String {
		if (!p_value.has(p_name)) {
			return String();
		}
		if (p_value[p_name].get_type() != Variant::DICTIONARY) {
			return String(p_name) + " must be a dictionary";
		}
		r_dict = Dictionary(p_value[p_name]).duplicate(true);
		return String();
	};
	const auto list = [&](const char *p_name, Array &r_list) -> String {
		if (!p_value.has(p_name)) {
			return String();
		}
		const Variant value = p_value[p_name];
		if (value.get_type() != Variant::ARRAY && value.get_type() != Variant::PACKED_STRING_ARRAY) {
			return String(p_name) + " must be an array";
		}
		r_list = to_array(value).duplicate(true);
		return String();
	};
	String failure = text("description", r_op.description, true);
	if (failure.is_empty()) {
		failure = text("binding", r_op.binding, false);
	}
	if (failure.is_empty()) {
		failure = text("route_policy", r_op.route_policy, false);
	}
	if (failure.is_empty()) {
		failure = text("route", r_op.route, false);
	}
	if (failure.is_empty()) {
		failure = text("mode", r_op.mode, false);
	}
	if (failure.is_empty()) {
		failure = text("base", r_op.base, false);
	}
	if (failure.is_empty()) {
		failure = text("isolation", r_op.isolation, false);
	}
	if (failure.is_empty()) {
		failure = text("ui_fingerprint", r_op.ui_fingerprint, false);
	}
	if (failure.is_empty() && p_value.has("timeout_s")) {
		int64_t timeout = 0;
		if (!integral(p_value["timeout_s"], timeout) || timeout < 1 || timeout > 600) {
			failure = "timeout_s must be an integer from 1 to 600";
		} else {
			r_op.timeout_s = int(timeout);
		}
	}
	for (const char *name : { "inputs", "arg_kinds", "method_args", "equivalence_ignore", "compare", "annotations" }) {
		if (!failure.is_empty()) {
			break;
		}
		Dictionary *target = nullptr;
		const String field = name;
		if (field == "inputs") {
			target = &r_op.inputs;
		} else if (field == "arg_kinds") {
			target = &r_op.arg_kinds;
		} else if (field == "method_args") {
			target = &r_op.method_args;
		} else if (field == "equivalence_ignore") {
			target = &r_op.equivalence_ignore;
		} else if (field == "compare") {
			target = &r_op.compare;
		} else {
			target = &r_op.annotations;
		}
		failure = dict(name, *target);
	}
	if (failure.is_empty()) {
		failure = list("declared_requires", r_op.declared_requires);
	}
	if (failure.is_empty()) {
		failure = list("samples", r_op.samples);
	}
	if (failure.is_empty()) {
		failure = list("requires", r_op.derived_requires);
	}
	if (!failure.is_empty()) {
		return bad(where + failure);
	}
	return validate_op(r_op, p_id);
}

bool RAHAdapters::is_valid_key(const String &p_key) {
	if (p_key.is_empty() || p_key.length() > 64) {
		return false;
	}
	for (int i = 0; i < p_key.length(); i++) {
		const char32_t c = p_key[i];
		if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_')) {
			return false;
		}
	}
	return true;
}

Dictionary RAHAdapters::validate_op(const Op &p_op, const String &p_id) {
	const String where = "op '" + p_op.key + "': ";
	if (!is_valid_key(p_op.key) || !is_valid_key(p_id + "_" + p_op.key)) {
		return bad(where + "the key must be [a-z0-9_] and <id>_<key> at most 64 characters");
	}
	if (p_op.description.strip_edges().is_empty()) {
		return bad(where + "description is required");
	}
	if (!p_op.binding.is_empty() && (!p_op.binding.begins_with(p_id + "_") || !is_valid_key(p_op.binding))) {
		return bad(where + "binding must name a generated tool of this add-on (" + p_id + "_<key>)");
	}
	if (p_op.route_policy != "auto" && p_op.route_policy != "button") {
		return bad(where + "route_policy must be auto or button");
	}
	if (p_op.route != "method" && p_op.route != "button") {
		return bad(where + "route must be method or button");
	}
	if (p_op.route == "method" && (p_op.binding.is_empty() || p_op.route_policy != "auto")) {
		return bad(where + "route method needs a binding and route_policy auto");
	}
	if (p_op.mode != "data" && p_op.mode != "gpu") {
		return bad(where + "mode must be data or gpu");
	}
	if (p_op.base != "project" && p_op.base != "minimal") {
		return bad(where + "base must be project or minimal");
	}
	if (p_op.isolation != "reset" && p_op.isolation != "restart") {
		return bad(where + "isolation must be reset or restart");
	}
	if (p_op.timeout_s < 1 || p_op.timeout_s > 600) {
		return bad(where + "timeout_s must be from 1 to 600");
	}
	Dictionary dummy;
	for (const Variant &key : p_op.inputs.keys()) {
		if (key.get_type() != Variant::STRING || !is_valid_key(key) || String(key) == "save") {
			return bad(where + "input names must be [a-z0-9_] and not save");
		}
		if (p_op.inputs[key].get_type() != Variant::DICTIONARY) {
			return bad(where + "input '" + String(key) + "' must be a JSON schema");
		}
		const String schema_error = RAHRegistry::_check_schema_definition(p_op.inputs[key], "inputs." + String(key));
		if (!schema_error.is_empty()) {
			return bad(where + schema_error);
		}
		dummy[key] = true;
	}
	for (const Variant &key : p_op.arg_kinds.keys()) {
		if (!p_op.inputs.has(key)) {
			return bad(where + "arg_kinds names an unknown input '" + String(key) + "'");
		}
		if (p_op.arg_kinds[key].get_type() != Variant::STRING || !listed(String(p_op.arg_kinds[key]), ARG_KINDS)) {
			return bad(where + "arg kind must be res_path, scene_path, node_address or plain");
		}
	}
	Dictionary substitution_error;
	RAHActionBridge::substitute_args(p_op.method_args, dummy, substitution_error);
	if (!substitution_error.is_empty()) {
		return bad(where + "method_args: " + String(substitution_error.get("message", "")));
	}
	Array checked;
	if (!requirement_list(p_op.declared_requires, checked) || !requirement_list(p_op.derived_requires, checked)) {
		return bad(where + "requires entries must be known requirements");
	}
	for (const Variant &key : p_op.equivalence_ignore.keys()) {
		if (key.get_type() != Variant::STRING || !listed(String(key), IGNORABLE)) {
			return bad(where + "equivalence_ignore keys are editor_history, log, settings and side_effects");
		}
		if (p_op.equivalence_ignore[key].get_type() != Variant::STRING || String(p_op.equivalence_ignore[key]).strip_edges().is_empty()) {
			return bad(where + "equivalence_ignore needs a reason for '" + String(key) + "'");
		}
	}
	if (p_op.samples.is_empty() || p_op.samples.size() > MAX_SAMPLES) {
		return bad(where + "samples must name 1 to 16 samples");
	}
	HashSet<String> seen;
	for (const Variant &sample : p_op.samples) {
		if (sample.get_type() != Variant::STRING || !is_valid_key(sample) || seen.has(sample)) {
			return bad(where + "sample names must be unique [a-z0-9_]");
		}
		seen.insert(sample);
	}
	for (const Variant &key : p_op.compare.keys()) {
		if (key.get_type() != Variant::STRING || String(key).is_empty() || p_op.compare[key].get_type() != Variant::STRING || !listed(String(p_op.compare[key]), COMPARE_MODES)) {
			return bad(where + "compare maps a glob to bytes, normalized, exists or ignore");
		}
	}
	for (const Variant &key : p_op.annotations.keys()) {
		if (key.get_type() != Variant::STRING || !listed(String(key), ANNOTATIONS) || p_op.annotations[key].get_type() != Variant::BOOL) {
			return bad(where + "annotations are boolean readOnlyHint, destructiveHint and idempotentHint");
		}
	}
	if (has_local_path(p_op.to_dictionary())) {
		return bad(where + "must not contain a local path");
	}
	return Dictionary();
}

const RAHAdapters::Op *RAHAdapters::Config::find(const String &p_key) const {
	const int index = index_of(p_key);
	return index >= 0 ? &ops[index] : nullptr;
}

int RAHAdapters::Config::index_of(const String &p_key) const {
	for (int i = 0; i < ops.size(); i++) {
		if (ops[i].key == p_key) {
			return i;
		}
	}
	return -1;
}

namespace {
struct OpLess {
	bool operator()(const RAHAdapters::Op &p_a, const RAHAdapters::Op &p_b) const { return p_a.key < p_b.key; }
};
} // namespace

Dictionary RAHAdapters::parse_config(const String &p_text, Config &r_config) {
	r_config = Config();
	if (RAHSideEffects::contains_local_path(p_text)) {
		return bad("adapter.cfg must not contain a local path");
	}
	Ref<ConfigFile> config;
	config.instantiate();
	if (config->parse(p_text) != OK) {
		return bad("adapter.cfg could not be parsed");
	}
	if (!config->has_section("rah")) {
		return bad("adapter.cfg needs a [rah] section");
	}
	for (const String &section : config->get_sections()) {
		if (section != "rah" && !section.begins_with("op.")) {
			return bad("unknown section [" + section + "]");
		}
	}
	for (const String &key : config->get_section_keys("rah")) {
		if (!listed(key, RAH_KEYS)) {
			return bad("unknown key '" + key + "' in [rah]");
		}
	}
	const Variant api = config->get_value("rah", "api", 0);
	// Strictly the integer 1: "1", 1.0 and true are refused.
	if (api.get_type() != Variant::INT || int64_t(api) != int64_t(API)) {
		return Read::error("unsupported", "unsupported adapter api; expected integer 1");
	}
	const Variant id = config->get_value("rah", "id", Variant());
	if (id.get_type() != Variant::STRING || !is_valid_key(id)) {
		return bad("[rah] id must be the add-on id ([a-z0-9_])");
	}
	r_config.id = id;
	for (const char *pin : { "plugin_version", "addon_hash", "redot", "rah" }) {
		const Variant value = config->get_value("rah", pin, "");
		if (value.get_type() != Variant::STRING) {
			return bad(String("[rah] ") + pin + " must be a string");
		}
	}
	r_config.plugin_version = config->get_value("rah", "plugin_version", "");
	r_config.addon_hash = config->get_value("rah", "addon_hash", "");
	r_config.redot = config->get_value("rah", "redot", "");
	r_config.rah = config->get_value("rah", "rah", "");
	for (const String &section : config->get_sections()) {
		if (!section.begins_with("op.")) {
			continue;
		}
		Dictionary values;
		for (const String &key : config->get_section_keys(section)) {
			values[key] = config->get_value(section, key);
		}
		Op op;
		op.key = section.substr(3);
		const Dictionary failure = Op::from_dictionary(values, r_config.id, op);
		if (!failure.is_empty()) {
			return failure;
		}
		if (r_config.index_of(op.key) >= 0) {
			return bad("duplicate op '" + op.key + "'");
		}
		r_config.ops.push_back(op);
	}
	r_config.ops.sort_custom<OpLess>();
	return Dictionary();
}

String RAHAdapters::write_config(const Config &p_config) {
	Ref<ConfigFile> config;
	config.instantiate();
	config->set_value("rah", "api", p_config.api);
	config->set_value("rah", "id", p_config.id);
	config->set_value("rah", "plugin_version", p_config.plugin_version);
	config->set_value("rah", "addon_hash", p_config.addon_hash);
	config->set_value("rah", "redot", p_config.redot);
	config->set_value("rah", "rah", p_config.rah);
	Vector<Op> ops = p_config.ops;
	ops.sort_custom<OpLess>();
	for (const Op &op : ops) {
		const String section = "op." + op.key;
		config->set_value(section, "description", op.description);
		config->set_value(section, "binding", op.binding);
		config->set_value(section, "route_policy", op.route_policy);
		config->set_value(section, "route", op.route);
		config->set_value(section, "mode", op.mode);
		config->set_value(section, "base", op.base);
		config->set_value(section, "isolation", op.isolation);
		config->set_value(section, "timeout_s", op.timeout_s);
		config->set_value(section, "inputs", op.inputs);
		config->set_value(section, "arg_kinds", op.arg_kinds);
		config->set_value(section, "method_args", op.method_args);
		config->set_value(section, "declared_requires", op.declared_requires);
		config->set_value(section, "equivalence_ignore", op.equivalence_ignore);
		config->set_value(section, "samples", op.samples);
		config->set_value(section, "compare", op.compare);
		config->set_value(section, "requires", op.derived_requires);
		config->set_value(section, "annotations", op.annotations);
		config->set_value(section, "ui_fingerprint", op.ui_fingerprint);
	}
	return config->encode_to_text();
}

// ---- Recordings ---------------------------------------------------------------------------------------------------

PackedStringArray RAHAdapters::step_keys() {
	PackedStringArray keys;
	for (const char *key : STEP_KEYS) {
		keys.push_back(key);
	}
	return keys;
}

Dictionary RAHAdapters::validate_step(const Dictionary &p_step) {
	for (const Variant &key : p_step.keys()) {
		if (key.get_type() != Variant::STRING || !listed(String(key), STEP_KEYS)) {
			return bad("unknown step key '" + String(key) + "' (steps use action and target)");
		}
	}
	if (p_step.get("action", Variant()).get_type() != Variant::STRING || !listed(String(p_step["action"]), STEP_ACTIONS)) {
		return bad("a step needs action press, menu, set, select or wait");
	}
	const String action = p_step["action"];
	if (action == "wait") {
		if (p_step.has("target")) {
			return bad("a wait step takes no target");
		}
		if (p_step.has("until") && String(p_step["until"]) != "idle") {
			return bad("wait takes frames or until: \"idle\"");
		}
	} else {
		if (p_step.get("target", Variant()).get_type() != Variant::DICTIONARY) {
			return bad("a " + action + " step needs a target locator");
		}
		const Dictionary target = p_step["target"];
		if (JSON::stringify(target, "", true).contains("@arg:")) {
			return bad("locators take no @arg: tokens");
		}
		RAHActionBridge::Locator locator;
		const Dictionary failure = RAHActionBridge::Locator::from_dictionary(target, locator);
		if (!failure.is_empty()) {
			return failure;
		}
	}
	if (action == "set" && !p_step.has("value")) {
		return bad("a set step needs a value");
	}
	int64_t number = 0;
	for (const char *name : { "frames", "timeout_frames", "index", "column" }) {
		if (p_step.has(name) && !integral(p_step[name], number)) {
			return bad(String(name) + " must be an integer");
		}
	}
	if (p_step.has("timeout_s")) {
		const Variant timeout = p_step["timeout_s"];
		if ((timeout.get_type() != Variant::INT && timeout.get_type() != Variant::FLOAT) || double(timeout) < 0 || double(timeout) > 600) {
			return bad("timeout_s must be a number from 0 to 600");
		}
	}
	if (p_step.has("submit") && p_step["submit"].get_type() != Variant::BOOL) {
		return bad("submit must be a boolean");
	}
	return Dictionary();
}

Dictionary RAHAdapters::validate_recording(const Dictionary &p_recording, const String &p_addon, const String &p_op, const String &p_sample) {
	for (const Variant &key : p_recording.keys()) {
		if (key.get_type() != Variant::STRING || !listed(String(key), RECORDING_KEYS)) {
			return bad("unknown recording key '" + String(key) + "'");
		}
	}
	if (String(p_recording.get("format", "")) != RECORDING_FORMAT) {
		return bad(String("recording format must be ") + RECORDING_FORMAT);
	}
	int64_t api = 0;
	if (!integral(p_recording.get("rah_api", Variant()), api) || api != API) {
		return Read::error("unsupported", "unsupported recording rah_api; expected 1");
	}
	for (const char *name : { "addon", "op", "sample" }) {
		if (p_recording.get(name, Variant()).get_type() != Variant::STRING) {
			return bad(String("recording ") + name + " must be a string");
		}
	}
	if ((!p_addon.is_empty() && String(p_recording["addon"]) != p_addon) || (!p_op.is_empty() && String(p_recording["op"]) != p_op) || (!p_sample.is_empty() && String(p_recording["sample"]) != p_sample)) {
		return bad("recording addon, op or sample does not match its place");
	}
	for (const char *name : { "args", "outcome" }) {
		if (p_recording.get(name, Variant()).get_type() != Variant::DICTIONARY) {
			return bad(String("recording ") + name + " must be an object");
		}
	}
	for (const char *name : { "editor_state", "ui", "side_effects", "noise" }) {
		if (p_recording.has(name) && p_recording[name].get_type() != Variant::DICTIONARY) {
			return bad(String("recording ") + name + " must be an object");
		}
	}
	if (p_recording.has("method") && p_recording["method"].get_type() != Variant::DICTIONARY && p_recording["method"].get_type() != Variant::NIL) {
		return bad("recording method must be an object or null");
	}
	if (p_recording.get("steps", Variant()).get_type() != Variant::ARRAY) {
		return bad("recording steps must be an array");
	}
	if (!optional_type(p_recording, "dialogs", Variant::ARRAY)) {
		return bad("recording dialogs must be an array");
	}
	if (!optional_type(p_recording, "fixtures", Variant::ARRAY)) {
		return bad("recording fixtures must be an array");
	}
	const Array steps = p_recording["steps"];
	if (steps.size() > MAX_STEPS) {
		return bad("a recording holds at most 64 steps");
	}
	for (const Variant &step : steps) {
		if (step.get_type() != Variant::DICTIONARY) {
			return bad("a step must be an object");
		}
		const Dictionary failure = validate_step(step);
		if (!failure.is_empty()) {
			return failure;
		}
	}
	for (const Variant &handler : Array(p_recording.get("dialogs", Array()))) {
		const Dictionary failure = validate_handler(handler);
		if (!failure.is_empty()) {
			return failure;
		}
	}
	for (const Variant &key : Dictionary(p_recording.get("editor_state", Dictionary())).keys()) {
		if (!listed(String(key), EDITOR_STATE_KEYS)) {
			return bad("unknown editor state key '" + String(key) + "'");
		}
	}
	for (const Variant &item : Array(p_recording.get("fixtures", Array()))) {
		const Dictionary fixture = item;
		String checked;
		if (item.get_type() != Variant::DICTIONARY || fixture.size() != 2 || fixture.get("path", Variant()).get_type() != Variant::STRING ||
				!String(fixture["path"]).begins_with("res://") || !Read::path(fixture["path"], checked).is_empty() || !is_sha256(fixture.get("blob", ""))) {
			return bad("a fixture is {path: res://..., blob: <sha256>}");
		}
	}
	if (has_local_path(p_recording)) {
		return bad("a recording must not contain a local path");
	}
	return Dictionary();
}

Dictionary RAHAdapters::method_arguments(const Op &p_op, const Dictionary &p_args, Dictionary &r_error) {
	r_error.clear();
	const Variant arguments = RAHActionBridge::substitute_args(p_op.method_args, p_args, r_error);
	return r_error.is_empty() ? Dictionary(canonical(arguments)) : Dictionary();
}

Dictionary RAHAdapters::validate_method_evidence(const Op &p_op, const Dictionary &p_recording) {
	if (p_op.route != "method") {
		return Dictionary();
	}
	const String sample = p_recording.get("sample", "");
	if (p_op.binding.is_empty()) {
		return bad("op '" + p_op.key + "' routes to the method but has no binding");
	}
	const Variant value = p_recording.get("method", Variant());
	if (value.get_type() != Variant::DICTIONARY) {
		return bad("sample '" + sample + "' of method-route op '" + p_op.key + "' carries no method evidence");
	}
	const Dictionary method = value;
	if (method.get("binding", Variant()).get_type() != Variant::STRING || String(method["binding"]) != p_op.binding) {
		return bad("sample '" + sample + "' records the method of another binding than " + p_op.binding);
	}
	if (method.get("outcome", Variant()).get_type() != Variant::DICTIONARY) {
		return bad("sample '" + sample + "' carries no method outcome");
	}
	Dictionary error;
	const Dictionary expected = method_arguments(p_op, p_recording.get("args", Dictionary()), error);
	if (!error.is_empty()) {
		return bad("sample '" + sample + "': method_args: " + String(error.get("message", "")));
	}
	if (canonical_text(method.get("arguments", Variant())) != canonical_text(expected)) {
		return bad("sample '" + sample + "' records method arguments that are not the op's method_args with the sample's args");
	}
	return Dictionary();
}

Dictionary RAHAdapters::parse_recording(const String &p_text, Dictionary &r_recording, const String &p_addon, const String &p_op, const String &p_sample) {
	Ref<JSON> json;
	json.instantiate();
	if (json->parse(p_text) != OK || json->get_data().get_type() != Variant::DICTIONARY) {
		return bad("recording is not a JSON object");
	}
	r_recording = json->get_data();
	return validate_recording(r_recording, p_addon, p_op, p_sample);
}

String RAHAdapters::write_recording(const Dictionary &p_recording) {
	return JSON::stringify(canonical(p_recording), "\t", true) + "\n";
}

// ---- Arguments ----------------------------------------------------------------------------------------------------

Dictionary RAHAdapters::input_schema(const Op &p_op) {
	Dictionary properties = p_op.inputs.duplicate(true);
	Dictionary save = typed("boolean", "Save the scenes the operation changed (default true).");
	save["default"] = true;
	properties["save"] = save;
	Array required;
	Array names = p_op.inputs.keys();
	names.sort();
	for (const Variant &name : names) {
		if (!Dictionary(p_op.inputs[name]).has("default")) {
			required.push_back(name);
		}
	}
	Dictionary schema = typed("object");
	schema["properties"] = properties;
	schema["required"] = required;
	schema["additionalProperties"] = false;
	return schema;
}

Dictionary RAHAdapters::validate_arguments(const Op &p_op, const Dictionary &p_args) {
	Dictionary schema = input_schema(p_op);
	Dictionary(schema["properties"]).erase("save");
	const String failure = RAHRegistry::validate_value(p_args, schema, "");
	if (!failure.is_empty()) {
		return bad(failure);
	}
	for (const Variant &key : p_args.keys()) {
		const Variant value = p_args[key];
		const String kind = p_op.arg_kinds.get(key, "plain");
		if (has_local_path(value)) {
			return bad("argument '" + String(key) + "' must not contain a local path");
		}
		if (kind == "plain") {
			continue;
		}
		if (value.get_type() != Variant::STRING || String(value).is_empty()) {
			return bad("argument '" + String(key) + "' (" + kind + ") must be a non-empty string");
		}
		const String text = value;
		if (kind == "res_path" || kind == "scene_path") {
			String checked;
			if (!text.begins_with("res://") || !Read::path(text, checked).is_empty()) {
				return bad("argument '" + String(key) + "' must be a res:// path inside the project");
			}
			if (kind == "scene_path" && text.get_extension().to_lower() != "tscn" && text.get_extension().to_lower() != "scn") {
				return bad("argument '" + String(key) + "' must be a .tscn or .scn scene");
			}
		} else if (kind == "node_address" && (text.begins_with("/") || text.contains(".."))) {
			return bad("argument '" + String(key) + "' must be a node path relative to the scene root");
		}
	}
	return Dictionary();
}

Variant RAHAdapters::canonical(const Variant &p_value) {
	switch (p_value.get_type()) {
		case Variant::FLOAT: {
			int64_t value = 0;
			return integral(p_value, value) ? Variant(value) : p_value;
		}
		case Variant::STRING_NAME:
			return String(p_value);
		case Variant::PACKED_STRING_ARRAY:
			return to_array(p_value);
		case Variant::ARRAY: {
			Array result;
			for (const Variant &item : Array(p_value)) {
				result.push_back(canonical(item));
			}
			return result;
		}
		case Variant::DICTIONARY: {
			Dictionary result;
			const Dictionary source = p_value;
			for (const Variant &key : source.keys()) {
				result[String(key)] = canonical(source[key]);
			}
			return result;
		}
		default:
			return p_value;
	}
}

String RAHAdapters::canonical_text(const Variant &p_value) {
	return JSON::stringify(canonical(p_value), "", true);
}

// ---- Comparison and routing ---------------------------------------------------------------------------------------

String RAHAdapters::compare_mode(const Op &p_op, const String &p_path) {
	Array globs = p_op.compare.keys();
	globs.sort();
	for (const Variant &glob : globs) {
		const String pattern = glob;
		if (p_path.match(pattern) || p_path.trim_prefix("res://").match(pattern) || p_path.get_file().match(pattern)) {
			return p_op.compare[glob];
		}
	}
	return text_resource(p_path) ? "normalized" : "bytes";
}

Dictionary RAHAdapters::compare_outcomes(const Op &p_op, const Dictionary &p_expected, const Dictionary &p_actual, const Dictionary &p_noise, bool p_verify) {
	Array differences;
	bool truncated = false;
	const auto add = [&](const String &p_kind, const Variant &p_path, const Variant &p_expected_value, const Variant &p_actual_value) {
		if (differences.size() >= MAX_DIFFERENCES) {
			truncated = true;
			return;
		}
		Dictionary item;
		item["kind"] = p_kind;
		if (p_path.get_type() != Variant::NIL) {
			item["path"] = p_path;
		}
		item["expected"] = p_expected_value;
		item["actual"] = p_actual_value;
		differences.push_back(item);
	};
	const auto ignored = [&](const char *p_kind) {
		return !p_verify && p_op.equivalence_ignore.has(p_kind);
	};
	const Dictionary expected = p_expected.get("outcome", Dictionary());
	const Dictionary actual = p_actual.get("outcome", Dictionary());

	const Dictionary expected_files = files_index(expected.get("files", Dictionary()));
	const Dictionary actual_files = files_index(actual.get("files", Dictionary()));
	Array paths = expected_files.keys();
	for (const Variant &path : actual_files.keys()) {
		if (!paths.has(path)) {
			paths.push_back(path);
		}
	}
	paths.sort();
	for (const Variant &path : paths) {
		const String mode = compare_mode(p_op, path);
		if (mode == "ignore") {
			continue;
		}
		if (!expected_files.has(path) || !actual_files.has(path)) {
			add("files", path, expected_files.has(path) ? Variant(Dictionary(expected_files[path])["kind"]) : Variant("unchanged"), actual_files.has(path) ? Variant(Dictionary(actual_files[path])["kind"]) : Variant("unchanged"));
			continue;
		}
		const Dictionary e = expected_files[path];
		const Dictionary a = actual_files[path];
		if (e["kind"] != a["kind"]) {
			add("files", path, e["kind"], a["kind"]);
			continue;
		}
		if (mode == "exists" || String(e["kind"]) == "deleted") {
			continue;
		}
		if (mode == "normalized" && e.has("normalized") && a.has("normalized")) {
			if (e["normalized"] != a["normalized"]) {
				add("files", path, e["normalized"], a["normalized"]);
			}
		} else if (e.get("raw", "") != a.get("raw", "")) {
			add("files", path, e.get("raw", ""), a.get("raw", ""));
		}
	}
	if (!ignored("settings") && canonical_text(expected.get("settings", Array())) != canonical_text(actual.get("settings", Array()))) {
		add("settings", Variant(), expected.get("settings", Array()), actual.get("settings", Array()));
	}
	if (!ignored("log")) {
		const Dictionary expected_log = expected.get("log", Dictionary());
		const Dictionary actual_log = actual.get("log", Dictionary());
		for (const char *kind : { "errors", "warnings" }) {
			if (canonical_text(expected_log.get(kind, Array())) != canonical_text(actual_log.get(kind, Array()))) {
				add("log", kind, expected_log.get(kind, Array()), actual_log.get(kind, Array()));
			}
		}
	}
	if (!ignored("editor_history")) {
		const auto names = [](const Dictionary &p_history) {
			Dictionary result;
			for (const Variant &label : p_history.keys()) {
				result[label] = Dictionary(p_history[label]).get("added", Array());
			}
			return result;
		};
		const Dictionary expected_history = names(expected.get("history", Dictionary()));
		const Dictionary actual_history = names(actual.get("history", Dictionary()));
		if (canonical_text(expected_history) != canonical_text(actual_history)) {
			add("editor_history", Variant(), expected_history, actual_history);
		}
	}
	if (!ignored("side_effects")) {
		// M <= B U noise: the actual run may not do anything outside the workspace the expected run (or the editor) did not.
		// Calibration noise is applied exactly once: every caller passes side effects that subtract_noise_dictionary
		// already reduced by their own calibration run. The labels of p_noise only filter set membership (a label is
		// kind|path|after, the same test subtract_noise used, so a second pass removes nothing more); the process count
		// was already reduced by the calibration's count and gets no second allowance here.
		const Dictionary expected_effects = p_expected.get("side_effects", Dictionary());
		const Dictionary actual_effects = p_actual.get("side_effects", Dictionary());
		for (const char *area : { "user", "appdata", "temp" }) {
			const HashSet<String> allowed = section_labels(area_of(expected_effects, area));
			const HashSet<String> noise = section_labels(area_of(p_noise, area));
			for (const String &label : section_labels(area_of(actual_effects, area))) {
				if (!allowed.has(label) && !noise.has(label)) {
					add("side_effects", String(area) + ":" + label.get_slice("|", 1), "absent", label.get_slice("|", 0));
				}
			}
		}
		const int expected_started = int(integer_of(Dictionary(expected_effects.get("process", Dictionary())).get("started", 0), 0));
		const int actual_started = int(integer_of(Dictionary(actual_effects.get("process", Dictionary())).get("started", 0), 0));
		if (actual_started > expected_started) {
			add("side_effects", "process", expected_started, actual_started);
		}
	}
	if (p_verify) {
		const auto seen = [](const Array &p_dialogs) {
			Array result;
			for (const Variant &item : p_dialogs) {
				const Dictionary dialog = item;
				result.push_back(String(dialog.get("class", "")) + "|" + String(dialog.get("title", "")) + "|" + String(dialog.get("handler", -1)));
			}
			return result;
		};
		const Array expected_dialogs = seen(expected.get("dialogs_seen", Array()));
		const Array actual_dialogs = seen(actual.get("dialogs_seen", Array()));
		if (canonical_text(expected_dialogs) != canonical_text(actual_dialogs)) {
			add("dialogs", Variant(), expected_dialogs, actual_dialogs);
		}
		if (expected.has("undo_check") && expected.get("undo_check", "") != actual.get("undo_check", "")) {
			add("undo_check", Variant(), expected.get("undo_check", ""), actual.get("undo_check", ""));
		}
	}
	Dictionary result;
	result["equivalent"] = differences.is_empty();
	result["differences"] = differences;
	if (truncated) {
		result["truncated"] = true;
	}
	return result;
}

String RAHAdapters::decide_route(const Op &p_op, const Array &p_comparisons) {
	if (p_op.route_policy != "auto" || p_op.binding.is_empty() || p_comparisons.is_empty()) {
		return "button";
	}
	for (const Variant &item : p_comparisons) {
		if (!bool(Dictionary(item).get("equivalent", false))) {
			return "button";
		}
	}
	return "method";
}

String RAHAdapters::fingerprint(const Dictionary &p_parts) {
	return canonical_text(p_parts).sha256_text();
}

// ---- Measurement helpers ------------------------------------------------------------------------------------------

String RAHAdapters::state_dir() {
	return OS::get_singleton()->get_environment("RAH_STATE_DIR");
}

Dictionary RAHAdapters::error(const String &p_code, const String &p_message, const Dictionary &p_details) {
	return Read::error(p_code, p_message, p_details);
}

String RAHAdapters::content_hash(const String &p_path, bool p_normalized) {
	if (!FileAccess::exists(p_path)) {
		return String();
	}
	if (p_normalized && text_resource(p_path)) {
		return RAHSideEffects::normalize_text_resource(FileAccess::get_file_as_string(p_path), p_path.get_extension()).sha256_text();
	}
	return FileAccess::get_sha256(p_path);
}

Dictionary RAHAdapters::files_outcome(const RAHSideEffects::Section &p_workspace) {
	const auto entries = [](const Vector<RAHSideEffects::Change> &p_changes, bool p_deleted) {
		Array result;
		for (const RAHSideEffects::Change &change : p_changes) {
			Dictionary item;
			item["path"] = change.path;
			if (!p_deleted) {
				item["raw"] = change.after;
				if (text_resource(change.path)) {
					item["normalized"] = content_hash(change.path, true);
				}
			}
			result.push_back(item);
		}
		return result;
	};
	Dictionary result;
	result["added"] = entries(p_workspace.added, false);
	result["changed"] = entries(p_workspace.changed, false);
	result["deleted"] = entries(p_workspace.deleted, true);
	return result;
}

Dictionary RAHAdapters::log_outcome(const Array &p_lines) {
	Array errors;
	Array warnings;
	bool truncated = false;
	for (const Variant &item : p_lines) {
		const Dictionary line = item;
		if (!bool(line.get("error", false))) {
			continue;
		}
		for (const String &part : String(line.get("text", "")).split("\n", false)) {
			const String text = RAHSideEffects::redact_log_line(part.strip_edges());
			// Source locations differ between builds and add nothing to the class of a failure.
			if (text.is_empty() || text.begins_with("at:") || text.begins_with("GDScript backtrace") || text.begins_with("[")) {
				continue;
			}
			if (errors.size() + warnings.size() >= MAX_LOG_LINES) {
				truncated = true;
				continue;
			}
			(text.begins_with("WARNING") ? warnings : errors).push_back(text);
		}
	}
	errors.sort();
	warnings.sort();
	Dictionary result;
	result["errors"] = errors;
	result["warnings"] = warnings;
	if (truncated) {
		result["truncated"] = true;
	}
	return result;
}

Dictionary RAHAdapters::history_snapshot() {
	Dictionary result;
	EditorUndoRedoManager *manager = EditorUndoRedoManager::get_singleton();
	if (!manager || !EditorNode::get_singleton()) {
		return result;
	}
	const auto add = [&](int p_id, const String &p_label) {
		if (!manager->has_history(p_id)) {
			return;
		}
		EditorUndoRedoManager::History &history = manager->get_or_create_history(p_id);
		Array actions;
		for (const EditorUndoRedoManager::Action &action : history.undo_stack) {
			actions.push_back(RAHSideEffects::redact_log_line(action.action_name));
		}
		Dictionary item;
		item["actions"] = actions;
		item["unsaved"] = manager->is_history_unsaved(p_id);
		result[p_label] = item;
	};
	add(EditorUndoRedoManager::GLOBAL_HISTORY, "global");
	EditorData &data = EditorNode::get_editor_data();
	for (int i = 0; i < data.get_edited_scene_count(); i++) {
		const String path = data.get_scene_path(i);
		add(data.get_scene_history_id(i), path.is_empty() ? "scene:" + itos(i) : path);
	}
	return result;
}

Dictionary RAHAdapters::history_diff(const Dictionary &p_before, const Dictionary &p_after) {
	Dictionary result;
	Array labels = p_after.keys();
	labels.sort();
	for (const Variant &label : labels) {
		const Dictionary after = p_after[label];
		const Dictionary before = p_before.get(label, Dictionary());
		const Array after_actions = after.get("actions", Array());
		const Array before_actions = before.get("actions", Array());
		bool prefix = after_actions.size() >= before_actions.size();
		for (int i = 0; prefix && i < before_actions.size(); i++) {
			prefix = before_actions[i] == after_actions[i];
		}
		const Array added = prefix ? after_actions.slice(before_actions.size()) : after_actions;
		const bool unsaved = after.get("unsaved", false);
		if (added.is_empty() && unsaved == bool(before.get("unsaved", false))) {
			continue;
		}
		Dictionary item;
		item["added"] = added;
		item["count"] = added.size();
		item["unsaved"] = unsaved;
		result[label] = item;
	}
	return result;
}

int RAHAdapters::history_added_count(const Dictionary &p_history) {
	int count = 0;
	for (const Variant &label : p_history.keys()) {
		count += int(Dictionary(p_history[label]).get("count", 0));
	}
	return count;
}

static String setting_value_text(const Variant &p_value, int p_depth = 0) {
	if (p_depth > 8) {
		return "<depth>";
	}
	if (p_value.get_type() == Variant::OBJECT) {
		Object *obj = p_value.get_validated_object();
		if (!obj) {
			return "Object(null)";
		}
		if (Resource *res = Object::cast_to<Resource>(obj)) {
			const String path = res->get_path();
			if (!path.is_empty()) {
				return "Resource(" + String(res->get_class_name()) + ":" + RAHSideEffects::redact_log_line(path) + ")";
			}
		}
		return "Object(" + String(obj->get_class_name()) + ")";
	}
	if (p_value.get_type() == Variant::ARRAY) {
		const Array arr = p_value;
		String out = "[";
		for (int i = 0; i < arr.size(); i++) {
			if (i > 0) {
				out += ",";
			}
			out += setting_value_text(arr[i], p_depth + 1);
		}
		return out + "]";
	}
	if (p_value.get_type() == Variant::DICTIONARY) {
		const Dictionary dict = p_value;
		Array keys = dict.keys();
		keys.sort();
		String out = "{";
		for (int i = 0; i < keys.size(); i++) {
			if (i > 0) {
				out += ",";
			}
			out += setting_value_text(keys[i], p_depth + 1) + ":" + setting_value_text(dict[keys[i]], p_depth + 1);
		}
		return out + "}";
	}
	String text;
	VariantWriter::write_to_string(p_value, text);
	return RAHSideEffects::redact_log_line(text);
}

Dictionary RAHAdapters::settings_snapshot() {
	Dictionary values;
	Dictionary restart;
	const auto collect = [&](Object *p_object, const String &p_scope, bool p_editor) {
		if (!p_object) {
			return;
		}
		List<PropertyInfo> properties;
		p_object->get_property_list(&properties);
		for (const PropertyInfo &info : properties) {
			const String name = info.name;
			if (name.is_empty() || name.begins_with("_") || (info.usage & PROPERTY_USAGE_CATEGORY) || (info.usage & PROPERTY_USAGE_GROUP) || (info.usage & PROPERTY_USAGE_SUBGROUP)) {
				continue;
			}
			// The editor keeps its own bookkeeping in its settings; those keys are never an operation's work.
			if (p_editor && (name.contains("recent") || name.begins_with("run/window_placement") || name.begins_with("interface/editor/display_scale"))) {
				continue;
			}
			const String key = p_scope + "/" + name;
			values[key] = setting_value_text(p_object->get(info.name));
			if (info.usage & PROPERTY_USAGE_RESTART_IF_CHANGED) {
				restart[key] = true;
			}
		}
	};
	collect(ProjectSettings::get_singleton(), "project", false);
	collect(EditorSettings::get_singleton(), "editor", true);
	Dictionary result;
	result["values"] = values;
	result["restart"] = restart;
	return result;
}

Array RAHAdapters::settings_diff(const Dictionary &p_before, const Dictionary &p_after) {
	const Dictionary before = p_before.get("values", Dictionary());
	const Dictionary after = p_after.get("values", Dictionary());
	const Dictionary restart_before = p_before.get("restart", Dictionary());
	const Dictionary restart_after = p_after.get("restart", Dictionary());
	Array keys = after.keys();
	for (const Variant &key : before.keys()) {
		if (!after.has(key)) {
			keys.push_back(key);
		}
	}
	keys.sort();
	Array result;
	for (const Variant &key : keys) {
		const Variant old_value = before.get(key, Variant());
		const Variant new_value = after.get(key, Variant());
		if (old_value == new_value) {
			continue;
		}
		Dictionary item;
		item["scope"] = String(key).get_slice("/", 0);
		item["key"] = String(key).substr(String(key).find("/") + 1);
		item["before"] = old_value;
		item["after"] = new_value;
		item["restart"] = restart_before.has(key) || restart_after.has(key);
		result.push_back(item);
	}
	return result;
}

Array RAHAdapters::save_open_scenes() {
	Array failed;
	EditorUndoRedoManager *manager = EditorUndoRedoManager::get_singleton();
	if (!EditorNode::get_singleton() || !manager) {
		return failed;
	}
	EditorData &data = EditorNode::get_editor_data();
	for (int i = 0; i < data.get_edited_scene_count(); i++) {
		const String path = data.get_scene_path(i);
		if (path.is_empty() || !manager->is_history_unsaved(data.get_scene_history_id(i))) {
			continue;
		}
		if (RAHRegistry::is_error(RAHWriteTools::save_scene(path, i))) {
			failed.push_back(path);
		}
	}
	return failed;
}

RAHSideEffects::Diff RAHAdapters::diff_from_dictionary(const Dictionary &p_value) {
	RAHSideEffects::Diff diff;
	diff.limited = p_value.get("limited", false);
	diff.workspace = section_from(p_value.get("workspace", Dictionary()));
	diff.user = section_from(p_value.get("user", Dictionary()));
	diff.appdata = section_from(p_value.get("appdata", Dictionary()));
	const Dictionary temp = p_value.get("temp", Dictionary());
	diff.temp_persistent = section_from(temp.get("persistent", Dictionary()));
	diff.transient_count = int(integer_of(temp.get("transient", 0), 0));
	diff.transient_observed = temp.get("transient_observed", false);
	diff.transient_overflow = temp.get("transient_overflow", false);
	const Dictionary cache = p_value.get("cache", Dictionary());
	diff.cache_added = int(integer_of(cache.get("added", 0), 0));
	diff.cache_changed = int(integer_of(cache.get("changed", 0), 0));
	diff.cache_deleted = int(integer_of(cache.get("deleted", 0), 0));
	const Dictionary process = p_value.get("process", Dictionary());
	diff.process.observed = process.get("observed", false);
	diff.process.started = int(integer_of(process.get("started", 0), 0));
	diff.process.active_delta = int(integer_of(process.get("active_delta", 0), 0));
	for (const Variant &image : to_array(process.get("images", Array()))) {
		diff.process.images.push_back(image);
	}
	return diff;
}

Dictionary RAHAdapters::subtract_noise_dictionary(const Dictionary &p_effects, const Dictionary &p_noise) {
	RAHSideEffects::Diff effects = diff_from_dictionary(p_effects);
	RAHSideEffects::subtract_noise(effects, diff_from_dictionary(p_noise));
	return effects.to_dictionary();
}

bool RAHAdapters::write_json_atomic(const String &p_path, const Variant &p_value) {
	if (DirAccess::make_dir_recursive_absolute(p_path.get_base_dir()) != OK) {
		return false;
	}
	const String text = JSON::stringify(p_value, "\t", true) + "\n";
	const String paths[3] = { p_path, p_path + ".tmp", p_path + ".old" };
	return RAHAtomicFile::replace(
			[&]() { return write_text(paths[RAHAtomicFile::TEMPORARY], text); },
			[&](RAHAtomicFile::Slot p_slot) { return FileAccess::exists(paths[p_slot]) && FileAccess::get_file_as_string(paths[p_slot]) == text; },
			[&](RAHAtomicFile::Slot p_slot) { return FileAccess::exists(paths[p_slot]); },
			[&](RAHAtomicFile::Slot p_from, RAHAtomicFile::Slot p_to) { return DirAccess::rename_absolute(paths[p_from], paths[p_to]) == OK; },
			[&](RAHAtomicFile::Slot p_slot) { return !FileAccess::exists(paths[p_slot]) || DirAccess::remove_absolute(paths[p_slot]) == OK; },
			[](int p_msec) { OS::get_singleton()->delay_usec(uint32_t(p_msec) * 1000); });
}

Dictionary RAHAdapters::read_json(const String &p_path, Variant &r_value) {
	if (!FileAccess::exists(p_path)) {
		return Read::error("not_found", "no such file: " + p_path.get_file());
	}
	Ref<JSON> json;
	json.instantiate();
	if (json->parse(FileAccess::get_file_as_string(p_path)) != OK) {
		return bad("not valid JSON: " + p_path.get_file());
	}
	r_value = json->get_data();
	return Dictionary();
}

// ---- Tool descriptors ---------------------------------------------------------------------------------------------

Array RAHAdapters::tool_descriptors() {
	Array result;
	Dictionary read_only;
	read_only["readOnlyHint"] = true;
	read_only["destructiveHint"] = false;
	read_only["openWorldHint"] = false;
	const Array contexts = Array{ "data", "gpu" };
	Dictionary addon = typed("string", "The add-on id (its tool group).");

	Dictionary draft_props;
	draft_props["addon"] = addon;
	draft_props["limit"] = typed("integer", "Controls per page (1-500, default 100).");
	draft_props["offset"] = typed("integer", "First control of the page.");
	Dictionary draft_schema = typed("object");
	draft_schema["properties"] = draft_props;
	draft_schema["required"] = Array{ "addon" };
	draft_schema["additionalProperties"] = false;
	Dictionary draft;
	draft["name"] = "addons_adapter_draft";
	draft["title"] = "Draft a verified adapter";
	draft["description"] = "Describe how to record a verified adapter for an add-on's editor buttons: the API 1 adapter.cfg and recording format, the step keys (action, target, item, value, submit, index, text, column, frames, until, timeout_frames, timeout_s), the add-on's owned UI roots, a paged inventory of drivable controls and tool menu items with locators and fingerprints, and its bindable generated tools. Reads only.";
	draft["input_schema"] = draft_schema;
	draft["annotations"] = read_only;
	draft["contexts"] = contexts;
	result.push_back(draft);

	Dictionary locator = free_object("A locator from addons_adapter_draft: {root, path, class, text?}.");
	Dictionary step = free_object("{action: press|menu|set|select|wait, target: locator, item?, value?, submit?, index?, text?, column?, frames?, until?, timeout_frames?, timeout_s?}. Whole-value @arg:<name> tokens bind inputs.");
	Dictionary fixture_props;
	fixture_props["path"] = typed("string", "res:// path the fixture is written to before the run.");
	fixture_props["text"] = typed("string", "UTF-8 content.");
	fixture_props["base64"] = typed("string", "Binary content.");
	Dictionary fixture = typed("object");
	fixture["properties"] = fixture_props;
	fixture["required"] = Array{ "path" };
	fixture["additionalProperties"] = false;
	Dictionary fixtures = typed("array");
	fixtures["items"] = fixture;
	Dictionary sample_props;
	sample_props["name"] = typed("string", "Sample name ([a-z0-9_]).");
	sample_props["args"] = free_object("Input values of this sample.");
	sample_props["fixtures"] = fixtures;
	Dictionary sample = typed("object");
	sample["properties"] = sample_props;
	sample["required"] = Array{ "name" };
	sample["additionalProperties"] = false;
	Dictionary samples = typed("array", "1 to 16 samples; each is recorded on the same reset state.");
	samples["items"] = sample;
	Dictionary steps = typed("array", "The button sequence (at most 64 steps).");
	steps["items"] = step;
	Dictionary dialogs = typed("array", "Dialog handlers: {class, title?, text_contains?, owner?, max?, button?, path?, fields?}. Unknown dialogs are closed, never confirmed.");
	dialogs["items"] = free_object();
	Dictionary requirement = typed("array");
	requirement["items"] = typed("string");
	Dictionary record_props;
	record_props["addon"] = addon;
	record_props["op"] = typed("string", "Operation key ([a-z0-9_]); the adapter tool is <addon>_<op>.");
	record_props["description"] = typed("string", "What the operation does, for the tool description.");
	record_props["binding"] = typed("string", "The generated tool (<addon>_<key>) that calls the same add-on method, to compare against.");
	record_props["route_policy"] = enumerated(Array{ "auto", "button" }, "auto routes to the method when every sample is equivalent.");
	record_props["mode"] = enumerated(Array{ "data", "gpu" });
	record_props["base"] = enumerated(Array{ "project", "minimal" });
	record_props["isolation"] = enumerated(Array{ "reset", "restart" }, "reset replays every run in one replay editor; restart starts one editor per run.");
	record_props["timeout_s"] = typed("integer", "Per-run budget in seconds (1-600, default 60).");
	record_props["inputs"] = free_object("Input name -> JSON schema.");
	record_props["arg_kinds"] = string_map(enumerated(Array{ "res_path", "scene_path", "node_address", "plain" }), "Input name -> res_path, scene_path, node_address or plain.");
	record_props["method_args"] = free_object("The bound method's arguments, with whole-value @arg:<name> tokens.");
	record_props["declared_requires"] = requirement;
	record_props["declared_read_only"] = typed("boolean", "Declare the operation read-only; the measurement must agree.");
	record_props["equivalence_ignore"] = string_map(typed("string"), "editor_history, log, settings or side_effects -> the reason the difference does not matter.");
	record_props["compare"] = string_map(enumerated(Array{ "bytes", "normalized", "exists", "ignore" }), "File glob -> comparison.");
	record_props["editor_state"] = free_object("{scenes, current, selection, edit, main_screen, files}, with @arg: tokens.");
	record_props["steps"] = steps;
	record_props["dialogs"] = dialogs;
	record_props["samples"] = samples;
	Dictionary record_schema = typed("object");
	record_schema["properties"] = record_props;
	record_schema["required"] = Array{ "addon", "op", "steps", "samples" };
	record_schema["additionalProperties"] = false;
	Dictionary record;
	record["name"] = "addons_adapter_record";
	record["title"] = "Record a verified adapter";
	record["description"] = "Record an add-on button operation in the replay sandbox (a scratch editor on a mirror of the workspace): a calibration run, the button steps with measured side effects, an undo check and an idempotence pass per sample, and the bound method for comparison. Routes to the method only when every sample is equivalent. Stages the result for addons_adapter_save; never touches this editor. Long-running job.";
	record["input_schema"] = record_schema;
	record["annotations"] = read_only;
	record["contexts"] = contexts;
	record["long_running"] = true;
	result.push_back(record);

	Dictionary save_props;
	save_props["addon"] = addon;
	save_props["staging"] = typed("string", "The staging id addons_adapter_record returned (stg-<hex>).");
	save_props["target"] = enumerated(Array{ "project", "shipped" }, "project writes res://rah/adapters/<id>/; shipped writes res://addons/<folder>/rah_adapter/.");
	save_props["replace"] = typed("boolean", "Replace an op of the same key (default false).");
	Dictionary save_schema = typed("object");
	save_schema["properties"] = save_props;
	save_schema["required"] = Array{ "addon", "staging" };
	save_schema["additionalProperties"] = false;
	Dictionary write_annotations;
	write_annotations["readOnlyHint"] = false;
	write_annotations["destructiveHint"] = false;
	write_annotations["openWorldHint"] = false;
	Dictionary save;
	save["name"] = "addons_adapter_save";
	save["title"] = "Save a verified adapter";
	save["description"] = "Validate a staged recording and write adapter.cfg (with plugin_version, addon_hash, redot and rah pins), the recording JSON, content-addressed blobs and .gdignore in a workspace transaction. Refuses local system paths and an existing op unless replace is true.";
	save["input_schema"] = save_schema;
	save["annotations"] = write_annotations;
	save["contexts"] = contexts;
	result.push_back(save);

	Dictionary verify_props;
	verify_props["addon"] = addon;
	verify_props["op"] = typed("string", "One op key; all ops when omitted.");
	Dictionary verify_schema = typed("object");
	verify_schema["properties"] = verify_props;
	verify_schema["required"] = Array{ "addon" };
	verify_schema["additionalProperties"] = false;
	Dictionary verify;
	verify["name"] = "addons_adapter_verify";
	verify["title"] = "Verify adapters";
	verify["description"] = "Replay an add-on's adapter recordings in the replay sandbox and compare files, editor history, settings, errors, dialogs and side effects. A verified op is callable; a mismatch disables it with a structured diff. Long-running job.";
	verify["input_schema"] = verify_schema;
	verify["annotations"] = read_only;
	verify["contexts"] = contexts;
	verify["long_running"] = true;
	result.push_back(verify);
	return result;
}

Dictionary RAHAdapters::adapter_tool_descriptor(const String &p_id, const Op &p_op) {
	Dictionary descriptor;
	descriptor["api"] = 1;
	descriptor["name"] = p_id + "_" + p_op.key;
	descriptor["addon_id"] = p_id;
	descriptor["description"] = p_op.description.strip_edges() + " Verified adapter: drives the add-on's own editor controls with explicit arguments, in a write transaction.";
	descriptor["input_schema"] = input_schema(p_op);
	Dictionary annotations;
	annotations["readOnlyHint"] = false; // The button route always runs as a write transaction.
	annotations["destructiveHint"] = bool(p_op.annotations.get("destructiveHint", false));
	annotations["idempotentHint"] = bool(p_op.annotations.get("idempotentHint", false));
	annotations["openWorldHint"] = false;
	descriptor["annotations"] = annotations;
	// The union of what the op declares and what recording measured (a hand-edited adapter.cfg can list a declared
	// requirement the derived list lacks); sync adds the replaced manifest entry's requires too.
	Array requirements;
	for (const Array &list : { p_op.declared_requires, p_op.derived_requires }) {
		for (const Variant &item : list) {
			if (valid_requirement(item) && !requirements.has(item)) {
				requirements.push_back(item);
			}
		}
	}
	descriptor["requires"] = requirements;
	descriptor["contexts"] = Array{ p_op.mode };
	return descriptor;
}

// ---- Instance: loading and state ------------------------------------------------------------------------------------

RAHAdapters::RAHAdapters(RAHRegistry *p_registry) :
		registry(p_registry) {
	next_replay = (uint64_t(Time::get_singleton()->get_unix_time_from_system() * 1000.0) & ((1ull << 44) - 1)) + 1;
}

RAHAdapters::~RAHAdapters() {
	shutdown();
}

String RAHAdapters::_state_dir() const {
	return test_state_dir.is_empty() ? state_dir() : test_state_dir;
}

void RAHAdapters::_load_persisted() {
	if (persisted_loaded) {
		return;
	}
	persisted_loaded = true;
	const String dir = _state_dir();
	if (dir.is_empty()) {
		return;
	}
	Variant value;
	if (read_json(dir.path_join("adapters/verification.json"), value).is_empty() && value.get_type() == Variant::DICTIONARY) {
		persisted = Dictionary(value).get("ops", Dictionary());
	}
}

bool RAHAdapters::_save_persisted() {
	const String dir = _state_dir();
	if (dir.is_empty()) {
		return false;
	}
	Dictionary value;
	value["format"] = "rah.adapter.state";
	value["ops"] = persisted;
	return write_json_atomic(dir.path_join("adapters/verification.json"), value);
}

void RAHAdapters::_notice(const String &p_kind, const OpState &p_state, const String &p_message) {
	const String key = p_kind + "|" + p_state.addon + "/" + p_state.op.key + "|" + p_state.fingerprint + "|" + p_state.state;
	if (noticed.has(key)) {
		return;
	}
	noticed.insert(key);
	Dictionary notice;
	notice["kind"] = p_kind;
	notice["addon"] = p_state.addon;
	notice["op"] = p_state.op.key;
	notice["tool"] = p_state.op.route == "method" ? p_state.op.binding : p_state.addon + "_" + p_state.op.key;
	notice["state"] = p_state.state;
	// A timeout and a later refused call share the same one-time notice.
	notice["message"] = p_state.state == "hung" ? String("This adapter operation did not finish. Verify it with addons_adapter_verify before using it again.") : p_message;
	if (!p_state.diff.is_empty()) {
		notice["diff"] = bounded(p_state.diff);
	}
	notices.push_back(notice);
}

void RAHAdapters::_set_state(OpState &r_state, const String &p_state, const Dictionary &p_diff, bool p_notice) {
	r_state.state = p_state;
	r_state.diff = bounded(p_diff);
	if (p_state == "verified" && r_state.hung) {
		hung_tools.erase(r_state.addon + "_" + r_state.op.key);
		r_state.hung = false;
	}
	if (p_state != "verifying") {
		Dictionary item;
		item["fingerprint"] = r_state.fingerprint;
		item["state"] = p_state;
		item["diff"] = r_state.diff;
		persisted[r_state.addon + "/" + r_state.op.key] = item;
		_save_persisted();
	}
	if (p_notice && listed(p_state, FAILING_STATES)) {
		_notice("adapter_mismatch", r_state, "The adapter op no longer matches its recording; its tool is disabled. Re-record it with addons_adapter_record or check the add-on change.");
	}
}

void RAHAdapters::_check_inflight() {
	if (inflight_checked) {
		return;
	}
	inflight_checked = true;
	const String dir = _state_dir();
	if (dir.is_empty()) {
		return;
	}
	const String path = dir.path_join("adapters/inflight.json");
	Variant value;
	if (!read_json(path, value).is_empty()) {
		return;
	}
	const Dictionary marker = value;
	const String tool = marker.get("tool", "");
	if (tool.is_empty()) {
		DirAccess::remove_absolute(path);
		return;
	}
	hung_tools.insert(tool);
	// A supervisor can replace this editor before the client sees the notice.
	// Retire the cached verdict before consuming the only evidence of the interruption.
	const String key = String(marker.get("addon", "")) + "/" + String(marker.get("op", ""));
	if (persisted.has(key)) {
		Dictionary item = persisted[key];
		Dictionary diff;
		diff["reason"] = "interrupted_call";
		item["state"] = "hung";
		item["diff"] = diff;
	}
	if (!persisted.has(key) || _save_persisted()) {
		DirAccess::remove_absolute(path);
	}
	Dictionary notice;
	notice["kind"] = "adapter_hung";
	notice["tool"] = tool;
	notice["addon"] = marker.get("addon", "");
	notice["op"] = marker.get("op", "");
	notice["message"] = "A call of this adapter tool did not finish before the sandbox restarted. The tool is disabled. Verify it with addons_adapter_verify and record the operation again if it hangs.";
	notices.push_back(notice);
}

String RAHAdapters::_plugin_version(const String &p_folder) {
	const String path = p_folder.path_join("plugin.cfg");
	if (!FileAccess::exists(path)) {
		return String();
	}
	Ref<ConfigFile> config;
	config.instantiate();
	return config->load(path) == OK ? String(config->get_value("plugin", "version", "")) : String();
}

String RAHAdapters::_binding_pin(const String &p_id, const String &p_folder, const String &p_binding) {
	if (p_binding.is_empty()) {
		return String();
	}
	String path = p_folder.path_join("rah_tools.cfg");
	if (!FileAccess::exists(path)) {
		path = "res://rah/addons/" + p_id + "/rah_tools.cfg";
	}
	if (!FileAccess::exists(path)) {
		return "missing";
	}
	Ref<ConfigFile> config;
	config.instantiate();
	if (config->load(path) != OK) {
		return "invalid";
	}
	const String section = "tool." + p_binding.trim_prefix(p_id + "_");
	return config->has_section(section) ? String(config->get_value(section, "pin", "unpinned")) : String("missing");
}

String RAHAdapters::_binding_descriptor(const String &p_binding) const {
	if (p_binding.is_empty() || !registry) {
		return String();
	}
	const RAHRegistry::Tool *tool = registry->tools.getptr(p_binding);
	return tool ? canonical_text(tool->descriptor).sha256_text() : String("missing");
}

Dictionary RAHAdapters::_record_pins(const String &p_addon, const String &p_folder, const String &p_binding) const {
	String stamp;
	const Adapter *previous = adapters.getptr(p_addon);
	Dictionary pins;
	pins["plugin_version"] = _plugin_version(p_folder);
	pins["addon_hash"] = _addon_hash(p_folder, stamp, previous ? previous->stamp : String(), previous ? previous->addon_hash : String());
	pins["binding_pin"] = _binding_pin(p_addon, p_folder, p_binding);
	pins["binding_descriptor"] = _binding_descriptor(p_binding);
	return pins;
}

String RAHAdapters::_tree_stamp(const Vector<String> &p_roots) {
	String stamp;
	for (const String &root : p_roots) {
		if (FileAccess::exists(root)) {
			stamp += root + ":" + itos(FileAccess::get_size(root)) + ":" + itos(int64_t(FileAccess::get_modified_time(root))) + "\n";
			continue;
		}
		Vector<String> pending;
		pending.push_back(root);
		int budget = 2048;
		while (!pending.is_empty() && budget > 0) {
			const String folder = pending[pending.size() - 1];
			pending.remove_at(pending.size() - 1);
			Ref<DirAccess> dir = DirAccess::open(folder);
			if (dir.is_null()) {
				continue;
			}
			Vector<String> names;
			dir->list_dir_begin();
			for (String name = dir->get_next(); !name.is_empty() && budget > 0; name = dir->get_next()) {
				if (name == "." || name == ".." || dir->is_link(name)) {
					continue;
				}
				budget--;
				const String path = folder.path_join(name);
				if (dir->current_is_dir()) {
					pending.push_back(path);
				} else {
					names.push_back(path);
				}
			}
			dir->list_dir_end();
			names.sort();
			for (const String &path : names) {
				stamp += path + ":" + itos(FileAccess::get_size(path)) + ":" + itos(int64_t(FileAccess::get_modified_time(path))) + "\n";
			}
		}
	}
	return stamp.sha256_text();
}

String RAHAdapters::_addon_hash(const String &p_folder, String &r_stamp, const String &p_previous_stamp, const String &p_previous_hash) {
	Vector<String> files;
	Vector<String> stamps;
	Vector<String> pending;
	pending.push_back(p_folder);
	while (!pending.is_empty() && files.size() < MAX_HASH_FILES) {
		const String folder = pending[pending.size() - 1];
		pending.remove_at(pending.size() - 1);
		Ref<DirAccess> dir = DirAccess::open(folder);
		if (dir.is_null()) {
			continue;
		}
		dir->list_dir_begin();
		for (String name = dir->get_next(); !name.is_empty(); name = dir->get_next()) {
			if (name == "." || name == ".." || name == ".godot" || name == ".git" || dir->is_link(name)) {
				continue;
			}
			const String path = folder.path_join(name);
			if (dir->current_is_dir()) {
				// The adapter is fingerprinted through its own bytes, not as part of the add-on.
				if (path != p_folder.path_join("rah_adapter")) {
					pending.push_back(path);
				}
			} else if (files.size() < MAX_HASH_FILES) {
				files.push_back(path);
			}
		}
		dir->list_dir_end();
	}
	files.sort();
	String stamp;
	for (const String &path : files) {
		stamp += path.trim_prefix(p_folder) + ":" + itos(FileAccess::get_size(path)) + ":" + itos(int64_t(FileAccess::get_modified_time(path))) + "\n";
	}
	r_stamp = stamp.sha256_text();
	if (r_stamp == p_previous_stamp && !p_previous_hash.is_empty()) {
		return p_previous_hash;
	}
	String content;
	uint64_t bytes = 0;
	for (const String &path : files) {
		bytes += uint64_t(MAX(int64_t(0), FileAccess::get_size(path)));
		content += path.trim_prefix(p_folder) + ":" + (bytes <= MAX_HASH_BYTES ? FileAccess::get_sha256(path) : String("size:") + itos(FileAccess::get_size(path))) + "\n";
	}
	return content.sha256_text();
}

Dictionary RAHAdapters::_load_source(const String &p_root, const String &p_id, Config &r_config, HashMap<String, Vector<Dictionary>> &r_recordings, HashMap<String, String> &r_bytes, Array &r_errors) {
	const String text = FileAccess::get_file_as_string(p_root.path_join("adapter.cfg"));
	Dictionary failure = parse_config(text, r_config);
	if (failure.is_empty() && r_config.id != p_id) {
		failure = bad("adapter id must match the add-on id");
	}
	if (!failure.is_empty()) {
		Dictionary item;
		item["source"] = p_root;
		item["error"] = failure.get("message", "");
		r_errors.push_back(item);
		return failure;
	}
	r_bytes["adapter.cfg"] = text.sha256_text();
	for (const Op &op : r_config.ops) {
		Vector<Dictionary> recordings;
		for (const Variant &sample : op.samples) {
			const String path = p_root.path_join(op.key).path_join(String(sample) + ".json");
			Dictionary recording;
			Dictionary problem;
			if (!FileAccess::exists(path)) {
				problem = Read::error("not_found", "missing recording " + op.key + "/" + String(sample) + ".json");
			} else {
				const String recording_text = FileAccess::get_file_as_string(path);
				r_bytes[op.key + "/" + String(sample)] = recording_text.sha256_text();
				problem = parse_recording(recording_text, recording, p_id, op.key, sample);
				if (problem.is_empty()) {
					// A method-route op is only as good as its method evidence (M6D-D10).
					problem = validate_method_evidence(op, recording);
				}
			}
			for (const Variant &item : Array(recording.get("fixtures", Array()))) {
				if (!problem.is_empty()) {
					break;
				}
				const String blob = p_root.path_join("blobs").path_join(Dictionary(item)["blob"]);
				if (!FileAccess::exists(blob) || FileAccess::get_sha256(blob) != String(Dictionary(item)["blob"])) {
					problem = Read::error("not_found", "missing or damaged blob for " + String(Dictionary(item)["path"]));
				} else if (RAHSideEffects::bytes_contain_local_path(FileAccess::get_file_as_bytes(blob))) {
					problem = Read::error("local_path", "the blob for " + String(Dictionary(item)["path"]) + " contains a local system path");
				}
			}
			if (!problem.is_empty()) {
				Dictionary item;
				item["op"] = op.key;
				item["sample"] = sample;
				item["error"] = problem.get("message", "");
				r_errors.push_back(item);
				recordings.push_back(Dictionary());
				continue;
			}
			recordings.push_back(recording);
		}
		r_recordings[op.key] = recordings;
	}
	return Dictionary();
}

RAHAdapters::Adapter RAHAdapters::_load_adapter(const String &p_id, const String &p_folder, const Adapter *p_previous, bool p_force) {
	Adapter adapter;
	adapter.id = p_id;
	adapter.folder = p_folder;
	const String shipped_root = p_folder.path_join("rah_adapter");
	const String project_root = "res://rah/adapters/" + p_id;
	adapter.shipped = FileAccess::exists(shipped_root.path_join("adapter.cfg"));
	adapter.project = FileAccess::exists(project_root.path_join("adapter.cfg"));
	if (!adapter.shipped && !adapter.project) {
		return adapter;
	}
	adapter.version = _plugin_version(p_folder);
	adapter.addon_hash = _addon_hash(p_folder, adapter.stamp, (!p_force && p_previous) ? p_previous->stamp : String(), (!p_force && p_previous) ? p_previous->addon_hash : String());
	adapter.source_stamp = _tree_stamp(Vector<String>{ shipped_root, project_root, p_folder.path_join("rah_tools.cfg"), "res://rah/addons/" + p_id + "/rah_tools.cfg" });
	if (!p_force && p_previous && p_previous->source_stamp == adapter.source_stamp && p_previous->addon_hash == adapter.addon_hash && p_previous->version == adapter.version &&
			p_previous->shipped == adapter.shipped && p_previous->project == adapter.project) {
		// Nothing the fingerprints are built from changed: keep the loaded adapter and its session states.
		Adapter same = *p_previous;
		same.stamp = adapter.stamp;
		return same;
	}
	struct Source {
		String kind;
		String root;
		Config config;
		HashMap<String, Vector<Dictionary>> recordings;
		HashMap<String, String> bytes;
		bool loaded = false;
	};
	Source sources[2];
	sources[0].kind = "shipped";
	sources[0].root = shipped_root;
	sources[1].kind = "project";
	sources[1].root = project_root;
	for (Source &source : sources) {
		if ((source.kind == "shipped" && adapter.shipped) || (source.kind == "project" && adapter.project)) {
			source.loaded = _load_source(source.root, p_id, source.config, source.recordings, source.bytes, adapter.errors).is_empty();
		}
	}
	for (Source &source : sources) {
		if (!source.loaded) {
			continue;
		}
		for (const Op &op : source.config.ops) {
			if (adapter.ops.has(op.key)) {
				adapter.shadowed.push_back(op.key); // Shipped beats project, per op.
				continue;
			}
			OpState state;
			state.addon = p_id;
			state.source = source.kind;
			state.root = source.root;
			state.op = op;
			if (source.recordings.has(op.key)) {
				state.recordings = source.recordings[op.key];
			}
			for (const Variant &item : adapter.errors) {
				if (Dictionary(item).get("op", "") == Variant(op.key)) {
					state.recording_errors.push_back(item);
				}
			}
			Dictionary pins;
			pins["plugin_version"] = adapter.version;
			pins["addon_hash"] = adapter.addon_hash;
			pins["binding_pin"] = _binding_pin(p_id, p_folder, op.binding);
			pins["redot"] = redot_stamp();
			pins["rah"] = rah_stamp();
			Dictionary bytes;
			bytes["adapter.cfg"] = source.bytes.has("adapter.cfg") ? source.bytes["adapter.cfg"] : String();
			for (const Variant &sample : op.samples) {
				const String key = op.key + "/" + String(sample);
				bytes[key] = source.bytes.has(key) ? source.bytes[key] : String();
			}
			pins["bytes"] = bytes;
			state.pins = pins;
			state.fingerprint = fingerprint(pins);
			const String key = p_id + "/" + op.key;
			const OpState *previous = p_previous ? p_previous->ops.getptr(op.key) : nullptr;
			const Dictionary stored = persisted.get(key, Dictionary());
			if (previous && previous->fingerprint == state.fingerprint) {
				state.state = previous->state;
				state.diff = previous->diff;
				state.hung = previous->hung;
			} else if (String(stored.get("fingerprint", "")) == state.fingerprint) {
				state.state = stored.get("state", "unverified");
				state.diff = stored.get("diff", Dictionary());
			} else {
				state.state = "unverified";
				Dictionary diff;
				diff["reason"] = stored.is_empty() ? "never_verified" : "fingerprint_changed";
				Array changed;
				if (source.config.plugin_version != adapter.version) {
					changed.push_back("plugin_version");
				}
				if (source.config.addon_hash != adapter.addon_hash) {
					changed.push_back("addon_hash");
				}
				if (source.config.redot != redot_stamp()) {
					changed.push_back("redot");
				}
				if (source.config.rah != rah_stamp()) {
					changed.push_back("rah");
				}
				diff["pins"] = changed;
				state.diff = diff;
			}
			if (!state.recording_errors.is_empty()) {
				state.state = "error";
				Dictionary diff;
				diff["reason"] = "recordings";
				diff["recordings"] = state.recording_errors;
				state.diff = bounded(diff);
			}
			if (hung_tools.has(p_id + "_" + op.key) || (!op.binding.is_empty() && hung_tools.has(op.binding))) {
				state.hung = true;
				state.state = "hung";
			}
			adapter.order.push_back(op.key);
			adapter.ops[op.key] = state;
		}
	}
	adapter.order.sort();
	// One op per method binding: two method-route ops bound to the same generated tool would each claim its gate,
	// requirements and call-time check. Both are in error until all but one are recorded again (shown here, not
	// persisted; the gate refuses the tool whatever their states say).
	HashMap<String, Vector<String>> bound;
	for (const String &key : adapter.order) {
		const Op &op = adapter.ops[key].op;
		if (op.route == "method" && !op.binding.is_empty()) {
			bound[op.binding].push_back(key);
		}
	}
	for (const KeyValue<String, Vector<String>> &item : bound) {
		if (item.value.size() < 2) {
			continue;
		}
		Array keys;
		for (const String &key : item.value) {
			keys.push_back(key);
		}
		for (const String &key : item.value) {
			OpState &state = adapter.ops[key];
			state.state = "error";
			Dictionary diff;
			diff["reason"] = "duplicate_binding";
			diff["binding"] = item.key;
			diff["ops"] = keys;
			state.diff = diff;
		}
	}
	return adapter;
}

RAHAdapters::OpState *RAHAdapters::_find(const String &p_key) {
	const String addon = p_key.get_slice("/", 0);
	Adapter *adapter = adapters.getptr(addon);
	return adapter ? adapter->ops.getptr(p_key.get_slice("/", 1)) : nullptr;
}

const RAHAdapters::OpState *RAHAdapters::_find(const String &p_key) const {
	const String addon = p_key.get_slice("/", 0);
	const Adapter *adapter = adapters.getptr(addon);
	return adapter ? adapter->ops.getptr(p_key.get_slice("/", 1)) : nullptr;
}

String RAHAdapters::_folder_of(const String &p_addon) const {
	const HashMap<String, String> folders = RAHRegistry::_project_addon_folders();
	return folders.has(p_addon) ? folders[p_addon] : String();
}

bool RAHAdapters::_addon_enabled(const String &p_addon) const {
	return registry && registry->enabled_addons.has(p_addon);
}

void RAHAdapters::scan(bool p_force) {
	if (scanning) {
		return;
	}
	const uint64_t now = OS::get_singleton()->get_ticks_msec();
	if (!p_force && last_scan_msec != 0 && now - last_scan_msec < 1000) {
		return;
	}
	scanning = true;
	last_scan_msec = now;
	_load_persisted();
	_check_inflight();
	HashMap<String, Adapter> next;
	for (const KeyValue<String, String> &addon : RAHRegistry::_project_addon_folders()) {
		const Adapter adapter = _load_adapter(addon.key, addon.value, adapters.getptr(addon.key), p_force);
		if (adapter.shipped || adapter.project) {
			next[addon.key] = adapter;
		}
	}
	adapters = next;
	replaced.clear();
	bindings.clear();
	HashMap<String, String> owners;
	for (const KeyValue<String, Adapter> &adapter : adapters) {
		for (const KeyValue<String, OpState> &op : adapter.value.ops) {
			const String name = adapter.key + "_" + op.key;
			if (op.value.op.route == "button") {
				replaced.insert(name);
				owners[name] = adapter.key;
			} else if (!op.value.op.binding.is_empty()) {
				// Every op bound to the tool is kept: a second op never silently replaces the first's gate,
				// requirements or call-time check (a tool bound more than once is refused at the gate).
				bindings[op.value.op.binding].push_back(adapter.key + "/" + op.key);
			}
		}
	}
	for (KeyValue<String, Vector<String>> &bound : bindings) {
		bound.value.sort();
	}
	// A generated tool that an adapter starts or stops replacing is generated again by the next refresh.
	HashSet<String> touched;
	for (const KeyValue<String, String> &owner : owners) {
		if (!previous_replaced_owner.has(owner.key)) {
			touched.insert(owner.value);
		}
	}
	for (const KeyValue<String, String> &owner : previous_replaced_owner) {
		if (!owners.has(owner.key)) {
			touched.insert(owner.value);
		}
	}
	previous_replaced_owner = owners;
	if (registry && registry->generated_tools) {
		for (const String &addon : touched) {
			registry->generated_tools->invalidate(addon);
		}
	}
	// Fingerprint changes of an enabled add-on start a background verification; refresh itself never replays.
	for (KeyValue<String, Adapter> &adapter : adapters) {
		if (!_addon_enabled(adapter.key)) {
			continue;
		}
		for (const String &key : adapter.value.order) {
			const OpState &state = adapter.value.ops[key];
			if (state.state == "unverified" && !state.hung && state.recording_errors.is_empty() && String(state.diff.get("reason", "")) == "fingerprint_changed") {
				(void)_start_background_verify(adapter.key, key);
			}
		}
	}
	scanning = false;
}

void RAHAdapters::sync() {
	if (!registry) {
		return;
	}
	HashMap<String, String> wanted; // tool -> addon/op
	for (const KeyValue<String, Adapter> &adapter : adapters) {
		for (const KeyValue<String, OpState> &op : adapter.value.ops) {
			if (op.value.op.route == "button") {
				wanted[adapter.key + "_" + op.key] = adapter.key + "/" + op.key;
			}
		}
	}
	bool changed = false;
	Vector<String> current;
	for (const KeyValue<String, String> &tool : adapter_tools) {
		current.push_back(tool.key);
	}
	for (const String &name : current) {
		const OpState *state = wanted.has(name) ? _find(wanted[name]) : nullptr;
		const String descriptor = state ? canonical_text(_button_descriptor(*state)) : String();
		RAHRegistry::Tool *tool = registry->tools.getptr(name);
		const bool ours = tool && tool->handler.get_object() == this;
		if (state && ours && adapter_tool_text.has(name) && adapter_tool_text[name] == descriptor) {
			continue;
		}
		if (ours) {
			registry->tools.erase(name);
			const int index = int(registry->order.find(name));
			if (index >= 0) {
				registry->order.remove_at(index);
			}
			changed = true;
		}
		adapter_tools.erase(name);
		adapter_tool_text.erase(name);
	}
	for (const KeyValue<String, String> &tool : wanted) {
		if (adapter_tools.has(tool.key)) {
			continue;
		}
		const OpState *state = _find(tool.value);
		if (!state) {
			continue;
		}
		RAHRegistry::Tool *existing = registry->tools.getptr(tool.key);
		if (existing && existing->generated && registry->generated_tools) {
			registry->generated_tools->drop(tool.key);
			existing = nullptr;
		}
		if (existing) {
			continue; // A hand-registered tool of the same name keeps its name.
		}
		const Dictionary descriptor = _button_descriptor(*state);
		if (registry->_register_tool(descriptor, callable_mp(this, &RAHAdapters::_invoke_button).bind(tool.key), true) != OK) {
			continue;
		}
		RAHRegistry::Tool &registered = registry->tools[tool.key];
		registered.core = false;
		registered.addon_id = state->addon;
		adapter_tools[tool.key] = tool.value;
		adapter_tool_text[tool.key] = canonical_text(descriptor);
	}
	if (changed) {
		registry->revision++;
		registry->emit_signal(SNAME("tools_changed"));
	}
}

Array RAHAdapters::take_notices() {
	Array result = notices;
	notices = Array();
	return result;
}

bool RAHAdapters::gate(const String &p_tool, Dictionary &r_out) {
	String key;
	OpState duplicate;
	OpState *state = nullptr;
	if (adapter_tools.has(p_tool)) {
		key = adapter_tools[p_tool];
		state = _find(key);
	} else if (const Vector<String> *bound = bindings.getptr(p_tool)) {
		key = bound->is_empty() ? String() : (*bound)[0];
		state = _find(key);
		if (state && bound->size() > 1) {
			// One op per method binding: a tool more than one op is bound to never runs through any of them.
			duplicate = *state;
			Array keys;
			for (const String &item : *bound) {
				keys.push_back(item);
			}
			Dictionary diff;
			diff["reason"] = "duplicate_binding";
			diff["binding"] = p_tool;
			diff["ops"] = keys;
			duplicate.state = "error";
			duplicate.hung = false;
			duplicate.diff = diff;
			state = &duplicate;
		}
	} else {
		return false;
	}
	if (!state || (state->state == "verified" && !state->hung)) {
		return false;
	}
	const bool unverified = state->state == "unverified" || state->state == "verifying";
	const String code = unverified ? "adapter_unverified" : "adapter_mismatch";
	r_out["error"] = unverified ? "adapter op '" + key + "' is not verified for this add-on version yet; run addons_adapter_verify (or wait for its job)" : "adapter op '" + key + "' failed verification (" + state->state + "); its tool is disabled";
	Dictionary details;
	details["code"] = code;
	details["addon"] = state->addon;
	details["op"] = state->op.key;
	details["tool"] = p_tool;
	details["state"] = state->state;
	if (!state->diff.is_empty()) {
		details["diff"] = bounded(state->diff);
	}
	details["recommendation"] = (unverified || state->state == "hung") ? "addons_adapter_verify" : "addons_adapter_record";
	r_out["details"] = details;
	_notice(unverified ? "adapter_reverify" : "adapter_mismatch", *state, unverified ? "This adapter op is waiting for verification against the current add-on." : "This adapter op failed verification; its tool is disabled until it is recorded again.");
	const Array pending_notices = take_notices();
	if (!pending_notices.is_empty()) {
		Array all = r_out.get("notices", Array());
		all.append_array(pending_notices);
		r_out["notices"] = all;
	}
	return true;
}

Dictionary RAHAdapters::group_info(const String &p_addon) const {
	const Adapter *adapter = adapters.getptr(p_addon);
	if (!adapter) {
		return Dictionary();
	}
	Dictionary info;
	info["source"] = adapter->shipped && adapter->project ? "both" : (adapter->shipped ? "shipped" : "project");
	Array ops;
	for (const String &key : adapter->order) {
		const OpState &state = adapter->ops[key];
		Dictionary item;
		item["op"] = key;
		item["source"] = state.source;
		item["route"] = state.op.route;
		item["state"] = state.state;
		item["tool"] = state.op.route == "button" ? p_addon + "_" + key : state.op.binding;
		if (!state.diff.is_empty() && state.state != "verified") {
			item["diff"] = bounded(state.diff);
		}
		ops.push_back(item);
	}
	info["ops"] = ops;
	if (!adapter->shadowed.is_empty()) {
		info["shadowed"] = adapter->shadowed;
	}
	if (!adapter->errors.is_empty()) {
		info["errors"] = adapter->errors;
	}
	return info;
}

Dictionary RAHAdapters::tool_meta(const String &p_tool) const {
	String key;
	bool duplicate = false;
	if (adapter_tools.has(p_tool)) {
		key = adapter_tools[p_tool];
	} else if (const Vector<String> *bound = bindings.getptr(p_tool)) {
		key = bound->is_empty() ? String() : (*bound)[0];
		duplicate = bound->size() > 1;
	} else {
		return Dictionary();
	}
	const OpState *state = _find(key);
	if (!state) {
		return Dictionary();
	}
	Dictionary meta;
	Dictionary adapter;
	adapter["addon"] = state->addon;
	adapter["op"] = state->op.key;
	adapter["route"] = state->op.route;
	adapter["state"] = duplicate ? String("error") : state->state;
	meta["rah/adapter"] = adapter;
	if (!state->op.equivalence_ignore.is_empty()) {
		meta["rah/verified_differences"] = state->op.equivalence_ignore;
	}
	return meta;
}

String RAHAdapters::_start_background_verify(const String &p_addon, const String &p_op) {
	OpState *state = _find(p_addon + "/" + p_op);
	if (!state || !registry) {
		return String();
	}
	const String request_key = p_addon + "/" + p_op + "|" + state->fingerprint;
	if (verify_requested.has(request_key)) {
		// A job in flight for this fingerprint. _finish_pending drops the entry once the job's reply is applied, so an
		// add-on reverted to a fingerprint verified before is verified again. An entry stays when no replay answered (the
		// replay sandbox was unavailable, or the job was refused before it replayed): the op is still unverified and is
		// not sent to the same refusal on every scan.
		return verify_requested[request_key];
	}
	if (!RAHMCPServer::replay_available()) {
		verify_requested[request_key] = String();
		Dictionary diff = state->diff;
		diff["replay"] = "replay_unavailable";
		state->diff = diff;
		_notice("adapter_reverify", *state, "The add-on changed and this adapter op needs verification, but the launcher's replay sandbox is not available.");
		return String();
	}
	Dictionary args;
	args["addon"] = p_addon;
	args["op"] = p_op;
	const String job = registry->start_native_job("addons_adapter_verify", args);
	verify_requested[request_key] = job;
	if (!job.is_empty()) {
		_notice("adapter_reverify", *state, "The add-on changed; this adapter op is disabled while job " + job + " verifies it again.");
	}
	return job;
}

String RAHAdapters::_bound_op(const String &p_tool) const {
	const Vector<String> *bound = bindings.getptr(p_tool);
	return bound && bound->size() == 1 ? (*bound)[0] : String();
}

Array RAHAdapters::_binding_requires(const String &p_addon, const String &p_binding) const {
	Array result;
	if (p_binding.is_empty()) {
		return result;
	}
	if (registry) {
		if (const RAHRegistry::Tool *tool = registry->tools.getptr(p_binding)) {
			append_unique(result, tool->descriptor.get("requires", Array()));
		}
	}
	// The manifest entry too: a generated tool is registered lazily, and its requires come from there.
	const Adapter *adapter = adapters.getptr(p_addon);
	const String folder = adapter ? adapter->folder : _folder_of(p_addon);
	if (!folder.is_empty()) {
		append_unique(result, manifest_requires(p_addon, folder, p_binding.trim_prefix(p_addon + "_")));
	}
	return result;
}

Dictionary RAHAdapters::_button_descriptor(const OpState &p_state) const {
	Dictionary descriptor = adapter_tool_descriptor(p_state.addon, p_state.op);
	// The tool replaces the manifest entry of the same key: whatever that entry requires, the button route needs too.
	const Adapter *adapter = adapters.getptr(p_state.addon);
	if (adapter) {
		Array requirements = descriptor["requires"];
		append_unique(requirements, manifest_requires(p_state.addon, adapter->folder, p_state.op.key));
		descriptor["requires"] = requirements;
	}
	return descriptor;
}

Array RAHAdapters::on_enabled(const Array &p_addons) {
	scan(true);
	Array jobs;
	for (const Variant &id : p_addons) {
		Adapter *adapter = adapters.getptr(id);
		if (!adapter) {
			continue;
		}
		for (const String &key : adapter->order) {
			const OpState &state = adapter->ops[key];
			if (state.state != "unverified" || state.hung || !state.recording_errors.is_empty()) {
				continue;
			}
			const String job = _start_background_verify(id, key);
			Dictionary item;
			item["addon"] = id;
			item["op"] = key;
			item["job"] = job.is_empty() ? Variant() : Variant(job);
			if (job.is_empty()) {
				item["reason"] = "replay_unavailable";
			}
			jobs.push_back(item);
		}
	}
	return jobs;
}

// ---- D18 call-time check --------------------------------------------------------------------------------------------

namespace {
// The call-time check scans the workspace only, with M6a's call-time bounds (never the person's user data or folders).
RAHSideEffects::Options call_check_options() {
	RAHSideEffects::Options options;
	options.limits = RAHSideEffects::Limits::call_time();
	options.workspace = true;
	options.user = false;
	options.env_folders = false;
	return options;
}
} // namespace

void RAHAdapters::before_call(const String &p_tool, const Dictionary &p_args) {
	call_checks.erase(p_tool);
	// Exactly one bound op: a tool bound more than once is refused at the gate and never reaches this check.
	const String key = _bound_op(p_tool);
	const OpState *state = key.is_empty() ? nullptr : _find(key);
	if (!state || state->state != "verified") {
		return;
	}
	const String args = canonical_text(p_args);
	for (const Dictionary &recording : state->recordings) {
		if (recording.get("method", Variant()).get_type() != Variant::DICTIONARY) {
			continue;
		}
		const Dictionary method = recording["method"];
		if (canonical_text(method.get("arguments", Dictionary())) != args) {
			continue;
		}
		bool inputs_match = true;
		for (const Variant &item : Array(recording.get("fixtures", Array()))) {
			const Dictionary fixture = item;
			inputs_match = inputs_match && content_hash(fixture["path"], false) == String(fixture["blob"]);
		}
		if (!inputs_match) {
			continue;
		}
		CallCheck check;
		check.key = key;
		check.sample = recording.get("sample", "");
		const Dictionary outcome = method.get("outcome", Dictionary());
		check.expected_files = files_index(outcome.get("files", Dictionary()));
		check.expected_errors = !Array(Dictionary(outcome.get("log", Dictionary())).get("errors", Array())).is_empty();
		// The whole workspace delta of this call is measured, not only the files the recording names (M6D-D18).
		check.before = RAHSideEffects::snapshot(call_check_options());
		call_checks[p_tool] = check;
		return;
	}
}

Array RAHAdapters::call_time_differences(const Op &p_op, const Dictionary &p_expected_files, const Dictionary &p_actual_files) {
	Array differences;
	const auto ignored = [&](const String &p_path) {
		return compare_mode(p_op, p_path) == "ignore";
	};
	// compare "ignore" drops a path from both sides first. Then membership both ways: every path the recording wrote or
	// deleted must be in this call's delta with the same kind (a matching file that was already there and that the
	// call did not touch proves nothing), and every path of the delta must be one the recording names.
	// Expected files first: in the delta, of the same kind, with the recorded content under the path's compare mode.
	Array expected_paths = p_expected_files.keys();
	expected_paths.sort();
	for (const Variant &path : expected_paths) {
		if (ignored(path)) {
			continue; // An ignored file is never checked for existence or deletion.
		}
		const Dictionary expected = p_expected_files[path];
		const String expected_kind = expected.get("kind", "");
		const String actual_kind = p_actual_files.get(path, "");
		const String mode = compare_mode(p_op, path);
		Dictionary item;
		item["path"] = path;
		if (actual_kind.is_empty() || actual_kind != expected_kind) {
			item["expected"] = expected_kind;
			item["actual"] = actual_kind.is_empty() ? String("unchanged") : actual_kind;
			differences.push_back(item);
			continue;
		}
		if (expected_kind == "deleted") {
			if (FileAccess::exists(path)) {
				item["expected"] = "deleted";
				item["actual"] = "present";
				differences.push_back(item);
			}
			continue;
		}
		if (!FileAccess::exists(path)) {
			item["expected"] = "written";
			item["actual"] = "missing";
			differences.push_back(item);
			continue;
		}
		if (mode == "exists") {
			continue;
		}
		String expected_hash = expected.get("raw", "");
		String actual_hash = content_hash(path, false);
		if (mode == "normalized" && expected.has("normalized")) {
			expected_hash = expected["normalized"];
			actual_hash = content_hash(path, true);
		}
		if (!expected_hash.begins_with("size:") && expected_hash != actual_hash) {
			item["expected"] = expected_hash;
			item["actual"] = actual_hash;
			differences.push_back(item);
		}
	}
	// Then the actual delta: a file the call wrote, changed or deleted that the recording did not is an extra effect. (A
	// path in both was compared above, kind included.)
	Array actual_paths = p_actual_files.keys();
	actual_paths.sort();
	for (const Variant &path : actual_paths) {
		if (ignored(path) || p_expected_files.has(path)) {
			continue;
		}
		Dictionary item;
		item["path"] = path;
		item["expected"] = "unchanged";
		item["actual"] = p_actual_files[path];
		differences.push_back(item);
	}
	return differences;
}

void RAHAdapters::after_call(const String &p_tool, const Variant &p_result, Dictionary &r_output) {
	if (!call_checks.has(p_tool)) {
		return;
	}
	const CallCheck check = call_checks[p_tool];
	call_checks.erase(p_tool);
	OpState *state = _find(check.key);
	if (!state) {
		return;
	}
	// path -> written | deleted: what this call did to the workspace (the editor's own cache is not the call's work).
	const RAHSideEffects::Diff delta = RAHSideEffects::diff(check.before, RAHSideEffects::snapshot(call_check_options()));
	Dictionary actual_files;
	for (const Vector<RAHSideEffects::Change> *changes : { &delta.workspace.added, &delta.workspace.changed }) {
		for (const RAHSideEffects::Change &change : *changes) {
			if (!RAHSideEffects::is_editor_noise(change.path)) {
				actual_files[change.path] = "written";
			}
		}
	}
	for (const RAHSideEffects::Change &change : delta.workspace.deleted) {
		if (!RAHSideEffects::is_editor_noise(change.path)) {
			actual_files[change.path] = "deleted";
		}
	}
	Array differences = call_time_differences(state->op, check.expected_files, actual_files);
	RAHLogCapture *capture = RAHLogCapture::get_singleton();
	const bool errors = RAHRegistry::is_error(p_result) || (capture && capture->has_captured_error());
	if (errors != check.expected_errors) {
		Dictionary item;
		item["kind"] = "log";
		item["expected"] = check.expected_errors ? "errors" : "no errors";
		item["actual"] = errors ? "errors" : "no errors";
		differences.push_back(item);
	}
	// A scan stopped at a bound (before or after the call) is a lower bound of the delta: it cannot show that the call
	// matched, so it never passes as a match.
	const bool incomplete_only = delta.limited && differences.is_empty();
	if (delta.limited) {
		Dictionary item;
		item["kind"] = "incomplete";
		item["expected"] = "complete";
		item["actual"] = "limited";
		differences.push_back(item);
	}
	if (differences.is_empty()) {
		return;
	}
	Dictionary diff;
	diff["reason"] = "call_time";
	diff["sample"] = check.sample;
	diff["differences"] = differences;
	if (delta.limited) {
		diff["limited"] = true;
	}
	_set_state(*state, "mismatch", diff, false);
	Dictionary recommendation;
	recommendation["kind"] = "verified_adapter";
	// Recording again cannot make the workspace smaller; verifying replays the op where it can be measured in full.
	recommendation["action"] = incomplete_only ? "verify" : "rerecord";
	recommendation["addon"] = state->addon;
	recommendation["op"] = state->op.key;
	recommendation["tool"] = p_tool;
	recommendation["sample"] = check.sample;
	recommendation["reason"] = incomplete_only ? String("the call matched a verified recording's arguments and inputs but the workspace scan around it was incomplete, so its result could not be checked; the adapter is disabled until addons_adapter_verify verifies it again") : String("the call matched a verified recording's arguments and inputs but its result differs; the adapter is disabled until it is recorded again with addons_adapter_record");
	recommendation["differences"] = bounded(diff)["differences"];
	Array recommendations = r_output.get("recommendations", Array());
	recommendations.push_back(recommendation);
	r_output["recommendations"] = recommendations;
}

Array RAHAdapters::required_capabilities(const String &p_tool) const {
	Array result;
	const Vector<String> *bound = bindings.getptr(p_tool);
	if (!bound) {
		return result;
	}
	// Every op bound to the tool: a second binding never drops the first's requirements.
	for (const String &key : *bound) {
		const OpState *state = _find(key);
		if (!state) {
			continue;
		}
		append_unique(result, state->op.derived_requires);
		append_unique(result, state->op.declared_requires);
	}
	return result;
}

// ---- Replay requests --------------------------------------------------------------------------------------------------

Dictionary RAHAdapters::_send_request(Pending &r_pending, const Dictionary &p_request, int p_runs, const String &p_mode, const String &p_base, const String &p_folder, int p_deadline_s) {
	const String dir = _state_dir();
	if (dir.is_empty() || !RAHMCPServer::replay_available()) {
		return Read::error("replay_unavailable", "the launcher's replay sandbox is not available to this editor");
	}
	const uint64_t id = next_replay++;
	const String io = dir.path_join("adapters/replay");
	for (int run = 1; run <= p_runs; run++) {
		DirAccess::remove_absolute(io.path_join("results").path_join(itos(id) + "-run-" + itos(run) + ".json"));
	}
	DirAccess::remove_absolute(io.path_join("results").path_join(itos(id) + ".json"));
	Dictionary request = p_request.duplicate(true);
	request["format"] = REQUEST_FORMAT;
	request["id"] = int64_t(id);
	if (!write_json_atomic(io.path_join("requests").path_join(itos(id) + ".json"), request)) {
		return Read::error("io_failed", "could not write the replay request");
	}
	Dictionary line;
	line["rah_replay_request"] = int64_t(id);
	line["mode"] = p_mode;
	line["base"] = p_base;
	line["addon_folder"] = p_folder.trim_prefix("res://");
	line["deadline_s"] = CLAMP(p_deadline_s, 5, 600);
	line["runs"] = CLAMP(p_runs, 1, 64);
	// The launcher holds the replay sandbox to one process when RAH_DENY lists external_process; say so explicitly.
	line["allow_children"] = !(registry && registry->get_denied_capabilities().has("external_process"));
	if (!RAHMCPServer::send_private(line)) {
		return Read::error("replay_unavailable", "the replay request could not be sent to the launcher");
	}
	r_pending.replay = id;
	r_pending.request = request;
	pending[id] = r_pending;
	if (!r_pending.job.is_empty()) {
		job_replays[r_pending.job] = id;
	}
	return Dictionary();
}

void RAHAdapters::cancel_job(const String &p_job) {
	if (!job_replays.has(p_job)) {
		return;
	}
	Dictionary line;
	line["rah_replay_cancel"] = int64_t(job_replays[p_job]);
	RAHMCPServer::send_private(line);
}

void RAHAdapters::poll() {
	Vector<uint64_t> ids;
	for (const KeyValue<uint64_t, Pending> &item : pending) {
		ids.push_back(item.key);
	}
	for (const uint64_t id : ids) {
		if (!pending.has(id)) {
			continue;
		}
		Pending request = pending[id];
		Dictionary reply;
		if (RAHMCPServer::take_replay_reply(id, reply)) {
			pending.erase(id);
			job_replays.erase(request.job);
			_finish_pending(request, reply);
			continue;
		}
		const bool job_gone = !request.job.is_empty() && registry && !registry->is_job_running(request.job);
		if (job_gone || !RAHMCPServer::replay_available()) {
			// A forced cancel, an owner loss or a lost launcher: nobody waits for this answer any more.
			if (job_gone) {
				Dictionary line;
				line["rah_replay_cancel"] = int64_t(id);
				RAHMCPServer::send_private(line);
			}
			pending.erase(id);
			job_replays.erase(request.job);
			Dictionary lost;
			lost["status"] = job_gone ? "cancelled" : "error";
			lost["exit_code"] = -1;
			lost["lost"] = true;
			_finish_pending(request, lost);
		}
	}
}

void RAHAdapters::shutdown() {
	for (const KeyValue<uint64_t, Pending> &item : pending) {
		Dictionary line;
		line["rah_replay_cancel"] = int64_t(item.key);
		RAHMCPServer::send_private(line);
	}
	pending.clear();
	job_replays.clear();
	if (exec) {
		_end_button(Read::error("interrupted", "the editor is shutting down"));
	}
}

Dictionary RAHAdapters::_run_by_name(const Array &p_runs, const String &p_name) {
	for (const Variant &item : p_runs) {
		if (String(Dictionary(item).get("name", "")) == p_name) {
			return item;
		}
	}
	return Dictionary();
}

void RAHAdapters::_finish_pending(Pending &r_pending, const Dictionary &p_reply) {
	if (r_pending.kind == "verify") {
		// The job answers now: it no longer stands for its fingerprints, so a later return to one of them (an add-on
		// reverted to a version verified before) starts a fresh verification.
		if (!r_pending.job.is_empty()) {
			Vector<String> done;
			for (const KeyValue<String, String> &request : verify_requested) {
				if (request.value == r_pending.job) {
					done.push_back(request.key);
				}
			}
			for (const String &request : done) {
				verify_requested.erase(request);
			}
		}
		// Fingerprints are compared below against the add-on as it is now, never against a throttled scan: a change
		// made since the last scan voids the verdict instead of slipping past as verified. The ops are looked up again
		// after this (the scan rebuilds them).
		scan(true);
	}
	const String status = p_reply.get("status", "error");
	Dictionary result;
	const String io = _state_dir().path_join("adapters/replay");
	const String result_path = io.path_join("results").path_join(itos(r_pending.replay) + ".json");
	Variant value;
	const Dictionary read_failure = status == "done" ? read_json(result_path, value) : Read::error("replay_" + status, "the replay ended: " + status);
	Dictionary replay_result = value.get_type() == Variant::DICTIONARY ? Dictionary(value) : Dictionary();
	if (status == "done" && (!read_failure.is_empty() || String(replay_result.get("format", "")) != RESULT_FORMAT || integer_of(replay_result.get("id", 0), 0) != int64_t(r_pending.replay))) {
		replay_result = Dictionary();
	}
	if (status == "done" && String(replay_result.get("status", "done")) == "error") {
		// The replay editor ran but could not replay (no request, a bad plan): its own error is the answer.
		const Dictionary failure = replay_result.get("error", Dictionary());
		Dictionary details = failure.get("details", Dictionary());
		details["replay"] = "error";
		result = Read::error("replay_failed", String(failure.get("message", "the replay editor reported an error")), details);
		if (r_pending.kind == "verify") {
			for (const String &key : r_pending.ops) {
				OpState *state = _find(r_pending.addon + "/" + key);
				if (state && r_pending.op_fingerprints.has(key) && state->fingerprint == r_pending.op_fingerprints[key]) {
					Dictionary diff;
					diff["reason"] = "replay_error";
					diff["error"] = failure;
					_set_state(*state, "error", diff);
				}
			}
		}
	} else if (r_pending.kind == "record") {
		if (status != "done" || replay_result.is_empty()) {
			Dictionary details;
			details["replay"] = status;
			details["exit_code"] = p_reply.get("exit_code", -1);
			result = Read::error(status == "done" ? "replay_failed" : "replay_" + status, "the recording replay did not produce a result (" + status + ")", details);
		} else {
			result = _finish_record(r_pending, replay_result);
		}
	} else {
		result = _finish_verify(r_pending, replay_result, replay_result.is_empty() && status == "done" ? String("error") : status);
	}
	DirAccess::remove_absolute(io.path_join("requests").path_join(itos(r_pending.replay) + ".json"));
	DirAccess::remove_absolute(result_path);
	const int runs = Array(r_pending.request.get("runs", Array())).size();
	for (int run = 1; run <= runs; run++) {
		DirAccess::remove_absolute(io.path_join("results").path_join(itos(r_pending.replay) + "-run-" + itos(run) + ".json"));
	}
	if (!r_pending.job.is_empty() && registry) {
		registry->complete_native_job(r_pending.job, result);
	}
	sync();
}

// ---- Record ----------------------------------------------------------------------------------------------------------

Dictionary RAHAdapters::_record_plan(const Dictionary &p_args, Op &r_op, Array &r_samples, Dictionary &r_blobs) {
	// Containers are never coerced: a string where an array belongs is refused, not read as empty.
	if (p_args.get("addon", Variant()).get_type() != Variant::STRING || p_args.get("op", Variant()).get_type() != Variant::STRING) {
		return bad("addon and op must be strings");
	}
	if (p_args.get("steps", Variant()).get_type() != Variant::ARRAY || p_args.get("samples", Variant()).get_type() != Variant::ARRAY) {
		return bad("steps and samples must be arrays");
	}
	for (const char *name : { "dialogs", "declared_requires" }) {
		if (!optional_type(p_args, name, Variant::ARRAY)) {
			return bad(String(name) + " must be an array");
		}
	}
	for (const char *name : { "inputs", "arg_kinds", "method_args", "equivalence_ignore", "compare", "editor_state" }) {
		if (!optional_type(p_args, name, Variant::DICTIONARY)) {
			return bad(String(name) + " must be an object");
		}
	}
	for (const char *name : { "description", "binding", "route_policy", "mode", "base", "isolation" }) {
		if (!optional_type(p_args, name, Variant::STRING)) {
			return bad(String(name) + " must be a string");
		}
	}
	if (p_args.has("declared_read_only") && p_args["declared_read_only"].get_type() != Variant::BOOL) {
		return bad("declared_read_only must be a boolean");
	}
	for (const Variant &item : Array(p_args["samples"])) {
		if (item.get_type() != Variant::DICTIONARY) {
			return bad("a sample must be an object");
		}
		const Dictionary sample = item;
		if (sample.get("name", Variant()).get_type() != Variant::STRING || !optional_type(sample, "args", Variant::DICTIONARY) || !optional_type(sample, "fixtures", Variant::ARRAY)) {
			return bad("a sample is {name: string, args?: object, fixtures?: array}");
		}
		for (const Variant &fixture : Array(sample.get("fixtures", Array()))) {
			if (fixture.get_type() != Variant::DICTIONARY || Dictionary(fixture).get("path", Variant()).get_type() != Variant::STRING) {
				return bad("a fixture is {path: res://..., text? | base64?}");
			}
		}
	}
	for (const Variant &step : Array(p_args["steps"])) {
		if (step.get_type() != Variant::DICTIONARY) {
			return bad("a step must be an object");
		}
	}
	const String addon = p_args["addon"];
	r_op.key = p_args["op"];
	r_op.description = p_args.get("description", "");
	if (r_op.description.strip_edges().is_empty()) {
		r_op.description = "Runs the add-on's recorded '" + r_op.key + "' editor operation.";
	}
	r_op.binding = p_args.get("binding", "");
	r_op.route_policy = p_args.get("route_policy", "auto");
	r_op.mode = p_args.get("mode", "data");
	r_op.base = p_args.get("base", "project");
	r_op.isolation = p_args.get("isolation", "reset");
	r_op.timeout_s = int(integer_of(p_args.get("timeout_s", 60), 0));
	r_op.inputs = Dictionary(p_args.get("inputs", Dictionary())).duplicate(true);
	r_op.arg_kinds = Dictionary(p_args.get("arg_kinds", Dictionary())).duplicate(true);
	r_op.method_args = Dictionary(p_args.get("method_args", Dictionary())).duplicate(true);
	r_op.declared_requires = Array(p_args.get("declared_requires", Array())).duplicate();
	r_op.equivalence_ignore = Dictionary(p_args.get("equivalence_ignore", Dictionary())).duplicate();
	r_op.compare = Dictionary(p_args.get("compare", Dictionary())).duplicate();
	const Array samples = p_args.get("samples", Array());
	for (const Variant &item : samples) {
		r_op.samples.push_back(Dictionary(item).get("name", ""));
	}
	Dictionary failure = validate_op(r_op, addon);
	if (!failure.is_empty()) {
		return failure;
	}
	const Array steps = p_args.get("steps", Array());
	if (steps.is_empty() || steps.size() > MAX_STEPS) {
		return bad("a recording needs 1 to 64 steps");
	}
	for (const Variant &step : steps) {
		failure = validate_step(step);
		if (!failure.is_empty()) {
			return failure;
		}
	}
	const Array dialogs = p_args.get("dialogs", Array());
	for (const Variant &handler : dialogs) {
		failure = validate_handler(handler);
		if (!failure.is_empty()) {
			return failure;
		}
	}
	const Dictionary editor_state = p_args.get("editor_state", Dictionary());
	for (const Variant &key : editor_state.keys()) {
		if (!listed(String(key), EDITOR_STATE_KEYS)) {
			return bad("unknown editor state key '" + String(key) + "'");
		}
	}
	for (const Variant &item : samples) {
		const Dictionary sample = item;
		const Dictionary args = sample.get("args", Dictionary());
		failure = validate_arguments(r_op, args);
		if (!failure.is_empty()) {
			return failure;
		}
		for (const Variant &value : { Variant(steps), Variant(dialogs), Variant(editor_state), Variant(r_op.method_args) }) {
			RAHActionBridge::substitute_args(value, args, failure);
			if (!failure.is_empty()) {
				return failure;
			}
		}
		Array fixtures;
		for (const Variant &entry : Array(sample.get("fixtures", Array()))) {
			const Dictionary fixture = entry;
			String checked;
			const String path = fixture.get("path", "");
			if (!path.begins_with("res://") || !Read::path(path, checked).is_empty() || path.begins_with("res://.godot") || RAHSideEffects::contains_local_path(path)) {
				return bad("a fixture path must be a res:// path inside the project");
			}
			Vector<uint8_t> bytes;
			failure = fixture_bytes(fixture, path, bytes);
			if (!failure.is_empty()) {
				return failure;
			}
			const String blob = bytes_sha256(bytes);
			r_blobs[blob] = b64_encode(bytes);
			Dictionary stored;
			stored["path"] = path;
			stored["blob"] = blob;
			fixtures.push_back(stored);
		}
		Dictionary planned;
		planned["name"] = sample["name"];
		planned["args"] = canonical(args);
		planned["fixtures"] = fixtures;
		r_samples.push_back(planned);
	}
	return Dictionary();
}

Dictionary RAHAdapters::record(const Dictionary &p_args, const String &p_job) {
	scan(true);
	const String addon = p_args["addon"];
	const String folder = _folder_of(addon);
	if (folder.is_empty()) {
		return Read::error("not_found", "unknown enabled project add-on '" + addon + "'");
	}
	Op op;
	Array samples;
	Dictionary blobs;
	Dictionary failure = _record_plan(p_args, op, samples, blobs);
	if (!failure.is_empty()) {
		return failure;
	}
	// A capability RAH_DENY forbids is refused before anything replays: the declared ones, the ones an op of the same
	// key already measured, the bound generated tool's (its method runs in every sample) and the GPU for a GPU op.
	{
		Array known = op.declared_requires.duplicate();
		if (const OpState *existing = _find(addon + "/" + op.key)) {
			known.append_array(existing->op.derived_requires);
			known.append_array(existing->op.declared_requires);
		}
		known.append_array(_binding_requires(addon, op.binding));
		if (op.mode == "gpu") {
			known.push_back("gpu");
		}
		const Array denied = denied_of(registry ? registry->get_denied_capabilities() : PackedStringArray(), { known });
		if (!denied.is_empty()) {
			return denied_error(denied);
		}
	}
	if (p_job.is_empty()) {
		return Read::error("unsupported", "addons_adapter_record runs as a job");
	}
	const Array steps = canonical(p_args.get("steps", Array()));
	const Array dialogs = canonical(p_args.get("dialogs", Array()));
	const Dictionary editor_state = canonical(p_args.get("editor_state", Dictionary()));
	Array runs;
	for (const Variant &item : samples) {
		const Dictionary sample = item;
		const String name = sample["name"];
		Dictionary calibration;
		calibration["name"] = "calibration:" + name;
		calibration["kind"] = "calibration";
		calibration["op"] = op.key;
		calibration["sample"] = name;
		calibration["args"] = sample["args"];
		calibration["fixtures"] = sample["fixtures"];
		calibration["editor_state"] = editor_state;
		runs.push_back(calibration);
		Dictionary button = calibration.duplicate();
		button["name"] = "button:" + name;
		button["kind"] = "button";
		button["steps"] = steps;
		button["dialogs"] = dialogs;
		button["undo_check"] = true;
		button["idempotence"] = true;
		button["timeout_s"] = op.timeout_s;
		runs.push_back(button);
		if (!op.binding.is_empty()) {
			Dictionary method = calibration.duplicate();
			method["name"] = "method:" + name;
			method["kind"] = "method";
			method["binding"] = op.binding;
			Dictionary substitution_error;
			method["arguments"] = method_arguments(op, sample["args"], substitution_error);
			if (!substitution_error.is_empty()) {
				return substitution_error;
			}
			runs.push_back(method);
		}
	}
	Dictionary request;
	request["kind"] = "record";
	request["addon"] = addon;
	request["folder"] = folder;
	request["isolation"] = op.isolation;
	request["mode"] = op.mode;
	request["runs"] = runs;
	request["blobs"] = blobs;
	Pending pending_request;
	pending_request.job = p_job;
	pending_request.kind = "record";
	pending_request.addon = addon;
	pending_request.ops.push_back(op.key);
	Dictionary context;
	context["op"] = op.to_dictionary();
	context["samples"] = samples;
	context["blobs"] = blobs;
	context["steps"] = steps;
	context["dialogs"] = dialogs;
	context["editor_state"] = editor_state;
	context["declared_read_only"] = bool(p_args.get("declared_read_only", false));
	// The pins of what this recording replays; save marks the op verified only while they all still hold.
	context["pins"] = _record_pins(addon, folder, op.binding);
	pending_request.context = context;
	const bool restart = op.isolation == "restart";
	failure = _send_request(pending_request, request, restart ? runs.size() : 1, op.mode, op.base, folder, restart ? 30 + op.timeout_s : MIN(600, 30 + op.timeout_s * runs.size()));
	if (!failure.is_empty()) {
		return failure;
	}
	Dictionary marker;
	marker["__rah_pending_job"] = true;
	return marker;
}

Dictionary RAHAdapters::_finish_record(Pending &r_pending, const Dictionary &p_result) {
	const Dictionary context = r_pending.context;
	Op op;
	Dictionary failure = Op::from_dictionary(context["op"], r_pending.addon, op);
	if (!failure.is_empty()) {
		return failure;
	}
	// A reset that could not put the workspace back (or a baseline too large to hold) makes every later run unreliable.
	if (bool(p_result.get("baseline_limited", false)) || bool(p_result.get("restore_failed", false))) {
		Dictionary details;
		details["baseline_limited"] = bool(p_result.get("baseline_limited", false));
		details["restore_failed"] = bool(p_result.get("restore_failed", false));
		const String code = bool(p_result.get("restore_failed", false)) ? "restore_failed" : "baseline_limited";
		return Read::error(code, "the replay sandbox could not reset the workspace between runs; nothing was recorded", details);
	}
	const Array runs = p_result.get("runs", Array());
	Array recordings;
	Array comparisons;
	Array reports;
	Vector<RAHSideEffects::Diff> diffs;
	Array settings;
	Array undo_actions;
	bool idempotent = true;
	bool destructive = false;
	bool ok = true;
	for (const Variant &item : Array(context["samples"])) {
		const Dictionary sample = item;
		const String name = sample["name"];
		const Dictionary calibration = _run_by_name(runs, "calibration:" + name);
		const Dictionary button = _run_by_name(runs, "button:" + name);
		const Dictionary method = _run_by_name(runs, "method:" + name);
		Dictionary report;
		report["sample"] = name;
		if (!bool(button.get("ok", false)) || (!calibration.is_empty() && !bool(calibration.get("ok", false)))) {
			ok = false;
			report["ok"] = false;
			report["error"] = button.get("error", calibration.get("error", Read::error("missing_run", "the replay did not report this sample")));
			reports.push_back(report);
			continue;
		}
		const Dictionary noise = calibration.get("side_effects", Dictionary());
		const Dictionary button_effects = subtract_noise_dictionary(button.get("side_effects", Dictionary()), noise);
		const Dictionary outcome = button.get("outcome", Dictionary());
		Dictionary recording;
		recording["format"] = RECORDING_FORMAT;
		recording["rah_api"] = API;
		recording["addon"] = r_pending.addon;
		recording["op"] = op.key;
		recording["sample"] = name;
		recording["args"] = sample["args"];
		recording["fixtures"] = sample["fixtures"];
		recording["editor_state"] = context["editor_state"];
		recording["steps"] = context["steps"];
		recording["dialogs"] = context["dialogs"];
		recording["ui"] = button.get("ui", Dictionary());
		recording["outcome"] = outcome;
		recording["side_effects"] = button_effects;
		recording["noise"] = noise;
		Dictionary expected;
		expected["outcome"] = outcome;
		expected["side_effects"] = button_effects;
		if (!op.binding.is_empty()) {
			Dictionary substitution_error;
			const Dictionary expected_arguments = method_arguments(op, sample["args"], substitution_error);
			Dictionary method_record;
			method_record["binding"] = op.binding;
			// Always the op's own arguments: never what the replay result says it ran.
			method_record["arguments"] = expected_arguments;
			method_record["outcome"] = method.get("outcome", Dictionary());
			method_record["side_effects"] = subtract_noise_dictionary(method.get("side_effects", Dictionary()), noise);
			Dictionary actual;
			actual["outcome"] = method_record["outcome"];
			actual["side_effects"] = method_record["side_effects"];
			Dictionary comparison = compare_outcomes(op, expected, actual, noise, false);
			const bool ran_expected = !method.is_empty() && String(method.get("binding", op.binding)) == op.binding && substitution_error.is_empty() &&
					canonical_text(method.get("arguments", Dictionary())) == canonical_text(expected_arguments);
			if (!bool(method.get("ok", false)) || !ran_expected) {
				comparison["equivalent"] = false;
				Array differences = comparison["differences"];
				Dictionary item_failure;
				item_failure["kind"] = "method_call";
				item_failure["expected"] = "ok";
				item_failure["actual"] = !ran_expected ? Variant("the replay did not run the op's binding with its arguments") : method.get("error", "failed");
				differences.push_back(item_failure);
				comparison["differences"] = differences;
			}
			comparison["sample"] = name;
			comparisons.push_back(comparison);
			recording["method"] = method_record;
		}
		const RAHSideEffects::Diff diff = diff_from_dictionary(button_effects);
		destructive = destructive || diff.has_destructive_changes();
		diffs.push_back(diff);
		settings.append_array(outcome.get("settings", Array()));
		const Dictionary history = outcome.get("history", Dictionary());
		for (const Variant &label : history.keys()) {
			undo_actions.append_array(Dictionary(history[label]).get("added", Array()));
		}
		idempotent = idempotent && bool(outcome.get("idempotent", false));
		report["ok"] = true;
		report["undo_check"] = outcome.get("undo_check", "n/a");
		report["dialogs_seen"] = outcome.get("dialogs_seen", Array());
		reports.push_back(report);
		recordings.push_back(canonical(recording));
	}
	if (!ok) {
		Dictionary details;
		details["samples"] = reports;
		return Read::error("record_failed", "a sample could not be recorded", details);
	}
	op.route = decide_route(op, comparisons);
	const Dictionary capabilities = RAHSideEffects::derive_capabilities(op.declared_requires, op.mode, diffs, settings, undo_actions, idempotent, destructive, context.get("declared_read_only", false));
	op.derived_requires = capabilities["requires"];
	op.annotations = capabilities["annotations"];
	op.ui_fingerprint = recordings.is_empty() ? String() : canonical_text(Dictionary(recordings[0]).get("ui", Dictionary())).sha256_text();
	failure = validate_op(op, r_pending.addon);
	if (!failure.is_empty()) {
		return failure;
	}
	const String staging = "stg-" + random_hex(8);
	Dictionary staged;
	staged["format"] = STAGING_FORMAT;
	staged["addon"] = r_pending.addon;
	staged["op"] = op.to_dictionary();
	staged["recordings"] = recordings;
	staged["blobs"] = context["blobs"];
	staged["comparisons"] = comparisons;
	const Dictionary pins = context.get("pins", Dictionary());
	staged["plugin_version"] = pins.get("plugin_version", "");
	staged["addon_hash"] = pins.get("addon_hash", "");
	staged["binding_pin"] = pins.get("binding_pin", "");
	staged["binding_descriptor"] = pins.get("binding_descriptor", "");
	staged["created"] = Time::get_singleton()->get_unix_time_from_system();
	if (staging.length() <= 4 || !write_json_atomic(_state_dir().path_join("adapters/staging").path_join(staging + ".json"), staged)) {
		return Read::error("io_failed", "could not stage the recording");
	}
	Dictionary result;
	if (!has_local_path(recordings) && RAHExportTools::get_singleton()) {
		RAHExportTools::get_singleton()->remember_recording(staging, recordings);
	}
	result["staging"] = staging;
	result["addon"] = r_pending.addon;
	result["op"] = op.key;
	result["route"] = op.route;
	result["equivalent"] = op.route == "method";
	result["comparisons"] = comparisons;
	result["requires"] = op.derived_requires;
	result["annotations"] = op.annotations;
	result["samples"] = reports;
	return result;
}

// ---- Save ------------------------------------------------------------------------------------------------------------

Dictionary RAHAdapters::save(const Dictionary &p_args) {
	scan(true);
	const String addon = p_args["addon"];
	const String staging = p_args["staging"];
	const String target = p_args.get("target", "project");
	const bool replace = p_args.get("replace", false);
	const String folder = _folder_of(addon);
	if (folder.is_empty()) {
		return Read::error("not_found", "unknown enabled project add-on '" + addon + "'");
	}
	if (!staging.begins_with("stg-") || !staging.substr(4).is_valid_hex_number(false)) {
		return bad("staging must be the stg-<hex> id addons_adapter_record returned");
	}
	if (target != "project" && target != "shipped") {
		return bad("target must be project or shipped");
	}
	Variant value;
	Dictionary failure = read_json(_state_dir().path_join("adapters/staging").path_join(staging + ".json"), value);
	if (!failure.is_empty()) {
		return Read::error("not_found", "no staged recording " + staging);
	}
	const Dictionary staged = value;
	if (String(staged.get("format", "")) != STAGING_FORMAT || String(staged.get("addon", "")) != addon) {
		return bad("the staged recording belongs to another add-on");
	}
	if (has_local_path(staged)) {
		return Read::error("local_path", "the staged recording contains a local system path; it is never saved");
	}
	Op op;
	failure = Op::from_dictionary(staged["op"], addon, op);
	if (!failure.is_empty()) {
		return failure;
	}
	const Array recordings = staged.get("recordings", Array());
	if (recordings.size() != op.samples.size()) {
		return bad("the staged recording has the wrong number of samples");
	}
	for (int i = 0; i < recordings.size(); i++) {
		if (recordings[i].get_type() != Variant::DICTIONARY) {
			return bad("a staged recording must be an object");
		}
		failure = validate_recording(recordings[i], addon, op.key, op.samples[i]);
		if (failure.is_empty()) {
			failure = validate_method_evidence(op, recordings[i]);
		}
		if (!failure.is_empty()) {
			return failure;
		}
	}
	if (staged.get("blobs", Dictionary()).get_type() != Variant::DICTIONARY) {
		return bad("the staged blobs must be an object");
	}
	// Decoded fixture bytes are checked before anything is written: a host path inside a blob is never saved.
	Dictionary decoded;
	{
		const Dictionary staged_blobs = staged.get("blobs", Dictionary());
		for (const Variant &blob : staged_blobs.keys()) {
			Vector<uint8_t> bytes;
			if (!is_sha256(blob) || staged_blobs[blob].get_type() != Variant::STRING || !b64_decode(staged_blobs[blob], bytes) || bytes_sha256(bytes) != String(blob)) {
				return bad("a staged blob is damaged");
			}
			if (RAHSideEffects::bytes_contain_local_path(bytes)) {
				return Read::error("local_path", "a staged fixture blob contains a local system path; it is never saved");
			}
			decoded[blob] = bytes;
		}
	}
	const String root = target == "shipped" ? folder.path_join("rah_adapter") : "res://rah/adapters/" + addon;
	Config config;
	config.id = addon;
	if (FileAccess::exists(root.path_join("adapter.cfg"))) {
		failure = parse_config(FileAccess::get_file_as_string(root.path_join("adapter.cfg")), config);
		if (!failure.is_empty()) {
			return Read::error("conflict", "the existing adapter.cfg is invalid: " + String(failure.get("message", "")));
		}
	}
	const int existing = config.index_of(op.key);
	if (existing >= 0 && !replace) {
		Dictionary details;
		details["op"] = op.key;
		return Read::error("exists", "the adapter already has op '" + op.key + "'; pass replace: true", details);
	}
	String addon_stamp;
	const Adapter *previous = adapters.getptr(addon);
	config.plugin_version = _plugin_version(folder);
	config.addon_hash = _addon_hash(folder, addon_stamp, previous ? previous->stamp : String(), previous ? previous->addon_hash : String());
	config.redot = redot_stamp();
	config.rah = rah_stamp();
	if (existing >= 0) {
		config.ops.write[existing] = op;
	} else {
		config.ops.push_back(op);
	}
	// One op per method binding, in this adapter.cfg and among the ops loaded from the other source.
	if (op.route == "method") {
		Array others;
		for (const Op &other : config.ops) {
			if (other.key != op.key && other.route == "method" && other.binding == op.binding) {
				others.push_back(addon + "/" + other.key);
			}
		}
		if (const Vector<String> *bound = bindings.getptr(op.binding)) {
			for (const String &item : *bound) {
				if (item != addon + "/" + op.key && !others.has(item)) {
					others.push_back(item);
				}
			}
		}
		if (!others.is_empty()) {
			Dictionary details;
			details["op"] = op.key;
			details["binding"] = op.binding;
			details["ops"] = others;
			return Read::error("conflict", "op '" + op.key + "' routes to " + op.binding + ", which another adapter op is already bound to; one op per method binding", details);
		}
	}
	const String text = write_config(config);
	Config check;
	failure = parse_config(text, check);
	if (!failure.is_empty()) {
		return failure;
	}
	Array written;
	if (!FileAccess::exists(root.path_join(".gdignore"))) {
		if (!write_text(root.path_join(".gdignore"), "")) {
			return Read::error("save_failed", "could not write .gdignore");
		}
		written.push_back(root.path_join(".gdignore"));
	}
	for (const Variant &blob : decoded.keys()) {
		const Vector<uint8_t> bytes = decoded[blob];
		const String path = root.path_join("blobs").path_join(blob);
		if (!FileAccess::exists(path)) {
			if (!write_bytes(path, bytes)) {
				return Read::error("save_failed", "could not write a blob");
			}
			written.push_back(path);
		}
	}
	const String op_folder = root.path_join(op.key);
	if (DirAccess::dir_exists_absolute(op_folder)) {
		Ref<DirAccess> dir = DirAccess::open(op_folder);
		if (dir.is_valid()) {
			// Samples of a replaced op that the new recording no longer has.
			dir->list_dir_begin();
			for (String name = dir->get_next(); !name.is_empty(); name = dir->get_next()) {
				if (!dir->current_is_dir() && name.ends_with(".json") && !op.samples.has(name.get_basename())) {
					DirAccess::remove_absolute(op_folder.path_join(name));
				}
			}
			dir->list_dir_end();
		}
	}
	for (int i = 0; i < recordings.size(); i++) {
		const String path = op_folder.path_join(String(op.samples[i]) + ".json");
		if (!write_text(path, write_recording(recordings[i]))) {
			return Read::error("save_failed", "could not write a recording");
		}
		written.push_back(path);
	}
	if (!write_text(root.path_join("adapter.cfg"), text)) {
		return Read::error("save_failed", "could not write adapter.cfg");
	}
	written.push_back(root.path_join("adapter.cfg"));
	scan(true);
	// The recording just replayed the current add-on; it starts verified when nothing changed since.
	OpState *state = _find(addon + "/" + op.key);
	bool shadowed = false;
	if (const Adapter *adapter = adapters.getptr(addon)) {
		shadowed = adapter->shadowed.has(op.key) && target == "project";
	}
	// Verified on save only while everything the recording replayed still holds: the plugin version, the add-on's bytes
	// and the bound tool's pin and descriptor. Otherwise it stays unverified until addons_adapter_verify runs.
	if (state && state->source == target && state->recording_errors.is_empty()) {
		const Dictionary now = _record_pins(addon, folder, op.binding);
		bool same = true;
		for (const char *pin : { "plugin_version", "addon_hash", "binding_pin", "binding_descriptor" }) {
			same = same && staged.get(pin, Variant()).get_type() == Variant::STRING && String(staged[pin]) == String(now[pin]);
		}
		same = same && config.addon_hash == String(now["addon_hash"]) && config.plugin_version == String(now["plugin_version"]);
		if (same) {
			_set_state(*state, "verified", Dictionary(), false);
		} else {
			Dictionary diff;
			diff["reason"] = "pins_changed_since_recording";
			_set_state(*state, "unverified", diff, false);
		}
	}
	sync();
	Dictionary result;
	result["written"] = true;
	result["target"] = target;
	result["root"] = root;
	result["op"] = op.key;
	result["route"] = op.route;
	result["files"] = written;
	result["shadowed"] = shadowed;
	result["state"] = state ? state->state : String("unverified");
	result["tool"] = op.route == "button" ? addon + "_" + op.key : op.binding;
	return result;
}

// ---- Verify ----------------------------------------------------------------------------------------------------------

Dictionary RAHAdapters::_verify_plan(const OpState &p_state, Array &r_runs, Dictionary &r_blobs) {
	for (int i = 0; i < p_state.recordings.size(); i++) {
		const Dictionary recording = p_state.recordings[i];
		if (recording.is_empty()) {
			return Read::error("not_found", "op '" + p_state.op.key + "' has a missing recording");
		}
		const String sample = recording["sample"];
		const String prefix = p_state.op.key + "|";
		for (const Variant &item : Array(recording.get("fixtures", Array()))) {
			const String blob = Dictionary(item)["blob"];
			if (!r_blobs.has(blob)) {
				r_blobs[blob] = b64_encode(FileAccess::get_file_as_bytes(p_state.root.path_join("blobs").path_join(blob)));
			}
		}
		Dictionary calibration;
		calibration["name"] = prefix + "calibration:" + sample;
		calibration["kind"] = "calibration";
		calibration["op"] = p_state.op.key;
		calibration["sample"] = sample;
		calibration["args"] = recording.get("args", Dictionary());
		calibration["fixtures"] = recording.get("fixtures", Array());
		calibration["editor_state"] = recording.get("editor_state", Dictionary());
		r_runs.push_back(calibration);
		Dictionary button = calibration.duplicate();
		button["name"] = prefix + "button:" + sample;
		button["kind"] = "button";
		button["steps"] = recording.get("steps", Array());
		button["dialogs"] = recording.get("dialogs", Array());
		button["ui"] = recording.get("ui", Dictionary());
		button["undo_check"] = Dictionary(recording.get("outcome", Dictionary())).has("undo_check");
		button["idempotence"] = false;
		button["timeout_s"] = p_state.op.timeout_s;
		r_runs.push_back(button);
		if (p_state.op.route == "method") {
			// Never skipped: a method-route op without method evidence cannot be verified.
			Dictionary failure = validate_method_evidence(p_state.op, recording);
			if (!failure.is_empty()) {
				return failure;
			}
			Dictionary substitution_error;
			Dictionary method = calibration.duplicate();
			method["name"] = prefix + "method:" + sample;
			method["kind"] = "method";
			// The op's binding with arguments from its method_args and the sample's args; the recording never overrides them.
			method["binding"] = p_state.op.binding;
			method["arguments"] = method_arguments(p_state.op, recording.get("args", Dictionary()), substitution_error);
			if (!substitution_error.is_empty()) {
				return substitution_error;
			}
			r_runs.push_back(method);
		}
	}
	return Dictionary();
}

Dictionary RAHAdapters::verify(const Dictionary &p_args, const String &p_job) {
	scan(true);
	const String addon = p_args["addon"];
	Adapter *adapter = adapters.getptr(addon);
	if (!adapter) {
		return Read::error("not_found", "add-on '" + addon + "' has no adapter");
	}
	Vector<String> keys;
	if (p_args.has("op")) {
		if (!adapter->ops.has(p_args["op"])) {
			return Read::error("not_found", "the adapter has no op '" + String(p_args["op"]) + "'");
		}
		keys.push_back(p_args["op"]);
	} else {
		keys = adapter->order;
	}
	if (keys.is_empty()) {
		return Read::error("not_found", "the adapter has no ops");
	}
	if (p_job.is_empty()) {
		return Read::error("unsupported", "addons_adapter_verify runs as a job");
	}
	Array runs;
	Dictionary blobs;
	String mode = "data";
	String base = "minimal";
	String isolation = "reset";
	int timeout = 0;
	const PackedStringArray denied_capabilities = registry ? registry->get_denied_capabilities() : PackedStringArray();
	for (const String &key : keys) {
		OpState &state = adapter->ops[key];
		Array gpu;
		if (state.op.mode == "gpu") {
			gpu.push_back("gpu");
		}
		// The bound generated tool's requires too when the replay runs its method (route method); a button-route op is
		// checked against the requires its own tool carries, the replaced manifest entry's included.
		const Array tool_requires = state.op.route == "method" ? _binding_requires(addon, state.op.binding) : Array(_button_descriptor(state).get("requires", Array()));
		const Array denied = denied_of(denied_capabilities, { state.op.declared_requires, state.op.derived_requires, gpu, tool_requires });
		if (!denied.is_empty()) {
			Dictionary failure = denied_error(denied);
			Dictionary details = failure["details"];
			details["op"] = key;
			failure["details"] = details;
			return failure;
		}
		const Vector<String> *bound = state.op.route == "method" ? bindings.getptr(state.op.binding) : nullptr;
		if (bound && bound->size() > 1) {
			// One op per method binding: a verdict could never make a tool bound more than once callable.
			Dictionary details;
			details["op"] = key;
			details["binding"] = state.op.binding;
			Array ops;
			for (const String &item : *bound) {
				ops.push_back(item);
			}
			details["ops"] = ops;
			return Read::error("conflict", "op '" + key + "' shares its binding " + state.op.binding + " with another adapter op; record all but one of them again with another binding", details);
		}
		if (!state.recording_errors.is_empty()) {
			Dictionary details;
			details["op"] = key;
			details["recordings"] = state.recording_errors;
			return Read::error("bad_argument", "op '" + key + "' has invalid recordings", details);
		}
		const Dictionary failure = _verify_plan(state, runs, blobs);
		if (!failure.is_empty()) {
			return failure;
		}
		mode = state.op.mode == "gpu" ? String("gpu") : mode;
		base = state.op.base == "project" ? String("project") : base;
		isolation = state.op.isolation == "restart" ? String("restart") : isolation;
		timeout = MAX(timeout, state.op.timeout_s);
	}
	Dictionary request;
	request["kind"] = "verify";
	request["addon"] = addon;
	request["folder"] = adapter->folder;
	request["isolation"] = isolation;
	request["mode"] = mode;
	request["runs"] = runs;
	request["blobs"] = blobs;
	Pending pending_request;
	pending_request.job = p_job;
	pending_request.kind = "verify";
	pending_request.addon = addon;
	pending_request.ops = keys;
	for (const String &key : keys) {
		// The verdict belongs to exactly this fingerprint; a change while the job runs voids it.
		pending_request.op_fingerprints[key] = adapter->ops[key].fingerprint;
	}
	const bool restart = isolation == "restart";
	const Dictionary failure = _send_request(pending_request, request, restart ? runs.size() : 1, mode, base, adapter->folder, restart ? 30 + timeout : MIN(600, 30 + timeout * runs.size()));
	if (!failure.is_empty()) {
		return failure;
	}
	for (const String &key : keys) {
		_set_state(adapter->ops[key], "verifying", adapter->ops[key].diff, false);
	}
	Dictionary marker;
	marker["__rah_pending_job"] = true;
	return marker;
}

Dictionary RAHAdapters::_finish_verify(Pending &r_pending, const Dictionary &p_result, const String &p_status) {
	const Array runs = p_result.get("runs", Array());
	const bool baseline_limited = bool(p_result.get("baseline_limited", false));
	const bool restore_failed = bool(p_result.get("restore_failed", false));
	Array reports;
	for (const String &key : r_pending.ops) {
		OpState *state = _find(r_pending.addon + "/" + key);
		if (!state) {
			continue;
		}
		const String started = r_pending.op_fingerprints.has(key) ? r_pending.op_fingerprints[key] : String();
		if (started.is_empty() || state->fingerprint != started) {
			// The add-on, the adapter or a pin changed while the job ran: this verdict is about something else. The op
			// keeps the state the rescan gave it (unverified) and is verified again against what is there now.
			Dictionary report;
			report["op"] = key;
			report["state"] = state->state;
			report["stale"] = true;
			reports.push_back(report);
			if (state->state == "verifying") {
				Dictionary diff;
				diff["reason"] = "fingerprint_changed";
				_set_state(*state, "unverified", diff, false);
			}
			if (_addon_enabled(r_pending.addon)) {
				(void)_start_background_verify(r_pending.addon, key);
			}
			continue;
		}
		String verdict = "verified";
		Dictionary diff;
		if (p_status != "done") {
			verdict = p_status == "timeout" ? "hung" : (p_status == "cancelled" ? "interrupted" : "error");
			diff["reason"] = "replay_" + p_status;
		} else if (baseline_limited || restore_failed) {
			// Runs after an incomplete or failed reset did not start from the recorded state; nothing they show counts.
			verdict = "error";
			diff["reason"] = restore_failed ? "restore_failed" : "baseline_limited";
		}
		for (int i = 0; verdict == "verified" && i < state->recordings.size(); i++) {
			const Dictionary recording = state->recordings[i];
			const String sample = recording.get("sample", "");
			const String prefix = key + "|";
			const Dictionary calibration = _run_by_name(runs, prefix + "calibration:" + sample);
			const Dictionary button = _run_by_name(runs, prefix + "button:" + sample);
			diff["sample"] = sample;
			if (!bool(button.get("ok", false))) {
				const Dictionary failure = button.get("error", Read::error("missing_run", "the replay did not report this sample"));
				const String code = Dictionary(failure.get("details", Dictionary())).get("code", "error");
				verdict = code == "ui_changed" ? "ui_changed" : (code == "unknown_dialog" || code == "native_dialog" ? "unknown_dialog" : (code == "timeout" ? "hung" : "error"));
				diff["reason"] = code;
				diff["error"] = failure;
				break;
			}
			const Dictionary noise = calibration.get("side_effects", Dictionary());
			// 1. The replayed button against the recorded button.
			Dictionary expected;
			expected["outcome"] = recording.get("outcome", Dictionary());
			expected["side_effects"] = recording.get("side_effects", Dictionary());
			Dictionary button_actual;
			button_actual["outcome"] = button.get("outcome", Dictionary());
			button_actual["side_effects"] = subtract_noise_dictionary(button.get("side_effects", Dictionary()), noise);
			Dictionary comparison = compare_outcomes(state->op, expected, button_actual, noise, true);
			if (!bool(comparison["equivalent"])) {
				verdict = "mismatch";
				diff["reason"] = "button";
				diff["differences"] = comparison["differences"];
				break;
			}
			if (state->op.route != "method") {
				continue;
			}
			// 2. The replayed method against the recorded method. The evidence is required, never skipped.
			Dictionary failure = validate_method_evidence(state->op, recording);
			if (!failure.is_empty()) {
				verdict = "error";
				diff["reason"] = "method_evidence";
				diff["error"] = failure;
				break;
			}
			const Dictionary method = _run_by_name(runs, prefix + "method:" + sample);
			Dictionary substitution_error;
			const Dictionary arguments = method_arguments(state->op, recording.get("args", Dictionary()), substitution_error);
			if (method.is_empty() || !bool(method.get("ok", false)) || !substitution_error.is_empty() ||
					String(method.get("binding", state->op.binding)) != state->op.binding || canonical_text(method.get("arguments", Dictionary())) != canonical_text(arguments)) {
				verdict = "mismatch";
				diff["reason"] = "method";
				Dictionary item;
				item["kind"] = "method_call";
				item["expected"] = "ok";
				item["actual"] = method.is_empty() ? Variant("missing") : method.get("error", "the replay ran another binding or other arguments");
				diff["differences"] = Array{ item };
				break;
			}
			const Dictionary method_record = recording["method"];
			Dictionary method_expected;
			method_expected["outcome"] = method_record.get("outcome", Dictionary());
			method_expected["side_effects"] = method_record.get("side_effects", Dictionary());
			Dictionary method_actual;
			method_actual["outcome"] = method.get("outcome", Dictionary());
			method_actual["side_effects"] = subtract_noise_dictionary(method.get("side_effects", Dictionary()), noise);
			comparison = compare_outcomes(state->op, method_expected, method_actual, noise, true);
			if (!bool(comparison["equivalent"])) {
				verdict = "mismatch";
				diff["reason"] = "method";
				diff["differences"] = comparison["differences"];
				break;
			}
			// 3. Button and method are still equivalent today (equivalence_ignore applies, as when the route was chosen).
			comparison = compare_outcomes(state->op, button_actual, method_actual, noise, false);
			if (!bool(comparison["equivalent"])) {
				verdict = "mismatch";
				diff["reason"] = "equivalence";
				diff["differences"] = comparison["differences"];
				break;
			}
		}
		if (verdict == "verified") {
			diff = Dictionary();
		}
		_set_state(*state, verdict, diff);
		Dictionary report;
		report["op"] = key;
		report["state"] = verdict;
		if (!diff.is_empty()) {
			report["diff"] = state->diff;
		}
		reports.push_back(report);
	}
	Dictionary result;
	result["addon"] = r_pending.addon;
	result["ops"] = reports;
	result["replay"] = p_status;
	if (baseline_limited) {
		result["baseline_limited"] = true;
	}
	if (restore_failed) {
		result["restore_failed"] = true;
	}
	return result;
}

// ---- Draft -----------------------------------------------------------------------------------------------------------

Dictionary RAHAdapters::draft(const Dictionary &p_args) {
	scan(true);
	const String addon = p_args["addon"];
	const String folder = _folder_of(addon);
	if (folder.is_empty()) {
		return Read::error("not_found", "unknown enabled project add-on '" + addon + "'");
	}
	int limit = 100;
	int offset = 0;
	if (!Read::integer(p_args, "limit", 100, 1, 500, limit) || !Read::integer(p_args, "offset", 0, 0, INT32_MAX, offset)) {
		return bad("invalid inventory limit or offset");
	}
	const RAHActionBridge::Discovery discovery = RAHActionBridge::discover(addon, folder);
	Dictionary result = discovery.to_dictionary(limit, offset);
	result["addon"] = addon;
	result["folder"] = folder;
	Array bindable;
	if (registry) {
		for (const String &name : registry->order) {
			const RAHRegistry::Tool &tool = registry->tools[name];
			if (tool.addon_id == addon && tool.generated) {
				bindable.push_back(name);
			}
		}
	}
	result["bindable_tools"] = bindable;
	result["step_keys"] = step_keys();
	Config example;
	example.id = addon;
	example.plugin_version = _plugin_version(folder);
	Op op;
	op.key = "example";
	op.description = "What pressing the control does.";
	op.binding = addon + "_example";
	Dictionary note = typed("string");
	op.inputs["note"] = note;
	op.arg_kinds["note"] = "plain";
	op.method_args["note"] = "@arg:note";
	op.samples.push_back("default");
	example.ops.push_back(op);
	result["format"] = write_config(example);
	Dictionary step;
	step["action"] = "set";
	Dictionary target;
	target["root"] = "dock:<title>";
	target["path"] = "NoteInput";
	target["class"] = "LineEdit";
	step["target"] = target;
	step["value"] = "@arg:note";
	Dictionary press = step.duplicate(true);
	press.erase("value");
	press["action"] = "press";
	Dictionary press_target = target.duplicate();
	press_target["path"] = "StampButton";
	press_target["class"] = "Button";
	press["target"] = press_target;
	result["example_steps"] = Array{ step, press };
	result["layout"] = "Project adapter: res://rah/adapters/<id>/{.gdignore, adapter.cfg, blobs/<sha256>, <op>/<sample>.json}. Shipped adapter: res://addons/<folder>/rah_adapter/ (same layout). Shipped ops beat project ops of the same key.";
	result["rules"] = "Record with addons_adapter_record (replay sandbox, never this editor), save with addons_adapter_save, verify with addons_adapter_verify. Steps drive stock input paths only (ui_accept, activate_item, text and value setters); dialogs are answered by their handlers and unknown dialogs are closed, never confirmed. @arg:<name> tokens are whole values, never interpolated, and never in locators. Equivalent samples route to the bound method; differing ones (for example undo history) route to the button tool <id>_<op>. A version change of the add-on disables the op until it verifies again. Local system paths are refused.";
	if (const Adapter *adapter = adapters.getptr(addon)) {
		result["adapter"] = group_info(addon);
		(void)adapter;
	}
	return result;
}

// ---- Button-route execution (M6D-D19) --------------------------------------------------------------------------------

struct RAHAdapters::Exec {
	String tool;
	String key;
	String addon;
	String folder;
	bool save = true;
	Array steps;
	int index = -1;
	RAHActionBridge::StepState state;
	RAHActionBridge::DialogSession *session = nullptr;
	RAHActionBridge::ModalWatchdog *watchdog = nullptr;
	Dictionary ui_snapshot;
	RAHSideEffects::Snapshot before;
	Dictionary history_before;
	// What the editor held before the call: each open scene's undo version, the scenes that were already unsaved and
	// the undo depth of every history. Save and unwind touch only what this call changed.
	HashMap<String, uint64_t> scene_versions_before;
	HashSet<String> pre_unsaved_scenes;
	HashMap<int, int> undo_counts_before;
	bool settling = false;
	int idle = 0;
	uint64_t deadline_msec = 0;
	~Exec() {
		if (session) {
			memdelete(session);
		}
		if (watchdog) {
			memdelete(watchdog);
		}
	}
};

Dictionary RAHAdapters::_invoke_button(const Dictionary &p_args, const String &p_tool) {
	if (exec) {
		return Read::error("busy", "another adapter call is running");
	}
	if (!adapter_tools.has(p_tool)) {
		return Read::error("not_found", "the adapter tool was removed");
	}
	const String key = adapter_tools[p_tool];
	OpState *state = _find(key);
	if (!state || state->state != "verified" || state->hung || state->recordings.is_empty() || state->recordings[0].is_empty()) {
		return Read::error("adapter_unverified", "the adapter op is not verified");
	}
	Dictionary args = p_args.duplicate(true);
	const bool save = args.get("save", true);
	args.erase("save");
	Dictionary failure = validate_arguments(state->op, args);
	if (!failure.is_empty()) {
		return failure;
	}
	const Dictionary recording = state->recordings[0];
	const Dictionary editor_state = RAHActionBridge::substitute_args(recording.get("editor_state", Dictionary()), args, failure);
	if (!failure.is_empty()) {
		return failure;
	}
	Array scenes = editor_state.get("scenes", Array()).duplicate();
	if (editor_state.has("current")) {
		scenes.push_back(editor_state["current"]);
	}
	for (const Variant &scene : scenes) {
		if (registry && registry->is_scene_unsaved(scene)) {
			Dictionary details;
			details["reason"] = "unsaved_scene";
			details["scene"] = scene;
			return Read::error("conflict", "the adapter would open a scene with unsaved changes; save or close it first", details);
		}
	}
	const Array steps = RAHActionBridge::substitute_args(recording.get("steps", Array()), args, failure);
	const Array dialogs = RAHActionBridge::substitute_args(recording.get("dialogs", Array()), args, failure);
	if (!failure.is_empty()) {
		return failure;
	}
	const String folder = _folder_of(state->addon);
	// Before anything changes: the scenes' undo versions and unsaved flags, and every history's undo depth.
	HashMap<String, uint64_t> scene_versions_before;
	HashSet<String> pre_unsaved_scenes;
	for (const SceneMark &mark : open_scene_marks()) {
		scene_versions_before[mark.path] = mark.version;
		if (mark.unsaved) {
			pre_unsaved_scenes.insert(mark.path);
		}
	}
	HashMap<int, int> undo_counts_before;
	if (EditorUndoRedoManager *manager = EditorUndoRedoManager::get_singleton()) {
		for (const int id : history_ids()) {
			undo_counts_before[id] = manager->get_or_create_history(id).undo_stack.size();
		}
	}
	const Dictionary ui_snapshot = RAHActionBridge::snapshot_ui_state();
	failure = RAHActionBridge::apply_editor_state(recording.get("editor_state", Dictionary()), args);
	if (failure.is_empty()) {
		failure = RAHActionBridge::verify_ui_pins(state->addon, folder, recording.get("ui", Dictionary()));
	}
	for (int i = 0; failure.is_empty() && i < steps.size(); i++) {
		const Dictionary step = steps[i];
		if (String(step.get("action", "")) == "wait") {
			continue;
		}
		Node *node = nullptr;
		Array candidates;
		failure = RAHActionBridge::resolve_locator(state->addon, folder, step.get("target", Dictionary()), node, candidates);
	}
	if (!failure.is_empty()) {
		RAHActionBridge::restore_ui_state(ui_snapshot);
		const String code = Dictionary(failure.get("details", Dictionary())).get("code", "");
		if (code == "ui_changed") {
			Dictionary diff;
			diff["reason"] = "ui_changed";
			diff["call"] = failure.get("details", Dictionary());
			_set_state(*state, "ui_changed", diff);
		}
		return failure;
	}
	Exec *run = memnew(Exec);
	run->tool = p_tool;
	run->key = key;
	run->addon = state->addon;
	run->folder = folder;
	run->save = save;
	run->steps = steps;
	run->ui_snapshot = ui_snapshot;
	run->scene_versions_before = scene_versions_before;
	run->pre_unsaved_scenes = pre_unsaved_scenes;
	run->undo_counts_before = undo_counts_before;
	RAHSideEffects::Options options;
	options.user = false;
	run->before = RAHSideEffects::snapshot(options);
	run->history_before = history_snapshot();
	run->deadline_msec = OS::get_singleton()->get_ticks_msec() + uint64_t(state->op.timeout_s) * 1000;
	run->session = memnew(RAHActionBridge::DialogSession(state->addon, folder, dialogs));
	run->watchdog = memnew(RAHActionBridge::ModalWatchdog(5000));
	const String dir = _state_dir();
	if (!dir.is_empty()) {
		Dictionary marker;
		marker["tool"] = p_tool;
		marker["addon"] = state->addon;
		marker["op"] = state->op.key;
		marker["started"] = Time::get_singleton()->get_unix_time_from_system();
		write_json_atomic(dir.path_join("adapters/inflight.json"), marker);
	}
	RAHMCPServer::send_call_deadline(MIN(600, state->op.timeout_s + 30));
	exec = run;
	registry->defer_completion(callable_mp(this, &RAHAdapters::_continue_button));
	return Dictionary();
}

Dictionary RAHAdapters::_continue_button() {
	Exec *run = exec;
	if (!run) {
		return Read::error("interrupted", "the adapter call was interrupted");
	}
	if (OS::get_singleton()->get_ticks_msec() > run->deadline_msec) {
		return _end_button(Read::error("timeout", "the adapter call did not finish within its timeout"));
	}
	if (!run->settling) {
		if (run->index < 0 || !run->state.pending) {
			run->index++;
			if (run->index >= run->steps.size()) {
				run->settling = true;
			} else {
				const Dictionary failure = RAHActionBridge::execute_step(run->addon, run->folder, run->steps[run->index], *run->session, run->state);
				if (!failure.is_empty() && RAHActionBridge::is_error(failure)) {
					return _end_button(failure);
				}
			}
		} else {
			Dictionary step_result;
			if (RAHActionBridge::step_tick(*run->session, run->state, step_result) && RAHActionBridge::is_error(step_result)) {
				return _end_button(step_result);
			}
		}
		registry->defer_completion(callable_mp(this, &RAHAdapters::_continue_button));
		return Dictionary();
	}
	// Settling: a dialog that opens late is answered (or refused) by the same handlers as during the steps.
	const Dictionary late = run->session->poll();
	if (!late.is_empty()) {
		return _end_button(late);
	}
	EditorFileSystem *files = EditorFileSystem::get_singleton();
	const bool idle = !(files && (files->is_scanning() || files->is_importing())) && !run->session->has_unanswered();
	run->idle = idle ? run->idle + 1 : 0;
	if (run->idle < 3) {
		registry->defer_completion(callable_mp(this, &RAHAdapters::_continue_button));
		return Dictionary();
	}
	// The final check: no window the call opened is left, no history has an open action.
	return _end_button(run->session->finish());
}

Array RAHAdapters::_save_changed_scenes(const HashMap<String, uint64_t> &p_versions_before, const HashSet<String> &p_pre_unsaved, Array &r_left_unsaved) {
	Array failed;
	r_left_unsaved.clear();
	for (const SceneMark &mark : open_scene_marks()) {
		if (!mark.unsaved) {
			continue;
		}
		const bool known = p_versions_before.has(mark.path);
		const bool changed = known ? p_versions_before[mark.path] != mark.version : true; // Opened by this call.
		if (!changed && p_pre_unsaved.has(mark.path)) {
			continue; // Someone else's unsaved scene: never saved by an adapter call.
		}
		if (p_pre_unsaved.has(mark.path)) {
			// Changed by this call, but it also holds edits from before the call; saving would write those too.
			r_left_unsaved.push_back(mark.path);
			continue;
		}
		if (RAHRegistry::is_error(RAHWriteTools::save_scene(mark.path, mark.index))) {
			failed.push_back(mark.path);
		}
	}
	return failed;
}

Dictionary RAHAdapters::_unwind_button(const HashSet<String> &p_pre_unsaved, const HashMap<int, int> &p_undo_counts) {
	Dictionary report;
	EditorUndoRedoManager *manager = EditorUndoRedoManager::get_singleton();
	if (!manager || !EditorNode::get_singleton()) {
		return report;
	}
	// 1. Close an action a step left open: committed without executing, so it lands on the stack and is undone below.
	int closed = 0;
	for (int guard = 0; guard < 32; guard++) {
		bool open = false;
		for (const int id : history_ids()) {
			UndoRedo *undo_redo = manager->get_history_undo_redo(id);
			if (undo_redo && undo_redo->get_action_level() > 0) {
				open = true;
				const int level = undo_redo->get_action_level();
				manager->commit_action(false);
				if (undo_redo->get_action_level() >= level) {
					undo_redo->commit_action(false); // An action begun on the raw history rather than through the manager.
				}
				closed++;
				break;
			}
		}
		if (!open) {
			break;
		}
	}
	// 2. Undo every action this call added, history by history, back to the depth it had before.
	int undone = 0;
	for (const int id : history_ids()) {
		const int before = p_undo_counts.has(id) ? p_undo_counts[id] : 0;
		for (int guard = 0; guard < 1024; guard++) {
			EditorUndoRedoManager::History &history = manager->get_or_create_history(id);
			if (history.undo_stack.size() <= before || !manager->undo_history(id)) {
				break;
			}
			undone++;
		}
	}
	// 3. In-memory edits outside the undo history leave no trace to undo (no version change, no unsaved flag): every
	// scene that was clean before the call, or that the call opened, is read back from its file, which the failed call
	// never saved. A scene that already had unsaved edits keeps them; only its undone actions were taken back.
	Array reloaded;
	for (const SceneMark &mark : open_scene_marks()) {
		if (p_pre_unsaved.has(mark.path) || !FileAccess::exists(mark.path)) {
			continue;
		}
		EditorNode::get_singleton()->reload_scene(mark.path);
		reloaded.push_back(mark.path);
	}
	report["actions_closed"] = closed;
	report["actions_undone"] = undone;
	report["scenes_reloaded"] = reloaded;
	return report;
}

Dictionary RAHAdapters::_end_button(const Dictionary &p_failure) {
	Exec *run = exec;
	exec = nullptr;
	if (!run) {
		return p_failure;
	}
	Dictionary failure = p_failure;
	const Dictionary history = history_diff(run->history_before, history_snapshot());
	Array left_unsaved;
	if (failure.is_empty() && run->save) {
		// Only the scenes this call changed; a scene that was unsaved before the call is never saved by it.
		const Array failed = _save_changed_scenes(run->scene_versions_before, run->pre_unsaved_scenes, left_unsaved);
		if (!failed.is_empty()) {
			Dictionary details;
			details["scenes"] = failed;
			failure = Read::error("save_failed", "a scene the adapter changed could not be saved", details);
		}
	}
	Array closed_windows;
	Dictionary unwound;
	const bool shutting_down = String(Dictionary(failure.get("details", Dictionary())).get("code", "")) == "interrupted";
	if (!failure.is_empty() && !shutting_down) {
		// A failed call leaves nothing behind: its windows are closed (first, so the session's final pass answers none of
		// them), its open action closed, its undo actions undone and the scenes it may have edited in memory read back
		// from their files.
		if (run->session) {
			closed_windows = run->session->close_opened();
			(void)run->session->finish();
		}
		unwound = _unwind_button(run->pre_unsaved_scenes, run->undo_counts_before);
	}
	RAHSideEffects::Options options;
	options.user = false;
	const RAHSideEffects::Diff diff = RAHSideEffects::diff(run->before, RAHSideEffects::snapshot(options));
	Array changed;
	for (const Vector<RAHSideEffects::Change> *changes : { &diff.workspace.added, &diff.workspace.changed, &diff.workspace.deleted }) {
		for (const RAHSideEffects::Change &change : *changes) {
			changed.push_back(change.path);
		}
	}
	const Array dialogs = run->session ? run->session->dialogs_seen() : Array();
	const Array not_restored = RAHActionBridge::restore_ui_state(run->ui_snapshot);
	const String dir = _state_dir();
	if (!dir.is_empty()) {
		DirAccess::remove_absolute(dir.path_join("adapters/inflight.json"));
	}
	const String key = run->key;
	memdelete(run);
	if (!failure.is_empty()) {
		const String code = Dictionary(failure.get("details", Dictionary())).get("code", "");
		if (OpState *state = _find(key)) {
			if (code == "ui_changed" || code == "unknown_dialog" || code == "native_dialog" || code == "timeout") {
				Dictionary state_diff;
				state_diff["reason"] = code;
				state_diff["call"] = failure.get("details", Dictionary());
				_set_state(*state, code == "native_dialog" ? String("unknown_dialog") : (code == "timeout" ? String("hung") : code), state_diff);
			}
		}
		Dictionary details = failure.get("details", Dictionary());
		details["dialogs"] = dialogs;
		if (!closed_windows.is_empty()) {
			details["windows_closed"] = closed_windows;
		}
		if (!unwound.is_empty()) {
			details["unwound"] = unwound;
		}
		if (!changed.is_empty()) {
			details["files_changed"] = changed; // Files are the call's to report; a failed call's files stay as they are.
		}
		failure["details"] = details;
		return failure;
	}
	Dictionary result;
	result["changed"] = changed;
	result["history"] = history;
	result["dialogs"] = dialogs;
	result["ui_restored"] = not_restored.is_empty();
	if (!not_restored.is_empty()) {
		result["ui_not_restored"] = not_restored;
	}
	if (!left_unsaved.is_empty()) {
		result["left_unsaved"] = left_unsaved;
	}
	return result;
}
