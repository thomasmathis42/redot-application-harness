/**************************************************************************/
/*  rah_log_capture.h                                                     */
/**************************************************************************/
/*  Redot Application Harness (RAH). MIT License. See LICENSE.            */
/**************************************************************************/

#pragma once

#include "core/io/logger.h"
#include "core/os/mutex.h"
#include "core/templates/hash_map.h"
#include "core/variant/array.h"
#include "core/variant/dictionary.h"

#include <atomic>
#include <deque>

// Captures engine log output while a tool call runs, so a call's result carries the
// errors and warnings it caused (design, sections 7 and 9).
//
// The OS logger owns the instance and deletes it at exit, so RAH only flags it inactive.
class RAHLogCapture : public Logger {
	friend struct RAHLogCaptureTestAccess;
	static RAHLogCapture *singleton;
	static inline std::atomic<bool> active{ true };

	Mutex mutex;
	bool capturing = false;
	bool captured_error = false;
	Array lines; // Each entry: { "text", "error", "main_thread" }.
	struct JobCapture {
		Array lines;
		bool error = false;
	};
	HashMap<String, JobCapture> job_captures;
	Array late; // Lines logged between calls.
	static constexpr int MAX_LINES = 500;
	static constexpr int RING_LINES = 5000;
	std::deque<Dictionary> ring;
	int64_t next_seq = 1;
	void _append(const String &p_text, bool p_error, bool p_main_thread, uint64_t p_msec);

public:
	static RAHLogCapture *create_singleton();
	static RAHLogCapture *get_singleton() { return active.load() ? singleton : nullptr; }
	static void shutdown();

	void begin_job(const String &p_id);
	bool job_has_error(const String &p_id);
	Array end_job(const String &p_id);
	void begin();
	bool has_captured_error();
	Array end();
	Array take_late();
	Dictionary read(int64_t p_since, bool p_errors_only, int p_limit);
	int64_t cursor() {
		MutexLock lock(mutex);
		return next_seq;
	}
	int64_t mark(const String &p_label);

	virtual void logv(const char *p_format, va_list p_list, bool p_err) override _PRINTF_FORMAT_ATTRIBUTE_2_0;
};
