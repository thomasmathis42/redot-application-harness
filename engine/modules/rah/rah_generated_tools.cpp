/**************************************************************************/
/*  rah_generated_tools.cpp                                               */
/**************************************************************************/
/*  Redot Application Harness (RAH). MIT License. See LICENSE.            */
/**************************************************************************/

#include "rah_generated_tools.h"

#include "rah_adapters.h"
#include "rah_node_tools.h"
#include "rah_side_effects.h"
#include "rah_log_capture.h"
#include "rah_read_support.h"
#include "rah_registry.h"
#include "rah_write_tools.h"
#include "core/config/engine.h"
#include "core/config/project_settings.h"
#include "core/io/file_access.h"
#include "core/io/dir_access.h"
#include "core/io/json.h"
#include "core/string/char_utils.h"
#include "core/extension/gdextension_manager.h"
#include "scene/main/scene_tree.h"
#include "core/os/os.h"
#include "core/io/resource_loader.h"
#include "core/object/method_bind.h"
#include "core/variant/variant_parser.h"
#include "editor/doc/doc_data_compressed.gen.h"
#include "editor/doc/editor_help.h"
#include "editor/editor_node.h"
#include "editor/script/script_editor_plugin.h"
#include "scene/main/node.h"

using Read = RAHReadSupport;

namespace {
String native_method_fingerprint(const String &p_class, const StringName &p_method) {
	MethodInfo method;
	return ClassDB::get_method_info(p_class, p_method, &method) ? JSON::stringify(Dictionary(method), "", true).sha256_text() : String("missing method");
}
bool addon_extension_class(const String &p_class, const String &p_folder) {
	GDExtensionManager *manager = GDExtensionManager::get_singleton();
	if (!manager) { return false; }
	for (const String &path : manager->get_loaded_extensions()) {
		if (!path.begins_with(p_folder + "/")) { continue; }
		List<StringName> classes;
		ClassDB::get_extension_class_list(manager->get_extension(path), &classes);
		if (classes.find(p_class)) { return true; }
	}
	return false;
}
bool unsaved_script(Node *p_node, const String &p_path, int &r_budget) {
	if (!p_node) { return false; }
	if (--r_budget < 0) { return true; }
	if (ScriptEditorBase *tab = Object::cast_to<ScriptEditorBase>(p_node)) {
		const Ref<Resource> resource = tab->get_edited_resource();
		if (resource.is_valid() && resource->get_path() == p_path && tab->is_unsaved()) { return true; }
	}
	for (int i = 0; i < p_node->get_child_count(); i++) { if (unsaved_script(p_node->get_child(i), p_path, r_budget)) { return true; } }
	return false;
}
// The call observer measures with RAHSideEffects (M6D-D8): relative labels only, no host path leaves it. The workspace
// is always scanned; user data only in a sandbox session, whose user folder is its own.
RAHSideEffects::Options workspace_scan() {
	RAHSideEffects::Options options;
	options.user = false;
	return options;
}
RAHSideEffects::Options external_scan() {
	RAHSideEffects::Options options;
	options.workspace = false;
	options.user = !OS::get_singleton()->get_environment("RAH_SESSION").is_empty();
	return options;
}
Dictionary typed(const String &p_type) {
	Dictionary schema;
	schema["type"] = p_type;
	return schema;
}

String native_class(const String &p_class) {
	return ScriptServer::is_global_class(p_class) ? String(ScriptServer::get_global_class_native_base(p_class)) : p_class;
}
} // namespace

Dictionary RAHGeneratedTools::_argument_schema(const PropertyInfo &p_argument) {
	switch (p_argument.type) {
		case Variant::NIL: {
			Dictionary schema;
			schema["additionalProperties"] = true; // Variant accepts arbitrary JSON, including objects.
			return schema;
		}
		case Variant::BOOL: return typed("boolean");
		case Variant::INT: return typed("integer");
		case Variant::FLOAT: return typed("number");
		case Variant::STRING:
		case Variant::STRING_NAME:
		case Variant::NODE_PATH: return typed("string");
		case Variant::ARRAY: {
			Dictionary schema = typed("array");
			Dictionary item;
			item["additionalProperties"] = true;
			schema["items"] = item;
			return schema;
		}
		case Variant::DICTIONARY: {
			Dictionary schema = typed("object");
			schema["additionalProperties"] = true;
			return schema;
		}
		case Variant::OBJECT: {
			const String base = native_class(p_argument.class_name);
			if (ClassDB::is_parent_class(base, "Resource")) { return typed("string"); }
			Dictionary schema;
			if (ClassDB::is_parent_class(base, "Node")) {
				schema = typed("object");
				Dictionary properties;
				properties["scene"] = typed("string");
				properties["node"] = typed("string");
				schema["properties"] = properties;
				schema["required"] = Array{ "scene", "node" };
			} else {
				// Generic Object accepts either resource or node addresses. The registry's
				// supported schema vocabulary has no union; conversion checks both forms.
				schema["additionalProperties"] = true;
			}
			schema["description"] = "A res:// resource address or a {scene, node} address within the sandbox.";
			return schema;
		}
		default: {
			Dictionary schema = typed("object");
			Dictionary properties;
			Dictionary type = typed("string");
			type["enum"] = Array{ Variant::get_type_name(p_argument.type) };
			properties["type"] = type;
			properties["text"] = typed("string");
			schema["properties"] = properties;
			schema["required"] = Array{ "type", "text" };
			return schema;
		}
	}
}

String RAHGeneratedTools::_schema(const MethodInfo &p_method, Dictionary &r_schema) {
	if (p_method.return_val.type == Variant::RID) { return "RID return values are unsupported"; }
	if (p_method.flags & METHOD_FLAG_VARARG) { return "variadic methods are unsupported"; }
	Dictionary properties;
	Array required;
	const int optional = p_method.arguments.size() - p_method.default_arguments.size();
	for (int i = 0; i < p_method.arguments.size(); i++) {
		const PropertyInfo &arg = p_method.arguments[i];
		if (arg.type == Variant::RID) { return "RID arguments are unsupported"; }
		Dictionary schema = _argument_schema(arg);
		if (i < optional) {
			required.push_back(String(arg.name));
		} else {
			schema["default"] = Read::encode(p_method.default_arguments[i - optional]);
		}
		properties[String(arg.name)] = schema;
	}
	r_schema = typed("object");
	r_schema["properties"] = properties;
	r_schema["required"] = required;
	r_schema["additionalProperties"] = false;
	return String();
}

Dictionary RAHGeneratedTools::_resource(const String &p_address, Ref<Resource> &r_resource) {
	String path;
	Dictionary failure = Read::existing_path(p_address, path, false, true);
	if (failure.is_empty()) { failure = Read::check_dependencies(path); }
	if (!failure.is_empty()) { return failure; }
	r_resource = ResourceLoader::load(path);
	return r_resource.is_valid() ? Dictionary() : Read::error("load_failed", "could not load resource address");
}

bool RAHGeneratedTools::_matches(Object *p_object, const Entry &p_entry) {
	if (!p_object) { return false; }
	if (p_entry.script.is_null()) { return p_object->is_class(p_entry.class_name); }
	Ref<Script> script = p_object->get_script();
	while (script.is_valid()) {
		if (script == p_entry.script) { return true; }
		script = script->get_base_script();
	}
	return false;
}

