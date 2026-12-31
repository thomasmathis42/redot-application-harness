/**************************************************************************/
/*  test_rah_node_tools.h                                                 */
/**************************************************************************/
/*  Redot Application Harness (RAH). MIT License. See LICENSE.            */
/**************************************************************************/

#pragma once

#include "../rah_node_tools.h"
#include "../rah_registry.h"
#include "core/object/script_language.h"
#include "modules/gdscript/gdscript.h"
#include "editor/editor_data.h"
#include "scene/main/node.h"
#include "tests/test_macros.h"

struct RAHNodeToolsTestAccess {
	static Dictionary address(Node *p_root, const String &p_path, Node *&r_node) { return RAHNodeTools::_address(p_root, p_path, r_node); }
	static Dictionary nodes(Node *p_root, const Array &p_paths, Vector<Node *> &r_nodes, bool p_reduce = true) { return RAHNodeTools::_nodes(p_root, p_paths, r_nodes, p_reduce); }
	static Dictionary name(Node *p_root, Node *p_node, Node *p_parent, const String &p_name) { return RAHNodeTools::_name(p_root, p_node, p_parent, p_name); }
	static Dictionary type(const String &p_type, EditorData &p_data, const Ref<EditorFeatureProfile> &p_profile, bool &r_custom, String &r_type) { return RAHNodeTools::_type(p_type, p_data, p_profile, r_custom, r_type); }
	static Dictionary visible(Node *p_root, Node *p_node, bool p_refuse_root) { return RAHNodeTools::_visible(p_root, p_node, p_refuse_root); }
	static bool branch_cycle(Node *p_node, const String &p_target) { return RAHNodeTools::_branch_cycle(p_node, p_target); }
	static Dictionary script_base(const String &p_inherits, EditorData &p_data, String &r_native) { return RAHNodeTools::_script_base(p_inherits, p_data, r_native); }
};

