/**************************************************************************/
/*  rah_read_tools.cpp                                                    */
/**************************************************************************/
/*  Redot Application Harness (RAH). MIT License. See LICENSE.            */
/**************************************************************************/

#include "rah_read_tools.h"
#include "rah_live.h"

#include "rah_log_capture.h"
#include "rah_read_support.h"
#include "rah_registry.h"
#include "rah_scene_context.h"

#include "core/config/project_settings.h"
#include "core/io/config_file.h"
#include "core/io/dir_access.h"
#include "core/io/resource_loader.h"
#include "core/object/script_language.h"
#include "editor/editor_data.h"
#include "editor/editor_node.h"
#include "editor/file_system/editor_file_system.h"
#include "editor/scene/scene_tree_editor.h"
#include "scene/main/scene_tree.h"
#include "scene/resources/packed_scene.h"
#include "scene/main/window.h"

#include <climits>
#include <initializer_list>

using Read = RAHReadSupport;

namespace {

Dictionary field(const String &p_type, const Variant &p_default, const String &p_description) {
	Dictionary result;
	result["type"] = p_type;
	result["default"] = p_default;
	result["description"] = p_description;
	if (p_type == "array") {
		Dictionary items;
		items["type"] = "string";
		result["items"] = items;
	}
	return result;
}

void register_read(RAHRegistry *p_registry, const String &p_name, const String &p_description, const Dictionary &p_properties, const Array &p_required, const Callable &p_handler) {
	Dictionary descriptor;
	descriptor["name"] = p_name;
	descriptor["description"] = p_description;
	Dictionary schema;
	schema["type"] = "object";
	schema["properties"] = p_properties;
	schema["required"] = p_required;
	descriptor["input_schema"] = schema;
	Dictionary annotations;
	annotations["readOnlyHint"] = true;
	annotations["destructiveHint"] = false;
	annotations["idempotentHint"] = p_name != "log_mark";
	annotations["openWorldHint"] = false;
	descriptor["annotations"] = annotations;
	descriptor["contexts"] = RAHLive::contexts(p_name);
	p_registry->register_core_tool(descriptor, p_handler);
}

bool pagination(const Dictionary &p_args, int p_default, int p_max, int &r_limit, int &r_offset) {
	return Read::integer(p_args, "limit", p_default, 1, p_max, r_limit) && Read::integer(p_args, "offset", 0, 0, INT_MAX, r_offset);
}

bool hidden_path(const String &p_path) {
	for (const String &segment : p_path.trim_prefix("res://").split("/", false)) {
		if (segment.begins_with(".")) {
			return true;
		}
	}
	return false;
}

void collect_files(EditorFileSystemDirectory *p_dir, PackedStringArray &r_paths, bool p_recursive = true) {
	for (int i = 0; i < p_dir->get_file_count(); i++) {
		const String path = p_dir->get_file_path(i);
		if (!hidden_path(path)) {
			r_paths.push_back(path);
		}
	}
	if (p_recursive) {
		for (int i = 0; i < p_dir->get_subdir_count(); i++) {
			EditorFileSystemDirectory *dir = p_dir->get_subdir(i);
			if (!hidden_path(dir->get_path())) {
				collect_files(dir, r_paths);
			}
		}
	}
}

String node_path(const NodePath &p_path) {
	const String path = String(p_path).trim_prefix("./");
	return path.is_empty() ? String(".") : path;
}

bool in_subtree(const String &p_path, const String &p_root) {
	return p_root == "." || p_path == p_root || p_path.begins_with(p_root + "/");
}

Dictionary subtree_argument(const Dictionary &p_args, String &r_node) {
	r_node = p_args.get("node", ".");
	if (r_node.is_empty()) {
		r_node = ".";
	}
	const NodePath path(r_node);
	if (path.is_absolute() || path.get_subname_count() || r_node.contains("\\")) {
		return Read::error("bad_argument", "node must be a relative node path inside the scene");
	}
	for (const String &part : r_node.split("/")) {
		if (part == "..") {
			return Read::error("bad_argument", "node cannot contain '..'");
		}
	}
	r_node = node_path(path.simplified());
	return Dictionary();
}

String root_type(Ref<SceneState> p_state) {
	for (int i = 0; i < 64 && p_state.is_valid() && p_state->get_node_count(); i++) {
		const String type = p_state->get_node_type(0);
		if (!type.is_empty()) {
			return type;
		}
		const Ref<PackedScene> instance = p_state->get_node_instance(0);
		p_state = instance.is_valid() ? instance->get_state() : p_state->get_base_scene_state();
	}
	return String();
}

Dictionary stored_properties(const Ref<Resource> &p_resource, Read::Encoder &r_encoder) {
	Dictionary result;
	List<PropertyInfo> properties;
	p_resource->get_property_list(&properties);
	for (const PropertyInfo &property : properties) {
		if ((property.usage & PROPERTY_USAGE_STORAGE) && !String(property.name).begins_with("resource_") && property.name != SNAME("script")) {
			result[property.name] = r_encoder.encode(p_resource->get(property.name));
		}
	}
	return result;
}

void collect_subresources(const Variant &p_value, const Ref<Resource> &p_root, int p_depth, int p_max_depth, HashSet<ObjectID> &r_seen, HashSet<const void *> &r_containers, int &r_remaining, Read::Encoder &r_encoder, Array &r_result, int p_container_depth = 0) {
	if (r_remaining == 0 || p_container_depth >= 64) {
		r_encoder.mark_truncated();
		return;
	}
	r_remaining--;
	if (p_depth > p_max_depth) {
		return;
	}
	if (p_value.get_type() == Variant::OBJECT) {
		const Ref<Resource> resource = p_value;
		if (resource.is_null() || !resource->is_built_in() || r_seen.has(resource->get_instance_id())) {
			return;
		}
		r_seen.insert(resource->get_instance_id());
		if (resource != p_root) {
			Dictionary item;
			item["address"] = Read::resource_path(resource->get_path());
			item["class"] = resource->get_class();
			item["properties"] = stored_properties(resource, r_encoder);
			r_result.push_back(item);
		}
		List<PropertyInfo> properties;
		resource->get_property_list(&properties);
		for (const PropertyInfo &property : properties) {
			if ((property.usage & PROPERTY_USAGE_STORAGE) && property.name != SNAME("script")) {
				collect_subresources(resource->get(property.name), p_root, p_depth + 1, p_max_depth, r_seen, r_containers, r_remaining, r_encoder, r_result);
			}
		}
	} else if (p_value.get_type() == Variant::ARRAY) {
		if (r_containers.has(Array(p_value).id())) {
			return;
		}
		r_containers.insert(Array(p_value).id());
		for (const Variant &item : Array(p_value)) {
			collect_subresources(item, p_root, p_depth, p_max_depth, r_seen, r_containers, r_remaining, r_encoder, r_result, p_container_depth + 1);
			if (r_remaining == 0) {
				break;
			}
		}
	} else if (p_value.get_type() == Variant::DICTIONARY) {
		const Dictionary dict = p_value;
		if (r_containers.has(dict.id())) {
			return;
		}
		r_containers.insert(dict.id());
		for (const KeyValue<Variant, Variant> &entry : dict) {
			collect_subresources(entry.value, p_root, p_depth, p_max_depth, r_seen, r_containers, r_remaining, r_encoder, r_result, p_container_depth + 1);
			if (r_remaining == 0) {
				break;
			}
		}
	}
}

ScriptLanguage *language_for(const String &p_path) {
	for (int i = 0; i < ScriptServer::get_language_count(); i++) {
		ScriptLanguage *language = ScriptServer::get_language(i);
		List<String> extensions;
		language->get_recognized_extensions(&extensions);
		if (extensions.find(p_path.get_extension().to_lower())) {
			return language;
		}
	}
	return nullptr;
}

void configuration_warnings(Node *p_node, Node *p_scene_root, Array &r_result) {
	PackedStringArray warnings = SceneTreeEditor::get_node_configuration_warnings(p_node, p_node == p_scene_root);
	if (!warnings.is_empty()) {
		Dictionary item;
		item["path"] = node_path(p_scene_root->get_path_to(p_node));
		item["type"] = p_node->get_class();
		Array messages;
		for (const String &warning : warnings) {
			messages.push_back(Read::safe_text(warning));
		}
		item["warnings"] = messages;
		r_result.push_back(item);
	}
	for (int i = 0; i < p_node->get_child_count(); i++) {
		configuration_warnings(p_node->get_child(i), p_scene_root, r_result);
	}
}

} // namespace