Dictionary RAHGeneratedTools::_argument(const PropertyInfo &p_info, Variant &r_value) {
	if (p_info.type == Variant::NIL) { return Dictionary(); }
	if (p_info.type == Variant::OBJECT) {
		Object *object = nullptr;
		if (r_value.get_type() == Variant::STRING) {
			Ref<Resource> resource;
			const Dictionary failure = _resource(r_value, resource);
			if (!failure.is_empty()) { return failure; }
			r_value = resource; // Retain the resource through dispatch.
			object = resource.ptr();
		} else if (r_value.get_type() == Variant::DICTIONARY) {
			const Dictionary address = r_value;
			if (address.size() != 2 || address.get("scene", Variant()).get_type() != Variant::STRING || address.get("node", Variant()).get_type() != Variant::STRING) {
				return Read::error("bad_argument", "Object arguments require a resource or {scene, node} address");
			}
			if (!EditorNode::get_singleton()) { return Read::error("not_ready", "node addresses require an editor"); }
			String path;
			int index;
			Dictionary failure = RAHWriteTools::open_scene(address["scene"], path, index);
			Node *node = nullptr;
			if (failure.is_empty()) {
				Node *root = EditorNode::get_editor_data().get_edited_scene_root(index);
				if (!root) { return Read::error("not_open", "scene has no edited root"); }
				failure = RAHNodeTools::_address(root, address["node"], node);
			}
			if (!failure.is_empty()) { return failure; }
			object = node;
			r_value = object;
		} else {
			return Read::error("bad_argument", "Object arguments require a resource or {scene, node} address");
		}
		Entry type;
		type.class_name = p_info.class_name;
		if (type.class_name.is_empty()) { type.class_name = "Object"; }
		if (ScriptServer::is_global_class(type.class_name)) { type.script = ResourceLoader::load(ScriptServer::get_global_class_path(type.class_name), "Script"); }
		return _matches(object, type) ? Dictionary() : Read::error("bad_argument", "Object address has the wrong class");
	}
	if (r_value.get_type() == p_info.type) { return Dictionary(); }
	if (r_value.get_type() == Variant::DICTIONARY && p_info.type != Variant::DICTIONARY) {
		const Dictionary encoded = r_value;
		if (encoded.size() == 2 && encoded.get("type", Variant()) == Variant(Variant::get_type_name(p_info.type)) && encoded.get("text", Variant()).get_type() == Variant::STRING) {
			VariantParser::StreamString stream;
			stream.s = encoded["text"];
			String error;
			int line;
			Variant decoded;
			if (VariantParser::parse(&stream, decoded, error, line) == OK && decoded.get_type() == p_info.type) { r_value = decoded; return Dictionary(); }
		}
		return Read::error("bad_argument", "argument text does not parse as its declared type");
	}
	if (!Variant::can_convert_strict(r_value.get_type(), p_info.type)) { return Read::error("bad_argument", "argument type does not match method"); }
	// Match the write tools' lossless integer conversion at the JSON boundary.
	if (p_info.type == Variant::INT && r_value.get_type() == Variant::FLOAT && (double(r_value) < -9223372036854775808.0 || double(r_value) >= 9223372036854775808.0)) {
		return Read::error("bad_argument", "integer argument is out of range");
	}
	const Variant *arg = &r_value;
	Callable::CallError error;
	Variant converted;
	Variant::construct(p_info.type, converted, &arg, 1, error);
	if (error.error != Callable::CallError::CALL_OK) { return Read::error("bad_argument", "could not convert method argument"); }
	r_value = converted;
	return Dictionary();
}

String RAHGeneratedTools::_description(const Entry &p_entry) {
	if (p_entry.script.is_valid()) {
		for (Ref<Script> script_ref = p_entry.script; script_ref.is_valid(); script_ref = script_ref->get_base_script()) {
			for (const DocData::ClassDoc &doc : script_ref->get_documentation()) {
				if (doc.name != String(script_ref->get_global_name()) && doc.name != script_ref->get_doc_class_name()) { continue; }
				for (const DocData::MethodDoc &method : doc.methods) {
					if (method.name == String(p_entry.method.name)) { return Read::safe_text(method.description).strip_edges(); }
				}
			}
		}
	}
	if (!docs_loaded) {
		docs_loaded = docs.load_compressed(_doc_data_compressed, _doc_data_compressed_size, _doc_data_uncompressed_size) == OK;
	}
	for (StringName name = native_class(p_entry.class_name); name != StringName(); name = ClassDB::get_parent_class(name)) {
		if (!docs.class_list.has(name)) { continue; }
		for (const DocData::MethodDoc &method : docs.class_list[name].methods) {
			if (method.name == String(p_entry.method.name)) { return Read::safe_text(method.description).strip_edges(); }
		}
	}
	// Loaded extensions can contribute docs beyond the immutable build input.
	if (EditorNode::get_singleton()) {
		DocTools *editor_docs = EditorHelp::get_doc_data();
		for (StringName name = native_class(p_entry.class_name); editor_docs && name != StringName(); name = ClassDB::get_parent_class(name)) {
			if (!editor_docs->class_list.has(name)) { continue; }
			for (const DocData::MethodDoc &method : editor_docs->class_list[name].methods) {
				if (method.name == String(p_entry.method.name)) { return Read::safe_text(method.description).strip_edges(); }
			}
		}
	}
	return String();
}

