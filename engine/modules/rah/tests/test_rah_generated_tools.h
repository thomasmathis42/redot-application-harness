/**************************************************************************/
/*  test_rah_generated_tools.h                                            */
/**************************************************************************/
/*  Redot Application Harness (RAH). MIT License. See LICENSE.            */
/**************************************************************************/

#pragma once

#include "../rah_generated_tools.h"
#include "test_rah_registry.h"
#include "test_rah_transactions.h"
#include "test_rah_node_tools.h"
#include "test_rah_file_tools.h"
#include "test_rah_animation_tools.h"
#include "test_rah_log_capture.h"
#include "modules/gdscript/gdscript.h"
#include "core/io/resource_saver.h"

struct RAHGeneratedToolsTestAccess {
	static Array warnings(const Array &p_findings, const Dictionary &p_descriptor) { return RAHGeneratedTools::_scan_warnings(p_findings, p_descriptor); }
	static String pin(const MethodInfo &p_method, const Variant &p_description = Variant()) {
		RAHGeneratedTools::Entry entry;
		entry.class_name = "TestClass";
		entry.method = p_method;
		Ref<ConfigFile> config;
		config.instantiate();
		if (p_description.get_type() != Variant::NIL) { config->set_value("tool.test", "description", p_description); }
		return RAHGeneratedTools::_pin(entry, config, "tool.test");
	}
	static Array rescan(const Ref<Script> &p_script, const String &p_method, const String &p_folder) { return RAHGeneratedTools::_rescan(p_script, p_method, p_folder); }
	static String schema(const MethodInfo &p_info, Dictionary &r_schema) { return RAHGeneratedTools::_schema(p_info, r_schema); }
	static Dictionary argument(const PropertyInfo &p_info, Variant &r_value) { return RAHGeneratedTools::_argument(p_info, r_value); }
	static Dictionary finish(RAHRegistry &p_registry, const String &p_tool, const Dictionary &p_args) {
		const RAHRegistry::Tool tool = p_registry.tools[p_tool];
		const Variant result = tool.handler.call(p_args);
		Dictionary output;
		output["ok"] = false;
		return p_registry._finish_call(p_tool, p_args, result, tool.handler_output_schema, true, output, false);
	}
};

namespace TestRAHGeneratedTools {

struct Warnings {
	Vector<String> lines;
	ErrorHandlerList handler;
	static void record(void *p_data, const char *, const char *, int, const char *p_error, const char *p_message, bool, ErrorHandlerType p_type) {
		if (p_type == ERR_HANDLER_WARNING) {
			static_cast<Warnings *>(p_data)->lines.push_back(String::utf8(p_message && *p_message ? p_message : p_error));
		}
	}
	Warnings() { handler.errfunc = record; handler.userdata = this; add_error_handler(&handler); }
	~Warnings() { remove_error_handler(&handler); }
};

struct Fixture {
	TestRAHTransactions::Workspace workspace;
	Variant previous = ProjectSettings::get_singleton()->get_setting("editor_plugins/enabled", Variant());
	RAHRegistry registry;
	String manifest = "res://addons/generated/rah_tools.cfg";
	Fixture() {
		// The plain unit runner does not initialize language globals as the editor does.
		for (const String &name : { String("Resource"), String("Node"), String("FileAccess"), String("EditorPlugin") }) {
			if (!GDScriptLanguage::get_singleton()->get_global_map().has(name)) {
				Ref<GDScriptNativeClass> type = memnew(GDScriptNativeClass(name));
				GDScriptLanguage::get_singleton()->add_global_constant(name, type);
			}
		}
		REQUIRE(DirAccess::make_dir_recursive_absolute("res://addons/generated") == OK);
		workspace.write("res://addons/generated/plugin.cfg", "[plugin]\nname=\"Generated fixture\"\n");
		ProjectSettings::get_singleton()->set_setting("editor_plugins/enabled", PackedStringArray{ "res://addons/generated/plugin.cfg" });
		workspace.write("res://generated_fixture.gd", "@tool\nclass_name RAHGeneratedFixture\nextends Resource\n\n## Adds two integers.\nstatic func add(a: int, b: int = 2) -> int:\n\treturn a + b\n\n## Returns the sum of the stored integers.\nfunc total() -> int:\n\treturn 7\n\n## Records an integer.\nstatic func write(value: int) -> int:\n\tvar file = FileAccess.open(\"res://generated.txt\", FileAccess.WRITE)\n\tfile.store_string(str(value))\n\treturn value\n");
		ScriptServer::add_global_class("RAHGeneratedFixture", "Resource", "GDScript", "res://generated_fixture.gd", false, true);
	}
	~Fixture() {
		registry.unregister_tools("generated");
		ScriptServer::remove_global_class("RAHGeneratedFixture");
		ProjectSettings::get_singleton()->set_setting("editor_plugins/enabled", previous);
	}

