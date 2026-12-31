/**************************************************************************/
/*  test_rah_file_tools.h                                                 */
/**************************************************************************/
/*  Redot Application Harness (RAH). MIT License. See LICENSE.            */
/**************************************************************************/

#pragma once

#include "../rah_file_tools.h"
#include "../rah_registry.h"
#include "test_rah_transactions.h"
#include "tests/test_macros.h"

struct RAHFileToolsTestAccess {
	static bool is_protected(const String &p_path) { return RAHFileTools::_protected(p_path); }
	static bool inside(const String &p_path, const String &p_folder) { return RAHFileTools::_inside(p_path, p_folder); }
	static String protected_descendant(const String &p_folder) { return RAHFileTools::_protected_descendant(p_folder); }
	static bool sidecar_name(const String &p_name) { return RAHFileTools::_sidecar_name(p_name); }
	static Array text_references(const Vector<String> &p_paths, Dictionary &r_scan) { return RAHFileTools::_text_references(p_paths, r_scan); }
	static Dictionary item(const Variant &p_input, bool p_destructive, String &r_path) {
		RAHFileTools::Item item;
		const Dictionary failure = RAHFileTools::_item(p_input, item, p_destructive);
		r_path = item.path;
		return failure;
	}
	static Dictionary new_name(const String &p_name, bool p_file, const String &p_old, String &r_name) { return RAHFileTools::_new_name(p_name, p_file, p_old, r_name); }
	static Dictionary part_names(const String &p_path) { return RAHFileTools::_part_names(p_path); }
	static Dictionary items(const Array &p_inputs, Vector<String> &r_paths, Vector<bool> &r_folders) {
		Vector<RAHFileTools::Item> items;
		const Dictionary failure = RAHFileTools::_items(p_inputs, items);
		r_paths.clear();
		r_folders.clear();
		for (const RAHFileTools::Item &item : items) {
			r_paths.push_back(item.path);
			r_folders.push_back(item.folder);
		}
		return failure;
	}
};