Dictionary RAHReadTools::_project_info(const Dictionary &p_args) {
	Read::Encoder encoder;
	EditorFileSystem *efs = EditorFileSystem::get_singleton();
	if (!efs || !efs->get_filesystem() || efs->is_scanning()) {
		return Read::error("not_ready", "project_info requires the editor filesystem scan to finish");
	}
	ProjectSettings *ps = ProjectSettings::get_singleton();
	Dictionary result;
	result["name"] = encoder.encode(ps->get_setting("application/config/name", ""));
	result["description"] = encoder.encode(ps->get_setting("application/config/description", ""));
	result["version"] = encoder.encode(ps->get_setting("application/config/version", ""));
	result["main_scene"] = Read::resource_path(ResourceUID::ensure_path(ps->get_setting("application/run/main_scene", "")));
	Array features;
	for (const String &feature : PackedStringArray(ps->get_setting("application/config/features", PackedStringArray()))) {
		features.push_back(feature);
	}
	result["features"] = features;
	result["renderer"] = encoder.encode(GLOBAL_GET("rendering/renderer/rendering_method"));
	Array autoloads;
	PackedStringArray names;
	for (const KeyValue<StringName, ProjectSettings::AutoloadInfo> &entry : ps->get_autoload_list()) {
		names.push_back(entry.key);
	}
	names.sort();
	for (const String &name : names) {
		const ProjectSettings::AutoloadInfo info = ps->get_autoload(name);
		Dictionary entry;
		entry["name"] = name;
		entry["path"] = Read::resource_path(info.path);
		entry["singleton"] = info.is_singleton;
		autoloads.push_back(entry);
	}
	result["autoloads"] = autoloads;
	Array plugins;
	for (const String &plugin : PackedStringArray(ps->get_setting("editor_plugins/enabled", PackedStringArray()))) {
		const Variant path = Read::resource_path(plugin);
		if (path.get_type() == Variant::STRING) {
			plugins.push_back(path);
		}
	}
	result["plugins_enabled"] = plugins;
	List<PropertyInfo> properties;
	ps->get_property_list(&properties);
	PackedStringArray actions;
	List<String> presets = ps->get_input_presets();
	for (const PropertyInfo &property : properties) {
		const String key = property.name;
		if (key.begins_with("input/") && (!presets.find(key) || ps->get(key) != ps->property_get_revert(key))) {
			actions.push_back(key.trim_prefix("input/"));
		}
	}
	actions.sort();
	Array action_array;
	for (const String &action : actions) {
		action_array.push_back(action);
	}
	result["input_actions"] = action_array;
	Dictionary counts;
	counts["scenes"] = 0;
	counts["scripts"] = 0;
	counts["resources"] = 0;
	counts["other"] = 0;
	PackedStringArray paths;
	collect_files(efs->get_filesystem(), paths);
	for (const String &path : paths) {
		const String type = efs->get_file_type(path);
		const String bucket = type == "PackedScene" ? "scenes" : ClassDB::is_parent_class(type, "Script") ? "scripts" : ClassDB::is_parent_class(type, "Resource") ? "resources" : "other";
		counts[bucket] = int(counts[bucket]) + 1;
	}
	result["counts"] = counts;
	return encoder.finish(result);
}

