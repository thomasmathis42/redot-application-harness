/**************************************************************************/
/*  rah_read_support.cpp                                                  */
/**************************************************************************/
/*  Redot Application Harness (RAH). MIT License. See LICENSE.            */
/**************************************************************************/

#include "rah_read_support.h"

#include "core/config/project_settings.h"
#include "core/io/config_file.h"
#include "core/io/dir_access.h"
#include "core/io/json.h"
#include "core/io/resource.h"
#include "core/io/resource_loader.h"
#include "core/io/resource_uid.h"
#include "core/object/script_language.h"
#include "core/os/os.h"
#include "core/variant/struct.h"
#include "core/variant/variant_parser.h"
#include "scene/resources/packed_scene.h"

#include "modules/modules_enabled.gen.h"
#ifdef MODULE_GDSCRIPT_ENABLED
#include "modules/gdscript/gdscript_tokenizer.h"
#endif

#include <cmath>

// An undo operation can keep a replaced child cached. Conversely a reload
// can give the current child a path without registering it. Follow the
// stored properties of this file only, including shared and cyclic containers.
HashMap<String, Ref<Resource>> RAHReadSupport::embedded_resources(const Ref<Resource> &p_root, bool p_include_unregistered) {
	const String prefix = p_root->get_path() + "::";
	HashMap<String, Ref<Resource>> children;
	HashSet<const void *> seen;
	Vector<Variant> pending;
	auto can_contain_resource = [](Variant::Type p_type) {
		return p_type == Variant::OBJECT || p_type == Variant::ARRAY || p_type == Variant::DICTIONARY || p_type == Variant::STRUCT;
	};
	auto enqueue = [&](const Variant &p_value) {
		if (can_contain_resource(p_value.get_type())) {
			pending.push_back(p_value);
		}
	};
	enqueue(p_root);
	for (int i = 0; i < pending.size(); i++) {
		const Variant value = pending[i];
		if (value.get_type() == Variant::OBJECT) {
			const Ref<Resource> res = value;
			if (res.is_null() || seen.has(res.ptr())) {
				continue;
			}
			seen.insert(res.ptr());
			if (res != p_root) {
				const String path = res->get_path();
				if (path.begins_with(prefix)) {
					children.insert(path, res);
				} else if (p_include_unregistered && path.is_empty()) {
					const String id = res->get_scene_unique_id();
					if (!id.is_empty() && !children.has(prefix + id)) {
						children.insert(prefix + id, res);
					}
				} else {
					continue;
				}
			}
			if (Object::cast_to<Script>(res.ptr())) {
				continue;
			}
			List<PropertyInfo> properties;
			res->get_property_list(&properties);
			for (const PropertyInfo &property : properties) {
				if ((property.usage & PROPERTY_USAGE_STORAGE) && (property.type == Variant::NIL || can_contain_resource(property.type))) {
					enqueue(res->get(property.name));
				}
			}
		} else if (value.get_type() == Variant::ARRAY && !seen.has(Array(value).id())) {
			seen.insert(Array(value).id());
			for (const Variant &item : Array(value)) {
				enqueue(item);
			}
		} else if (value.get_type() == Variant::DICTIONARY && !seen.has(Dictionary(value).id())) {
			const Dictionary dict = value;
			seen.insert(dict.id());
			for (const KeyValue<Variant, Variant> &entry : dict) {
				enqueue(entry.key);
				enqueue(entry.value);
			}
		} else if (value.get_type() == Variant::STRUCT) {
			const Struct fields = value;
			for (int j = 0; j < fields.get_field_count(); j++) {
				enqueue(fields.get_member(j));
			}
		}
	}
	return children;
}

Ref<Resource> RAHReadSupport::subresource(const Ref<Resource> &p_root, const String &p_address) {
	if (p_root.is_null()) {
		return Ref<Resource>();
	}
	if (Object::cast_to<PackedScene>(p_root.ptr())) {
		return ResourceCache::get_ref(p_address);
	}
	const HashMap<String, Ref<Resource>> children = embedded_resources(p_root);
	const Ref<Resource> *child = children.getptr(p_address);
	return child ? *child : Ref<Resource>();
}

