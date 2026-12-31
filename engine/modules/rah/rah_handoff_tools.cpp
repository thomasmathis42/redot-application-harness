/**************************************************************************/
/*  Redot Application Harness (RAH). MIT License. See LICENSE.            */
/**************************************************************************/

#include "rah_handoff_tools.h"
#include "rah_atomic_file.h"
#include "rah_mcp_server.h"
#include "rah_read_support.h"
#include "rah_registry.h"
#include "core/config/engine.h"
#include "core/config/project_settings.h"
#include "core/crypto/crypto_core.h"
#include "core/crypto/crypto.h"
#include "core/io/config_file.h"
#include "core/io/dir_access.h"
#include "core/io/file_access.h"
#include "core/io/http_client.h"
#include "core/io/json.h"
#include "core/input/input_event.h"
#include "core/os/os.h"
#include "core/os/time.h"
#include "core/variant/variant_parser.h"

#include <cmath>

using Read = RAHReadSupport;
namespace {

// JSON text in which every number keeps its exact value: an integer in full, a float as the shortest text that reads back as
// the same double (JSON::stringify and String::num_scientific cannot: even at full precision it rounds a float of 15 or more integer digits). Keys are
// sorted, so equal requests are equal text.
void exact_json(const Variant &p_value, String &r_text, int p_depth = 0) {
	if (p_depth > 64) {
		r_text += "null";
		return;
	}
	switch (p_value.get_type()) {
		case Variant::FLOAT: {
			const double number = p_value;
			String written;
			if (std::isfinite(number)) {
				// The variant writer's number text is the shortest that reads back as the same double.
				VariantWriter::write_to_string(p_value, written);
			}
			r_text += written.is_empty() ? String("null") : written;
		} break;
		case Variant::ARRAY: {
			r_text += "[";
			bool first = true;
			for (const Variant &item : Array(p_value)) {
				r_text += first ? "" : ",";
				first = false;
				exact_json(item, r_text, p_depth + 1);
			}
			r_text += "]";
		} break;
		case Variant::DICTIONARY: {
			const Dictionary dictionary = p_value;
			Vector<String> keys;
			for (const Variant &key : dictionary.keys()) {
				keys.push_back(String(key));
			}
			keys.sort();
			r_text += "{";
			bool first = true;
			for (const String &key : keys) {
				r_text += first ? "" : ",";
				first = false;
				r_text += JSON::stringify(key) + ":";
				exact_json(dictionary[key], r_text, p_depth + 1);
			}
			r_text += "}";
		} break;
		default:
			r_text += JSON::stringify(p_value, "", true, true);
	}
}
bool object_free(const Variant &p_value, int p_depth = 0) {
	if (p_depth > 64 || p_value.get_type() == Variant::OBJECT) { return false; }
	if (p_value.get_type() == Variant::ARRAY) {
		for (const Variant &value : Array(p_value)) { if (!object_free(value, p_depth + 1)) { return false; } }
	} else if (p_value.get_type() == Variant::DICTIONARY) {
		const Dictionary values = p_value;
		for (const Variant &key : values.keys()) {
			if (!object_free(key, p_depth + 1) || !object_free(values[key], p_depth + 1)) { return false; }
		}
	}
	return true;
}
PackedStringArray input_properties(const String &p_class) {
	String properties = "device";
	if (p_class == "InputEventKey" || p_class == "InputEventMouseButton") {
		properties += ",window_id,alt_pressed,shift_pressed,ctrl_pressed,meta_pressed,command_or_control_autoremap";
	}
	if (p_class == "InputEventKey") {
		properties += ",pressed,keycode,physical_keycode,key_label,unicode,location,echo";
	} else if (p_class == "InputEventMouseButton") {
		properties += ",button_mask,position,global_position,factor,button_index,canceled,pressed,double_click";
	} else if (p_class == "InputEventJoypadButton") {
		properties += ",button_index,pressure,pressed";
	} else if (p_class == "InputEventJoypadMotion") {
		properties += ",axis,axis_value";
	} else if (p_class == "InputEventScreenTouch") {
		properties += ",window_id,index,position,canceled,pressed,double_tap";
	} else {
		return PackedStringArray();
	}
	return properties.split(",");
}

String input_event_text(void *, const Ref<Resource> &p_resource) {
	const String type = p_resource->get_class();
	String text = "Object(" + type + ",";
	bool first = true;
	for (const String &property : input_properties(type)) {
		String value;
		VariantWriter::write_to_string(p_resource->get(property), value);
		if (!first) { text += ","; }
		first = false;
		text += "\"" + property + "\":" + value;
	}
	return text + ")";
}
bool text_bytes(const Vector<uint8_t> &p_bytes) {
	for (int i = 0; i < p_bytes.size();) {
		const uint8_t first = p_bytes[i++];
		if (!first) {
			return false;
		}
		if (first < 128) {
			continue;
		}
		const int count = first >= 0xc2 && first <= 0xdf ? 1 : first >= 0xe0 && first <= 0xef ? 2 : first >= 0xf0 && first <= 0xf4 ? 3 : 0;
		if (!count || p_bytes.size() - i < count) {
			return false;
		}
		uint32_t codepoint = first & (count == 1 ? 31 : count == 2 ? 15 : 7);
		for (int j = 0; j < count; j++) {
			const uint8_t next = p_bytes[i++];
			if ((next & 0xc0) != 0x80) {
				return false;
			}
			codepoint = (codepoint << 6) | (next & 63);
		}
		if ((count == 1 && codepoint < 0x80) || (count == 2 && codepoint < 0x800) || (count == 3 && codepoint < 0x10000) ||
				(codepoint >= 0xd800 && codepoint <= 0xdfff) || codepoint > 0x10ffff) { return false; }
	}
	return true;
}

String state_path(const String &p_name) {
	return OS::get_singleton()->get_environment("RAH_STATE_DIR").path_join(p_name);
}
PackedStringArray json_copies(const String &p_path) {
	PackedStringArray paths;
	paths.push_back(p_path);
	paths.push_back(p_path + ".tmp");
	Ref<DirAccess> dir = DirAccess::open(p_path.get_base_dir());
	if (dir.is_valid()) {
		PackedStringArray names = dir->get_files();
		names.sort();
		for (int i = names.size() - 1; i >= 0; i--) {
			if (names[i].begins_with(p_path.get_file() + ".rah-old-")) { paths.push_back(p_path.get_base_dir().path_join(names[i])); }
		}
	}
	return paths;
}
Error write_text(const String &p_path, const String &p_text) {
	Ref<FileAccess> file = FileAccess::open(p_path, FileAccess::WRITE);
	if (file.is_null()) {
		return ERR_CANT_CREATE;
	}
	file->store_string(p_text);
	file->flush();
	const Error error = file->get_error();
	file->close();
	return error == OK && FileAccess::get_sha256(p_path) == p_text.sha256_text() ? OK : ERR_FILE_CANT_WRITE;
}
String origin_text(const Variant &p_hash) {
	return p_hash.get_type() == Variant::STRING ? FileAccess::get_file_as_string(state_path("origin-blobs").path_join(p_hash)) : String();
}
Dictionary unavailable(const String &p_detail = String()) {
	Dictionary result;
	result["status"] = "bridge_unavailable";
	result["applied"] = Array();
	result["refused"] = Array();
	result["restore_id"] = Variant();
	result["warnings"] = Array();
	if (!p_detail.is_empty()) { result["detail"] = p_detail; }
	return result;
}
Dictionary manifest_record(const Dictionary &p_files) {
	Dictionary record;
	record["format"] = 1;
	record["files"] = p_files;
	return record;
}
Error retain_blobs(const Dictionary &p_files) {
	for (const String &path : p_files.keys()) {
		const String hash = p_files[path];
		const String target = state_path("origin-blobs").path_join(hash);
		if (FileAccess::exists(target)) {
			continue;
		}
		const Vector<uint8_t> bytes = FileAccess::get_file_as_bytes("res://" + path);
		Ref<FileAccess> file = FileAccess::open(target, FileAccess::WRITE);
		if (file.is_null() || !file->store_buffer(bytes)) {
			return ERR_FILE_CANT_WRITE;
		}
		file->close();
		if (FileAccess::get_sha256(target) != hash) {
			return ERR_FILE_CORRUPT;
		}
	}
	return OK;
}
// Bridge responses are untrusted diagnostic text, never discovery credentials.
Variant public_result(const Variant &p_value) {
	if (p_value.get_type() == Variant::STRING) {
		return Read::safe_text(p_value);
	}
	if (p_value.get_type() == Variant::ARRAY) {
		Array out;
		for (const Variant &item : Array(p_value)) {
			out.push_back(public_result(item));
		}
		return out;
	}
	if (p_value.get_type() == Variant::DICTIONARY) {
		Dictionary out;
		const Dictionary input = p_value;
		for (const String &key : input.keys()) {
			if (key != "token" && key != "port" && key != "project_id") {
				out[key] = public_result(input[key]);
			}
		}
		return out;
	}
	return p_value;
}
}