namespace TestRAHFileTools {

static String reason(const Dictionary &p_failure) {
	return Dictionary(p_failure["details"]).get("reason", "");
}

TEST_CASE("[RAH] Protected paths and folder containment") {
	CHECK(RAHFileToolsTestAccess::is_protected("res://project.godot"));
	CHECK(RAHFileToolsTestAccess::is_protected("res://Project.Godot"));
	CHECK(RAHFileToolsTestAccess::is_protected("res://addons/rah_bridge"));
	CHECK(RAHFileToolsTestAccess::is_protected("res://addons/rah_bridge/plugin.gd"));
	CHECK_FALSE(RAHFileToolsTestAccess::is_protected("res://addons/rah_bridge_other/plugin.gd"));
	CHECK_FALSE(RAHFileToolsTestAccess::is_protected("res://sub/project.godot"));
	CHECK(RAHFileToolsTestAccess::inside("res://a/b.gd", "res://a"));
	CHECK_FALSE(RAHFileToolsTestAccess::inside("res://ab/b.gd", "res://a"));
	CHECK_FALSE(RAHFileToolsTestAccess::inside("res://a", "res://a"));
	CHECK(RAHFileToolsTestAccess::inside("res://a", "res://"));
}

TEST_CASE("[RAH] Rename names follow the dock's rules, then RAH's") {
	String name;
	CHECK(reason(RAHFileToolsTestAccess::new_name("   ", true, "a.gd", name)) == "empty_name");
	for (const String &bad : { "a/b.gd", "a\\b.gd", "a:b.gd" }) {
		CHECK(reason(RAHFileToolsTestAccess::new_name(bad, true, "a.gd", name)) == "invalid_name");
	}
	CHECK(reason(RAHFileToolsTestAccess::new_name(".hidden.gd", true, "a.gd", name)) == "leading_dot");
	for (const String &bad : { "a*.gd", "a|b.gd", "a>b.gd", "a<b.gd", "a?b.gd", "a\"b.gd", "trailing." }) {
		CHECK(reason(RAHFileToolsTestAccess::new_name(bad, false, "a", name)) == "invalid_name");
	}
	CHECK(RAHFileToolsTestAccess::new_name("  b.gd  ", true, "a.gd", name).is_empty());
	CHECK(name == "b.gd");
	CHECK(RAHFileToolsTestAccess::new_name("new folder", false, "old", name).is_empty());
}

TEST_CASE("[RAH] New path parts below the existing folders are validated") {
	TestRAHTransactions::Workspace workspace;
	DirAccess::make_dir_recursive_absolute(workspace.root.path_join("project/existing"));
	CHECK(RAHFileToolsTestAccess::part_names("res://existing/new.gd").is_empty());
	CHECK(RAHFileToolsTestAccess::part_names("res://existing/sub/new.gd").is_empty());
	CHECK(reason(RAHFileToolsTestAccess::part_names("res://existing/.hidden")) == "leading_dot");
	CHECK(reason(RAHFileToolsTestAccess::part_names("res://existing/bad|name")) == "invalid_name");
	CHECK(reason(RAHFileToolsTestAccess::part_names("res://existing/new./x")) == "invalid_name");
	CHECK(reason(RAHFileToolsTestAccess::part_names("res://existing/a?b")) == "invalid_name");
}

TEST_CASE("[RAH] Path lists are validated, deduplicated and reduced") {
	TestRAHTransactions::Workspace workspace;
	DirAccess::make_dir_recursive_absolute(workspace.root.path_join("project/a"));
	DirAccess::make_dir_recursive_absolute(workspace.root.path_join("project/b"));
	for (const String &path : { "res://a/one.txt", "res://a/two.txt", "res://b/three.txt", "res://top.txt", "res://top.txt.uid", "res://project.godot" }) {
		workspace.write(path, "x");
	}
	Vector<String> paths;
	Vector<bool> folders;
	CHECK(RAHFileToolsTestAccess::items(Array{ "res://top.txt", "res://a/one.txt", "res://a", "res://b/" }, paths, folders).is_empty());
	REQUIRE(paths.size() == 3);
	CHECK(paths[0] == "res://a");
	CHECK(folders[0]);
	CHECK(paths[1] == "res://b");
	CHECK(paths[2] == "res://top.txt");
	CHECK_FALSE(folders[2]);
	CHECK_FALSE(RAHFileToolsTestAccess::items(Array(), paths, folders).is_empty());
	CHECK(reason(RAHFileToolsTestAccess::items(Array{ "res://top.txt", "res://TOP.txt" }, paths, folders)) == "duplicate");
	CHECK(reason(RAHFileToolsTestAccess::items(Array{ "res://" }, paths, folders)) == "root");
	CHECK(reason(RAHFileToolsTestAccess::items(Array{ "res://project.godot" }, paths, folders)) == "protected");
	CHECK(reason(RAHFileToolsTestAccess::items(Array{ "res://addons/rah_bridge" }, paths, folders)) == "protected");
	CHECK(reason(RAHFileToolsTestAccess::items(Array{ "res://top.txt.uid" }, paths, folders)) == "sidecar");
	CHECK(Dictionary(RAHFileToolsTestAccess::items(Array{ "res://missing.txt" }, paths, folders)["details"])["code"] == Variant("not_found"));
	for (const String &bad : { String("res://../outside.txt"), String("res://.godot/imported"), String("user://x"), String("D") + ":/x" }) {
		CHECK(Dictionary(RAHFileToolsTestAccess::items(Array{ bad }, paths, folders)["details"])["code"] == Variant("bad_path"));
	}
	CHECK(Dictionary(RAHFileToolsTestAccess::items(Array{ 5 }, paths, folders)["details"])["code"] == Variant("bad_argument"));
}

TEST_CASE("[RAH] File operation descriptors require explicit paths and have no live context") {
	RAHRegistry registry;
	RAHFileTools tools;
	tools.register_tools(&registry);
	for (const String &name : { "file_move", "file_rename", "file_duplicate", "file_delete" }) {
		CHECK(registry.has_tool(name));
		const Dictionary descriptor = registry.get_tool_descriptor(name);
		CHECK_FALSE(bool(Dictionary(descriptor["annotations"])["readOnlyHint"]));
		CHECK(bool(Dictionary(descriptor["annotations"])["destructiveHint"]) == (name != "file_duplicate"));
		CHECK(Array(descriptor["contexts"]).has("data"));
		CHECK_FALSE(Array(descriptor["contexts"]).has("live"));
		CHECK(bool(registry.call_tool(name, Dictionary())["protocol_error"]));
		Dictionary args;
		args["extra"] = true;
		CHECK(bool(registry.call_tool(name, args)["protocol_error"]));
	}
	Dictionary args;
	args["paths"] = Array{ "res://a.txt" };
	CHECK(bool(registry.call_tool("file_move", args)["protocol_error"]));
	args["to"] = "res://";
	args["overwrite"] = "yes";
	CHECK(bool(registry.call_tool("file_move", args)["protocol_error"]));
	Dictionary rename;
	rename["path"] = "res://a.txt";
	CHECK(bool(registry.call_tool("file_rename", rename)["protocol_error"]));
	Dictionary remove;
	remove["paths"] = Array{ 1 };
	CHECK(bool(registry.call_tool("file_delete", remove)["protocol_error"]));
}

TEST_CASE("[RAH] A folder holding the bridge add-on is protected from destructive operations") {
	RAHRegistry registry;
	TestRAHTransactions::Workspace workspace;
	Ref<DirAccess> access = DirAccess::create(DirAccess::ACCESS_RESOURCES);
	String name;
	// Without an installed bridge the parent folder is an ordinary folder.
	REQUIRE(access->make_dir_recursive("res://addons/other") == OK);
	CHECK(RAHFileToolsTestAccess::protected_descendant("res://addons").is_empty());
	CHECK(RAHFileToolsTestAccess::item("res://addons", true, name).is_empty());
	REQUIRE(access->make_dir_recursive("res://addons/rah_bridge") == OK);
	CHECK(RAHFileToolsTestAccess::protected_descendant("res://addons") == "res://addons/rah_bridge");
	CHECK(RAHFileToolsTestAccess::protected_descendant("res://Addons") == "res://addons/rah_bridge");
	CHECK(RAHFileToolsTestAccess::protected_descendant("res://addons/other").is_empty());
	CHECK(RAHFileToolsTestAccess::protected_descendant("res://addons_extra").is_empty());
	const Dictionary refused = RAHFileToolsTestAccess::item("res://addons", true, name);
	CHECK(reason(refused) == "protected_descendant");
	CHECK(Dictionary(refused["details"])["code"] == Variant("bad_argument"));
	CHECK(Dictionary(refused["details"])["path"] == Variant("res://addons/rah_bridge"));
	CHECK(RAHFileToolsTestAccess::item("res://addons/other", true, name).is_empty());
	// A copy does not move or remove the add-on.
	CHECK(RAHFileToolsTestAccess::item("res://addons", false, name).is_empty());
	Vector<String> paths;
	Vector<bool> folders;
	CHECK(reason(RAHFileToolsTestAccess::items(Array{ "res://addons/other", "res://addons" }, paths, folders)) == "protected_descendant");
}

TEST_CASE("[RAH] Sidecar names are never a destination") {
	for (const String &name : { String("a.gd.uid"), String("a.png.import"), String("A.PNG.IMPORT"), String("x.uid") }) {
		CHECK(RAHFileToolsTestAccess::sidecar_name(name));
	}
	CHECK_FALSE(RAHFileToolsTestAccess::sidecar_name("a.gd"));
	CHECK_FALSE(RAHFileToolsTestAccess::sidecar_name("uid"));
	String name;
	CHECK(reason(RAHFileToolsTestAccess::new_name("a.gd.uid", true, "a.gd", name)) == "sidecar_target");
	CHECK(reason(RAHFileToolsTestAccess::new_name("a.png.import", true, "a.png", name)) == "sidecar_target");
	// A folder may carry any name the dock accepts.
	CHECK(RAHFileToolsTestAccess::new_name("data.uid", false, "data", name).is_empty());
}

TEST_CASE("[RAH] The reference scan reads relative literals and names the files it could not read") {
	RAHRegistry registry;
	TestRAHTransactions::Workspace workspace;
	Ref<DirAccess> access = DirAccess::create(DirAccess::ACCESS_RESOURCES);
	REQUIRE(access->make_dir_recursive("res://scripts/deep") == OK);
	REQUIRE(access->make_dir_recursive("res://data") == OK);
	workspace.write("res://scripts/relative.gd", "extends Node\nvar stats = load(\"../data/stats.tres\")\nvar same = preload('./local.tres')\nvar other = \"unrelated/stats.tres\"\n");
	workspace.write("res://scripts/deep/up.gd", "var s = preload(\"../../data/stats.tres\")\n");
	workspace.write("res://notes.txt", "see res://data/stats.tres for numbers\nres://data/stats.tres.bak is something else\n");
	workspace.write("res://scripts/local.tres", "x");
	const Vector<String> moved = { "res://data/stats.tres", "res://scripts/local.tres" };
	Dictionary scan;
	Array found = RAHFileToolsTestAccess::text_references(moved, scan);
	HashMap<String, Dictionary> by_file;
	for (const Dictionary &item : found) {
		by_file[String(item["file"]) + "|" + String(item["path"])] = item;
	}
	REQUIRE(by_file.has("res://scripts/relative.gd|res://data/stats.tres"));
	CHECK(by_file["res://scripts/relative.gd|res://data/stats.tres"]["spelling"] == Variant("../data/stats.tres"));
	CHECK(int(by_file["res://scripts/relative.gd|res://data/stats.tres"]["line"]) == 2);
	REQUIRE(by_file.has("res://scripts/relative.gd|res://scripts/local.tres"));
	CHECK(by_file["res://scripts/relative.gd|res://scripts/local.tres"]["spelling"] == Variant("./local.tres"));
	CHECK(by_file.has("res://scripts/deep/up.gd|res://data/stats.tres"));
	REQUIRE(by_file.has("res://notes.txt|res://data/stats.tres"));
	CHECK_FALSE(by_file["res://notes.txt|res://data/stats.tres"].has("spelling"));
	CHECK(found.size() == 4);
	// "unrelated/stats.tres" resolves elsewhere and "stats.tres.bak" continues the name: neither is a hit.
	CHECK_FALSE(bool(scan["incomplete"]));
	CHECK(Array(scan["skipped_files"]).is_empty());
	CHECK(int(scan["skipped_total"]) == 0);
	CHECK(int(Dictionary(scan["limits"])["max_file_bytes"]) == 1024 * 1024);

	// A text file over the size limit is not read: the scan says so and names it.
	String big = "res://data/stats.tres\n";
	while (big.length() < 1024 * 1024 + 16) {
		big += "padding padding padding padding padding padding\n";
	}
	workspace.write("res://big.txt", big);
	scan = Dictionary();
	found = RAHFileToolsTestAccess::text_references(moved, scan);
	CHECK(found.size() == 4);
	CHECK(bool(scan["incomplete"]));
	CHECK(Array(scan["skipped_files"]) == Array{ "res://big.txt" });
	CHECK(int(scan["skipped_total"]) == 1);
	CHECK(String(scan["stopped"]).is_empty());
}

TEST_CASE("[SceneTree][RAH] A moved file keeps its recorded invariant baseline") {
	RAHRegistry registry;
	TestRAHTransactions::Workspace workspace;
	const String original = "[gd_scene format=3]\n[node name=\"Root\" type=\"Node\"]\n";
	workspace.write("res://noncanonical.tscn", original);
	RAHWriteTools tools;
	RAHTransactionStore &store = RAHWriteToolsTestAccess::store(tools);
	REQUIRE(store.open(workspace.state()) == OK);
	Dictionary before;
	REQUIRE(store.begin("file_move", before) == OK);
	RAHWriteToolsTestAccess::before(tools, before);
	REQUIRE(RAHWriteToolsTestAccess::baseline(tools) == OK);
	Ref<DirAccess> access = DirAccess::create(DirAccess::ACCESS_RESOURCES);
	REQUIRE(access->rename("res://noncanonical.tscn", "res://renamed.tscn") == OK);
	Dictionary result;
	Dictionary renames;
	renames["res://noncanonical.tscn"] = "res://renamed.tscn";
	result["_baseline_renames"] = renames;
	const Dictionary accepted = tools.finish("file_move", Dictionary(), result);
	REQUIRE_FALSE(RAHRegistry::is_error(accepted));
	CHECK_FALSE(accepted.has("_baseline_renames"));
	CHECK(Array(Dictionary(accepted["transaction"])["changed"]).size() == 2);

	// Without the hint the same move is judged as a new file and rejected.
	Dictionary again;
	REQUIRE(store.begin("file_move", again) == OK);
	RAHWriteToolsTestAccess::before(tools, again);
	REQUIRE(RAHWriteToolsTestAccess::baseline(tools) == OK);
	REQUIRE(access->rename("res://renamed.tscn", "res://moved_again.tscn") == OK);
	ERR_PRINT_OFF;
	const Dictionary rejected = tools.finish("file_move", Dictionary(), Dictionary());
	ERR_PRINT_ON;
	REQUIRE(RAHRegistry::is_error(rejected));
	CHECK(Dictionary(rejected["details"])["code"] == Variant("invariant_failed"));
}

} // namespace TestRAHFileTools