String RAHReadSupport::safe_text(const String &p_text) {
	String text = p_text;
	ProjectSettings *ps = ProjectSettings::get_singleton();
	if (ps && !ps->get_resource_path().is_empty()) {
		const String root = ps->get_resource_path();
		text = text.replace(root + "/", "res://").replace(root + "\\", "res://");
	}
	// Diagnostics may quote paths outside the workspace. Do not echo them to clients.
	for (int i = 0; i + 2 < text.length(); i++) {
		const char32_t c = text[i];
		const char32_t previous = i > 0 ? text[i - 1] : 0;
		const bool boundary = !((previous >= 'a' && previous <= 'z') || (previous >= 'A' && previous <= 'Z') || (previous >= '0' && previous <= '9') || previous == '_');
		const bool drive = boundary && ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z')) && text[i + 1] == ':' && (text[i + 2] == '/' || text[i + 2] == '\\');
		const bool network = c == '\\' && text[i + 1] == '\\' && previous != '\\';
		const bool mount = boundary && previous != '/' && previous != ':' && c == '/' && text[i + 1] >= 'a' && text[i + 1] <= 'z' && text[i + 2] == '/';
		if (drive || network || mount) {
			int end = i + 3;
			while (end < text.length() && text[end] != '\n' && text[end] != '\r' && text[end] != '"' && text[end] != '\'' && text[end] != ')' && text[end] != '>') {
				end++;
			}
			text = text.substr(0, i) + "<absolute path>" + text.substr(end);
			i += 14;
		}
	}
	return text;
}

Variant RAHReadSupport::resource_path(const String &p_path) {
	String normalized;
	return !p_path.is_empty() && path(p_path, normalized, true).is_empty() ? Variant(normalized) : Variant();
}

Dictionary RAHReadSupport::Encoder::finish(Dictionary p_result) const {
	if (truncated) {
		p_result[p_result.has("truncated") ? "truncated" : "encoder_truncated"] = true;
	}
	return p_result;
}

Variant RAHReadSupport::Encoder::_encode(const Variant &p_value, int p_depth) {
	const Variant::Type type = p_value.get_type();
	Dictionary result;
	result["type"] = Variant::get_type_name(type);
	if (remaining == 0 || p_depth >= 64) {
		truncated = true;
		result["truncated"] = true;
		return result;
	}
	remaining--;
	if (type == Variant::NIL || type == Variant::BOOL || type == Variant::INT || (type == Variant::FLOAT && std::isfinite(double(p_value)))) {
		return p_value;
	}
	if (type == Variant::STRING || type == Variant::STRING_NAME) {
		return safe_text(String(p_value));
	}
	if (type == Variant::OBJECT) {
		objects++;
		Object *object = p_value;
		if (!object) {
			return Variant();
		}
		Resource *resource = Object::cast_to<Resource>(object);
		result["type"] = resource ? "Resource" : "Object";
		result["class"] = object->get_class();
		if (resource) {
			result["path"] = resource_path(resource->get_path());
		}
		return result;
	}
	if (type == Variant::ARRAY || type == Variant::DICTIONARY) {
		const void *identity = type == Variant::ARRAY ? Array(p_value).id() : Dictionary(p_value).id();
		if (stack.has(identity)) {
			cycles++;
			result["cycle"] = true;
			return result;
		}
		stack.insert(identity);
		if (type == Variant::ARRAY) {
			Array encoded;
			for (const Variant &item : Array(p_value)) {
				if (remaining == 0) {
					// Replace the whole container rather than append unbounded markers.
					truncated = true;
					result["truncated"] = true;
					stack.erase(identity);
					return result;
				}
				encoded.push_back(_encode(item, p_depth + 1));
			}
			stack.erase(identity);
			return encoded;
		}
		const Dictionary dict = p_value;
		if (dict.size() > remaining) {
			remaining = 0;
			truncated = true;
			result["truncated"] = true;
			stack.erase(identity);
			return result;
		}
		Dictionary encoded;
		Array entries;
		bool string_keys = true;
		for (const KeyValue<Variant, Variant> &entry : dict) {
			if (entry.key.get_type() != Variant::STRING && entry.key.get_type() != Variant::STRING_NAME) {
				string_keys = false;
				break;
			}
		}
		const int previous_cycles = cycles;
		const int previous_objects = objects;
		for (const KeyValue<Variant, Variant> &entry : dict) {
			if (remaining == 0) {
				truncated = true;
				result["truncated"] = true;
				stack.erase(identity);
				return result;
			}
			const bool string_key = entry.key.get_type() == Variant::STRING || entry.key.get_type() == Variant::STRING_NAME;
			const Variant key = string_key ? Variant(safe_text(String(entry.key))) : _encode(entry.key, p_depth + 1);
			const Variant value = _encode(entry.value, p_depth + 1);
			if (string_keys) {
				encoded[key] = value;
			} else {
				entries.push_back(Array{ key, value });
			}
		}
		stack.erase(identity);
		if (string_keys) {
			return encoded;
		}
		// Text serialization cannot carry a nested cycle or a truncated subtree.
		if (cycles != previous_cycles) {
			result["cycle"] = true;
			return result;
		}
		if (truncated) {
			result["truncated"] = true;
			return result;
		}
		// Text encoding drops object references. Keep their bounded read
		// descriptors, including objects nested under a non-string key.
		if (objects != previous_objects) {
			// Measure compact JSON one pair at a time, including brackets
			// and separators, without building a second copy of the list.
			int64_t size = 2;
			for (int i = 0; i < entries.size(); i++) {
				size += JSON::stringify(entries[i], "", false).length() + (i > 0 ? 1 : 0);
			}
			if (size > 4096) {
				result["size"] = size;
				result["truncated"] = true;
			} else {
				result["entries"] = entries;
			}
			return result;
		}
	}
	if (type >= Variant::PACKED_BYTE_ARRAY && type <= Variant::PACKED_VECTOR4_ARRAY) {
		Variant packed = p_value;
		const int size = packed.call("size");
		if (size > 256) {
			result["size"] = size;
			result["truncated"] = true;
			return result;
		}
	}
	String text;
	if (type == Variant::FLOAT) {
		const double number = p_value;
		text = std::isnan(number) ? "nan" : number < 0 ? "-inf" : "inf";
	} else {
		VariantWriter::write_to_string(p_value, text);
	}
	if (text.length() > 4096) {
		result["size"] = text.length();
		result["truncated"] = true;
	} else {
		result["text"] = safe_text(text);
	}
	return result;
}