Dictionary RAHHandoffTools::_read_json(const String &p_path) {
	for (const String &path : json_copies(p_path)) {
		if (!FileAccess::exists(path)) { continue; }
		Ref<JSON> json;
		json.instantiate();
		if (json->parse(FileAccess::get_file_as_string(path)) == OK && json->get_data().get_type() == Variant::DICTIONARY) { return json->get_data(); }
	}
	return Dictionary();
}

Error RAHHandoffTools::_write_json(const String &p_path, const Dictionary &p_value) {
	// Recover a missing target before reusing its temporary slot.
	if (!FileAccess::exists(p_path)) {
		for (const String &copy : json_copies(p_path)) {
			if (copy == p_path || !FileAccess::exists(copy)) { continue; }
			const bool restored = RAHAtomicFile::retry([&]() { return !FileAccess::exists(p_path) && DirAccess::rename_absolute(copy, p_path) == OK; },
					[](int p_msec) { OS::get_singleton()->delay_usec(p_msec * 1000); });
			if (!restored) { return ERR_FILE_CANT_WRITE; }
			break;
		}
	}
	const String paths[] = { p_path, p_path + ".tmp", p_path + ".rah-old-" + itos(OS::get_singleton()->get_ticks_usec()) };
	const String text = JSON::stringify(p_value), hash = text.sha256_text();
	const bool saved = RAHAtomicFile::replace(
			[&]() { return write_text(paths[RAHAtomicFile::TEMPORARY], text) == OK; },
			[&](RAHAtomicFile::Slot p_slot) { return FileAccess::get_sha256(paths[p_slot]) == hash; },
			[&](RAHAtomicFile::Slot p_slot) { return FileAccess::exists(paths[p_slot]); },
			[&](RAHAtomicFile::Slot p_from, RAHAtomicFile::Slot p_to) { return !FileAccess::exists(paths[p_to]) && DirAccess::rename_absolute(paths[p_from], paths[p_to]) == OK; },
			[&](RAHAtomicFile::Slot p_slot) { return !FileAccess::exists(paths[p_slot]) || DirAccess::remove_absolute(paths[p_slot]) == OK; },
			[](int p_msec) { OS::get_singleton()->delay_usec(p_msec * 1000); });
	return saved ? OK : ERR_FILE_CANT_WRITE;
}

bool RAHHandoffTools::_clear_pending() {
	// Remove fallback copies first so a crash cannot resurrect an older pending record.
	const PackedStringArray paths = json_copies(state_path("pending-handoff.json"));
	for (int i = paths.size() - 1; i >= 0; i--) {
		if (!RAHAtomicFile::retry([&]() { return !FileAccess::exists(paths[i]) || DirAccess::remove_absolute(paths[i]) == OK; },
				[](int p_msec) { OS::get_singleton()->delay_usec(p_msec * 1000); })) { return false; }
	}
	return true;
}

bool RAHHandoffTools::_excluded(const String &p_path) {
	for (const String &part : p_path.trim_prefix("res://").to_lower().split("/", false)) {
		if (part == ".godot" || part == ".rah" || part == ".git" || part == ".hg" || part == ".svn") {
			return true;
		}
	}
	return false;
}

Error RAHHandoffTools::_scan(const String &p_directory, Dictionary &r_files) {
	Ref<DirAccess> dir = DirAccess::open(p_directory);
	if (dir.is_null() || dir->list_dir_begin() != OK) {
		return ERR_CANT_OPEN;
	}
	for (String name = dir->get_next(); !name.is_empty(); name = dir->get_next()) {
		const String path = p_directory.path_join(name);
		if (name == "." || name == ".." || _excluded(path)) {
			continue;
		}
		if (dir->is_link(path)) {
			return ERR_FILE_BAD_PATH;
		}
		if (dir->dir_exists(path)) {
			const Error error = _scan(path, r_files);
			if (error != OK) {
				return error;
			}
		} else {
			const String hash = FileAccess::get_sha256(path);
			if (hash.is_empty()) {
				return ERR_FILE_CANT_READ;
			}
			r_files[path.trim_prefix("res://")] = hash;
		}
	}
	return OK;
}

Array RAHHandoffTools::_diff(const Dictionary &p_origin, const Dictionary &p_current) {
	Array paths = p_origin.keys();
	for (const String &path : p_current.keys()) { if (!p_origin.has(path)) { paths.push_back(path); } }
	paths.sort();
	Array changes;
	for (const String &path : paths) {
		if (_excluded(path) || p_origin.get(path, Variant()) == p_current.get(path, Variant())) {
			continue;
		}
		Dictionary change;
		change["path"] = "res://" + path;
		change["op"] = !p_origin.has(path) ? "add" : !p_current.has(path) ? "delete" : "change";
		change["origin_sha256"] = p_origin.get(path, Variant());
		change["new_sha256"] = p_current.get(path, Variant());
		changes.push_back(change);
	}
	Array result;
	HashSet<String> moved;
	for (const Dictionary &change : changes) {
		if (change["op"] == Variant("add")) {
			Dictionary entry = change.duplicate();
			for (const Dictionary &removed : changes) {
				const String from = removed["path"];
				if (removed["op"] == Variant("delete") && !moved.has(from) && removed["origin_sha256"] == change["new_sha256"]) {
					entry["op"] = "move";
					entry["from"] = from;
					entry["origin_sha256"] = removed["origin_sha256"];
					moved.insert(from);
					break;
				}
			}
			result.push_back(entry);
		} else if (change["op"] != Variant("delete")) { result.push_back(change); }
	}
	// A moved asset's sidecars follow it even when their text changed (a moved .import names its
	// source file). The bridge accepts a move whose bytes changed and requires the sidecar to follow
	// its asset, so pair them: the deleted sidecar at the old asset path with the added one at the new.
	for (int i = 0; i < result.size(); i++) {
		const Dictionary asset = result[i];
		if (asset["op"] != Variant("move") || asset["origin_sha256"] != asset["new_sha256"]) {
			continue;
		}
		for (const String &suffix : { String(".import"), String(".uid") }) {
			const String from = String(asset["from"]) + suffix;
			const String to = String(asset["path"]) + suffix;
			for (int j = 0; j < result.size(); j++) {
				Dictionary added = result[j];
				if (added["op"] != Variant("add") || added["path"] != Variant(to)) {
					continue;
				}
				for (const Dictionary &removed : changes) {
					if (removed["op"] == Variant("delete") && removed["path"] == Variant(from) && !moved.has(from)) {
						added["op"] = "move";
						added["from"] = from;
						added["origin_sha256"] = removed["origin_sha256"];
						moved.insert(from);
						break;
					}
				}
			}
		}
	}
	for (const Dictionary &change : changes) {
		if (change["op"] == Variant("delete") && !moved.has(change["path"])) {
			result.push_back(change);
		}
	}
	return result;
}

