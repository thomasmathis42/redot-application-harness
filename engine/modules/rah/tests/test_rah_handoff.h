/**************************************************************************/
/*  Redot Application Harness (RAH). MIT License. See LICENSE.            */
/**************************************************************************/
#pragma once
#include "tests/test_macros.h"
#include "../rah_handoff_tools.h"
#include "../rah_atomic_file.h"
#include "../rah_project_id.h"
#include "test_rah_mcp_server.h"
#include "core/variant/variant_utility.h"
#include "core/crypto/crypto_core.h"
#include "core/io/dir_access.h"
#include "core/io/file_access.h"
#include "core/io/json.h"
#include "core/input/input_event.h"
#include "core/os/os.h"

struct RAHHandoffToolsTestAccess {
	static bool compatible(const Dictionary &p_local, const Dictionary &p_remote, Array &r_warnings) { return RAHHandoffTools::_compatible(p_local, p_remote, r_warnings); }
	static Array diff(const Dictionary &p_before, const Dictionary &p_after) { return RAHHandoffTools::_diff(p_before, p_after); }
	static Array settings(const String &p_before, const String &p_after) { return RAHHandoffTools::_settings_diff(p_before, p_after); }
	static Array select(const Array &p_changes, const Dictionary &p_keys, Array &r_skipped) { return RAHHandoffTools::_select_settings(p_changes, p_keys, r_skipped); }
	static bool proof(const String &p_token, const String &p_nonce, const Variant &p_proof) { return RAHHandoffTools::_proof(p_token, p_nonce, p_proof); }
	static Dictionary chunk(const Dictionary &p_change, int64_t p_size, int64_t p_offset, const Vector<uint8_t> &p_bytes) { return RAHHandoffTools::_stage_chunk("handoff-test", p_change, p_size, p_offset, p_bytes); }
	static Dictionary reconcile(const Dictionary &p_list, bool p_idle = false, bool p_expired = true) { return RAHHandoffTools::_reconcile("handoff-test", p_list, p_idle, p_expired); }
	static Dictionary pending(const Dictionary &p_entry, const Dictionary &p_list, const Dictionary &p_hello, double p_now = 1000.0) { return RAHHandoffTools::_reconcile_pending(p_entry, p_list, p_hello, p_now); }
	static bool revert_origin(const Dictionary &p_entry, Dictionary &r_origin) { return RAHHandoffTools::_revert_origin(p_entry, r_origin); }
	static Dictionary read_json(const String &p_path) { return RAHHandoffTools::_read_json(p_path); }
	static Error write_json(const String &p_path, const Dictionary &p_value) { return RAHHandoffTools::_write_json(p_path, p_value); }
	static bool record(Dictionary &r_result, const Dictionary &p_entry) { return RAHHandoffTools::_record_result(r_result, p_entry); }
	static Array cases(const Dictionary &p_before, const Dictionary &p_after) { return RAHHandoffTools::_case_refusals(p_before, p_after, RAHHandoffTools::_diff(p_before, p_after)); }
	static bool excluded(const String &p_path) { return RAHHandoffTools::_excluded(p_path); }
	static String text(const String &p_before, const String &p_after, int &r_budget, bool &r_truncated) { return RAHHandoffTools::_text_diff("res://example.txt", p_before, p_after, r_budget, r_truncated); }

};
struct RAHProjectIdTestAccess {
	static String project(const String &p_path, bool p_windows) {
		const std::string path = p_path.utf8().get_data();
		const auto lower = [](const std::string &p_text) { return std::string(String::utf8(p_text.c_str()).to_lower().utf8().get_data()); };
		const auto hash = [](const std::string &p_text) { return std::string(String::utf8(p_text.c_str()).sha256_text().utf8().get_data()); };
		return String::utf8(RAHProjectId::compute(path, p_windows, lower, hash).c_str());
	}
};
namespace TestRAHHandoff {
struct HandoffState {
	String previous = OS::get_singleton()->get_environment("RAH_STATE_DIR");
	String root = OS::get_singleton()->get_temp_path().path_join("rah-handoff-test-" + itos(OS::get_singleton()->get_ticks_usec()));
	String state = root.path_join("state");
	HandoffState() {
		DirAccess::make_dir_recursive_absolute(state);
		OS::get_singleton()->set_environment("RAH_STATE_DIR", state);
	}
	~HandoffState() {
		if (previous.is_empty()) { OS::get_singleton()->unset_environment("RAH_STATE_DIR"); } else { OS::get_singleton()->set_environment("RAH_STATE_DIR", previous); }
		for (const String &folder : Array{ state, root }) {
			Ref<DirAccess> dir = DirAccess::open(folder);
			for (const String &name : dir->get_files()) { DirAccess::remove_absolute(folder.path_join(name)); }
			DirAccess::remove_absolute(folder);
		}
	}
};

TEST_CASE("[RAH] Aside replacement preserves original bytes at every failed write step") {
	using namespace RAHAtomicFile;
	// These callbacks exercise the exact algorithm used by both production writers.
	for (const String &failure : Array{ "temp", "flush", "aside", "place", "" }) {
		Dictionary files;
		files[TARGET] = "original";
		int waited = 0;
		int attempts = 0;
		const bool saved = replace([&]() {
			files[TEMPORARY] = failure == "temp" ? "partial" : "replacement";
			return failure != "temp" && failure != "flush";
		}, [&](Slot p_slot) { return files.get(p_slot, "") == Variant("replacement"); }, [&](Slot p_slot) { return files.has(p_slot); }, [&](Slot p_from, Slot p_to) {
			attempts++;
			CHECK_FALSE(files.has(p_to));
			if ((failure == "aside" && p_to == ASIDE) || (failure == "place" && p_from == TEMPORARY)) { return false; }
			files[p_to] = files[p_from]; files.erase(p_from);
			return true;
		}, [&](Slot p_slot) { files.erase(p_slot); return true; }, [&](int p_msec) { waited += p_msec; });
		CHECK(saved == failure.is_empty());
		REQUIRE(files.has(TARGET));
		CHECK(files[TARGET] == Variant(saved ? "replacement" : "original"));
		CHECK_FALSE(files.has(TEMPORARY)); CHECK_FALSE(files.has(ASIDE));
		CHECK(waited <= 2000);
		if (failure == "aside" || failure == "place") { CHECK(waited == 2000); CHECK(attempts > 1); }
	}
}

TEST_CASE("[RAH] Aside replacement retries transient locks and retains blocked recovery copies") {
	using namespace RAHAtomicFile;
	for (bool blocked_restore : { false, true }) {
		Dictionary files;
		files[TARGET] = "original";
		int attempts[3] = {};
		int waited = 0;
		const bool saved = replace([&]() { files[TEMPORARY] = "new"; return true; },
				[&](Slot p_slot) { return files.get(p_slot, "") == Variant("new"); },
				[&](Slot p_slot) { return files.has(p_slot); }, [&](Slot p_from, Slot p_to) {
			CHECK_FALSE(files.has(p_to));
			if (blocked_restore && p_to == TARGET) { return false; }
			if (++attempts[p_from] < 3) { return false; }
			files[p_to] = files[p_from]; files.erase(p_from); return true;
		}, [&](Slot p_slot) { files.erase(p_slot); return true; }, [&](int p_msec) { waited += p_msec; });
		CHECK(saved == !blocked_restore);
		if (blocked_restore) {
			CHECK(files[ASIDE] == Variant("original")); CHECK(files[TEMPORARY] == Variant("new"));
			CHECK(waited >= 4000);
		} else { CHECK(files[TARGET] == Variant("new")); CHECK(waited == 60); }
	}
}

TEST_CASE("[RAH] JSON recovery reads temporary then aside copies and clears pending copies") {
	HandoffState state;
	const String path = state.state.path_join("pending-handoff.json");
	Dictionary entry;
	entry["handoff_id"] = "handoff-test";
	CHECK(RAHHandoffToolsTestAccess::write_json(path, entry) == OK);
	CHECK(DirAccess::rename_absolute(path, path + ".rah-old-test") == OK);
	CHECK(RAHHandoffToolsTestAccess::read_json(path)["handoff_id"] == Variant("handoff-test"));
	Dictionary newer = entry.duplicate(); newer["time"] = "newer";
	CHECK(RAHHandoffToolsTestAccess::write_json(path + ".tmp", newer) == OK);
	CHECK(RAHHandoffToolsTestAccess::read_json(path)["time"] == Variant("newer"));
	CHECK(RAHHandoffToolsTestAccess::write_json(path, entry) == OK);
	CHECK(FileAccess::exists(path));
	Dictionary result; result["status"] = "not_applied";
	CHECK(RAHHandoffToolsTestAccess::record(result, entry));
	CHECK(RAHHandoffToolsTestAccess::read_json(path).is_empty());
	CHECK_FALSE(FileAccess::exists(path + ".rah-old-test"));
}

TEST_CASE("[RAH] Reopened hashes reject silent close failure and corrupt installation") {
	using namespace RAHAtomicFile;
	for (const String &failure : Array{ "close", "install" }) {
		Dictionary files;
		files[TARGET] = "original";
		int renames = 0;
		const bool saved = replace([&]() {
			// Simulates safe-save close silently leaving an older temporary target.
			files[TEMPORARY] = failure == "close" ? "stale" : "new";
			return true;
		}, [&](Slot p_slot) { return files.get(p_slot, "") == Variant("new"); },
				[&](Slot p_slot) { return files.has(p_slot); }, [&](Slot p_from, Slot p_to) {
			renames++;
			CHECK_FALSE(files.has(p_to));
			files[p_to] = failure == "install" && p_from == TEMPORARY ? Variant("partial") : files[p_from];
			files.erase(p_from);
			return true;
		}, [&](Slot p_slot) { files.erase(p_slot); return true; }, [](int) {});
		CHECK_FALSE(saved);
		CHECK(files[TARGET] == Variant("original"));
		CHECK_FALSE(files.has(TEMPORARY));
		CHECK_FALSE(files.has(ASIDE));
		if (failure == "close") { CHECK(renames == 0); }
	}
}

TEST_CASE("[RAH] Missing apply requires ready not busy and strictly expired deadline plus grace") {
	Dictionary entry, hello, list;
	entry["handoff_id"] = "handoff-test";
	entry["request_deadline"] = 970.0;
	hello["ready"] = true;
	hello["busy"] = false;
	list["restore_points"] = Array();
	CHECK(RAHHandoffToolsTestAccess::pending(entry, list, hello)["status"] == Variant("unknown_outcome"));
	entry["request_deadline"] = 971.0;
	CHECK(RAHHandoffToolsTestAccess::pending(entry, list, hello)["status"] == Variant("unknown_outcome"));
	entry["request_deadline"] = 969.0;
	CHECK(RAHHandoffToolsTestAccess::pending(entry, list, hello)["status"] == Variant("not_applied"));
	hello["busy"] = true;
	CHECK(RAHHandoffToolsTestAccess::pending(entry, list, hello)["status"] == Variant("unknown_outcome"));
	hello["busy"] = false; hello["ready"] = false;
	CHECK(RAHHandoffToolsTestAccess::pending(entry, list, hello)["status"] == Variant("unknown_outcome"));
	hello["ready"] = true; list["busy"] = true;
	CHECK(RAHHandoffToolsTestAccess::pending(entry, list, hello)["status"] == Variant("unknown_outcome"));
	list.erase("busy"); entry.erase("request_deadline");
	CHECK(RAHHandoffToolsTestAccess::pending(entry, list, hello)["status"] == Variant("unknown_outcome"));
}

TEST_CASE("[RAH] Revert list recovery is idempotent across partial state and bookkeeping failure") {
	HandoffState state;
	Dictionary before, after, entry, origin, list, point;
	before["file"] = "before"; after["file"] = "after";
	entry["handoff_id"] = "handoff-test"; entry["restore_id"] = "restore-test";
	entry["operation"] = "revert"; entry["before"] = before; entry["after"] = after;
	entry["revert_origin"] = before;
	point["restore_id"] = "restore-test"; point["handoff_id"] = "handoff-test";
	origin["format"] = 1; origin["files"] = after;
	const String pending = state.state.path_join("pending-handoff.json");
	const String history = state.state.path_join("handoffs.json");
	REQUIRE(RAHHandoffToolsTestAccess::write_json(state.state.path_join("origin.json"), origin) == OK);
	for (const String &phase : Array{ "finishing", "partially_reverted", "reverted" }) {
		REQUIRE(RAHHandoffToolsTestAccess::write_json(pending, entry) == OK);
		point["state"] = phase; list["restore_points"] = Array{ point };
		Dictionary result = RAHHandoffToolsTestAccess::pending(entry, list, Dictionary());
		CHECK(result["status"] == Variant(phase));
		if (phase == "finishing") {
			CHECK_FALSE(RAHHandoffToolsTestAccess::record(result, entry));
			CHECK(FileAccess::exists(pending));
			continue;
		}
		if (phase == "reverted") {
			// Fail the second local write after origin has already been restored.
			REQUIRE(DirAccess::remove_absolute(history) == OK);
			REQUIRE(DirAccess::make_dir_absolute(history) == OK);
			CHECK_FALSE(RAHHandoffToolsTestAccess::record(result, entry));
			CHECK(FileAccess::exists(pending));
			REQUIRE(DirAccess::remove_absolute(history) == OK);
		}
		CHECK(RAHHandoffToolsTestAccess::record(result, entry));
		CHECK_FALSE(FileAccess::exists(pending));
		CHECK(RAHHandoffToolsTestAccess::read_json(state.state.path_join("origin.json"))["files"] == Variant(phase == "reverted" ? before : after));
		CHECK(Dictionary(RAHHandoffToolsTestAccess::read_json(history)["restore-test"])["state"] == Variant(phase));
		CHECK(RAHHandoffToolsTestAccess::record(result, entry));
	}
	Dictionary result; result["status"] = "already_reverted";
	CHECK(RAHHandoffToolsTestAccess::record(result, entry));
	CHECK(RAHHandoffToolsTestAccess::read_json(state.state.path_join("origin.json"))["files"] == Variant(before));
}

TEST_CASE("[RAH] Revert origin restores moves additions deletions and preserves unrelated handoffs") {
	Dictionary before, after, origin, entry;
	before["old.txt"] = "move"; before["deleted.txt"] = "deleted"; before["changed.txt"] = "old";
	after["new.txt"] = "move"; after["added.txt"] = "add"; after["changed.txt"] = "new";
	origin = after.duplicate(); origin["unrelated.txt"] = "later";
	entry["before"] = before; entry["after"] = after;
	entry["changes"] = RAHHandoffToolsTestAccess::diff(before, after);
	CHECK(RAHHandoffToolsTestAccess::revert_origin(entry, origin));
	before["unrelated.txt"] = "later";
	CHECK(origin == before);
	CHECK(RAHHandoffToolsTestAccess::revert_origin(entry, origin));
	CHECK(origin == before);
}

TEST_CASE("[RAH] Pending finishing retains baseline until final warnings are recorded") {
	HandoffState state;
	Dictionary before, after, entry, origin;
	before["file"] = "before"; after["file"] = "after";
	entry["handoff_id"] = "handoff-test"; entry["before"] = before; entry["after"] = after;
	origin["format"] = 1; origin["files"] = before;
	const String pending = state.state.path_join("pending-handoff.json");
	REQUIRE(RAHHandoffToolsTestAccess::write_json(pending, entry) == OK);
	REQUIRE(RAHHandoffToolsTestAccess::write_json(state.state.path_join("origin.json"), origin) == OK);
	Dictionary point, list;
	point["handoff_id"] = "handoff-test"; point["restore_id"] = "restore-test"; point["state"] = "finishing";
	list["restore_points"] = Array{ point };
	Dictionary result = RAHHandoffToolsTestAccess::reconcile(list, true);
	CHECK(result["status"] == Variant("finishing"));
	CHECK_FALSE(RAHHandoffToolsTestAccess::record(result, entry));
	CHECK(FileAccess::exists(pending));
	CHECK(RAHHandoffToolsTestAccess::read_json(state.state.path_join("origin.json"))["files"] == Variant(before));
	point["state"] = "complete"; point["status"] = "applied_with_warnings";
	Dictionary warning; warning["code"] = "stale_tab"; warning["path"] = "res://file"; warning["detail"] = "changed during scan";
	point["warnings"] = Array{ warning }; list["restore_points"] = Array{ point };
	result = RAHHandoffToolsTestAccess::reconcile(list, true);
	CHECK(RAHHandoffToolsTestAccess::record(result, entry));
	CHECK_FALSE(FileAccess::exists(pending));
	CHECK(RAHHandoffToolsTestAccess::read_json(state.state.path_join("origin.json"))["files"] == Variant(after));
	const Dictionary history = RAHHandoffToolsTestAccess::read_json(state.state.path_join("handoffs.json"));
	CHECK(Dictionary(history["restore-test"])["status"] == Variant("applied_with_warnings"));
	CHECK(Dictionary(history["restore-test"])["warnings"] == point["warnings"]);
}

TEST_CASE("[RAH] Pending absence clears only on reachable idle listing and accepts no-restore outcomes") {
	Dictionary list; list["restore_points"] = Array();
	CHECK(RAHHandoffToolsTestAccess::reconcile(list)["status"] == Variant("unknown_outcome"));
	CHECK(RAHHandoffToolsTestAccess::reconcile(Dictionary(), true)["status"] == Variant("unknown_outcome"));
	CHECK(RAHHandoffToolsTestAccess::reconcile(list, true)["status"] == Variant("not_applied"));
	list["busy"] = true;
	CHECK(RAHHandoffToolsTestAccess::reconcile(list, true)["status"] == Variant("unknown_outcome"));
	list.erase("busy");
	Dictionary point; point["handoff_id"] = "another"; point["state"] = "finishing";
	list["restore_points"] = Array{ point };
	CHECK(RAHHandoffToolsTestAccess::reconcile(list, true)["status"] == Variant("unknown_outcome"));
	for (const String &status : Array{ "refused", "failed" }) {
		HandoffState state;
		Dictionary entry; entry["handoff_id"] = "handoff-test";
		CHECK(RAHHandoffToolsTestAccess::write_json(state.state.path_join("pending-handoff.json"), entry) == OK);
		point["handoff_id"] = "handoff-test"; point["state"] = status; point["status"] = status; point["restore_id"] = Variant();
		list["restore_points"] = Array{ point };
		Dictionary result = RAHHandoffToolsTestAccess::reconcile(list);
		CHECK(result["status"] == Variant(status));
		CHECK(RAHHandoffToolsTestAccess::record(result, entry));
		CHECK_FALSE(FileAccess::exists(state.state.path_join("pending-handoff.json")));
		CHECK(Dictionary(RAHHandoffToolsTestAccess::read_json(state.state.path_join("handoffs.json"))["handoff-test"])["status"] == Variant(status));
	}
}

TEST_CASE("[RAH] Bridge version checks compare JSON numbers, release fields and hashes") {
	Dictionary local;
	local["major"] = 26; local["minor"] = 3; local["patch"] = 0; local["status"] = "stable"; local["hash"] = "commit";
	Dictionary remote = local.duplicate();
	remote["major"] = 26.0; remote["minor"] = 3.0; remote["patch"] = 0.0;
	Array warnings;
	CHECK(RAHHandoffToolsTestAccess::compatible(local, remote, warnings));
	CHECK(warnings.is_empty());
	remote["hash"] = "other";
	CHECK_FALSE(RAHHandoffToolsTestAccess::compatible(local, remote, warnings));
	remote["hash"] = "";
	CHECK(RAHHandoffToolsTestAccess::compatible(local, remote, warnings));
	CHECK(warnings.size() == 1);
	warnings.clear();
	remote["hash"] = "unknown";
	CHECK(RAHHandoffToolsTestAccess::compatible(local, remote, warnings));
	CHECK(warnings.size() == 1);
	local["patch"] = 0.5; remote["patch"] = 0.5;
	CHECK_FALSE(RAHHandoffToolsTestAccess::compatible(local, remote, warnings));
	local["patch"] = 0; remote["patch"] = 0.5;
	CHECK_FALSE(RAHHandoffToolsTestAccess::compatible(local, remote, warnings));
	remote["patch"] = 0;
	remote["status"] = "dev";
	CHECK_FALSE(RAHHandoffToolsTestAccess::compatible(local, remote, warnings));
}
TEST_CASE("[RAH] Origin diff includes sidecars, matches moves and excludes private folders") {
	Dictionary before, after;
	before["change.gd"] = "old";
	before["delete.gd"] = "gone";
	before["old.gd"] = "move";
	before["old.gd.uid"] = "uid";
	before["image.png.import"] = "import-old";
	before[".godot/imported/cache"] = "old";
	after["change.gd"] = "new";
	after["new.gd"] = "move";
	after["new.gd.uid"] = "uid";
	after["image.png.import"] = "import-new";
	after["add.txt"] = "add";
	after[".godot/imported/cache"] = "new";
	after["nested/.rah/secret"] = "secret";
	const Array changes = RAHHandoffToolsTestAccess::diff(before, after);
	REQUIRE(changes.size() == 6);
	Dictionary counts;
	for (const Dictionary &entry : changes) {
		const String op = entry["op"];
		counts[op] = int(counts.get(op, 0)) + 1;
		CHECK(String(entry["path"]).begins_with("res://"));
		if (op == "move") { CHECK(entry["origin_sha256"] == entry["new_sha256"]); CHECK(entry.has("from")); }
		if (String(entry["path"]).ends_with(".uid")) { CHECK(entry["origin_sha256"] == Variant("uid")); }
		if (String(entry["path"]).ends_with(".import")) { CHECK(entry["origin_sha256"] == Variant("import-old")); }
		if (op == "add") { CHECK(entry["origin_sha256"].get_type() == Variant::NIL); }
		if (op == "delete") { CHECK(entry["new_sha256"].get_type() == Variant::NIL); }
	}
	CHECK(int(counts["add"]) == 1);
	CHECK(int(counts["change"]) == 2);
	CHECK(int(counts["delete"]) == 1);
	CHECK(int(counts["move"]) == 2);
	CHECK(RAHHandoffToolsTestAccess::diff(after, after).is_empty());
}
TEST_CASE("[RAH] A moved asset's sidecars follow it as moves even when their text changed") {
	Dictionary before;
	Dictionary after;
	before["art/hero.png"] = "image";
	before["art/hero.png.import"] = "import-old";
	before["scripts/a.gd"] = "script";
	before["scripts/a.gd.uid"] = "uid";
	before["art/lone.png.import"] = "other-old";
	after["entities/hero.png"] = "image";
	after["entities/hero.png.import"] = "import-new";
	after["scripts/b.gd"] = "script";
	after["scripts/b.gd.uid"] = "uid";
	after["entities/lone.png.import"] = "other-new";
	const Array changes = RAHHandoffToolsTestAccess::diff(before, after);
	Dictionary by_path;
	for (const Dictionary &entry : changes) {
		by_path[entry["path"]] = entry;
	}
	REQUIRE(changes.size() == 6);
	const Dictionary side = by_path["res://entities/hero.png.import"];
	CHECK(side["op"] == Variant("move"));
	CHECK(side["from"] == Variant("res://art/hero.png.import"));
	CHECK(side["origin_sha256"] == Variant("import-old"));
	CHECK(side["new_sha256"] == Variant("import-new"));
	CHECK(Dictionary(by_path["res://entities/hero.png"])["op"] == Variant("move"));
	CHECK(Dictionary(by_path["res://scripts/b.gd.uid"])["from"] == Variant("res://scripts/a.gd.uid"));
	// A sidecar whose asset did not move as one file stays an add and a delete.
	CHECK(Dictionary(by_path["res://entities/lone.png.import"])["op"] == Variant("add"));
	CHECK(Dictionary(by_path["res://art/lone.png.import"])["op"] == Variant("delete"));
	CHECK(by_path.has("res://art/hero.png.import") == false);
}
TEST_CASE("[RAH] Settings handoff compares keys, erases and engine Variant text") {
	const String before = "config_version=5\n[application]\nconfig/name=\"before\"\nremove=Vector2(1, 2)\nunchanged=true\n[input]\njump={\"deadzone\": 0.5, \"events\": []}\n";
	const String after = "config_version=5\n[application]\nconfig/name=\"after\"\nunchanged=true\nvector=Vector2(3, 4)\n[input]\njump={\"deadzone\": 0.8, \"events\": []}\n";
	const Array entries = RAHHandoffToolsTestAccess::settings(before, after);
	REQUIRE(entries.size() == 4);
	Dictionary keyed;
	for (const Dictionary &entry : entries) { keyed[entry["key"]] = entry; }
	CHECK(Dictionary(keyed["application/remove"])["value"].get_type() == Variant::NIL);
	CHECK(Dictionary(keyed["application/remove"])["origin"] == Variant(VariantUtilityFunctions::var_to_str(Vector2(1, 2))));
	CHECK(Dictionary(keyed["application/vector"])["value"] == Variant(VariantUtilityFunctions::var_to_str(Vector2(3, 4))));
	CHECK(Dictionary(keyed["application/vector"])["origin"].get_type() == Variant::NIL);
	CHECK(Dictionary(keyed["application/config/name"])["value"] == Variant("\"after\""));
	CHECK(keyed.has("input/jump"));
	CHECK(RAHHandoffToolsTestAccess::settings(before, before).is_empty());
}
TEST_CASE("[RAH] Project settings input events use the ProjectSettings object parser") {
	const String before = "[input]\njump={\"events\": [Object(InputEventKey,\"physical_keycode\":32)]}\n";
	const String after = "[input]\njump={\"events\": [Object(InputEventKey,\"physical_keycode\":65)]}\n";
	const Array entries = RAHHandoffToolsTestAccess::settings(before, after);
	REQUIRE(entries.size() == 1);
	const Dictionary entry = entries[0];
	CHECK(entry["key"] == Variant("input/jump"));
	CHECK(String(entry["value"]).contains("InputEventKey"));
	CHECK(String(entry["value"]).contains("65"));
	CHECK(entry["origin"] != entry["value"]);
}
TEST_CASE("[RAH] Bridge proof is HMAC-SHA256 over UTF-8 text, never a token echo") {
	const String nonce = "The quick brown fox jumps over the lazy dog";
	const String proof = "f7bc83f430538424b13298e6aa6fb143ef4d59a14946175997479dbc2d1a3cd8";
	CHECK(RAHHandoffToolsTestAccess::proof("key", nonce, proof));
	CHECK(RAHHandoffToolsTestAccess::proof("key", nonce, proof.to_upper()));
	CHECK_FALSE(RAHHandoffToolsTestAccess::proof("other", nonce, proof));
	CHECK_FALSE(RAHHandoffToolsTestAccess::proof("key", nonce + "!", proof));
	CHECK_FALSE(RAHHandoffToolsTestAccess::proof("key", nonce, "key"));
	CHECK_FALSE(RAHHandoffToolsTestAccess::proof("key", nonce, Variant()));
}
TEST_CASE("[RAH] Only input action event arrays may contain objects") {
	Ref<InputEventKey> key;
	key.instantiate();
	Dictionary action;
	action["deadzone"] = 0.5; action["events"] = Array{ key };
	CHECK(RAHHandoffTools::valid_setting_value("input/jump", action));
	CHECK_FALSE(RAHHandoffTools::valid_setting_value("application/custom", action));
	Ref<Resource> resource;
	resource.instantiate();
	action["events"] = Array{ resource };
	CHECK_FALSE(RAHHandoffTools::valid_setting_value("input/jump", action));
	action["events"] = Array{ Variant() };
	CHECK_FALSE(RAHHandoffTools::valid_setting_value("input/jump", action));
	action["events"] = Array(); action["deadzone"] = "0.5";
	CHECK_FALSE(RAHHandoffTools::valid_setting_value("input/jump", action));
	CHECK(RAHHandoffTools::valid_setting_value("input/jump", Variant()));
}
TEST_CASE("[RAH] Input event text permits only five classes and documented properties") {
	for (const String &type : Array{ "InputEventKey", "InputEventMouseButton", "InputEventJoypadButton", "InputEventJoypadMotion", "InputEventScreenTouch" }) {
		const String text = "{\"deadzone\":0.5,\"events\":[Object(" + type + ",\"device\":0)]}";
		CHECK(RAHHandoffTools::valid_setting_text(text));
		Object *event = ClassDB::instantiate(type);
		Ref<InputEvent> reference = Ref<InputEvent>(Object::cast_to<InputEvent>(event));
		Dictionary action; action["deadzone"] = 0.5; action["events"] = Array{ reference };
		CHECK(RAHHandoffTools::valid_setting_value("input/action", action));
	}
	for (const String &text : Array{
			"Object(InputEventKey,\"script\":null)",
			"Object(InputEventKey,\"resource_name\":\"\")",
			"Object(InputEventKey,\"resource_local_to_scene\":false)",
			"Object(InputEventKey,\"metadata/hidden\":1)",
			"Object(InputEventKey,\"position\":Vector2(0,0))",
			"Object(InputEventMouseMotion,\"device\":0)",
			"Object(InputEventAction,\"pressed\":true)",
			"Object(Resource,\"resource_name\":\"\")",
			"Object(InputEventKey,\"physical_keycode\":Object(InputEventKey,))",
			"Object(InputEventKey,\"physical_keycode\":Resource(\"res://absent.tres\"))",
			"Resource (\"res://absent.tres\")", "SubResource(\"1\")", "ExtResource(\"1\")",
			"Object(InputEventKey,\"scr\\u0069pt\":null)" }) {
		CHECK_FALSE(RAHHandoffTools::valid_setting_text(text));
	}
	for (const String &literal : Array{ "Resource(", "SubResource(", "ExtResource(", "escaped \"Resource(\"", "backslash \\" }) {
		const String text = VariantUtilityFunctions::var_to_str(literal);
		CHECK(RAHHandoffTools::valid_setting_text(text));
		CHECK(RAHHandoffTools::valid_setting_text("[application]\nconfig/name=" + text + "\n", true));
	}

	// Native saves contain these inert inherited defaults; outgoing text must not.
	CHECK(RAHHandoffTools::valid_setting_text("[input]\naction={\"events\":[Object(InputEventKey,\"script\":null,\"resource_name\":\"\",\"resource_local_to_scene\":false)]}", true));
	CHECK_FALSE(RAHHandoffTools::valid_setting_text("Object(InputEventKey,\"script\":Resource(\"res://absent.gd\"))", true));
	const Array settings = RAHHandoffToolsTestAccess::settings("", "[input]\naction={\"deadzone\":0.5,\"events\":[Object(InputEventKey,\"physical_keycode\":65,\"script\":null)]}\n");
	REQUIRE(settings.size() == 1);
	const String encoded = Dictionary(settings[0])["value"];
	CHECK(RAHHandoffTools::valid_setting_text(encoded));
	CHECK_FALSE(encoded.contains("script")); CHECK_FALSE(encoded.contains("resource_"));
	Ref<InputEventMouseMotion> motion; motion.instantiate();
	Dictionary action; action["deadzone"] = 0.5; action["events"] = Array{ motion };
	CHECK_FALSE(RAHHandoffTools::valid_setting_value("input/action", action));
}
TEST_CASE("[RAH] Staging chunks fit decoded and HTTP body limits including empty files") {
	Dictionary change;
	change["path"] = "res://large.bin"; change["new_sha256"] = String("whole file").sha256_text();
	Vector<uint8_t> bytes;
	bytes.resize(16 * 1024 * 1024); bytes.fill(0x5a);
	const Dictionary first = RAHHandoffToolsTestAccess::chunk(change, bytes.size() + 1, 0, bytes);
	CHECK(first["sha256"] == change["new_sha256"]);
	CHECK(first["offset"] == Variant(0));
	CHECK_FALSE(first.has("contents"));
	CHECK(JSON::stringify(first).utf8().length() < 32 * 1024 * 1024);
	CHECK(String(first["data"]).length() == ((bytes.size() + 2) / 3) * 4);
	bytes.resize(1);
	const Dictionary last = RAHHandoffToolsTestAccess::chunk(change, 16 * 1024 * 1024 + 1, 16 * 1024 * 1024, bytes);
	CHECK(last["data"] == Variant("Wg=="));
	CHECK(int64_t(last["offset"]) + bytes.size() == int64_t(last["size"]));
	CHECK(RAHHandoffToolsTestAccess::chunk(change, 0, 0, Vector<uint8_t>())["data"] == Variant(""));
	CHECK(RAHHandoffToolsTestAccess::chunk(change, 1, 1, bytes).is_empty());
	bytes.resize(16 * 1024 * 1024 + 1);
	CHECK(RAHHandoffToolsTestAccess::chunk(change, bytes.size(), 0, bytes).is_empty());
}
TEST_CASE("[RAH] Lost apply response reconciles by handoff id and retains restore id") {
	Dictionary point, list;
	point["handoff_id"] = "handoff-test"; point["restore_id"] = "restore-test"; point["state"] = "complete";
	list["restore_points"] = Array{ point };
	CHECK(RAHHandoffToolsTestAccess::reconcile(list)["status"] == Variant("unknown_outcome"));
	point["status"] = "applied"; list["restore_points"] = Array{ point };
	CHECK(RAHHandoffToolsTestAccess::reconcile(list)["status"] == Variant("applied"));
	point["warnings"] = Array{ "stale_tab" }; list["restore_points"] = Array{ point };
	CHECK(RAHHandoffToolsTestAccess::reconcile(list)["status"] == Variant("applied_with_warnings"));
	for (const String &state : Array{ "incomplete", "reverted", "partially_reverted" }) {
		point["state"] = state; list["restore_points"] = Array{ point };
		const Dictionary result = RAHHandoffToolsTestAccess::reconcile(list);
		CHECK(result["status"] == Variant("failed"));
		CHECK(result["restore_id"] == Variant("restore-test"));
		CHECK_FALSE(bool(Dictionary(result["rollback"])["complete"]));
	}
	point["handoff_id"] = "another"; list["restore_points"] = Array{ point };
	CHECK(RAHHandoffToolsTestAccess::reconcile(list)["status"] == Variant("unknown_outcome"));
	CHECK(RAHHandoffToolsTestAccess::reconcile(Dictionary())["status"] == Variant("unknown_outcome"));
}
TEST_CASE("[RAH] Only persistent settings_set keys are handed off and others are explained") {
	struct State {
		String previous = OS::get_singleton()->get_environment("RAH_STATE_DIR");
		String root = OS::get_singleton()->get_temp_path().path_join("rah-settings-test-" + itos(OS::get_singleton()->get_ticks_usec()));
		State() { DirAccess::make_dir_recursive_absolute(root); OS::get_singleton()->set_environment("RAH_STATE_DIR", root); }
		~State() {
			if (previous.is_empty()) { OS::get_singleton()->unset_environment("RAH_STATE_DIR"); } else { OS::get_singleton()->set_environment("RAH_STATE_DIR", previous); }
			DirAccess::remove_absolute(root.path_join("settings-keys.json")); DirAccess::remove_absolute(root);
		}
	} state;
	CHECK(RAHHandoffTools::record_setting_key("application/config/name") == OK);
	CHECK(RAHHandoffTools::record_setting_key("application/config/name") == OK);
	const Dictionary keys = JSON::parse_string(FileAccess::get_file_as_string(state.root.path_join("settings-keys.json")));
	CHECK(keys.size() == 1);
	const Array changes = RAHHandoffToolsTestAccess::settings("[application]\nconfig/name=\"old\"\n[editor_plugins]\nenabled=[]\n", "[application]\nconfig/name=\"new\"\n[editor_plugins]\nenabled=[\"plugin\"]\n");
	Array skipped;
	const Array selected = RAHHandoffToolsTestAccess::select(changes, keys, skipped);
	REQUIRE(selected.size() == 1); REQUIRE(skipped.size() == 1);
	CHECK(Dictionary(selected[0])["key"] == Variant("application/config/name"));
	CHECK(Dictionary(skipped[0])["key"] == Variant("editor_plugins/enabled"));
	CHECK(Dictionary(skipped[0])["reason"] == Variant("not_set_through_settings_set"));
}
TEST_CASE("[RAH] Case aliases and protected paths are refused before sending") {
	Dictionary before, after;
	before["old.gd"] = "same"; after["OLD.gd"] = "same";
	Array refused = RAHHandoffToolsTestAccess::cases(before, after);
	REQUIRE(refused.size() == 1);
	CHECK(Dictionary(refused[0])["reason"] == Variant("unsupported"));
	after["old.gd"] = "different";
	refused = RAHHandoffToolsTestAccess::cases(before, after);
	REQUIRE(refused.size() == 2);
	CHECK(Dictionary(refused[0])["reason"] == Variant("case_conflict"));
	CHECK(RAHHandoffToolsTestAccess::excluded("res://.GoDoT/cache"));
	CHECK(RAHHandoffToolsTestAccess::excluded("res://nested/.GiT/config"));
	after.clear(); after["Addons/RAH_BRIDGE/plugin.gd"] = "new";
	refused = RAHHandoffToolsTestAccess::cases(Dictionary(), after);
	REQUIRE(refused.size() == 1);
	CHECK(Dictionary(refused[0])["reason"] == Variant("unsupported"));
}
TEST_CASE("[RAH] Unified text diffs cap each file and the shared budget") {
	int budget = 2000;
	bool truncated = false;
	const String diff = RAHHandoffToolsTestAccess::text("one\ntwo\n", "one\nthree\n", budget, truncated);
	CHECK(diff.contains("@@ -2,1 +2,1 @@\n-two\n+three\n"));
	CHECK_FALSE(truncated);
	CHECK(budget == 1995);
	CHECK(RAHHandoffToolsTestAccess::text("same", "same\n", budget, truncated).contains("\\ No newline at end of file"));
	String large;
	for (int i = 0; i < 400; i++) { large += itos(i) + "\n"; }
	budget = 2000;
	for (int i = 0; i < 10; i++) {
		const String capped = RAHHandoffToolsTestAccess::text("", large, budget, truncated);
		CHECK(capped.split("\n", false).size() == 200);
		CHECK(truncated);
	}
	CHECK(budget == 0);
	CHECK(RAHHandoffToolsTestAccess::text("", large, budget, truncated).is_empty());
	CHECK(truncated);
}
TEST_CASE("[RAH] Project id uses SHA-256 of normalized path and Windows casing") {
	const String input = "Project/Folder";
	CHECK(RAHProjectIdTestAccess::project(input + "/", false) == input.sha256_text().substr(0, 16));
	CHECK(RAHProjectIdTestAccess::project("Project\\Folder/", true) == String("project/folder").sha256_text().substr(0, 16));
	CHECK(RAHProjectIdTestAccess::project(input, false) != RAHProjectIdTestAccess::project(input, true));
	CHECK(RAHProjectIdTestAccess::project(input + "///", true) == RAHProjectIdTestAccess::project(input, true));
}
}