Dictionary RAHReadSupport::error(const String &p_code, const String &p_message, const Dictionary &p_details) {
	Dictionary details = p_details.duplicate();
	details["code"] = p_code;
	// The game agent shares these helpers without an editor registry singleton.
	Dictionary result;
	result["__rah_error"] = true;
	result["message"] = safe_text(p_message);
	result["details"] = details;
	return result;
}

Dictionary RAHReadSupport::path(const String &p_input, String &r_path, bool p_subresource) {
	return _path(p_input, r_path, p_subresource, false);
}

Dictionary RAHReadSupport::_path(const String &p_input, String &r_path, bool p_subresource, bool p_imported) {
	r_path = String();
	if (!p_input.begins_with("res://") || p_input.contains("\\")) {
		return error("bad_path", "path must be a res:// address without backslashes");
	}
	const PackedStringArray address = p_input.split("::");
	if (address.size() > 2 || (address.size() == 2 && (!p_subresource || address[1].is_empty() || address[1].contains("/") || address[1].contains(":")))) {
		return error("bad_path", "path has an invalid sub-resource address");
	}
	PackedStringArray segments;
	for (const String &segment : address[0].trim_prefix("res://").split("/", false)) {
		if (segment == ".." || (segment.to_lower() == ".godot" && !(p_imported && segments.is_empty() && address[0].begins_with("res://.godot/imported/"))) || segment.contains(":") || (segment != "." && (segment.ends_with(".") || segment.ends_with(" ")))) {
			return error("bad_path", "path cannot contain '..', '.godot' or ':' segments");
		}
		if (segment != ".") {
			segments.push_back(segment);
		}
	}
	r_path = "res://" + String("/").join(segments);
	if (address.size() == 2) {
		r_path += "::" + address[1];
	}
	return Dictionary();
}

Dictionary RAHReadSupport::existing_path(const String &p_input, String &r_path, bool p_directory, bool p_subresource) {
	return _existing_path(p_input, r_path, p_directory, p_subresource, false);
}

Dictionary RAHReadSupport::_existing_path(const String &p_input, String &r_path, bool p_directory, bool p_subresource, bool p_imported) {
	Dictionary failure = _path(p_input, r_path, p_subresource, p_imported);
	if (!failure.is_empty()) {
		return failure;
	}
	const String file = r_path.get_slice("::", 0);
	// Refuse links as well as lexical escapes; a res:// spelling must stay in the sandbox.
	Ref<DirAccess> da = DirAccess::create(DirAccess::ACCESS_RESOURCES);
	String current = "res://";
	for (const String &segment : file.trim_prefix("res://").split("/", false)) {
		current = current.path_join(segment);
		if (da->is_link(current)) {
			return error("bad_path", "path cannot traverse a filesystem link: " + file);
		}
	}
	if (p_directory ? !DirAccess::exists(file) : !FileAccess::exists(file)) {
		return error("not_found", String(p_directory ? "dir" : "path") + " not found: " + file);
	}
	return Dictionary();
}