Dictionary RAHHandoffTools::_settings(const String &p_text) {
	Ref<ConfigFile> config;
	config.instantiate();
	Dictionary settings;
	if (!valid_setting_text(p_text, true) || config->parse(p_text, true) != OK) {
		return settings;
	}
	for (const String &section : config->get_sections()) {
		if (section.is_empty()) { continue; } // config_version is file metadata.
		for (const String &key : config->get_section_keys(section)) {
			String text;
			// Input actions contain InputEvent objects; preserve their Variant text too.
			VariantWriter::write_to_string(config->get_value(section, key), text, input_event_text, nullptr, true, section == "input");
			settings[section + "/" + key] = text;
		}
	}
	return settings;
}

Array RAHHandoffTools::_settings_diff(const String &p_before, const String &p_after) {
	const Dictionary before = _settings(p_before), after = _settings(p_after);
	Array keys = before.keys();
	for (const String &key : after.keys()) { if (!before.has(key)) { keys.push_back(key); } }
	keys.sort();
	Array changes;
	for (const String &key : keys) {
		if (before.get(key, Variant()) == after.get(key, Variant())) {
			continue;
		}
		Dictionary entry;
		entry["key"] = key;
		entry["origin"] = before.get(key, Variant());
		entry["value"] = after.get(key, Variant());
		changes.push_back(entry);
	}
	return changes;
}

Array RAHHandoffTools::_select_settings(const Array &p_changes, const Dictionary &p_keys, Array &r_skipped) {
	Array selected;
	for (const Dictionary &change : p_changes) {
		if (p_keys.has(change["key"])) {
			selected.push_back(change);
		} else {
			Dictionary skipped;
			skipped["key"] = change["key"];
			skipped["reason"] = "not_set_through_settings_set";
			r_skipped.push_back(skipped);
		}
	}
	return selected;
}

Error RAHHandoffTools::record_setting_keys(const Array &p_keys) {
	if (OS::get_singleton()->get_environment("RAH_STATE_DIR").is_empty()) { return OK; }
	Dictionary keys = _read_json(state_path("settings-keys.json"));
	for (const String &key : p_keys) { keys[key] = true; }
	return _write_json(state_path("settings-keys.json"), keys);
}

bool RAHHandoffTools::valid_setting_value(const String &p_key, const Variant &p_value) {
	if (!p_key.begins_with("input/") || p_value.get_type() == Variant::NIL) { return object_free(p_value); }
	if (p_value.get_type() != Variant::DICTIONARY) { return false; }
	const Dictionary value = p_value;
	const Variant deadzone = value.get("deadzone", Variant());
	if ((deadzone.get_type() != Variant::INT && deadzone.get_type() != Variant::FLOAT) ||
			value.get("events", Variant()).get_type() != Variant::ARRAY) { return false; }
	for (const Variant &event : Array(value["events"])) {
		Object *object = event.get_type() == Variant::OBJECT ? event.get_validated_object() : nullptr;
		if (!object || input_properties(object->get_class()).is_empty() || object->get_script().get_type() != Variant::NIL) { return false; }
		List<PropertyInfo> properties;
		object->get_property_list(&properties);
		const PackedStringArray allowed = input_properties(object->get_class());
		for (const PropertyInfo &property : properties) {
			if (!(property.usage & PROPERTY_USAGE_STORAGE)) { continue; }
			const String name = property.name;
			const Variant item = object->get(property.name);
			if (allowed.has(name)) {
				if (!object_free(item)) { return false; }
			} else if (!((name == "script" && item.get_type() == Variant::NIL) ||
					(name == "resource_name" && item == Variant("")) ||
					(name == "resource_local_to_scene" && item == Variant(false)))) { return false; }
		}
	}
	for (const Variant &key : value.keys()) {
		if (!object_free(key) || (key != Variant("events") && !object_free(value[key]))) { return false; }
	}
	return true;
}

bool RAHHandoffTools::valid_setting_text(const String &p_text, bool p_project_file) {
	// Inspect tokens before Object decoding can instantiate or load anything. Native
	// project saves include inert Resource defaults; the wire encoder omits them.
	VariantParser::StreamString stream;
	stream.s = p_text;
	VariantParser::Token token;
	String message;
	int line = 0;
	auto next = [&]() { return VariantParser::get_token(&stream, token, line, message) == OK; };
	while (true) {
		if (!next()) {
			// ConfigFile's unquoted assignment keys allow '/', unlike Variant tokens.
			if (p_project_file && token.type == VariantParser::TK_ERROR && message == "Unexpected character") { continue; }
			return false;
		}
		if (token.type == VariantParser::TK_EOF) { return true; }
		if (token.type != VariantParser::TK_IDENTIFIER) { continue; }
		const String identifier = token.value;
		if (identifier == "Resource" || identifier == "SubResource" || identifier == "ExtResource") { return false; }
		if (identifier != "Object") { continue; }
		if (!next() || token.type != VariantParser::TK_PARENTHESIS_OPEN || !next() || token.type != VariantParser::TK_IDENTIFIER) { return false; }
		const PackedStringArray allowed = input_properties(token.value);
		if (allowed.is_empty() || !next() || token.type != VariantParser::TK_COMMA || !next()) { return false; }
		while (token.type != VariantParser::TK_PARENTHESIS_CLOSE) {
			if (token.type != VariantParser::TK_STRING) { return false; }
			const String property = token.value;
			if (!next() || token.type != VariantParser::TK_COLON || !next()) { return false; }
			Variant value;
			if (VariantParser::parse_value(token, value, &stream, line, message, nullptr, false) != OK || !object_free(value)) { return false; }
			if (!allowed.has(property) && !(p_project_file && ((property == "script" && value.get_type() == Variant::NIL) ||
					(property == "resource_name" && value == Variant("")) || (property == "resource_local_to_scene" && value == Variant(false))))) { return false; }
			if (!next()) { return false; }
			if (token.type == VariantParser::TK_PARENTHESIS_CLOSE) { break; }
			if (token.type != VariantParser::TK_COMMA || !next()) { return false; }
		}
	}
}

Array RAHHandoffTools::_case_refusals(const Dictionary &p_origin, const Dictionary &p_current, const Array &p_changes) {
	Dictionary names;
	HashSet<String> conflicts;
	for (const Dictionary &files : Array{ p_origin, p_current }) {
		for (const String &path : files.keys()) {
			const String folded = path.to_lower();
			if (names.has(folded) && names[folded] != Variant(path)) { conflicts.insert(folded); }
			names[folded] = path;
		}
	}
	Array refused;
	for (const Dictionary &change : p_changes) {
		const String path = change["path"], from = change.get("from", "");
		const String folded = path.trim_prefix("res://").to_lower(), source = from.trim_prefix("res://").to_lower();
		String reason, detail;
		if (!from.is_empty() && folded == source && path != from) {
			reason = "unsupported"; detail = "case-only rename; rename it in the editor";
		} else if (conflicts.has(folded) || conflicts.has(source)) {
			reason = "case_conflict"; detail = "paths differ only by case; rename it in the editor";
		} else if (folded == "addons/rah_bridge" || folded.begins_with("addons/rah_bridge/") ||
				source == "addons/rah_bridge" || source.begins_with("addons/rah_bridge/") ||
				(folded == "project.godot" && path != "res://project.godot") ||
				(source == "project.godot" && from != "res://project.godot")) {
			reason = "unsupported"; detail = "protected project or bridge path";
		}
		if (!reason.is_empty()) {
			Dictionary item;
			item["path"] = path; item["reason"] = reason; item["detail"] = detail;
			refused.push_back(item);
		}
	}
	return refused;
}

