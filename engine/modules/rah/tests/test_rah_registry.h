/**************************************************************************/
/*  test_rah_registry.h                                                   */
/**************************************************************************/
/*  Redot Application Harness (RAH). MIT License. See LICENSE.            */
/**************************************************************************/

#pragma once

#include "tests/test_macros.h"

#include "../rah_registry.h"
#include "../rah_core_tools.h"
#include "tests/core/config/test_project_settings.h"
#include "core/io/config_file.h"
#include "core/io/dir_access.h"
#include "../rah_call_context.h"

#include "core/io/json.h"
#include "core/object/callable_method_pointer.h"
#include "core/object/message_queue.h"
#include "core/os/os.h"
#include "modules/gdscript/gdscript_function.h"

#include <initializer_list>

namespace TestRAHRegistry {

Dictionary schema(const String &p_type) {
	Dictionary result;
	result["type"] = p_type;
	return result;
}

Dictionary descriptor(const Dictionary &p_schema = Dictionary()) {
	Dictionary result;
	result["name"] = "sample_tool";
	result["addon_id"] = "sample";
	result["description"] = "A test tool.";
	result["input_schema"] = p_schema;
	return result;
}

class Handler : public Object {
public:
	RAHRegistry *registry = nullptr;
	Variant result = Dictionary();
	bool remove_self = false;
	int calls = 0;
	bool defer = false;
	int changes = 0;
	void changed() { changes++; }

	Variant invoke(const Dictionary &p_arguments) {
		calls++;
		if (defer) {
			registry->defer_completion(callable_mp(this, &Handler::complete));
			return Dictionary();
		}
		if (remove_self) {
			registry->unregister_tools("sample");
		}
		return result;
	}

	Variant complete() { return result; }

	Dictionary fail(const Dictionary &p_arguments) {
		Dictionary details;
		details["field"] = "count";
		return registry->make_error("handler refused", details);
	}