String RAHReadSupport::_dependency_path(const String &p_dependency, const String &p_from) {
	String resolved = p_dependency.get_slice("::", 0);
	if (resolved.begins_with("uid://")) {
		const ResourceUID::ID id = ResourceUID::get_singleton()->text_to_id(resolved);
		resolved = ResourceUID::get_singleton()->has_id(id) ? ResourceUID::get_singleton()->get_id_path(id) : p_dependency.get_slice("::", 2);
	}
	if (!resolved.is_empty() && resolved.is_relative_path() && !resolved.contains("://")) {
		resolved = p_from.get_base_dir().path_join(resolved);
	}
	return resolved;
}

Dictionary RAHReadSupport::_dependency_error(const String &p_dependency, const String &p_from) {
	const String display = p_dependency.is_absolute_path() && !p_dependency.begins_with("res://") && !p_dependency.begins_with("user://") ? String("<absolute path>") : safe_text(p_dependency);
	return error("bad_path", "dependency '" + display + "' referenced by '" + p_from + "' is outside the allowed project paths");
}

Dictionary RAHReadSupport::check_dependencies(const String &p_path) {
	struct Pending {
		String path;
		String from;
		bool imported = false;
	};
	Vector<Pending> pending;
	HashSet<String> seen;
	pending.push_back({ p_path.get_slice("::", 0), p_path.get_slice("::", 0), false });
	for (int index = 0; index < pending.size(); index++) {
		const Pending item = pending[index];
		String checked;
		Dictionary failure = _existing_path(item.path, checked, false, false, item.imported);
		if (!failure.is_empty() && Dictionary(failure["details"])["code"] == Variant("bad_path")) {
			return _dependency_error(item.path, item.from);
		}
		if (seen.has(checked)) {
			continue;
		}
		seen.insert(checked);
		auto add_dependency = [&](const String &p_dependency, const String &p_from, bool p_imported) -> Dictionary {
			const String resolved = _dependency_path(p_dependency, p_from);
			String normalized;
			const Dictionary invalid = _existing_path(resolved, normalized, false, false, p_imported);
			if (!invalid.is_empty() && Dictionary(invalid["details"])["code"] == Variant("bad_path")) {
				return _dependency_error(resolved, p_from);
			}
			pending.push_back({ normalized, p_from, p_imported });
			return Dictionary();
		};
		// ResourceLoader's dependency reader follows remaps internally. Check their
		// files and targets first, without loading resources or executing scripts.
		auto check_sidecars = [&](const String &p_file, bool p_imported) -> Dictionary {
			for (const String &suffix : { String(".remap"), String(".import") }) {
				const String sidecar = p_file + suffix;
				if (!FileAccess::exists(sidecar)) {
					continue;
				}
				String normalized;
				if (!_existing_path(sidecar, normalized, false, false, p_imported).is_empty()) {
					return _dependency_error(sidecar, p_file);
				}
				Ref<ConfigFile> config;
				config.instantiate();
				if (config->load(normalized) != OK) {
					return error("load_failed", "could not read remap metadata for path: " + p_file);
				}
				if (!config->has_section("remap")) {
					continue;
				}
				for (const String &key : config->get_section_keys("remap")) {
					if (key == "path" || key.begins_with("path.")) {
						const Dictionary invalid = add_dependency(config->get_value("remap", key), p_file, suffix == ".import");
						if (!invalid.is_empty()) {
							return invalid;
						}
					}
				}
			}
			return Dictionary();
		};
		failure = check_sidecars(checked, item.imported);
		if (!failure.is_empty()) {
			return failure;
		}
		const Dictionary translations = ProjectSettings::get_singleton()->get_setting("internationalization/locale/translation_remaps", Dictionary());
		for (const String &entry : PackedStringArray(translations.get(checked, PackedStringArray()))) {
			const int split = entry.rfind_char(':');
			if (split < 0) {
				continue;
			}
			const String target = _dependency_path(entry.substr(0, split), checked);
			failure = add_dependency(target, checked, false);
			if (failure.is_empty()) {
				failure = check_sidecars(target, false);
			}
			if (!failure.is_empty()) {
				return failure;
			}
		}
		const String remapped = ResourceLoader::path_remap(checked);
		if (remapped != checked) {
			failure = add_dependency(remapped, checked, false);
			if (!failure.is_empty()) {
				return failure;
			}
			continue;
		}
		if (FileAccess::exists(checked + ".import")) {
			// Include the editor variant selected by the importer metadata as well
			// as the raw path variants checked above. This reads metadata only.
			const String imported = ResourceLoader::import_remap(checked);
			if (!imported.is_empty() && imported != checked) {
				failure = add_dependency(imported, checked, true);
				if (!failure.is_empty()) {
					return failure;
				}
			}
			// Inspect targets directly rather than let the importer recurse into
			// an unchecked target (or a remap cycle).
			continue;
		}
		// A missing source can still have a remap; only skip it after checking
		// sidecars. Leave other missing-file failures to the resource loader.
		if (!FileAccess::exists(checked)) {
			continue;
		}
		List<String> deps;
		ResourceLoader::get_dependencies(checked, &deps);
		for (const String &dep : deps) {
			failure = add_dependency(dep, checked, false);
			if (!failure.is_empty()) {
				return failure;
			}
		}
	}
	return Dictionary();
}