String RAHHandoffTools::_text_diff(const String &p_path, const String &p_before, const String &p_after, int &r_budget, bool &r_truncated) {
	PackedStringArray before = p_before.split("\n"), after = p_after.split("\n");
	if (p_before.is_empty()) { before.clear(); } else if (p_before.ends_with("\n")) {
		before.resize(before.size() - 1);
	}
	if (p_after.is_empty()) { after.clear(); } else if (p_after.ends_with("\n")) {
		after.resize(after.size() - 1);
	}
	int prefix = 0;
	while (prefix < before.size() && prefix < after.size() && before[prefix] == after[prefix] && (prefix + 1 < before.size() || p_before.ends_with("\n")) == (prefix + 1 < after.size() || p_after.ends_with("\n"))) {
		prefix++;
	}
	int old_end = before.size(), new_end = after.size();
	while (old_end > prefix && new_end > prefix && before[old_end - 1] == after[new_end - 1] && (old_end < before.size() || p_before.ends_with("\n")) == (new_end < after.size() || p_after.ends_with("\n"))) {
		old_end--; new_end--;
	}
	PackedStringArray lines;
	lines.push_back("--- " + p_path);
	lines.push_back("+++ " + p_path);
	lines.push_back("@@ -" + itos(old_end == prefix ? prefix : prefix + 1) + "," + itos(old_end - prefix) + " +" + itos(new_end == prefix ? prefix : prefix + 1) + "," + itos(new_end - prefix) + " @@");
	const int limit = MIN(200, r_budget);
	const bool old_missing = old_end == before.size() && old_end > prefix && !p_before.ends_with("\n");
	const bool new_missing = new_end == after.size() && new_end > prefix && !p_after.ends_with("\n");
	const int total = 3 + old_end - prefix + new_end - prefix + int(old_missing) + int(new_missing);
	for (int i = prefix; i < old_end && lines.size() < limit; i++) {
		lines.push_back("-" + before[i]);
		if (old_missing && i + 1 == old_end && lines.size() < limit) {
			lines.push_back("\\ No newline at end of file");
		}
	}
	for (int i = prefix; i < new_end && lines.size() < limit; i++) {
		lines.push_back("+" + after[i]);
		if (new_missing && i + 1 == new_end && lines.size() < limit) {
			lines.push_back("\\ No newline at end of file");
		}
	}
	if (lines.size() > limit) {
		lines.resize(limit);
	}
	r_truncated = total > limit;
	r_budget -= lines.size();
	return lines.is_empty() ? String() : String("\n").join(lines) + "\n";
}

bool RAHHandoffTools::_compatible(const Dictionary &p_local, const Dictionary &p_remote, Array &r_warnings) {
	for (const String &key : Array{ "major", "minor", "patch" }) {
		const Variant local = p_local.get(key, Variant()), remote = p_remote.get(key, Variant());
		if ((local.get_type() != Variant::INT && local.get_type() != Variant::FLOAT) ||
				(remote.get_type() != Variant::INT && remote.get_type() != Variant::FLOAT) ||
				!std::isfinite(double(local)) || !std::isfinite(double(remote)) ||
				std::floor(double(local)) != double(local) || std::floor(double(remote)) != double(remote) || double(local) != double(remote)) { return false; }
	}
	if (p_local.get("status", Variant()).get_type() != Variant::STRING || p_remote.get("status", Variant()).get_type() != Variant::STRING ||
			String(p_local["status"]) != String(p_remote["status"])) { return false; }
	String local = p_local.get("hash", ""), remote = p_remote.get("hash", "");
	if (local == "unknown") {
		local = String();
	}
	if (remote == "unknown") {
		remote = String();
	}
	if (!local.is_empty() && !remote.is_empty()) {
		return local == remote;
	}
	r_warnings.push_back("A Redot commit hash is unavailable; release version matched.");
	return true;
}

bool RAHHandoffTools::_proof(const String &p_token, const String &p_nonce, const Variant &p_proof) {
	if (p_proof.get_type() != Variant::STRING || String(p_proof).length() != 64) { return false; }
	Ref<Crypto> crypto = Crypto::create();
	if (crypto.is_null()) { return false; }
	const PackedByteArray digest = crypto->hmac_digest(HashingContext::HASH_SHA256, p_token.to_utf8_buffer(), p_nonce.to_utf8_buffer());
	if (digest.size() != 32) { return false; }
	const String expected = String::hex_encode_buffer(digest.ptr(), digest.size());
	return crypto->constant_time_compare(expected.to_utf8_buffer(), String(p_proof).to_lower().to_utf8_buffer());
}

Dictionary RAHHandoffTools::_hello(const Dictionary &p_bridge) {
	Ref<Crypto> crypto = Crypto::create();
	if (crypto.is_null()) { return Dictionary(); }
	const PackedByteArray random = crypto->generate_random_bytes(32);
	if (random.size() != 32) { return Dictionary(); }
	Dictionary challenge;
	challenge["nonce"] = String::hex_encode_buffer(random.ptr(), random.size());
	Dictionary hello = _http(p_bridge, "/v1/hello", challenge, false);
	if (hello.is_empty()) { return hello; }
	if (!_proof(p_bridge.get("token", ""), challenge["nonce"], hello.get("proof", Variant()))) {
		return unavailable("proof_failed");
	}
	if (hello.get("project_id", Variant()) != p_bridge.get("project_id", Variant())) { return Dictionary(); }
	return hello;
}

