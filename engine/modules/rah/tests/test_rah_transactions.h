/**************************************************************************/
/*  test_rah_transactions.h                                               */
/**************************************************************************/
/*  Redot Application Harness (RAH). MIT License. See LICENSE.            */
/**************************************************************************/

#pragma once

#include "tests/test_macros.h"

#include "../rah_invariant_checker.h"
#include "../rah_read_support.h"
#include "../rah_registry.h"
#include "../rah_transaction_store.h"
#include "../rah_write_tools.h"
#include "tests/core/config/test_project_settings.h"
#include "core/io/json.h"
#include "core/io/resource_uid.h"
#include "core/os/time.h"

#include "core/io/dir_access.h"
#include "core/io/file_access.h"
#include "core/os/os.h"
#include "scene/3d/mesh_instance_3d.h"
#include "scene/main/node.h"
#include "scene/resources/packed_scene.h"
#include "scene/resources/3d/primitive_meshes.h"

#include <thread>

struct RAHTransactionStoreTestAccess {
	static Error scan(RAHTransactionStore &p_store, const String &p_path, Dictionary &r_manifest) { return p_store._scan(p_path, r_manifest, true); }
	static Error write(const String &p_path, const Vector<uint8_t> &p_bytes) { return RAHTransactionStore::_write_bytes(p_path, p_bytes); }
	static void recent(RAHTransactionStore &p_store) { p_store.last_scan_time = uint64_t(Time::get_singleton()->get_unix_time_from_system()); }
	static void poison_stamp(RAHTransactionStore &p_store, const String &p_path) { p_store.stamps[p_path].hash = "unreachable cached hash"; }
	static bool has_stamp(RAHTransactionStore &p_store, const String &p_path) { return p_store.stamps.has(p_path); }
};

struct RAHInvariantCheckerTestAccess {
	using LoadErrors = RAHInvariantChecker::LoadErrors;
	static Array scene(const Ref<SceneState> &p_state, Node *p_instance = nullptr) { return RAHInvariantChecker::_scene_state(p_state, p_instance); }
	static String stable(const String &p_text) { return RAHInvariantChecker::_stable_text(p_text); }
};

struct RAHWriteToolsTestAccess {
	static Dictionary decode(const PropertyInfo &p_info, Variant &r_value) { return RAHWriteTools::_decode_property(p_info, r_value, ""); }
	static Dictionary construct(const String &p_class, Ref<Resource> &r_resource, int p_depth = 0) { return RAHWriteTools::_new_resource(p_class, Dictionary(), "", r_resource, p_depth); }
	static Dictionary convert(const String &p_property, Variant::Type p_type, Variant &r_value) { return RAHWriteTools::_property_value(p_property, p_type, r_value); }
	static bool editable(Node *p_root, Node *p_node) { return RAHWriteTools::_editable(p_root, p_node); }
	static bool affected(const String &p_path, const Array &p_changes) { return RAHWriteTools::_affected(p_path, p_changes); }
	using SceneTab = RAHWriteTools::SceneTab;
	static Array reload(const Vector<SceneTab> &p_open, const Array &p_changes, const Vector<SceneTab> &p_recorded, Array &r_stale, const Dictionary &p_moves = Dictionary()) { return RAHWriteTools::_reload_targets(p_open, p_changes, p_recorded, p_moves, r_stale); }
	static SceneTab tab(int p_history, const String &p_path, bool p_unsaved = false) {
		SceneTab tab;
		tab.history_id = p_history;
		tab.path = p_path;
		tab.unsaved = p_unsaved;
		return tab;
	}
	static Dictionary rollback(RAHWriteTools &p_tools, const Array &p_changes, const Dictionary &p_failure) { return p_tools._rollback(p_changes, p_failure); }
	static void inject(RAHWriteTools &p_tools, const String &p_point) { p_tools.injected.insert(p_point); }
	static Dictionary list(RAHWriteTools &p_tools) { p_tools.store_ready = true; return p_tools._transaction_list(Dictionary()); }
	static Dictionary revert(RAHWriteTools &p_tools, const Dictionary &p_args) { return p_tools._transaction_revert(p_args); }
	static RAHTransactionStore &store(RAHWriteTools &p_tools) { return p_tools.store; }
	static void before(RAHWriteTools &p_tools, const Dictionary &p_before) { p_tools.before = p_before; }
	static Error remove_copy_backup(RAHWriteTools &p_tools, const String &p_sidecar, const Dictionary &p_copied, Dictionary &r_after) { return p_tools._remove_copy_backup(p_sidecar, p_copied, r_after); }
	static Error baseline(RAHWriteTools &p_tools) { p_tools.writing = true; return p_tools._capture_invariant_baseline(); }
	static Dictionary rekey(Dictionary p_baseline, const Dictionary &p_moves) {
		RAHWriteTools tools;
		tools.invariant_baseline = p_baseline;
		tools._rekey_baselines(p_moves);
		return tools.invariant_baseline;
	}
};