Dictionary RAHReadTools::_settings_get(const Dictionary &p_args) {
	Read::Encoder encoder;
	if (p_args.has("keys") == p_args.has("prefix") || (p_args.has("keys") && p_args.has("changed_only"))) {
		return Read::error("bad_argument", "settings_get takes exactly one of keys or prefix; changed_only is only valid with prefix");
	}
	int limit, offset;
	if (!pagination(p_args, 200, 1000, limit, offset)) {
		return Read::error("bad_argument", "limit must be 1..1000 and offset must be nonnegative");
	}
	ProjectSettings *ps = ProjectSettings::get_singleton();
	Array keys;
	Array unknown;
	if (p_args.has("keys")) {
		keys = p_args["keys"];
	} else {
		List<PropertyInfo> properties;
		ps->get_property_list(&properties);
		PackedStringArray sorted;
		const String prefix = p_args["prefix"];
		for (const PropertyInfo &property : properties) {
			if (String(property.name).begins_with(prefix) && ps->has_setting(property.name)) {
				sorted.push_back(property.name);
			}
		}
		sorted.sort();
		for (const String &key : sorted) {
			keys.push_back(key);
		}
	}
	Array settings;
	for (const String &key : keys) {
		if (!ps->has_setting(key)) {
			unknown.push_back(Read::safe_text(key));
			continue;
		}
		const Variant value = ps->get(key);
		const Variant initial = ps->property_can_revert(key) ? ps->property_get_revert(key) : Variant();
		const bool changed = value != initial;
		if (p_args.has("prefix") && bool(p_args.get("changed_only", true)) && !changed) {
			continue;
		}
		Dictionary setting;
		setting["key"] = Read::safe_text(key);
		setting["value"] = encoder.encode(value);
		setting["type"] = Variant::get_type_name(value.get_type());
		setting["changed"] = changed;
		setting["default"] = encoder.encode(initial);
		settings.push_back(setting);
	}
	Dictionary result = Read::page(settings, "settings", limit, offset);
	result["unknown_keys"] = unknown;
	return encoder.finish(result);
}