	void configure(const String &p_sections) {
		workspace.write(manifest, "[rah]\nid=\"generated\"\n" + p_sections);
		registry.refresh_generated_tools();
	}
	void enable() {
		CHECK_FALSE(RAHRegistry::is_error(registry.set_addons_enabled(Array{ "generated" }, true)));
	}
	Dictionary call(const String &p_tool, const Dictionary &p_args = Dictionary()) {
		const Dictionary output = registry.call_tool(p_tool, p_args);
		CHECK(bool(output.get("ok", false)));
		return output.get("result", Dictionary());
	}
};

String entry(const String &p_key, const String &p_class, const String &p_method, const String &p_object = "", const String &p_extra = "") {
	return "\n[tool." + p_key + "]\nclass=\"" + p_class + "\"\nmethod=\"" + p_method + "\"\nobject=\"" + p_object + "\"\nannotations={\"readOnlyHint\":true}\n" + p_extra;
}

TEST_CASE("[RAH] Generated schemas preserve method types defaults and strict Object addresses") {
	MethodInfo method("test");
	method.arguments.push_back(PropertyInfo(Variant::BOOL, "flag"));
	method.arguments.push_back(PropertyInfo(Variant::INT, "count"));
	method.arguments.push_back(PropertyInfo(Variant::FLOAT, "weight"));
	method.arguments.push_back(PropertyInfo(Variant::STRING, "label"));
	method.arguments.push_back(PropertyInfo(Variant::OBJECT, "resource", PROPERTY_HINT_RESOURCE_TYPE, "Resource"));
	method.arguments.write[4].class_name = "Resource";
	PropertyInfo node(Variant::OBJECT, "node");
	node.class_name = "Node";
	method.arguments.push_back(node);
	method.arguments.push_back(PropertyInfo(Variant::NIL, "fallback"));
	method.default_arguments.push_back(Variant());
	Dictionary schema;
	CHECK(RAHGeneratedToolsTestAccess::schema(method, schema).is_empty());
	CHECK_FALSE(bool(schema["additionalProperties"]));
	CHECK(Array(schema["required"]) == Array{ "flag", "count", "weight", "label", "resource", "node" });
	const Dictionary props = schema["properties"];
	for (const String &name : { String("flag"), String("count"), String("weight"), String("label"), String("resource"), String("node") }) {
		CHECK(Dictionary(props[name]).has("type"));
	}
	CHECK(Dictionary(props["flag"])["type"] == Variant("boolean"));
	CHECK(Dictionary(props["count"])["type"] == Variant("integer"));
	CHECK(Dictionary(props["weight"])["type"] == Variant("number"));
	CHECK(Dictionary(props["resource"])["type"] == Variant("string"));
	CHECK(Dictionary(props["node"])["required"] == Variant(Array{ "scene", "node" }));
	CHECK_FALSE(Dictionary(props["fallback"]).has("type"));
	CHECK(bool(Dictionary(props["fallback"])["additionalProperties"]));
	CHECK(Dictionary(props["fallback"])["default"].get_type() == Variant::NIL);
	method.arguments.push_back(PropertyInfo(Variant::RID, "rid"));
	CHECK(RAHGeneratedToolsTestAccess::schema(method, schema).contains("RID arguments"));
	method.arguments.remove_at(method.arguments.size() - 1);
	method.return_val.type = Variant::RID;
	CHECK(RAHGeneratedToolsTestAccess::schema(method, schema).contains("RID return"));
}

TEST_CASE("[RAH] Generated static singleton resource methods use docs defaults encoder and group visibility") {
	Fixture fixture;
	fixture.configure(entry("add", "RAHGeneratedFixture", "add") + entry("setting", "ProjectSettings", "get_setting", "singleton:ProjectSettings") + entry("total", "RAHGeneratedFixture", "total", "resource:res://data.tres"));
	Ref<Resource> script = ResourceLoader::load("res://generated_fixture.gd", "Script");
	REQUIRE(script.is_valid());
	Ref<Resource> data;
	data.instantiate();
	data->set_script(script);
	REQUIRE(ResourceSaver::save(data, "res://data.tres") == OK);
	CHECK(fixture.registry.get_addon_groups().size() == 1);
	CHECK(fixture.registry.get_mcp_tool_list().is_empty());
	fixture.enable();
	REQUIRE(fixture.registry.has_tool("generated_add"));
	REQUIRE(fixture.registry.has_tool("generated_total"));
	CHECK(fixture.registry.get_tool_descriptor("generated_add")["description"] == Variant("Adds two integers."));
	CHECK(fixture.registry.get_tool_descriptor("generated_total")["description"] == Variant("Returns the sum of the stored integers."));
	CHECK(String(fixture.registry.get_tool_descriptor("generated_setting")["description"]).begins_with("Returns the value of the setting"));
	CHECK(Array(Dictionary(fixture.registry.get_addon_groups()[0])["generated"]).size() == 3);
	Dictionary args;
	args["a"] = 3;
	CHECK(fixture.call("generated_add", args)["value"] == Variant(5));
	CHECK(fixture.call("generated_total")["value"] == Variant(7));
	args.clear();
	args["name"] = "generated/absent";
	Dictionary fallback;
	fallback["nested"] = Array{ 1, true };
	args["default_value"] = fallback;
	CHECK(fixture.call("generated_setting", args)["value"] == Variant(fallback));
	CHECK_FALSE(RAHRegistry::is_error(fixture.registry.set_addons_enabled(Array{ "generated" }, false)));
	CHECK(fixture.registry.get_mcp_tool_list().is_empty());
	CHECK(Dictionary(fixture.registry.call_tool("generated_add", args)["details"])["code"] == Variant("not_enabled"));
	CHECK(fixture.registry.unregister_tools("generated") == 3);
}

TEST_CASE("[RAH] Generated manifests reload changed added removed entries without removing manual tools") {
	Fixture fixture;
	fixture.configure(entry("setting", "ProjectSettings", "get_setting", "singleton:ProjectSettings", "description=\"First description.\"\n"));
	TestRAHRegistry::Handler handler;
	Dictionary manual = TestRAHRegistry::descriptor();
	manual["name"] = "generated_manual";
	manual["addon_id"] = "generated";
	REQUIRE(fixture.registry.register_tool(manual, callable_mp(&handler, &TestRAHRegistry::Handler::invoke)) == OK);
	fixture.enable();
	const uint64_t first = fixture.registry.get_revision();
	fixture.registry.refresh_generated_tools();
	CHECK(fixture.registry.get_revision() == first);
	CHECK(fixture.registry.get_tool_descriptor("generated_setting")["description"] == Variant("First description."));
	fixture.configure(entry("setting", "ProjectSettings", "get_setting", "singleton:ProjectSettings", "description=\"New description.\"\n") + entry("add", "RAHGeneratedFixture", "add"));
	CHECK(fixture.registry.get_revision() > first);
	CHECK(fixture.registry.get_tool_descriptor("generated_setting")["description"] == Variant("New description."));
	CHECK(fixture.registry.has_tool("generated_add"));
	fixture.configure(entry("add", "RAHGeneratedFixture", "add"));
	CHECK_FALSE(fixture.registry.has_tool("generated_setting"));
	CHECK(fixture.registry.has_tool("generated_manual"));
	CHECK_FALSE(RAHRegistry::is_error(fixture.registry.set_addons_enabled(Array{ "generated" }, false)));
	fixture.configure(entry("setting", "ProjectSettings", "get_setting", "singleton:ProjectSettings"));
	CHECK_FALSE(fixture.registry.has_tool("generated_add"));
	CHECK(fixture.registry.has_tool("generated_setting"));
	CHECK(fixture.registry.get_mcp_tool_list().is_empty());
	REQUIRE(DirAccess::remove_absolute(fixture.manifest) == OK);
	fixture.registry.refresh_generated_tools();
	CHECK_FALSE(fixture.registry.has_tool("generated_setting"));
	CHECK(fixture.registry.has_tool("generated_manual"));
}

TEST_CASE("[RAH] Invalid generated entries warn with keys while valid entries still generate") {
	Fixture fixture;
	Warnings warnings;
	fixture.configure(entry("valid", "ProjectSettings", "get_setting", "singleton:ProjectSettings") +
			entry("unknown_class", "RAHMissingClass", "missing") + entry("unknown_method", "Resource", "missing") +
			entry("unknown_key", "ProjectSettings", "get_setting", "singleton:ProjectSettings", "typo=true\n") +
			entry("bad_object", "ProjectSettings", "get_setting", "invalid") +
			entry("bad_singleton", "Resource", "get_path", "singleton:ProjectSettings") +
			entry("bad_resource", "Resource", "get_path", "resource:user://private.tres") +
			entry("nonstatic", "Resource", "get_path") + entry("rid", "Resource", "get_rid", "resource:res://none.tres"));
	ERR_PRINT_OFF;
	fixture.enable();
	ERR_PRINT_ON;
	CHECK(fixture.registry.has_tool("generated_valid"));
	CHECK(Array(Dictionary(fixture.registry.get_addon_groups()[0])["generated"]).size() == 1);
	for (const String &key : { String("unknown_class"), String("unknown_method"), String("unknown_key"), String("bad_object"), String("bad_singleton"), String("bad_resource"), String("nonstatic"), String("rid") }) {
		CHECK_FALSE(fixture.registry.has_tool("generated_" + key));
		bool found = false;
		for (const String &line : warnings.lines) {
			found = found || line.contains("entry '" + key + "'");
		}
		CHECK(found);
	}
}

TEST_CASE("[RAH] Generated Object conversion resolves resources and refuses escaping or malformed addresses") {
	Fixture fixture;
	Ref<Resource> resource;
	resource.instantiate();
	REQUIRE(ResourceSaver::save(resource, "res://plain.tres") == OK);
	PropertyInfo type(Variant::OBJECT, "input");
	type.class_name = "Resource";
	Variant value = "res://plain.tres";
	CHECK(RAHGeneratedToolsTestAccess::argument(type, value).is_empty());
	CHECK(Object::cast_to<Resource>((Object *)value) != nullptr);
	for (const String &path : { String("user://private.tres"), String("res://../private.tres"), String("res://missing.tres") }) {
		value = path;
		CHECK_FALSE(RAHGeneratedToolsTestAccess::argument(type, value).is_empty());
	}
	type.class_name = "Node";
	value = "res://plain.tres";
	CHECK_FALSE(RAHGeneratedToolsTestAccess::argument(type, value).is_empty());
	Dictionary address;
	address["scene"] = "res://main.tscn";
	value = address;
	CHECK_FALSE(RAHGeneratedToolsTestAccess::argument(type, value).is_empty());
	// Actual node addressing is shared with the node tools and its traversal tests.
	Node *root = memnew(Node);
	Node *child = memnew(Node);
	child->set_name("Child");
	root->add_child(child);
	Node *resolved = nullptr;
	CHECK(RAHNodeToolsTestAccess::address(root, "Child", resolved).is_empty());
	CHECK(resolved == child);
	CHECK_FALSE(RAHNodeToolsTestAccess::address(root, "../escape", resolved).is_empty());
	memdelete(root);
}

TEST_CASE("[RAH] Generated native static singleton escape and inherited dispatch methods are refused") {
	Fixture fixture;
	Warnings warnings;
	fixture.configure(entry("exists", "FileAccess", "file_exists", "", "description=\"Checks a file.\"\n") +
			entry("os", "OS", "get_name", "singleton:OS") +
			entry("instantiate", "ClassDB", "instantiate", "singleton:ClassDB", "description=\"Constructs an object.\"\n") +
			entry("save_custom", "ProjectSettings", "save_custom", "singleton:ProjectSettings") +
			entry("pack", "ProjectSettings", "load_resource_pack", "singleton:ProjectSettings") +
			entry("call", "ProjectSettings", "call", "singleton:ProjectSettings") +
			entry("add", "RAHGeneratedFixture", "add"));
	fixture.enable();
	for (const String &key : { "exists", "os", "instantiate", "save_custom", "pack", "call" }) {
		CHECK_FALSE(fixture.registry.has_tool("generated_" + key));
		bool named = false;
		for (const String &line : warnings.lines) { named = named || line.contains("entry '" + key + "'"); }
		CHECK(named);
	}
	Dictionary args;
	args["a"] = 2;
	CHECK(fixture.call("generated_add", args)["value"] == Variant(4));
	args["extra"] = true;
	CHECK(bool(fixture.registry.call_tool("generated_add", args)["protocol_error"]));
	CHECK(bool(fixture.registry.call_tool("generated_add", Dictionary())["protocol_error"]));
	CHECK(bool(fixture.registry.call_tool("generated_undeclared", Dictionary())["protocol_error"]));
}

TEST_CASE("[RAH] Generated script requirements use registration validation and call-time denial") {
	Fixture fixture;
	Warnings warnings;
	fixture.configure(entry("net", "RAHGeneratedFixture", "add", "", "requires=[\"network\"]\n") +
			entry("unknown", "RAHGeneratedFixture", "add", "", "requires=[\"unknown\"]\n") +
			entry("bad_type", "RAHGeneratedFixture", "add", "", "requires=\"network\"\n") +
			entry("dependency", "RAHGeneratedFixture", "add", "", "requires=[\"dependency:\"]\n"));
	ERR_PRINT_OFF;
	fixture.enable();
	ERR_PRINT_ON;
	REQUIRE(fixture.registry.has_tool("generated_net"));
	for (const String &key : { "unknown", "bad_type", "dependency" }) {
		CHECK_FALSE(fixture.registry.has_tool("generated_" + key));
		bool named = false;
		for (const String &line : warnings.lines) { named = named || line.contains("entry '" + key + "'"); }
		CHECK(named);
	}
	const String previous = OS::get_singleton()->get_environment("RAH_DENY");
	OS::get_singleton()->set_environment("RAH_DENY", "network");
	Dictionary args;
	args["a"] = 3;
	const Dictionary denied = fixture.registry.call_tool("generated_net", args);
	CHECK_FALSE(bool(denied["ok"]));
	CHECK(Dictionary(denied["details"])["code"] == Variant("denied"));
	OS::get_singleton()->set_environment("RAH_DENY", previous);
	CHECK(fixture.call("generated_net", args)["value"] == Variant(5));
}

TEST_CASE("[RAH] Generated discovery reports enabled plugins without manifests") {
	Fixture fixture;
	REQUIRE(DirAccess::make_dir_recursive_absolute("res://addons/plain_plugin") == OK);
	fixture.workspace.write("res://addons/plain_plugin/plugin.cfg", "[plugin]\nname=\"Unrelated plugin\"\n");
	ProjectSettings::get_singleton()->set_setting("editor_plugins/enabled", PackedStringArray{
		"res://addons/generated/plugin.cfg", "res://addons/plain_plugin/plugin.cfg" });
	fixture.registry.refresh_generated_tools();
	CHECK(fixture.registry.get_addon_groups().size() == 2);
	for (const Dictionary &group : fixture.registry.get_addon_groups()) { CHECK(group["manifest"] == Variant("missing")); }
	CHECK(fixture.registry.get_revision() == 0);
	CHECK(fixture.registry.get_mcp_tool_list().is_empty());
}

TEST_CASE("[RAH] Generated writes enter the existing transaction pipeline and retain encoded values") {
	Fixture fixture;
	// FileAccess is a native class used only by this test's script write handler.
	if (!GDScriptLanguage::get_singleton()->get_global_map().has("FileAccess")) {
		Ref<GDScriptNativeClass> type = memnew(GDScriptNativeClass("FileAccess"));
		GDScriptLanguage::get_singleton()->add_global_constant("FileAccess", type);
	}
	fixture.configure(entry("write", "RAHGeneratedFixture", "write", "", "annotations={\"readOnlyHint\":false}\n"));
	fixture.enable();
	REQUIRE(fixture.registry.has_tool("generated_write"));
	RAHWriteTools pipeline;
	fixture.registry.set_write_pipeline(&pipeline);
	Dictionary args;
	args["value"] = 12;
	// The unit runner has no editor. Real begin must refuse without dispatching.
	CHECK(Dictionary(fixture.registry.call_tool("generated_write", args)["details"])["code"] == Variant("busy"));
	CHECK_FALSE(FileAccess::exists("res://generated.txt"));
	// Seed the same store/baseline used by existing write-pipeline doctests, then
	// dispatch the real generated handler through the registry's finish path.
	RAHTransactionStore &store = RAHWriteToolsTestAccess::store(pipeline);
	CHECK(store.open(fixture.workspace.state()) == OK);
	Dictionary before;
	CHECK(store.begin("generated_write", before) == OK);
	RAHWriteToolsTestAccess::before(pipeline, before);
	CHECK(RAHWriteToolsTestAccess::baseline(pipeline) == OK);
	const Dictionary output = RAHGeneratedToolsTestAccess::finish(fixture.registry, "generated_write", args);
	CHECK(bool(output["ok"]));
	const Dictionary result = output["result"];
	CHECK(result["value"] == Variant(12));
	CHECK(Dictionary(result["transaction"])["changed"] == Variant(Array{ "res://generated.txt" }));
	CHECK(store.get_log().size() == 1);
	CHECK(Dictionary(store.get_log()[0])["tool"] == Variant("generated_write"));
	CHECK(store.restore(Dictionary(store.get_log()[0])["changes"]) == OK);
	CHECK_FALSE(FileAccess::exists("res://generated.txt"));
}


TEST_CASE("[RAH] Overlay save validates pins API precedence version and one-time notices") {
	Fixture fixture;
	fixture.registry.refresh_generated_tools();
	Dictionary args;
	args["addon"] = "generated";
	args["text"] = "[rah]\napi=1\nid=\"generated\"\n" + entry("add", "RAHGeneratedFixture", "add") + entry("bad", "Missing", "missing");
	const Dictionary saved = fixture.registry.manifest_save(args);
	CHECK(bool(saved.get("written", false)));
	CHECK(Array(saved["accepted"]) == Array{ "generated_add" });
	CHECK(Array(saved["rejected"]).size() == 1);
	const String overlay = "res://rah/addons/generated/rah_tools.cfg";
	Ref<ConfigFile> config;
	config.instantiate();
	REQUIRE(config->load(overlay) == OK);
	CHECK(String(config->get_value("tool.add", "pin")).length() == 64);
	CHECK_FALSE(config->has_section("tool.bad"));
	fixture.enable();
	Dictionary call_args;
	call_args["a"] = 4;
	const Dictionary first = fixture.registry.call_tool("generated_add", call_args);
	CHECK(Array(first["notices"]).size() == 1);
	CHECK_FALSE(fixture.registry.call_tool("generated_add", call_args).has("notices"));
	Dictionary group = fixture.registry.get_addon_groups()[0];
	CHECK(group["manifest"] == Variant("overlay"));
	CHECK_FALSE(bool(group["stale_version"]));
	CHECK(Array(group["unpinned"]).is_empty());
	fixture.workspace.write("res://addons/generated/plugin.cfg", "[plugin]\nversion=\"2\"\n");
	fixture.registry.refresh_generated_tools();
	CHECK(bool(Dictionary(fixture.registry.get_addon_groups()[0])["stale_version"]));
	CHECK(fixture.registry.has_tool("generated_add"));
	config->set_value("tool.add", "description", "Changed override.");
	fixture.workspace.write(overlay, config->encode_to_text());
	fixture.registry.refresh_generated_tools();
	CHECK_FALSE(fixture.registry.has_tool("generated_add"));
	CHECK(Array(Dictionary(fixture.registry.get_addon_groups()[0])["stale"]).size() == 1);
	const Dictionary stale = fixture.registry.call_tool("generated_add", call_args);
	CHECK(Dictionary(stale["details"])["code"] == Variant("stale"));
	CHECK(Array(stale["recommendations"]).size() == 1);
	CHECK_FALSE(fixture.registry.call_tool("generated_add", call_args).has("recommendations"));
	// Repin the active overlay without creating or modifying an add-on manifest.
	const Dictionary repinned = fixture.registry.manifest_pin(args);
	CHECK(bool(repinned.get("written", false)));
	CHECK(repinned.get("path", "") == Variant(overlay));
	CHECK_FALSE(FileAccess::exists(fixture.manifest));
	fixture.registry.refresh_generated_tools();
	CHECK(fixture.registry.has_tool("generated_add"));
	CHECK(Array(Dictionary(fixture.registry.get_addon_groups()[0])["stale"]).is_empty());
	fixture.configure(entry("add", "RAHGeneratedFixture", "add"));
	group = fixture.registry.get_addon_groups()[0];
	CHECK(group["manifest"] == Variant("shipped"));
	CHECK(group["overlay"] == Variant("shadowed"));
	CHECK(Array(group["unpinned"]) == Array{ "generated_add" });
	CHECK(RAHRegistry::is_error(fixture.registry.manifest_save(args)));
	CHECK(bool(fixture.registry.manifest_pin(args)["written"]));
	CHECK(Array(Dictionary(fixture.registry.get_addon_groups()[0])["unpinned"]).size() == 1); // refresh is explicit
	fixture.registry.refresh_generated_tools();
	CHECK(Array(Dictionary(fixture.registry.get_addon_groups()[0])["unpinned"]).is_empty());
	Ref<Script> exposed = ResourceLoader::load("res://generated_fixture.gd", "Script");
	const String original_source = exposed->get_source_code();
	fixture.workspace.write("res://generated_fixture.gd", original_source.replace("static func add(", "func add("));
	fixture.registry.refresh_generated_tools();
	CHECK_FALSE(fixture.registry.has_tool("generated_add"));
	CHECK(Array(Dictionary(fixture.registry.get_addon_groups()[0])["stale"]).size() == 1);
	fixture.workspace.write("res://generated_fixture.gd", original_source);
	CHECK(bool(fixture.registry.manifest_pin(args)["written"]));
	fixture.registry.refresh_generated_tools();
	CHECK(fixture.registry.has_tool("generated_add"));
	fixture.workspace.write(fixture.manifest, "[rah]\napi=2\n" + entry("add", "RAHGeneratedFixture", "add"));
	fixture.registry.refresh_generated_tools();
	CHECK_FALSE(fixture.registry.has_tool("generated_add"));
	args["text"] = "[rah]\napi=2\n";
	CHECK(RAHRegistry::is_error(fixture.registry.manifest_save(args)));
}

TEST_CASE("[RAH] Manifest save writes nothing for parse failures invalid entries or mismatched id") {
	Fixture fixture;
	Dictionary args;
	args["addon"] = "generated";
	for (const String &text : { String("[broken"), String("[rah]\napi=\"1\"\n"), String("[rah]\nid=\"other\"\n"), String("[tool.bad]\nclass=\"Unknown\"\nmethod=\"missing\"\n") }) {
		args["text"] = text;
		const Dictionary result = fixture.registry.manifest_save(args);
		CHECK((RAHRegistry::is_error(result) || !bool(result.get("written", false))));
		CHECK_FALSE(FileAccess::exists("res://rah/addons/generated/rah_tools.cfg"));
	}
	args["addon"] = "missing";
	CHECK(RAHRegistry::is_error(fixture.registry.manifest_draft(args)));
	args["addon"] = "generated";
	args["limit"] = 0;
	CHECK(RAHRegistry::is_error(fixture.registry.manifest_draft(args)));
}

TEST_CASE("[RAH] Rescan follows lexical add-on helper calls and leaves unrelated methods alone") {
	Fixture fixture;
	const String path = "res://addons/generated/scan.gd";
	fixture.workspace.write(path, "@tool\nextends Resource\nfunc safe() -> int:\n\treturn 1\nfunc exposed() -> void:\n\thelper()\nfunc helper() -> void:\n\tvar file = FileAccess.open(\"user://scan.txt\", FileAccess.WRITE)\n\tfile.store_string(\"test\")\n");
	Ref<Script> script = ResourceLoader::load(path, "Script");
	REQUIRE(script.is_valid());
	CHECK(RAHGeneratedToolsTestAccess::rescan(script, "safe", "res://addons/generated").is_empty());
	const Array findings = RAHGeneratedToolsTestAccess::rescan(script, "exposed", "res://addons/generated");
	CHECK(findings.size() == 2);
	CHECK(Dictionary(findings[0])["kind"] == Variant("file"));
	CHECK(Dictionary(findings[1])["requires"] == Variant("external_side_effects"));
	CHECK(Dictionary(RAHGeneratedToolsTestAccess::rescan(Ref<Script>(), "x", "")[0])["kind"] == Variant("unscanned"));
	Ref<GDScript> compiled;
	compiled.instantiate();
	compiled->set_path_cache("res://addons/generated/compiled.gdc");
	CHECK(Dictionary(RAHGeneratedToolsTestAccess::rescan(compiled, "x", "")[0])["kind"] == Variant("unscanned"));
	Ref<GDScript> embedded;
	embedded.instantiate();
	embedded->set_path_cache("res://addons/generated/host.tscn::GDScript_embedded");
	embedded->set_source_code("@tool\nextends Resource\nfunc embedded_probe():\n\tFileAccess.open(\"res://embedded.txt\", FileAccess.WRITE)\n");
	const Array embedded_findings = RAHGeneratedToolsTestAccess::rescan(embedded, "embedded_probe", "res://addons/generated");
	REQUIRE(embedded_findings.size() == 1);
	CHECK(bool(Dictionary(embedded_findings[0])["write"]));
}

TEST_CASE("[RAH] API 1 rejects out-of-range manifest versions without publishing or saving tools") {
	Fixture fixture;
	fixture.enable();
	const String tool = entry("add", "RAHGeneratedFixture", "add");
	for (const String &version : { String("4294967297"), String("-4294967295") }) {
		INFO(version);
		const String text = "[rah]\napi=" + version + "\nid=\"generated\"\n" + tool;
		Dictionary args;
		args["addon"] = "generated";
		args["text"] = text;
		CHECK(RAHRegistry::is_error(fixture.registry.manifest_save(args)));
		CHECK_FALSE(FileAccess::exists("res://rah/addons/generated/rah_tools.cfg"));
		fixture.workspace.write(fixture.manifest, text);
		fixture.registry.refresh_generated_tools();
		CHECK_FALSE(fixture.registry.has_tool("generated_add"));
		CHECK(RAHRegistry::is_error(fixture.registry.manifest_pin(args)));
		CHECK(DirAccess::remove_absolute(fixture.manifest) == OK);
		fixture.registry.refresh_generated_tools();
	}
}

TEST_CASE("[RAH] API 1 descriptors default to 1 and refuse unsupported versions") {
	Fixture fixture;
	TestRAHRegistry::Handler handler;
	Dictionary descriptor = TestRAHRegistry::descriptor();
	descriptor["name"] = "generated_manual_api";
	descriptor["addon_id"] = "generated";
	ERR_PRINT_OFF;
	for (const Variant &api : { Variant(2), Variant("1"), Variant(true), Variant(1.0), Variant(int64_t(4294967297LL)), Variant(int64_t(-4294967295LL)) }) {
		descriptor["api"] = api;
		CHECK(fixture.registry.register_tool(descriptor, callable_mp(&handler, &TestRAHRegistry::Handler::invoke)) == ERR_INVALID_PARAMETER);
		CHECK_FALSE(fixture.registry.has_tool("generated_manual_api"));
	}
	ERR_PRINT_ON;
	descriptor.erase("api");
	CHECK(fixture.registry.register_tool(descriptor, callable_mp(&handler, &TestRAHRegistry::Handler::invoke)) == OK);
	descriptor["name"] = "generated_explicit_api";
	descriptor["api"] = 1;
	CHECK(fixture.registry.register_tool(descriptor, callable_mp(&handler, &TestRAHRegistry::Handler::invoke)) == OK);
}


TEST_CASE("[RAH] Signature pins cover defaults names types static return and description override") {
	MethodInfo method("operation");
	method.arguments.push_back(PropertyInfo(Variant::INT, "amount"));
	method.default_arguments.push_back(3);
	method.return_val.type = Variant::INT;
	const String pin = RAHGeneratedToolsTestAccess::pin(method);
	CHECK(pin == RAHGeneratedToolsTestAccess::pin(method));
	CHECK(pin != RAHGeneratedToolsTestAccess::pin(method, "Override."));
	Vector<MethodInfo> changed;
	MethodInfo other = method;
	other.name = "renamed"; changed.push_back(other);
	other = method; other.flags |= METHOD_FLAG_STATIC; changed.push_back(other);
	other = method; other.arguments.write[0].name = "value"; changed.push_back(other);
	other = method; other.arguments.write[0].type = Variant::FLOAT; changed.push_back(other);
	other = method; other.default_arguments.write[0] = 4; changed.push_back(other);
	other = method; other.return_val.type = Variant::FLOAT; changed.push_back(other);
	for (const MethodInfo &signature : changed) { CHECK(pin != RAHGeneratedToolsTestAccess::pin(signature)); }
}

TEST_CASE("[RAH] Rescan reports every capability family and respects declared requirements") {
	Fixture fixture;
	const String path = "res://addons/generated/probe.gd";
	fixture.workspace.write(path, "@tool\nextends Resource\nfunc probe():\n\tFileAccess.open(\"user://write.txt\", FileAccess.WRITE)\n\tDirAccess.remove_absolute(\"user://old.txt\")\n\tOS.execute(\"helper\", [])\n\tOS.create_process(\"helper\", [])\n\tOS.shell_open(\"https://example.invalid\")\n\tHTTPRequest.new()\n\tHTTPClient.new()\n\tStreamPeerTCP.new()\n\tWebSocketPeer.new()\n\tPacketPeerUDP.new()\n\tResourceSaver.save(null)\n\tProjectSettings.save()\n");
	Ref<GDScript> script;
	script.instantiate();
	script->set_path(path);
	const Array findings = RAHGeneratedToolsTestAccess::rescan(script, "probe", "res://addons/generated");
	Array kinds;
	for (const Dictionary &finding : findings) { kinds.push_back(finding["kind"]); }
	for (const String &kind : { "file", "directory", "process", "network", "save", "user_write" }) { CHECK(kinds.has(kind)); }
	Dictionary descriptor;
	descriptor["requires"] = Array();
	CHECK(RAHGeneratedToolsTestAccess::warnings(findings, descriptor).size() == 3);
	descriptor["requires"] = Array{ "network", "external_process", "external_side_effects" };
	CHECK(RAHGeneratedToolsTestAccess::warnings(findings, descriptor).is_empty());
	Dictionary annotations;
	annotations["readOnlyHint"] = true;
	descriptor["annotations"] = annotations;
	CHECK(RAHGeneratedToolsTestAccess::warnings(findings, descriptor).size() == 5);
}


TEST_CASE("[RAH] Plugin and autoload targets refuse inherited families and missing instances") {
	Fixture fixture;
	fixture.workspace.write("res://addons/generated/plugin.cfg", "[plugin]\nscript=\"plugin.gd\"\n");
	fixture.workspace.write("res://addons/generated/plugin.gd", "@tool\nextends EditorPlugin\n## Own operation.\nfunc operation() -> int:\n\treturn 1\nfunc _enter_tree() -> void:\n\tpass\n");
	fixture.workspace.write("res://addons/generated/autoload.gd", "@tool\nextends Node\n## Own query.\nfunc query() -> int:\n\treturn 2\n");
	ProjectSettings::AutoloadInfo autoload;
	autoload.name = "RAHGeneratedAutoload";
	autoload.path = "res://addons/generated/autoload.gd";
	autoload.is_singleton = true;
	ProjectSettings::get_singleton()->add_autoload(autoload);
	fixture.configure(entry("plugin", "EditorPlugin", "operation", "plugin:generated") +
			entry("autoload", "Node", "query", "autoload:RAHGeneratedAutoload") +
			entry("editor_api", "EditorPlugin", "get_editor_interface", "plugin:generated") +
			entry("tree_api", "Node", "get_tree", "autoload:RAHGeneratedAutoload") +
			entry("object_api", "EditorPlugin", "set", "plugin:generated") +
			entry("lifecycle", "EditorPlugin", "_enter_tree", "plugin:generated", "description=\"Must refuse.\"\n"));
	fixture.enable();
	CHECK(fixture.registry.has_tool("generated_plugin"));
	CHECK(fixture.registry.has_tool("generated_autoload"));
	for (const String &key : { "editor_api", "tree_api", "object_api", "lifecycle" }) { CHECK_FALSE(fixture.registry.has_tool("generated_" + key)); }
	for (const String &key : { "plugin", "autoload" }) {
		CHECK(Dictionary(fixture.registry.call_tool("generated_" + key, Dictionary())["details"])["code"] == Variant("not_found"));
	}
	ProjectSettings::get_singleton()->remove_autoload(autoload.name);
}

TEST_CASE("[RAH] Editor targets refuse underscore methods and revalidate a restored pinned method") {
	Fixture fixture;
	fixture.workspace.write("res://addons/generated/plugin.cfg", "[plugin]\nscript=\"plugin.gd\"\n");
	const String source = "@tool\nextends EditorPlugin\n## Own operation.\nfunc operation() -> int:\n\treturn 1\nfunc _helper() -> int:\n\treturn 2\n";
	fixture.workspace.write("res://addons/generated/plugin.gd", source);
	fixture.configure(entry("plugin", "EditorPlugin", "operation", "plugin:generated") + entry("helper", "EditorPlugin", "_helper", "plugin:generated"));
	fixture.enable();
	CHECK(fixture.registry.has_tool("generated_plugin"));
	CHECK_FALSE(fixture.registry.has_tool("generated_helper"));
	Dictionary args;
	args["addon"] = "generated";
	CHECK(bool(fixture.registry.manifest_pin(args)["written"]));
	fixture.registry.refresh_generated_tools();
	CHECK(Array(Dictionary(fixture.registry.get_addon_groups()[0])["unpinned"]).is_empty());
	// A removed pinned method is stale, not an inherited-method refusal.
	fixture.workspace.write("res://addons/generated/plugin.gd", source.replace("func operation()", "func renamed()"));
	fixture.registry.refresh_generated_tools();
	CHECK_FALSE(fixture.registry.has_tool("generated_plugin"));
	CHECK(Array(Dictionary(fixture.registry.get_addon_groups()[0])["stale"]).size() == 1);
	// Restoring the source alone (same manifest and version) revalidates the entry.
	fixture.workspace.write("res://addons/generated/plugin.gd", source);
	fixture.registry.refresh_generated_tools();
	CHECK(fixture.registry.has_tool("generated_plugin"));
	CHECK(Array(Dictionary(fixture.registry.get_addon_groups()[0])["stale"]).is_empty());
}

} // namespace TestRAHGeneratedTools
