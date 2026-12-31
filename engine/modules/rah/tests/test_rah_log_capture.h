/**************************************************************************/
/*  test_rah_log_capture.h                                                */
/**************************************************************************/
/*  Redot Application Harness (RAH). MIT License. See LICENSE.            */
/**************************************************************************/

#pragma once

#include "tests/test_macros.h"

#include "../rah_log_capture.h"
#include "core/io/json.h"

#include <thread>

struct RAHLogCaptureTestAccess {
	static void write(RAHLogCapture &p_capture, bool p_error, const char *p_format, ...) {
		va_list args;
		va_start(args, p_format);
		p_capture.logv(p_format, args, p_error);
		va_end(args);
	}

	static void append(RAHLogCapture &p_capture, const String &p_text, bool p_error = false, bool p_main_thread = true) {
		MutexLock lock(p_capture.mutex);
		p_capture._append(p_text, p_error, p_main_thread, 123);
	}
};

namespace TestRAHLogCapture {

TEST_CASE("[RAH] Captured errors are distinguished from warnings") {
	RAHLogCapture capture;
	capture.begin();
	RAHLogCaptureTestAccess::write(capture, true, "%s", "WARNING: a warning\n");
	CHECK_FALSE(capture.has_captured_error());
	RAHLogCaptureTestAccess::write(capture, true, "%s", "ERROR: a failure\n");
	CHECK(capture.has_captured_error());
	CHECK(capture.end().size() == 2);
	CHECK_FALSE(capture.has_captured_error());
}

TEST_CASE("[RAH] Import progress controls remain printable in JSON call logs") {
	RAHLogCapture capture;
	capture.begin();
	RAHLogCaptureTestAccess::write(capture, false, "%s", "import \x1b[32mprogress\x1b[0m\v done");
	const Array lines = capture.end();
	REQUIRE(lines.size() == 1);
	const String text = Dictionary(lines[0])["text"];
	CHECK_FALSE(text.contains(String::chr(27)));
	CHECK_FALSE(text.contains(String::chr(11)));
	CHECK(text.contains("\\u001b"));
	CHECK(text.contains("\\u000b"));
	CHECK_FALSE(JSON::stringify(lines).contains(String::chr(27)));
}

TEST_CASE("[RAH] Persistent capture keeps normal output and splits lines independently of call logs") {
	RAHLogCapture capture;
	RAHLogCaptureTestAccess::write(capture, false, "%s", "between calls\n");
	CHECK(capture.take_late().is_empty());
	capture.begin();
	RAHLogCaptureTestAccess::write(capture, false, "%s", "first\nsecond\n");
	const Array call = capture.end();
	REQUIRE(call.size() == 1);
	CHECK(Dictionary(call[0])["text"] == Variant("first\nsecond"));
	RAHLogCaptureTestAccess::write(capture, true, "%s", "late warning\n");
	REQUIRE(capture.take_late().size() == 1);
	CHECK(capture.take_late().is_empty());
	const Array lines = capture.read(0, false, 20)["lines"];
	REQUIRE(lines.size() == 4);
	CHECK(Dictionary(lines[0])["text"] == Variant("between calls"));
	CHECK(Dictionary(lines[1])["text"] == Variant("first"));
	CHECK(Dictionary(lines[2])["text"] == Variant("second"));
	CHECK(Dictionary(lines[3])["text"] == Variant("late warning"));
}

TEST_CASE("[RAH] Log cursors page without gaps and error filtering advances over other lines") {
	RAHLogCapture capture;
	CHECK(Array(capture.read(0, false, 2)["lines"]).is_empty());
	for (int i = 0; i < 5; i++) {
		RAHLogCaptureTestAccess::append(capture, itos(i), i == 1 || i == 3, i % 2 == 0);
	}
	Dictionary page = capture.read(0, false, 2);
	CHECK(Array(page["lines"]).size() == 2);
	CHECK(int(page["next"]) == 3);
	CHECK(int(page["dropped"]) == 0);
	page = capture.read(page["next"], false, 2);
	CHECK(int(Dictionary(Array(page["lines"])[0])["seq"]) == 3);
	CHECK(int(page["next"]) == 5);
	page = capture.read(0, true, 1);
	CHECK(int(Dictionary(Array(page["lines"])[0])["seq"]) == 2);
	CHECK(int(page["next"]) == 4);
	page = capture.read(page["next"], true, 2);
	REQUIRE(Array(page["lines"]).size() == 1);
	const Dictionary line = Array(page["lines"])[0];
	CHECK(line["text"] == Variant("3"));
	CHECK(bool(line["error"]));
	CHECK_FALSE(bool(line["main_thread"]));
	CHECK(int(line["msec"]) == 123);
	CHECK(int(page["next"]) == 6);
	CHECK(Array(capture.read(page["next"], true, 2)["lines"]).is_empty());
}

TEST_CASE("[RAH] Log overflow reports only lines lost since the requested sequence") {
	RAHLogCapture capture;
	for (int i = 0; i < 5004; i++) {
		RAHLogCaptureTestAccess::append(capture, "line");
	}
	Dictionary page = capture.read(0, false, 5000);
	CHECK(Array(page["lines"]).size() == 5000);
	CHECK(int(page["dropped"]) == 4);
	CHECK(int(Dictionary(Array(page["lines"])[0])["seq"]) == 5);
	CHECK(int(page["next"]) == 5005);
	CHECK(int(capture.read(3, true, 2)["dropped"]) == 2);
	CHECK(int(capture.read(5, false, 2)["dropped"]) == 0);
}

TEST_CASE("[RAH] Concurrent log appends have unique ordered sequences") {
	RAHLogCapture capture;
	std::thread worker([&capture]() {
		for (int i = 0; i < 100; i++) {
			RAHLogCaptureTestAccess::append(capture, "worker", true, false);
		}
	});
	for (int i = 0; i < 100; i++) {
		RAHLogCaptureTestAccess::append(capture, "main");
	}
	worker.join();
	const Array lines = capture.read(0, false, 200)["lines"];
	REQUIRE(lines.size() == 200);
	for (int i = 0; i < lines.size(); i++) {
		CHECK(int(Dictionary(lines[i])["seq"]) == i + 1);
	}
}

} // namespace TestRAHLogCapture