Dictionary RAHReadTools::_file_list(const Dictionary &p_args) {
	int limit, offset;
	if (!pagination(p_args, 500, 5000, limit, offset)) {
		return Read::error("bad_argument", "limit must be 1..5000 and offset must be nonnegative");
	}
	String path;
	Dictionary failure = Read::existing_path(p_args.get("dir", "res://"), path, true);
	if (!failure.is_empty()) {
		return failure;
	}
	EditorFileSystem *efs = EditorFileSystem::get_singleton();
	if (!efs || efs->is_scanning()) {
		return Read::error("not_ready", "file_list requires the editor filesystem scan to finish");
	}
	EditorFileSystemDirectory *dir = efs->get_filesystem_path(path);
	if (!dir || hidden_path(path)) {
		return Read::error("not_found", "dir is not visible in the editor filesystem: " + path);
	}
	PackedStringArray paths;
	collect_files(dir, paths, p_args.get("recursive", true));
	// EditorFileSystem excludes the project settings file from its resource index.
	if (path == "res://" && FileAccess::exists("res://project.godot")) {
		paths.push_back("res://project.godot");
	}
	paths.sort();
	Array files;
	const String pattern = p_args.get("pattern", "*");
	const String filter_type = p_args.get("type", "");
	for (const String &file : paths) {
		const String type = file == "res://project.godot" ? String("ProjectSettings") : efs->get_file_type(file);
		if (!file.get_file().match(pattern) || (!filter_type.is_empty() && type != filter_type && !ClassDB::is_parent_class(type, filter_type))) {
			continue;
		}
		String checked;
		if (!Read::existing_path(file, checked).is_empty()) {
			continue;
		}
		int index = -1;
		EditorFileSystemDirectory *parent = efs->find_file(file, &index);
		const bool imported = FileAccess::exists(file + ".import");
		Dictionary entry;
		entry["path"] = file;
		entry["type"] = type;
		entry["uid"] = Read::uid(file);
		entry["imported"] = imported;
		entry["import_valid"] = imported && parent && index >= 0 ? Variant(parent->get_file_import_is_valid(index)) : Variant();
		files.push_back(entry);
	}
	return Read::page(files, "files", limit, offset);
}

Dictionary RAHReadTools::_scene_read(const Dictionary &p_args) {
	Read::Encoder encoder;
	String path;
	Dictionary failure = Read::existing_path(p_args["path"], path);
	if (!failure.is_empty()) {
		return failure;
	}
	if (path.get_extension().to_lower() != "tscn" && path.get_extension().to_lower() != "scn") {
		return Read::error("bad_argument", "path must name a .tscn or .scn scene: " + path);
	}
	String subtree;
	failure = subtree_argument(p_args, subtree);
	if (!failure.is_empty()) {
		return failure;
	}
	int max_depth;
	if (!Read::integer(p_args, "max_depth", -1, -1, INT_MAX, max_depth)) {
		return Read::error("bad_argument", "max_depth must be -1 or nonnegative");
	}
	Ref<PackedScene> scene;
	if (RAHLive::in_live_call()) {
		// Live mode takes the scene the editor already holds from its resource cache: no dependency walk and no load.
		Ref<Resource> cached;
		failure = RAHLive::cached_resource(path, cached);
		if (!failure.is_empty()) {
			return failure;
		}
		scene = Ref<PackedScene>(Object::cast_to<PackedScene>(cached.ptr()));
	} else {
		failure = Read::check_dependencies(path);
		if (!failure.is_empty()) {
			return failure;
		}
		scene = RAHSceneContext::load(path, "PackedScene");
	}
	if (scene.is_null()) {
		return Read::error("load_failed", "could not load scene path: " + path);
	}
	const Ref<SceneState> state = scene->get_state();
	Dictionary result;
	result["path"] = path;
	result["uid"] = Read::uid(path);
	result["root_type"] = root_type(state);
	const Ref<SceneState> base = state->get_base_scene_state();
	result["base_scene"] = base.is_valid() ? Read::resource_path(base->get_path()) : Variant();
	Array nodes;
	bool found = false;
	for (int i = 0; i < state->get_node_count(); i++) {
		const String np = node_path(state->get_node_path(i));
		found = found || np == subtree;
		if (!in_subtree(np, subtree)) {
			continue;
		}
		const int depth = np == subtree ? 0 : (subtree == "." ? np.get_slice_count("/") : np.get_slice_count("/") - subtree.get_slice_count("/"));
		if (max_depth >= 0 && depth > max_depth) {
			continue;
		}
		Dictionary node;
		node["path"] = np;
		node["name"] = String(state->get_node_name(i));
		String type = state->get_node_type(i);
		const Ref<PackedScene> instance = state->get_node_instance(i);
		const bool placeholder = state->is_node_instance_placeholder(i);
		const String instance_path = placeholder ? state->get_node_instance_placeholder(i) : instance.is_valid() ? instance->get_path() : String();
		if (type.is_empty() && instance.is_valid()) {
			type = root_type(instance->get_state());
		}
		node["type"] = type;
		node["parent"] = np == "." ? Variant() : Variant(node_path(state->get_node_path(i, true)));
		node["instance"] = Read::resource_path(instance_path);
		node["placeholder"] = placeholder;
		node["script"] = Variant();
		node["unique_name"] = false;
		Array groups;
		for (const StringName &group : state->get_node_groups(i)) {
			groups.push_back(Read::safe_text(String(group)));
		}
		node["groups"] = groups;
		Dictionary properties;
		for (int j = 0; j < state->get_node_property_count(i); j++) {
			const StringName name = state->get_node_property_name(i, j);
			const Variant value = state->get_node_property_value(i, j);
			if (name == SNAME("script")) {
				const Ref<Resource> script_ref = value;
				node["script"] = script_ref.is_valid() ? Read::resource_path(script_ref->get_path()) : Variant();
			} else if (name == SNAME("unique_name_in_owner")) {
				node["unique_name"] = bool(value);
			}
			properties[name] = encoder.encode(value);
		}
		if (bool(p_args.get("properties", true))) {
			node["properties"] = properties;
		}
		nodes.push_back(node);
	}
	if (!found) {
		return Read::error("not_found", "node '" + subtree + "' is not stored in scene path: " + path);
	}
	result["nodes"] = nodes;
	Array connection_array;
	for (int i = 0; i < state->get_connection_count(); i++) {
		const String from = node_path(state->get_connection_source(i));
		if (!in_subtree(from, subtree)) {
			continue;
		}
		Dictionary connection;
		connection["signal"] = String(state->get_connection_signal(i));
		connection["from"] = from;
		connection["to"] = node_path(state->get_connection_target(i));
		connection["method"] = String(state->get_connection_method(i));
		connection["flags"] = state->get_connection_flags(i);
		connection["binds"] = encoder.encode(state->get_connection_binds(i));
		connection_array.push_back(connection);
	}
	result["connections"] = connection_array;
	Array editable;
	for (const NodePath &np : state->get_editable_instances()) {
		editable.push_back(node_path(np));
	}
	result["editable_instances"] = editable;
	result["dependencies"] = RAHLive::in_live_call() ? RAHLive::indexed_dependencies(path, state) : Read::dependencies(path);
	return encoder.finish(result);
}