String RAHGeneratedTools::_prepare(const String &p_addon, const String &p_key, const Ref<ConfigFile> &p_config, Entry &entry, Dictionary &descriptor, bool p_repin) {
	const String section = "tool." + p_key;
	for (const String &key : p_config->get_section_keys(section)) {
		if (key != "class" && key != "method" && key != "object" && key != "annotations" && key != "description" && key != "requires" && key != "pin") { return "unknown key '" + key + "'"; }
	}
	for (const String &key : { String("class"), String("method"), String("object"), String("description"), String("pin") }) {
		if (p_config->get_value(section, key, "").get_type() != Variant::STRING) { return key + " must be a string"; }
	}
	const Variant api = p_config->get_value("rah", "api", 1);
	if (api.get_type() != Variant::INT || int64_t(api) != 1) { return "unsupported manifest api; expected integer 1"; }
	const Variant id = p_config->get_value("rah", "id", p_addon);
	if (id.get_type() != Variant::STRING || String(id) != p_addon) { return "manifest id must match add-on id"; }
	entry.addon = p_addon;
	entry.class_name = p_config->get_value(section, "class", "");
	entry.object = p_config->get_value(section, "object", "");
	const String method = p_config->get_value(section, "method", "");
	const bool editor_target = entry.object.begins_with("plugin:") || entry.object.begins_with("autoload:");
	if (editor_target) {
		String path;
		bool compiled_target = false;
		if (entry.object.begins_with("plugin:")) {
			if (entry.object.trim_prefix("plugin:") != p_addon || !folders.has(p_addon)) { return "plugin target must name this add-on"; }
			Ref<ConfigFile> plugin;
			plugin.instantiate();
			// Extension-only add-ons register a native EditorPlugin themselves and have no plugin.cfg.
			const bool has_config = FileAccess::exists(folders[p_addon].path_join("plugin.cfg"));
			if (has_config && plugin->load(folders[p_addon].path_join("plugin.cfg")) != OK) { return "plugin configuration unavailable"; }
			const String init_script = has_config ? String(plugin->get_value("plugin", "script", "")) : String();
			compiled_target = init_script.is_empty() && addon_extension_class(entry.class_name, folders[p_addon]) && ClassDB::is_parent_class(entry.class_name, "EditorPlugin");
			if (!has_config && !compiled_target) { return "plugin target of an extension add-on must name its native EditorPlugin class"; }
			path = folders[p_addon].path_join(init_script).simplify_path();
		} else {
			const String name = entry.object.trim_prefix("autoload:");
			if (!ProjectSettings::get_singleton()->has_autoload(name)) { return "unknown autoload"; }
			path = ProjectSettings::get_singleton()->get_autoload(name).path.trim_prefix("*");
		}
		if (compiled_target) {
			if (String(method).begins_with("_")) { return "methods starting with '_' (lifecycle callbacks, private helpers) are refused on editor targets"; }
			List<MethodInfo> own;
			ClassDB::get_method_list(entry.class_name, &own, true);
			bool found = false;
			for (const MethodInfo &info : own) { if (info.name == method) { entry.method = info; found = true; } }
			if (!found) { return "inherited EditorPlugin, Node and Object methods are refused"; }
			List<MethodInfo> virtual_methods;
			ClassDB::get_virtual_methods("EditorPlugin", &virtual_methods);
			for (const MethodInfo &info : virtual_methods) { if (info.name == method) { return "inherited editor lifecycle methods are refused"; } }
			entry.compiled_method = true;
		} else {
			// Lifecycle callbacks and private helpers all start with '_'; refuse them without
			// relying on virtual-method metadata.
			if (String(method).begins_with("_")) { return "methods starting with '_' (lifecycle callbacks, private helpers) are refused on editor targets"; }
			if (!folders.has(p_addon) || !path.begins_with(folders[p_addon] + "/")) { return "target script must belong to this add-on"; }
			Ref<Resource> resource;
			if (!_resource(path, resource).is_empty()) { return "target script is outside the sandbox"; }
			entry.script = resource;
			if (Object *target = _target(entry)) { entry.script = target->get_script(); }
			const String synced = _sync_script(entry.script);
			if (!synced.is_empty()) { return synced; }
			if (entry.script.is_null() || !entry.script->is_valid() || !entry.script->is_tool()) { return "target requires a valid tool script"; }
			if (!entry.class_name.is_empty() && entry.class_name != String(entry.script->get_global_name()) && entry.class_name != String(entry.script->get_instance_base_type())) { return "target does not match class"; }
			if (entry.class_name.is_empty()) { entry.class_name = entry.script->get_instance_base_type(); }
			bool found = false;
			for (Ref<Script> declared = entry.script; declared.is_valid(); declared = declared->get_base_script()) {
				const MethodInfo info = declared->get_method_info(method);
				if (info.name != method) { continue; }
				if (!declared->get_path().begins_with(folders[p_addon] + "/")) { return "method must be declared by this add-on"; }
				entry.method = info;
				found = true;
				break;
			}
			if (!found && addon_extension_class(entry.class_name, folders[p_addon])) {
				List<MethodInfo> own;
				ClassDB::get_method_list(entry.class_name, &own, true);
				for (const MethodInfo &info : own) { if (info.name == method) { entry.method = info; found = true; entry.compiled_method = true; } }
			}
			List<MethodInfo> virtual_methods;
			ClassDB::get_virtual_methods(entry.object.begins_with("plugin:") ? "EditorPlugin" : "Node", &virtual_methods);
			for (const MethodInfo &info : virtual_methods) { if (info.name == method) { return "inherited editor lifecycle methods are refused"; } }
			// Even a script override of native dispatch/lifecycle APIs is not a generated operation.
			if (!found) { return "unknown script method '" + String(method) + "' on editor target"; }
			if (!entry.compiled_method && ClassDB::has_method(entry.script->get_instance_base_type(), method)) { return "inherited EditorPlugin, Node and Object methods are refused"; }
		}
	} else if (ScriptServer::is_global_class(entry.class_name)) {
		Ref<Resource> class_resource;
		if (!_resource(ScriptServer::get_global_class_path(entry.class_name), class_resource).is_empty()) { return "script class must resolve within the sandbox"; }
		entry.script = class_resource;
		const String synced = _sync_script(entry.script);
		if (!synced.is_empty()) { return synced; }
		if (entry.script.is_null() || !entry.script->is_valid() || !entry.script->has_method(method)) { return "unknown script method '" + method + "'"; }
		entry.method = entry.script->get_method_info(method);
	} else if (!ClassDB::class_exists(entry.class_name) || !ClassDB::get_method_info(entry.class_name, method, &entry.method)) {
		return "unknown class or method '" + entry.class_name + "." + method + "'";
	}
	const String saved_pin = p_config->get_value(section, "pin", "");
	const auto pin_stale = [&]() { return !p_repin && !saved_pin.is_empty() && saved_pin != _pin(entry, p_config, section); };
	const bool resource_script = entry.object.begins_with("resource:") && entry.script.is_null();
	if (!resource_script && pin_stale()) { return "stale pin: method signature or description changed; explicitly pin or save again"; }
	Dictionary schema;
	String failure = _schema(entry.method, schema);
	if (!failure.is_empty()) { return failure; }
	if (editor_target) {
		if (entry.method.flags & METHOD_FLAG_STATIC) { return "editor targets require instance methods"; }
	} else if (entry.object.is_empty()) {
		// No native/extension static classes have been reviewed for generated calls.
		if (entry.script.is_null()) { return "native static classes are not allow-listed"; }
		if (!(entry.script.is_valid() ? entry.script->has_static_method(method) : bool(entry.method.flags & METHOD_FLAG_STATIC))) { return "empty object requires a static method"; }
	} else if (entry.object.begins_with("singleton:")) {
		const String name = entry.object.trim_prefix("singleton:");
		const PackedStringArray allowed{ "ProjectSettings", "Engine", "ClassDB", "InputMap", "TranslationServer", "ResourceUID", "Time" };
		if (!allowed.has(name)) { return "singleton '" + name + "' is not allow-listed"; }
		// Inherited Object dispatch (call/set_script/etc.) would bypass this review.
		List<MethodInfo> own_methods;
		ClassDB::get_method_list(name, &own_methods, true);
		bool own = false;
		for (const MethodInfo &info : own_methods) { own = own || info.name == method; }
		if (!own || entry.class_name != name) { return "only the singleton's own reviewed class methods are allowed"; }
		if (name == "ProjectSettings" && (method == "save_custom" || method == "load_resource_pack")) { return "method is outside project scope"; }
		if (name == "ResourceUID" && method == "create_id_for_path") { return "method reads a file outside project scope"; }
		if (name == "ClassDB" && method == "instantiate") { return "object construction is not allow-listed"; }
		if (name == "ClassDB" && method == "class_call_static") { return "static dispatch is not allow-listed"; }
		if (!Engine::get_singleton()->has_singleton(name) || !_matches(Engine::get_singleton()->get_singleton_object(name), entry)) { return "singleton does not match class"; }
	} else if (entry.object.begins_with("resource:")) {
		Ref<Resource> resource;
		if (!_resource(entry.object.trim_prefix("resource:"), resource).is_empty() || !_matches(resource.ptr(), entry)) { return "resource does not match class or is outside the sandbox"; }
		// Loaded extension resources may expose their own methods, never inherited
		// Resource/Object dispatch or I/O. Ownership is the manifest add-on's library.
		const Ref<Script> target_script = resource->get_script();
		if (entry.script.is_null() && target_script.is_null() && folders.has(p_addon) && addon_extension_class(entry.class_name, folders[p_addon])) {
			List<MethodInfo> own;
			ClassDB::get_method_list(entry.class_name, &own, true);
			bool found = false;
			for (const MethodInfo &info : own) { if (info.name == method) { entry.method = info; found = true; } }
			if (!found || method.begins_with("_") || (entry.method.flags & METHOD_FLAG_STATIC)) { return "only this add-on's own extension resource instance methods are allowed"; }
			entry.compiled_method = true;
			if (pin_stale()) { return "stale pin: method signature or description changed; explicitly pin or save again"; }
		} else if (entry.script.is_null()) {
			entry.script = resource->get_script();
			const String synced = _sync_script(entry.script);
			if (!synced.is_empty()) { return synced; }
			if (entry.script.is_null() || !entry.script->has_method(method)) { return "resource target requires a project script method"; }
			entry.method = entry.script->get_method_info(method);
			if (pin_stale()) { return "stale pin: method signature or description changed; explicitly pin or save again"; }
			failure = _schema(entry.method, schema);
			if (!failure.is_empty()) { return failure; }
		}
	} else { return "object must be empty, singleton:<Name>, resource:<res path>, plugin:<id> or autoload:<Name>"; }
	String description = p_config->get_value(section, "description", "");
	if (description.strip_edges().is_empty()) { description = _description(entry); }
	if (description.is_empty()) { return "method has no documentation; supply description"; }
	const Variant annotations = p_config->get_value(section, "annotations", Dictionary());
	if (annotations.get_type() != Variant::DICTIONARY) { return "annotations must be a dictionary"; }
	for (const Variant &key : Dictionary(annotations).keys()) {
		const String name = key;
		if ((name != "readOnlyHint" && name != "destructiveHint" && name != "idempotentHint" && name != "openWorldHint" && name != "title") || Dictionary(annotations)[key].get_type() != (name == "title" ? Variant::STRING : Variant::BOOL)) { return "invalid annotation '" + name + "'"; }
	}
	const String name = p_addon + "_" + p_key;
	if (!RAHRegistry::_is_valid_name(name) || (registry->has_tool(name) && !registry->tools[name].generated)) { return "invalid or duplicate tool name"; }
	descriptor["api"] = 1;
	descriptor["name"] = name;
	descriptor["addon_id"] = p_addon;
	descriptor["description"] = description;
	descriptor["input_schema"] = schema;
	descriptor["annotations"] = annotations;
	descriptor["requires"] = p_config->get_value(section, "requires", Array());
	const Variant requirements = descriptor["requires"];
	if (requirements.get_type() != Variant::ARRAY) { return "requires must be an array"; }
	for (const Variant &value : Array(requirements)) {
		const String requirement = value.get_type() == Variant::STRING ? String(value) : String();
		if (!PackedStringArray{ "network", "external_process", "external_side_effects", "person", "gpu", "restart", "secrets" }.has(requirement) && !(requirement.begins_with("dependency:") && requirement.length() > 11)) { return "unknown requirement"; }
	}
	entry.findings = _rescan(entry.compiled_method ? Ref<Script>() : entry.script, method, (folders.has(p_addon) ? folders[p_addon] : String()));
	entry.warnings = _scan_warnings(entry.findings, descriptor);
	return String();
}