Dictionary RAHHandoffTools::_http(const Dictionary &p_bridge, const String &p_endpoint, const Dictionary &p_body, bool p_authenticated, bool *r_sent, int *r_code, bool p_full_precision) {
	if (r_sent) { *r_sent = false; }
	if (r_code) { *r_code = 0; }
	if (!bool(p_bridge.get("found", false))) {
		return Dictionary();
	}
	const int port = p_bridge.get("port", 0);
	const String token = p_bridge.get("token", "");
	if (port < 1 || port > 65535 || token.length() != 64 || token.find("\r") >= 0 || token.find("\n") >= 0) {
		return Dictionary();
	}
	Ref<HTTPClient> client = HTTPClient::create();
	client->set_blocking_mode(false);
	if (client->connect_to_host("127.0.0.1", port) != OK) {
		return Dictionary();
	}
	const uint64_t deadline = OS::get_singleton()->get_ticks_msec() + 30000;
	const uint64_t connect_deadline = OS::get_singleton()->get_ticks_msec() + 3000;
	while (client->get_status() == HTTPClient::STATUS_CONNECTING && OS::get_singleton()->get_ticks_msec() < connect_deadline) {
		if (client->poll() != OK) {
			return Dictionary();
		}
		OS::get_singleton()->delay_usec(1000);
	}
	if (client->get_status() != HTTPClient::STATUS_CONNECTED) {
		return Dictionary();
	}
	// Exact numbers keep two close numbers two numbers: a live call_id is matched to its call by the text of the arguments.
	String body_text;
	if (p_full_precision) {
		exact_json(p_body, body_text);
	} else {
		body_text = JSON::stringify(p_body);
	}
	const CharString body = body_text.utf8();
	if (body.length() >= 32 * 1024 * 1024) {
		return Dictionary();
	}
	Vector<String> headers;
	if (p_authenticated) { headers.push_back("Authorization: Bearer " + token); }
	headers.push_back("Content-Type: application/json");
	if (r_sent) { *r_sent = true; } // From here a failed write may still have reached the bridge.
	if (client->request(HTTPClient::METHOD_POST, p_endpoint, headers, (const uint8_t *)body.get_data(), body.length()) != OK) {
		return Dictionary();
	}
	PackedByteArray response;
	auto decode_response = [&]() -> Dictionary {
		if (client->get_response_code() != 200) { return Dictionary(); }
		String text;
		if (text.append_utf8((const char *)response.ptr(), response.size()) != OK) { return Dictionary(); }
		const Variant result = JSON::parse_string(text);
		return result.get_type() == Variant::DICTIONARY ? Dictionary(result) : Dictionary();
	};
	while (OS::get_singleton()->get_ticks_msec() < deadline) {
		if (client->poll() != OK) {
			return Dictionary();
		}
		if (client->has_response()) {
			const int code = client->get_response_code();
			if (r_code) { *r_code = code; }
			if (code != 200) { return Dictionary(); }
		}
		const HTTPClient::Status status = client->get_status();
		if (status == HTTPClient::STATUS_BODY) {
			const PackedByteArray chunk = client->read_response_body_chunk();
			if (chunk.size() > 16 * 1024 * 1024 - response.size()) {
				return Dictionary();
			}
			response.append_array(chunk);
			// Consume a complete response before polling a server's deliberate close.
			if ((!client->is_response_chunked() && client->get_response_body_length() >= 0 && response.size() == client->get_response_body_length()) ||
					client->get_status() == HTTPClient::STATUS_CONNECTED || client->get_status() == HTTPClient::STATUS_DISCONNECTED) {
				return decode_response();
			}
		} else if (status == HTTPClient::STATUS_CONNECTED || status == HTTPClient::STATUS_DISCONNECTED) {
			return decode_response();
		} else if (status != HTTPClient::STATUS_REQUESTING) { return Dictionary(); }
		OS::get_singleton()->delay_usec(1000);
	}
	return Dictionary();
}

Dictionary RAHHandoffTools::_stage_chunk(const String &p_id, const Dictionary &p_change, int64_t p_size, int64_t p_offset, const Vector<uint8_t> &p_bytes) {
	Dictionary chunk;
	if (p_bytes.size() > 16 * 1024 * 1024 || p_offset < 0 || p_offset > p_size || p_bytes.size() > p_size - p_offset) { return chunk; }
	chunk["handoff_id"] = p_id;
	chunk["path"] = p_change["path"];
	chunk["sha256"] = p_change["new_sha256"];
	chunk["size"] = p_size;
	chunk["offset"] = p_offset;
	chunk["data"] = CryptoCore::b64_encode_str(p_bytes.ptr(), p_bytes.size());
	return chunk;
}

bool RAHHandoffTools::_stage(const Dictionary &p_bridge, const Dictionary &p_request) {
	for (const Dictionary &change : Array(p_request["changes"])) {
		if (change["path"] == Variant("res://project.godot") || change["new_sha256"].get_type() == Variant::NIL ||
				(change["op"] == Variant("move") && change["new_sha256"] == change["origin_sha256"])) { continue; }
		Ref<FileAccess> file = FileAccess::open(change["path"], FileAccess::READ);
		if (file.is_null() || FileAccess::get_sha256(change["path"]) != String(change["new_sha256"])) { return false; }
		const int64_t size = file->get_length();
		int64_t offset = 0;
		do {
			const int64_t length = MIN(int64_t(16 * 1024 * 1024), size - offset);
			const Vector<uint8_t> bytes = file->get_buffer(length);
			if (bytes.size() != length) { return false; }
			const Dictionary chunk = _stage_chunk(p_request["handoff_id"], change, size, offset, bytes);
			const Dictionary reply = _http(p_bridge, "/v1/handoff/stage", chunk);
			offset += length;
			const Variant received = reply.get("received", Variant());
			if ((received.get_type() != Variant::INT && received.get_type() != Variant::FLOAT) || double(received) != double(offset) ||
					reply.get("complete", Variant()).get_type() != Variant::BOOL || bool(reply["complete"]) != (offset == size)) { return false; }
		} while (offset < size);
	}
	return true;
}

Dictionary RAHHandoffTools::_reconcile(const String &p_id, const Dictionary &p_list, bool p_idle, bool p_expired) {
	Dictionary result = unavailable();
	result["status"] = "unknown_outcome";
	result["handoff_id"] = p_id;
	bool finishing = bool(p_list.get("busy", false));
	for (const Variant &value : Array(p_list.get("restore_points", Array()))) {
		if (value.get_type() != Variant::DICTIONARY) { continue; }
		const Dictionary point = value;
		const String state = point.get("state", "");
		finishing = finishing || state == "finishing";
		if (point.get("handoff_id", "") != Variant(p_id)) { continue; }
		result.merge(point, true);
		if (state == "finishing") {
			result["status"] = "finishing";
		} else if (state == "refused" || state == "failed") {
			result["status"] = point.get("status", state);
		} else if (state == "complete") {
			const String status = point.get("status", "");
			result["status"] = "unknown_outcome";
			if (status == "applied" || status == "applied_with_warnings") {
				result["status"] = status == "applied_with_warnings" || !Array(point.get("warnings", Array())).is_empty() ? "applied_with_warnings" : "applied";
			}
		} else if (state == "incomplete" || state == "reverted" || state == "partially_reverted") {
			result["status"] = "failed";
			if (!result.has("rollback")) {
				Dictionary rollback;
				// Only the bridge's verified planned-path hashes establish completeness.
				rollback["complete"] = false;
				rollback["failed"] = Array();
				result["rollback"] = rollback;
			}
		}
		result["reconciled"] = true;
		return result;
	}
	if (p_idle && p_expired && !finishing && p_list.get("restore_points", Variant()).get_type() == Variant::ARRAY) {
		result["status"] = "not_applied";
		result["reconciled"] = true;
	}
	return result;
}

Dictionary RAHHandoffTools::_reconcile_pending(const Dictionary &p_pending, const Dictionary &p_list, const Dictionary &p_hello, double p_now) {
	if (p_pending.get("operation", "") != Variant("revert")) {
		// Missing/invalid deadlines from older sessions cannot establish safe absence.
		const double deadline = p_pending.get("request_deadline", 0.0);
		const bool expired = std::isfinite(deadline) && deadline > 0 && p_now > deadline + 30.0;
		return _reconcile(p_pending.get("handoff_id", ""), p_list,
				!p_hello.has("detail") && bool(p_hello.get("ready", false)) && !bool(p_hello.get("busy", false)), expired);
	}
	Dictionary result = unavailable();
	result["status"] = "unknown_outcome";
	result["restore_id"] = p_pending["restore_id"];
	for (const Variant &value : Array(p_list.get("restore_points", Array()))) {
		if (value.get_type() != Variant::DICTIONARY) { continue; }
		const Dictionary point = value;
		if (point.get("restore_id", Variant()) != p_pending["restore_id"]) { continue; }
		const String state = point.get("state", "");
		if (state == "reverted" || state == "partially_reverted" || state == "finishing") {
			result.merge(point, true);
			result["status"] = state;
			result["reconciled"] = true;
		}
		break;
	}
	return result;
}