Dictionary RAHReadTools::_resource_read(const Dictionary &p_args) {
	Read::Encoder encoder;
	String path;
	Dictionary failure = Read::existing_path(p_args["path"], path, false, true);
	if (!failure.is_empty()) {
		return failure;
	}
	int max_depth;
	if (!Read::integer(p_args, "max_depth", 2, 0, 64, max_depth)) {
		return Read::error("bad_argument", "max_depth must be 0..64");
	}
	failure = Read::check_dependencies(path);
	if (!failure.is_empty()) {
		return failure;
	}
	const Ref<Resource> base_resource = RAHSceneContext::load(path.get_slice("::", 0));
	const Ref<Resource> resource = path.contains("::") ? Read::subresource(base_resource, path) : base_resource;
	if (resource.is_null()) {
		return Read::error(base_resource.is_valid() ? "not_found" : "load_failed", "could not load resource path: " + path);
	}
	Dictionary result;
	result["path"] = path;
	result["uid"] = Read::uid(path);
	result["class"] = resource->get_class();
	const Ref<Script> script_ref = resource->get_script();
	result["script"] = script_ref.is_valid() ? Read::resource_path(script_ref->get_path()) : Variant();
	result["script_class"] = script_ref.is_valid() && script_ref->get_global_name() != StringName() ? Variant(String(script_ref->get_global_name())) : Variant();
	result["properties"] = stored_properties(resource, encoder);
	Array subresources;
	if (bool(p_args.get("subresources", true)) && max_depth > 0) {
		HashSet<ObjectID> seen;
		HashSet<const void *> containers;
		int remaining = 20000;
		// External roots still contain built-in children; begin with their stored fields.
		seen.insert(resource->get_instance_id());
		List<PropertyInfo> properties;
		resource->get_property_list(&properties);
		for (const PropertyInfo &property : properties) {
			if ((property.usage & PROPERTY_USAGE_STORAGE) && property.name != SNAME("script")) {
				collect_subresources(resource->get(property.name), resource, 1, max_depth, seen, containers, remaining, encoder, subresources);
			}
		}
		const Ref<PackedScene> scene = resource;
		if (scene.is_valid()) {
			for (const Ref<Resource> &sub : scene->get_state()->get_sub_resources()) {
				collect_subresources(sub, resource, 1, max_depth, seen, containers, remaining, encoder, subresources);
			}
		}
	}
	result["subresources"] = subresources;
	result["dependencies"] = Read::dependencies(path);
	result["import"] = Variant();
	const String import_path = path.get_slice("::", 0) + ".import";
	if (FileAccess::exists(import_path)) {
		String checked_import;
		failure = Read::existing_path(import_path, checked_import);
		if (!failure.is_empty()) {
			return failure;
		}
		Ref<ConfigFile> config;
		config.instantiate();
		if (config->load(checked_import) != OK) {
			return Read::error("load_failed", "could not read import metadata for path: " + path);
		}
		Dictionary imported;
		imported["importer"] = encoder.encode(config->get_value("remap", "importer", ""));
		imported["type"] = encoder.encode(config->get_value("remap", "type", ""));
		Dictionary params;
		if (config->has_section("params")) {
			const PackedStringArray keys = config->get_section_keys("params");
			for (const String &key : keys) {
				params[key] = encoder.encode(config->get_value("params", key));
			}
		}
		imported["params"] = params;
		result["import"] = imported;
	}
	return encoder.finish(result);
}