String RAHGeneratedTools::_generate(const String &p_addon, const String &p_key, const Ref<ConfigFile> &p_config) {
	Entry entry;
	Dictionary descriptor;
	const String failure = _prepare(p_addon, p_key, p_config, entry, descriptor);
	if (!failure.is_empty()) { return failure; }
	const String name = descriptor["name"];
	if (registry->register_tool(descriptor, callable_mp(this, &RAHGeneratedTools::_invoke).bind(name)) != OK) { return "registration refused"; }
	entries[name] = entry;
	registry->tools[name].generated = true;
	return String();
}

Dictionary RAHGeneratedTools::_invoke(const Dictionary &p_arguments, const String &p_name) {
	if (!entries.has(p_name)) { return Read::error("not_found", "generated tool was removed"); }
	const Entry entry = entries[p_name]; // A call can trigger editor callbacks and a reload.
	const Dictionary descriptor = registry->get_tool_descriptor(p_name);
	const Array requirements = descriptor.get("requires", Array());
	const bool readonly = Dictionary(descriptor.get("annotations", Dictionary())).get("readOnlyHint", false);
	Observation observation;
	observation.addon = entry.addon;
	if (!entry.warnings.is_empty()) { observation.reason = "side-effect rescan flagged this entry"; }
	observations[p_name] = observation;
	Vector<Variant> values;
	Vector<const Variant *> pointers;
	const int count = entry.method.arguments.size();
	const int optional = count - entry.method.default_arguments.size();
	values.resize(count);
	pointers.resize(count);
	for (int i = 0; i < count; i++) {
		const PropertyInfo &arg = entry.method.arguments[i];
		if (p_arguments.has(String(arg.name))) {
			values.write[i] = p_arguments[String(arg.name)];
			const Dictionary failure = _argument(arg, values.write[i]);
			if (!failure.is_empty()) { return failure; }
		} else {
			if (i < optional) { return Read::error("bad_argument", "missing method argument"); }
			values.write[i] = entry.method.default_arguments[i - optional];
		}
		pointers.write[i] = &values[i];
	}
	const RAHSideEffects::Snapshot workspace_before = RAHSideEffects::snapshot(workspace_scan());
	const RAHSideEffects::Snapshot external_before = RAHSideEffects::snapshot(external_scan());
	if (registry->adapters) { registry->adapters->before_call(p_name, p_arguments); }
	Callable::CallError error;
	Variant result;
	if (entry.object.is_empty()) {
		if (entry.script.is_valid()) { result = entry.script->callp(entry.method.name, pointers.ptrw(), count, error); }
		else { result = ClassDB::get_method(entry.class_name, entry.method.name)->call(nullptr, pointers.ptrw(), count, error); }
	} else {
		Object *object = nullptr;
		Ref<Resource> resource;
		if (entry.object.begins_with("singleton:")) {
			const String name = entry.object.trim_prefix("singleton:");
			if (Engine::get_singleton()->has_singleton(name)) { object = Engine::get_singleton()->get_singleton_object(name); }
		} else if (entry.object.begins_with("plugin:") || entry.object.begins_with("autoload:")) {
			object = _target(entry);
			if (!object) { return Read::error("not_found", "editor target instance is not present"); }
		} else {
			const Dictionary failure = _resource(entry.object.trim_prefix("resource:"), resource);
			if (!failure.is_empty()) { return failure; }
			object = resource.ptr();
		}
		if (!_matches(object, entry)) { return Read::error("bad_argument", "generated tool object no longer matches its class"); }
		result = object->callp(entry.method.name, pointers.ptrw(), count, error);
	}
	String observed = observation.reason;
	const RAHSideEffects::Diff workspace_diff = RAHSideEffects::diff(workspace_before, RAHSideEffects::snapshot(workspace_scan()));
	RAHSideEffects::Diff external_diff = RAHSideEffects::diff(external_before, RAHSideEffects::snapshot(external_scan()));
	RAHSideEffects::subtract_noise(external_diff);
	if (readonly && !workspace_diff.workspace.is_empty()) { observed = "generated call wrote workspace files under readOnlyHint"; }
	if (!requirements.has("external_side_effects") && external_diff.has_external_writes()) { observed = "observed isolated user/temp file changes exceed requires"; }
	if (!requirements.has("external_process") && external_diff.process.started > 0) { observed = "observed child process exceeds requires"; }
	observation.reason = observed;
	observations[p_name] = observation;
	if (error.error != Callable::CallError::CALL_OK) { return Read::error("bad_argument", "generated method call failed"); }
	if (result.get_type() == Variant::NIL && RAHLogCapture::get_singleton() && RAHLogCapture::get_singleton()->has_captured_error()) {
		return Read::error("failed", "generated method returned null after logging an error");
	}
	Object *returned = result.get_type() == Variant::OBJECT ? (Object *)result : nullptr;
	if (returned && returned->get_class_name() == StringName("GDScriptFunctionState")) {
		return Read::error("unsupported", "generated methods must complete synchronously");
	}
	Read::Encoder encoder;
	Dictionary output;
	output["value"] = encoder.encode(result);
	return encoder.finish(output);
}

void RAHGeneratedTools::_remove(const String &p_addon) {
	bool changed = false;
	for (int i = registry->order.size() - 1; i >= 0; i--) {
		const String name = registry->order[i];
		if (registry->tools[name].generated && registry->tools[name].addon_id == p_addon) {
			registry->tools.erase(name);
			registry->order.remove_at(i);
			entries.erase(name);
			changed = true;
		}
	}
	if (changed) { registry->revision++; registry->emit_signal(SNAME("tools_changed")); }
}

void RAHGeneratedTools::drop(const String &p_name) {
	if (!registry->tools.has(p_name) || !registry->tools[p_name].generated) { return; }
	registry->tools.erase(p_name);
	const int index = int(registry->order.find(p_name));
	if (index >= 0) { registry->order.remove_at(index); }
	entries.erase(p_name);
	registry->revision++;
	registry->emit_signal(SNAME("tools_changed"));
}