Variant RAHReadSupport::dependency_resource_path(const String &p_dependency, const String &p_from) {
	const String resolved = _dependency_path(p_dependency, p_from);
	return resolved.begins_with("res://") ? resource_path(resolved.simplify_path()) : Variant();
}

PackedStringArray RAHReadSupport::source_literals(const String &p_source, ScriptNames *r_names, bool p_static_only) {
	PackedStringArray paths;
#ifdef MODULE_GDSCRIPT_ENABLED
	using Token = GDScriptTokenizer::Token;
	GDScriptTokenizerText tokenizer;
	tokenizer.set_source_code(p_source);
	tokenizer.set_multiline_mode(true);
	Token previous;
	Token before_previous;
	Token call;
	int depth = 0;
	bool node_path = false;
	bool resource_loader_dot = false;
	bool threaded_request = false;
	const auto is_name_prefix = [](Token::Type p_type) {
		return p_type == Token::PERIOD || p_type == Token::DOLLAR || p_type == Token::PERCENT || p_type == Token::SLASH;
	};
	enum { USES_NONE, USES_ITEM, USES_NAME, USES_AFTER } uses = USES_NONE;
	for (Token token = tokenizer.scan();; token = tokenizer.scan()) {
		// A dotted trait resolves by name in the pinned analyzer, even after a string.
		if (uses == USES_AFTER && previous.type == Token::LITERAL && token.type != Token::PERIOD) {
			paths.push_back(previous.literal);
		}
		if (token.type == Token::TK_EOF) {
			break;
		}
		// Only the first identifier of a chain can name a registered script.
		const bool base_name = previous.type == Token::EXTENDS && !is_name_prefix(before_previous.type);
		const bool trait_name = uses == USES_ITEM || (uses == USES_NAME && before_previous.type == Token::LITERAL);
		if (r_names && (base_name || trait_name) && token.is_identifier()) {
			(base_name ? r_names->bases : r_names->traits).insert(token.get_identifier());
		}
		if (token.type == Token::USES && !is_name_prefix(previous.type)) {
			uses = USES_ITEM;
		} else if (uses == USES_ITEM && token.type == Token::LITERAL && token.literal.get_type() == Variant::STRING) {
			uses = USES_AFTER;
		} else if ((uses == USES_ITEM || uses == USES_NAME) && token.is_identifier()) {
			uses = USES_AFTER;
		} else if (uses == USES_AFTER && token.type == Token::COMMA) {
			uses = USES_ITEM;
		} else if (uses == USES_AFTER && token.type == Token::PERIOD) {
			uses = USES_NAME;
		} else {
			uses = USES_NONE;
		}
		if (previous.type == Token::EXTENDS && token.type == Token::LITERAL && token.literal.get_type() == Variant::STRING) {
			paths.push_back(token.literal);
		}
		if (token.type == Token::PERIOD) {
			resource_loader_dot = previous.type == Token::IDENTIFIER && previous.get_identifier() == SNAME("ResourceLoader") &&
					before_previous.type != Token::PERIOD && !node_path;
		}
		// Distinguish node paths from division and formatting, including continued expressions.
		if (token.type == Token::PARENTHESIS_OPEN || token.type == Token::BRACKET_OPEN || token.type == Token::BRACE_OPEN) {
			depth++;
		} else if (token.type == Token::PARENTHESIS_CLOSE || token.type == Token::BRACKET_CLOSE || token.type == Token::BRACE_CLOSE) {
			depth = MAX(0, depth - 1);
		}
		if (token.type == Token::PERCENT) {
			const Vector<int> &lines = tokenizer.get_continuation_lines();
			const bool new_statement = depth == 0 && previous.end_line < token.start_line && (lines.is_empty() || lines[lines.size() - 1] != token.start_line);
			node_path = new_statement || !previous.can_precede_bin_op();
		} else {
			node_path = token.type == Token::DOLLAR || (node_path && (token.type == Token::SLASH ||
					(is_name_prefix(previous.type) && (token.is_node_name() || token.type == Token::LITERAL))));
		}
		if (token.type == Token::PARENTHESIS_OPEN) {
			threaded_request = resource_loader_dot && before_previous.type == Token::PERIOD &&
					previous.type == Token::IDENTIFIER && previous.get_identifier() == SNAME("load_threaded_request");
		}
		if ((token.type == Token::PARENTHESIS_CLOSE || token.type == Token::COMMA) && before_previous.type == Token::PARENTHESIS_OPEN &&
				previous.type == Token::LITERAL && (previous.literal.get_type() == Variant::STRING || previous.literal.get_type() == Variant::STRING_NAME)) {
			if (call.type == Token::PRELOAD) {
				paths.push_back(previous.literal);
			} else if (!p_static_only && (threaded_request || (call.type == Token::IDENTIFIER && call.get_identifier() == SNAME("load")))) {
				// Runtime loads resolve from the project root.
				const String literal = previous.literal;
				paths.push_back(literal.is_relative_path() && !literal.contains("://") ? "res://" + literal : literal);
			}
		}
		call = before_previous;
		before_previous = previous;
		previous = token;
	}
#endif
	return paths;
}