Dictionary RAHReadTools::_script_validate(const Dictionary &p_args) {
	if (int(p_args.has("path")) + int(p_args.has("paths")) + int(p_args.has("dir")) != 1 || (p_args.has("source") && !p_args.has("path"))) {
		return Read::error("bad_argument", "script_validate takes exactly one of path, paths or dir; source is only valid with path");
	}
	Array requested;
	if (p_args.has("dir")) {
		String dir;
		Dictionary failure = Read::existing_path(p_args["dir"], dir, true);
		if (!failure.is_empty()) {
			return failure;
		}
		EditorFileSystem *efs = EditorFileSystem::get_singleton();
		if (!efs || efs->is_scanning()) {
			return Read::error("not_ready", "dir requires the editor filesystem scan to finish");
		}
		EditorFileSystemDirectory *directory = efs->get_filesystem_path(dir);
		if (!directory || hidden_path(dir)) {
			return Read::error("not_found", "dir is not visible in the editor filesystem: " + dir);
		}
		PackedStringArray paths;
		collect_files(directory, paths);
		paths.sort();
		for (const String &path : paths) {
			if (language_for(path)) {
				requested.push_back(path);
			}
		}
	} else {
		requested = p_args.has("path") ? Array{ p_args["path"] } : Array(p_args["paths"]);
		if (requested.size() > 200) {
			return Read::error("bad_argument", "paths accepts at most 200 scripts");
		}
	}
	Array paths;
	for (const String &input : requested) {
		String path;
		Dictionary failure = Read::existing_path(input, path);
		if (!failure.is_empty()) {
			return failure;
		}
		if (!language_for(path)) {
			return Read::error("unsupported", "no script language recognizes path: " + path);
		}
		paths.push_back(path);
	}
	Array scripts;
	int invalid = 0;
	for (const String &path : paths) {
		ScriptLanguage *language = language_for(path);
		String source;
		if (p_args.has("source")) {
			source = p_args["source"];
		} else {
			const Ref<FileAccess> file = FileAccess::open(path, FileAccess::READ);
			if (file.is_null()) {
				return Read::error("load_failed", "could not read script path: " + path);
			}
			source = file->get_as_text();
		}
		const Dictionary failure = Read::check_source_literals(source, path);
		if (!failure.is_empty()) {
			return failure;
		}
		List<String> functions;
		List<ScriptLanguage::ScriptError> errors;
		List<ScriptLanguage::Warning> warnings;
		const bool valid = language->validate(source, path, bool(p_args.get("functions", false)) ? &functions : nullptr, &errors, &warnings);
		Dictionary script_result;
		script_result["path"] = path;
		script_result["sha256"] = FileAccess::get_sha256(path);
		script_result["language"] = language->get_name();
		script_result["valid"] = valid;
		Array error_array;
		for (const ScriptLanguage::ScriptError &error : errors) {
			Dictionary item;
			item["line"] = error.line;
			item["column"] = error.column;
			item["message"] = Read::safe_text(error.message);
			item["path"] = Read::resource_path(error.path);
			error_array.push_back(item);
			if (!error.related_error.message.is_empty()) {
				Dictionary related;
				related["line"] = error.related_error.line;
				related["column"] = error.related_error.column;
				related["message"] = Read::safe_text(error.related_error.message);
				related["path"] = Read::resource_path(error.related_error.path);
				error_array.push_back(related);
			}
		}
		script_result["errors"] = error_array;
		Array warning_array;
		for (const ScriptLanguage::Warning &warning : warnings) {
			Dictionary item;
			item["line"] = warning.start_line;
			item["end_line"] = warning.end_line;
			item["code"] = warning.code;
			item["name"] = warning.string_code;
			item["message"] = Read::safe_text(warning.message);
			warning_array.push_back(item);
		}
		script_result["warnings"] = warning_array;
		Array function_array;
		for (const String &function : functions) {
			function_array.push_back(function);
		}
		script_result["functions"] = function_array;
		scripts.push_back(script_result);
		invalid += !valid;
	}
	Dictionary result;
	result["scripts"] = scripts;
	result["total"] = scripts.size();
	result["invalid"] = invalid;
	return result;
}