void RAHGeneratedTools::forget(const String &p_addon) {
	fingerprints.erase(p_addon);
	failed_sources.erase(p_addon);
	loaded.erase(p_addon);
	Vector<String> remove;
	for (const KeyValue<String, Entry> &entry : entries) {
		if (entry.value.addon == p_addon) { remove.push_back(entry.key); }
	}
	for (const String &name : remove) { entries.erase(name); }
}


namespace {
// The scan is advisory: lexical calls, bounded source/files/methods, no execution.
void script_files(const String &p_folder, Vector<String> &r_files, int p_depth = 0) {
	if (p_depth > 8 || r_files.size() >= 1024) { return; }
	String checked;
	if (!Read::existing_path(p_folder, checked, true).is_empty()) { return; }
	Ref<DirAccess> dir = DirAccess::open(checked);
	if (dir.is_null()) { return; }
	dir->list_dir_begin();
	for (String name = dir->get_next(); !name.is_empty() && r_files.size() < 1024; name = dir->get_next()) {
		if (name.begins_with(".") || dir->is_link(name)) { continue; }
		const String path = checked.path_join(name);
		if (dir->current_is_dir()) { script_files(path, r_files, p_depth + 1); }
		else if (name.get_extension().to_lower() == "gd") { r_files.push_back(path); }
	}
	dir->list_dir_end();
}

Dictionary method_bodies(const String &p_source) {
	// Collect lines per method and join once; repeated concatenation is quadratic.
	HashMap<String, PackedStringArray> lines;
	String name;
	for (const String &line : p_source.split("\n")) {
		const String stripped = line.strip_edges();
		if (!line.begins_with("\t") && !line.begins_with(" ") && !stripped.is_empty() && !stripped.begins_with("#")) {
			name = String();
			const String declaration = stripped.trim_prefix("static ");
			if (declaration.begins_with("func ") && declaration.contains("(")) { name = declaration.trim_prefix("func ").get_slice("(", 0).strip_edges(); lines[name] = PackedStringArray(); }
		}
		if (!name.is_empty() && !stripped.begins_with("#")) { lines[name].push_back(line); }
	}
	Dictionary methods;
	for (const KeyValue<String, PackedStringArray> &method : lines) { methods[method.key] = String("\n").join(method.value) + "\n"; }
	return methods;
}

// Identifiers directly followed by '(' (optionally after spaces): the possible calls in a body.
void call_tokens(const String &p_body, HashSet<String> &r_tokens, int p_limit) {
	const int length = p_body.length();
	const char32_t *text = p_body.ptr();
	int i = 0;
	while (i < length && int(r_tokens.size()) < p_limit) {
		if (!is_ascii_identifier_char(text[i]) || (i > 0 && is_ascii_identifier_char(text[i - 1]))) {
			i++;
			continue;
		}
		const int start = i;
		while (i < length && is_ascii_identifier_char(text[i])) { i++; }
		int next = i;
		while (next < length && (text[next] == ' ' || text[next] == '\t')) { next++; }
		if (next < length && text[next] == '(' && !is_digit(text[start])) { r_tokens.insert(p_body.substr(start, i - start)); }
	}
}

Dictionary finding(const String &p_kind, const String &p_requirement, bool p_write) {
	Dictionary item;
	item["kind"] = p_kind;
	item["requires"] = p_requirement;
	item["write"] = p_write;
	return item;
}

} // namespace

String RAHGeneratedTools::_sync_script(Ref<Script> &r_script) {
	if (r_script.is_null() || r_script->get_language()->get_name() != "GDScript" || r_script->get_path().get_extension().to_lower() != "gd") { return String(); }
	const String path = r_script->get_path();
	Ref<FileAccess> file = FileAccess::open(path, FileAccess::READ);
	if (file.is_null()) { return "unknown script method: source is unavailable"; }
	const String source = file->get_as_text();
	if (source == r_script->get_source_code()) { return String(); }
	int budget = 20000;
	if (unsaved_script(ScriptEditor::get_singleton(), path, budget)) { return "stale pin: cannot revalidate an exposed script with unsaved editor text"; }
	// Use the editor's reload path and keep existing instance state. File scans alone
	// do not refresh GDScript's full-script cache after a generic workspace write.
	Ref<Script> fresh = ResourceLoader::load(path, "Script", ResourceFormatLoader::CACHE_MODE_IGNORE);
	if (fresh.is_null() || !fresh->is_valid()) { return "unknown script method: changed source is invalid"; }
	if (fresh != r_script) {
		r_script->set_source_code(fresh->get_source_code());
		if (r_script->reload(true) != OK) { return "unknown script method: changed source could not reload"; }
	}
	return String();
}

String RAHGeneratedTools::_pin(const Entry &p_entry, const Ref<ConfigFile> &p_config, const String &p_section) {
	Dictionary signature;
	signature["class"] = p_entry.class_name;
	signature["method"] = String(p_entry.method.name);
	signature["static"] = bool(p_entry.method.flags & METHOD_FLAG_STATIC);
	Array arguments;
	for (const PropertyInfo &arg : p_entry.method.arguments) {
		Dictionary item;
		item["name"] = String(arg.name);
		item["type"] = int(arg.type);
		item["class"] = String(arg.class_name);
		item["hint"] = int(arg.hint);
		item["hint_string"] = arg.hint_string;
		item["variant"] = bool(arg.usage & PROPERTY_USAGE_NIL_IS_VARIANT);
		arguments.push_back(item);
	}
	signature["arguments"] = arguments;
	Array defaults;
	for (const Variant &value : p_entry.method.default_arguments) {
		String text;
		VariantWriter::write_to_string(value, text);
		defaults.push_back(text);
	}
	signature["defaults"] = defaults;
	signature["return_type"] = int(p_entry.method.return_val.type);
	signature["return_class"] = String(p_entry.method.return_val.class_name);
	signature["return_hint"] = int(p_entry.method.return_val.hint);
	signature["return_hint_string"] = p_entry.method.return_val.hint_string;
	signature["return_variant"] = bool(p_entry.method.return_val.usage & PROPERTY_USAGE_NIL_IS_VARIANT);
	if (p_config->has_section_key(p_section, "description")) { signature["description"] = p_config->get_value(p_section, "description"); }
	return JSON::stringify(signature, "", true).sha256_text();
}

