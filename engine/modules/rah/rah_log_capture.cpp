/**************************************************************************/
/*  rah_log_capture.cpp                                                   */
/**************************************************************************/
/*  Redot Application Harness (RAH). MIT License. See LICENSE.            */
/**************************************************************************/

#include "rah_log_capture.h"

#include "rah_read_support.h"

#include "core/os/os.h"
#include "core/os/thread.h"
#include "core/variant/dictionary.h"

#include <cstdio>
#include <vector>

RAHLogCapture *RAHLogCapture::singleton = nullptr;

RAHLogCapture *RAHLogCapture::create_singleton() {
	if (!singleton) {
		singleton = memnew(RAHLogCapture);
	}
	active = true;
	return singleton;
}

void RAHLogCapture::shutdown() {
	// The OS logger still owns the object; stop using it.
	active = false;
}

void RAHLogCapture::begin_job(const String &p_id) {
	MutexLock lock(mutex);
	job_captures[p_id] = JobCapture();
}

bool RAHLogCapture::job_has_error(const String &p_id) {
	MutexLock lock(mutex);
	const JobCapture *capture = job_captures.getptr(p_id);
	return capture && capture->error;
}

Array RAHLogCapture::end_job(const String &p_id) {
	MutexLock lock(mutex);
	const JobCapture *capture = job_captures.getptr(p_id);
	Array result = capture ? capture->lines : Array();
	job_captures.erase(p_id);
	return result;
}

void RAHLogCapture::begin() {
	MutexLock lock(mutex);
	lines.clear();
	captured_error = false;
	capturing = true;
}

bool RAHLogCapture::has_captured_error() {
	MutexLock lock(mutex);
	return capturing && captured_error;
}

Array RAHLogCapture::end() {
	MutexLock lock(mutex);
	capturing = false;
	Array result = lines;
	lines = Array();
	return result;
}

Array RAHLogCapture::take_late() {
	MutexLock lock(mutex);
	Array result = late;
	late = Array();
	return result;
}

void RAHLogCapture::_append(const String &p_text, bool p_error, bool p_main_thread, uint64_t p_msec) {
	Dictionary entry;
	entry["seq"] = next_seq++;
	entry["text"] = p_text;
	entry["error"] = p_error;
	entry["main_thread"] = p_main_thread;
	entry["msec"] = p_msec;
	ring.push_back(entry);
	if (ring.size() > RING_LINES) {
		ring.pop_front();
	}
}

Dictionary RAHLogCapture::read(int64_t p_since, bool p_errors_only, int p_limit) {
	MutexLock lock(mutex);
	Array result;
	int64_t next = MAX(p_since, next_seq);
	for (const Dictionary &line : ring) {
		const int64_t seq = line["seq"];
		if (seq < p_since) {
			continue;
		}
		if (!p_errors_only || bool(line["error"])) {
			if (result.size() == p_limit) {
				next = seq;
				break;
			}
			result.push_back(line.duplicate());
		}
	}
	Dictionary out;
	out["lines"] = result;
	out["next"] = next;
	out["dropped"] = ring.empty() ? int64_t(0) : MAX(int64_t(0), int64_t(ring.front()["seq"]) - MAX(int64_t(1), p_since));
	return out;
}

int64_t RAHLogCapture::mark(const String &p_label) {
	// Mutex is recursive: logv re-enters on this thread while workers wait, so the
	// printed sequence and the marker's ring sequence cannot be separated by a log.
	MutexLock lock(mutex);
	const int64_t seq = next_seq;
	print_line(vformat("RAH mark %d: %s", seq, RAHReadSupport::safe_text(p_label).replace("\n", " ").replace("\r", " ")));
	return seq;
}

void RAHLogCapture::logv(const char *p_format, va_list p_list, bool p_err) {
	static thread_local bool in_logv = false;
	if (!active.load() || in_logv) {
		return;
	}
	struct CaptureGuard {
		bool &flag;
		explicit CaptureGuard(bool &p_flag) : flag(p_flag) { flag = true; }
		~CaptureGuard() { flag = false; }
	} guard(in_logv);

	constexpr int MAX_BYTES = 16 * 1024;
	constexpr int MARKER_BYTES = sizeof(" [truncated]") - 1;
	std::vector<char> buf(2048);
	va_list list_copy;
	va_copy(list_copy, p_list);
	int needed = vsnprintf(buf.data(), buf.size(), p_format, list_copy);
	va_end(list_copy);
	if (needed < 0) {
		return;
	}
	if (needed >= int(buf.size())) {
		buf.resize(MIN(needed, MAX_BYTES) + 1);
		va_copy(list_copy, p_list);
		needed = vsnprintf(buf.data(), buf.size(), p_format, list_copy);
		va_end(list_copy);
		if (needed < 0) {
			return;
		}
	}
	const bool truncated = needed > MAX_BYTES;
	int length = MIN(needed, MAX_BYTES);
	if (truncated) {
		length = MAX_BYTES - MARKER_BYTES;
		// The first excluded byte must not be inside a UTF-8 code point.
		while (length > 0 && (uint8_t(buf[length]) & 0xc0) == 0x80) {
			length--;
		}
	}
	String text;
	// This Redot API has no diagnostic-suppression argument. The guard above also
	// covers decoding, so malformed engine log bytes cannot recursively capture.
	text.append_utf8(buf.data(), length);
	if (truncated) {
		text += " [truncated]";
	}
	text = RAHReadSupport::safe_text(text.strip_edges(false, true));
	// Import progress contains terminal controls. The pinned JSON serializer does
	// not escape every control character, so retain these as printable log text.
	for (int i = 0; i < text.length(); i++) {
		const char32_t c = text[i];
		if (c < 32 && c != '\n' && c != '\r' && c != '\t') {
			const String escaped = "\\u" + String::num_uint64(c, 16).lpad(4, "0");
			text = text.substr(0, i) + escaped + text.substr(i + 1);
			i += escaped.length() - 1;
		}
	}
	if (text.is_empty()) {
		return;
	}
	Dictionary entry;
	entry["text"] = text;
	entry["error"] = p_err;
	entry["main_thread"] = Thread::is_main_thread();

	MutexLock lock(mutex);
	if (!active.load()) {
		return;
	}
	const uint64_t msec = OS::get_singleton()->get_ticks_msec();
	for (const String &line : text.split("\n")) {
		_append(line, p_err, Thread::is_main_thread(), msec);
	}
	const bool is_error = p_err && (text.begins_with("ERROR:") || text.begins_with("SCRIPT ERROR:") || text.begins_with("SHADER ERROR:"));
	// Independent windows survive ordinary call capture begin/end across frames.
	for (KeyValue<String, JobCapture> &job : job_captures) {
		job.value.error = job.value.error || is_error;
		if (job.value.lines.size() < MAX_LINES) {
			job.value.lines.push_back(entry);
		}
	}
	Array &target = capturing ? lines : late;
	if (capturing && is_error) {
		captured_error = true;
	}
	if (!capturing && !p_err) {
		return; // Between calls only errors and warnings are kept.
	}
	if (target.size() < MAX_LINES) {
		target.push_back(entry);
	}
}