bool RAHHandoffTools::_record_result(Dictionary &r_result, const Dictionary &p_entry) {
	if (p_entry.get("operation", "") == Variant("revert")) { return _record_revert(r_result, p_entry); }
	const String status = r_result.get("status", "");
	if (status == "unknown_outcome" || status == "finishing") { return false; }
	const Variant restore_id = r_result.get("restore_id", Variant());
	const String id = restore_id.get_type() == Variant::STRING ? String(restore_id) : String();
	if ((status == "applied" || status == "applied_with_warnings") && id.is_empty()) {
		r_result["status"] = "unknown_outcome";
		r_result["detail"] = "bridge reported apply without a restore id; inspect the person's editor restore points";
		return false;
	}
	bool saved = true;
	const String handoff_id = p_entry.get("handoff_id", "");
	if (!id.is_empty() || !handoff_id.is_empty()) {
		Dictionary history = _read_json(state_path("handoffs.json"));
		Dictionary entry = p_entry.duplicate();
		entry["applied"] = r_result.get("applied", Array());
		entry["status"] = status;
		entry["restore_id"] = restore_id;
		entry["warnings"] = r_result.get("warnings", Array());
		entry["result"] = r_result.duplicate(true);
		entry["state"] = r_result.get("state", status == "applied" || status == "applied_with_warnings" ? "complete" : status);
		entry["reverted"] = entry["state"] == Variant("reverted");
		history[id.is_empty() ? handoff_id : id] = entry;
		saved = _write_json(state_path("handoffs.json"), history) == OK;
	}
	if (status == "applied" || status == "applied_with_warnings") {
		saved = saved && _write_json(state_path("origin.json"), manifest_record(p_entry["after"])) == OK &&
				write_text(state_path("../last-handoff"), String::num_real(Time::get_singleton()->get_unix_time_from_system())) == OK;
	}
	if (saved) { saved = _clear_pending(); }
	if (!saved) {
		Array warnings = r_result.get("warnings", Array());
		warnings.push_back("local_state_failed: bridge outcome is preserved; retain restore_id and retry handoff_status before applying again");
		r_result["warnings"] = warnings;
		if (status == "applied") { r_result["status"] = "applied_with_warnings"; }
		DirAccess::remove_absolute(state_path("../last-handoff"));
		return false;
	}
	return true;
}

bool RAHHandoffTools::_record_revert(Dictionary &r_result, const Dictionary &p_entry) {
	const String status = r_result.get("status", "");
	if (status == "unknown_outcome" || status == "finishing" || status.is_empty()) { return false; }
	const String id = p_entry["restore_id"];
	const bool reverted = status == "reverted" || status == "already_reverted" || status == "applied";
	Dictionary history = _read_json(state_path("handoffs.json"));
	Dictionary entry = Dictionary(history.get(id, p_entry)).duplicate(true);
	entry.erase("operation");
	entry.erase("revert_origin");
	entry["revert_result"] = r_result.duplicate(true);
	if (reverted || status == "partially_reverted") {
		entry["reverted"] = reverted;
		entry["state"] = reverted ? "reverted" : "partially_reverted";
		entry["status"] = entry["state"];
		entry["warnings"] = r_result.get("warnings", Array());
	}
	history[id] = entry;
	// A fixed, pre-request snapshot makes retry safe after either local write failed.
	// Partial reverts have no per-path confirmation: keep origin until full success.
	const bool saved = (!reverted || _write_json(state_path("origin.json"), manifest_record(p_entry["revert_origin"])) == OK) &&
			_write_json(state_path("handoffs.json"), history) == OK && _clear_pending();
	if (!saved) {
		Array warnings = r_result.get("warnings", Array());
		warnings.push_back("local_state_failed: retain restore_id and retry handoff_status before another handoff");
		r_result["warnings"] = warnings;
	}
	return saved;
}

Dictionary RAHHandoffTools::_prepare(Dictionary &r_current) {
	if (OS::get_singleton()->get_environment("RAH_STATE_DIR").is_empty()) {
		return Read::error("not_sandbox", "handoff requires a launcher workspace");
	}
	const Dictionary record = _read_json(state_path("origin.json"));
	if (record.get("files", Variant()).get_type() != Variant::DICTIONARY || int(record.get("format", 0)) != 1 || _scan("res://", r_current) != OK) {
		return Read::error("store_failed", "could not read origin or scan workspace");
	}
	const Dictionary origin = record["files"];
	Array changes;
	Array unsupported;
	Array skipped_settings;
	const Array diff = _diff(origin, r_current);
	const Array refused = _case_refusals(origin, r_current, diff);
	Dictionary summary;
	for (const String &op : Array{ "add", "change", "delete", "move" }) {
		summary[op] = 0;
	}
	int budget = 2000;
	for (Dictionary change : diff) {
		const String path = change["path"];
		Vector<uint8_t> bytes;
		if (change["new_sha256"].get_type() != Variant::NIL) {
			bytes = FileAccess::get_file_as_bytes(path);
		}
		if (change["new_sha256"].get_type() != Variant::NIL) {
			unsigned char digest[32];
			CryptoCore::sha256(bytes.ptr(), bytes.size(), digest);
			if (String::hex_encode_buffer(digest, 32) != String(change["new_sha256"])) {
				return Read::error("busy", "workspace changed while preparing handoff");
			}
		}
		if (String(change.get("from", "")) == "res://project.godot") {
			return Read::error("unsupported", "project.godot cannot be moved");
		}
		change["size"] = bytes.size();
		if (path == "res://project.godot") {
			Ref<ConfigFile> parsed;
			parsed.instantiate();
			const String original = origin_text(change["origin_sha256"]);
			const String updated = change["new_sha256"].get_type() == Variant::NIL ? String() : FileAccess::get_file_as_string(path);
			if (change["new_sha256"].get_type() == Variant::NIL || !valid_setting_text(original, true) || !valid_setting_text(updated, true)) {
				return Read::error("invalid", "project settings contain an input event outside the allow-list");
			}
			if (parsed->parse(original, true) != OK || parsed->parse(updated, true) != OK) {
				return Read::error("unsupported", "project.godot must exist and contain valid settings");
			}
			for (const String &section : parsed->get_sections()) {
				for (const String &key : parsed->get_section_keys(section)) {
					if (!valid_setting_value(section + "/" + key, parsed->get_value(section, key))) {
						return Read::error("invalid", "project setting contains an object outside input events or an invalid input action");
					}
				}
			}
			change["settings"] = _select_settings(_settings_diff(original, updated), _read_json(state_path("settings-keys.json")), skipped_settings);
			for (const Dictionary &setting : Array(change["settings"])) {
				for (const String &field : Array{ "origin", "value" }) {
					if (setting[field].get_type() == Variant::STRING && !valid_setting_text(setting[field])) {
						return Read::error("invalid", "handed-off setting text is outside the input event allow-list");
					}
				}
			}
			if (Array(change["settings"]).is_empty()) {
				continue;
			}
		}
		if (path.to_lower() == "res://export_presets.cfg" || String(change.get("from", "")).to_lower() == "res://export_presets.cfg") {
			unsupported.push_back(path);
		}
		const Vector<uint8_t> old_bytes = change["origin_sha256"].get_type() == Variant::NIL ? Vector<uint8_t>() : FileAccess::get_file_as_bytes(state_path("origin-blobs").path_join(change["origin_sha256"]));
		String old_text, new_text;
		if (text_bytes(old_bytes) && text_bytes(bytes) && old_text.append_utf8((const char *)old_bytes.ptr(), old_bytes.size()) == OK && new_text.append_utf8((const char *)bytes.ptr(), bytes.size()) == OK) {
			bool truncated = false;
			change["text_diff"] = Read::safe_text(_text_diff(path, old_text, new_text, budget, truncated));
			change["diff_truncated"] = truncated;
		}
		const String op = change["op"];
		summary[op] = int(summary[op]) + 1;
		changes.push_back(change);
	}
	Dictionary result;
	result["changes"] = changes;
	result["summary"] = summary;
	result["unsupported"] = unsupported;
	result["refused"] = refused;
	result["skipped_settings"] = skipped_settings;
	return result;
}