namespace TestRAHNodeTools {

TEST_CASE("[SceneTree][RAH] Node arguments stay within the scene and reduce top selections") {
	RAHRegistry registry;
	Node *root = memnew(Node);
	root->set_name("Root");
	Node *child = memnew(Node);
	child->set_name("Child");
	root->add_child(child);
	Node *leaf = memnew(Node);
	leaf->set_name("Leaf");
	child->add_child(leaf);
	Node *resolved = nullptr;
	for (const String &invalid : { "/root", "../Root", "Child/../Child", "Child:property", "Child\\Leaf" }) {
		const Dictionary failure = RAHNodeToolsTestAccess::address(root, invalid, resolved);
		CHECK(Dictionary(failure["details"])["code"] == Variant("bad_argument"));
		CHECK(resolved == nullptr);
	}
	CHECK(RAHNodeToolsTestAccess::address(root, ".", resolved).is_empty());
	CHECK(resolved == root);
	CHECK(RAHNodeToolsTestAccess::address(root, "Child/Leaf", resolved).is_empty());
	CHECK(resolved == leaf);
	CHECK_FALSE(RAHNodeToolsTestAccess::address(root, "Missing", resolved).is_empty());
	Vector<Node *> nodes;
	CHECK_FALSE(RAHNodeToolsTestAccess::nodes(root, Array(), nodes).is_empty());
	CHECK_FALSE(RAHNodeToolsTestAccess::nodes(root, Array{ "Child", "./Child" }, nodes).is_empty());
	CHECK_FALSE(RAHNodeToolsTestAccess::nodes(root, Array{ 7 }, nodes).is_empty());
	CHECK(RAHNodeToolsTestAccess::nodes(root, Array{ "Child/Leaf", "Child" }, nodes).is_empty());
	REQUIRE(nodes.size() == 1);
	CHECK(nodes[0] == child);
	memdelete(root);
}

TEST_CASE("[SceneTree][RAH] Rename arguments refuse sanitizing and unique-name conflicts") {
	RAHRegistry registry;
	Node *root = memnew(Node);
	root->set_name("Root");
	Node *child = memnew(Node);
	child->set_name("Child");
	root->add_child(child);
	child->set_owner(root);
	Node *unique = memnew(Node);
	unique->set_name("Unique");
	Node *group = memnew(Node);
	group->set_name("Group");
	root->add_child(group);
	group->add_child(unique);
	unique->set_owner(root);
	unique->set_unique_name_in_owner(true);
	for (const String &invalid : { "", "%", " Leading", "Trailing ", "a/b", "a:b", "a@b", "a%b" }) {
		CHECK_FALSE(RAHNodeToolsTestAccess::name(root, child, root, invalid).is_empty());
	}
	CHECK_FALSE(RAHNodeToolsTestAccess::name(root, root, root, "%Root").is_empty());
	const Dictionary conflict = RAHNodeToolsTestAccess::name(root, child, root, "%Unique");
	CHECK(Dictionary(conflict["details"])["reason"] == Variant("unique_name_taken"));
	CHECK(RAHNodeToolsTestAccess::name(root, unique, group, "%Unique").is_empty());
	CHECK(RAHNodeToolsTestAccess::name(root, child, root, "Unique").is_empty());
	CHECK(RAHNodeToolsTestAccess::name(root, nullptr, root, "NewNode").is_empty());
	memdelete(root);
}

TEST_CASE("[SceneTree][RAH] Unique names use the sibling-normalized candidate for rename and add") {
	RAHRegistry registry;
	Node *root = memnew(Node);
	root->set_name("Root");
	Node *child = memnew(Node);
	child->set_name("Child");
	root->add_child(child);
	child->set_owner(root);
	Node *sibling = memnew(Node);
	sibling->set_name("Taken");
	root->add_child(sibling);
	sibling->set_owner(root);
	Node *branch = memnew(Node);
	branch->set_name("Branch");
	root->add_child(branch);
	Node *unique = memnew(Node);
	unique->set_name("Taken");
	branch->add_child(unique);
	unique->set_owner(root);
	unique->set_unique_name_in_owner(true);
	// The raw unique name exists, but the editor first chooses a free sibling name.
	CHECK(RAHNodeToolsTestAccess::name(root, child, root, "%Taken").is_empty());
	CHECK(RAHNodeToolsTestAccess::name(root, nullptr, root, "%Taken").is_empty());
	unique->set_name(root->prevalidate_child_name(child, "Taken"));
	CHECK_FALSE(RAHNodeToolsTestAccess::name(root, child, root, "%Taken").is_empty());
	CHECK_FALSE(RAHNodeToolsTestAccess::name(root, nullptr, root, "%Taken").is_empty());
	memdelete(root);
}

TEST_CASE("[RAH] Node type resolution mirrors native CreateDialog restrictions") {
	RAHRegistry registry;
	EditorData data;
	bool custom = true;
	String type;
	CHECK(RAHNodeToolsTestAccess::type("Node2D", data, Ref<EditorFeatureProfile>(), custom, type).is_empty());
	CHECK_FALSE(custom);
	CHECK(type == "Node2D");
	for (const String &invalid : { "Resource", "Object", "Viewport", "EditorPlugin", "ScriptCreateDialog" }) {
		const Dictionary failure = RAHNodeToolsTestAccess::type(invalid, data, Ref<EditorFeatureProfile>(), custom, type);
		CHECK(Dictionary(failure["details"])["code"] == Variant("bad_argument"));
	}
	const Dictionary missing = RAHNodeToolsTestAccess::type("Nod2D", data, Ref<EditorFeatureProfile>(), custom, type);
	CHECK(Dictionary(missing["details"])["code"] == Variant("not_found"));
	const Array suggestions = Dictionary(missing["details"])["suggestions"];
	CHECK(suggestions.size() <= 5);
	CHECK(suggestions.has("Node2D"));
	Ref<EditorFeatureProfile> profile;
	profile.instantiate();
	profile->set_disable_class("Node2D", true);
	CHECK_FALSE(RAHNodeToolsTestAccess::type("Node2D", data, profile, custom, type).is_empty());
	// The same registry path must classify non-Node script inheritance before loading.
	ScriptServer::add_global_class("RAHNotANode", "Resource", "GDScript", "res://unavailable.gd", false, false);
	CHECK_FALSE(RAHNodeToolsTestAccess::type("RAHNotANode", data, Ref<EditorFeatureProfile>(), custom, type).is_empty());
	ScriptServer::remove_global_class("RAHNotANode");
}

TEST_CASE("[RAH] Custom type filters check both the requested name and native base") {
	RAHRegistry registry;
	EditorData data;
	Ref<GDScript> script;
	script.instantiate();
	data.add_custom_type("EditorHiddenThing", "Node2D", script, Ref<Texture2D>());
	data.add_custom_type("VisibleThing", "Node2D", script, Ref<Texture2D>());
	data.add_custom_type("HiddenBaseThing", "EditorPlugin", script, Ref<Texture2D>());
	Ref<EditorFeatureProfile> profile;
	profile.instantiate();
	bool custom;
	String type;
	CHECK_FALSE(RAHNodeToolsTestAccess::type("EditorHiddenThing", data, profile, custom, type).is_empty());
	CHECK_FALSE(RAHNodeToolsTestAccess::type("HiddenBaseThing", data, profile, custom, type).is_empty());
	CHECK(RAHNodeToolsTestAccess::type("VisibleThing", data, profile, custom, type).is_empty());
	profile->set_disable_class("VisibleThing", true);
	CHECK_FALSE(RAHNodeToolsTestAccess::type("VisibleThing", data, profile, custom, type).is_empty());
	profile->set_disable_class("VisibleThing", false);
	profile->set_disable_class("Node2D", true);
	CHECK_FALSE(RAHNodeToolsTestAccess::type("VisibleThing", data, profile, custom, type).is_empty());
	ScriptServer::add_global_class("RAHHiddenBase", "EditorPlugin", "GDScript", "res://unavailable.gd", false, false);
	const Dictionary failure = RAHNodeToolsTestAccess::type("RAHHiddenBase", data, Ref<EditorFeatureProfile>(), custom, type);
	CHECK(String(failure["message"]).contains("hidden by CreateDialog"));
	CHECK(String(Dictionary(failure["details"])["reason"]) == "hidden");
	ScriptServer::remove_global_class("RAHHiddenBase");
}

TEST_CASE("[RAH] Type refusals carry a reason") {
	RAHRegistry registry;
	EditorData data;
	bool custom;
	String type;
	const Dictionary abstract = RAHNodeToolsTestAccess::type("Viewport", data, Ref<EditorFeatureProfile>(), custom, type);
	CHECK(String(Dictionary(abstract["details"])["code"]) == "bad_argument");
	CHECK(String(Dictionary(abstract["details"])["reason"]) == "abstract");
	const Dictionary resource = RAHNodeToolsTestAccess::type("Resource", data, Ref<EditorFeatureProfile>(), custom, type);
	CHECK(String(Dictionary(resource["details"])["reason"]) == "not_node");
}

TEST_CASE("[RAH] Node tool descriptors require explicit scenes and strict list items") {
	RAHRegistry registry;
	RAHNodeTools tools;
	tools.register_tools(&registry);
	for (const String &name : { "node_add", "node_instance", "node_rename", "node_reparent", "node_delete" }) {
		CHECK(registry.has_tool(name));
		const Dictionary descriptor = registry.get_tool_descriptor(name);
		CHECK_FALSE(bool(Dictionary(descriptor["annotations"])["readOnlyHint"]));
		CHECK(bool(Dictionary(descriptor["annotations"])["destructiveHint"]) == (name == "node_delete"));
		CHECK(bool(registry.call_tool(name, Dictionary())["protocol_error"]));
	}
	Dictionary args;
	args["scene"] = "res://main.tscn";
	args["nodes"] = Array{ 1 };
	CHECK(bool(registry.call_tool("node_delete", args)["protocol_error"]));
	args["nodes"] = Array{ "." };
	args["extra"] = true;
	CHECK(bool(registry.call_tool("node_delete", args)["protocol_error"]));
}

TEST_CASE("[SceneTree][RAH] Visibility rules for scene operations follow the Scene dock") {
	RAHRegistry registry;
	Node *root = memnew(Node);
	root->set_name("Root");
	Node *instance = memnew(Node);
	instance->set_name("Instance");
	root->add_child(instance);
	instance->set_owner(root);
	Node *inner = memnew(Node);
	inner->set_name("Inner");
	instance->add_child(inner);
	inner->set_owner(instance);
	Node *added = memnew(Node);
	added->set_name("Added");
	instance->add_child(added);
	added->set_owner(root);
	Node *unowned = memnew(Node);
	unowned->set_name("Unowned");
	root->add_child(unowned);
	CHECK(String(Dictionary(Dictionary(RAHNodeToolsTestAccess::visible(root, root, true))["details"])["reason"]) == "root");
	CHECK(RAHNodeToolsTestAccess::visible(root, root, false).is_empty());
	CHECK(RAHNodeToolsTestAccess::visible(root, instance, true).is_empty());
	CHECK(RAHNodeToolsTestAccess::visible(root, added, true).is_empty());
	CHECK(String(Dictionary(Dictionary(RAHNodeToolsTestAccess::visible(root, inner, true))["details"])["reason"]) == "non_editable_instance");
	CHECK(String(Dictionary(Dictionary(RAHNodeToolsTestAccess::visible(root, unowned, true))["details"])["reason"]) == "unowned");
	root->set_editable_instance(instance, true);
	CHECK(RAHNodeToolsTestAccess::visible(root, inner, true).is_empty());
	Node *internal = memnew(Node);
	root->add_child(internal, false, Node::INTERNAL_MODE_FRONT);
	CHECK(String(Dictionary(Dictionary(RAHNodeToolsTestAccess::visible(root, internal, false))["details"])["reason"]) == "internal");

	// The dock lists nothing below a node it does not list, even a node the scene owns.
	Node *nested = memnew(Node);
	nested->set_name("Nested");
	inner->add_child(nested);
	nested->set_owner(root);
	CHECK(RAHNodeToolsTestAccess::visible(root, nested, true).is_empty()); // The instance is editable.
	root->set_editable_instance(instance, false);
	Dictionary hidden = RAHNodeToolsTestAccess::visible(root, nested, true);
	CHECK(String(Dictionary(hidden["details"])["reason"]) == "non_editable_instance");
	CHECK(String(Dictionary(hidden["details"])["hidden_by"]) == "Instance/Inner");
	Node *internal_parent = memnew(Node);
	internal_parent->set_name("InternalParent");
	root->add_child(internal_parent, false, Node::INTERNAL_MODE_FRONT);
	Node *below_internal = memnew(Node);
	below_internal->set_name("BelowInternal");
	internal_parent->add_child(below_internal);
	below_internal->set_owner(root);
	hidden = RAHNodeToolsTestAccess::visible(root, below_internal, true);
	CHECK(String(Dictionary(hidden["details"])["reason"]) == "internal");
	CHECK(String(Dictionary(hidden["details"])["hidden_by"]) == "InternalParent");
	Node *below_unowned = memnew(Node);
	below_unowned->set_name("BelowUnowned");
	unowned->add_child(below_unowned);
	below_unowned->set_owner(root);
	hidden = RAHNodeToolsTestAccess::visible(root, below_unowned, true);
	CHECK(String(Dictionary(hidden["details"])["reason"]) == "unowned");
	CHECK(String(Dictionary(hidden["details"])["hidden_by"]) == "Unowned");
	memdelete(root);
}

TEST_CASE("[SceneTree][RAH] Detach-style node lists keep descendants of selected ancestors") {
	RAHRegistry registry;
	Node *root = memnew(Node);
	root->set_name("Root");
	Node *child = memnew(Node);
	child->set_name("Child");
	root->add_child(child);
	Node *leaf = memnew(Node);
	leaf->set_name("Leaf");
	child->add_child(leaf);
	Vector<Node *> nodes;
	CHECK(RAHNodeToolsTestAccess::nodes(root, Array{ "Child/Leaf", "Child" }, nodes).is_empty());
	CHECK(nodes.size() == 1);
	CHECK(RAHNodeToolsTestAccess::nodes(root, Array{ "Child/Leaf", "Child" }, nodes, false).is_empty());
	REQUIRE(nodes.size() == 2);
	CHECK(nodes.has(child));
	CHECK(nodes.has(leaf));
	memdelete(root);
}

TEST_CASE("[SceneTree][RAH] A saved branch cannot contain the scene it overwrites") {
	RAHRegistry registry;
	Node *branch = memnew(Node);
	branch->set_name("Branch");
	Node *plain = memnew(Node);
	plain->set_name("Plain");
	branch->add_child(plain);
	CHECK_FALSE(RAHNodeToolsTestAccess::branch_cycle(branch, "res://target.tscn"));
	Node *nested = memnew(Node);
	nested->set_name("Nested");
	plain->add_child(nested);
	nested->set_scene_file_path("res://target.tscn");
	CHECK(RAHNodeToolsTestAccess::branch_cycle(branch, "res://target.tscn"));
	CHECK_FALSE(RAHNodeToolsTestAccess::branch_cycle(branch, "res://other.tscn"));
	memdelete(branch);
}

TEST_CASE("[SceneTree][RAH] New script bases resolve to native classes") {
	RAHRegistry registry;
	EditorData data;
	String native;
	CHECK(RAHNodeToolsTestAccess::script_base("Sprite2D", data, native).is_empty());
	CHECK(native == "Sprite2D");
	CHECK_FALSE(RAHNodeToolsTestAccess::script_base("NoSuchBase", data, native).is_empty());
	CHECK(native.is_empty());
	ScriptServer::add_global_class("RAHScriptBase", "Node2D", "GDScript", "res://unavailable.gd", false, false);
	CHECK(RAHNodeToolsTestAccess::script_base("RAHScriptBase", data, native).is_empty());
	CHECK(native == "Node2D");
	ScriptServer::remove_global_class("RAHScriptBase");
}

TEST_CASE("[RAH] Scene operation tool descriptors require explicit scenes and nodes") {
	RAHRegistry registry;
	RAHNodeTools tools;
	tools.register_tools(&registry);
	for (const String &name : { "node_duplicate", "node_change_type", "node_save_branch", "node_attach_script", "node_detach_script" }) {
		CHECK(registry.has_tool(name));
		const Dictionary descriptor = registry.get_tool_descriptor(name);
		CHECK_FALSE(bool(Dictionary(descriptor["annotations"])["readOnlyHint"]));
		CHECK(bool(Dictionary(descriptor["annotations"])["destructiveHint"]) == (name == "node_save_branch"));
		CHECK(bool(registry.call_tool(name, Dictionary())["protocol_error"]));
		Dictionary args;
		args["scene"] = "res://main.tscn";
		args["extra"] = true;
		CHECK(bool(registry.call_tool(name, args)["protocol_error"]));
	}
	Dictionary args;
	args["scene"] = "res://main.tscn";
	args["nodes"] = Array{ 1 };
	CHECK(bool(registry.call_tool("node_duplicate", args)["protocol_error"]));
	args["nodes"] = Array{ "." };
	CHECK(bool(registry.call_tool("node_change_type", args)["protocol_error"]));
	args["node"] = ".";
	CHECK(bool(registry.call_tool("node_save_branch", args)["protocol_error"]));
}

} // namespace TestRAHNodeTools