namespace TestRAHTransactions {

struct Workspace {
	String root = OS::get_singleton()->get_temp_path().path_join("rah-round2-test-" + itos(OS::get_singleton()->get_ticks_usec()));
	String previous = TestProjectSettingsInternalsAccessor::resource_path();
	Workspace() {
		DirAccess::make_dir_recursive_absolute(root.path_join("project"));
		TestProjectSettingsInternalsAccessor::resource_path() = root.path_join("project");
	}
	~Workspace() {
		TestProjectSettingsInternalsAccessor::resource_path() = previous;
		// Only this constructor's uniquely named temporary tree is removed.
		Ref<DirAccess> dir = DirAccess::open(root);
		if (dir.is_valid()) {
			dir->erase_contents_recursive();
			DirAccess::remove_absolute(root);
		}
	}
	void write(const String &p_path, const String &p_text) {
		Ref<FileAccess> file = FileAccess::open(p_path, FileAccess::WRITE);
		REQUIRE(file.is_valid());
		file->store_string(p_text);
		file->close();
	}
	String state() const { return root.path_join("state"); }
};


TEST_CASE("[RAH] Manifest diff distinguishes create modify delete and no-op") {
	Dictionary before;
	before["res://deleted"] = "a";
	before["res://modified"] = "b";
	before["res://same"] = "c";
	Dictionary after;
	after["res://added"] = "d";
	after["res://modified"] = "e";
	after["res://same"] = "c";
	const Array changes = RAHTransactionStore::diff(before, after);
	REQUIRE(changes.size() == 3);
	CHECK(Dictionary(changes[0])["path"] == Variant("res://added"));
	CHECK(Dictionary(changes[0])["before"].get_type() == Variant::NIL);
	CHECK(Dictionary(changes[0])["after"] == Variant("d"));
	CHECK(Dictionary(changes[1])["after"].get_type() == Variant::NIL);
	CHECK(Dictionary(changes[2])["before"] == Variant("b"));
	CHECK(Dictionary(changes[2])["after"] == Variant("e"));
	CHECK(RAHTransactionStore::diff(before, before).is_empty());
}

TEST_CASE("[RAH] Content store deduplicates bytes and retains sequential history on reopen") {
	const String root = OS::get_singleton()->get_temp_path().path_join("rah-store-test-" + itos(OS::get_singleton()->get_ticks_usec()));
	const String source = root.path_join("source");
	REQUIRE(DirAccess::make_dir_recursive_absolute(source) == OK);
	for (const String &name : { String("a"), String("b") }) {
		Ref<FileAccess> file = FileAccess::open(source.path_join(name), FileAccess::WRITE);
		REQUIRE(file.is_valid());
		file->store_string("same bytes");
	}
	RAHTransactionStore store;
	REQUIRE(store.open(root.path_join("store")) == OK);
	Dictionary manifest;
	REQUIRE(RAHTransactionStoreTestAccess::scan(store, source, manifest) == OK);
	REQUIRE(manifest.size() == 2);
	CHECK(manifest[source.path_join("a")] == manifest[source.path_join("b")]);
	const String hash = manifest[source.path_join("a")];
	CHECK(FileAccess::get_file_as_string(root.path_join("store/blobs").path_join(hash)) == "same bytes");
	Dictionary after;
	after["res://a"] = hash;
	Dictionary args;
	args["path"] = "res://a";
	Dictionary transaction;
	REQUIRE(store.accept("test", args, after, RAHTransactionStore::diff(Dictionary(), after), Variant(), transaction) == OK);
	CHECK(transaction["id"] == Variant(1));
	RAHTransactionStore reopened;
	REQUIRE(reopened.open(root.path_join("store")) == OK);
	REQUIRE(reopened.get_log().size() == 1);
	CHECK(Dictionary(reopened.get_log()[0])["id"].get_type() == Variant::INT);
	CHECK(Dictionary(reopened.get_log()[0])["tool"] == Variant("test"));
	CHECK(Array(Dictionary(reopened.get_log()[0])["changes"]).size() == 1);
	Array reverted_ids{ 1 };
	REQUIRE(reopened.accept("revert", Dictionary(), Dictionary(), RAHTransactionStore::diff(after, Dictionary()), reverted_ids, transaction) == OK);
	// The next call clears its scratch array; accepted history must own a copy.
	reverted_ids.clear();
	CHECK(transaction["id"] == Variant(2));
	CHECK(Dictionary(reopened.get_log()[1])["reverts"] == Variant(Array{ 1 }));
	RAHTransactionStore twice_reopened;
	REQUIRE(twice_reopened.open(root.path_join("store")) == OK);
	CHECK(Dictionary(twice_reopened.get_log()[1])["id"].get_type() == Variant::INT);
	CHECK(Array(Dictionary(twice_reopened.get_log()[1])["reverts"])[0].get_type() == Variant::INT);
	// Remove only this test's named scratch files, never a recursive target.
	for (const String &name : { source.path_join("a"), source.path_join("b"), root.path_join("store/blobs").path_join(hash), root.path_join("store/log.jsonl"), root.path_join("store/manifest.json") }) {
		CHECK(DirAccess::remove_absolute(name) == OK);
	}
	CHECK(DirAccess::remove_absolute(root.path_join("store/blobs")) == OK);
	CHECK(DirAccess::remove_absolute(root.path_join("store")) == OK);
	CHECK(DirAccess::remove_absolute(source) == OK);
	CHECK(DirAccess::remove_absolute(root) == OK);
}

TEST_CASE("[RAH] Checker reports dangling parent paths and signal endpoints") {
	Ref<SceneState> state;
	state.instantiate();
	const int node_type = state->add_name("Node");
	const int root_name = state->add_name("Root");
	state->add_node(-1, -1, node_type, root_name, -1, -1);
	const int missing = state->add_node_path(NodePath("Missing"));
	// SceneState encodes external paths with FLAG_ID_IS_PATH.
	state->add_node(missing | SceneState::FLAG_ID_IS_PATH, 0, node_type, state->add_name("Child"), -1, -1);
	const Array errors = RAHInvariantCheckerTestAccess::scene(state);
	CHECK_FALSE(errors.is_empty());
	state->add_connection(missing | SceneState::FLAG_ID_IS_PATH, 0, state->add_name("ready"), state->add_name("on_ready"), 2, 0, Vector<int>());
	CHECK(RAHInvariantCheckerTestAccess::scene(state).size() > errors.size());
}

TEST_CASE("[RAH] Saved unique names are checked before instantiation can disable collisions") {
	Ref<SceneState> state;
	state.instantiate();
	const int type = state->add_name("Node");
	state->add_node(-1, -1, type, state->add_name("Root"), -1, -1);
	state->add_node(0, 0, type, state->add_name("Branch"), -1, -1);
	const int first = state->add_node(0, 0, type, state->add_name("Unique"), -1, -1);
	const int second = state->add_node(1, 0, type, state->add_name("Unique"), -1, -1);
	const int property = state->add_name("unique_name_in_owner");
	const int value = state->add_value(true);
	state->add_node_property(first, property, value);
	state->add_node_property(second, property, value);
	CHECK_FALSE(RAHInvariantCheckerTestAccess::scene(state).is_empty());
}

TEST_CASE("[SceneTree][RAH] E1 collision generated on a mesh root must pass ownership before save") {
	MeshInstance3D *root = memnew(MeshInstance3D);
	root->set_name("Mesh");
	root->set_mesh(Ref<BoxMesh>(memnew(BoxMesh)));
	root->create_trimesh_collision();
	REQUIRE(root->get_child_count() == 1);
	Node *body = root->get_child(0);
	REQUIRE(body->get_child_count() == 1);
	CHECK(RAHInvariantChecker::ownership(root).size() == 2);
	body->set_owner(root);
	CHECK(RAHInvariantChecker::ownership(root).size() == 1);
	body->get_child(0)->set_owner(root);
	CHECK(RAHInvariantChecker::ownership(root).is_empty());
	memdelete(root);
}

TEST_CASE("[RAH] Live ownership catches nodes the saver would silently omit") {
	Node *root = memnew(Node);
	root->set_name("Root");
	Node *child = memnew(Node);
	child->set_name("Child");
	root->add_child(child);
	CHECK(RAHInvariantChecker::ownership(root).size() == 1);
	child->set_owner(root);
	CHECK(RAHInvariantChecker::ownership(root).is_empty());
	Node *internal = memnew(Node);
	root->add_child(internal, false, Node::INTERNAL_MODE_BACK);
	CHECK(RAHInvariantChecker::ownership(root).is_empty());
	Node *unowned = memnew(Node);
	internal->add_child(unowned);
	CHECK(RAHInvariantChecker::ownership(root).size() == 1);
	unowned->set_owner(root);
	CHECK(RAHInvariantChecker::ownership(root).size() == 1);
	memdelete(root);
}

TEST_CASE("[SceneTree][RAH] Live ownership ignores unowned nodes that are about to be freed") {
	Node *root = memnew(Node);
	root->set_name("Root");
	Node *helper = memnew(Node);
	helper->set_name("Helper");
	root->add_child(helper);
	Node *inner = memnew(Node);
	inner->set_name("Inner");
	helper->add_child(inner);
	CHECK(RAHInvariantChecker::ownership(root).size() == 2);
	helper->queue_free();
	CHECK(RAHInvariantChecker::ownership(root).is_empty()); // The helper and its subtree are skipped.
	memdelete(root);
}

TEST_CASE("[SceneTree][RAH] Live ownership still checks queued nodes the scene owns") {
	Node *root = memnew(Node);
	root->set_name("Root");
	Node *owned = memnew(Node);
	owned->set_name("Owned");
	root->add_child(owned);
	owned->set_owner(root);
	Node *loose = memnew(Node);
	loose->set_name("Loose");
	owned->add_child(loose); // No owner: the saver would omit it.
	CHECK(RAHInvariantChecker::ownership(root).size() == 1);
	owned->queue_free();
	// Queued, but owned by the scene: still checked, subtree included.
	const Array errors = RAHInvariantChecker::ownership(root);
	REQUIRE(errors.size() == 1);
	CHECK(String(errors[0]).contains("Owned/Loose"));
	// An owned node below an unowned one is still reported when it is the queued node.
	owned->set_name("Kept");
	Node *unowned = memnew(Node);
	unowned->set_name("Unowned");
	root->add_child(unowned);
	Node *below = memnew(Node);
	below->set_name("Below");
	unowned->add_child(below);
	below->set_owner(root);
	below->queue_free();
	CHECK(RAHInvariantChecker::ownership(root).size() == 3); // Kept/Loose, Unowned, and Unowned/Below.
	// An unowned node queued for deletion is skipped with its whole subtree, scene-owned descendants included
	// (E32): only the owned Kept/Loose error remains.
	unowned->queue_free();
	const Array skipped = RAHInvariantChecker::ownership(root);
	REQUIRE(skipped.size() == 1);
	CHECK(String(skipped[0]).contains("Kept/Loose"));
	memdelete(root);
}

TEST_CASE("[RAH] Serialization comparison only ignores location-dependent UID attributes") {
	const String first = "[gd_scene format=3 uid=\"uid://a\"]\n[node name=\"Root\" type=\"Node\"]\ntext = \" uid=\\\"keep\\\"\"\n";
	const String second = "[gd_scene format=3]\n[node name=\"Root\" type=\"Node\"]\ntext = \" uid=\\\"keep\\\"\"\n";
	CHECK(RAHInvariantCheckerTestAccess::stable(first) == second);
	CHECK(RAHInvariantCheckerTestAccess::stable(first.replace("\n", "\r\n")) == second);
	CHECK(RAHInvariantCheckerTestAccess::stable(second.replace("Root", "Other")) != second);
	CHECK(RAHInvariantChecker::is_resource("res://scene.tscn"));
	CHECK(RAHInvariantChecker::is_resource("res://data.res"));
	CHECK(RAHInvariantChecker::is_resource("res://scene.scn"));
	CHECK(RAHInvariantChecker::is_resource("res://paint.material"));
	CHECK(RAHInvariantChecker::is_resource("res://surface.PHYMAT"));
	CHECK(RAHInvariantChecker::tracks_dependencies("res://shader.gdshaderinc"));
	CHECK_FALSE(RAHInvariantChecker::tracks_dependencies("res://image.png"));
	CHECK_FALSE(RAHInvariantChecker::is_resource("res://script.gd"));
}

TEST_CASE("[RAH] An overwrite carries only the incoming file's invariant baseline") {
	const String source = "res://incoming/paint.material";
	const String dest = "res://paint.material";
	const Dictionary moves{ { source, dest } };
	Dictionary baseline{ { dest, Array() } };
	CHECK(RAHWriteToolsTestAccess::rekey(baseline.duplicate(), moves).is_empty());
	baseline[source] = Array{ "invalid " + source };
	const Dictionary moved = RAHWriteToolsTestAccess::rekey(baseline, moves);
	REQUIRE(moved.size() == 1);
	REQUIRE(moved.has(dest));
	CHECK(Array(moved[dest]).has("invalid " + dest));
}

TEST_CASE("[RAH] Native file selection distinguishes binary headers and protects prior resources") {
	Workspace workspace;
	const String path = "res://asset.mesh";
	workspace.write(path, "foreign");
	CHECK_FALSE(RAHInvariantChecker::tracks_dependencies(path));
	CHECK(RAHInvariantChecker::is_resource_file(path, true));
	workspace.write(path, "RSRC");
	CHECK(RAHInvariantChecker::tracks_dependencies(path));
	workspace.write(path, "RSCC");
	CHECK(RAHInvariantChecker::tracks_dependencies(path));
}

TEST_CASE("[RAH] Explicit invariant check rejects missing and disallowed paths") {
	RAHRegistry registry;
	for (const String &path : { String("res://rah-nonexistent-scene.tscn"), String("user://outside.tscn"), String("res://../outside.tscn") }) {
		const Dictionary report = RAHInvariantChecker::check(Array{ path });
		CHECK_FALSE(bool(report["valid"]));
		CHECK_FALSE(Array(Dictionary(Array(report["files"])[0])["errors"]).is_empty());
	}
}

TEST_CASE("[SceneTree][RAH] Duplicating an import discards only a proven intermediate backup") {
	RAHRegistry registry;
	Workspace workspace;
	const String target = "res://hero_copy.png";
	const String sidecar = target + ".import";
	const String backup = sidecar + "~RF38099194.TMP";
	const String previous = sidecar + "~RF123abcde.TMP";
	const String intermediate = "[deps]\nsource_file=\"res://hero.png\"\n";
	const String final_import = "[deps]\nsource_file=\"res://hero_copy.png\"\n";
	workspace.write("res://hero.png", "original");
	workspace.write(previous, intermediate);
	RAHWriteTools tools;
	RAHTransactionStore &store = RAHWriteToolsTestAccess::store(tools);
	REQUIRE(store.open(workspace.state()) == OK);
	Dictionary before;
	REQUIRE(store.begin("file_duplicate", before) == OK);
	RAHWriteToolsTestAccess::before(tools, before);
	REQUIRE(RAHWriteToolsTestAccess::baseline(tools) == OK);
	workspace.write(target, "original");
	workspace.write(sidecar, intermediate);
	Dictionary copied;
	REQUIRE(store.scan(copied, true) == OK);
	workspace.write(sidecar, final_import);
	workspace.write(backup, intermediate);
	Error expected = OK;
	SUBCASE("The old metadata survives reimport") {}
	SUBCASE("Different content under a matching name") {
		workspace.write(backup, "other");
		expected = ERR_INVALID_DATA;
	}
	SUBCASE("More than one matching replacement") {
		workspace.write(sidecar + "~RF01234567.TMP", intermediate);
		expected = ERR_INVALID_DATA;
	}
	SUBCASE("The new metadata refers to another resource") {
		workspace.write(sidecar, "[deps]\nsource_file=\"res://elsewhere.png\"\n");
		expected = ERR_INVALID_DATA;
	}
	SUBCASE("A similar filename remains visible to the transaction") {
		const String unrelated = sidecar + "~RF3809919G.TMP";
		workspace.write(unrelated, intermediate);
		Dictionary after;
		REQUIRE(store.scan(after, true) == OK);
		REQUIRE(RAHWriteToolsTestAccess::remove_copy_backup(tools, sidecar, copied, after) == OK);
		CHECK(after.has(unrelated));
		CHECK(FileAccess::get_file_as_string(unrelated) == intermediate);
		CHECK_FALSE(FileAccess::exists(backup));
		return;
	}
	Dictionary after;
	REQUIRE(store.scan(after, true) == OK);
	SUBCASE("Backup changed since the scan") {
		workspace.write(backup, "modified");
		expected = ERR_BUSY;
	}
	REQUIRE(RAHWriteToolsTestAccess::remove_copy_backup(tools, sidecar, copied, after) == expected);
	CHECK(FileAccess::get_file_as_string(previous) == intermediate);
	if (expected != OK) {
		CHECK(FileAccess::exists(backup));
		RAHWriteToolsTestAccess::rollback(tools, RAHTransactionStore::diff(before, after), RAHReadSupport::error("busy", "copy failed"));
		CHECK(store.get_log().is_empty());
	} else {
		CHECK_FALSE(FileAccess::exists(backup));
		const Dictionary result = tools.finish("file_duplicate", Dictionary(), Dictionary{ { "to", target }, { "type", "file" } });
		REQUIRE_FALSE(RAHRegistry::is_error(result));
		const Array changed = Dictionary(result["transaction"])["changed"];
		const Array expected_paths{ target, sidecar };
		CHECK(changed == expected_paths);
		CHECK(store.get_manifest() == after);
		REQUIRE(store.restore(RAHTransactionStore::diff(before, after)) == OK);
	}
	Dictionary restored;
	REQUIRE(store.scan(restored, true) == OK);
	CHECK(restored == before);
}

TEST_CASE("[SceneTree][RAH] Writes compare blob baselines and recorded restores warn without rejection") {
	RAHRegistry registry;
	Workspace workspace;
	const String path = "res://noncanonical.tscn";
	const String original = "[gd_scene format=3]\n[node name=\"Root\" type=\"Node\"]\n";
	workspace.write(path, original);
	RAHWriteTools tools;
	RAHTransactionStore &store = RAHWriteToolsTestAccess::store(tools);
	REQUIRE(store.open(workspace.state()) == OK);
	Dictionary before;
	REQUIRE(store.begin("edit", before) == OK);
	RAHWriteToolsTestAccess::before(tools, before);
	REQUIRE(RAHWriteToolsTestAccess::baseline(tools) == OK);
	CHECK_FALSE(bool(RAHInvariantChecker::check(Array{ path })["valid"]));
	workspace.write(path, original.replace("Root", "Edited"));
	const Dictionary accepted = tools.finish("edit", Dictionary(), Dictionary());
	REQUIRE_FALSE(RAHRegistry::is_error(accepted));
	CHECK(accepted["transaction"].get_type() == Variant::DICTIONARY);
	CHECK(bool(Dictionary(accepted["invariants"])["valid"]));
	Dictionary edited;
	REQUIRE(store.begin("transaction_revert", edited) == OK);
	RAHWriteToolsTestAccess::before(tools, edited);
	REQUIRE(RAHWriteToolsTestAccess::baseline(tools) == OK);
	REQUIRE(store.restore(RAHTransactionStore::diff(before, edited)) == OK);
	const Dictionary restored = tools.finish("transaction_revert", Dictionary(), Dictionary());
	REQUIRE_FALSE(RAHRegistry::is_error(restored));
	CHECK_FALSE(bool(Dictionary(restored["invariant_warnings"])["valid"]));
	CHECK(FileAccess::get_file_as_string(path) == original);
	// A newly introduced missing endpoint is a new kind/subject, even with an old
	// stable-serialization violation on the same file.
	REQUIRE(store.begin("bad_edit", before) == OK);
	RAHWriteToolsTestAccess::before(tools, before);
	REQUIRE(RAHWriteToolsTestAccess::baseline(tools) == OK);
	workspace.write(path, original + "\n[connection signal=\"ready\" from=\".\" to=\"Missing\" method=\"on_ready\"]\n");
	ERR_PRINT_OFF;
	const Dictionary rejected = tools.finish("bad_edit", Dictionary(), Dictionary());
	ERR_PRINT_ON;
	REQUIRE(RAHRegistry::is_error(rejected));
	CHECK(Dictionary(rejected["details"])["code"] == Variant("invariant_failed"));
	CHECK(FileAccess::get_file_as_string(path) == original);
	CHECK_FALSE(bool(Dictionary(Dictionary(rejected["details"])["invariant_warnings"])["valid"]));
}

TEST_CASE("[RAH] Baseline matching preserves new subjects and fully checks new files") {
	Dictionary baseline;
	baseline["res://old.tscn"] = Array{ "connection endpoint does not exist: Old" };
	Array files;
	for (const String &path : { "res://old.tscn", "res://new.tscn" }) {
		Dictionary file;
		file["path"] = path;
		file["errors"] = Array{ "connection endpoint does not exist: Old", "connection endpoint does not exist: New" };
		file["valid"] = false;
		files.push_back(file);
	}
	Dictionary report;
	report["valid"] = false;
	report["files"] = files;
	const Dictionary checked = RAHInvariantChecker::new_violations(report, baseline);
	const Array checked_files = checked["files"];
	CHECK(Array(Dictionary(checked_files[0])["errors"]).size() == 1);
	CHECK(Array(Dictionary(checked_files[1])["errors"]).size() == 2);
	CHECK_FALSE(bool(checked["valid"]));
	CHECK(Array(Dictionary(Array(report["files"])[0])["errors"]).size() == 2);
}

TEST_CASE("[RAH] Drift is separately journaled and its same-second bytes have their own blob") {
	Workspace workspace;
	workspace.write("res://same.txt", "first");
	RAHTransactionStore store;
	REQUIRE(store.open(workspace.state()) == OK);
	Dictionary before;
	REQUIRE(store.begin("first_call", before) == OK);
	REQUIRE(store.complete(before) == OK);
	const String first = before["res://same.txt"];
	workspace.write("res://same.txt", "other");
	RAHTransactionStoreTestAccess::recent(store);
	RAHTransactionStoreTestAccess::poison_stamp(store, "res://same.txt");
	REQUIRE(store.begin("next_call", before) == OK);
	REQUIRE(store.get_log().size() == 1);
	const Dictionary external = store.get_log()[0];
	CHECK(external["tool"] == Variant("external"));
	const String second = before["res://same.txt"];
	CHECK(first != second);
	CHECK(FileAccess::get_file_as_string(workspace.state().path_join("blobs").path_join(first)) == "first");
	CHECK(FileAccess::get_file_as_string(workspace.state().path_join("blobs").path_join(second)) == "other");
	CHECK(store.restore(external["changes"]) == OK);
	CHECK(FileAccess::get_file_as_string("res://same.txt") == "first");
}

TEST_CASE("[RAH] Pending calls recover interrupted bytes and repair a partial final log line") {
	Workspace workspace;
	workspace.write("res://saved.txt", "before");
	{
		RAHTransactionStore store;
		REQUIRE(store.open(workspace.state()) == OK);
		Dictionary before;
		REQUIRE(store.begin("slow_addon", before) == OK);
		workspace.write("res://saved.txt", "during");
	}
	workspace.write(workspace.state().path_join("log.jsonl"), "{\"id\":1");
	RAHTransactionStore reopened;
	ERR_PRINT_OFF;
	const Error error = reopened.open(workspace.state());
	ERR_PRINT_ON;
	REQUIRE(error == OK);
	REQUIRE(reopened.get_log().size() == 1);
	const Dictionary interrupted = reopened.get_log()[0];
	CHECK(interrupted["tool"] == Variant("interrupted"));
	CHECK(interrupted["interrupted_tool"] == Variant("slow_addon"));
	CHECK_FALSE(FileAccess::exists(workspace.state().path_join("pending.json")));
	CHECK(reopened.restore(interrupted["changes"]) == OK);
	CHECK(FileAccess::get_file_as_string("res://saved.txt") == "before");
	CHECK(FileAccess::get_file_as_string(workspace.state().path_join("log.jsonl")).ends_with("\n"));
}

TEST_CASE("[RAH] A crash after acceptance does not duplicate the completed transaction") {
	Workspace workspace;
	workspace.write("res://unchanged.txt", "baseline");
	RAHTransactionStore store;
	REQUIRE(store.open(workspace.state()) == OK);
	Dictionary before;
	REQUIRE(store.begin("done", before) == OK);
	const String pending = FileAccess::get_file_as_string(workspace.state().path_join("pending.json"));
	workspace.write("res://new.txt", "done");
	Dictionary after, transaction;
	REQUIRE(store.scan(after) == OK);
	REQUIRE(store.accept("done", Dictionary(), after, RAHTransactionStore::diff(before, after), Array(), transaction) == OK);
	workspace.write(workspace.state().path_join("pending.json"), pending);
	// Simulate the platform rename gap after the log was closed successfully.
	REQUIRE(DirAccess::remove_absolute(workspace.state().path_join("manifest.json")) == OK);
	RAHTransactionStore reopened;
	REQUIRE(reopened.open(workspace.state()) == OK);
	CHECK(reopened.get_log().size() == 1);
	CHECK(reopened.get_manifest() == after);
	CHECK_FALSE(FileAccess::exists(workspace.state().path_join("pending.json")));
	RAHTransactionStore inside;
	CHECK(inside.open("res://state") == ERR_FILE_BAD_PATH);
}

TEST_CASE("[RAH] Verified writes detect failed safe-save close and clean the actual temporary") {
	Workspace workspace;
	workspace.write("res://locked.txt", "keep");
	Vector<uint8_t> bytes;
	bytes.push_back('x');
	const bool backup = FileAccess::is_backup_save_enabled();
	FileAccess::set_backup_save(true);
	REQUIRE(FileAccess::set_read_only_attribute("res://locked.txt", true) == OK);
	ERR_PRINT_OFF;
	const Error error = RAHTransactionStoreTestAccess::write("res://locked.txt", bytes);
	ERR_PRINT_ON;
	CHECK(error == ERR_FILE_CANT_WRITE);
	CHECK(FileAccess::get_file_as_string("res://locked.txt") == "keep");
	CHECK(FileAccess::set_read_only_attribute("res://locked.txt", false) == OK);
	Ref<DirAccess> dir = DirAccess::open("res://");
	CHECK(dir->get_files().size() == 1);
	CHECK(RAHTransactionStoreTestAccess::write("res://locked.txt", bytes) == OK);
	CHECK(FileAccess::get_file_as_string("res://locked.txt") == "x");
	FileAccess::set_backup_save(backup);
}

TEST_CASE("[RAH] Restore refuses linked parents and removes target links without following them") {
	Workspace workspace;
	const String outside = workspace.root.path_join("outside");
	REQUIRE(DirAccess::make_dir_recursive_absolute(outside) == OK);
	workspace.write(outside.path_join("keep.txt"), "outside");
	Ref<DirAccess> dir = DirAccess::create(DirAccess::ACCESS_RESOURCES);
	Error linked = dir->create_link(outside, "res://linked");
#ifdef WINDOWS_ENABLED
	if (linked != OK) {
		// Directory junctions exercise the same reparse-point guard without
		// requiring the symbolic-link privilege on the test machine.
		List<String> args;
		args.push_back("/c");
		args.push_back("mklink");
		args.push_back("/J");
		args.push_back(ProjectSettings::get_singleton()->globalize_path("res://linked").replace("/", "\\"));
		args.push_back(outside.replace("/", "\\"));
		String output;
		int status = -1;
		linked = OS::get_singleton()->execute("cmd.exe", args, &output, &status, true);
		REQUIRE(status == 0);
	}
#endif
	REQUIRE(linked == OK);
	REQUIRE(dir->is_link("res://linked"));
	RAHTransactionStore linked_store;
	const String linked_path = ProjectSettings::get_singleton()->globalize_path("res://linked");
	CHECK(linked_store.open(linked_path) == ERR_FILE_BAD_PATH);
	CHECK(linked_store.open(linked_path.path_join("state")) == ERR_FILE_BAD_PATH);
	CHECK(linked_store.open(linked_path.path_join("../state")) == ERR_FILE_BAD_PATH);
	CHECK_FALSE(DirAccess::dir_exists_absolute(outside.path_join("blobs")));
	CHECK_FALSE(DirAccess::dir_exists_absolute(outside.path_join("state")));
	RAHTransactionStore store;
	REQUIRE(store.open(workspace.state()) == OK);
	Dictionary change;
	change["path"] = "res://linked/keep.txt";
	change["before"] = Variant();
	change["after"] = Variant();
	CHECK(store.restore(Array{ change }) == ERR_FILE_BAD_PATH);
	CHECK(FileAccess::get_file_as_string(outside.path_join("keep.txt")) == "outside");
	change["path"] = "res://linked";
	CHECK(store.restore(Array{ change }) == OK);
	CHECK_FALSE(dir->is_link("res://linked"));
	CHECK(FileAccess::get_file_as_string(outside.path_join("keep.txt")) == "outside");
}

TEST_CASE("[RAH] Failed accept never advances history and truncates the appended line") {
	Workspace workspace;
	workspace.write("res://saved.txt", "before");
	RAHTransactionStore store;
	REQUIRE(store.open(workspace.state()) == OK);
	Dictionary before, after, transaction;
	REQUIRE(store.begin("first", before) == OK);
	workspace.write("res://saved.txt", "accepted");
	REQUIRE(store.scan(after) == OK);
	REQUIRE(store.accept("first", Dictionary(), after, RAHTransactionStore::diff(before, after), Array(), transaction) == OK);
	const String log_path = workspace.state().path_join("log.jsonl");
	const String manifest_path = workspace.state().path_join("manifest.json");
	const String original_log = FileAccess::get_file_as_string(log_path);
	const String original_manifest = FileAccess::get_file_as_string(manifest_path);
	REQUIRE(store.begin("rejected", before) == OK);
	workspace.write("res://saved.txt", "rejected");
	REQUIRE(store.scan(after) == OK);
	const Array changes = RAHTransactionStore::diff(before, after);
	SUBCASE("Preparing the temporary manifest fails before the log append") {
		REQUIRE(DirAccess::make_dir_absolute(manifest_path + ".new") == OK);
		CHECK(store.accept("rejected", Dictionary(), after, changes, Array(), transaction) != OK);
		CHECK(DirAccess::remove_absolute(manifest_path + ".new") == OK);
	}
	SUBCASE("Opening the append log fails before manifest commit") {
		REQUIRE(FileAccess::set_read_only_attribute(log_path, true) == OK);
		CHECK(store.accept("rejected", Dictionary(), after, changes, Array(), transaction) != OK);
		CHECK(FileAccess::set_read_only_attribute(log_path, false) == OK);
	}
	SUBCASE("Manifest rename fails after a flushed append") {
		REQUIRE(FileAccess::set_read_only_attribute(manifest_path, true) == OK);
		CHECK(store.accept("rejected", Dictionary(), after, changes, Array(), transaction) != OK);
		CHECK(FileAccess::set_read_only_attribute(manifest_path, false) == OK);
	}
	CHECK(store.get_log().size() == 1);
	CHECK(store.get_manifest() == before);
	CHECK(FileAccess::get_file_as_string(log_path) == original_log);
	CHECK(FileAccess::get_file_as_string(manifest_path) == original_manifest);
	CHECK_FALSE(FileAccess::exists(manifest_path + ".new"));
	CHECK(FileAccess::exists(workspace.state().path_join("pending.json")));
	REQUIRE(store.restore(changes) == OK);
	REQUIRE(store.complete(before) == OK);
	RAHTransactionStore reopened;
	REQUIRE(reopened.open(workspace.state()) == OK);
	CHECK(reopened.get_log().size() == 1);
	CHECK(reopened.get_manifest() == before);
	const Dictionary marker = JSON::parse_string(FileAccess::get_file_as_string(manifest_path));
	CHECK(int64_t(marker["last_transaction_id"]) == 1);
	CHECK(marker["files"] == Variant(before));
}

TEST_CASE("[RAH] A trailing log ahead of the manifest is reconciled against disk") {
	Workspace workspace;
	workspace.write("res://saved.txt", "before");
	RAHTransactionStore store;
	REQUIRE(store.open(workspace.state()) == OK);
	Dictionary before, after, transaction;
	REQUIRE(store.begin("crashing", before) == OK);
	const String manifest_path = workspace.state().path_join("manifest.json");
	const String original_manifest = FileAccess::get_file_as_string(manifest_path);
	const String pending_path = workspace.state().path_join("pending.json");
	const String pending = FileAccess::get_file_as_string(pending_path);
	workspace.write("res://saved.txt", "after");
	REQUIRE(store.scan(after) == OK);
	REQUIRE(store.accept("crashing", Dictionary(), after, RAHTransactionStore::diff(before, after), Array(), transaction) == OK);
	// Crash between the log flush and manifest rename.
	workspace.write(manifest_path, original_manifest);
	workspace.write(pending_path, pending);
	bool restored = false;
	SUBCASE("The after-state is on disk") {}
	SUBCASE("The after-state was rolled back before the crash") {
		REQUIRE(store.restore(RAHTransactionStore::diff(before, after)) == OK);
		restored = true;
	}
	RAHTransactionStore reopened;
	ERR_PRINT_OFF;
	const Error error = reopened.open(workspace.state());
	ERR_PRINT_ON;
	REQUIRE(error == OK);
	CHECK(reopened.get_log().size() == (restored ? 0 : 1));
	CHECK(reopened.get_manifest() == (restored ? before : after));
	CHECK_FALSE(FileAccess::exists(pending_path));
	const String text = FileAccess::get_file_as_string(workspace.state().path_join("log.jsonl"));
	CHECK((restored ? text.is_empty() : text.ends_with("\n")));
	const Dictionary marker = JSON::parse_string(FileAccess::get_file_as_string(manifest_path));
	CHECK(int64_t(marker["last_transaction_id"]) == (restored ? 0 : 1));
}

TEST_CASE("[RAH] Invariant load errors ignore workers and main-thread warnings") {
	RAHRegistry registry;
	RAHInvariantCheckerTestAccess::LoadErrors errors;
	ERR_PRINT_OFF;
	std::thread worker([]() { ERR_PRINT("worker load diagnostic"); });
	worker.join();
	WARN_PRINT("main-thread load warning");
	ERR_PRINT("main-thread load error");
	ERR_PRINT_ON;
	const Array captured = errors.get_errors();
	REQUIRE(captured.size() == 1);
	CHECK(captured[0] == Variant("main-thread load error"));
}

TEST_CASE("[RAH] Transaction script edges survive cycles and recover deleted legacy scripts") {
	RAHRegistry registry;
	Workspace workspace;
	RAHWriteTools tools;
	RAHTransactionStore &store = RAHWriteToolsTestAccess::store(tools);
	REQUIRE(store.open(workspace.state()) == OK);
	Dictionary before, after, transaction;
	REQUIRE(store.begin("create_leaf", before) == OK);
	workspace.write("res://leaf.gd", "extends RefCounted\n");
	REQUIRE(store.scan(after) == OK);
	REQUIRE(store.accept("create_leaf", Dictionary(), after, RAHTransactionStore::diff(before, after), Array(), transaction) == OK);
	before = after.duplicate();
	REQUIRE(DirAccess::make_dir_absolute("res://scripts") == OK);
	workspace.write("res://scripts/mid.gd", "extends '../leaf.gd'\nvar back = load('entry.gd')\n");
	workspace.write("res://entry.gd", "extends RefCounted\nvar mid = preload('scripts/mid.gd')\n"
			"var request = ResourceLoader.load_threaded_request('scripts/mid.gd')\n# load('ignored.gd')\n");
	workspace.write("res://later.tscn", "[gd_scene format=3]\n\n[node name=\"Root\" type=\"Node\"]\n");
	REQUIRE(store.scan(after) == OK);
	REQUIRE(store.accept("use_leaf", Dictionary(), after, RAHTransactionStore::diff(before, after), Array(), transaction) == OK);
	Dictionary entry = store.get_log()[1];
	const Dictionary edges = entry["dependencies"];
	const Array expected{ "res://scripts/mid.gd", "res://leaf.gd" };
	CHECK(Array(edges["res://entry.gd"]) == expected);
	// Simulate an older session with no recorded script edges.
	entry.erase("script_literals");
	entry["dependencies"] = Dictionary();
	before = after.duplicate();
	REQUIRE(DirAccess::remove_absolute("res://scripts/mid.gd") == OK);
	// The new scene references a script only after it stops depending on the leaf.
	workspace.write("res://entry.gd", "extends Node\n");
	workspace.write("res://later.tscn", "[gd_scene load_steps=2 format=3]\n\n[ext_resource type=\"Script\" path=\"res://entry.gd\" id=\"1\"]\n\n"
			"[node name=\"Root\" type=\"Node\"]\nscript = ExtResource(\"1\")\n");
	REQUIRE(store.scan(after) == OK);
	REQUIRE(store.accept("delete_mid", Dictionary(), after, RAHTransactionStore::diff(before, after), Array(), transaction) == OK);
	RAHWriteToolsTestAccess::before(tools, after);
	Dictionary args;
	args["id"] = 1;
	const Dictionary failure = RAHWriteToolsTestAccess::revert(tools, args);
	const Dictionary details = failure["details"];
	CHECK(details["code"] == Variant("conflict"));
	const Array conflicts{ "res://entry.gd", "res://scripts/mid.gd" };
	CHECK(Array(details["files"]) == conflicts);
}

TEST_CASE("[RAH] Reverting a script rewrite protects missing dependencies of its saved version") {
	RAHRegistry registry;
	Workspace workspace;
	RAHWriteTools tools;
	RAHTransactionStore &store = RAHWriteToolsTestAccess::store(tools);
	REQUIRE(store.open(workspace.state()) == OK);
	Dictionary before, after, transaction;
	workspace.write("res://leaf.gd", "extends RefCounted\n");
	workspace.write("res://mid.gd", "extends 'leaf.gd'\n");
	workspace.write("res://child.gd", "extends 'mid.gd'\nvar optional = load('absent.tres')\n");
	REQUIRE(store.begin("rewrite", before) == OK);
	workspace.write("res://child.gd", "extends RefCounted\n");
	REQUIRE(store.scan(after) == OK);
	REQUIRE(store.accept("rewrite", Dictionary(), after, RAHTransactionStore::diff(before, after), Array(), transaction) == OK);
	before = after.duplicate();
	REQUIRE(DirAccess::remove_absolute("res://mid.gd") == OK);
	REQUIRE(DirAccess::remove_absolute("res://leaf.gd") == OK);
	REQUIRE(store.scan(after) == OK);
	REQUIRE(store.accept("delete", Dictionary(), after, RAHTransactionStore::diff(before, after), Array(), transaction) == OK);
	RAHWriteToolsTestAccess::before(tools, after);
	Dictionary args;
	args["id"] = 1;
	const Dictionary failure = RAHWriteToolsTestAccess::revert(tools, args);
	const Dictionary details = failure["details"];
	CHECK(details["code"] == Variant("conflict"));
	const Array expected{ "res://leaf.gd", "res://mid.gd" };
	CHECK(Array(details["files"]) == expected);
	CHECK(store.get_log().size() == 2);
}

TEST_CASE("[RAH] A deleted scene uses its saved relative dependencies during revert planning") {
	RAHRegistry registry;
	Workspace workspace;
	RAHWriteTools tools;
	RAHTransactionStore &store = RAHWriteToolsTestAccess::store(tools);
	REQUIRE(store.open(workspace.state()) == OK);
	REQUIRE(DirAccess::make_dir_absolute("res://parts") == OK);
	workspace.write("res://parts/main.tscn", "[gd_scene load_steps=2 format=3]\n\n"
			"[ext_resource type=\"Resource\" path=\"part.tres\" id=\"1\"]\n\n"
			"[node name=\"Main\" type=\"Node\"]\nmetadata/part = ExtResource(\"1\")\n");
	ResourceUID *uids = ResourceUID::get_singleton();
	const ResourceUID::ID id = uids->create_id();
	workspace.write("res://parts/part.tres", "[gd_resource type=\"Resource\" load_steps=2 format=3]\n\n"
			"[ext_resource type=\"Script\" uid=\"" + uids->id_to_text(id) + "\" path=\"../part.gd\" id=\"1\"]\n\n"
			"[resource]\nscript = ExtResource(\"1\")\n");
	workspace.write("res://part.gd", "extends Resource\n");
	workspace.write("res://part.tres", "[gd_resource type=\"Resource\" format=3]\n\n[resource]\n");
	Dictionary current;
	REQUIRE(store.detect_drift(current) == OK);
	REQUIRE(DirAccess::remove_absolute("res://parts/main.tscn") == OK);
	REQUIRE(store.detect_drift(current) == OK);
	bool survives = false;
	SUBCASE("Deleted intermediate with an unregistered UID") {
		REQUIRE(DirAccess::remove_absolute("res://parts/part.tres") == OK);
	}
	SUBCASE("Surviving intermediate with a stale UID") {
		survives = true;
	}
	REQUIRE(DirAccess::remove_absolute("res://part.gd") == OK);
	REQUIRE(DirAccess::remove_absolute("res://part.tres") == OK);
	REQUIRE(store.detect_drift(current) == OK);
	RAHWriteToolsTestAccess::before(tools, current);
	Dictionary args;
	args["id"] = 1;
	if (survives) {
		uids->add_id(id, "res://gone.gd");
	}
	const Dictionary failure = RAHWriteToolsTestAccess::revert(tools, args);
	if (survives) {
		uids->remove_id(id);
	}
	const Dictionary details = failure["details"];
	REQUIRE(details["code"] == Variant("conflict"));
	Array expected{ "res://part.gd" };
	if (!survives) {
		expected.push_back("res://parts/part.tres");
	}
	CHECK(Array(details["files"]) == expected);
	CHECK(store.get_log().size() == 2);
}

TEST_CASE("[RAH] Restore planning resolves saved UIDs without changing the live registry") {
	Workspace workspace;
	RAHTransactionStore store;
	REQUIRE(store.open(workspace.state()) == OK);
	ResourceUID *uids = ResourceUID::get_singleton();
	const ResourceUID::ID id = uids->create_id();
	const String uid = uids->id_to_text(id);
	workspace.write("res://base.gd", "extends RefCounted\n");
	workspace.write("res://base.gd.uid", uid + "\r\n");
	workspace.write("res://child.gd", "extends \"" + uid + "\"\n");
	workspace.write("res://optional.gd", "extends RefCounted\nvar item = load(\"" + uid + "\")\n");
	workspace.write("res://holder.tscn", "[gd_scene format=3]\n"
			"[ext_resource type=\"Script\" uid=\"" + uid + "\" path=\"res://old.gd\" id=\"1\"]\n");
	Dictionary versions;
	REQUIRE(store.scan(versions) == OK);
	Dictionary current;
	Array edges;
	HashMap<String, Variant> parsed;
	const Dictionary earlier;
	RAHTransactionStore::RestoreLookup lookup{ parsed, earlier };
	REQUIRE(store.collect_dependencies("res://child.gd", versions, edges, &current, &lookup) == OK);
	CHECK(edges == Array{ "res://base.gd" });
	edges.clear();
	REQUIRE(store.collect_dependencies("res://holder.tscn", versions, edges, &current, &lookup) == OK);
	CHECK(edges == Array{ "res://base.gd" });
	edges.clear();
	REQUIRE(store.collect_dependencies("res://optional.gd", versions, edges, &current, &lookup) == OK);
	CHECK(edges.is_empty());
	CHECK_FALSE(uids->has_id(id));

	versions["res://moved.gd"] = versions["res://base.gd"];
	versions["res://moved.gd.uid"] = versions["res://base.gd.uid"];
	RAHTransactionStore::RestoreLookup duplicate{ parsed, earlier };
	REQUIRE(store.collect_dependencies("res://child.gd", versions, edges, &current, &duplicate) == OK);
	CHECK(edges.is_empty());
	CHECK(parsed.size() == 2); // One shared sidecar and one UID-less scene.
	Dictionary previous;
	previous["res://base.gd.uid"] = versions["res://base.gd.uid"];
	workspace.write("res://base.gd.uid", "uid://b34567891\n");
	Dictionary replaced;
	REQUIRE(store.scan(replaced) == OK);
	versions["res://base.gd.uid"] = replaced["res://base.gd.uid"];
	RAHTransactionStore::RestoreLookup renamed{ parsed, previous };
	REQUIRE(store.collect_dependencies("res://child.gd", versions, edges, &current, &renamed) == OK);
	CHECK(edges == Array{ "res://moved.gd" });
	CHECK(renamed.required_earlier.is_empty());
	edges.clear();
	current["res://moved.gd"] = versions["res://moved.gd"];
	current["res://moved.gd.uid"] = versions["res://moved.gd.uid"];
	uids->add_id(id, "res://moved.gd");
	RAHTransactionStore::RestoreLookup moved{ parsed, earlier };
	CHECK(store.collect_dependencies("res://child.gd", versions, edges, &current, &moved) == OK);
	CHECK_FALSE(moved.indexed_uids);
	CHECK(edges == Array{ "res://moved.gd" });
	CHECK(uids->get_id_path(id) == "res://moved.gd");
	uids->remove_id(id);
}

TEST_CASE("[RAH] Restored scripts resolve named bases and traits from saved declarations") {
	Workspace workspace;
	RAHTransactionStore store;
	REQUIRE(store.open(workspace.state()) == OK);
	workspace.write("res://user.gd", "extends SavedBase.Inner\nuses SavedTrait\n# uses Decoy\n");
	workspace.write("res://base.gd", "class_name SavedBase extends Node\nclass Inner extends Node: pass\n");
	workspace.write("res://trait.gd", "trait_name SavedTrait\nextends Node\n");
	workspace.write("res://decoy.gd", "# class_name SavedBase\nconst LABEL = 'trait_name SavedTrait'\n");
	Dictionary versions;
	REQUIRE(store.scan(versions) == OK);
	Dictionary current;
	Dictionary earlier;
	String base = "res://base.gd";
	SUBCASE("Unambiguous declarations") {}
	SUBCASE("Copies outside the editor's script scan cannot claim a name") {
		versions["res://backup/.gdignore"] = versions[base];
		versions["res://demo/project.godot"] = versions[base];
		for (const String &copy : { "res://backup/old/base.gd", "res://demo/base.gd", "res://.archive/base.gd" }) {
			versions[copy] = versions[base];
			current[copy] = versions[base];
		}
	}
	SUBCASE("The replacement has a different global name") {
		earlier[base] = versions[base];
		versions[base] = versions["res://decoy.gd"];
	}
	SUBCASE("Two deleted declarations are ambiguous") {
		versions["res://other.gd"] = versions[base];
		base = String();
	}
	SUBCASE("A surviving declaration takes priority") {
		versions["res://other.gd"] = versions[base];
		current["res://other.gd"] = versions[base];
		base = "res://other.gd";
	}
	HashMap<String, Variant> parsed;
	RAHTransactionStore::RestoreLookup lookup{ parsed, earlier };
	Array edges;
	REQUIRE(store.collect_dependencies("res://user.gd", versions, edges, &current, &lookup) == OK);
	CHECK(lookup.indexed_names);
	CHECK_FALSE(lookup.indexed_uids);
	CHECK(lookup.required_earlier.has("res://base.gd") == !earlier.is_empty());
	CHECK(edges.has("res://trait.gd"));
	CHECK(edges.size() == (base.is_empty() ? 1 : 2));
	if (!base.is_empty()) {
		CHECK(edges.has(base));
	}
}

TEST_CASE("[RAH] Restore follows parsed script types without guessing from labels or bindings") {
	Workspace workspace;
	RAHTransactionStore store;
	REQUIRE(store.open(workspace.state()) == OK);
	const PackedStringArray required = { "KeyPart", "ValuePart", "ArgPart", "ResultPart", "CastPart", "TestPart", "SignalPart", "LoopPart", "LocalPart" };
	for (const String &name : required) {
		workspace.write("res://" + name + ".gd", "class_name " + name + " extends RefCounted\n");
	}
	for (const String &name : { "Decoy", "Inner", "Alias", "Slot", "Vector2", "Variant", "Bind" }) {
		workspace.write("res://" + name + ".gd", "class_name " + name + " extends RefCounted\n");
	}
	workspace.write("res://user.gd",
			"extends Node\nvar _rah_end: Vector2\nclass Slot: pass\nvar local_slot: Slot\n"
			"var table: Dictionary[KeyPart, ValuePart.Inner]\nsignal changed(value: SignalPart)\n"
			"func choose(arg: ArgPart) -> ResultPart:"
			"\n    const Alias = Node\n    var alias: Alias\n    var local: LocalPart\n"
			"    var data: Variant = {Decoy = 1}\n    var cast = arg as CastPart\n"
			"    for element: LoopPart in []: pass\n    if arg is not TestPart: return null\n"
			"    match data:"
			"\n        var Bind: print(Bind, Bind.run())\n    return null");
	Dictionary versions;
	REQUIRE(store.scan(versions) == OK);
	Dictionary current;
	Dictionary earlier;
	HashMap<String, Variant> parsed;
	RAHTransactionStore::RestoreLookup lookup{ parsed, earlier };
	Array edges;
	REQUIRE(store.collect_dependencies("res://user.gd", versions, edges, &current, &lookup) == OK);
	CHECK(edges.size() == required.size());
	for (const String &name : required) {
		CHECK(edges.has("res://" + name + ".gd"));
	}
}

TEST_CASE("[RAH] Restore follows constructor calls on named types without treating values as types") {
	Workspace workspace;
	RAHTransactionStore store;
	REQUIRE(store.open(workspace.state()) == OK);
	for (const String &name : { "Direct", "Outer", "Later", "OuterValue", "Decoy", "Alias", "Param", "Member", "Inner", "Local" }) {
		workspace.write("res://" + name + ".gd", "class_name " + name + " extends RefCounted\n");
	}
	workspace.write("res://size.gd", "extends RefCounted\nstruct_name Dimensions: var width: int\n");
	workspace.write("res://user.gd",
			"extends Node\nvar item = Direct.new().width()\nvar Member = Node\n"
			"var OuterValue = Node\nclass Box:"
			"\n    const Alias = Node\n    var value = Alias.new()\n"
			"    var other = OuterValue.new()\n"
			"func build(Param):"
			"\n    var Later = Later.new()\n    var Local = Node\n    Local.new()\n"
			"    Member.new()\n    Param.new()\n    Param.Inner.new()\n"
			"    Decoy[0].new()\n    Param.get_type().new()\n    var f = Param.new\n"
			"    return Outer.Inner.new(Dimensions.new(2))\n");
	Dictionary versions;
	REQUIRE(store.scan(versions) == OK);
	Dictionary current;
	Dictionary earlier;
	HashMap<String, Variant> parsed;
	RAHTransactionStore::RestoreLookup lookup{ parsed, earlier };
	Array edges;
	REQUIRE(store.collect_dependencies("res://user.gd", versions, edges, &current, &lookup) == OK);
	CHECK(edges.size() == 5);
	for (const String &name : { "Direct", "Outer", "Later", "OuterValue", "size" }) {
		CHECK(edges.has("res://" + name + ".gd"));
	}
}

TEST_CASE("[RAH] Restore follows static members through the first unshadowed name") {
	Workspace workspace;
	RAHTransactionStore store;
	REQUIRE(store.open(workspace.state()) == OK);
	for (const String &name : { "Factory", "Limits", "State", "Parts", "Callback", "Param", "Local", "Slot", "Inner", "Kind", "LIMIT" }) {
		workspace.write("res://" + name + ".gd", "class_name " + name + " extends RefCounted\n");
	}
	workspace.write("res://user.gd",
			"extends Node\nconst Slot = Node\nvar cb = Callback.new\n"
			"func build(Param):"
			"\n    var Local = Param\n    var value = Local.LIMIT + Param.LIMIT\n"
			"    Slot.create()\n    self.Inner.create()\n    Param[0].LIMIT\n"
			"    Parts.Inner.create()\n    return Factory.create(Limits.LIMIT, State.Kind.IDLE)\n");
	Dictionary versions;
	REQUIRE(store.scan(versions) == OK);
	Dictionary earlier;
	Dictionary current;
	const String limits = "res://Limits.gd";
	const String structs = "res://structs.gd";
	bool surviving_struct = false;
	SUBCASE("Static members resolve to class declarations") {}
	SUBCASE("Global structs cannot supply constants or constructor references") {
		workspace.write(structs, "extends RefCounted\nstruct_name Limits: var value: int\nstruct_name Callback: var id: int\n");
		REQUIRE(store.scan(versions) == OK);
	}
	SUBCASE("A static member and constructor must resolve to the same class") {
		earlier[limits] = versions[limits];
		workspace.write(limits, "extends RefCounted\n");
		workspace.write(structs, "extends RefCounted\nstruct_name Limits: var value: int\n");
		workspace.write("res://user.gd",
				"extends Node\nvar limit = Limits.new()\nvar cb = Callback.new\n"
				"var value = Factory.create(Limits.LIMIT, State.Kind.IDLE, Parts.Inner.new())\n");
		REQUIRE(store.scan(versions) == OK);
	}
	SUBCASE("A surviving struct keeps its name") {
		workspace.write(structs, "extends RefCounted\nstruct_name Limits: var value: int\n");
		REQUIRE(store.scan(versions) == OK);
		current[structs] = versions[structs];
		surviving_struct = true;
	}
	HashMap<String, Variant> parsed;
	RAHTransactionStore::RestoreLookup lookup{ parsed, earlier };
	Array edges;
	REQUIRE(store.collect_dependencies("res://user.gd", versions, edges, &current, &lookup) == OK);
	CHECK(lookup.required_earlier.has(limits) == !earlier.is_empty());
	CHECK(edges.has(limits) == !surviving_struct);
	CHECK(edges.size() == (surviving_struct ? 4 : 5));
	for (const String &name : { "Factory", "State", "Parts", "Callback" }) {
		CHECK(edges.has("res://" + name + ".gd"));
	}
}

TEST_CASE("[RAH] Restore follows bare class values and respects inherited members") {
	Workspace workspace;
	RAHTransactionStore store;
	REQUIRE(store.open(workspace.state()) == OK);
	const PackedStringArray required = { "Source", "Product", "Arg", "DefaultArg", "Assigned", "Element", "Key", "Value", "Choice", "Cast", "Compared", "Index", "InList", "Subject", "Pattern" };
	for (const String &name : required) {
		workspace.write("res://" + name + ".gd", "class_name " + name + " extends RefCounted\n");
	}
	for (const String &name : { "Member", "Param", "Local", "KeyLabel", "Flag", "Inherited", "ProcessMode", "position" }) {
		workspace.write("res://" + name + ".gd", "class_name " + name + " extends RefCounted\n");
	}
	workspace.write("res://base.gd", "class_name BasePart extends Node2D\nconst Inherited = {LIMIT = 1}\n");
	workspace.write("res://middle.gd", "extends BasePart\nvar Member: int\n");
	workspace.write("res://user.gd",
			"extends 'middle.gd'\nenum Flags { Flag = 1, Both = int(Flag) }\n"
			"var factory: Script = Source\nvar items = [Element, {Key: Value}, {KeyLabel = Inherited}]\n"
			"func build(Param = DefaultArg):"
			"\n    var Local = Param\n    Local = Assigned\n    print(Arg, Local, Param, position, Member)\n"
			"    print(Choice if Local == Compared else (Cast as Script), items[Index], InList in items)\n"
			"    match Subject:"
			"\n        Pattern: pass\n"
			"    print(Inherited.LIMIT, ProcessMode.PROCESS_MODE_ALWAYS)\n    return Product\n");
	Dictionary versions;
	REQUIRE(store.scan(versions) == OK);
	Dictionary earlier;
	Dictionary current;
	HashMap<String, Variant> parsed;
	RAHTransactionStore::RestoreLookup lookup{ parsed, earlier };
	Array edges;
	REQUIRE(store.collect_dependencies("res://user.gd", versions, edges, &current, &lookup) == OK);
	CHECK(edges.size() == required.size() + 2);
	CHECK(edges.has("res://middle.gd"));
	CHECK(edges.has("res://base.gd"));
	for (const String &name : required) {
		CHECK(edges.has("res://" + name + ".gd"));
	}
}

TEST_CASE("[RAH] Restore follows class operands in tests, guards and indexed access") {
	Workspace workspace;
	RAHTransactionStore store;
	REQUIRE(store.open(workspace.state()) == OK);
	const PackedStringArray required = { "Tested", "Indexed", "NamedKey", "Guard", "Conditional", "Checked", "Negated", "Looped", "Either", "Both", "Alternative", "Iteration", "Formatted", "Awaited" };
	for (const String &name : required) {
		workspace.write("res://" + name + ".gd", "class_name " + name + " extends RefCounted\nconst LIMIT := 3\n");
	}
	for (const String &name : { "Local", "Bound", "Sibling", "Numeric" }) {
		workspace.write("res://" + name + ".gd", "class_name " + name + " extends RefCounted\n");
	}
	workspace.write("res://user.gd",
			"extends Node\nenum Flags { Sibling = 1, Combined = int(Sibling) }\n"
			"func test(Local):"
			"\n    assert(Checked)\n    if Conditional: print(Indexed['LIMIT'], NamedKey[&'LIMIT'])\n"
			"    while Looped: break\n    for value in Iteration: print(value)\n"
			"    print(not Negated, Either or Both and Local, 1 if Alternative else 2)\n"
			"    print('%s' % Formatted, await Awaited, Numeric[0])\n"
			"    match Local:"
			"\n        var Bound when Bound: pass\n        _ when Guard: pass\n"
			"    return Tested is Script\n");
	Dictionary versions;
	REQUIRE(store.scan(versions) == OK);
	Dictionary current;
	Dictionary earlier;
	HashMap<String, Variant> parsed;
	RAHTransactionStore::RestoreLookup lookup{ parsed, earlier };
	Array edges;
	REQUIRE(store.collect_dependencies("res://user.gd", versions, edges, &current, &lookup) == OK);
	CHECK(edges.size() == required.size());
	for (const String &name : required) {
		CHECK(edges.has("res://" + name + ".gd"));
	}
}

TEST_CASE("[RAH] Restore separates nested base and trait members from global references") {
	Workspace workspace;
	RAHTransactionStore store;
	REQUIRE(store.open(workspace.state()) == OK);
	workspace.write("res://base.gd",
			"class_name SavedOuter extends Node\nenum Enclosing { LIMIT = 4 }\nvar Needed: int\n"
			"class Inner extends Node:"
			"\n    const Inherited = 1\nclass Other:"
			"\n    const Needed = 2\n");
	workspace.write("res://trait.gd", "trait_name SavedMixin\nextends Node\nconst Mixed = 3\nfunc mode(): return ProcessMode.PROCESS_MODE_ALWAYS\n");
	workspace.write("res://bridge.gd", "trait_name SavedBridge\nextends Node\nuses 'trait.gd'.SavedMixin\n");
	for (const String &name : { "Mixed", "Inherited", "Enclosing", "Needed", "ProcessMode" }) {
		workspace.write("res://" + name + ".gd", "class_name " + name + " extends RefCounted\n");
	}
	String base = "SavedOuter.Inner";
	SUBCASE("Named nested base") {}
	SUBCASE("Path to nested base") {
		base = "'base.gd'.Inner";
	}
	workspace.write("res://user.gd", "extends " + base + "\nuses SavedBridge\nenum { SavedOuter }\nfunc read(): return [Mixed, Inherited, Enclosing.LIMIT, Needed]\n");
	Dictionary versions;
	REQUIRE(store.scan(versions) == OK);
	Dictionary current;
	Dictionary earlier;
	HashMap<String, Variant> parsed;
	RAHTransactionStore::RestoreLookup lookup{ parsed, earlier };
	Array edges;
	REQUIRE(store.collect_dependencies("res://user.gd", versions, edges, &current, &lookup) == OK);
	CHECK(edges.size() == 4);
	for (const String &name : { "base", "trait", "bridge", "Needed" }) {
		CHECK(edges.has("res://" + name + ".gd"));
	}
}

TEST_CASE("[RAH] Restore checks inherited expressions separately for each declaring class") {
	Workspace workspace;
	RAHTransactionStore store;
	REQUIRE(store.open(workspace.state()) == OK);
	workspace.write("res://part.gd", "class_name Part extends RefCounted\nconst LIMIT = 2\n");
	workspace.write("res://base.gd", "class_name SavedBase extends RefCounted\nconst Part = {LIMIT = 3}\n");
	const String reader = "class Reader extends SavedBase:"
						  "\n    func read(): return Part.LIMIT\n";
	const String other = "class Other:"
						 "\n    func read(): return Part.LIMIT\n";
	String source = "extends Node\n";
	bool needs_part = false;
	int expected = 1;
	SUBCASE("Inner class inherits a constant") {
		source += reader;
	}
	SUBCASE("Sibling reads the global") {
		source += reader + other;
		needs_part = true;
	}
	SUBCASE("Earlier sibling reads the global") {
		source += other + reader;
		needs_part = true;
	}
	SUBCASE("Enclosing base supplies a constant") {
		source = "extends SavedBase\n" + other;
	}
	SUBCASE("Enclosing base cannot supply an instance variable") {
		workspace.write("res://base.gd", "class_name SavedBase extends RefCounted\nvar Part: int\n");
		source = "extends SavedBase\n" + other;
		needs_part = true;
	}
	SUBCASE("An external outer class may not have merged its traits") {
		workspace.write("res://base.gd", "class_name SavedBase extends RefCounted\nuses SavedMixin\nclass Inner: pass\n");
		workspace.write("res://trait.gd", "trait_name SavedMixin\nconst Part = {LIMIT = 3}\n");
		source = "extends SavedBase.Inner\nfunc read(): return Part.LIMIT\n";
		expected++;
		needs_part = true;
	}
	SUBCASE("Loading the inner class first can resolve its own expression to the global") {
		workspace.write("res://base.gd", "class_name SavedBase extends RefCounted\nuses SavedMixin\nclass Inner:"
										"\n    func read(): return Part.LIMIT\n");
		workspace.write("res://trait.gd", "trait_name SavedMixin\nconst Part = {LIMIT = 3}\n");
		source = "extends SavedBase.Inner\n";
		expected++;
		needs_part = true;
	}
	workspace.write("res://user.gd", source);
	Dictionary versions;
	REQUIRE(store.scan(versions) == OK);
	Dictionary current;
	Dictionary earlier;
	HashMap<String, Variant> parsed;
	RAHTransactionStore::RestoreLookup lookup{ parsed, earlier };
	Array edges;
	REQUIRE(store.collect_dependencies("res://user.gd", versions, edges, &current, &lookup) == OK);
	CHECK(edges.size() == expected + int(needs_part));
	CHECK(edges.has("res://base.gd"));
	CHECK(edges.has("res://part.gd") == needs_part);
}

TEST_CASE("[RAH] Restore uses a literal preload alias only without a global base") {
	Workspace workspace;
	RAHTransactionStore store;
	REQUIRE(store.open(workspace.state()) == OK);
	workspace.write("res://part.gd", "class_name Part extends RefCounted\nconst LIMIT = 2\n");
	workspace.write("res://base.gd", "extends RefCounted\nconst Part = {LIMIT = 3}\n");
	String source = "extends Alias\nconst Alias = preload('base.gd')\nfunc read(): return Part.LIMIT\n";
	bool global = false;
	SUBCASE("Base alias") {}
	SUBCASE("Nested base through an alias") {
		workspace.write("res://base.gd", "extends RefCounted\nclass Inner:"
										"\n    const Part = {LIMIT = 3}\n");
		source = "extends Node\nconst Alias := preload('base.gd')\nclass Reader extends Alias.Inner:"
				 "\n    func read(): return Part.LIMIT\n";
	}
	SUBCASE("Trait alias") {
		workspace.write("res://base.gd", "trait_name SavedMixin\nconst Part = {LIMIT = 3}\n");
		source = "extends Node\nuses Alias\nconst Alias = preload('base.gd')\nfunc read(): return Part.LIMIT\n";
	}
	SUBCASE("Registered class wins over the alias") {
		workspace.write("res://global.gd", "class_name Alias extends RefCounted\n");
		global = true;
	}
	workspace.write("res://user.gd", source);
	Dictionary versions;
	REQUIRE(store.scan(versions) == OK);
	Dictionary current;
	Dictionary earlier;
	HashMap<String, Variant> parsed;
	RAHTransactionStore::RestoreLookup lookup{ parsed, earlier };
	Array edges;
	REQUIRE(store.collect_dependencies("res://user.gd", versions, edges, &current, &lookup) == OK);
	CHECK(edges.size() == (global ? 3 : 1));
	CHECK(edges.has("res://base.gd"));
	CHECK(edges.has("res://global.gd") == global);
	CHECK(edges.has("res://part.gd") == global);
}

TEST_CASE("[RAH] Restore resolves global struct types from the proposed script versions") {
	Workspace workspace;
	RAHTransactionStore store;
	REQUIRE(store.open(workspace.state()) == OK);
	workspace.write("res://user.gd", "extends Node\nvar item: RestoreItem\n");
	workspace.write("res://parts.gd",
			"class_name RestoreParts extends RefCounted\nstruct_name RestoreKey: var id: int\n"
			"struct_name RestoreItem: var key: RestoreKey\n");
	workspace.write("res://other.gd",
			"extends RefCounted\nstruct RestoreItem: pass\n# struct_name RestoreItem: pass\n"
			"const LABEL = 'struct_name RestoreItem: pass'\n");
	Dictionary versions;
	REQUIRE(store.scan(versions) == OK);
	Dictionary current;
	Dictionary earlier;
	const String parts = "res://parts.gd";
	const String copy = "res://copy.gd";
	String expected = parts;
	SUBCASE("The second global struct has one owner") {}
	SUBCASE("The first struct is also indexed") {
		workspace.write("res://user.gd", "extends Node\nvar key: RestoreKey\n");
		REQUIRE(store.scan(versions) == OK);
	}
	SUBCASE("The script still supplies a named base") {
		workspace.write("res://user.gd", "extends RestoreParts\n");
		REQUIRE(store.scan(versions) == OK);
	}
	SUBCASE("A struct cannot supply a base or trait") {
		workspace.write("res://user.gd", "extends RestoreKey\nuses RestoreItem\n");
		REQUIRE(store.scan(versions) == OK);
		expected = String();
	}
	SUBCASE("Two missing declarations are ambiguous") {
		versions[copy] = versions[parts];
		expected = String();
	}
	SUBCASE("A surviving copy takes priority") {
		versions[copy] = versions[parts];
		current[copy] = versions[copy];
		expected = copy;
	}
	SUBCASE("A replacement only has a private struct") {
		earlier[parts] = versions[parts];
		versions[parts] = versions["res://other.gd"];
	}
	SUBCASE("A replacement struct cannot provide a nested type") {
		workspace.write("res://user.gd", "extends Node\nvar item: RestoreItem.Inner\n");
		workspace.write(parts, "class_name RestoreItem extends RefCounted\nclass Inner: pass\n");
		Dictionary original;
		REQUIRE(store.scan(original) == OK);
		versions["res://user.gd"] = original["res://user.gd"];
		earlier[parts] = original[parts];
	}
	SUBCASE("A replacement keeps the type name but changes its kind") {
		workspace.write(parts, "class_name RestoreItem extends RefCounted\n");
		Dictionary classes;
		REQUIRE(store.scan(classes) == OK);
		SUBCASE("Class replaced by a struct") {
			earlier[parts] = classes[parts];
		}
		SUBCASE("Struct replaced by a class") {
			earlier[parts] = versions[parts];
			versions[parts] = classes[parts];
		}
	}
	HashMap<String, Variant> parsed;
	RAHTransactionStore::RestoreLookup lookup{ parsed, earlier };
	Array edges;
	REQUIRE(store.collect_dependencies("res://user.gd", versions, edges, &current, &lookup) == OK);
	CHECK(lookup.indexed_names);
	CHECK(lookup.required_earlier.has(parts) == !earlier.is_empty());
	CHECK(edges.size() == (expected.is_empty() ? 0 : 1));
	if (!expected.is_empty()) {
		CHECK(edges.has(expected));
	}
}

TEST_CASE("[RAH] Restore resolves global struct replacements through the version of the referring script") {
	Workspace workspace;
	RAHTransactionStore store;
	REQUIRE(store.open(workspace.state()) == OK);
	const String part = "res://part.gd";
	const String middle = "res://middle.gd";
	const String user = "res://user.gd";
	const String as_class = "class_name SavedPart extends RefCounted\n";
	const String as_struct = "extends RefCounted\nstruct_name SavedPart: var amount: int\n";
	const String header = "class_name SavedMiddle extends RefCounted\n";
	const String typed = header + "var part: SavedPart\n";
	bool class_first = true;
	bool rewritten = false;
	bool before_deletion = false;
	SUBCASE("Original intermediate needs the class") {}
	SUBCASE("Original intermediate needs the struct") {
		class_first = false;
	}
	SUBCASE("Rewritten intermediate needs the struct") {
		rewritten = true;
	}
	SUBCASE("Rewritten intermediate needs the class") {
		class_first = false;
		rewritten = true;
	}
	SUBCASE("An intermediate edited before the deletion still needs the class") {
		before_deletion = true;
	}
	workspace.write(user, "extends Node\nvar middle: SavedMiddle\n");
	workspace.write(middle, rewritten || before_deletion ? header : typed);
	workspace.write(part, class_first ? as_class : as_struct);
	Dictionary current;
	REQUIRE(store.detect_drift(current) == OK);
	const Variant consumer = current[user];
	REQUIRE(DirAccess::remove_absolute(user) == OK);
	REQUIRE(store.detect_drift(current) == OK);
	if (before_deletion) {
		workspace.write(middle, typed);
		REQUIRE(store.detect_drift(current) == OK);
	}
	REQUIRE(DirAccess::remove_absolute(part) == OK);
	REQUIRE(store.detect_drift(current) == OK);
	workspace.write(part, class_first ? as_struct : as_class);
	REQUIRE(store.detect_drift(current) == OK);
	if (rewritten) {
		workspace.write(middle, typed);
		REQUIRE(store.detect_drift(current) == OK);
	}
	REQUIRE(DirAccess::remove_absolute(part) == OK);
	REQUIRE(store.detect_drift(current) == OK);
	Dictionary desired = current.duplicate();
	desired[user] = consumer;
	HashSet<int> selected;
	selected.insert(0);
	HashMap<String, int> removed;
	HashMap<String, Variant> parsed;
	REQUIRE(store.removed_dependencies(desired, current, selected, removed, parsed) == OK);
	REQUIRE(removed.has(part));
	CHECK(removed[part] == (rewritten ? 4 : (before_deletion ? 2 : 1)));
}

TEST_CASE("[RAH] Restoring an external deletion accounts for a separate UID sidecar") {
	Workspace workspace;
	RAHTransactionStore store;
	REQUIRE(store.open(workspace.state()) == OK);
	workspace.write("res://base.gd", "extends RefCounted\n");
	workspace.write("res://base.gd.uid", "uid://b12345678\n");
	workspace.write("res://child.gd", "extends \"uid://b12345678\"\n");
	Dictionary current;
	REQUIRE(store.detect_drift(current) == OK);
	const Variant child = current["res://child.gd"];
	REQUIRE(DirAccess::remove_absolute("res://child.gd") == OK);
	REQUIRE(store.detect_drift(current) == OK);
	REQUIRE(DirAccess::remove_absolute("res://base.gd") == OK);
	REQUIRE(store.detect_drift(current) == OK);
	bool separate = false;
	SUBCASE("The sidecar remains on disk") {}
	SUBCASE("The sidecar is deleted separately") {
		REQUIRE(DirAccess::remove_absolute("res://base.gd.uid") == OK);
		REQUIRE(store.detect_drift(current) == OK);
		separate = true;
	}
	Dictionary desired = current.duplicate();
	desired["res://child.gd"] = child;
	HashSet<int> selected;
	selected.insert(0);
	HashMap<String, int> removed;
	HashMap<String, Variant> parsed;
	REQUIRE(store.removed_dependencies(desired, current, selected, removed, parsed) == OK);
	REQUIRE(removed.has("res://base.gd"));
	CHECK(removed["res://base.gd"] == 1);
	CHECK(removed.has("res://base.gd.uid") == separate);
	if (separate) {
		CHECK(removed["res://base.gd.uid"] == 2);
	}
}

TEST_CASE("[RAH] Revert shares parsed UID bytes but resolves owners at each selected write") {
	Workspace workspace;
	RAHTransactionStore store;
	REQUIRE(store.open(workspace.state()) == OK);
	const String uid = "uid://b23456789\n";
	const String source = "extends \"uid://b23456789\"\n";
	workspace.write("res://early.gd", source);
	workspace.write("res://old.gd", "extends RefCounted\n");
	workspace.write("res://old.gd.uid", uid);
	Dictionary current;
	REQUIRE(store.detect_drift(current) == OK);
	const Variant consumer = current["res://early.gd"];
	REQUIRE(DirAccess::remove_absolute("res://early.gd") == OK);
	REQUIRE(store.detect_drift(current) == OK);
	REQUIRE(DirAccess::remove_absolute("res://old.gd") == OK);
	REQUIRE(DirAccess::remove_absolute("res://old.gd.uid") == OK);
	REQUIRE(store.detect_drift(current) == OK);
	workspace.write("res://late.gd", source);
	workspace.write("res://new.gd", "extends RefCounted\n");
	workspace.write("res://new.gd.uid", uid);
	REQUIRE(store.detect_drift(current) == OK);
	REQUIRE(DirAccess::remove_absolute("res://late.gd") == OK);
	REQUIRE(store.detect_drift(current) == OK);
	REQUIRE(DirAccess::remove_absolute("res://new.gd") == OK);
	REQUIRE(DirAccess::remove_absolute("res://new.gd.uid") == OK);
	REQUIRE(store.detect_drift(current) == OK);

	Dictionary desired = current.duplicate();
	desired["res://early.gd"] = consumer;
	desired["res://late.gd"] = consumer;
	HashSet<int> selected;
	selected.insert(0);
	selected.insert(3);
	HashMap<String, Variant> parsed;
	HashMap<String, int> removed;
	REQUIRE(store.removed_dependencies(desired, current, selected, removed, parsed) == OK);
	REQUIRE(removed.size() == 2);
	CHECK(removed.get("res://old.gd") == 1);
	CHECK(removed.get("res://new.gd") == 4);
	CHECK(parsed.size() == 1);
}

TEST_CASE("[RAH] A later UID edge supersedes a replacement reached by path") {
	Workspace workspace;
	RAHTransactionStore store;
	REQUIRE(store.open(workspace.state()) == OK);
	workspace.write("res://user.gd", "extends \"res://part.gd\"\nconst OTHER = preload(\"res://holder.gd\")\n");
	workspace.write("res://holder.gd", "extends \"uid://b23456789\"\n");
	workspace.write("res://part.gd", "extends \"res://needed.gd\"\n");
	workspace.write("res://part.gd.uid", "uid://b23456789\n");
	workspace.write("res://needed.gd", "extends RefCounted\n");
	workspace.write("res://unrelated.gd", "extends RefCounted\n");
	Dictionary current;
	REQUIRE(store.detect_drift(current) == OK);
	const Variant user = current["res://user.gd"];
	workspace.write("res://user.gd", "extends Node\n");
	REQUIRE(store.detect_drift(current) == OK);
	bool selected_deletion = false;
	bool sidecar_only = false;
	SUBCASE("Plain revert") {}
	SUBCASE("The cascade already selected the shared deletion") {
		selected_deletion = true;
	}
	SUBCASE("Only the sidecar had a separate earlier deletion") {
		selected_deletion = true;
		sidecar_only = true;
	}
	if (!sidecar_only) {
		REQUIRE(DirAccess::remove_absolute("res://part.gd") == OK);
	}
	REQUIRE(DirAccess::remove_absolute("res://part.gd.uid") == OK);
	REQUIRE(store.detect_drift(current) == OK);
	if (!sidecar_only) {
		workspace.write("res://part.gd", "extends \"res://unrelated.gd\"\n");
	}
	workspace.write("res://part.gd.uid", "uid://b34567891\n");
	REQUIRE(store.detect_drift(current) == OK);
	const Dictionary replacement = current.duplicate();
	REQUIRE(DirAccess::remove_absolute("res://part.gd") == OK);
	REQUIRE(DirAccess::remove_absolute("res://part.gd.uid") == OK);
	REQUIRE(DirAccess::remove_absolute("res://user.gd") == OK);
	REQUIRE(store.detect_drift(current) == OK);
	REQUIRE(DirAccess::remove_absolute("res://needed.gd") == OK);
	REQUIRE(store.detect_drift(current) == OK);
	REQUIRE(DirAccess::remove_absolute("res://unrelated.gd") == OK);
	REQUIRE(store.detect_drift(current) == OK);

	Dictionary desired = current.duplicate();
	desired["res://user.gd"] = user;
	HashSet<int> selected;
	selected.insert(0);
	if (selected_deletion) {
		selected.insert(3);
		desired["res://part.gd"] = replacement["res://part.gd"];
		desired["res://part.gd.uid"] = replacement["res://part.gd.uid"];
	}
	HashMap<String, Variant> parsed;
	HashMap<String, int> removed;
	REQUIRE(store.removed_dependencies(desired, current, selected, removed, parsed) == OK);
	const String correction = sidecar_only ? "res://part.gd.uid" : "res://part.gd";
	REQUIRE(removed.has(correction));
	CHECK(removed.get(correction) == 1);
	CHECK_FALSE(removed.has("res://unrelated.gd"));
	if (selected.has(3)) {
		CHECK(removed.size() == 1); // Replan with the original script first.
	} else {
		REQUIRE(removed.has("res://needed.gd"));
		CHECK(removed.get("res://needed.gd") == 4);
	}
}

TEST_CASE("[RAH] Changed dependencies are transitive bounded checks and revert conflicts") {
	RAHRegistry registry;
	Workspace workspace;
	const String leaf = "[gd_resource type=\"Resource\" format=3]\n\n[resource]\n";
	const String mid = "[gd_resource type=\"Resource\" load_steps=2 format=3]\n\n[ext_resource type=\"Resource\" path=\"res://leaf.tres\" id=\"1\"]\n\n[resource]\nmetadata/leaf = ExtResource(\"1\")\n";
	const String scene = "[gd_scene load_steps=2 format=3]\n\n[ext_resource type=\"Resource\" path=\"res://mid.tres\" id=\"1\"]\n\n[node name=\"Root\" type=\"Node\"]\nmetadata/mid = ExtResource(\"1\")\n";
	RAHWriteTools tools;
	RAHTransactionStore &store = RAHWriteToolsTestAccess::store(tools);
	REQUIRE(store.open(workspace.state()) == OK);
	Dictionary before, after, transaction;
	REQUIRE(store.begin("create_leaf", before) == OK);
	workspace.write("res://leaf.tres", leaf);
	REQUIRE(store.scan(after) == OK);
	REQUIRE(store.accept("create_leaf", Dictionary(), after, RAHTransactionStore::diff(before, after), Array(), transaction) == OK);
	before = after.duplicate();
	workspace.write("res://mid.tres", mid);
	workspace.write("res://main.tscn", scene);
	REQUIRE(store.scan(after) == OK);
	REQUIRE(store.accept("use_leaf", Dictionary(), after, RAHTransactionStore::diff(before, after), Array(), transaction) == OK);
	Dictionary change;
	change["path"] = "res://leaf.tres";
	bool capped;
	const Array dependents = RAHInvariantChecker::dependents(after, Array{ change }, capped);
	CHECK(dependents == Array{ "res://main.tscn", "res://mid.tres" });
	CHECK_FALSE(capped);
	CHECK(RAHInvariantChecker::dependents(after, Array{ change }, capped, 1).size() == 1);
	CHECK(capped);
	CHECK(RAHWriteToolsTestAccess::affected("res://main.tscn", Array{ change }));
	Dictionary sidecar = change.duplicate();
	sidecar["path"] = String(change["path"]) + ".import";
	CHECK(RAHWriteToolsTestAccess::affected("res://main.tscn", Array{ sidecar }));
	CHECK(RAHInvariantChecker::dependents(after, Array{ sidecar }, capped) == dependents);
	RAHWriteToolsTestAccess::before(tools, after);
	Dictionary args;
	args["id"] = 1;
	args["to"] = -1;
	const Dictionary failure = RAHWriteToolsTestAccess::revert(tools, args);
	CHECK(Dictionary(failure["details"])["code"] == Variant("conflict"));
	Array stale;
	using Tab = RAHWriteToolsTestAccess;
	const Vector<RAHWriteTools::SceneTab> open = { Tab::tab(1, "res://main.tscn", true), Tab::tab(2, "res://mid.tres") };
	const Array targets = RAHWriteToolsTestAccess::reload(open, Array{ change }, Vector<RAHWriteTools::SceneTab>{ Tab::tab(1, "res://main.tscn", true) }, stale);
	CHECK(stale == Array{ "res://main.tscn" });
	CHECK(targets == Array{ "res://mid.tres" });
	REQUIRE(DirAccess::remove_absolute("res://leaf.tres") == OK);
	CHECK_FALSE(bool(RAHInvariantChecker::check(dependents)["valid"]));
	REQUIRE(DirAccess::remove_absolute("res://mid.tres") == OK);
	REQUIRE(DirAccess::remove_absolute("res://main.tscn") == OK);
	const Dictionary historical_conflict = RAHWriteToolsTestAccess::revert(tools, args);
	CHECK(Dictionary(historical_conflict["details"])["code"] == Variant("conflict"));
}

TEST_CASE("[RAH] Forgetting a folder drops the stamps under it and nothing else") {
	Workspace workspace;
	RAHTransactionStore store;
	REQUIRE(store.open(workspace.state()) == OK);
	for (const String &path : { String("res://moved/a.txt"), String("res://moved/deep/b.txt"), String("res://moved_not/c.txt"), String("res://other.txt") }) {
		RAHTransactionStoreTestAccess::poison_stamp(store, path);
	}
	store.forget_under("res://moved/");
	CHECK_FALSE(RAHTransactionStoreTestAccess::has_stamp(store, "res://moved/a.txt"));
	CHECK_FALSE(RAHTransactionStoreTestAccess::has_stamp(store, "res://moved/deep/b.txt"));
	CHECK(RAHTransactionStoreTestAccess::has_stamp(store, "res://moved_not/c.txt"));
	CHECK(RAHTransactionStoreTestAccess::has_stamp(store, "res://other.txt"));
	store.forget("res://other.txt");
	CHECK_FALSE(RAHTransactionStoreTestAccess::has_stamp(store, "res://other.txt"));
}

TEST_CASE("[RAH] Reload keeps a scene that had unsaved edits by identity, wherever its path went") {
	// A file operation moved the dirty tab (history 7) from a.tscn to b.tscn and then failed: its path is not the
	// one it was recorded under, so a match by path would reload or close it.
	using Tab = RAHWriteToolsTestAccess;
	Dictionary gone, created;
	gone["path"] = "res://a.tscn";
	gone["before"] = "hash";
	gone["after"] = Variant();
	created["path"] = "res://b.tscn";
	created["before"] = Variant();
	created["after"] = "hash";
	const Array changes = { gone, created };
	Array stale;
	Array reload = Tab::reload(Vector<RAHWriteTools::SceneTab>{ Tab::tab(7, "res://b.tscn", true), Tab::tab(8, "res://c.tscn") }, changes,
			Vector<RAHWriteTools::SceneTab>{ Tab::tab(7, "res://a.tscn", true) }, stale);
	CHECK(stale == Array{ "res://b.tscn" });
	CHECK(reload.is_empty());
	// The same tab back at its original path is still kept.
	stale.clear();
	reload = Tab::reload(Vector<RAHWriteTools::SceneTab>{ Tab::tab(7, "res://a.tscn", true) }, changes, Vector<RAHWriteTools::SceneTab>{ Tab::tab(7, "res://a.tscn", true) }, stale);
	CHECK(stale == Array{ "res://a.tscn" });
	CHECK(reload.is_empty());
	// A clean tab that was moved is reloaded, from the path it is given back.
	stale.clear();
	reload = Tab::reload(Vector<RAHWriteTools::SceneTab>{ Tab::tab(9, "res://a.tscn") }, changes, Vector<RAHWriteTools::SceneTab>(), stale);
	CHECK(stale.is_empty());
	CHECK(reload == Array{ "res://a.tscn" });
	// The editor saves and reloads an open scene that depends on a moved file: the reloaded tab has a new
	// history id, and is still the scene that had the unsaved edits (found by its path, or the path it was moved to).
	stale.clear();
	reload = Tab::reload(Vector<RAHWriteTools::SceneTab>{ Tab::tab(12, "res://a.tscn") }, changes, Vector<RAHWriteTools::SceneTab>{ Tab::tab(7, "res://a.tscn", true) }, stale);
	CHECK(stale == Array{ "res://a.tscn" });
	CHECK(reload.is_empty());
	stale.clear();
	Dictionary moves;
	moves["res://a.tscn"] = "res://b.tscn";
	reload = Tab::reload(Vector<RAHWriteTools::SceneTab>{ Tab::tab(12, "res://b.tscn") }, changes, Vector<RAHWriteTools::SceneTab>{ Tab::tab(7, "res://a.tscn", true) }, stale, moves);
	CHECK(stale == Array{ "res://b.tscn" });
	CHECK(reload.is_empty());
	// A path match never takes over a tab that is itself one of the recorded ones.
	stale.clear();
	reload = Tab::reload(Vector<RAHWriteTools::SceneTab>{ Tab::tab(8, "res://a.tscn") }, changes,
			Vector<RAHWriteTools::SceneTab>{ Tab::tab(7, "res://a.tscn", true), Tab::tab(8, "res://x.tscn") }, stale);
	CHECK(stale.is_empty());
	CHECK(reload == Array{ "res://a.tscn" });
	// Another tab's identity does not keep it.
	stale.clear();
	reload = Tab::reload(Vector<RAHWriteTools::SceneTab>{ Tab::tab(9, "res://a.tscn") }, changes, Vector<RAHWriteTools::SceneTab>{ Tab::tab(7, "res://x.tscn", true) }, stale);
	CHECK(stale.is_empty());
	CHECK(reload == Array{ "res://a.tscn" });
}

TEST_CASE("[RAH] Rollback restores from a full scan, not from the caller's list, and repeats a failed check once") {
	RAHRegistry registry;
	Workspace workspace;
	workspace.write("res://a.txt", "AAAA");
	workspace.write("res://b.txt", "BBBB");
	RAHWriteTools tools;
	RAHTransactionStore &store = RAHWriteToolsTestAccess::store(tools);
	REQUIRE(store.open(workspace.state()) == OK);
	Dictionary before;
	REQUIRE(store.begin("file_move", before) == OK);
	RAHWriteToolsTestAccess::before(tools, before);
	// The call replaced the bytes of both files with others of the same length; the diff handed over names none
	// of them (a cached stamp can make a scan see no change).
	workspace.write("res://a.txt", "CCCC");
	workspace.write("res://b.txt", "DDDD");
	const Dictionary failure = RAHReadSupport::error("file_operation_failed", "injected");
	Dictionary result = RAHWriteToolsTestAccess::rollback(tools, Array(), failure);
	REQUIRE(RAHRegistry::is_error(result));
	CHECK(Dictionary(result["details"])["code"] == Variant("file_operation_failed"));
	CHECK_FALSE(Dictionary(result["details"]).has("restore_passes"));
	CHECK(FileAccess::get_file_as_string("res://a.txt") == "AAAA");
	CHECK(FileAccess::get_file_as_string("res://b.txt") == "BBBB");

	// A restore that does not hold (the file is disturbed after the first pass) gets one more pass.
	Dictionary again;
	REQUIRE(store.begin("file_move", again) == OK);
	RAHWriteToolsTestAccess::before(tools, again);
	workspace.write("res://a.txt", "EEEE");
	RAHWriteToolsTestAccess::inject(tools, "disturb_restore");
	result = RAHWriteToolsTestAccess::rollback(tools, Array(), failure);
	REQUIRE(RAHRegistry::is_error(result));
	CHECK(Dictionary(result["details"])["code"] == Variant("file_operation_failed"));
	CHECK(int(Dictionary(result["details"])["restore_passes"]) == 2);
	CHECK(FileAccess::get_file_as_string("res://a.txt") == "AAAA");
	CHECK(FileAccess::get_file_as_string("res://b.txt") == "BBBB");
}

TEST_CASE("[RAH] Resource values reject malformed constructors and preserve scalar conversion rules") {
	PropertyInfo info(Variant::STRING, "name");
	Variant name = "resource export";
	CHECK(RAHWriteToolsTestAccess::decode(info, name).is_empty());
	info = PropertyInfo(Variant::OBJECT, "data", PROPERTY_HINT_RESOURCE_TYPE, "Resource");
	Variant value;
	CHECK(RAHWriteToolsTestAccess::decode(info, value).is_empty());
	for (const Variant &invalid : { Variant(1), Variant("res://data.tres"), Variant(Dictionary()),
			Variant(Dictionary{ { "resource", 12 } }), Variant(Dictionary{ { "new", "Resource" }, { "extra", true } }),
			Variant(Dictionary{ { "new", "Resource" }, { "properties", Array() } }) }) {
		value = invalid;
		CHECK(RAHRegistry::is_error(RAHWriteToolsTestAccess::decode(info, value)));
	}
	Ref<Resource> resource;
	for (const String &type : { "Node", "Object", "Shape2D", "MissingResourceClass" }) {
		CHECK(RAHRegistry::is_error(RAHWriteToolsTestAccess::construct(type, resource)));
	}
	CHECK(RAHRegistry::is_error(RAHWriteToolsTestAccess::construct("Resource", resource, 17)));
	info = PropertyInfo(Variant::INT, "count");
	value = 1.5;
	CHECK(RAHRegistry::is_error(RAHWriteToolsTestAccess::decode(info, value)));
	value = 2.0;
	CHECK(RAHWriteToolsTestAccess::decode(info, value).is_empty());
	CHECK(value.get_type() == Variant::INT);
	info = PropertyInfo(Variant::NODE_PATH, "target", PROPERTY_HINT_NODE_TYPE, "Node");
	value = "Child";
	CHECK(RAHWriteToolsTestAccess::decode(info, value).is_empty());
	CHECK(value.get_type() == Variant::NODE_PATH);
}

TEST_CASE("[RAH] Property writes refuse structural mutations and lossy conversions") {
	RAHRegistry registry;
	for (const String &property : { String("name"), String("script"), String("owner") }) {
		Variant value;
		const Dictionary failure = RAHWriteToolsTestAccess::convert(property, Variant::NIL, value);
		CHECK(Dictionary(failure["details"])["code"] == Variant("bad_argument"));
		CHECK(String(failure["message"]).contains("use node_"));
		if (property == "script") {
			CHECK(String(failure["message"]).contains("node_attach_script"));
			CHECK(String(failure["message"]).contains("node_detach_script"));
		}
	}
	Variant value = 1.5;
	CHECK(RAHRegistry::is_error(RAHWriteToolsTestAccess::convert("count", Variant::INT, value)));
	value = 2.0;
	CHECK(RAHWriteToolsTestAccess::convert("count", Variant::INT, value).is_empty());
	CHECK(value == Variant(2));
	for (const Variant &number : { Variant(1), Variant(1.0) }) {
		value = number;
		CHECK(RAHRegistry::is_error(RAHWriteToolsTestAccess::convert("enabled", Variant::BOOL, value)));
	}
	Node *root = memnew(Node);
	Node *instance = memnew(Node);
	Node *child = memnew(Node);
	root->add_child(instance);
	instance->set_owner(root);
	instance->add_child(child);
	child->set_owner(instance);
	CHECK_FALSE(RAHWriteToolsTestAccess::editable(root, child));
	root->set_editable_instance(instance, true);
	CHECK(RAHWriteToolsTestAccess::editable(root, child));
	Node *internal = memnew(Node);
	root->add_child(internal, false, Node::INTERNAL_MODE_BACK);
	internal->set_owner(root);
	CHECK_FALSE(RAHWriteToolsTestAccess::editable(root, internal));
	memdelete(root);
}
} // namespace TestRAHTransactions