Dictionary RAHReadSupport::check_source_literals(const String &p_source, const String &p_path) {
	for (const String &literal : source_literals(p_source)) {
		String dependency = _dependency_path(literal, p_path);
		if (literal.is_relative_path() && !literal.contains("://") && !literal.contains("\\")) {
			// Collapse script-relative parent segments. Any leading ".." survives
			// simplification and is rejected by the project path check below.
			dependency = dependency.simplify_path();
		}
		String checked;
		if (!path(dependency, checked).is_empty()) {
			return _dependency_error(dependency, p_path);
		}
		const Dictionary failure = check_dependencies(checked);
		if (!failure.is_empty()) {
			return failure;
		}
	}
	return Dictionary();
}

Array RAHReadSupport::dependencies(const String &p_path) {
	List<String> deps;
	ResourceLoader::get_dependencies(p_path.get_slice("::", 0), &deps);
	PackedStringArray paths;
	for (const String &dep : deps) {
		const String resolved = _dependency_path(dep, p_path);
		const Variant safe = resource_path(resolved);
		if (safe.get_type() == Variant::STRING && !paths.has(safe)) {
			paths.push_back(safe);
		}
	}
	paths.sort();
	Array result;
	for (const String &item : paths) {
		result.push_back(item);
	}
	return result;
}

Variant RAHReadSupport::uid(const String &p_path) {
	const ResourceUID::ID id = ResourceLoader::get_resource_uid(p_path.get_slice("::", 0));
	return id == ResourceUID::INVALID_ID ? Variant() : Variant(ResourceUID::get_singleton()->id_to_text(id));
}

Dictionary RAHReadSupport::page(const Array &p_items, const String &p_key, int p_limit, int p_offset) {
	Dictionary result;
	result[p_key] = p_items.slice(MIN(p_offset, p_items.size()), MIN(int64_t(p_offset) + p_limit, p_items.size()));
	result["total"] = p_items.size();
	result["truncated"] = int64_t(p_offset) + p_limit < p_items.size();
	return result;
}

bool RAHReadSupport::integer(const Dictionary &p_args, const String &p_key, int p_default, int p_min, int p_max, int &r_value) {
	const double value = p_args.get(p_key, p_default);
	if (!std::isfinite(value) || value < p_min || value > p_max || std::floor(value) != value) {
		return false;
	}
	r_value = int(value);
	return true;
}
