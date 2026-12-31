/**************************************************************************/
/*  test_rah_adapter_tools.h                                              */
/**************************************************************************/
/*  Redot Application Harness (RAH). MIT License. See LICENSE.            */
/**************************************************************************/

#pragma once

#include "../rah_action_bridge.h"
#include "../rah_adapters.h"
#include "../rah_live.h"
#include "../rah_replay.h"
#include "../rah_side_effects.h"
#include "test_rah_generated_tools.h"
#include "test_rah_mcp_server.h"
#include "test_rah_registry.h"
#include "test_rah_transactions.h"

#include "core/crypto/crypto_core.h"
#include "core/io/dir_access.h"
#include "core/io/file_access.h"
#include "core/io/json.h"
#include "core/object/callable_method_pointer.h"
#include "core/os/os.h"
#include "scene/gui/box_container.h"
#include "scene/gui/button.h"
#include "scene/gui/dialogs.h"
#include "scene/gui/file_dialog.h"
#include "scene/gui/line_edit.h"
#include "scene/gui/spin_box.h"
#include "scene/main/scene_tree.h"
#include "scene/main/window.h"

struct RAHAdaptersTestAccess {
	static RAHAdapters *adapters(RAHRegistry &p_registry) { return p_registry.get_adapters(); }
	static void set_state_dir(RAHAdapters &p_adapters, const String &p_dir) {
		p_adapters.test_state_dir = p_dir;
		p_adapters.persisted_loaded = false;
		p_adapters.inflight_checked = false;
	}
	static void scan(RAHAdapters &p_adapters) {
		p_adapters.scan(true);
		p_adapters.sync();
	}
	static String state(const RAHAdapters &p_adapters, const String &p_key) {
		const RAHAdapters::OpState *state = p_adapters._find(p_key);
		return state ? state->state : String("missing");
	}
	static Dictionary diff(const RAHAdapters &p_adapters, const String &p_key) {
		const RAHAdapters::OpState *state = p_adapters._find(p_key);
		return state ? state->diff : Dictionary();
	}
	static int recordings(const RAHAdapters &p_adapters, const String &p_key) {
		const RAHAdapters::OpState *state = p_adapters._find(p_key);
		return state ? state->recordings.size() : -1;
	}
	static String source(const RAHAdapters &p_adapters, const String &p_key) {
		const RAHAdapters::OpState *state = p_adapters._find(p_key);
		return state ? state->source : String();
	}
	static String fingerprint(const RAHAdapters &p_adapters, const String &p_key) {
		const RAHAdapters::OpState *state = p_adapters._find(p_key);
		return state ? state->fingerprint : String();
	}
	static void set_state(RAHAdapters &p_adapters, const String &p_key, const String &p_state, const Dictionary &p_diff = Dictionary(), bool p_notice = false) {
		RAHAdapters::OpState *state = p_adapters._find(p_key);
		REQUIRE(state != nullptr);
		p_adapters._set_state(*state, p_state, p_diff, p_notice);
	}
	static String addon_hash(const String &p_folder) {
		String stamp;
		return RAHAdapters::_addon_hash(p_folder, stamp, String(), String());
	}
	static Dictionary record_plan(RAHAdapters &p_adapters, const Dictionary &p_args) {
		RAHAdapters::Op op;
		Array samples;
		Dictionary blobs;
		return p_adapters._record_plan(p_args, op, samples, blobs);
	}
	static void finish_verify_reply(RAHAdapters &p_adapters, const String &p_addon, const String &p_op, const String &p_job, const String &p_expected_fp, const Dictionary &p_reply) {
		RAHAdapters::Pending pending;
		pending.replay = 99;
		pending.job = p_job;
		pending.kind = "verify";
		pending.addon = p_addon;
		pending.ops.push_back(p_op);
		pending.op_fingerprints[p_op] = p_expected_fp;
		p_adapters.verify_requested[p_addon + "/" + p_op + "|" + p_expected_fp] = p_job;
		p_adapters._finish_pending(pending, p_reply);
	}
	static bool has_verify_requested_job(const RAHAdapters &p_adapters, const String &p_job) {
		for (const KeyValue<String, String> &item : p_adapters.verify_requested) {
			if (item.value == p_job) {
				return true;
			}
		}
		return false;
	}
	static void mark_call_check_limited(RAHAdapters &p_adapters, const String &p_tool) {
		RAHAdapters::CallCheck *check = p_adapters.call_checks.getptr(p_tool);
		REQUIRE(check != nullptr);
		check->before.limited = true;
	}
	static Dictionary button_descriptor(const RAHAdapters &p_adapters, const String &p_key) {
		const RAHAdapters::OpState *state = p_adapters._find(p_key);
		REQUIRE(state != nullptr);
		return p_adapters._button_descriptor(*state);
	}
	static Array binding_requires(const RAHAdapters &p_adapters, const String &p_addon, const String &p_binding) {
		return p_adapters._binding_requires(p_addon, p_binding);
	}
};

struct RAHReplayTestAccess {
	static bool take_baseline(RAHReplay &p_replay) {
		p_replay._take_baseline();
		return p_replay.baseline_limited;
	}
	static bool restore_baseline(RAHReplay &p_replay) {
		p_replay._restore_baseline();
		return p_replay.restore_failed;
	}
	static Dictionary settle_with_open_dialog(RAHReplay &p_replay, Window *p_window, const Array &p_handlers) {
		p_replay.kind = "button";
		p_replay.phase = RAHReplay::PHASE_SETTLE;
		p_replay.frames = 0;
		p_replay.idle = 0;
		p_replay.results.clear();
		p_replay.result = Dictionary();
		p_replay.result["ok"] = true;
		p_replay.session = memnew(RAHActionBridge::DialogSession("generated", "res://addons/generated", p_handlers));
		p_window->popup_centered();
		for (int i = 0; i < 650 && p_replay.phase == RAHReplay::PHASE_SETTLE; i++) {
			p_replay.tick(true);
		}
		const Dictionary out = p_replay.results.is_empty() ? p_replay.result : Dictionary(p_replay.results[0]);
		if (p_replay.session) {
			memdelete(p_replay.session);
			p_replay.session = nullptr;
		}
		return out;
	}
	static Dictionary run_method_with_dialog(RAHReplay &p_replay, const String &p_binding) {
		p_replay.addon = "generated";
		p_replay.folder = "res://addons/generated";
		p_replay.reset = false;
		p_replay.results.clear();
		Dictionary spec;
		spec["name"] = "method_dialog";
		spec["kind"] = "method";
		spec["op"] = "write";
		spec["sample"] = "plain";
		spec["binding"] = p_binding;
		spec["arguments"] = Dictionary();
		p_replay.runs = Array{ spec };
		p_replay.current = 0;
		p_replay.spec = spec;
		p_replay._begin_run();
		for (int i = 0; i < 650 && (p_replay.phase == RAHReplay::PHASE_SETTLE_FILES || p_replay.phase == RAHReplay::PHASE_SETTLE); i++) {
			p_replay.tick(true);
		}
		const Dictionary out = p_replay.results.is_empty() ? p_replay.result : Dictionary(p_replay.results[0]);
		p_replay._release();
		return out;
	}
};