	Dictionary with_context(const Dictionary &p_arguments, const Ref<RAHCallContext> &p_context) {
		Dictionary result;
		result["tool"] = p_context->get_tool_name();
		result["cancelled"] = p_context->is_cancelled();
		return result;
	}
};

void check_bad_descriptor(const Dictionary &p_descriptor, const Callable &p_handler);

// Isolated project configuration for the real add-on registration route.
struct AddonProject {
	String root = OS::get_singleton()->get_temp_path().path_join("rah-addon-test-" + itos(OS::get_singleton()->get_ticks_usec()));
	String previous = TestProjectSettingsInternalsAccessor::resource_path();
	Variant plugins = ProjectSettings::get_singleton()->get_setting("editor_plugins/enabled", Variant());
	AddonProject() {
		DirAccess::make_dir_recursive_absolute(root.path_join("addons/sample"));
		TestProjectSettingsInternalsAccessor::resource_path() = root;
		ProjectSettings::get_singleton()->set_setting("editor_plugins/enabled", PackedStringArray{ "res://addons/sample/plugin.cfg" });
	}
	~AddonProject() {
		ProjectSettings::get_singleton()->set_setting("editor_plugins/enabled", plugins);
		TestProjectSettingsInternalsAccessor::resource_path() = previous;
		Ref<DirAccess> dir = DirAccess::open(root);
		if (dir.is_valid()) {
			dir->erase_contents_recursive();
			DirAccess::remove_absolute(root);
		}
	}
	void manifest(const Variant &p_id) {
		Ref<ConfigFile> config;
		config.instantiate();
		config->set_value("rah", "id", p_id);
		REQUIRE(config->save("res://addons/sample/rah_tools.cfg") == OK);
	}
};

TEST_CASE("[RAH] Manifest-free folder ids normalize punctuation and detect collisions") {
	AddonProject project;
	RAHRegistry registry(RAHRegistry::TestOnly{});
	Handler handler;
	REQUIRE(DirAccess::make_dir_recursive_absolute("res://addons/Zylann.voxel") == OK);
	ProjectSettings::get_singleton()->set_setting("editor_plugins/enabled", PackedStringArray{ "res://addons/Zylann.voxel/plugin.cfg" });
	Dictionary d = descriptor();
	d["addon_id"] = "zylann_voxel";
	d["name"] = "zylann_voxel_query";
	CHECK(registry.register_tool(d, callable_mp(&handler, &Handler::invoke)) == OK);
	registry.unregister_tools("zylann_voxel");
	REQUIRE(DirAccess::make_dir_recursive_absolute("res://addons/zylann_voxel") == OK);
	ProjectSettings::get_singleton()->set_setting("editor_plugins/enabled", PackedStringArray{ "res://addons/Zylann.voxel/plugin.cfg", "res://addons/zylann_voxel/plugin.cfg" });
	ERR_PRINT_OFF;
	CHECK(registry.register_tool(d, callable_mp(&handler, &Handler::invoke)) == ERR_INVALID_PARAMETER);
	ERR_PRINT_ON;
}

TEST_CASE("[RAH] Compiled handlers declare an id belonging to an enabled project add-on") {
	AddonProject project;
	RAHRegistry registry(RAHRegistry::TestOnly{});
	Handler handler;
	const Callable callable = callable_mp(&handler, &Handler::invoke);
	Dictionary d = descriptor();
	Dictionary missing = d.duplicate();
	missing.erase("addon_id");
	check_bad_descriptor(missing, callable);
	Dictionary unknown = d.duplicate();
	unknown["addon_id"] = "other";
	unknown["name"] = "other_tool";
	check_bad_descriptor(unknown, callable);
	ProjectSettings::get_singleton()->set_setting("editor_plugins/enabled", PackedStringArray());
	check_bad_descriptor(d, callable);
	ProjectSettings::get_singleton()->set_setting("editor_plugins/enabled", PackedStringArray{ "res://addons/sample/plugin.cfg" });
	REQUIRE(registry.register_tool(d, callable) == OK);
	CHECK(registry.unregister_tools("sample") == 1);
	project.manifest("configured");
	check_bad_descriptor(d, callable);
	d["addon_id"] = "configured";
	d["name"] = "configured_tool";
	REQUIRE(registry.register_tool(d, callable) == OK);
	CHECK(registry.get_tool_descriptor("configured_tool")["addon_id"] == Variant("configured"));
	project.manifest(7);
	check_bad_descriptor(d, callable);
}

TEST_CASE("[RAH] Settings changes revoke compiled groups and abort their jobs") {
	MessageQueue queue;
	AddonProject project;
	RAHRegistry registry;
	Handler handler;
	REQUIRE(registry.connect("tools_changed", callable_mp(&handler, &Handler::changed)) == OK);
	Dictionary d = descriptor();
	d["long_running"] = true;
	Dictionary annotations;
	annotations["readOnlyHint"] = true;
	d["annotations"] = annotations;
	REQUIRE(registry.register_tool(d, callable_mp(&handler, &Handler::invoke)) == OK);
	REQUIRE_FALSE(RAHRegistry::is_error(registry.set_addons_enabled(Array{ "sample" }, true)));
	const Dictionary launched = registry.call_tool("sample_tool", Dictionary());
	REQUIRE(bool(launched["ok"]));
	Dictionary args;
	args["job"] = Dictionary(launched["result"])["job"];
	REQUIRE(registry.job_status(args)["state"] == Variant("running"));
	const int changes = handler.changes;
	// Unrelated settings notifications preserve a matching registration.
	ProjectSettings::get_singleton()->emit_signal("settings_changed");
	CHECK(registry.has_tool("sample_tool"));
	CHECK(handler.changes == changes);
	ProjectSettings::get_singleton()->set_setting("editor_plugins/enabled", PackedStringArray());
	ProjectSettings::get_singleton()->emit_signal("settings_changed");
	CHECK_FALSE(registry.has_tool("sample_tool"));
	CHECK(registry.get_addon_groups().is_empty());
	CHECK(handler.changes == changes + 1);
	CHECK(registry.job_status(args)["state"] == Variant("failed"));
	CHECK(Dictionary(Dictionary(registry.job_result(args))["details"])["code"] == Variant("owner_unregistered"));
	CHECK_FALSE(bool(registry.call_tool("sample_tool", Dictionary())["ok"]));
	CHECK(handler.calls == 0);
	ProjectSettings::get_singleton()->emit_signal("settings_changed");
	CHECK(handler.changes == changes + 1);
	// Re-enabling the plugin does not resurrect stale Callables or group visibility.
	ProjectSettings::get_singleton()->set_setting("editor_plugins/enabled", PackedStringArray{ "res://addons/sample/plugin.cfg" });
	ProjectSettings::get_singleton()->emit_signal("settings_changed");
	CHECK_FALSE(registry.has_tool("sample_tool"));
	REQUIRE(registry.register_tool(d, callable_mp(&handler, &Handler::invoke)) == OK);
	CHECK_FALSE(bool(Dictionary(registry.get_addon_groups()[0])["enabled"]));
}

TEST_CASE("[RAH] Compiled revocation matches manifest ids and preserves other and core tools") {
	AddonProject project;
	project.manifest("configured");
	RAHRegistry registry;
	Handler handler;
	Dictionary d = descriptor();
	d["name"] = "configured_tool";
	d["addon_id"] = "configured";
	REQUIRE(registry.register_tool(d, callable_mp(&handler, &Handler::invoke)) == OK);
	REQUIRE(registry.register_core_tool(descriptor(), callable_mp(&handler, &Handler::invoke)) == OK);
	DirAccess::make_dir_recursive_absolute("res://addons/other");
	ProjectSettings::get_singleton()->set_setting("editor_plugins/enabled", PackedStringArray{ "res://addons/sample/plugin.cfg", "res://addons/other/plugin.cfg" });
	d["name"] = "other_tool";
	d["addon_id"] = "other";
	REQUIRE(registry.register_tool(d, callable_mp(&handler, &Handler::invoke)) == OK);
	ProjectSettings::get_singleton()->set_setting("editor_plugins/enabled", PackedStringArray{ "res://addons/other/plugin.cfg" });
	ProjectSettings::get_singleton()->emit_signal("settings_changed");
	CHECK_FALSE(registry.has_tool("configured_tool"));
	CHECK(registry.has_tool("other_tool"));
	CHECK(registry.has_tool("sample_tool"));
}

TEST_CASE("[RAH] Script handler ids come from their path and optional manifest") {
	AddonProject project;
	RAHRegistry registry(RAHRegistry::TestOnly{});
	Handler handler;
	Ref<GDScript> script;
	script.instantiate();
	script->set_path("res://addons/sample/handler.gd");
	// Identity lookup only needs a script resource, not an executable instance.
	handler.set_script(script);
	REQUIRE(Ref<Script>(handler.get_script()).is_valid());
	const Callable callable = callable_mp(&handler, &Handler::invoke);
	Dictionary d = descriptor();
	d.erase("addon_id");
	REQUIRE(registry.register_tool(d, callable) == OK);
	CHECK(registry.get_tool_descriptor("sample_tool")["addon_id"] == Variant("sample"));
	registry.unregister_tools("sample");
	d["addon_id"] = "other";
	ERR_PRINT_OFF;
	CHECK(registry.register_tool(d, callable) == ERR_INVALID_PARAMETER);
	d["addon_id"] = "";
	CHECK(registry.register_tool(d, callable) == ERR_INVALID_PARAMETER);
	ERR_PRINT_ON;
	d["addon_id"] = "sample";
	REQUIRE(registry.register_tool(d, callable) == OK);
	registry.unregister_tools("sample");
	project.manifest("configured");
	ERR_PRINT_OFF;
	CHECK(registry.register_tool(d, callable) == ERR_INVALID_PARAMETER);
	ERR_PRINT_ON;
	d.erase("addon_id");
	d["name"] = "configured_tool";
	REQUIRE(registry.register_tool(d, callable) == OK);
	registry.unregister_tools("configured");
	script->set_path("res://outside/handler.gd");
	ERR_PRINT_OFF;
	CHECK(registry.register_tool(d, callable) == ERR_INVALID_PARAMETER);
	ERR_PRINT_ON;
}

TEST_CASE("[RAH] Add-on groups hide enable disable and preserve the core tools") {
	AddonProject project;
	RAHRegistry registry;
	RAHCoreTools core;
	core.register_tools(&registry);
	Handler handler;
	REQUIRE(registry.connect("tools_changed", callable_mp(&handler, &Handler::changed)) == OK);
	REQUIRE(registry.register_tool(descriptor(), callable_mp(&handler, &Handler::invoke)) == OK);
	CHECK(handler.changes == 1);
	CHECK(registry.get_mcp_tool_list().size() == 15);
	REQUIRE(registry.get_addon_groups().size() == 1);
	Dictionary group = registry.get_addon_groups()[0];
	CHECK(group["id"] == Variant("sample"));
	CHECK(group["tools"] == Variant(Array{ "sample_tool" }));
	CHECK_FALSE(bool(group["enabled"]));
	CHECK(Array(group["generated"]).is_empty());
	Dictionary call = registry.call_tool("sample_tool", Dictionary());
	CHECK_FALSE(bool(call["ok"]));
	CHECK_FALSE(bool(call["protocol_error"]));
	CHECK(Dictionary(call["details"])["code"] == Variant("not_enabled"));
	CHECK(String(call["error"]).contains("addons_enable"));
	CHECK(handler.calls == 0);
	Dictionary args;
	args["addons"] = Array{ "sample", "missing" };
	CHECK(RAHRegistry::is_error(registry.set_addons_enabled(args["addons"], true)));
	CHECK(registry.get_mcp_tool_list().size() == 15); // Validation is atomic.
	args["addons"] = Array{ "sample" };
	REQUIRE(bool(registry.call_tool("addons_enable", args)["ok"]));
	CHECK(handler.changes == 2);
	CHECK(registry.get_mcp_tool_list().size() == 16);
	CHECK(bool(registry.call_tool("sample_tool", Dictionary())["ok"]));
	CHECK(handler.calls == 1);
	CHECK(bool(Dictionary(registry.get_addon_groups()[0])["enabled"]));
	CHECK(Array(registry.call_tool("addons_list", Dictionary())["result"]) == registry.get_addon_groups());
	CHECK(bool(registry.call_tool("addons_enable", args)["ok"]));
	CHECK(handler.changes == 2); // Idempotent requests do not change the list.
	REQUIRE(bool(registry.call_tool("addons_disable", args)["ok"]));
	CHECK(handler.changes == 3);
	CHECK(registry.get_mcp_tool_list().size() == 15);
	for (const Dictionary &tool : registry.get_mcp_tool_list()) {
		CHECK(Array{ "host_info", "addons_list", "addons_enable", "addons_disable", "job_status", "job_result", "job_cancel", "job_list", "addons_manifest_draft", "addons_manifest_save", "addons_manifest_pin", "addons_adapter_draft", "addons_adapter_record", "addons_adapter_save", "addons_adapter_verify" }.has(tool["name"]));
	}
	call = registry.call_tool("sample_tool", Dictionary());
	CHECK_FALSE(bool(call["protocol_error"]));
	CHECK(Dictionary(call["details"])["code"] == Variant("not_enabled"));
	CHECK(handler.calls == 1);
	CHECK_FALSE(bool(Dictionary(registry.get_addon_groups()[0])["enabled"]));
	registry.set_addons_enabled(Array{ "sample" }, true);
	RAHRegistry fresh(RAHRegistry::TestOnly{});
	REQUIRE(fresh.register_tool(descriptor(), callable_mp(&handler, &Handler::invoke)) == OK);
	CHECK(fresh.get_mcp_tool_list().is_empty()); // Session state is not persisted.
	CHECK(registry.unregister_tools("sample") == 1);
	CHECK(registry.get_addon_groups().is_empty());
	REQUIRE(registry.register_tool(descriptor(), callable_mp(&handler, &Handler::invoke)) == OK);
	CHECK(registry.get_mcp_tool_list().size() == 15); // Re-registration starts hidden.
	Dictionary pending = descriptor();
	pending["name"] = "sample_pending";
	REQUIRE(registry.register_core_tool(pending, callable_mp(&handler, &Handler::invoke)) == OK);
	handler.registry = &registry;
	handler.defer = true;
	REQUIRE(bool(registry.call_tool("sample_pending", Dictionary())["deferred"]));
	CHECK(Dictionary(registry.call_tool("sample_tool", Dictionary())["details"])["code"] == Variant("not_enabled"));
	registry.complete_deferred();
}

TEST_CASE("[RAH] GPU-only tools refuse in data mode before dispatch") {
	for (const bool requirement : { false, true }) {
		RAHRegistry registry(RAHRegistry::TestOnly{});
		Handler handler;
		Dictionary d = descriptor();
		if (requirement) { d["requires"] = Array{ "gpu" }; }
		else { d["contexts"] = Array{ "gpu" }; }
		REQUIRE(registry.register_core_tool(d, callable_mp(&handler, &Handler::invoke)) == OK);
		const Dictionary result = registry.call_tool("sample_tool", Dictionary());
		CHECK(Dictionary(result["details"])["code"] == Variant("mode_required"));
		CHECK(Dictionary(result["details"])["mode"] == Variant("gpu"));
		CHECK(handler.calls == 0);
	}
}

TEST_CASE("[RAH] Two-argument handlers receive a call context") {
	RAHRegistry registry(RAHRegistry::TestOnly{});
	Handler handler;
	REQUIRE(registry.register_core_tool(descriptor(), callable_mp(&handler, &Handler::with_context)) == OK);
	const Dictionary call = registry.call_tool("sample_tool", Dictionary());
	REQUIRE(bool(call["ok"]));
	const Dictionary result = call["result"];
	CHECK(result["tool"] == Variant("sample_tool"));
	CHECK_FALSE(bool(result["cancelled"]));
}

TEST_CASE("[RAH] Native deferred completion retains its result and serializes calls") {
	RAHRegistry registry(RAHRegistry::TestOnly{});
	Handler handler;
	handler.registry = &registry;
	handler.defer = true;
	Dictionary result;
	result["saved"] = true;
	handler.result = result;
	REQUIRE(registry.register_core_tool(descriptor(), callable_mp(&handler, &Handler::invoke)) == OK);
	CHECK(bool(registry.call_tool("sample_tool", Dictionary())["deferred"]));
	CHECK(registry.has_deferred());
	const Dictionary busy = registry.call_tool("sample_tool", Dictionary());
	CHECK(Dictionary(busy["details"])["code"] == Variant("busy"));
	const Dictionary completed = registry.complete_deferred();
	CHECK_FALSE(registry.has_deferred());
	CHECK(bool(completed["ok"]));
	CHECK(Dictionary(completed["result"])["saved"] == Variant(true));
	CHECK(handler.calls == 1);
}

void check_bad_descriptor(const Dictionary &p_descriptor, const Callable &p_handler) {
	RAHRegistry registry(RAHRegistry::TestOnly{});
	ERR_PRINT_OFF;
	const Error err = registry.register_tool(p_descriptor, p_handler);
	ERR_PRINT_ON;
	CHECK(err == ERR_INVALID_PARAMETER);
	CHECK(registry.get_tool_names().is_empty());
}

TEST_CASE("[RAH] Registration accepts valid descriptors and preserves the singleton") {
	RAHRegistry *singleton = RAHRegistry::get_singleton();
	{
		RAHRegistry registry(RAHRegistry::TestOnly{});
		CHECK(RAHRegistry::get_singleton() == singleton);
		Handler handler;
		Dictionary d = descriptor();
		d["title"] = "Sample";
		d["contexts"] = Array{"data", "gpu", "live", "game"};
		d["requires"] = Array{"network", "person"};
		d["long_running"] = false;
		Dictionary annotations;
		annotations["readOnlyHint"] = true;
		annotations["destructiveHint"] = false;
		annotations["idempotentHint"] = true;
		annotations["openWorldHint"] = false;
		annotations["title"] = "Sample";
		d["annotations"] = annotations;
		REQUIRE(registry.register_core_tool(d, callable_mp(&handler, &Handler::invoke)) == OK);
		CHECK(registry.has_tool("sample_tool"));
		CHECK(registry.get_revision() == 1);
		ERR_PRINT_OFF;
		const Error duplicate = registry.register_core_tool(d, callable_mp(&handler, &Handler::invoke));
		ERR_PRINT_ON;
		CHECK(duplicate == ERR_ALREADY_EXISTS);
		CHECK(registry.unregister_tools("sample") == 1);
		CHECK(registry.get_revision() == 2);
	}
	CHECK(RAHRegistry::get_singleton() == singleton);
}

TEST_CASE("[RAH] Registration rejects descriptor types before conversion") {
	AddonProject project;
	Handler handler;
	const Callable callable = callable_mp(&handler, &Handler::invoke);
	for (const char *key : { "name", "addon_id", "title", "description", "input_schema", "output_schema", "annotations", "contexts", "requires", "long_running" }) {
		Dictionary d = descriptor();
		d[key] = 7;
		check_bad_descriptor(d, callable);
	}
	Dictionary d = descriptor();
	d[7] = "invalid key";
	check_bad_descriptor(d, callable);
	d = descriptor();
	d["unknown"] = true;
	check_bad_descriptor(d, callable);
	d = descriptor();
	d["name"] = "Invalid Name";
	check_bad_descriptor(d, callable);
	d = descriptor();
	d["addon_id"] = "other";
	check_bad_descriptor(d, callable);
	d = descriptor();
	d["description"] = " ";
	check_bad_descriptor(d, callable);
	check_bad_descriptor(descriptor(), Callable());
	for (const char *key : { "contexts", "requires" }) {
		d = descriptor();
		d[key] = Array{7};
		check_bad_descriptor(d, callable);
		d[key] = Array{"unsupported"};
		check_bad_descriptor(d, callable);
	}
	for (const char *key : { "readOnlyHint", "destructiveHint", "idempotentHint", "openWorldHint", "title", "unknown" }) {
		d = descriptor();
		Dictionary annotations;
		annotations[key] = String(key) == "title" ? Variant(false) : Variant("yes");
		d["annotations"] = annotations;
		check_bad_descriptor(d, callable);
	}
	d = descriptor();
	Dictionary annotations;
	annotations[7] = true;
	d["annotations"] = annotations;
	check_bad_descriptor(d, callable);
}

TEST_CASE("[RAH] Capability requirements are validated and denied before dispatch") {
	AddonProject project;
	RAHRegistry registry(RAHRegistry::TestOnly{});
	Handler handler;
	Dictionary d = descriptor();
	d["requires"] = Array{ "network", "dependency:sdk", "secrets" };
	REQUIRE(registry.register_core_tool(d, callable_mp(&handler, &Handler::invoke)) == OK);
	const bool was_set = OS::get_singleton()->has_environment("RAH_DENY");
	const String previous = OS::get_singleton()->get_environment("RAH_DENY");
	OS::get_singleton()->set_environment("RAH_DENY", " network, network, dependency:other ");
	const Dictionary denied = registry.call_tool("sample_tool", Dictionary());
	CHECK_FALSE(bool(denied["ok"]));
	CHECK(Dictionary(denied["details"])["code"] == Variant("denied"));
	CHECK(Dictionary(denied["details"])["capability"] == Variant("network"));
	CHECK(handler.calls == 0);
	CHECK(registry.get_denied_capabilities().size() == 2);
	if (was_set) {
		OS::get_singleton()->set_environment("RAH_DENY", previous);
	} else {
		OS::get_singleton()->unset_environment("RAH_DENY");
	}
	d = descriptor();
	d["requires"] = Array{ "dependency:" };
	check_bad_descriptor(d, callable_mp(&handler, &Handler::invoke));
}

TEST_CASE("[RAH] Registration rejects malformed schema definitions") {
	AddonProject project;
	Handler handler;
	const Callable callable = callable_mp(&handler, &Handler::invoke);
	for (const char *key : { "properties", "required", "items", "enum", "additionalProperties", "title", "description", "type", "unknown" }) {
		Dictionary input = schema("object");
		input[key] = 7;
		check_bad_descriptor(descriptor(input), callable);
	}
	Dictionary input = schema("object");
	Dictionary props;
	props[7] = schema("string");
	input["properties"] = props;
	check_bad_descriptor(descriptor(input), callable);
	props.clear();
	props["count"] = schema("integer");
	input["properties"] = props;
	for (const Array &required : { Array{7}, Array{"missing"}, Array{"count", "count"} }) {
		input["required"] = required;
		check_bad_descriptor(descriptor(input), callable);
	}
	input = schema("object");
	input[7] = true;
	check_bad_descriptor(descriptor(input), callable);
	for (const Dictionary &output : { Dictionary(), schema("string"), schema("array") }) {
		Dictionary d = descriptor();
		d["output_schema"] = output;
		check_bad_descriptor(d, callable);
	}
}

TEST_CASE("[RAH] Strict arguments name unknown missing mistyped and fractional values") {
	RAHRegistry registry(RAHRegistry::TestOnly{});
	Handler handler;
	Dictionary input = schema("object");
	Dictionary props;
	props["count"] = schema("integer");
	props["enabled"] = schema("boolean");
	input["properties"] = props;
	input["required"] = Array{"count"};
	REQUIRE(registry.register_core_tool(descriptor(input), callable_mp(&handler, &Handler::invoke)) == OK);
	Dictionary args;
	Dictionary call = registry.call_tool("sample_tool", args);
	CHECK(String(call["error"]) == "sample_tool: missing required argument 'count'");
	args["count"] = 1;
	args["other"] = 1;
	call = registry.call_tool("sample_tool", args);
	CHECK(bool(call["protocol_error"]));
	CHECK(String(call["error"]).begins_with("sample_tool: no argument 'other'"));
	args.erase("other");
	args["count"] = "one";
	call = registry.call_tool("sample_tool", args);
	CHECK(String(call["error"]) == "sample_tool: argument 'count' must be an integer, got string");
	args["count"] = 1.5;
	call = registry.call_tool("sample_tool", args);
	CHECK(String(call["error"]) == "sample_tool: argument 'count' must be an integer, got a non-integer number (1.5)");
	args["count"] = 1.0;
	CHECK(bool(registry.call_tool("sample_tool", args)["ok"]));
	args["enabled"] = 1;
	call = registry.call_tool("sample_tool", args);
	CHECK(String(call["error"]) == "sample_tool: argument 'enabled' must be a boolean, got number");
	args["count"] = true;
	call = registry.call_tool("sample_tool", args);
	CHECK(String(call["error"]).contains("must be an integer, got boolean"));
}

TEST_CASE("[RAH] Enums compare JSON numbers recursively and keep booleans distinct") {
	Dictionary number = schema("integer");
	number["enum"] = Array{1, 2};
	CHECK(RAHRegistry::validate_value(1.0, number, "count").is_empty());
	CHECK_FALSE(RAHRegistry::validate_value(true, number, "count").is_empty());
	CHECK_FALSE(RAHRegistry::validate_value(3, number, "count").is_empty());
	RAHRegistry registry(RAHRegistry::TestOnly{});
	Handler handler;
	Dictionary input = schema("object");
	Dictionary props;
	props["count"] = number;
	input["properties"] = props;
	REQUIRE(registry.register_core_tool(descriptor(input), callable_mp(&handler, &Handler::invoke)) == OK);
	CHECK(bool(registry.call_tool("sample_tool", JSON::parse_string("{\"count\":1}"))["ok"]));
	Dictionary native;
	native["count"] = Array{1, 2};
	Dictionary parsed;
	parsed["count"] = Array{1.0, 2.0};
	Dictionary compound;
	compound["enum"] = Array{native};
	compound["additionalProperties"] = true;
	CHECK(RAHRegistry::validate_value(parsed, compound, "value").is_empty());
	parsed["count"] = Array{true, 2.0};
	CHECK_FALSE(RAHRegistry::validate_value(parsed, compound, "value").is_empty());
	Dictionary large;
	large["enum"] = Array{int64_t(9007199254740993LL)};
	CHECK_FALSE(RAHRegistry::validate_value(9007199254740992.0, large, "value").is_empty());
}

TEST_CASE("[RAH] Nested argument paths escape dotted and bracketed components") {
	Dictionary item = schema("object");
	Dictionary props;
	props["b.c"] = schema("integer");
	props["b[d]"] = schema("integer");
	item["properties"] = props;
	Dictionary array = schema("array");
	array["items"] = item;
	Dictionary args;
	args["b.c"] = 1.5;
	CHECK(RAHRegistry::validate_value(Array{args}, array, "a") == "field 'a[0][\"b.c\"]' must be an integer, got a non-integer number (1.5)");
	CHECK(RAHRegistry::validate_value(args, item, "") == "argument '[\"b.c\"]' must be an integer, got a non-integer number (1.5)");
	args.clear();
	args["b[d]"] = "wrong";
	CHECK(RAHRegistry::validate_value(args, item, "a") == "field 'a[\"b[d]\"]' must be an integer, got string");
	args.clear();
	args["unknown.key"] = true;
	CHECK(RAHRegistry::validate_value(args, item, "a").begins_with("no field 'a[\"unknown.key\"]'"));
}

TEST_CASE("[RAH] Schemas normalize recursively without mutating registration input") {
	RAHRegistry registry(RAHRegistry::TestOnly{});
	Handler handler;
	Dictionary input = schema("object");
	Dictionary props;
	props["object"] = Dictionary();
	Dictionary array = schema("array");
	array["items"] = schema("object");
	props["array"] = array;
	Dictionary open = schema("object");
	open["additionalProperties"] = true;
	props["open"] = open;
	Dictionary extra = schema("object");
	extra["additionalProperties"] = schema("integer");
	props["extra"] = extra;
	input["properties"] = props;
	REQUIRE(registry.register_core_tool(descriptor(input), callable_mp(&handler, &Handler::invoke)) == OK);
	CHECK_FALSE(input.has("additionalProperties"));
	const Dictionary normalized = registry.get_tool_descriptor("sample_tool")["input_schema"];
	CHECK_FALSE(bool(normalized["additionalProperties"]));
	const Dictionary nested = normalized["properties"];
	CHECK_FALSE(bool(Dictionary(nested["object"])["additionalProperties"]));
	CHECK_FALSE(bool(Dictionary(Dictionary(nested["array"])["items"])["additionalProperties"]));
	CHECK(bool(Dictionary(nested["open"])["additionalProperties"]));
	CHECK_FALSE(bool(Dictionary(Dictionary(nested["extra"])["additionalProperties"])["additionalProperties"]));
	const Array advertised = registry.get_mcp_tool_list();
	CHECK(Dictionary(advertised[0])["inputSchema"] == Variant(normalized));
	Dictionary args;
	Dictionary extra_args;
	extra_args["anything"] = 1.0;
	args["extra"] = extra_args;
	CHECK(bool(registry.call_tool("sample_tool", args)["ok"]));
	extra_args["anything"] = 1.5;
	CHECK(String(registry.call_tool("sample_tool", args)["error"]).contains("extra.anything"));
	args.clear();
	args["open"] = extra_args;
	CHECK(bool(registry.call_tool("sample_tool", args)["ok"]));
	args["object"] = extra_args;
	CHECK(bool(registry.call_tool("sample_tool", args)["protocol_error"]));
}

TEST_CASE("[RAH] Tool dispatch handles success errors null arguments and self removal") {
	RAHRegistry registry(RAHRegistry::TestOnly{});
	Handler handler;
	handler.registry = &registry;
	Dictionary value;
	value["count"] = 2;
	handler.result = value;
	REQUIRE(registry.register_core_tool(descriptor(), callable_mp(&handler, &Handler::invoke)) == OK);
	Dictionary call = registry.call_tool("sample_tool", Dictionary());
	CHECK(bool(call["ok"]));
	CHECK(call["result"] == Variant(value));
	for (const Variant &args : { Variant(), Variant(1), Variant("bad"), Variant(Array()) }) {
		call = registry.call_tool("sample_tool", args);
		CHECK_FALSE(bool(call["ok"]));
		CHECK(bool(call["protocol_error"]));
		CHECK(String(call["error"]) == "arguments must be an object");
	}
	CHECK(handler.calls == 1);
	CHECK(bool(registry.call_tool("missing", Dictionary())["protocol_error"]));
	handler.remove_self = true;
	CHECK(bool(registry.call_tool("sample_tool", Dictionary())["ok"]));
	CHECK_FALSE(registry.has_tool("sample_tool"));
	REQUIRE(registry.register_core_tool(descriptor(), callable_mp(&handler, &Handler::fail)) == OK);
	call = registry.call_tool("sample_tool", Dictionary());
	CHECK_FALSE(bool(call["ok"]));
	CHECK_FALSE(bool(call["protocol_error"]));
	CHECK(String(call["error"]) == "handler refused");
	CHECK(String(Dictionary(call["details"])["field"]) == "count");
}

TEST_CASE("[RAH] Output schemas require dictionary results and validate their fields") {
	RAHRegistry registry(RAHRegistry::TestOnly{});
	Handler handler;
	handler.registry = &registry;
	Dictionary output = schema("object");
	Dictionary props;
	props["count"] = schema("integer");
	output["properties"] = props;
	output["required"] = Array{"count"};
	Dictionary d = descriptor();
	d["output_schema"] = output;
	REQUIRE(registry.register_core_tool(d, callable_mp(&handler, &Handler::invoke)) == OK);
	Dictionary result;
	result["count"] = 2.0;
	handler.result = result;
	CHECK(bool(registry.call_tool("sample_tool", Dictionary())["ok"]));
	result["count"] = "bad";
	handler.result = result;
	Dictionary call = registry.call_tool("sample_tool", Dictionary());
	CHECK_FALSE(bool(call["ok"]));
	CHECK_FALSE(bool(call["protocol_error"]));
	CHECK(String(call["error"]).contains("result.count"));
	result.clear();
	handler.result = result;
	CHECK(String(registry.call_tool("sample_tool", Dictionary())["error"]).contains("missing required field 'result.count'"));
	handler.result = 2;
	CHECK(String(registry.call_tool("sample_tool", Dictionary())["error"]).contains("result must be an object"));
	handler.result = registry.make_error("expected tool error");
	CHECK(String(registry.call_tool("sample_tool", Dictionary())["error"]) == "expected tool error");
	// Output validation still uses the copied descriptor after self-removal.
	handler.remove_self = true;
	handler.result = Dictionary();
	CHECK(String(registry.call_tool("sample_tool", Dictionary())["error"]).contains("result.count"));
	CHECK_FALSE(registry.has_tool("sample_tool"));
}


TEST_CASE("[RAH] Write output schemas advertise every pipeline key and preserve strict handler fields") {
	RAHRegistry registry(RAHRegistry::TestOnly{});
	Handler handler;
	Dictionary d = descriptor();
	Dictionary output = schema("object");
	Dictionary props;
	props["count"] = schema("integer");
	output["properties"] = props;
	output["required"] = Array{ "count" };
	d["output_schema"] = output;
	REQUIRE(registry.register_core_tool(d, callable_mp(&handler, &Handler::invoke)) == OK);
	const Dictionary advertised = Dictionary(registry.get_mcp_tool_list()[0])["outputSchema"];
	const Dictionary fields = advertised["properties"];
	for (const String &key : { String("transaction"), String("new_warnings"), String("invariants"), String("dependents_checked"), String("dependents_capped"), String("stale_scenes"), String("stale_scripts"), String("restart_recommended"), String("save_warnings"), String("notices"), String("recommendations") }) {
		CHECK(fields.has(key));
	}
	Dictionary result;
	result["count"] = 1;
	result["transaction"] = Variant();
	result["new_warnings"] = Array();
	Dictionary report;
	report["valid"] = true;
	result["invariants"] = report;
	CHECK(RAHRegistry::validate_value(result, advertised, "result").is_empty());
	result["undeclared"] = true;
	CHECK_FALSE(RAHRegistry::validate_value(result, advertised, "result").is_empty());
}

TEST_CASE("[RAH] Undeclared handler outputs keep their original scalar contract") {
	RAHRegistry registry(RAHRegistry::TestOnly{});
	Handler handler;
	handler.result = 7;
	REQUIRE(registry.register_core_tool(descriptor(), callable_mp(&handler, &Handler::invoke)) == OK);
	const Dictionary call = registry.call_tool("sample_tool", Dictionary());
	CHECK(bool(call["ok"]));
	CHECK(call["result"] == Variant(7));
	CHECK(Dictionary(registry.get_tool_descriptor("sample_tool")["output_schema"]).has("properties"));
}

TEST_CASE("[RAH] Async handlers return unsupported before output validation") {
	RAHRegistry registry(RAHRegistry::TestOnly{});
	Handler handler;
	Ref<GDScriptFunctionState> state;
	state.instantiate();
	handler.result = state;
	Dictionary d = descriptor();
	d["output_schema"] = schema("object");
	REQUIRE(registry.register_core_tool(d, callable_mp(&handler, &Handler::invoke)) == OK);
	const Dictionary call = registry.call_tool("sample_tool", Dictionary());
	CHECK_FALSE(bool(call["ok"]));
	CHECK(Dictionary(call["details"])["code"] == Variant("unsupported"));
	CHECK(String(call["error"]).contains("jobs"));
}

} // namespace TestRAHRegistry