Dictionary RAHReadTools::_config_warnings(const Dictionary &p_args) {
	String path;
	Dictionary failure = Read::existing_path(p_args["path"], path);
	if (!failure.is_empty()) {
		return failure;
	}
	String subtree;
	failure = subtree_argument(p_args, subtree);
	if (!failure.is_empty()) {
		return failure;
	}
	failure = Read::check_dependencies(path);
	if (!failure.is_empty()) {
		return failure;
	}
	EditorNode *editor = EditorNode::get_singleton();
	SceneTree *tree = SceneTree::get_singleton();
	if (!editor || !tree) {
		return Read::error("not_ready", "config_warnings requires the editor scene tree");
	}
	EditorData &data = EditorNode::get_editor_data();
	const int open_scene = data.get_edited_scene_from_path(path);
	Node *root = open_scene >= 0 ? data.get_edited_scene_root(open_scene) : nullptr;
	Node *holder = nullptr;
	if (!root) {
		const Ref<PackedScene> scene = RAHSceneContext::load(path, "PackedScene");
		if (scene.is_null()) {
			return Read::error("load_failed", "could not load scene path: " + path);
		}
		root = scene->instantiate(PackedScene::GEN_EDIT_STATE_INSTANCE);
		if (!root) {
			return Read::error("load_failed", "could not instantiate scene path: " + path);
		}
		holder = memnew(Node);
		holder->set_name("RAHConfigurationWarnings");
		// Keep the inspected scene outside the edited scene, with editor ownership intact.
		tree->get_root()->add_child(holder);
		holder->add_child(root);
	}
	Node *node = root->get_node_or_null(NodePath(subtree));
	Array nodes;
	if (node) {
		configuration_warnings(node, root, nodes);
	}
	if (holder) {
		holder->get_parent()->remove_child(holder);
		memdelete(holder);
	}
	if (!node) {
		return Read::error("not_found", "node '" + subtree + "' not found in scene path: " + path);
	}
	Dictionary result;
	result["path"] = path;
	result["nodes"] = nodes;
	result["total"] = nodes.size();
	return result;
}

Dictionary RAHReadTools::_log_read(const Dictionary &p_args) {
	int limit;
	const double since = p_args.get("since", 0);
	if (!Read::integer(p_args, "limit", 200, 1, 2000, limit) || since < 0 || since > 9007199254740991.0) {
		return Read::error("bad_argument", "since must be a nonnegative safe sequence number and limit must be 1..2000");
	}
	RAHLogCapture *capture = RAHLogCapture::get_singleton();
	return capture ? capture->read(int64_t(since), p_args.get("errors_only", false), limit) : Read::error("not_ready", "log capture is unavailable");
}

Dictionary RAHReadTools::_log_mark(const Dictionary &p_args) {
	RAHLogCapture *capture = RAHLogCapture::get_singleton();
	if (!capture) {
		return Read::error("not_ready", "log capture is unavailable");
	}
	Dictionary result;
	result["seq"] = capture->mark(p_args.get("label", ""));
	return result;
}