Dictionary RAHHandoffTools::_handoff_prepare(const Dictionary &p_args) {
	if (!_read_json(state_path("pending-handoff.json")).is_empty()) {
		return _handoff_status(Dictionary())["reconciliation"];
	}
	Dictionary current;
	return public_result(_prepare(current));
}

Dictionary RAHHandoffTools::_handoff_apply(const Dictionary &p_args) {
	if (OS::get_singleton()->get_environment("RAH_STATE_DIR").is_empty()) {
		return Read::error("not_sandbox", "handoff requires a launcher workspace");
	}
	if (!_read_json(state_path("pending-handoff.json")).is_empty()) {
		const Dictionary status = _handoff_status(Dictionary());
		return status["reconciliation"];
	}
	Dictionary current;
	const Dictionary prepared = _prepare(current);
	if (RAHRegistry::is_error(prepared)) {
		return prepared;
	}
	if (!Array(prepared["refused"]).is_empty()) {
		Dictionary result = unavailable();
		result["status"] = "refused";
		result["refused"] = prepared["refused"];
		return public_result(result);
	}

	const Dictionary bridge = RAHMCPServer::query_bridge();
	const Dictionary hello = _hello(bridge);
	if (hello.is_empty() || hello.has("detail")) { return unavailable(hello.get("detail", "")); }
	Array warnings;
	const Dictionary version = Engine::get_singleton()->get_version_info();
	if (!_compatible(version, hello.get("version_info", Dictionary()), warnings)) {
		Dictionary result = unavailable();
		result["status"] = "version_mismatch";
		return result;
	}
	if (retain_blobs(current) != OK) {
		return Read::error("store_failed", "could not retain handoff baseline");
	}
	Dictionary entry;
	entry["before"] = _read_json(state_path("origin.json"))["files"];
	Dictionary after = current.duplicate();
	const Dictionary before = entry["before"];
	// The baseline must advance only the settings actually handed off, not skipped keys.
	Ref<ConfigFile> config;
	config.instantiate();
	if (config->parse(origin_text(before.get("project.godot", Variant())), true) != OK) {
		return Read::error("store_failed", "could not read settings baseline");
	}
	bool settings_changed = false;
	for (const Dictionary &change : Array(prepared["changes"])) {
		if (change["path"] != Variant("res://project.godot")) { continue; }
		settings_changed = true;
		for (const Dictionary &setting : Array(change["settings"])) {
			const String key = setting["key"];
			const String section = key.get_slice("/", 0), name = key.substr(key.find("/") + 1);
			if (setting["value"].get_type() == Variant::NIL) {
				if (config->has_section_key(section, name)) { config->erase_section_key(section, name); }
			} else {
				VariantParser::StreamString stream;
				stream.s = setting["value"];
				String message;
				int line = 0;
				Variant value;
				if (VariantParser::parse(&stream, value, message, line, nullptr, section == "input") != OK) {
					return Read::error("invalid", "could not parse handed-off setting");
				}
				config->set_value(section, name, value);
			}
		}
	}
	if (settings_changed) {
		const String text = config->encode_to_text(true), hash = text.sha256_text();
		if (write_text(state_path("origin-blobs").path_join(hash), text) != OK) { return Read::error("store_failed", "could not retain settings baseline"); }
		after["project.godot"] = hash;
	} else {
		after["project.godot"] = before["project.godot"];
	}
	entry["after"] = after;
	entry["changes"] = prepared["changes"];
	entry["time"] = Time::get_singleton()->get_datetime_string_from_system(true);
	Dictionary request;
	Ref<Crypto> crypto = Crypto::create();
	if (crypto.is_null()) { return unavailable(); }
	const PackedByteArray random = crypto->generate_random_bytes(32);
	if (random.size() != 32) { return unavailable(); }
	request["handoff_id"] = "handoff-" + String::hex_encode_buffer(random.ptr(), random.size());
	request["version_info"] = version;
	Array wire_changes;
	for (const Dictionary &change : Array(prepared["changes"])) {
		Dictionary wire = change.duplicate();
		wire.erase("text_diff");
		wire.erase("diff_truncated");
		wire_changes.push_back(wire);
	}
	request["changes"] = wire_changes;
	entry["handoff_id"] = request["handoff_id"];
	Dictionary abort;
	abort["handoff_id"] = request["handoff_id"];
	if (!_stage(bridge, request)) {
		_http(bridge, "/v1/handoff/abort", abort);
		Dictionary result = unavailable();
		result["status"] = "failed";
		result["detail"] = "staging_failed: no apply request sent";
		return result;
	}
	entry["request_deadline"] = Time::get_singleton()->get_unix_time_from_system() + 60.0;
	if (_write_json(state_path("pending-handoff.json"), entry) != OK) {
		_http(bridge, "/v1/handoff/abort", abort);
		return Read::error("store_failed", "could not retain pending handoff before apply");
	}
	bool sent = false;
	int code = 0;
	Dictionary result = _http(bridge, "/v1/handoff/apply", request, true, &sent, &code);
	if ((code >= 400 && code < 500) || code == 503) {
		result = unavailable();
		result["status"] = "not_applied";
		result["http_status"] = code;
	}
	const String status = result.get("status", "");
	if (status != "applied" && status != "applied_with_warnings" && status != "refused" && status != "failed" && status != "version_mismatch" && status != "not_applied" && status != "finishing") {
		if (sent) {
			const Dictionary points = _http(bridge, "/v1/handoff/list", abort);
			const Dictionary refreshed = _hello(bridge);
			result = _reconcile_pending(entry, points, refreshed, Time::get_singleton()->get_unix_time_from_system());
		} else { result = unavailable(); }
	}
	result["handoff_id"] = request["handoff_id"];
	Array combined = result.get("warnings", Array());
	combined.append_array(warnings);
	result["warnings"] = combined;
	if (_record_result(result, entry)) { _http(bridge, "/v1/handoff/abort", abort); }
	return public_result(result);
}

bool RAHHandoffTools::_revert_origin(const Dictionary &p_entry, Dictionary &r_origin) {
	const Dictionary before = p_entry["before"], after = p_entry["after"];
	for (const Dictionary &change : Array(p_entry["changes"])) {
		const String path = String(change["path"]).trim_prefix("res://");
		if (path == "project.godot" && r_origin.get(path, Variant()) != after.get(path, Variant())) {
			// Preserve later handoffs of different keys when reverting this settings entry.
			Ref<ConfigFile> config;
			config.instantiate();
			if (config->parse(origin_text(r_origin.get(path, Variant())), true) != OK) {
				return false;
			}
			for (const Dictionary &setting : Array(change["settings"])) {
				const String key = setting["key"];
				const int slash = key.find("/");
				const String section = key.substr(0, slash), name = key.substr(slash + 1);
				if (setting["origin"].get_type() == Variant::NIL) {
					if (config->has_section_key(section, name)) {
						config->erase_section_key(section, name);
					}
				} else {
					VariantParser::StreamString stream;
					stream.s = setting["origin"];
					String message;
					int line = 0;
					Variant value;
					if (VariantParser::parse(&stream, value, message, line, nullptr, section == "input") != OK) {
						return false;
					}
					config->set_value(section, name, value);
				}
			}
			const String text = config->encode_to_text(true);
			const String hash = text.sha256_text();
			if (write_text(state_path("origin-blobs").path_join(hash), text) != OK) {
				return false;
			}
			r_origin[path] = hash;
			continue;
		}
		if (before.has(path)) { r_origin[path] = before[path]; } else {
			r_origin.erase(path);
		}
		if (change.has("from")) {
			const String from = String(change["from"]).trim_prefix("res://"); r_origin[from] = before[from];
		}
	}
	return true;
}