Array RAHGeneratedTools::_rescan(const Ref<Script> &p_script, const String &p_method, const String &p_folder) {
	Array findings;
	if (p_script.is_null() || p_script->get_language()->get_name() != "GDScript") { findings.push_back(finding("unscanned", "", false)); return findings; }
	const String extension = p_script->get_path().get_extension().to_lower();
	if (extension == "gdc" || (extension != "gd" && p_script->get_source_code().is_empty())) { findings.push_back(finding("unscanned", "", false)); return findings; }
	Vector<String> files;
	if (!p_folder.is_empty()) { script_files(p_folder, files); }
	if (!files.has(p_script->get_path())) { files.push_back(p_script->get_path()); }
	HashMap<String, PackedStringArray> candidates;
	int bytes = 0;
	for (const String &path : files) {
		Ref<FileAccess> file;
		String source;
		uint64_t length;
		if (path == p_script->get_path() && extension != "gd") {
			source = p_script->get_source_code();
			if (source.length() > 1024 * 1024) { findings.push_back(finding("scan_limit", "", false)); continue; }
			length = source.utf8().length();
		} else {
			file = FileAccess::open(path, FileAccess::READ);
			if (file.is_null()) { continue; }
			length = file->get_length();
		}
		if (length > 1024 * 1024 || bytes + length > 8 * 1024 * 1024) { findings.push_back(finding("scan_limit", "", false)); continue; }
		bytes += int(length);
		if (file.is_valid()) { source = file->get_as_text(); }
		const Dictionary methods = method_bodies(source);
		for (const Variant &method : methods.keys()) {
			// Same-name candidates are conservatively unioned; dynamic dispatch is unknown.
			candidates[method].push_back(methods[method]);
		}
	}
	HashMap<String, String> bodies;
	for (const KeyValue<String, PackedStringArray> &candidate : candidates) { bodies[candidate.key] = String().join(candidate.value); }
	// Each method is queued at most once; token and edge counts are bounded.
	Vector<String> pending;
	HashSet<String> queued;
	pending.push_back(p_method);
	queued.insert(p_method);
	int visited = 0;
	int edges = 0;
	bool limited = false;
	PackedStringArray reached;
	while (!pending.is_empty()) {
		if (visited >= 128) {
			limited = true;
			break;
		}
		const String method = pending[pending.size() - 1];
		pending.remove_at(pending.size() - 1);
		if (!bodies.has(method)) { continue; }
		visited++;
		const String &body = bodies[method];
		reached.push_back(body);
		HashSet<String> tokens;
		call_tokens(body, tokens, 4096);
		if (tokens.size() >= 4096) { limited = true; }
		for (const String &token : tokens) {
			if (queued.has(token) || !bodies.has(token)) { continue; }
			if (++edges > 20000) {
				limited = true;
				break;
			}
			queued.insert(token);
			pending.push_back(token);
		}
	}
	const String source = String().join(reached);
	if (limited || files.size() >= 1024) { findings.push_back(finding("scan_limit", "", false)); }
	if (source.contains("FileAccess")) { findings.push_back(finding("file", "", source.contains("WRITE") || source.contains("store_") || !source.contains("FileAccess.READ"))); }
	if (source.contains("DirAccess")) { findings.push_back(finding("directory", "", true)); }
	for (const String &api : { String("HTTPRequest"), String("HTTPClient"), String("StreamPeerTCP"), String("WebSocketPeer"), String("PacketPeerUDP") }) {
		if (source.contains(api)) { findings.push_back(finding("network", "network", false)); break; }
	}
	if (source.contains("OS.execute") || source.contains("OS.create_process") || source.contains("OS.shell_open")) { findings.push_back(finding("process", "external_process", true)); }
	if (source.contains("ResourceSaver") || source.contains("ProjectSettings.save")) { findings.push_back(finding("save", "", true)); }
	if (source.contains("user://") && (source.contains("WRITE") || source.contains("store_") || source.contains("save") || source.contains("DirAccess"))) { findings.push_back(finding("user_write", "external_side_effects", true)); }
	return findings;
}

Array RAHGeneratedTools::_scan_warnings(const Array &p_findings, const Dictionary &p_descriptor) {
	Array warnings;
	const Array requirements = p_descriptor.get("requires", Array());
	const bool readonly = Dictionary(p_descriptor.get("annotations", Dictionary())).get("readOnlyHint", false);
	for (const Dictionary &item : p_findings) {
		const String kind = item["kind"];
		const String requirement = item["requires"];
		if ((readonly && bool(item["write"])) || (!requirement.is_empty() && !requirements.has(requirement))) {
			warnings.push_back("side-effect rescan: " + kind + " may exceed requires or contradict readOnlyHint (best effort)");
		}
	}
	return warnings;
}

Object *RAHGeneratedTools::_target(const Entry &p_entry) const {
	if (p_entry.object.begins_with("plugin:")) {
		if (!EditorNode::get_singleton()) { return nullptr; }
		EditorData &data = EditorNode::get_editor_data();
		for (int i = 0; i < data.get_editor_plugin_count(); i++) {
			EditorPlugin *plugin = data.get_editor_plugin(i);
			if (p_entry.script.is_null() && plugin->get_class() == p_entry.class_name) { return plugin; }
			const Ref<Script> plugin_script = plugin->get_script();
			if (plugin_script.is_valid() && p_entry.script.is_valid() && plugin_script->get_path() == p_entry.script->get_path()) { return plugin; }
		}
		return nullptr;
	}
	SceneTree *tree = SceneTree::get_singleton();
	const String name = p_entry.object.trim_prefix("autoload:");
	if (!tree || !tree->get_root() || name.is_empty() || name.contains("/") || name.contains(":")) { return nullptr; }
	return tree->get_root()->get_node_or_null(NodePath(name));
}

Dictionary RAHGeneratedTools::state(const String &p_addon) const { return (states.has(p_addon) ? states[p_addon] : Dictionary()); }
Array RAHGeneratedTools::take_notices() { Array result = pending_notices; pending_notices = Array(); return result; }

