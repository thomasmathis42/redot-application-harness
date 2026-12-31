/**************************************************************************/
/*  test_rah_debug_capture.h                                              */
/**************************************************************************/
/*  Redot Application Harness (RAH). MIT License. See LICENSE.            */
/**************************************************************************/

#pragma once

#include "../rah_debug_capture.h"
#include "../rah_registry.h"
#include "tests/test_macros.h"

struct RAHDebugCaptureTestAccess {
	static void append(RAHDebugCapture &p_capture, int p_session, const String &p_message, const Array &p_data = Array()) { p_capture._append(p_session, p_message, p_data); }
	static Dictionary read(RAHDebugCapture &p_capture, const Dictionary &p_args = Dictionary()) { return p_capture._read(p_args); }
	static Dictionary mark(RAHDebugCapture &p_capture, const String &p_label) { Dictionary args; args["label"] = p_label; return p_capture._mark(args); }
	static uint64_t bytes(const RAHDebugCapture &p_capture) { return p_capture.bytes; }
	static uint64_t retained(const RAHDebugCapture &p_capture) { uint64_t size = 0; for (const auto &record : p_capture.ring) { size += record.encoded.size(); } return size; }
	static void all(RAHDebugCapture &p_capture) { p_capture.capture_all = true; }
};

namespace TestRAHDebugCapture {

TEST_CASE("[RAH] Debug ring preserves raw messages and inclusive filtered cursors") {
	RAHDebugCapture capture;
	Array payload{ "original" };
	RAHDebugCaptureTestAccess::append(capture, 0, "output", payload);
	payload[0] = "mutated";
	const int64_t mark = RAHDebugCaptureTestAccess::mark(capture, "step")["seq"];
	RAHDebugCaptureTestAccess::append(capture, 1, "error", Array{ 7 });
	RAHDebugCaptureTestAccess::append(capture, 0, "output", Array{ "last" });
	Dictionary args;
	args["limit"] = 1;
	Dictionary result = RAHDebugCaptureTestAccess::read(capture, args);
	Array rows = result["records"];
	REQUIRE(rows.size() == 1);
	CHECK(Array(Dictionary(rows[0])["data"])[0] == Variant("original"));
	CHECK(result["next"] == Variant(mark));
	args["since"] = mark;
	result = RAHDebugCaptureTestAccess::read(capture, args);
	CHECK(Dictionary(Array(result["records"])[0])["msg"] == Variant("rah:mark"));
	args["since"] = double(mark);
	CHECK_FALSE(RAHRegistry::is_error(RAHDebugCaptureTestAccess::read(capture, args)));
	args["messages"] = Array{ "output" };
	args["session"] = 0;
	result = RAHDebugCaptureTestAccess::read(capture, args);
	CHECK(Dictionary(Array(result["records"])[0])["seq"] == Variant(int64_t(4)));
	CHECK(result["next"] == Variant(int64_t(5)));
	args["since"] = 99;
	result = RAHDebugCaptureTestAccess::read(capture, args);
	CHECK(Array(result["records"]).is_empty());
	CHECK(result["next"] == Variant(int64_t(99)));
}

TEST_CASE("[RAH] Debug ring drops profiler noise and evicts oldest records") {
	RAHDebugCapture capture;
	for (const String &message : { "servers:profile_frame", "performance:profile_frame", "visual:profile_frame" }) {
		RAHDebugCaptureTestAccess::append(capture, 0, message);
	}
	CHECK(Array(RAHDebugCaptureTestAccess::read(capture)["records"]).is_empty());
	for (int i = 0; i < 5002; i++) {
		RAHDebugCaptureTestAccess::append(capture, i % 2, "output");
	}
	Dictionary result = RAHDebugCaptureTestAccess::read(capture);
	CHECK(bool(result["truncated"]));
	CHECK(Dictionary(Array(result["records"])[0])["seq"] == Variant(int64_t(3)));
	Dictionary args;
	args["since"] = 3;
	CHECK_FALSE(bool(RAHDebugCaptureTestAccess::read(capture, args)["truncated"]));
	RAHDebugCaptureTestAccess::all(capture);
	RAHDebugCaptureTestAccess::append(capture, 0, "servers:profile_frame");
	args["since"] = 5003;
	result = RAHDebugCaptureTestAccess::read(capture, args);
	CHECK(Array(result["records"]).size() == 1);
}

TEST_CASE("[RAH] Debug ring byte cap and encoder budget are bounded") {
	RAHDebugCapture capture;
	PackedByteArray payload;
	payload.resize(1024 * 1024);
	for (int i = 0; i < 66; i++) {
		RAHDebugCaptureTestAccess::append(capture, 0, "scene:scene_tree", Array{ payload });
	}
	CHECK(RAHDebugCaptureTestAccess::bytes(capture) <= 64 * 1024 * 1024);
	CHECK(RAHDebugCaptureTestAccess::bytes(capture) == RAHDebugCaptureTestAccess::retained(capture));
	CHECK(bool(RAHDebugCaptureTestAccess::read(capture)["truncated"]));
	Array many;
	many.resize(21000);
	RAHDebugCaptureTestAccess::append(capture, 0, "large", many);
	Dictionary args;
	args["since"] = 67;
	const Dictionary result = RAHDebugCaptureTestAccess::read(capture, args);
	CHECK(bool(result["truncated"]));
	CHECK(Array(result["records"]).size() == 1);
}

TEST_CASE("[RAH] Encoded ring snapshots nested Variants and oversized messages advance loss") {
	RAHDebugCapture capture;
	Dictionary nested;
	nested["value"] = "before";
	RAHDebugCaptureTestAccess::append(capture, 0, "nested", Array{ nested });
	const uint64_t retained = RAHDebugCaptureTestAccess::retained(capture);
	CHECK(retained == RAHDebugCaptureTestAccess::bytes(capture));
	nested["value"] = "after";
	const Dictionary result = RAHDebugCaptureTestAccess::read(capture);
	const Dictionary row = Array(result["records"])[0];
	CHECK(Dictionary(Array(row["data"])[0])["value"] == Variant("before"));
	PackedByteArray oversized;
	oversized.resize(64 * 1024 * 1024);
	RAHDebugCaptureTestAccess::append(capture, 0, "oversized", Array{ oversized });
	CHECK(RAHDebugCaptureTestAccess::retained(capture) == 0);
	CHECK(RAHDebugCaptureTestAccess::bytes(capture) == 0);
	const Dictionary lost = RAHDebugCaptureTestAccess::read(capture);
	CHECK(Array(lost["records"]).is_empty());
	CHECK(bool(lost["truncated"]));
	CHECK(lost["next"] == Variant(int64_t(3)));
}

TEST_CASE("[RAH] Debug read validation and mark annotations match their contracts") {
	RAHRegistry registry;
	RAHDebugCapture capture;
	capture.register_tools(&registry);
	for (const String &key : { "since", "session", "limit" }) {
		Dictionary args;
		args[key] = key == "limit" ? 0 : -2;
		const Dictionary result = RAHDebugCaptureTestAccess::read(capture, args);
		CHECK(Dictionary(result["details"])["code"] == Variant("bad_argument"));
	}
	Dictionary args;
	args["messages"] = Array{ 1 };
	CHECK(RAHRegistry::is_error(RAHDebugCaptureTestAccess::read(capture, args)));
	args = Dictionary();
	args["since"] = 0.5;
	CHECK(RAHRegistry::is_error(RAHDebugCaptureTestAccess::read(capture, args)));
	const Dictionary descriptor = registry.get_tool_descriptor("debug_mark");
	CHECK_FALSE(bool(Dictionary(descriptor["annotations"])["readOnlyHint"]));
	CHECK_FALSE(bool(Dictionary(descriptor["annotations"])["destructiveHint"]));
	CHECK_FALSE(registry.has_tool("debug_request"));
}

} // namespace TestRAHDebugCapture