Dictionary RAHHandoffTools::_handoff_revert(const Dictionary &p_args) {
	if (OS::get_singleton()->get_environment("RAH_STATE_DIR").is_empty()) {
		return Read::error("not_sandbox", "handoff requires a launcher workspace");
	}
	if (!_read_json(state_path("pending-handoff.json")).is_empty()) {
		const Dictionary status = _handoff_status(Dictionary());
		if (status.has("reconciliation")) { return status["reconciliation"]; }
	}
	const String id = p_args["restore_id"];
	Dictionary history = _read_json(state_path("handoffs.json"));
	if (!history.has(id)) {
		return Read::error("not_found", "restore id is not recorded in this session");
	}
	Dictionary entry = history[id];
	if (bool(entry.get("reverted", false))) {
		Dictionary result = entry.get("revert_result", Dictionary());
		result["status"] = "reverted";
		result["restore_id"] = id;
		return public_result(result);
	}
	Dictionary request;
	request["restore_id"] = id;
	request["force"] = false;
	const Dictionary bridge = RAHMCPServer::query_bridge();
	const Dictionary hello = _hello(bridge);
	if (hello.is_empty() || hello.has("detail")) { return unavailable(hello.get("detail", "")); }
	Array warnings;
	if (!_compatible(Engine::get_singleton()->get_version_info(), hello.get("version_info", Dictionary()), warnings)) {
		Dictionary result = unavailable();
		result["status"] = "version_mismatch";
		return result;
	}
	const String marker = state_path("../last-handoff");
	if (FileAccess::exists(marker) && DirAccess::remove_absolute(marker) != OK) {
		return Read::error("store_failed", "could not invalidate cleanup eligibility before revert");
	}
	Dictionary origin = _read_json(state_path("origin.json")).get("files", Dictionary());
	if (!_revert_origin(entry, origin)) { return Read::error("store_failed", "could not retain revert baseline"); }
	entry["operation"] = "revert";
	entry["restore_id"] = id;
	entry["revert_origin"] = origin;
	if (_write_json(state_path("pending-handoff.json"), entry) != OK) {
		return Read::error("store_failed", "could not retain pending revert before sending");
	}
	Dictionary result = _http(bridge, "/v1/handoff/revert", request);
	const String status = result.get("status", "");
	bool already_reverted = status == "already_reverted";
	for (const Dictionary &refusal : Array(result.get("refused", Array()))) {
		already_reverted = already_reverted || refusal.get("reason", "") == Variant("already_reverted");
	}
	if (status.is_empty() || already_reverted) {
		result = _reconcile_pending(entry, _http(bridge, "/v1/handoff/list", Dictionary()), hello, Time::get_singleton()->get_unix_time_from_system());
	} else if (result.get("state", "") == Variant("partially_reverted")) {
		result["status"] = "partially_reverted";
	}
	result["restore_id"] = id;
	_record_result(result, entry);
	Array combined = result.get("warnings", Array());
	combined.append_array(warnings);
	result["warnings"] = combined;
	return public_result(result);
}

Dictionary RAHHandoffTools::_handoff_status(const Dictionary &p_args) {
	const Dictionary connection = RAHMCPServer::query_bridge();
	const Dictionary hello = _hello(connection);
	Dictionary bridge;
	bridge["found"] = !hello.is_empty() && !hello.has("detail") && hello.get("project_id", Variant()) == connection.get("project_id", Variant());
	if (hello.has("detail")) { bridge["detail"] = hello["detail"]; }
	bridge["redot_version"] = hello.get("redot_version", Variant());
	bridge["bridge_version"] = hello.get("bridge_version", Variant());
	bridge["rah_build"] = hello.get("rah_build", false);
	Array warnings;
	bridge["compatible"] = bool(bridge["found"]) && _compatible(Engine::get_singleton()->get_version_info(), hello.get("version_info", Dictionary()), warnings);
	Array handoffs;
	Dictionary reconciliation;
	Dictionary points;
	const Dictionary pending = _read_json(state_path("pending-handoff.json"));
	if (bool(bridge["found"])) {
		points = _http(connection, "/v1/handoff/list", Dictionary());
		if (!pending.is_empty()) {
			reconciliation = _reconcile_pending(pending, points, hello, Time::get_singleton()->get_unix_time_from_system());
			_record_result(reconciliation, pending);
		}
	} else if (!pending.is_empty()) {
		reconciliation = _reconcile_pending(pending, Dictionary(), Dictionary(), Time::get_singleton()->get_unix_time_from_system());
	}
	const Dictionary history = OS::get_singleton()->get_environment("RAH_STATE_DIR").is_empty() ? Dictionary() : _read_json(state_path("handoffs.json"));
	Array ids = history.keys();
	ids.sort();
	for (const String &id : ids) {
		const Dictionary entry = history[id];
		Dictionary item;
		item["restore_id"] = entry.get("restore_id", Variant(id));
		item["time"] = entry.get("time", "");
		item["applied"] = entry.get("applied", Array());
		item["reverted"] = entry.get("reverted", false);
		item["handoff_id"] = entry.get("handoff_id", "");
		item["status"] = entry.get("status", "applied");
		item["state"] = entry.get("state", "complete");
		item["warnings"] = entry.get("warnings", Array());
		item["result"] = entry.get("result", Dictionary());
		handoffs.push_back(item);
	}
	Dictionary result;
	result["bridge"] = bridge;
	result["handoffs"] = handoffs;
	result["restore_points"] = points.get("restore_points", Array());
	if (!reconciliation.is_empty()) { result["reconciliation"] = reconciliation; }
	if (!warnings.is_empty()) { result["warnings"] = warnings; }
	return public_result(result);
}

void RAHHandoffTools::register_tools(RAHRegistry *p_registry) {
	const char *names[] = { "handoff_prepare", "handoff_apply", "handoff_revert", "handoff_status" };
	const char *descriptions[] = { "Review saved workspace changes, bounded text diffs, selected settings and skipped settings since the last handoff.", "Stage saved changes and ask the person's editor bridge to check and apply them with a restore point; inspect warnings, rollback and unknown outcomes.", "Ask the bridge to restore a recorded handoff; refuses files changed since apply.", "Read bridge compatibility and restore points; reconcile this session's pending handoff." };
	const Callable handlers[] = { callable_mp(this, &RAHHandoffTools::_handoff_prepare), callable_mp(this, &RAHHandoffTools::_handoff_apply), callable_mp(this, &RAHHandoffTools::_handoff_revert), callable_mp(this, &RAHHandoffTools::_handoff_status) };
	for (int i = 0; i < 4; i++) {
		Dictionary descriptor, schema, props, annotations;
		schema["type"] = "object";
		if (i == 2) {
			Dictionary field;
			field["type"] = "string";
			props["restore_id"] = field;
			schema["required"] = Array{ "restore_id" };
		}
		schema["properties"] = props;
		descriptor["name"] = names[i];
		descriptor["description"] = descriptions[i];
		descriptor["input_schema"] = schema;
		annotations["readOnlyHint"] = i == 0 || i == 3;
		annotations["destructiveHint"] = i == 1 || i == 2;
		annotations["idempotentHint"] = i == 0 || i == 3;
		annotations["openWorldHint"] = i != 0;
		descriptor["annotations"] = annotations;
		descriptor["contexts"] = Array{ "data", "gpu" };
		if (i != 0) { descriptor["requires"] = Array{ "network", "external_side_effects" }; }
		p_registry->register_core_tool(descriptor, handlers[i]);
	}
}