void RAHGeneratedTools::refresh() {
	if (refreshing) { return; }
	refreshing = true;
	HashMap<String, String> paths;
	HashMap<String, Dictionary> next_states;
	folders.clear();
	versions.clear();
	HashMap<String, String> plugin_configs;
	const HashMap<String, String> addon_folders = RAHRegistry::_project_addon_folders(&plugin_configs);
	for (const KeyValue<String, String> &addon : addon_folders) {
		const String &id = addon.key;
		String checked_folder;
		if (!Read::existing_path(addon.value, checked_folder, true).is_empty()) { continue; }
		folders[id] = checked_folder;
		// Extension-only add-ons have no plugin.cfg and therefore no version.
		versions[id] = String();
		if (plugin_configs.has(id)) {
			Ref<ConfigFile> plugin_config;
			plugin_config.instantiate();
			String path;
			if (Read::existing_path(plugin_configs[id], path).is_empty() && plugin_config->load(path) == OK) { versions[id] = plugin_config->get_value("plugin", "version", ""); }
		}
		String shipped;
		const bool has_shipped = FileAccess::exists(folders[id].path_join("rah_tools.cfg"));
		const String overlay = "res://rah/addons/" + id + "/rah_tools.cfg";
		const bool has_overlay = FileAccess::exists(overlay);
		paths[id] = has_shipped ? folders[id].path_join("rah_tools.cfg") : (has_overlay ? overlay : String());
		Dictionary info;
		info["manifest"] = has_shipped ? "shipped" : (has_overlay ? "overlay" : "missing");
		info["overlay"] = has_overlay ? (has_shipped ? "shadowed" : "active") : "missing";
		info["stale_version"] = false;
		info["stale"] = Array();
		info["unpinned"] = Array();
		info["warnings"] = Array();
		info["unscanned"] = Array();
		info["scan_limited"] = Array();
		info["rejected"] = Array();
		next_states[id] = info;
		if (paths[id].is_empty() && !noticed.has(id)) {
			noticed.insert(id);
			Dictionary notice;
			notice["kind"] = "manifest_missing";
			notice["addon"] = id;
			notice["message"] = "This enabled add-on has no manifest. Draft and review one with addons_manifest_draft; it calls the method, not the add-on's button.";
			notice["tool"] = "addons_manifest_draft";
			pending_notices.push_back(notice);
		}
	}
	for (const KeyValue<String, String> &old : registry->addon_paths) {
		if (!paths.has(old.key)) { _remove(old.key); forget(old.key); }
	}
	registry->addon_paths = paths;
	for (const KeyValue<String, String> &path : paths) {
		Dictionary info = next_states[path.key];
		String checked;
		const bool available = !path.value.is_empty() && Read::existing_path(path.value, checked).is_empty();
		if (registry->enabled_addons.has(path.key) && !loaded.has(path.key)) { loaded.insert(path.key); fingerprints.erase(path.key); }
		String hash = available ? FileAccess::get_md5(checked) : String("missing");
		hash += ":" + versions[path.key];
		// Method metadata can change without a manifest edit. Do not silently renew pins.
		for (const KeyValue<String, Entry> &old : entries) {
			if (old.value.addon != path.key) { continue; }
			if (old.value.script.is_valid()) { hash += FileAccess::get_md5(old.value.script->get_path().get_slice("::", 0)); }
			if (old.value.script.is_null() || old.value.compiled_method) { hash += native_method_fingerprint(old.value.class_name, old.value.method.name); }
		}
		if (failed_sources.has(path.key)) {
			for (const String &source : failed_sources[path.key]) { hash += FileAccess::get_md5(source); }
		}
		if (fingerprints.has(path.key) && fingerprints[path.key] == hash) {
			if (states.has(path.key)) { info = states[path.key]; info["overlay"] = next_states[path.key]["overlay"]; }
			next_states[path.key] = info;
			continue;
		}
		_remove(path.key);
		Vector<String> clear;
		for (const KeyValue<String, String> &stale : stale_tools) { if (stale.value == path.key) { clear.push_back(stale.key); } }
		for (const String &name : clear) { stale_tools.erase(name); }
		if (!available) { fingerprints[path.key] = hash; continue; }
		Ref<ConfigFile> config;
		config.instantiate();
		if (config->load(checked) != OK) { Array(info["rejected"]).push_back("manifest parse failed"); next_states[path.key] = info; fingerprints[path.key] = hash; continue; }
		const Variant api = config->get_value("rah", "api", 1);
		if (api.get_type() != Variant::INT || int64_t(api) != 1) {
			Array(info["rejected"]).push_back("unsupported manifest api; expected integer 1");
			WARN_PRINT("RAH: unsupported manifest api; expected integer 1");
			next_states[path.key] = info;
			fingerprints[path.key] = hash;
			continue;
		}
		info["stale_version"] = String(info["manifest"]) == "overlay" && String(config->get_value("rah", "plugin_version", "")) != versions[path.key];
		Vector<String> failed;
		Array replaced;
		for (const String &section : config->get_sections()) {
			if (!section.begins_with("tool.")) { continue; }
			const String key = section.trim_prefix("tool.");
			// M6D-D3: a button-route adapter op of the same key supplies the tool <id>_<key> instead.
			if (registry->adapters && registry->adapters->replaces(path.key + "_" + key)) {
				replaced.push_back(path.key + "_" + key);
				continue;
			}
			// Validate hidden manifests too, but retain the existing lazy registration contract.
			Entry entry;
			Dictionary descriptor;
			String failure = _prepare(path.key, key, config, entry, descriptor);
			if (failure.is_empty() && loaded.has(path.key)) { failure = _generate(path.key, key, config); }
			if (!failure.is_empty()) {
				Dictionary rejected;
				rejected["tool"] = path.key + "_" + key;
				rejected["reason"] = failure;
				Array(info["rejected"]).push_back(rejected);
				if (entry.script.is_valid() && !failed.has(entry.script->get_path().get_slice("::", 0))) { failed.push_back(entry.script->get_path().get_slice("::", 0)); }
				if (failure.begins_with("stale pin:") || (config->has_section_key(section, "pin") && (failure.begins_with("unknown script method") || failure.begins_with("unknown class or method")))) { Array(info["stale"]).push_back(rejected); stale_tools[path.key + "_" + key] = path.key; }
				WARN_PRINT("RAH: generated entry '" + key + "' refused: " + failure);
			} else {
				if (!config->has_section_key(section, "pin") || String(config->get_value(section, "pin")).is_empty()) { Array(info["unpinned"]).push_back(path.key + "_" + key); }
				for (const Dictionary &finding : entry.findings) {
					if (finding["kind"] == Variant("unscanned")) { Array(info["unscanned"]).push_back(path.key + "_" + key); }
					if (finding["kind"] == Variant("scan_limit") && !Array(info["scan_limited"]).has(path.key + "_" + key)) { Array(info["scan_limited"]).push_back(path.key + "_" + key); }
				}
				for (const String &warning : entry.warnings) {
					Dictionary item;
					item["tool"] = path.key + "_" + key;
					item["message"] = warning;
					Array(info["warnings"]).push_back(item);
					WARN_PRINT("RAH: entry '" + key + "': " + warning);
				}
			}
		}
		failed_sources[path.key] = failed;
		if (!replaced.is_empty()) { info["replaced_by_adapter"] = replaced; }
		// Build the same fingerprint with the post-refresh entry set.
		hash = FileAccess::get_md5(checked) + ":" + versions[path.key];
		for (const KeyValue<String, Entry> &entry : entries) {
			if (entry.value.addon != path.key) { continue; }
			if (entry.value.script.is_valid()) { hash += FileAccess::get_md5(entry.value.script->get_path().get_slice("::", 0)); }
			if (entry.value.script.is_null() || entry.value.compiled_method) { hash += native_method_fingerprint(entry.value.class_name, entry.value.method.name); }
		}
		for (const String &source : failed) { hash += FileAccess::get_md5(source); }
		fingerprints[path.key] = hash;
		next_states[path.key] = info;
	}
	states = next_states;
	refreshing = false;
}

Dictionary RAHGeneratedTools::draft(const Dictionary &p_args) {
	refresh();
	const String addon = p_args["addon"];
	if (!folders.has(addon)) { return Read::error("not_found", "unknown enabled project add-on"); }
	int limit, offset;
	if (!Read::integer(p_args, "limit", 100, 1, 500, limit) || !Read::integer(p_args, "offset", 0, 0, INT32_MAX, offset)) { return Read::error("bad_argument", "invalid inventory limit or offset"); }
	Vector<Entry> candidates;
	LocalVector<StringName> globals;
	ScriptServer::get_global_class_list(globals);
	for (const StringName &name : globals) {
		const String path = ScriptServer::get_global_class_path(name);
		if (!path.begins_with(folders[addon] + "/")) { continue; }
		Ref<Resource> resource;
		if (!_resource(path, resource).is_empty()) { continue; }
		Entry entry;
		entry.class_name = name;
		entry.script = resource;
		if (entry.script.is_valid()) { candidates.push_back(entry); }
	}
	GDExtensionManager *manager = GDExtensionManager::get_singleton();
	if (manager) {
		for (const String &path : manager->get_loaded_extensions()) {
			if (!path.begins_with(folders[addon] + "/")) { continue; }
			List<StringName> classes;
			ClassDB::get_extension_class_list(manager->get_extension(path), &classes);
			for (const StringName &name : classes) { Entry entry; entry.class_name = name; candidates.push_back(entry); }
		}
	}
	Array inventory;
	int total = 0;
	for (const Entry &candidate : candidates) {
		List<MethodInfo> methods;
		if (candidate.script.is_valid()) { candidate.script->get_script_method_list(&methods); }
		else { ClassDB::get_method_list(candidate.class_name, &methods, true); }
		for (const MethodInfo &method : methods) {
			const int index = total++;
			if (index < offset || inventory.size() >= limit) { continue; }
			Entry entry = candidate;
			entry.method = method;
			Dictionary item;
			item["class"] = entry.class_name;
			item["script"] = entry.script.is_valid() ? entry.script->get_path() : String();
			item["method"] = String(method.name);
			item["signature"] = Read::encode(Dictionary(method));
			item["static"] = bool(method.flags & METHOD_FLAG_STATIC);
			item["return_type"] = Variant::get_type_name(method.return_val.type);
			item["docs"] = _description(entry);
			item["side_effects"] = _rescan(entry.script, method.name, folders[addon]);
			inventory.push_back(item);
		}
	}
	Dictionary result;
	result["inventory"] = inventory;
	result["total"] = total;
	result["truncated"] = int64_t(offset) + limit < total;
	result["addon"] = addon;
	result["format"] = "[rah]\napi = 1\nid = \"" + addon + "\"\n\n[tool.example]\nclass = \"GlobalScriptClass\"\nmethod = \"method_name\"\nobject = \"\"\nannotations = {\"readOnlyHint\": false}\nrequires = []\n";
	result["porting_rule"] = "Call the add-on's own implementation with explicit arguments; do not copy its button logic. Prefer method documentation over description overrides; declare requires conservatively.";
	result["coverage"] = "calls the method, not the add-on's button";
	result["refusal_rules"] = "Only explicitly listed synchronous methods; no RID or variadic methods. Static native classes are refused; singleton allow-list and inherited-method refusals apply. Resources and Object addresses must stay in the workspace. Native resource targets require own instance methods of this add-on's loaded extension class; inherited Resource/Object APIs are refused. plugin:<id> and autoload:<Name> require this add-on's own tool-script methods; inherited EditorPlugin/Node/Object APIs are refused. Overlays add no rights.";
	result["drift_controls"] = "api defaults to 1; other versions refused. save writes signature/description pins and plugin_version. Stale pins refuse until explicitly saved/pinned; unpinned entries remain usable. Version changes revalidate and rescan. GDScript side-effect scanning is bounded and best effort; compiled methods are unscanned. An untested overlay does not establish button equivalence.";
	return result;
}