void RAHReadTools::register_tools(RAHRegistry *p_registry) {
	_load_docs();
	Dictionary props;
	register_read(p_registry, "project_info", "Describe the project, autoloads, enabled plugins, project-defined input actions and editor filesystem counts.", props, Array(), callable_mp(this, &RAHReadTools::_project_info));
	props["keys"] = field("array", Array(), "Setting keys; exactly one of keys or prefix is required.");
	props["prefix"] = field("string", "", "Setting prefix; exactly one of keys or prefix is required.");
	props["changed_only"] = field("boolean", true, "Only settings different from their revert defaults; only with prefix.");
	props["limit"] = field("integer", 200, "Page size, 1..1000.");
	props["offset"] = field("integer", 0, "Nonnegative page offset.");
	register_read(p_registry, "settings_get", "Read project settings and their encoded defaults; unknown named keys are returned separately.", props, Array(), callable_mp(this, &RAHReadTools::_settings_get));
	props.clear();
	props["class"] = field("string", "", "Native or global script class; exactly one of class or search.");
	props["search"] = field("string", "", "Case-insensitive class-name substring; exactly one of class or search.");
	props["members"] = field("array", Array(), "Member names to include; empty means all.");
	props["include_inherited"] = field("boolean", false, "Include inherited members.");
	props["limit"] = field("integer", 50, "Search result limit, 1..1000; only with search.");
	register_read(p_registry, "class_docs", "Read class reference from this build's documentation and ClassDB without waiting for editor documentation generation.", props, Array(), callable_mp(this, &RAHReadTools::_class_docs));
	props.clear();
	props["dir"] = field("string", "res://", "Existing res:// folder; hidden folders are excluded.");
	props["recursive"] = field("boolean", true, "Include subfolders.");
	props["pattern"] = field("string", "*", "Glob matched against the file name.");
	props["type"] = field("string", "", "Resource class filter, including subclasses; empty means any.");
	props["limit"] = field("integer", 500, "Page size, 1..5000.");
	props["offset"] = field("integer", 0, "Nonnegative page offset.");
	register_read(p_registry, "file_list", "List indexed project files, sorted by res:// path, with types, UIDs and import status.", props, Array(), callable_mp(this, &RAHReadTools::_file_list));
	props.clear();
	props["path"] = field("string", "", "Existing res:// .tscn or .scn scene.");
	props["node"] = field("string", ".", "Relative node path selecting a stored subtree; root is '.'.");
	props["max_depth"] = field("integer", -1, "Maximum subtree depth; -1 means unlimited.");
	props["properties"] = field("boolean", true, "Include stored values only: instance and inherited node properties are overrides.");
	register_read(p_registry, "scene_read", "Read PackedScene SceneState without instantiation. Properties are stored values only; on instanced or inherited nodes they are overrides.", props, Array{ "path" }, callable_mp(this, &RAHReadTools::_scene_read));
	props.clear();
	props["path"] = field("string", "", "Existing res:// resource or res://file::sub-resource-id.");
	props["subresources"] = field("boolean", true, "Include nested built-in resources.");
	props["max_depth"] = field("integer", 2, "Sub-resource nesting depth, 0..64.");
	register_read(p_registry, "resource_read", "Read cached resource storage properties, dependencies and import metadata. Reading properties runs the project's @tool scripts as in the editor; their side effects stay in the sandbox workspace. RAH itself does not write the resource.", props, Array{ "path" }, callable_mp(this, &RAHReadTools::_resource_read));
	props.clear();
	props["path"] = field("string", "", "One script res:// path; exactly one of path, paths or dir.");
	props["paths"] = field("array", Array(), "Up to 200 script paths; exactly one of path, paths or dir.");
	props["dir"] = field("string", "", "Existing res:// folder; validate all scripts below it.");
	props["source"] = field("string", "", "Validate this text as path, without writing it; only with path.");
	props["functions"] = field("boolean", false, "Include the language validator's function list.");
	register_read(p_registry, "script_validate", "Validate scripts through their language, returning structured errors and project-configured warnings. Optional source text is never written. Checks literal paths in extends, uses, preload and load against project path rules.", props, Array(), callable_mp(this, &RAHReadTools::_script_validate));
	props.clear();
	props["path"] = field("string", "", "Existing res:// scene.");
	props["node"] = field("string", ".", "Relative subtree path; root is '.'.");
	register_read(p_registry, "config_warnings", "Read editor configuration warnings. Uses an open scene or instantiates a temporary editor instance outside the edited scene. The project's @tool scripts run as in the editor; their side effects stay in the sandbox workspace. RAH itself does not write the scene.", props, Array{ "path" }, callable_mp(this, &RAHReadTools::_config_warnings));
	props.clear();
	props["since"] = field("integer", 0, "Inclusive sequence cursor, 0 or a prior next/marker sequence; maximum 9007199254740991.");
	props["errors_only"] = field("boolean", false, "Return only errors and warnings, still advancing the cursor past examined lines.");
	props["limit"] = field("integer", 200, "Maximum lines, 1..2000; ring holds the last 5000 lines.");
	register_read(p_registry, "log_read", "Read the persistent 5000-line log ring with sequence cursors, thread flags, timestamps and lost-line count.", props, Array(), callable_mp(this, &RAHReadTools::_log_read));
	props.clear();
	props["label"] = field("string", "", "Marker label; line breaks are replaced with spaces.");
	register_read(p_registry, "log_mark", "Print a sequence marker and return its cursor. log_read at this cursor includes the marker and following lines.", props, Array(), callable_mp(this, &RAHReadTools::_log_mark));
	props.clear();
	props["section"] = field("string", "", "Case-insensitive level-two heading title, 'all' for the full manual, or empty for the preamble and section list.");
	register_read(p_registry, "guide", "Read the operating guide embedded in this build: returns the preamble and section list by default, one section by title, or 'all' for the full manual.", props, Array(), callable_mp(this, &RAHReadTools::_guide));
	props.clear();
	props["id"] = field("string", "", "Issue id; mutually exclusive with search.");
	props["search"] = field("string", "", "Case-insensitive text in title, symptom or workaround; mutually exclusive with id.");
	register_read(p_registry, "known_issues", "Read known issues and workarounds embedded in this build.", props, Array(), callable_mp(this, &RAHReadTools::_known_issues));
}