namespace TestRAHAdapterTools {

// Synthetic host paths, built at run time so this source file holds no such text.
String drive_path() { return String("Q") + ":" + "/" + "data/file.txt"; }
String home_path() { return String("/ho") + "me/someone/file.txt"; }
String users_path() { return String("Us") + "ers" + "\\" + "someone"; }
String unc_path() { return String("\\\\") + "server" + "\\" + "share" + "\\" + "file"; }
String mount_path() { return String("/") + "c" + "/work/file.txt"; }

Vector<uint8_t> utf8_bytes(const String &p_text) {
	const CharString utf8 = p_text.utf8();
	Vector<uint8_t> bytes;
	bytes.resize(utf8.length());
	if (utf8.length() > 0) {
		memcpy(bytes.ptrw(), utf8.get_data(), utf8.length());
	}
	return bytes;
}

Vector<uint8_t> utf16le_bytes(const String &p_text, int p_offset = 0) {
	Vector<uint8_t> bytes;
	bytes.resize(p_offset + p_text.length() * 2);
	for (int i = 0; i < p_offset; i++) {
		bytes.write[i] = 0x41;
	}
	for (int i = 0; i < p_text.length(); i++) {
		bytes.write[p_offset + 2 * i] = uint8_t(p_text[i] & 0xff);
		bytes.write[p_offset + 2 * i + 1] = uint8_t((p_text[i] >> 8) & 0xff);
	}
	return bytes;
}

Dictionary change(const String &p_path, const String &p_after, const String &p_before = String()) {
	Dictionary item;
	item["path"] = p_path;
	item["before"] = p_before;
	item["after"] = p_after;
	return item;
}

Dictionary section(const Array &p_added, const Array &p_changed = Array(), const Array &p_deleted = Array()) {
	Dictionary result;
	result["added"] = p_added;
	result["changed"] = p_changed;
	result["deleted"] = p_deleted;
	return result;
}

Dictionary files(const Array &p_added, const Array &p_changed = Array()) {
	Dictionary result;
	result["added"] = p_added;
	result["changed"] = p_changed;
	result["deleted"] = Array();
	return result;
}

Dictionary file_entry(const String &p_path, const String &p_raw, const String &p_normalized = String()) {
	Dictionary item;
	item["path"] = p_path;
	item["raw"] = p_raw;
	if (!p_normalized.is_empty()) {
		item["normalized"] = p_normalized;
	}
	return item;
}

Dictionary outcome(const Dictionary &p_files, const Dictionary &p_history = Dictionary(), const Array &p_dialogs = Array()) {
	Dictionary result;
	result["files"] = p_files;
	result["history"] = p_history;
	result["settings"] = Array();
	Dictionary log;
	log["errors"] = Array();
	log["warnings"] = Array();
	result["log"] = log;
	result["dialogs_seen"] = p_dialogs;
	result["undo_check"] = "n/a";
	return result;
}

Dictionary side(const Dictionary &p_outcome, const Dictionary &p_effects = Dictionary()) {
	Dictionary result;
	result["outcome"] = p_outcome;
	result["side_effects"] = p_effects;
	return result;
}

Dictionary locator(const String &p_path, const String &p_class) {
	Dictionary result;
	result["root"] = "dock:Generated";
	result["path"] = p_path;
	result["class"] = p_class;
	return result;
}

Dictionary press(const String &p_path) {
	Dictionary step;
	step["action"] = "press";
	step["target"] = locator(p_path, "Button");
	return step;
}

RAHAdapters::Op method_op() {
	RAHAdapters::Op op;
	op.key = "write";
	op.description = "Writes the value file through the add-on's button.";
	op.binding = "generated_write";
	op.route = "method";
	Dictionary value;
	value["type"] = "integer";
	op.inputs["value"] = value;
	op.arg_kinds["value"] = "plain";
	op.method_args["value"] = "@arg:value";
	op.samples = Array{ "match", "drift" };
	op.equivalence_ignore["editor_history"] = "the method marks the scene unsaved without an undo action";
	return op;
}

RAHAdapters::Op button_op(const String &p_key = "press") {
	RAHAdapters::Op op;
	op.key = p_key;
	op.description = "Presses the stamp button.";
	op.route = "button";
	Dictionary note;
	note["type"] = "string";
	op.inputs["note"] = note;
	op.arg_kinds["note"] = "plain";
	op.samples = Array{ "default" };
	op.annotations["readOnlyHint"] = false;
	op.annotations["destructiveHint"] = false;
	op.annotations["idempotentHint"] = true;
	return op;
}

Dictionary recording(const String &p_op, const String &p_sample, const Dictionary &p_args, const Array &p_fixtures = Array(), const Dictionary &p_method = Dictionary()) {
	Dictionary result;
	result["format"] = RAHAdapters::RECORDING_FORMAT;
	result["rah_api"] = 1;
	result["addon"] = "generated";
	result["op"] = p_op;
	result["sample"] = p_sample;
	result["args"] = p_args;
	result["fixtures"] = p_fixtures;
	result["editor_state"] = Dictionary();
	result["steps"] = Array{ press("StampButton") };
	result["dialogs"] = Array();
	Dictionary ui;
	ui["roots"] = Dictionary();
	ui["controls"] = Array();
	result["ui"] = ui;
	result["outcome"] = outcome(files(Array()));
	result["side_effects"] = Dictionary();
	result["noise"] = Dictionary();
	if (!p_method.is_empty()) {
		result["method"] = p_method;
	}
	return result;
}

Dictionary method_record(int p_value, const String &p_expected_text) {
	Dictionary arguments;
	arguments["value"] = p_value;
	Dictionary method;
	method["binding"] = "generated_write";
	method["arguments"] = arguments;
	method["outcome"] = outcome(files(Array{ file_entry("res://generated.txt", p_expected_text.sha256_text()) }));
	method["side_effects"] = Dictionary();
	return method;
}

void write_file(const String &p_path, const String &p_text) {
	REQUIRE(DirAccess::make_dir_recursive_absolute(p_path.get_base_dir()) == OK);
	Ref<FileAccess> file = FileAccess::open(p_path, FileAccess::WRITE);
	REQUIRE(file.is_valid());
	file->store_string(p_text);
	file->close();
}

// The hand-written project adapter of the generated fixture add-on: a method-route op bound to generated_write and a
// button-route op with a fixture blob.
void write_project_adapter(const String &p_root = "res://rah/adapters/generated") {
	RAHAdapters::Config config;
	config.id = "generated";
	config.ops.push_back(method_op());
	config.ops.push_back(button_op());
	write_file(p_root.path_join(".gdignore"), "");
	write_file(p_root.path_join("adapter.cfg"), RAHAdapters::write_config(config));
	Dictionary match_args;
	match_args["value"] = 3;
	Dictionary drift_args;
	drift_args["value"] = 4;
	write_file(p_root.path_join("write/match.json"), RAHAdapters::write_recording(recording("write", "match", match_args, Array(), method_record(3, "3"))));
	write_file(p_root.path_join("write/drift.json"), RAHAdapters::write_recording(recording("write", "drift", drift_args, Array(), method_record(4, "a different version wrote this"))));
	const String blob = String("hello").sha256_text();
	write_file(p_root.path_join("blobs").path_join(blob), "hello");
	Dictionary fixture;
	fixture["path"] = "res://input.txt";
	fixture["blob"] = blob;
	Dictionary note;
	note["note"] = "hi";
	write_file(p_root.path_join("press/default.json"), RAHAdapters::write_recording(recording("press", "default", note, Array{ fixture })));
}

bool has_entry(const Array &p_items, const String &p_key, const Variant &p_value) {
	for (const Variant &item : p_items) {
		if (item.get_type() == Variant::DICTIONARY && Dictionary(item).get(p_key, Variant()) == p_value) {
			return true;
		}
	}
	return false;
}

String code_of(const Dictionary &p_output) {
	return Dictionary(p_output.get("details", Dictionary())).get("code", "");
}

// ---- RAHSideEffects -----------------------------------------------------------------------------------------------

TEST_CASE("[RAH] Side effects diff the workspace and the user, APPDATA and TEMP snapshots") {
	TestRAHTransactions::Workspace workspace;
	workspace.write("res://a.txt", "1");
	workspace.write("res://c.txt", "x");
	RAHSideEffects::Options options;
	options.user = false;
	const RAHSideEffects::Snapshot before = RAHSideEffects::snapshot(options);
	CHECK(before.workspace.has("res://a.txt"));
	CHECK(before.workspace["res://a.txt"] == String("1").sha256_text());
	workspace.write("res://a.txt", "2");
	workspace.write("res://b.txt", "new");
	REQUIRE(DirAccess::remove_absolute("res://c.txt") == OK);
	const RAHSideEffects::Diff diff = RAHSideEffects::diff(before, RAHSideEffects::snapshot(options));
	REQUIRE(diff.workspace.added.size() == 1);
	CHECK(diff.workspace.added[0].path == "res://b.txt");
	REQUIRE(diff.workspace.changed.size() == 1);
	CHECK(diff.workspace.changed[0].before == String("1").sha256_text());
	CHECK(diff.workspace.changed[0].after == String("2").sha256_text());
	REQUIRE(diff.workspace.deleted.size() == 1);
	CHECK(diff.workspace.deleted[0].path == "res://c.txt");
	CHECK(diff.has_destructive_changes());
	CHECK_FALSE(diff.has_external_writes());

	// Areas outside the workspace, from hand-made snapshots.
	RAHSideEffects::Snapshot outside_before;
	RAHSideEffects::Snapshot outside_after;
	outside_before.user["user://keep.cfg"] = "a";
	outside_after.user["user://keep.cfg"] = "a";
	outside_after.user["user://save.dat"] = "b";
	outside_before.appdata["APPDATA/Tool/state.json"] = "c";
	outside_after.appdata["APPDATA/Tool/state.json"] = "d";
	outside_before.temp["TEMP/old.tmp"] = "e";
	const RAHSideEffects::Diff outside = RAHSideEffects::diff(outside_before, outside_after);
	CHECK(outside.user.added.size() == 1);
	CHECK(outside.appdata.changed.size() == 1);
	CHECK(outside.temp_persistent.deleted.size() == 1);
	CHECK(outside.has_external_writes());
	const Dictionary dictionary = outside.to_dictionary();
	CHECK(Array(Dictionary(dictionary["user"])["added"]).size() == 1);
	CHECK(Array(Dictionary(Dictionary(dictionary["temp"])["persistent"])["deleted"]).size() == 1);
	// The dictionary form reads back into the same diff (recordings store it).
	const RAHSideEffects::Diff again = RAHAdapters::diff_from_dictionary(dictionary);
	CHECK(again.user.added.size() == 1);
	CHECK(again.appdata.changed[0].after == "d");
	CHECK(again.temp_persistent.deleted[0].path == "TEMP/old.tmp");
	CHECK(RAHAdapters::canonical_text(again.to_dictionary()) == RAHAdapters::canonical_text(dictionary));
}

TEST_CASE("[RAH] Side effects drop editor noise and subtract a calibration run") {
	CHECK(RAHSideEffects::is_editor_noise("res://.godot/editor/filesystem_cache10"));
	CHECK_FALSE(RAHSideEffects::is_editor_noise("res://stamped.txt"));
	CHECK(RAHSideEffects::is_editor_noise("APPDATA/Redot/editor_layout.cfg"));
	CHECK(RAHSideEffects::is_editor_noise("user://logs/godot.log"));
	CHECK(RAHSideEffects::is_editor_noise("LOCALAPPDATA/Redot/thumbnails/abc.png"));
	CHECK_FALSE(RAHSideEffects::is_editor_noise("user://adapter_fixture_side.txt"));

	RAHSideEffects::Diff diff;
	RAHSideEffects::Change same;
	same.path = "user://a.txt";
	same.after = "h1";
	RAHSideEffects::Change own;
	own.path = "user://b.txt";
	own.after = "h2";
	RAHSideEffects::Change log;
	log.path = "user://logs/godot.log";
	log.after = "h3";
	diff.user.added.push_back(same);
	diff.user.added.push_back(own);
	diff.user.added.push_back(log);
	diff.process.observed = true;
	diff.process.started = 3;
	diff.process.images.push_back("cmd.exe");
	diff.process.images.push_back("conhost.exe");
	diff.transient_count = 2;
	RAHSideEffects::Diff calibration;
	calibration.user.added.push_back(same);
	calibration.process.started = 1;
	calibration.process.images.push_back("conhost.exe");
	calibration.transient_count = 5;
	RAHSideEffects::subtract_noise(diff, calibration);
	REQUIRE(diff.user.added.size() == 1);
	CHECK(diff.user.added[0].path == "user://b.txt");
	CHECK(diff.process.started == 2);
	CHECK(diff.process.images.size() == 1);
	CHECK(diff.process.images[0] == "cmd.exe");
	CHECK(diff.transient_count == 0);

	// The same change with a different result is the operation's, not the editor's.
	RAHSideEffects::Diff changed;
	RAHSideEffects::Change other = same;
	other.after = "h9";
	changed.user.added.push_back(other);
	RAHSideEffects::subtract_noise(changed, calibration);
	CHECK(changed.user.added.size() == 1);

	// The dictionary form subtracts the same way.
	const Dictionary effects = RAHAdapters::subtract_noise_dictionary(diff.to_dictionary(), Dictionary());
	CHECK(Array(Dictionary(effects["user"])["added"]).size() == 1);
}

TEST_CASE("[RAH] Side effects derive requires and the read-only, destructive and idempotent hints") {
	RAHSideEffects::Diff process_and_user;
	process_and_user.process.observed = true;
	process_and_user.process.started = 1;
	RAHSideEffects::Change written;
	written.path = "user://side.txt";
	written.after = "h";
	process_and_user.user.added.push_back(written);
	Dictionary setting;
	setting["key"] = "rendering/renderer/rendering_method";
	setting["restart"] = true;
	Vector<RAHSideEffects::Diff> diffs;
	diffs.push_back(process_and_user);
	Dictionary derived = RAHSideEffects::derive_capabilities(Array{ "network" }, "gpu", diffs, Array{ setting }, Array(), true, false);
	CHECK(Array(derived["requires"]) == Array{ "external_process", "external_side_effects", "gpu", "network", "restart" });
	Dictionary annotations = derived["annotations"];
	CHECK_FALSE(bool(annotations["readOnlyHint"]));
	CHECK_FALSE(bool(annotations["destructiveHint"]));
	CHECK(bool(annotations["idempotentHint"]));

	// Declared read-only and measured unchanged: read-only.
	derived = RAHSideEffects::derive_capabilities(Array(), "data", Vector<RAHSideEffects::Diff>(), Array(), Array(), true, false, true);
	CHECK(Array(derived["requires"]).is_empty());
	CHECK(bool(Dictionary(derived["annotations"])["readOnlyHint"]));
	// An undo action is a change, whatever was declared.
	derived = RAHSideEffects::derive_capabilities(Array(), "data", Vector<RAHSideEffects::Diff>(), Array(), Array{ "Rename" }, false, false, true);
	CHECK_FALSE(bool(Dictionary(derived["annotations"])["readOnlyHint"]));
	CHECK_FALSE(bool(Dictionary(derived["annotations"])["idempotentHint"]));
	// Overwriting an existing file is destructive.
	RAHSideEffects::Diff overwrite;
	RAHSideEffects::Change changed;
	changed.path = "res://main.tscn";
	changed.before = "a";
	changed.after = "b";
	overwrite.workspace.changed.push_back(changed);
	diffs.clear();
	diffs.push_back(overwrite);
	derived = RAHSideEffects::derive_capabilities(Array(), "data", diffs, Array(), Array(), false, false, true);
	CHECK_FALSE(bool(Dictionary(derived["annotations"])["readOnlyHint"]));
	CHECK(bool(Dictionary(derived["annotations"])["destructiveHint"]));
	CHECK(Array(derived["requires"]).is_empty());
}

TEST_CASE("[RAH] Side effects normalize text resources, find local paths and redact log lines") {
	const String first = "[gd_scene load_steps=3 format=3 uid=\"uid://abc123\"]\n\n[ext_resource type=\"Script\" uid=\"uid://def456\" path=\"res://a.gd\" id=\"1_x7k2p\"]\n\n[sub_resource type=\"RectangleShape2D\" id=\"RectangleShape2D_ab12c\"]\n\n[node name=\"Main\" type=\"Node2D\"]\nscript = ExtResource(\"1_x7k2p\")\nshape = SubResource(\"RectangleShape2D_ab12c\")\n";
	const String second = "[gd_scene load_steps=3 format=3 uid=\"uid://zzz999\"]\n\n[ext_resource type=\"Script\" uid=\"uid://yyy888\" path=\"res://a.gd\" id=\"1_qqqqq\"]\n\n[sub_resource type=\"RectangleShape2D\" id=\"RectangleShape2D_zz99z\"]\n\n[node name=\"Main\" type=\"Node2D\"]\nscript = ExtResource(\"1_qqqqq\")\nshape = SubResource(\"RectangleShape2D_zz99z\")\n";
	CHECK(first != second);
	const String normalized = RAHSideEffects::normalize_text_resource(first, "tscn");
	CHECK(normalized == RAHSideEffects::normalize_text_resource(second, ".tscn"));
	CHECK_FALSE(normalized.contains("uid://abc123"));
	CHECK_FALSE(normalized.contains("1_x7k2p"));
	CHECK(normalized.contains("ExtResource(\"1_<e-1>\")"));
	CHECK(normalized.contains("SubResource(\"RectangleShape2D_<s-1>\")"));
	CHECK(normalized != RAHSideEffects::normalize_text_resource(first.replace("name=\"Main\"", "name=\"Other\""), "tscn"));
	CHECK(RAHSideEffects::normalize_text_resource(first, "txt") == first);
	CHECK(RAHSideEffects::normalize_text_resource("[gd_resource type=\"Theme\" format=3 uid=\"uid://q1\"]\n", "tres") == RAHSideEffects::normalize_text_resource("[gd_resource type=\"Theme\" format=3 uid=\"uid://q2\"]\n", "tres"));

	for (const String &path : { drive_path(), home_path(), users_path(), unc_path(), mount_path() }) {
		INFO(path);
		CHECK(RAHSideEffects::contains_local_path("see " + path));
	}
	for (const String &text : { String("res://addons/fixture/plugin.gd"), String("user://save.dat"), String("APPDATA/Redot/editor_layout.cfg"), String("a/b/c"), String("https://example.invalid/x") }) {
		INFO(text);
		CHECK_FALSE(RAHSideEffects::contains_local_path(text));
	}
	const String line = "ERROR: at 0x7ffd1234 for Node#123456 named @Button@42 in '" + drive_path() + "'";
	const String redacted = RAHSideEffects::redact_log_line(line);
	CHECK(redacted.contains("<abs>"));
	CHECK(redacted.contains("<addr>"));
	CHECK(redacted.contains("Node#<id>"));
	CHECK(redacted.contains("@Button@<n>"));
	CHECK_FALSE(RAHSideEffects::contains_local_path(redacted));

	// The recorded log keeps errors and warnings apart, redacted and sorted.
	Array lines;
	Dictionary error_line;
	error_line["text"] = "ERROR: b failed for Node#123456\n   at: some_function (core/x.cpp:12)";
	error_line["error"] = true;
	Dictionary warning_line;
	warning_line["text"] = "WARNING: a is deprecated";
	warning_line["error"] = true;
	Dictionary info_line;
	info_line["text"] = "printed";
	info_line["error"] = false;
	lines.push_back(error_line);
	lines.push_back(warning_line);
	lines.push_back(info_line);
	const Dictionary log = RAHAdapters::log_outcome(lines);
	CHECK(Array(log["errors"]) == Array{ "ERROR: b failed for Node#<id>" });
	CHECK(Array(log["warnings"]) == Array{ "WARNING: a is deprecated" });
}

#ifdef WINDOWS_ENABLED
TEST_CASE("[RAH] Side effects count a short-lived child process through the Job Object") {
	REQUIRE(RAHSideEffects::ensure_job());
	const RAHSideEffects::ProcessSnapshot before = RAHSideEffects::process_snapshot();
	CHECK(before.observed);
	CHECK(before.in_job);
	REQUIRE(before.has_total);
	List<String> arguments;
	arguments.push_back("/c");
	arguments.push_back("exit");
	arguments.push_back("0");
	String output;
	int exit_code = -1;
	REQUIRE(OS::get_singleton()->execute("cmd.exe", arguments, &output, &exit_code) == OK);
	CHECK(exit_code == 0);
	// The child has exited again; TotalProcesses still counts it.
	const RAHSideEffects::ProcessSnapshot after = RAHSideEffects::process_snapshot();
	const RAHSideEffects::ProcessDiff diff = RAHSideEffects::process_diff(before, after);
	CHECK(diff.observed);
	CHECK(diff.started > 0);
	const Dictionary dictionary = diff.to_dictionary();
	CHECK(int(dictionary["started"]) == diff.started);
	for (const String &image : diff.images) {
		CHECK_FALSE(RAHSideEffects::contains_local_path(image));
	}
}
#else
TEST_CASE("[RAH] Side effects report no process observation off Windows") {
	CHECK_FALSE(RAHSideEffects::process_snapshot().observed);
	CHECK_FALSE(RAHSideEffects::process_diff(RAHSideEffects::process_snapshot(), RAHSideEffects::process_snapshot()).observed);
}
#endif

// ---- RAHActionBridge ----------------------------------------------------------------------------------------------

TEST_CASE("[RAH] Action bridge locators round-trip and refuse unknown keys and local paths") {
	Dictionary value = locator("Box/StampButton", "Button");
	value["text"] = "Stamp Note";
	RAHActionBridge::Locator parsed;
	REQUIRE(RAHActionBridge::Locator::from_dictionary(value, parsed).is_empty());
	CHECK(parsed.root == "dock:Generated");
	CHECK(parsed.has_text);
	CHECK(parsed.to_dictionary() == value);
	Dictionary unknown = value.duplicate();
	unknown["control"] = "x";
	CHECK(RAHActionBridge::is_error(RAHActionBridge::Locator::from_dictionary(unknown, parsed)));
	Dictionary no_class = value.duplicate();
	no_class.erase("class");
	CHECK(RAHActionBridge::is_error(RAHActionBridge::Locator::from_dictionary(no_class, parsed)));
	Dictionary host = value.duplicate();
	host["text"] = drive_path();
	CHECK(RAHActionBridge::is_error(RAHActionBridge::Locator::from_dictionary(host, parsed)));
	Dictionary implicit_path = value.duplicate();
	implicit_path.erase("path");
	REQUIRE(RAHActionBridge::Locator::from_dictionary(implicit_path, parsed).is_empty());
	CHECK(parsed.path == ".");
}

TEST_CASE("[RAH] Action bridge substitutes whole-value @arg tokens only") {
	Dictionary args;
	args["note"] = "hello";
	args["count"] = 3;
	Dictionary error;
	CHECK(RAHActionBridge::substitute_args("@arg:note", args, error) == Variant("hello"));
	CHECK(error.is_empty());
	Dictionary nested;
	nested["value"] = "@arg:count";
	nested["list"] = Array{ "@arg:note", "plain", 7 };
	const Dictionary substituted = RAHActionBridge::substitute_args(nested, args, error);
	CHECK(error.is_empty());
	CHECK(substituted["value"] == Variant(3));
	CHECK(Array(substituted["list"]) == Array{ "hello", "plain", 7 });
	for (const String &bad : { String("x @arg:note"), String("@arg:note!"), String("@arg:"), String("@arg:1note"), String("@arg:missing") }) {
		INFO(bad);
		error.clear();
		RAHActionBridge::substitute_args(bad, args, error);
		CHECK(RAHActionBridge::is_error(error));
	}
	error.clear();
	Dictionary keyed;
	keyed["@arg:note"] = 1;
	RAHActionBridge::substitute_args(keyed, args, error);
	CHECK(RAHActionBridge::is_error(error));
}

TEST_CASE("[SceneTree][RAH] Action bridge fingerprints follow text and drivable structure") {
	Button *a = memnew(Button);
	a->set_text("Stamp");
	Button *b = memnew(Button);
	b->set_text("Stamp");
	CHECK(RAHActionBridge::control_fingerprint(a) == RAHActionBridge::control_fingerprint(b));
	CHECK(RAHActionBridge::control_fingerprint(a).length() == 64);
	b->set_text("Stamp v2");
	CHECK(RAHActionBridge::control_fingerprint(a) != RAHActionBridge::control_fingerprint(b));
	CHECK(RAHActionBridge::control_fingerprint(nullptr).is_empty());
	CHECK(RAHActionBridge::drive_kind(a) == "press");
	memdelete(a);
	memdelete(b);

	const auto tree = [](bool p_extra) {
		VBoxContainer *root = memnew(VBoxContainer);
		Button *button = memnew(Button);
		button->set_name("StampButton");
		root->add_child(button);
		if (p_extra) {
			LineEdit *edit = memnew(LineEdit);
			edit->set_name("NoteInput");
			root->add_child(edit);
		}
		return root;
	};
	VBoxContainer *one = tree(false);
	VBoxContainer *two = tree(false);
	VBoxContainer *three = tree(true);
	CHECK(RAHActionBridge::root_fingerprint(one) == RAHActionBridge::root_fingerprint(two));
	CHECK(RAHActionBridge::root_fingerprint(one) != RAHActionBridge::root_fingerprint(three));
	CHECK(RAHActionBridge::root_fingerprint(nullptr).is_empty());
	memdelete(one);
	memdelete(two);
	memdelete(three);
}

TEST_CASE("[RAH] Adapter steps use the action bridge keys action and target") {
	Dictionary valid = press("StampButton");
	CHECK(RAHAdapters::validate_step(valid).is_empty());
	Dictionary set_step;
	set_step["action"] = "set";
	set_step["target"] = locator("NoteInput", "LineEdit");
	set_step["value"] = "@arg:note";
	set_step["submit"] = true;
	CHECK(RAHAdapters::validate_step(set_step).is_empty());
	Dictionary wait;
	wait["action"] = "wait";
	wait["frames"] = 5;
	CHECK(RAHAdapters::validate_step(wait).is_empty());
	Dictionary menu;
	menu["action"] = "menu";
	Dictionary tool_menu;
	tool_menu["root"] = "tool_menu";
	tool_menu["path"] = "Adapter Fixture Ping";
	tool_menu["class"] = "PopupMenu";
	menu["target"] = tool_menu;
	CHECK(RAHAdapters::validate_step(menu).is_empty());
	CHECK(RAHAdapters::step_keys().has("action"));
	CHECK(RAHAdapters::step_keys().has("target"));
	CHECK_FALSE(RAHAdapters::step_keys().has("kind"));
	CHECK_FALSE(RAHAdapters::step_keys().has("control"));

	Dictionary kind = valid.duplicate();
	kind.erase("action");
	kind["kind"] = "press";
	CHECK(RAHActionBridge::is_error(RAHAdapters::validate_step(kind)));
	Dictionary control = valid.duplicate();
	control.erase("target");
	control["control"] = locator("StampButton", "Button");
	CHECK(RAHActionBridge::is_error(RAHAdapters::validate_step(control)));
	Dictionary unknown_action = valid.duplicate();
	unknown_action["action"] = "click";
	CHECK(RAHActionBridge::is_error(RAHAdapters::validate_step(unknown_action)));
	Dictionary wait_target = wait.duplicate();
	wait_target["target"] = locator("StampButton", "Button");
	CHECK(RAHActionBridge::is_error(RAHAdapters::validate_step(wait_target)));
	Dictionary arg_locator = valid.duplicate();
	arg_locator["target"] = locator("@arg:button", "Button");
	CHECK(RAHActionBridge::is_error(RAHAdapters::validate_step(arg_locator)));
	Dictionary no_value = set_step.duplicate();
	no_value.erase("value");
	CHECK(RAHActionBridge::is_error(RAHAdapters::validate_step(no_value)));
	Dictionary slow = valid.duplicate();
	slow["timeout_s"] = 601;
	CHECK(RAHActionBridge::is_error(RAHAdapters::validate_step(slow)));
}

// ---- RAHAdapters: format ------------------------------------------------------------------------------------------

TEST_CASE("[RAH] Adapter config API 1 parses and writes strictly") {
	RAHAdapters::Config config;
	config.id = "generated";
	config.plugin_version = "1.0";
	config.addon_hash = String("x").sha256_text();
	config.ops.push_back(method_op());
	config.ops.push_back(button_op());
	const String text = RAHAdapters::write_config(config);
	RAHAdapters::Config parsed;
	REQUIRE(RAHAdapters::parse_config(text, parsed).is_empty());
	CHECK(parsed.id == "generated");
	CHECK(parsed.plugin_version == "1.0");
	REQUIRE(parsed.ops.size() == 2);
	CHECK(parsed.ops[0].key == "press"); // Sorted by key.
	const RAHAdapters::Op *write = parsed.find("write");
	REQUIRE(write != nullptr);
	CHECK(write->route == "method");
	CHECK(write->binding == "generated_write");
	CHECK(write->samples == Array{ "match", "drift" });
	CHECK(write->method_args["value"] == Variant("@arg:value"));
	CHECK(RAHAdapters::canonical_text(write->to_dictionary()) == RAHAdapters::canonical_text(method_op().to_dictionary()));
	CHECK(RAHAdapters::write_config(parsed) == text);

	const auto refused = [](const String &p_text) {
		RAHAdapters::Config ignored;
		return RAHActionBridge::is_error(RAHAdapters::parse_config(p_text, ignored));
	};
	CHECK(refused(text.replace("[rah]", "[rah]\ntypo=1")));
	CHECK(refused(text + "\n[extra]\nkey=1\n"));
	CHECK(refused(text.replace("ui_fingerprint=\"\"", "ui_fingerprint=\"\"\nunknown_key=true")));
	CHECK(refused(text.replace("api=1", "api=2")));
	CHECK(refused(text.replace("api=1", "api=4294967297")));
	CHECK(refused(text.replace("api=1", "api=\"1\"")));
	CHECK(refused(text.replace("api=1\n", "")));
	CHECK(refused(text.replace("Presses the stamp button.", "Reads " + drive_path())));
	CHECK(refused(text.replace("route=\"button\"", "route=\"sideways\"")));
	CHECK(refused(text.replace("binding=\"generated_write\"", "binding=\"\"")));
	CHECK(refused(text.replace("binding=\"generated_write\"", "binding=\"other_write\"")));
	CHECK(refused(text.replace("samples=[\"default\"]", "samples=[]")));
	CHECK(refused(text.replace("samples=[\"default\"]", "samples=[\"default\", \"default\"]")));
	CHECK(refused(text.replace("arg_kinds={\n\"note\": \"plain\"\n}", "arg_kinds={\n\"note\": \"anything\"\n}")));
	CHECK(refused(text.replace("timeout_s=60", "timeout_s=601")));
	CHECK(RAHAdapters::parse_config(text.replace("api=1", "api=2"), parsed)["details"].operator Dictionary()["code"] == Variant("unsupported"));

	RAHAdapters::Op reason = method_op();
	reason.equivalence_ignore["editor_history"] = " ";
	CHECK(RAHActionBridge::is_error(RAHAdapters::validate_op(reason, "generated")));
	RAHAdapters::Op unknown_ignore = method_op();
	unknown_ignore.equivalence_ignore["files"] = "never";
	CHECK(RAHActionBridge::is_error(RAHAdapters::validate_op(unknown_ignore, "generated")));
	RAHAdapters::Op bad_args = method_op();
	bad_args.method_args["value"] = "@arg:missing";
	CHECK(RAHActionBridge::is_error(RAHAdapters::validate_op(bad_args, "generated")));
	RAHAdapters::Op reserved = button_op();
	Dictionary save_input;
	save_input["type"] = "boolean";
	reserved.inputs["save"] = save_input;
	CHECK(RAHActionBridge::is_error(RAHAdapters::validate_op(reserved, "generated")));
	RAHAdapters::Op requirement = button_op();
	requirement.declared_requires = Array{ "teleport" };
	CHECK(RAHActionBridge::is_error(RAHAdapters::validate_op(requirement, "generated")));
}

TEST_CASE("[RAH] Adapter recordings parse strictly and refuse local paths") {
	Dictionary args;
	args["note"] = "hi";
	const Dictionary valid = recording("press", "default", args);
	const String text = RAHAdapters::write_recording(valid);
	Dictionary parsed;
	REQUIRE(RAHAdapters::parse_recording(text, parsed, "generated", "press", "default").is_empty());
	CHECK(RAHAdapters::canonical_text(parsed) == RAHAdapters::canonical_text(valid));
	CHECK(RAHActionBridge::is_error(RAHAdapters::parse_recording(text, parsed, "generated", "write", "default")));
	CHECK(RAHActionBridge::is_error(RAHAdapters::parse_recording("[1, 2]", parsed)));

	const auto refused = [&](const String &p_key, const Variant &p_value) {
		Dictionary copy = valid.duplicate(true);
		copy[p_key] = p_value;
		return RAHActionBridge::is_error(RAHAdapters::validate_recording(copy, "generated", "press", "default"));
	};
	CHECK(refused("unknown", 1));
	CHECK(refused("format", "rah.adapter.other"));
	CHECK(refused("rah_api", 2));
	CHECK(refused("rah_api", int64_t(4294967297LL)));
	CHECK(refused("args", "not an object"));
	CHECK(refused("steps", Array{ Dictionary() }));
	Dictionary kind_step;
	kind_step["kind"] = "press";
	kind_step["control"] = locator("StampButton", "Button");
	CHECK(refused("steps", Array{ kind_step }));
	Dictionary bad_fixture;
	bad_fixture["path"] = "res://input.txt";
	bad_fixture["blob"] = "abc";
	CHECK(refused("fixtures", Array{ bad_fixture }));
	bad_fixture["blob"] = String("x").sha256_text();
	bad_fixture["path"] = "user://input.txt";
	CHECK(refused("fixtures", Array{ bad_fixture }));
	Dictionary handler;
	handler["class"] = "ConfirmationDialog";
	handler["confirm"] = true;
	CHECK(refused("dialogs", Array{ handler }));
	Dictionary state;
	state["camera"] = 1;
	CHECK(refused("editor_state", state));
	Dictionary local;
	local["note"] = home_path();
	CHECK(refused("args", local));
	CHECK_FALSE(refused("method", Variant()));
}

// ---- RAHAdapters: equivalence and routing -------------------------------------------------------------------------

TEST_CASE("[RAH] Adapter equivalence routes equal samples to the method and undo differences to the button") {
	RAHAdapters::Op op = method_op();
	op.equivalence_ignore.clear();
	const Dictionary written = files(Array{ file_entry("res://stamped.txt", String("v1:hi").sha256_text()) });
	Dictionary comparison = RAHAdapters::compare_outcomes(op, side(outcome(written)), side(outcome(written)), Dictionary(), false);
	CHECK(bool(comparison["equivalent"]));
	CHECK(RAHAdapters::decide_route(op, Array{ comparison }) == "method");

	// The button records an undo action, the method does not.
	Dictionary history;
	Dictionary scene;
	scene["added"] = Array{ "Adapter Fixture Rename" };
	scene["count"] = 1;
	scene["unsaved"] = false;
	history["res://main.tscn"] = scene;
	Dictionary undo = RAHAdapters::compare_outcomes(op, side(outcome(written, history)), side(outcome(written)), Dictionary(), false);
	CHECK_FALSE(bool(undo["equivalent"]));
	CHECK(has_entry(undo["differences"], "kind", "editor_history"));
	CHECK(RAHAdapters::decide_route(op, Array{ comparison, undo }) == "button");
	// A difference listed with a reason does not block the method route; verification still sees it.
	op.equivalence_ignore["editor_history"] = "the method saves without an undo action";
	undo = RAHAdapters::compare_outcomes(op, side(outcome(written, history)), side(outcome(written)), Dictionary(), false);
	CHECK(bool(undo["equivalent"]));
	CHECK(RAHAdapters::decide_route(op, Array{ undo }) == "method");
	CHECK_FALSE(bool(RAHAdapters::compare_outcomes(op, side(outcome(written, history)), side(outcome(written)), Dictionary(), true)["equivalent"]));
	// Policy and binding decide too.
	op.route_policy = "button";
	CHECK(RAHAdapters::decide_route(op, Array{ comparison }) == "button");
	op.route_policy = "auto";
	op.binding = "";
	CHECK(RAHAdapters::decide_route(op, Array{ comparison }) == "button");
	CHECK(RAHAdapters::decide_route(method_op(), Array()) == "button");

	// Text resources compare normalized unless a compare glob says otherwise.
	const Dictionary scene_a = files(Array(), Array{ file_entry("res://main.tscn", "raw-a", "normal") });
	const Dictionary scene_b = files(Array(), Array{ file_entry("res://main.tscn", "raw-b", "normal") });
	RAHAdapters::Op text = method_op();
	CHECK(RAHAdapters::compare_mode(text, "res://main.tscn") == "normalized");
	CHECK(RAHAdapters::compare_mode(text, "res://data.bin") == "bytes");
	CHECK(bool(RAHAdapters::compare_outcomes(text, side(outcome(scene_a)), side(outcome(scene_b)), Dictionary(), false)["equivalent"]));
	text.compare["*.tscn"] = "bytes";
	CHECK(RAHAdapters::compare_mode(text, "res://main.tscn") == "bytes");
	CHECK_FALSE(bool(RAHAdapters::compare_outcomes(text, side(outcome(scene_a)), side(outcome(scene_b)), Dictionary(), false)["equivalent"]));
	text.compare["*.tscn"] = "ignore";
	CHECK(bool(RAHAdapters::compare_outcomes(text, side(outcome(scene_a)), side(outcome(files(Array()))), Dictionary(), false)["equivalent"]));
	// A file only one side wrote always differs.
	CHECK_FALSE(bool(RAHAdapters::compare_outcomes(method_op(), side(outcome(written)), side(outcome(files(Array()))), Dictionary(), false)["equivalent"]));

	// Side effects: M <= B U noise.
	Dictionary method_effects;
	method_effects["user"] = section(Array{ change("user://extra.txt", "h") });
	Dictionary button_effects;
	button_effects["user"] = section(Array());
	CHECK_FALSE(bool(RAHAdapters::compare_outcomes(method_op(), side(outcome(written), button_effects), side(outcome(written), method_effects), Dictionary(), false)["equivalent"]));
	Dictionary noise;
	noise["user"] = section(Array{ change("user://extra.txt", "h") });
	CHECK(bool(RAHAdapters::compare_outcomes(method_op(), side(outcome(written), button_effects), side(outcome(written), method_effects), noise, false)["equivalent"]));
	Dictionary process;
	process["started"] = 1;
	Dictionary spawning;
	spawning["process"] = process;
	CHECK_FALSE(bool(RAHAdapters::compare_outcomes(method_op(), side(outcome(written)), side(outcome(written), spawning), Dictionary(), false)["equivalent"]));
	CHECK(bool(RAHAdapters::compare_outcomes(method_op(), side(outcome(written), spawning), side(outcome(written), spawning), Dictionary(), false)["equivalent"]));

	// Verification compares the dialogs exactly.
	Dictionary dialog;
	dialog["class"] = "ConfirmationDialog";
	dialog["title"] = "Confirm Rename";
	dialog["handler"] = 0;
	const Dictionary verified = RAHAdapters::compare_outcomes(method_op(), side(outcome(written, Dictionary(), Array{ dialog })), side(outcome(written)), Dictionary(), true);
	CHECK_FALSE(bool(verified["equivalent"]));
	CHECK(has_entry(verified["differences"], "kind", "dialogs"));
}

TEST_CASE("[RAH] Adapter arguments validate inputs and argument kinds") {
	RAHAdapters::Op op = button_op();
	Dictionary scene;
	scene["type"] = "string";
	op.inputs["scene"] = scene;
	op.arg_kinds["scene"] = "scene_path";
	Dictionary args;
	args["note"] = "hi";
	args["scene"] = "res://main.tscn";
	CHECK(RAHAdapters::validate_arguments(op, args).is_empty());
	args["scene"] = "res://main.gd";
	CHECK(RAHActionBridge::is_error(RAHAdapters::validate_arguments(op, args)));
	args["scene"] = "user://main.tscn";
	CHECK(RAHActionBridge::is_error(RAHAdapters::validate_arguments(op, args)));
	args["scene"] = "res://main.tscn";
	args["note"] = 5;
	CHECK(RAHActionBridge::is_error(RAHAdapters::validate_arguments(op, args)));
	args["note"] = users_path();
	CHECK(RAHActionBridge::is_error(RAHAdapters::validate_arguments(op, args)));
	args["note"] = "hi";
	args["extra"] = true;
	CHECK(RAHActionBridge::is_error(RAHAdapters::validate_arguments(op, args)));
	const Dictionary schema = RAHAdapters::input_schema(op);
	CHECK_FALSE(bool(schema["additionalProperties"]));
	CHECK(Dictionary(schema["properties"]).has("save"));
	CHECK(Dictionary(Dictionary(schema["properties"])["save"])["default"] == Variant(true));
	CHECK(Array(schema["required"]) == Array{ "note", "scene" });
	CHECK(RAHAdapters::canonical_text(1.0) == "1");
}

// ---- RAHAdapters: tools, gating, verification state and D18 --------------------------------------------------------

TEST_CASE("[RAH] Adapter core tools are sandbox-only with strict schemas") {
	const Array descriptors = RAHAdapters::tool_descriptors();
	REQUIRE(descriptors.size() == 4);
	Array names;
	for (const Variant &item : descriptors) {
		const Dictionary descriptor = item;
		names.push_back(descriptor["name"]);
		INFO(String(descriptor["name"]));
		CHECK(Array(descriptor["contexts"]) == Array{ "data", "gpu" });
		CHECK_FALSE(bool(Dictionary(descriptor["input_schema"])["additionalProperties"]));
		CHECK(Array(Dictionary(descriptor["input_schema"])["required"]).has("addon"));
	}
	CHECK(names == Array{ "addons_adapter_draft", "addons_adapter_record", "addons_adapter_save", "addons_adapter_verify" });
	RAHRegistry registry;
	RAHCoreTools core;
	core.register_tools(&registry);
	for (const String &name : { "addons_adapter_draft", "addons_adapter_record", "addons_adapter_save", "addons_adapter_verify" }) {
		INFO(name);
		REQUIRE(registry.has_tool(name));
		const Dictionary descriptor = registry.get_tool_descriptor(name);
		CHECK(Array(descriptor["contexts"]) == Array{ "data", "gpu" });
		CHECK_FALSE(Array(descriptor["contexts"]).has("live"));
		CHECK(bool(Dictionary(descriptor["annotations"])["readOnlyHint"]) == (name != String("addons_adapter_save")));
		CHECK(bool(descriptor.get("long_running", false)) == (name == String("addons_adapter_record") || name == String("addons_adapter_verify")));
		CHECK(RAHLive::policy(name, true).kind == RAHLive::REFUSED);
	}
	CHECK(RAHLive::policy("addons_adapter_save", true).reason == "files");
	CHECK(RAHLive::policy("addons_adapter_record", true).reason == "project_code");
	CHECK(RAHLive::policy("generated_press", false).reason == "addon");
	const Dictionary record_schema = registry.get_tool_descriptor("addons_adapter_record")["input_schema"];
	CHECK(Array(record_schema["required"]) == Array{ "addon", "op", "steps", "samples" });
	Dictionary args;
	args["addon"] = "generated";
	args["op"] = "stamp";
	args["steps"] = Array();
	args["samples"] = Array();
	args["unknown"] = 1;
	CHECK_FALSE(RAHRegistry::validate_value(args, record_schema, "").is_empty());
	CHECK(int(registry.call_tool("host_info", Dictionary())["result"].operator Dictionary()["adapter_api"]) == 1);
}

TEST_CASE("[RAH] Adapter ops gate their tools until verified, report mismatches and recommend re-recording") {
	TestRAHGeneratedTools::Fixture fixture;
	if (!GDScriptLanguage::get_singleton()->get_global_map().has("FileAccess")) {
		Ref<GDScriptNativeClass> type = memnew(GDScriptNativeClass("FileAccess"));
		GDScriptLanguage::get_singleton()->add_global_constant("FileAccess", type);
	}
	RAHAdapters *adapters = RAHAdaptersTestAccess::adapters(fixture.registry);
	REQUIRE(adapters != nullptr);
	RAHAdaptersTestAccess::set_state_dir(*adapters, fixture.workspace.state());
	write_project_adapter();
	fixture.configure(TestRAHGeneratedTools::entry("write", "RAHGeneratedFixture", "write", "", "annotations={\"readOnlyHint\":false}\n") +
			TestRAHGeneratedTools::entry("press", "RAHGeneratedFixture", "add"));
	RAHAdaptersTestAccess::scan(*adapters);
	CHECK(RAHAdaptersTestAccess::state(*adapters, "generated/write") == "unverified");
	CHECK(String(RAHAdaptersTestAccess::diff(*adapters, "generated/write")["reason"]) == "never_verified");
	CHECK(RAHAdaptersTestAccess::recordings(*adapters, "generated/write") == 2);
	CHECK(RAHAdaptersTestAccess::recordings(*adapters, "generated/press") == 1);
	CHECK(RAHAdaptersTestAccess::source(*adapters, "generated/press") == "project");

	// Enabling starts background verification; without the launcher's replay sandbox there is none to start.
	const Dictionary enabled = fixture.registry.set_addons_enabled(Array{ "generated" }, true);
	REQUIRE(enabled.has("adapter_jobs"));
	const Array jobs = enabled["adapter_jobs"];
	CHECK(jobs.size() == 2);
	CHECK(has_entry(jobs, "reason", "replay_unavailable"));

	// The button-route op replaces the generated tool of the same key with a native adapter tool.
	REQUIRE(fixture.registry.has_tool("generated_press"));
	const Dictionary press_descriptor = fixture.registry.get_tool_descriptor("generated_press");
	CHECK(Array(press_descriptor["contexts"]) == Array{ "data" });
	CHECK(Dictionary(Dictionary(press_descriptor["input_schema"])["properties"]).has("save"));
	CHECK(Dictionary(Dictionary(press_descriptor["input_schema"])["properties"]).has("note"));
	CHECK_FALSE(Dictionary(Dictionary(press_descriptor["input_schema"])["properties"]).has("a"));
	CHECK_FALSE(bool(Dictionary(press_descriptor["annotations"])["readOnlyHint"]));
	REQUIRE(fixture.registry.has_tool("generated_write"));
	const Dictionary group = fixture.registry.get_addon_groups()[0];
	CHECK(Array(group["replaced_by_adapter"]) == Array{ "generated_press" });
	CHECK_FALSE(Array(group["generated"]).has("generated_press"));
	const Dictionary adapter_info = group["adapters"];
	CHECK(adapter_info["source"] == Variant("project"));
	CHECK(Array(adapter_info["ops"]).size() == 2);
	bool meta_found = false;
	for (const Variant &item : fixture.registry.get_mcp_tool_list()) {
		const Dictionary tool = item;
		if (tool["name"] == Variant("generated_write")) {
			const Dictionary meta = tool["_meta"];
			meta_found = meta.has("rah/adapter") && meta.has("rah/verified_differences");
		}
	}
	CHECK(meta_found);

	// Unverified: refused before dispatch, with a one-time notice.
	Dictionary args;
	args["value"] = 3;
	Dictionary output = fixture.registry.call_tool("generated_write", args);
	CHECK_FALSE(bool(output["ok"]));
	CHECK(code_of(output) == "adapter_unverified");
	CHECK(has_entry(output.get("notices", Array()), "kind", "adapter_reverify"));
	CHECK_FALSE(FileAccess::exists("res://generated.txt"));
	Dictionary note;
	note["note"] = "hi";
	CHECK(code_of(fixture.registry.call_tool("generated_press", note)) == "adapter_unverified");

	// Verified: the bound method runs; a call matching a sample's arguments and inputs is checked against it.
	RAHAdaptersTestAccess::set_state(*adapters, "generated/write", "verified");
	output = fixture.registry.call_tool("generated_write", args);
	CHECK(bool(output["ok"]));
	CHECK(FileAccess::get_file_as_string("res://generated.txt") == "3");
	CHECK_FALSE(has_entry(output.get("recommendations", Array()), "action", "rerecord"));
	CHECK(RAHAdaptersTestAccess::state(*adapters, "generated/write") == "verified");
	args["value"] = 4;
	output = fixture.registry.call_tool("generated_write", args);
	CHECK(bool(output["ok"]));
	const Array recommendations = output.get("recommendations", Array());
	REQUIRE(has_entry(recommendations, "action", "rerecord"));
	CHECK(has_entry(recommendations, "kind", "verified_adapter"));
	CHECK(RAHAdaptersTestAccess::state(*adapters, "generated/write") == "mismatch");
	// Mismatch: disabled, with a bounded diff.
	output = fixture.registry.call_tool("generated_write", args);
	CHECK(code_of(output) == "adapter_mismatch");
	CHECK(String(Dictionary(Dictionary(output["details"])["diff"])["reason"]) == "call_time");

	// A version bump changes the fingerprint: unverified again, and the tool is disabled at once.
	RAHAdaptersTestAccess::set_state(*adapters, "generated/write", "verified");
	const String fingerprint = RAHAdaptersTestAccess::fingerprint(*adapters, "generated/write");
	CHECK(fingerprint.length() == 64);
	fixture.workspace.write("res://addons/generated/plugin.cfg", "[plugin]\nname=\"Generated fixture\"\nversion=\"2.0\"\n");
	RAHAdaptersTestAccess::scan(*adapters);
	CHECK(RAHAdaptersTestAccess::fingerprint(*adapters, "generated/write") != fingerprint);
	CHECK(RAHAdaptersTestAccess::state(*adapters, "generated/write") == "unverified");
	const Dictionary drift = RAHAdaptersTestAccess::diff(*adapters, "generated/write");
	CHECK(String(drift["reason"]) == "fingerprint_changed");
	CHECK(Array(drift["pins"]).has("plugin_version"));
	CHECK(String(drift["replay"]) == "replay_unavailable");
	args["value"] = 3;
	CHECK(code_of(fixture.registry.call_tool("generated_write", args)) == "adapter_unverified");

	// Recording and verification need the launcher's replay sandbox; invalid steps are refused before that.
	Dictionary verify_args;
	verify_args["addon"] = "generated";
	CHECK(code_of(adapters->verify(verify_args, "job-test")) == "replay_unavailable");
	Dictionary record_args;
	record_args["addon"] = "generated";
	record_args["op"] = "stamp";
	Dictionary kind_step;
	kind_step["kind"] = "press";
	kind_step["target"] = locator("StampButton", "Button");
	record_args["steps"] = Array{ kind_step };
	Dictionary sample;
	sample["name"] = "default";
	record_args["samples"] = Array{ sample };
	CHECK(code_of(adapters->record(record_args, "job-test")) == "bad_argument");
	record_args["steps"] = Array{ press("StampButton") };
	CHECK(code_of(adapters->record(record_args, "job-test")) == "replay_unavailable");
	Dictionary unknown;
	unknown["addon"] = "missing";
	CHECK(code_of(adapters->verify(unknown, "job-test")) == "not_found");
}

TEST_CASE("[RAH] Adapters prefer shipped ops, persist verification, mark hung calls and save staged recordings") {
	TestRAHGeneratedTools::Fixture fixture;
	write_project_adapter();
	write_project_adapter("res://addons/generated/rah_adapter");
	fixture.configure(TestRAHGeneratedTools::entry("write", "RAHGeneratedFixture", "write", "", "annotations={\"readOnlyHint\":false}\n"));
	RAHAdapters *adapters = RAHAdaptersTestAccess::adapters(fixture.registry);
	REQUIRE(adapters != nullptr);
	RAHAdaptersTestAccess::set_state_dir(*adapters, fixture.workspace.state());
	RAHAdaptersTestAccess::scan(*adapters);
	CHECK(RAHAdaptersTestAccess::source(*adapters, "generated/press") == "shipped");
	CHECK(RAHAdaptersTestAccess::source(*adapters, "generated/write") == "shipped");
	const Dictionary info = adapters->group_info("generated");
	CHECK(info["source"] == Variant("both"));
	CHECK(Array(info["shadowed"]).has("press"));
	CHECK(Array(info["shadowed"]).has("write"));

	// Verification state lives in <state>/adapters/, never in the project, and survives a restart of the sandbox.
	RAHAdaptersTestAccess::set_state(*adapters, "generated/press", "verified");
	CHECK(FileAccess::exists(fixture.workspace.state().path_join("adapters/verification.json")));
	CHECK_FALSE(DirAccess::dir_exists_absolute("res://rah/adapters/generated/state"));
	Dictionary marker;
	marker["tool"] = "generated_press";
	marker["addon"] = "generated";
	marker["op"] = "press";
	REQUIRE(RAHAdapters::write_json_atomic(fixture.workspace.state().path_join("adapters/inflight.json"), marker));
	{
		RAHAdapters restarted(&fixture.registry);
		RAHAdaptersTestAccess::set_state_dir(restarted, fixture.workspace.state());
		restarted.scan(true);
		// The interrupted call supersedes its cached verification before the marker is removed.
		CHECK(RAHAdaptersTestAccess::state(restarted, "generated/press") == "hung");
		CHECK(has_entry(restarted.take_notices(), "kind", "adapter_hung"));
		CHECK_FALSE(FileAccess::exists(fixture.workspace.state().path_join("adapters/inflight.json")));
		CHECK(RAHAdaptersTestAccess::state(restarted, "generated/write") == "unverified");
	}
	{
		RAHAdapters restarted(&fixture.registry);
		RAHAdaptersTestAccess::set_state_dir(restarted, fixture.workspace.state());
		restarted.scan(true);
		CHECK(RAHAdaptersTestAccess::state(restarted, "generated/press") == "hung");
		CHECK(RAHAdaptersTestAccess::diff(restarted, "generated/press")["reason"] == Variant("interrupted_call"));
		CHECK_FALSE(has_entry(restarted.take_notices(), "kind", "adapter_hung"));
		RAHAdaptersTestAccess::set_state(restarted, "generated/press", "verified");
	}
	{
		RAHAdapters restarted(&fixture.registry);
		RAHAdaptersTestAccess::set_state_dir(restarted, fixture.workspace.state());
		restarted.scan(true);
		CHECK(RAHAdaptersTestAccess::state(restarted, "generated/press") == "verified");
		// A timeout reported by a completed replay has no in-flight marker.
		RAHAdaptersTestAccess::set_state(restarted, "generated/press", "hung", Dictionary(), true);
		const Array notices = restarted.take_notices();
		REQUIRE(notices.size() == 1);
		CHECK(String(Dictionary(notices[0])["message"]).contains("addons_adapter_verify"));
	}
	{
		RAHAdapters restarted(&fixture.registry);
		RAHAdaptersTestAccess::set_state_dir(restarted, fixture.workspace.state());
		restarted.scan(true);
		CHECK(RAHAdaptersTestAccess::state(restarted, "generated/press") == "hung");
	}

	// Save validates a staged recording and writes the API 1 layout.
	RAHAdapters::Op stamp = button_op("stamp");
	Dictionary args;
	args["note"] = "hi";
	Dictionary staged;
	staged["format"] = RAHAdapters::STAGING_FORMAT;
	staged["addon"] = "generated";
	staged["op"] = stamp.to_dictionary();
	const String blob = String("hello").sha256_text();
	Dictionary fixture_file;
	fixture_file["path"] = "res://input.txt";
	fixture_file["blob"] = blob;
	staged["recordings"] = Array{ recording("stamp", "default", args, Array{ fixture_file }) };
	Dictionary blobs;
	blobs[blob] = CryptoCore::b64_encode_str((const uint8_t *)"hello", 5);
	staged["blobs"] = blobs;
	// The pins of what the recording replayed: save marks the op verified only while all of them still hold.
	staged["plugin_version"] = "";
	staged["addon_hash"] = RAHAdaptersTestAccess::addon_hash("res://addons/generated");
	staged["binding_pin"] = "";
	staged["binding_descriptor"] = "";
	REQUIRE(RAHAdapters::write_json_atomic(fixture.workspace.state().path_join("adapters/staging/stg-0a1b.json"), staged));
	Dictionary save_args;
	save_args["addon"] = "generated";
	save_args["staging"] = "stg-0a1b";
	Dictionary saved = adapters->save(save_args);
	REQUIRE_FALSE(RAHActionBridge::is_error(saved));
	CHECK(bool(saved["written"]));
	CHECK(saved["state"] == Variant("verified"));
	CHECK(saved["tool"] == Variant("generated_stamp"));
	CHECK(FileAccess::exists("res://rah/adapters/generated/stamp/default.json"));
	CHECK(FileAccess::exists("res://rah/adapters/generated/blobs/" + blob));
	CHECK(FileAccess::exists("res://rah/adapters/generated/.gdignore"));
	RAHAdapters::Config config;
	REQUIRE(RAHAdapters::parse_config(FileAccess::get_file_as_string("res://rah/adapters/generated/adapter.cfg"), config).is_empty());
	CHECK(config.find("stamp") != nullptr);
	CHECK(config.redot.length() > 1);
	CHECK(config.addon_hash.length() == 64);
	CHECK(fixture.registry.has_tool("generated_stamp"));
	CHECK(code_of(adapters->save(save_args)) == "exists");
	save_args["replace"] = true;
	CHECK_FALSE(RAHActionBridge::is_error(adapters->save(save_args)));
	save_args["staging"] = "stg-zz";
	CHECK(code_of(adapters->save(save_args)) == "bad_argument");
	save_args["staging"] = "stg-0a1c";
	CHECK(code_of(adapters->save(save_args)) == "not_found");

	// Path hygiene: a staged recording with a host path is never written.
	Dictionary leaking = staged.duplicate(true);
	Dictionary leaking_op = leaking["op"];
	leaking_op["description"] = "Writes to " + unc_path();
	REQUIRE(RAHAdapters::write_json_atomic(fixture.workspace.state().path_join("adapters/staging/stg-0a1c.json"), leaking));
	CHECK(code_of(adapters->save(save_args)) == "local_path");

	// A blob whose decoded bytes hold a host path is refused before anything is written, though its base64 text hides it.
	Dictionary hidden = staged.duplicate(true);
	const Vector<uint8_t> host_bytes = utf8_bytes("see " + drive_path());
	Dictionary hidden_blobs;
	unsigned char digest[32];
	CryptoCore::sha256(host_bytes.ptr(), host_bytes.size(), digest);
	const String hidden_blob = String::hex_encode_buffer(digest, 32);
	hidden_blobs[hidden_blob] = CryptoCore::b64_encode_str(host_bytes.ptr(), host_bytes.size());
	hidden["blobs"] = hidden_blobs;
	Dictionary hidden_fixture;
	hidden_fixture["path"] = "res://input.txt";
	hidden_fixture["blob"] = hidden_blob;
	hidden["recordings"] = Array{ recording("stamp", "default", args, Array{ hidden_fixture }) };
	CHECK_FALSE(RAHAdapters::canonical_text(hidden).contains(drive_path()));
	REQUIRE(RAHAdapters::write_json_atomic(fixture.workspace.state().path_join("adapters/staging/stg-0a1d.json"), hidden));
	save_args["staging"] = "stg-0a1d";
	CHECK(code_of(adapters->save(save_args)) == "local_path");
	CHECK_FALSE(FileAccess::exists("res://rah/adapters/generated/blobs/" + hidden_blob));

	// Pins that no longer hold (the add-on changed since the recording): saved, but left unverified.
	Dictionary drifted = staged.duplicate(true);
	drifted["addon_hash"] = String("another add-on").sha256_text();
	REQUIRE(RAHAdapters::write_json_atomic(fixture.workspace.state().path_join("adapters/staging/stg-0a1e.json"), drifted));
	save_args["staging"] = "stg-0a1e";
	save_args["replace"] = true;
	const Dictionary drifted_save = adapters->save(save_args);
	REQUIRE_FALSE(RAHActionBridge::is_error(drifted_save));
	CHECK(drifted_save["state"] == Variant("unverified"));
}

// ---- Review fixes: strict formats, path hygiene, dialogs, call-time checks, hints, method evidence, private lines --

TEST_CASE("[RAH] Adapter formats refuse a non-integer api and non-array containers") {
	RAHAdapters::Config config;
	config.id = "generated";
	config.ops.push_back(button_op());
	const String text = RAHAdapters::write_config(config);
	RAHAdapters::Config parsed;
	REQUIRE(RAHAdapters::parse_config(text, parsed).is_empty());
	for (const String &api : { String("api=1.0"), String("api=true"), String("api=\"1\""), String("api=[1]") }) {
		INFO(api);
		CHECK(code_of(RAHAdapters::parse_config(text.replace("api=1", api), parsed)) == "unsupported");
	}

	Dictionary args;
	args["note"] = "hi";
	const Dictionary valid = recording("press", "default", args);
	REQUIRE(RAHAdapters::validate_recording(valid, "generated", "press", "default").is_empty());
	for (const char *key : { "dialogs", "fixtures", "steps" }) {
		INFO(key);
		Dictionary copy = valid.duplicate(true);
		copy[key] = "not an array";
		CHECK(RAHActionBridge::is_error(RAHAdapters::validate_recording(copy, "generated", "press", "default")));
		copy[key] = Dictionary();
		CHECK(RAHActionBridge::is_error(RAHAdapters::validate_recording(copy, "generated", "press", "default")));
	}
	for (const Variant &api : { Variant("1"), Variant(true), Variant(2) }) {
		Dictionary copy = valid.duplicate(true);
		copy["rah_api"] = api;
		CHECK(RAHActionBridge::is_error(RAHAdapters::validate_recording(copy, "generated", "press", "default")));
	}

	// addons_adapter_record never reads a wrong container as an empty one.
	RAHRegistry registry;
	RAHAdapters adapters(&registry);
	Dictionary plan;
	plan["addon"] = "generated";
	plan["op"] = "stamp";
	plan["steps"] = Array{ press("StampButton") };
	Dictionary sample;
	sample["name"] = "default";
	plan["samples"] = Array{ sample };
	CHECK(RAHAdaptersTestAccess::record_plan(adapters, plan).is_empty());
	for (const char *key : { "steps", "samples", "dialogs" }) {
		INFO(key);
		Dictionary copy = plan.duplicate(true);
		copy[key] = "not an array";
		CHECK(code_of(RAHAdaptersTestAccess::record_plan(adapters, copy)) == "bad_argument");
	}
	Dictionary bad_fixtures = plan.duplicate(true);
	Dictionary fixtures_sample = sample.duplicate();
	fixtures_sample["fixtures"] = "res://input.txt";
	bad_fixtures["samples"] = Array{ fixtures_sample };
	CHECK(code_of(RAHAdaptersTestAccess::record_plan(adapters, bad_fixtures)) == "bad_argument");
	Dictionary bad_state = plan.duplicate(true);
	bad_state["editor_state"] = Array();
	CHECK(code_of(RAHAdaptersTestAccess::record_plan(adapters, bad_state)) == "bad_argument");
}

TEST_CASE("[RAH] Adapter fixtures refuse a local path hidden in decoded bytes") {
	CHECK(RAHSideEffects::bytes_contain_local_path(utf8_bytes("see " + drive_path())));
	CHECK(RAHSideEffects::bytes_contain_local_path(utf16le_bytes("see " + users_path())));
	CHECK(RAHSideEffects::bytes_contain_local_path(utf16le_bytes("see " + home_path(), 1))); // The odd alignment.
	CHECK_FALSE(RAHSideEffects::bytes_contain_local_path(utf8_bytes("res://addons/fixture/plugin.gd")));
	CHECK_FALSE(RAHSideEffects::bytes_contain_local_path(utf16le_bytes("user://save.dat")));
	CHECK_FALSE(RAHSideEffects::bytes_contain_local_path(Vector<uint8_t>()));

	RAHRegistry registry;
	RAHAdapters adapters(&registry);
	Dictionary plan;
	plan["addon"] = "generated";
	plan["op"] = "stamp";
	plan["steps"] = Array{ press("StampButton") };
	const Vector<uint8_t> hidden = utf16le_bytes("config " + unc_path());
	Dictionary fixture;
	fixture["path"] = "res://input.bin";
	fixture["base64"] = CryptoCore::b64_encode_str(hidden.ptr(), hidden.size());
	CHECK_FALSE(RAHSideEffects::contains_local_path(fixture["base64"]));
	Dictionary sample;
	sample["name"] = "default";
	sample["fixtures"] = Array{ fixture };
	plan["samples"] = Array{ sample };
	CHECK(code_of(RAHAdaptersTestAccess::record_plan(adapters, plan)) == "local_path");
	Dictionary clean = fixture.duplicate();
	const Vector<uint8_t> plain = utf8_bytes("plain bytes");
	clean["base64"] = CryptoCore::b64_encode_str(plain.ptr(), plain.size());
	sample["fixtures"] = Array{ clean };
	plan["samples"] = Array{ sample };
	CHECK(RAHAdaptersTestAccess::record_plan(adapters, plan).is_empty());
}

TEST_CASE("[RAH] Adapter dialog handlers keep fields inside the dialog and stock pickers to file dialogs") {
	CHECK(RAHActionBridge::dialog_field_path_valid("Box/NameEdit"));
	CHECK(RAHActionBridge::dialog_field_path_valid("%NameEdit"));
	for (const String &path : { String(), String("../Other"), String("Box/../../Root"), String("/root"), String("/root/EditorNode"), String("Box:text"), String("@arg:field"), String("Box\\Name") }) {
		INFO(path);
		CHECK_FALSE(RAHActionBridge::dialog_field_path_valid(path));
	}
	CHECK(RAHActionBridge::file_dialog_value_valid("res://data/item.tres"));
	CHECK(RAHActionBridge::file_dialog_value_valid("user://save.cfg"));
	CHECK(RAHActionBridge::file_dialog_value_valid("item.tres"));
	for (const Variant &value : { Variant("../item.tres"), Variant("res://../item.tres"), Variant(drive_path()), Variant("data/item.tres"), Variant("c:item.tres"), Variant(""), Variant(5) }) {
		INFO(String(value));
		CHECK_FALSE(RAHActionBridge::file_dialog_value_valid(value));
	}

	Dictionary args;
	args["note"] = "hi";
	const Dictionary valid = recording("press", "default", args);
	const auto handler_refused = [&](const Dictionary &p_handler) {
		Dictionary copy = valid.duplicate(true);
		copy["dialogs"] = Array{ p_handler };
		return RAHActionBridge::is_error(RAHAdapters::validate_recording(copy, "generated", "press", "default"));
	};
	Dictionary field;
	field["path"] = "Box/NameEdit";
	field["value"] = "x";
	Dictionary handler;
	handler["class"] = "ConfirmationDialog";
	handler["fields"] = Array{ field };
	CHECK_FALSE(handler_refused(handler));
	for (const String &path : { String("../Other"), String("/root"), String("Box/../../EditorNode") }) {
		INFO(path);
		Dictionary escaping = field.duplicate();
		escaping["path"] = path;
		Dictionary copy = handler.duplicate(true);
		copy["fields"] = Array{ escaping };
		CHECK(handler_refused(copy));
	}
	Dictionary unknown_key = handler.duplicate(true);
	Dictionary extra_field = field.duplicate();
	extra_field["submit"] = true;
	unknown_key["fields"] = Array{ extra_field };
	CHECK(handler_refused(unknown_key));
	Dictionary fields_text = handler.duplicate(true);
	fields_text["fields"] = "Box/NameEdit";
	CHECK(handler_refused(fields_text));
	// A file dialog's text field takes a project path or a bare name, never a host path.
	Dictionary file_handler;
	file_handler["class"] = "FileDialog";
	file_handler["owner"] = "stock_picker";
	file_handler["path"] = "res://data/item.tres";
	CHECK_FALSE(handler_refused(file_handler));
	Dictionary host_field = field.duplicate();
	host_field["value"] = "../outside.tres";
	file_handler["fields"] = Array{ host_field };
	CHECK(handler_refused(file_handler));
	file_handler.erase("fields");
	file_handler["path"] = "res://../outside.tres";
	CHECK(handler_refused(file_handler));
	// owner stock_picker answers only the editor's file pickers.
	for (const String &cls : { String("AcceptDialog"), String("ConfirmationDialog"), String("Window") }) {
		INFO(cls);
		Dictionary picker;
		picker["class"] = cls;
		picker["owner"] = "stock_picker";
		CHECK(handler_refused(picker));
	}
	Dictionary owner_typo = handler.duplicate(true);
	owner_typo["owner"] = "anyone";
	CHECK(handler_refused(owner_typo));
}

TEST_CASE("[SceneTree][RAH] Action bridge stock pickers match only unclaimed file dialogs") {
	AcceptDialog *accept = memnew(AcceptDialog);
	ConfirmationDialog *confirmation = memnew(ConfirmationDialog);
	FileDialog *file = memnew(FileDialog);
	CHECK_FALSE(RAHActionBridge::stock_picker_matches(accept));
	CHECK_FALSE(RAHActionBridge::stock_picker_matches(confirmation));
	CHECK_FALSE(RAHActionBridge::stock_picker_matches(nullptr));
	CHECK(RAHActionBridge::stock_picker_matches(file));
	memdelete(accept);
	memdelete(confirmation);
	memdelete(file);
}

TEST_CASE("[RAH] Adapter call-time check flags extra workspace writes and skips ignored files") {
	TestRAHTransactions::Workspace workspace;
	workspace.write("res://a.txt", "1");
	RAHAdapters::Op op = method_op();
	Dictionary written;
	written["kind"] = "written";
	written["raw"] = String("1").sha256_text();
	Dictionary expected;
	expected["res://a.txt"] = written;
	Dictionary actual;
	actual["res://a.txt"] = "written";
	CHECK(RAHAdapters::call_time_differences(op, expected, actual).is_empty());

	// A file the recording never wrote is an extra effect, whatever its content.
	actual["res://extra.txt"] = "written";
	Array differences = RAHAdapters::call_time_differences(op, expected, actual);
	REQUIRE(differences.size() == 1);
	CHECK(Dictionary(differences[0])["path"] == Variant("res://extra.txt"));
	CHECK(Dictionary(differences[0])["expected"] == Variant("unchanged"));
	actual.erase("res://extra.txt");
	actual["res://old.txt"] = "deleted";
	CHECK(RAHAdapters::call_time_differences(op, expected, actual).size() == 1);
	// compare "ignore" applies first, to the actual delta and to the expected files alike.
	op.compare["old.txt"] = "ignore";
	CHECK(RAHAdapters::call_time_differences(op, expected, actual).is_empty());
	Dictionary cache;
	cache["kind"] = "written";
	cache["raw"] = String("cache").sha256_text();
	expected["res://cache.bin"] = cache;
	CHECK(RAHAdapters::call_time_differences(op, expected, actual).size() == 1); // Expected but missing.
	op.compare["*.bin"] = "ignore";
	CHECK(RAHAdapters::call_time_differences(op, expected, actual).is_empty());
	// An expected file with other bytes still differs; an expected deletion of a present file too.
	workspace.write("res://a.txt", "2");
	CHECK(RAHAdapters::call_time_differences(op, expected, actual).size() == 1);
	workspace.write("res://a.txt", "1");
	Dictionary deleted;
	deleted["kind"] = "deleted";
	expected["res://a.txt"] = deleted;
	actual.erase("res://a.txt");
	CHECK(RAHAdapters::call_time_differences(op, expected, actual).size() == 1);
}

TEST_CASE("[RAH] Side effects never claim read-only or idempotent from an incomplete measurement") {
	RAHSideEffects::Diff complete;
	complete.process.observed = true;
	Vector<RAHSideEffects::Diff> diffs;
	diffs.push_back(complete);
	Dictionary annotations = RAHSideEffects::derive_capabilities(Array(), "data", diffs, Array(), Array(), true, false, true)["annotations"];
	CHECK(bool(annotations["readOnlyHint"]));
	CHECK(bool(annotations["idempotentHint"]));
	RAHSideEffects::Diff limited = complete;
	limited.limited = true;
	diffs.push_back(limited);
	annotations = RAHSideEffects::derive_capabilities(Array(), "data", diffs, Array(), Array(), true, false, true)["annotations"];
	CHECK_FALSE(bool(annotations["readOnlyHint"]));
	CHECK_FALSE(bool(annotations["idempotentHint"]));
	// No process observation: a child process cannot be ruled out, so never read-only or idempotent.
	RAHSideEffects::Diff blind;
	diffs.clear();
	diffs.push_back(blind);
	annotations = RAHSideEffects::derive_capabilities(Array(), "data", diffs, Array(), Array(), true, false, true)["annotations"];
	CHECK_FALSE(bool(annotations["readOnlyHint"]));
	CHECK_FALSE(bool(annotations["idempotentHint"]));

	// Editor noise is the editor's own bookkeeping only; an add-on's log or thumbnail is a measured effect.
	for (const String &label : {
			     String("user://notes.log"),
			     String("user://preview.thumb"),
			     String("user://editor_layout.cfg"),
			     String("APPDATA/Tool/notes.log"),
			     String("APPDATA/Tool/project_metadata.cfg"),
			     String("APPDATA/Redot/sub/editor_layout.cfg"),
			     String("user://thumbnails/preview.png"),
			     String("TEMP/Tool/thumbnails/x.png"),
			     String("user://logs/addon.log"),
			     String("user://logs/godot_addon.log"),
			     String("user://logs/redot_custom.txt"),
			     String("user://logs/sub/godot.log"),
			     String("APPDATA/Tool/logs/godot.log"),
			     String("user://addon/editor_settings.tres"),
			     String("user://my_editor_data/cache/output.txt"),
			     String("APPDATA/Tool/editor_data/cache/x.cfg"),
			     String("user://sub/.godot/editor/x"),
			     String("res://sub/.godot/editor/x"),
	     }) {
		INFO(label);
		CHECK_FALSE(RAHSideEffects::is_editor_noise(label));
	}
	for (const String &label : {
			     String("user://logs/godot.log"),
			     String("user://logs/redot.log"),
			     String("user://logs/redot2026-12-11T10.00.00.log"),
			     String("APPDATA/Redot/editor_layout.cfg"),
			     String("APPDATA/Redot/project_metadata.cfg"),
			     String("APPDATA/Redot/editor_data/cache/x.cfg"),
			     String("LOCALAPPDATA/Godot/thumbnails/x.png"),
			     String("res://.godot/editor/filesystem_cache10"),
			     String("user://.godot/editor/x"),
	     }) {
		INFO(label);
		CHECK(RAHSideEffects::is_editor_noise(label));
	}
	RAHSideEffects::Diff notes;
	RAHSideEffects::Change note;
	note.path = "user://notes.log";
	note.after = "h";
	notes.user.added.push_back(note);
	RAHSideEffects::subtract_noise(notes);
	CHECK(notes.user.added.size() == 1);
}

TEST_CASE("[RAH] Adapter method routes need method evidence with the op's binding and arguments") {
	RAHAdapters::Op op = method_op();
	Dictionary args;
	args["value"] = 3;
	const Dictionary good = recording("write", "match", args, Array(), method_record(3, "3"));
	CHECK(RAHAdapters::validate_method_evidence(op, good).is_empty());
	Dictionary error;
	CHECK(RAHAdapters::method_arguments(op, args, error)["value"] == Variant(3));
	CHECK(error.is_empty());

	Dictionary missing = good.duplicate(true);
	missing.erase("method");
	CHECK(RAHActionBridge::is_error(RAHAdapters::validate_method_evidence(op, missing)));
	Dictionary null_method = good.duplicate(true);
	null_method["method"] = Variant();
	CHECK(RAHActionBridge::is_error(RAHAdapters::validate_method_evidence(op, null_method)));
	// The recording never names another binding, nor other arguments than method_args with the sample's args.
	Dictionary other_binding = good.duplicate(true);
	Dictionary other_method = other_binding["method"];
	other_method["binding"] = "generated_add";
	CHECK(RAHActionBridge::is_error(RAHAdapters::validate_method_evidence(op, other_binding)));
	Dictionary other_arguments = good.duplicate(true);
	Dictionary overridden;
	overridden["value"] = 4;
	Dictionary arguments_method = other_arguments["method"];
	arguments_method["arguments"] = overridden;
	CHECK(RAHActionBridge::is_error(RAHAdapters::validate_method_evidence(op, other_arguments)));
	RAHAdapters::Op unbound = method_op();
	unbound.binding = "";
	CHECK(RAHActionBridge::is_error(RAHAdapters::validate_method_evidence(unbound, good)));
	// A button-route op needs none.
	Dictionary note;
	note["note"] = "hi";
	CHECK(RAHAdapters::validate_method_evidence(button_op(), recording("press", "default", note)).is_empty());

	// Loaded adapters: a sample that names another binding, or carries no method at all, puts the op in error.
	TestRAHGeneratedTools::Fixture fixture;
	RAHAdapters *adapters = RAHAdaptersTestAccess::adapters(fixture.registry);
	REQUIRE(adapters != nullptr);
	RAHAdaptersTestAccess::set_state_dir(*adapters, fixture.workspace.state());
	write_project_adapter();
	Dictionary drift_args;
	drift_args["value"] = 4;
	Dictionary hijacked = method_record(4, "4");
	hijacked["binding"] = "generated_add";
	write_file("res://rah/adapters/generated/write/drift.json", RAHAdapters::write_recording(recording("write", "drift", drift_args, Array(), hijacked)));
	fixture.configure(TestRAHGeneratedTools::entry("write", "RAHGeneratedFixture", "write", "", "annotations={\"readOnlyHint\":false}\n"));
	RAHAdaptersTestAccess::scan(*adapters);
	CHECK(RAHAdaptersTestAccess::state(*adapters, "generated/write") == "error");
	CHECK(String(RAHAdaptersTestAccess::diff(*adapters, "generated/write")["reason"]) == "recordings");
	write_file("res://rah/adapters/generated/write/drift.json", RAHAdapters::write_recording(recording("write", "drift", drift_args)));
	RAHAdaptersTestAccess::scan(*adapters);
	CHECK(RAHAdaptersTestAccess::state(*adapters, "generated/write") == "error");
	// The button op of the same adapter is unaffected.
	CHECK(RAHAdaptersTestAccess::state(*adapters, "generated/press") == "unverified");
}

TEST_CASE("[RAH] MCP accepts private replay lines only with the launcher secret") {
	const String secret = "00112233445566778899aabbccddeeff00112233445566778899aabbccddeeff";
	const String wrong = "ffeeddccbbaa99887766554433221100ffeeddccbbaa99887766554433221100";
	Dictionary reply;
	reply["rah_replay_reply"] = 7;
	reply["status"] = "done";
	reply["exit_code"] = 0;
	CHECK_FALSE(RAHMCPServer::private_line_authentic(reply, secret));
	reply["rah_secret"] = secret;
	CHECK(RAHMCPServer::private_line_authentic(reply, secret));
	CHECK_FALSE(RAHMCPServer::private_line_authentic(reply, String())); // No RAH_LAUNCHER_SECRET: nothing is private.
	for (const Variant &given : { Variant(wrong), Variant(secret.substr(0, 63)), Variant(secret + "0"), Variant(5), Variant() }) {
		reply["rah_secret"] = given;
		CHECK_FALSE(RAHMCPServer::private_line_authentic(reply, secret));
	}

	RAHMCPServer server;
	TestRAHMCPServer::connect(server);
	RAHMCPServerTestAccess::set_launcher_secret(server, secret);
	// Forged replies (no secret, a wrong one) never reach the replay reply buffer.
	RAHMCPServerTestAccess::feed(server, "{\"rah_replay_reply\":7,\"status\":\"done\",\"exit_code\":0}");
	RAHMCPServerTestAccess::feed(server, "{\"rah_replay_reply\":7,\"status\":\"done\",\"exit_code\":0,\"rah_secret\":\"" + wrong + "\"}");
	CHECK(RAHMCPServerTestAccess::replay_reply_count(server) == 0);
	// With an id the forged line is ordinary JSON-RPC, and refused as such.
	const Array replies = TestRAHMCPServer::send(server, "{\"id\":1,\"rah_replay_reply\":7,\"status\":\"done\",\"exit_code\":0}");
	REQUIRE(replies.size() == 1);
	CHECK(Dictionary(replies[0]).has("error"));
	CHECK(RAHMCPServerTestAccess::replay_reply_count(server) == 0);
	// The launcher's own line is taken, and its secret is not kept with it.
	RAHMCPServerTestAccess::feed(server, "{\"rah_replay_reply\":7,\"status\":\"done\",\"exit_code\":0,\"rah_secret\":\"" + secret + "\"}");
	CHECK(RAHMCPServerTestAccess::replay_reply_count(server) == 1);
	const Dictionary taken = RAHMCPServerTestAccess::replay_reply(server, 7);
	CHECK(taken.get("status", "") == Variant("done"));
	CHECK_FALSE(taken.has("rah_secret"));

	// A sandbox started without RAH_LAUNCHER_SECRET accepts no private line at all.
	RAHMCPServer bare;
	TestRAHMCPServer::connect(bare);
	RAHMCPServerTestAccess::feed(bare, "{\"rah_replay_reply\":8,\"status\":\"done\",\"exit_code\":0,\"rah_secret\":\"" + secret + "\"}");
	CHECK(RAHMCPServerTestAccess::replay_reply_count(bare) == 0);
	RAHMCPServerTestAccess::drain(bare);
	RAHMCPServerTestAccess::replies(bare);
	RAHMCPServerTestAccess::drain(server);
	RAHMCPServerTestAccess::replies(server);
}

TEST_CASE("[RAH] Calibration process noise is applied once, not double-counted in compare_outcomes") {
	const Dictionary written = files(Array{ file_entry("res://a.txt", "1") });
	Dictionary p1;
	p1["started"] = 1;
	Dictionary p2;
	p2["started"] = 2;
	Dictionary e1;
	e1["process"] = p1;
	Dictionary e2;
	e2["process"] = p2;
	Dictionary noise;
	noise["process"] = p1;
	// Callers pass noise-reduced counts; compare_outcomes must NOT add noise_started a second time.
	const Dictionary extra = RAHAdapters::compare_outcomes(method_op(), side(outcome(written), e1), side(outcome(written), e2), noise, false);
	CHECK_FALSE(bool(extra["equivalent"]));
	CHECK(has_entry(extra["differences"], "kind", "side_effects"));
	CHECK(has_entry(extra["differences"], "path", "process"));
	CHECK(bool(RAHAdapters::compare_outcomes(method_op(), side(outcome(written), e1), side(outcome(written), e1), noise, false)["equivalent"]));
}

TEST_CASE("[RAH] Call-time D18 compares deltas in both directions and rejects incomplete scans") {
	TestRAHTransactions::Workspace workspace;
	workspace.write("res://a.txt", "1");
	RAHAdapters::Op op = method_op();
	Dictionary written;
	written["kind"] = "written";
	written["raw"] = String("1").sha256_text();
	Dictionary expected;
	expected["res://a.txt"] = written;
	// File on disk matches, but actual delta is empty: expected delta did not happen.
	Array missing_delta = RAHAdapters::call_time_differences(op, expected, Dictionary());
	REQUIRE(missing_delta.size() == 1);
	CHECK(Dictionary(missing_delta[0])["path"] == Variant("res://a.txt"));
	CHECK(Dictionary(missing_delta[0])["expected"] == Variant("written"));
	CHECK(Dictionary(missing_delta[0])["actual"] == Variant("unchanged"));
	// Expected written against actual deleted is a kind difference.
	Dictionary deleted_actual;
	deleted_actual["res://a.txt"] = "deleted";
	Array wrong_kind = RAHAdapters::call_time_differences(op, expected, deleted_actual);
	REQUIRE(wrong_kind.size() == 1);
	CHECK(Dictionary(wrong_kind[0])["expected"] == Variant("written"));
	CHECK(Dictionary(wrong_kind[0])["actual"] == Variant("deleted"));

	// Limited workspace scan around a matching call forces mismatch with action "verify".
	TestRAHGeneratedTools::Fixture fixture;
	RAHAdapters *adapters = RAHAdaptersTestAccess::adapters(fixture.registry);
	REQUIRE(adapters != nullptr);
	RAHAdaptersTestAccess::set_state_dir(*adapters, fixture.workspace.state());
	write_project_adapter();
	fixture.configure(TestRAHGeneratedTools::entry("write", "RAHGeneratedFixture", "write", "", "annotations={\"readOnlyHint\":false}\n"));
	RAHAdaptersTestAccess::scan(*adapters);
	RAHAdaptersTestAccess::set_state(*adapters, "generated/write", "verified");
	Dictionary args;
	args["value"] = 3;
	adapters->before_call("generated_write", args);
	RAHAdaptersTestAccess::mark_call_check_limited(*adapters, "generated_write");
	workspace.write("res://generated.txt", "3");
	Dictionary result;
	Dictionary output;
	adapters->after_call("generated_write", result, output);
	CHECK(RAHAdaptersTestAccess::state(*adapters, "generated/write") == "mismatch");
	const Dictionary diff = RAHAdaptersTestAccess::diff(*adapters, "generated/write");
	CHECK(bool(diff.get("limited", false)));
	CHECK(has_entry(diff["differences"], "kind", "incomplete"));
	const Array recs = output.get("recommendations", Array());
	REQUIRE(recs.size() == 1);
	CHECK(String(Dictionary(recs[0])["action"]) == "verify");
}

TEST_CASE("[RAH] Adapter verify reply refreshes fingerprints unthrottled and clears completed verify_requested") {
	TestRAHGeneratedTools::Fixture fixture;
	RAHAdapters *adapters = RAHAdaptersTestAccess::adapters(fixture.registry);
	REQUIRE(adapters != nullptr);
	RAHAdaptersTestAccess::set_state_dir(*adapters, fixture.workspace.state());
	write_project_adapter();
	fixture.configure(TestRAHGeneratedTools::entry("write", "RAHGeneratedFixture", "write", "", "annotations={\"readOnlyHint\":false}\n"));
	RAHAdaptersTestAccess::scan(*adapters);
	const String fp_v1 = RAHAdaptersTestAccess::fingerprint(*adapters, "generated/write");
	REQUIRE_FALSE(fp_v1.is_empty());

	// Mutate plugin.cfg to the exact same byte length without calling scan() first (inside the throttle window).
	const String cfg_path = "res://addons/generated/plugin.cfg";
	Ref<FileAccess> rf = FileAccess::open(cfg_path, FileAccess::READ);
	REQUIRE(rf.is_valid());
	const String cfg = rf->get_as_text();
	rf.unref();
	const String mutated = cfg.replace("Generated", "Generat3d");
	REQUIRE(mutated != cfg);
	REQUIRE(mutated.utf8().length() == cfg.utf8().length());
	write_file(cfg_path, mutated);

	// Deliver a verify replay reply with the stale v1 fingerprint; forced scan must see v2 and keep op unverified.
	Dictionary reply;
	reply["status"] = "error";
	RAHAdaptersTestAccess::finish_verify_reply(*adapters, "generated", "write", "job-stale-1", fp_v1, reply);
	CHECK(RAHAdaptersTestAccess::state(*adapters, "generated/write") == "unverified");
	CHECK_FALSE(RAHAdaptersTestAccess::fingerprint(*adapters, "generated/write") == fp_v1);
	CHECK_FALSE(RAHAdaptersTestAccess::has_verify_requested_job(*adapters, "job-stale-1"));
}

TEST_CASE("[RAH] Adapter capability enforcement unions button/manifest requires, rejects duplicate bindings, and checks preflight") {
	// (a) Button descriptor carries declared + derived requires.
	RAHAdapters::Op op = button_op();
	op.declared_requires = Array{ "network" };
	op.derived_requires = Array{ "external_side_effects" };
	const Dictionary desc = RAHAdapters::adapter_tool_descriptor("generated", op);
	const Array reqs = desc["requires"];
	CHECK(reqs.has("network"));
	CHECK(reqs.has("external_side_effects"));

	// (a) Button descriptor replacing a manifest tool unions manifest requires, and (c) preflight enforces bound manifest requires.
	TestRAHGeneratedTools::Fixture fixture;
	RAHAdapters *adapters = RAHAdaptersTestAccess::adapters(fixture.registry);
	REQUIRE(adapters != nullptr);
	RAHAdaptersTestAccess::set_state_dir(*adapters, fixture.workspace.state());
	write_project_adapter();
	const String manifest = TestRAHGeneratedTools::entry("write", "RAHGeneratedFixture", "write", "", "requires=[\"network\"]\nannotations={\"readOnlyHint\":false}\n") +
			TestRAHGeneratedTools::entry("press", "RAHGeneratedFixture", "write", "", "requires=[\"external_process\"]\nannotations={\"readOnlyHint\":false}\n");
	fixture.configure(manifest);
	RAHAdaptersTestAccess::scan(*adapters);
	const Dictionary btn_desc = RAHAdaptersTestAccess::button_descriptor(*adapters, "generated/press");
	CHECK(Array(btn_desc["requires"]).has("external_process"));
	CHECK(RAHAdaptersTestAccess::binding_requires(*adapters, "generated", "generated_write").has("network"));

	// (c) With RAH_DENY containing the bound manifest requirement ("network"), record and verify refuse with "denied".
	const String old_deny = OS::get_singleton()->get_environment("RAH_DENY");
	OS::get_singleton()->set_environment("RAH_DENY", "network");
	Dictionary record_args;
	record_args["addon"] = "generated";
	record_args["op"] = "write_check";
	record_args["binding"] = "generated_write";
	Dictionary step;
	step["action"] = "wait";
	step["frames"] = 1;
	record_args["steps"] = Array{ step };
	Dictionary sample;
	sample["name"] = "plain";
	record_args["samples"] = Array{ sample };
	const Dictionary rec_denied = adapters->record(record_args, "job-rec-deny");
	CHECK(String(Dictionary(rec_denied.get("details", Dictionary())).get("code", "")) == "denied");
	Dictionary verify_args;
	verify_args["addon"] = "generated";
	verify_args["op"] = "write";
	const Dictionary ver_denied = adapters->verify(verify_args, "job-ver-deny");
	CHECK(String(Dictionary(ver_denied.get("details", Dictionary())).get("code", "")) == "denied");
	OS::get_singleton()->set_environment("RAH_DENY", old_deny);

	// (b) Duplicate method bindings fail closed on scan, gate, verify, and union required_capabilities.
	RAHAdapters::Config dup_config;
	dup_config.id = "generated";
	RAHAdapters::Op op1 = method_op();
	op1.declared_requires = Array{ "network" };
	RAHAdapters::Op op2 = method_op();
	op2.key = "write_two";
	op2.samples = Array{ "match" };
	op2.declared_requires = Array{ "secrets" };
	dup_config.ops.push_back(op1);
	dup_config.ops.push_back(op2);
	write_file("res://rah/adapters/generated/adapter.cfg", RAHAdapters::write_config(dup_config));
	Dictionary match_args;
	match_args["value"] = 3;
	const String rec_json = RAHAdapters::write_recording(recording("write_two", "match", match_args, Array(), method_record(3, "3")));
	write_file("res://rah/adapters/generated/write_two/match.json", rec_json);
	RAHAdaptersTestAccess::scan(*adapters);
	CHECK(RAHAdaptersTestAccess::state(*adapters, "generated/write") == "error");
	CHECK(RAHAdaptersTestAccess::state(*adapters, "generated/write_two") == "error");
	CHECK(String(RAHAdaptersTestAccess::diff(*adapters, "generated/write")["reason"]) == "duplicate_binding");
	const Array union_reqs = adapters->required_capabilities("generated_write");
	CHECK(union_reqs.has("network"));
	CHECK(union_reqs.has("secrets"));
	// Even if states are forced to verified, gate still refuses duplicate binding.
	RAHAdaptersTestAccess::set_state(*adapters, "generated/write", "verified");
	RAHAdaptersTestAccess::set_state(*adapters, "generated/write_two", "verified");
	Dictionary gated;
	CHECK(adapters->gate("generated_write", gated));
	const Dictionary gated_details = gated.get("details", Dictionary());
	CHECK(String(gated_details.get("code", "")) == "adapter_mismatch");
	CHECK(String(Dictionary(gated_details.get("diff", Dictionary())).get("reason", "")) == "duplicate_binding");
	const Dictionary dup_ver = adapters->verify(verify_args, "job-ver-dup");
	CHECK(String(Dictionary(dup_ver.get("details", Dictionary())).get("code", "")) == "conflict");
}

TEST_CASE("[RAH] Replay flags incomplete workspace enumeration on baseline and restore") {
	TestRAHTransactions::Workspace workspace;
	RAHReplay replay;
	// Clean workspace takes a complete baseline.
	CHECK_FALSE(RAHReplayTestAccess::take_baseline(replay));
	// A run adding a folder past MAX_BASELINE_DEPTH causes restore-time listing to fail.
	String deep = "res://d";
	for (int i = 0; i < 26; i++) {
		deep = deep.path_join("a");
	}
	write_file(deep.path_join("leaf.txt"), "too-deep");
	CHECK(RAHReplayTestAccess::restore_baseline(replay));
	// Taking a baseline with that deep folder present flags baseline_limited.
	CHECK(RAHReplayTestAccess::take_baseline(replay));
}

static Dictionary open_dialog_method_handler(const Dictionary &, ObjectID p_dialog_id) {
	if (Window *w = Object::cast_to<Window>(ObjectDB::get_instance(p_dialog_id))) {
		SceneTree::get_singleton()->get_root()->add_child(w);
		w->popup_centered();
		w->set_visible(true);
	}
	Dictionary out;
	out["ok"] = true;
	return out;
}

TEST_CASE("[SceneTree][RAH] Replay settle fails on unanswered dialog instead of capturing") {
	// Button replay settle fails on an unanswered dialog instead of capturing.
	AcceptDialog *dialog = memnew(AcceptDialog);
	dialog->set_title("Late Unanswered");
	SceneTree::get_singleton()->get_root()->add_child(dialog);
	RAHReplay replay;
	const Dictionary out = RAHReplayTestAccess::settle_with_open_dialog(replay, dialog, Array());
	CHECK_FALSE(bool(out.get("ok", true)));
	CHECK(Dictionary(out).has("error"));
	memdelete(dialog);

	// Method replay creates a monitoring DialogSession before calling the tool and fails if it opens a dialog.
	TestRAHGeneratedTools::Fixture fixture;
	AcceptDialog *method_dialog = memnew(AcceptDialog);
	method_dialog->set_title("Method Popup");
	const ObjectID method_dialog_id = method_dialog->get_instance_id();
	Dictionary descriptor = TestRAHRegistry::descriptor();
	descriptor["addon_id"] = "generated";
	descriptor["name"] = "generated_popup";
	REQUIRE(fixture.registry.register_tool(descriptor, callable_mp_static(&open_dialog_method_handler).bind(method_dialog_id)) == OK);
	REQUIRE(fixture.registry.set_addons_enabled(Array{ "generated" }, true).is_empty());
	RAHReplay method_replay;
	const Dictionary method_out = RAHReplayTestAccess::run_method_with_dialog(method_replay, "generated_popup");
	CHECK_FALSE(bool(method_out.get("ok", true)));
	CHECK(Dictionary(method_out).has("error"));
	CHECK(String(Dictionary(Dictionary(method_out["error"]).get("details", Dictionary())).get("code", "")) == "unknown_dialog");
	fixture.registry.unregister_tools("generated");
	if (Object *left = ObjectDB::get_instance(method_dialog_id)) {
		memdelete(left);
	}
}

static void free_target_on_value_changed(double, ObjectID p_id) {
	if (Object *obj = ObjectDB::get_instance(p_id)) {
		memdelete(obj);
	}
}

static void free_target_on_button_down(ObjectID p_id) {
	if (Object *obj = ObjectDB::get_instance(p_id)) {
		memdelete(obj);
	}
}

TEST_CASE("[SceneTree][RAH] Action bridge dialog answering survives callback freeing the field or dialog") {
	// 1. Synchronous field callback (SpinBox::value_changed) frees the dialog mid-_answer().
	FileDialog *dialog = memnew(FileDialog);
	dialog->set_title("Self-Freeing");
	dialog->set_use_native_dialog(false);
	SpinBox *spin = memnew(SpinBox);
	spin->set_name("Count");
	dialog->add_child(spin);
	const ObjectID dialog_id = dialog->get_instance_id();
	spin->connect("value_changed", callable_mp_static(&free_target_on_value_changed).bind(dialog_id));

	Dictionary field;
	field["path"] = "Count";
	field["value"] = 5;
	Dictionary handler;
	handler["class"] = "FileDialog";
	handler["title"] = "Self-Freeing";
	handler["owner"] = "stock_picker";
	handler["fields"] = Array{ field };
	handler["button"] = "ok";
	RAHActionBridge::DialogSession session("generated", "res://addons/generated", Array{ handler });
	SceneTree::get_singleton()->get_root()->add_child(dialog);
	dialog->popup_centered();
	dialog->set_visible(true);
	const Dictionary failure = session.poll();
	CHECK(ObjectDB::get_instance(dialog_id) == nullptr);
	CHECK(RAHActionBridge::is_error(failure));
	if (Object *left = ObjectDB::get_instance(dialog_id)) {
		memdelete(left);
	}

	// 2. Synchronous button_down callback frees the dialog mid-press_button(); release must not UAF.
	FileDialog *dialog2 = memnew(FileDialog);
	dialog2->set_title("Self-Freeing-OK");
	dialog2->set_use_native_dialog(false);
	const ObjectID dialog2_id = dialog2->get_instance_id();
	dialog2->get_ok_button()->connect("button_down", callable_mp_static(&free_target_on_button_down).bind(dialog2_id));
	Dictionary handler2;
	handler2["class"] = "FileDialog";
	handler2["title"] = "Self-Freeing-OK";
	handler2["owner"] = "stock_picker";
	handler2["button"] = "ok";
	RAHActionBridge::DialogSession session2("generated", "res://addons/generated", Array{ handler2 });
	SceneTree::get_singleton()->get_root()->add_child(dialog2);
	dialog2->popup_centered();
	dialog2->set_visible(true);
	const Dictionary ok_result = session2.poll();
	CHECK(ObjectDB::get_instance(dialog2_id) == nullptr);
	CHECK(ok_result.is_empty());
	if (Object *left = ObjectDB::get_instance(dialog2_id)) {
		memdelete(left);
	}
}

} // namespace TestRAHAdapterTools