Dictionary RAHGeneratedTools::_save(const String &p_addon, const Ref<ConfigFile> &p_config, bool p_shipped) {
	if (!folders.has(p_addon)) { return Read::error("not_found", "unknown enabled project add-on"); }
	const String shipped = folders[p_addon].path_join("rah_tools.cfg");
	if (!p_shipped && FileAccess::exists(shipped)) { return Read::error("unsupported", "add-on ships its own manifest; overlay save refused"); }
	const Variant api = p_config->get_value("rah", "api", 1);
	if (api.get_type() != Variant::INT || int64_t(api) != 1) { return Read::error("unsupported", "unsupported manifest api; expected integer 1"); }
	const Variant id = p_config->get_value("rah", "id", p_addon);
	if (id.get_type() != Variant::STRING || String(id) != p_addon) { return Read::error("bad_argument", "manifest id must match add-on id"); }
	Array accepted, rejected;
	for (const String &section : p_config->get_sections()) {
		if (!section.begins_with("tool.")) { continue; }
		const String key = section.trim_prefix("tool.");
		Entry entry;
		Dictionary descriptor;
		const String failure = _prepare(p_addon, key, p_config, entry, descriptor, true);
		if (!failure.is_empty()) {
			Dictionary item;
			item["tool"] = p_addon + "_" + key;
			item["reason"] = failure;
			rejected.push_back(item);
			if (!p_shipped) { p_config->erase_section(section); }
		} else {
			p_config->set_value(section, "pin", _pin(entry, p_config, section));
			accepted.push_back(p_addon + "_" + key);
		}
	}
	Dictionary result;
	result["accepted"] = accepted;
	result["rejected"] = rejected;
	result["written"] = false;
	if (accepted.is_empty()) { return result; }
	p_config->set_value("rah", "api", 1);
	p_config->set_value("rah", "id", p_addon);
	p_config->set_value("rah", "plugin_version", versions[p_addon]);
	String path;
	Dictionary failure = Read::path(p_shipped ? shipped : "res://rah/addons/" + p_addon + "/rah_tools.cfg", path);
	if (!failure.is_empty()) { return failure; }
	String destination;
	failure = Read::existing_path(path, destination);
	if (!failure.is_empty() && Dictionary(failure.get("details", Dictionary())).get("code", "") != Variant("not_found")) { return failure; }
	if (DirAccess::make_dir_recursive_absolute(path.get_base_dir()) != OK) { return Read::error("save_failed", "could not create manifest folder"); }
	// Recheck after directory creation, before opening any destination.
	String checked;
	failure = Read::existing_path(path.get_base_dir(), checked, true);
	if (!failure.is_empty()) { return failure; }
	failure = Read::existing_path(path, checked);
	if (!failure.is_empty() && Dictionary(failure.get("details", Dictionary())).get("code", "") != Variant("not_found")) { return failure; }
	Ref<FileAccess> file = FileAccess::open(path, FileAccess::WRITE);
	if (file.is_null()) { return Read::error("save_failed", "could not open manifest"); }
	file->store_string(p_config->encode_to_text());
	file->flush();
	const Error error = file->get_error();
	file->close();
	if (error != OK || file->get_error() != OK) { return Read::error("save_failed", "could not write manifest"); }
	fingerprints.erase(p_addon);
	failed_sources.erase(p_addon);
	result["written"] = true;
	result["path"] = path;
	return result;
}

Dictionary RAHGeneratedTools::save(const Dictionary &p_args) {
	refresh();
	Ref<ConfigFile> config;
	config.instantiate();
	if (config->parse(p_args["text"]) != OK) { return Read::error("bad_argument", "manifest parse failed"); }
	return _save(p_args["addon"], config, false);
}

Dictionary RAHGeneratedTools::pin(const Dictionary &p_args) {
	refresh();
	const String addon = p_args["addon"];
	if (!folders.has(addon)) { return Read::error("not_found", "unknown enabled project add-on"); }
	const String shipped_path = folders[addon].path_join("rah_tools.cfg");
	const bool shipped = FileAccess::exists(shipped_path);
	String path;
	const Dictionary failure = Read::existing_path(shipped ? shipped_path : "res://rah/addons/" + addon + "/rah_tools.cfg", path);
	if (!failure.is_empty()) { return Read::error("not_found", "add-on has no manifest"); }
	Ref<ConfigFile> config;
	config.instantiate();
	if (config->load(path) != OK) { return Read::error("bad_argument", "manifest parse failed"); }
	return _save(addon, config, shipped);
}

Array RAHGeneratedTools::_recommend(const String &p_name, const String &p_addon, const String &p_reason) {
	Array result;
	if (p_reason.is_empty() || recommended.has(p_name)) { return result; }
	recommended.insert(p_name);
	Dictionary item;
	item["kind"] = "verified_adapter";
	item["addon"] = p_addon;
	item["tool"] = p_name;
	item["reason"] = p_reason;
	result.push_back(item);
	return result;
}

bool RAHGeneratedTools::stale_call(const String &p_name, Dictionary &r_output) {
	if (!stale_tools.has(p_name)) { return false; }
	if (!registry->enabled_addons.has(stale_tools[p_name])) {
		r_output["error"] = "add-on is hidden; use addons_enable";
		Dictionary details;
		details["code"] = "not_enabled";
		r_output["details"] = details;
		return true;
	}
	r_output["error"] = "generated entry has a stale pin; explicitly save or pin its manifest";
	Dictionary details;
	details["code"] = "stale";
	r_output["details"] = details;
	const Array recommendations = _recommend(p_name, stale_tools[p_name], "entry pin went stale");
	if (!recommendations.is_empty()) { r_output["recommendations"] = recommendations; }
	return true;
}

void RAHGeneratedTools::finish(const String &p_name, Variant &r_result, Dictionary &r_output) {
	// M6D-D18: a call that matched a verified recording's arguments and inputs is checked against its result.
	if (registry->adapters) { registry->adapters->after_call(p_name, r_result, r_output); }
	String addon, reason;
	if (const Observation *observation = observations.getptr(p_name)) {
		addon = observation->addon;
		reason = observation->reason;
		observations.erase(p_name);
	} else if (const Entry *entry = entries.getptr(p_name)) {
		addon = entry->addon;
		if (!entry->warnings.is_empty()) { reason = "side-effect rescan flagged this entry"; }
	} else { return; }
	RAHLogCapture *capture = RAHLogCapture::get_singleton();
	if (capture && capture->has_captured_error()) { reason = "errors logged during the generated call (window, not attributed)"; }
	if (RAHRegistry::is_error(r_result) && Dictionary(Dictionary(r_result).get("details", Dictionary())).get("code", "") == Variant("invariant_failed")) { reason = "invariant checker rolled back the generated call"; }
	const Array recommendations = _recommend(p_name, addon, reason);
	if (!recommendations.is_empty()) {
		Array merged = r_output.get("recommendations", Array());
		merged.append_array(recommendations);
		r_output["recommendations"] = merged;
	}
}
