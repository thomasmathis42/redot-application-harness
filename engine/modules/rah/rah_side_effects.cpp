/**************************************************************************/
/*  rah_side_effects.cpp                                                  */
/**************************************************************************/
/*  Redot Application Harness (RAH). MIT License. See LICENSE.            */
/**************************************************************************/

#include "rah_side_effects.h"

#include "core/config/project_settings.h"
#include "core/io/dir_access.h"
#include "core/io/file_access.h"
#include "core/os/mutex.h"
#include "core/os/os.h"
#include "core/os/thread.h"
#include "core/string/char_utils.h"

#ifdef WINDOWS_ENABLED
#include <windows.h>
#include <tlhelp32.h>
#endif

RAHSideEffects::Limits RAHSideEffects::Limits::call_time() {
	return Limits();
}

RAHSideEffects::Limits RAHSideEffects::Limits::replay() {
	Limits limits;
	limits.max_entries = 250000;
	limits.max_bytes = 4ull * 1024 * 1024 * 1024;
	limits.max_file_bytes = 512ull * 1024 * 1024;
	return limits;
}

namespace {

// ---- Folder scanning --------------------------------------------------------------------------------------------

struct Budget {
	int entries = 0;
	uint64_t bytes = 0;
	uint64_t file_bytes = 0;
	bool limited = false;
};

String simple_key(const String &p_path) {
	return p_path.simplify_path().replace("\\", "/").trim_suffix("/").to_lower();
}

// Scans one folder tree into relative labels. Fingerprints contain no host path. p_cache, when given, receives the .godot
// folder of a workspace as sizes only (the editor's own cache, never hashed).
enum ScanMode {
	SCAN_WORKSPACE, // res://: hashes, skips .git, .rah and .godot (the cache is sized apart).
	SCAN_PLAIN, // Any other folder: hashes.
	SCAN_SIZES, // Sizes only (the editor's cache).
};

void scan_folder(const String &p_path, const String &p_label, int p_depth, ScanMode p_mode, const HashSet<String> &p_skip, HashMap<String, String> &r_files, HashMap<String, String> *r_cache, Budget &r_budget) {
	const bool workspace = p_mode == SCAN_WORKSPACE;
	if (p_depth > 24) {
		r_budget.limited = true;
		return;
	}
	Ref<DirAccess> dir = DirAccess::open(p_path);
	if (dir.is_null()) {
		return;
	}
	dir->set_include_hidden(true);
	dir->list_dir_begin();
	Vector<String> names;
	Vector<bool> is_dirs;
	for (String name = dir->get_next(); !name.is_empty(); name = dir->get_next()) {
		if (name == "." || name == "..") {
			continue;
		}
		names.push_back(name);
		is_dirs.push_back(dir->current_is_dir());
	}
	dir->list_dir_end();
	for (int i = 0; i < names.size(); i++) {
		const String &name = names[i];
		if (dir->is_link(name)) {
			continue;
		}
		const String path = p_path.path_join(name);
		const String label = p_label.path_join(name);
		if (is_dirs[i]) {
			if (p_skip.has(simple_key(path))) {
				continue;
			}
			if (workspace && (name == ".git" || name == ".rah")) {
				continue;
			}
			if (workspace && name == ".godot") {
				if (p_depth == 0 && r_cache) {
					Budget cache_budget;
					cache_budget.entries = 20000;
					cache_budget.bytes = UINT64_MAX;
					cache_budget.file_bytes = UINT64_MAX;
					HashMap<String, String> sizes;
					HashSet<String> none;
					scan_folder(path, ".godot", 1, SCAN_SIZES, none, sizes, nullptr, cache_budget);
					for (const KeyValue<String, String> &kv : sizes) {
						r_cache->insert(kv.key, kv.value);
					}
				}
				continue;
			}
			scan_folder(path, label, p_depth + 1, p_mode, p_skip, r_files, r_cache, r_budget);
			continue;
		}
		if (r_budget.entries <= 0) {
			r_budget.limited = true;
			return;
		}
		--r_budget.entries;
		Ref<FileAccess> file = FileAccess::open(path, FileAccess::READ);
		if (file.is_null()) {
			r_files[label] = "unreadable";
			continue;
		}
		const uint64_t length = file->get_length();
		file.unref();
		if (p_mode == SCAN_SIZES) {
			r_files[label] = "size:" + itos(length);
			continue;
		}
		if (length > r_budget.file_bytes || length > r_budget.bytes) {
			// Too large to hash within the bound: the size still shows a change.
			r_files[label] = "size:" + itos(length);
			r_budget.limited = true;
			continue;
		}
		r_budget.bytes -= length;
		r_files[label] = FileAccess::get_sha256(path);
	}
}

struct EnvRoot {
	String label;
	String path;
	RAHSideEffects::Area area;
};

Vector<EnvRoot> env_roots() {
	Vector<EnvRoot> roots;
	OS *os = OS::get_singleton();
	if (!os) {
		return roots;
	}
	struct Named {
		const char *name;
		RAHSideEffects::Area area;
	};
	const Named named[] = {
		{ "APPDATA", RAHSideEffects::AREA_APPDATA },
		{ "LOCALAPPDATA", RAHSideEffects::AREA_APPDATA },
		{ "TEMP", RAHSideEffects::AREA_TEMP },
	};
	HashSet<String> seen;
	for (const Named &item : named) {
		const String path = os->get_environment(item.name);
		if (path.is_empty() || !DirAccess::dir_exists_absolute(path) || seen.has(simple_key(path))) {
			continue;
		}
		seen.insert(simple_key(path));
		EnvRoot root;
		root.label = item.name;
		root.path = path;
		root.area = item.area;
		roots.push_back(root);
	}
	return roots;
}

#ifdef WINDOWS_ENABLED
bool is_under(const String &p_path, const String &p_parent) {
	const String path = simple_key(p_path);
	const String parent = simple_key(p_parent);
	return path != parent && path.begins_with(parent + "/");
}
#endif

void diff_maps(const HashMap<String, String> &p_before, const HashMap<String, String> &p_after, RAHSideEffects::Section &r_section) {
	for (const KeyValue<String, String> &kv : p_after) {
		RAHSideEffects::Change change;
		change.path = kv.key;
		change.after = kv.value;
		HashMap<String, String>::ConstIterator found = p_before.find(kv.key);
		if (!found) {
			r_section.added.push_back(change);
		} else if (found->value != kv.value) {
			change.before = found->value;
			r_section.changed.push_back(change);
		}
	}
	for (const KeyValue<String, String> &kv : p_before) {
		if (!p_after.has(kv.key)) {
			RAHSideEffects::Change change;
			change.path = kv.key;
			change.before = kv.value;
			r_section.deleted.push_back(change);
		}
	}
}

struct ChangeLess {
	bool operator()(const RAHSideEffects::Change &p_a, const RAHSideEffects::Change &p_b) const { return p_a.path < p_b.path; }
};

void sort_section(RAHSideEffects::Section &r_section) {
	r_section.added.sort_custom<ChangeLess>();
	r_section.changed.sort_custom<ChangeLess>();
	r_section.deleted.sort_custom<ChangeLess>();
}

Array changes_to_array(const Vector<RAHSideEffects::Change> &p_changes) {
	Array result;
	for (const RAHSideEffects::Change &change : p_changes) {
		Dictionary item;
		item["path"] = change.path;
		item["before"] = change.before;
		item["after"] = change.after;
		result.push_back(item);
	}
	return result;
}

#ifdef WINDOWS_ENABLED
// Only the process observation needs it: a process image is reported by its file name, never its folder.
String path_basename(const String &p_path) {
	const int slash = MAX(p_path.rfind("/"), p_path.rfind("\\"));
	return slash >= 0 ? p_path.substr(slash + 1) : p_path;
}
#endif

// ---- Local paths and log redaction ------------------------------------------------------------------------------

bool word_char(char32_t p_c) {
	return (p_c >= 'a' && p_c <= 'z') || (p_c >= 'A' && p_c <= 'Z') || (p_c >= '0' && p_c <= '9') || p_c == '_';
}

bool hex_char(char32_t p_c) {
	return (p_c >= '0' && p_c <= '9') || (p_c >= 'a' && p_c <= 'f') || (p_c >= 'A' && p_c <= 'F');
}

bool separator(char32_t p_c) {
	return p_c == '/' || p_c == '\\';
}

// True when a host path starts at p_i: a drive letter, a UNC share, a Users folder, /home/ or a /x/ drive mount.
bool local_path_starts(const String &p_text, int p_i) {
	const int length = p_text.length();
	const char32_t c = p_text[p_i];
	const char32_t previous = p_i > 0 ? p_text[p_i - 1] : 0;
	const char32_t next = p_i + 1 < length ? p_text[p_i + 1] : 0;
	const char32_t after = p_i + 2 < length ? p_text[p_i + 2] : 0;
	// "res://" and "user://" carry a letter before the colon: a drive letter stands alone.
	if (((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z')) && !word_char(previous) && next == ':' && separator(after)) {
		return true;
	}
	if (c == '\\' && next == '\\' && previous != '\\' && p_i + 2 < length && (word_char(after) || after == '.' || after == '$')) {
		// \\server\share: a host name, then a separator and a share.
		int j = p_i + 2;
		while (j < length && (word_char(p_text[j]) || p_text[j] == '.' || p_text[j] == '-' || p_text[j] == '$')) {
			j++;
		}
		while (j < length && p_text[j] == '\\') {
			j++;
		}
		return j > p_i + 2 && j < length && word_char(p_text[j - 1]) == false && word_char(p_text[j]);
	}
	if (c == 'U' && p_text.substr(p_i, 5) == "Users" && p_i + 5 < length && separator(p_text[p_i + 5]) && !word_char(previous)) {
		return true;
	}
	if (c == '/' && !word_char(previous) && previous != '/' && previous != ':' && previous != '.') {
		if (p_text.substr(p_i, 6) == "/home/") {
			return true;
		}
		// /c/Users style drive mounts.
		if (next >= 'a' && next <= 'z' && after == '/') {
			return true;
		}
	}
	return false;
}

int local_path_end(const String &p_text, int p_start) {
	const int length = p_text.length();
	int end = p_start + 2;
	while (end < length) {
		const char32_t c = p_text[end];
		if (c == '\n' || c == '\r' || c == '"' || c == '\'' || c == ')' || c == '>' || c == ']' || c == '|' || c == '\t') {
			break;
		}
		if (c == ':' && end + 1 < length && p_text[end + 1] == ' ') {
			break;
		}
		end++;
	}
	return end;
}

// ---- Text resources ----------------------------------------------------------------------------------------------

// The end index (exclusive) of a quoted string starting at p_i, or -1 when it does not close.
int quoted_end(const String &p_text, int p_i) {
	const int length = p_text.length();
	int j = p_i + 1;
	while (j < length) {
		if (p_text[j] == '\\') {
			j += 2;
			continue;
		}
		if (p_text[j] == '"') {
			return j + 1;
		}
		j++;
	}
	return -1;
}

struct Header {
	int begin = 0;
	int end = 0;
	String kind;
};

bool header_at(const String &p_text, int p_i, Header &r_header) {
	static const char *kinds[] = { "gd_scene", "gd_resource", "ext_resource", "sub_resource" };
	if (p_text[p_i] != '[' || (p_i > 0 && p_text[p_i - 1] != '\n')) {
		return false;
	}
	for (const char *kind : kinds) {
		const String name = kind;
		if (p_text.substr(p_i + 1, name.length()) != name) {
			continue;
		}
		const int after = p_i + 1 + name.length();
		if (after < p_text.length() && word_char(p_text[after])) {
			continue;
		}
		int line_end = p_text.find_char('\n', p_i);
		if (line_end < 0) {
			line_end = p_text.length();
		}
		int close = -1;
		for (int k = line_end - 1; k > p_i; k--) {
			if (p_text[k] == ']') {
				close = k;
				break;
			}
		}
		if (close < 0) {
			return false;
		}
		r_header.begin = p_i;
		r_header.end = close + 1;
		r_header.kind = name;
		return true;
	}
	return false;
}

Vector<Header> find_headers(const String &p_text) {
	Vector<Header> headers;
	const int length = p_text.length();
	int i = 0;
	while (i < length) {
		const char32_t c = p_text[i];
		Header header;
		if (c == '[' && header_at(p_text, i, header)) {
			headers.push_back(header);
			i = header.end;
		} else if (c == '"') {
			const int end = quoted_end(p_text, i);
			i = end > 0 ? end : i + 1;
		} else if (c == ';') {
			const int end = p_text.find_char('\n', i);
			i = end < 0 ? length : end;
		} else {
			i++;
		}
	}
	return headers;
}

struct Attribute {
	String key;
	int value_begin = 0; // Start of the value, quotes included.
	int value_end = 0;
	String value; // Without the surrounding quotes.
};

String strip_quotes(const String &p_value) {
	int begin = 0;
	int end = p_value.length();
	while (begin < end && p_value[begin] == '"') {
		begin++;
	}
	while (end > begin && p_value[end - 1] == '"') {
		end--;
	}
	return p_value.substr(begin, end - begin);
}

// \b\w+\s*=\s*("..."|[^\s\]]+) across a header, left to right.
Vector<Attribute> parse_attributes(const String &p_header) {
	Vector<Attribute> attributes;
	const int length = p_header.length();
	int i = 0;
	while (i < length) {
		if (!word_char(p_header[i]) || (i > 0 && word_char(p_header[i - 1]))) {
			i++;
			continue;
		}
		int j = i;
		while (j < length && word_char(p_header[j])) {
			j++;
		}
		int k = j;
		while (k < length && is_whitespace(p_header[k])) {
			k++;
		}
		if (k >= length || p_header[k] != '=') {
			i = j;
			continue;
		}
		k++;
		while (k < length && is_whitespace(p_header[k])) {
			k++;
		}
		int value_end = -1;
		if (k < length && p_header[k] == '"') {
			value_end = quoted_end(p_header, k);
		}
		if (value_end < 0) {
			value_end = k;
			while (value_end < length && !is_whitespace(p_header[value_end]) && p_header[value_end] != ']') {
				value_end++;
			}
			if (value_end == k) {
				i = j;
				continue;
			}
		}
		Attribute attribute;
		attribute.key = p_header.substr(i, j - i);
		attribute.value_begin = k;
		attribute.value_end = value_end;
		attribute.value = strip_quotes(p_header.substr(k, value_end - k));
		attributes.push_back(attribute);
		i = value_end;
	}
	return attributes;
}

struct IdTable {
	HashMap<String, String> mapping;
	HashSet<String> used;
};

} // namespace

// ---- Process observation -----------------------------------------------------------------------------------------

namespace {
#ifdef WINDOWS_ENABLED
String process_image_name(DWORD p_pid) {
	String result = "unknown";
	HANDLE process = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, p_pid);
	if (process) {
		wchar_t buffer[4096];
		DWORD size = sizeof(buffer) / sizeof(buffer[0]);
		if (QueryFullProcessImageNameW(process, 0, buffer, &size) && size > 0) {
			// Only the file name leaves this function, never the folder it lives in.
			result = path_basename(String::utf16((const char16_t *)buffer, (int)size));
		}
		CloseHandle(process);
	}
	return result;
}
#endif
} // namespace

RAHSideEffects::ProcessSnapshot RAHSideEffects::process_snapshot() {
	ProcessSnapshot snapshot;
#ifdef WINDOWS_ENABLED
	snapshot.observed = true;
	const DWORD self = GetCurrentProcessId();
	BOOL in_job = FALSE;
	if (IsProcessInJob(GetCurrentProcess(), nullptr, &in_job) && in_job) {
		snapshot.in_job = true;
		JOBOBJECT_BASIC_ACCOUNTING_INFORMATION accounting = {};
		if (QueryInformationJobObject(nullptr, JobObjectBasicAccountingInformation, &accounting, sizeof(accounting), nullptr)) {
			snapshot.has_total = true;
			snapshot.total = accounting.TotalProcesses;
			snapshot.active = accounting.ActiveProcesses;
		}
		const int capacity = 512;
		Vector<uint8_t> buffer;
		buffer.resize(sizeof(JOBOBJECT_BASIC_PROCESS_ID_LIST) + (capacity - 1) * sizeof(ULONG_PTR));
		JOBOBJECT_BASIC_PROCESS_ID_LIST *list = (JOBOBJECT_BASIC_PROCESS_ID_LIST *)buffer.ptrw();
		// ERROR_MORE_DATA still fills the list with the first processes.
		if (QueryInformationJobObject(nullptr, JobObjectBasicProcessIdList, list, (DWORD)buffer.size(), nullptr) || GetLastError() == ERROR_MORE_DATA) {
			for (DWORD i = 0; i < list->NumberOfProcessIdsInList && i < (DWORD)capacity; i++) {
				const DWORD pid = (DWORD)list->ProcessIdList[i];
				if (pid != self) {
					snapshot.images[pid] = process_image_name(pid);
				}
			}
		}
	}
	if (!snapshot.has_total) {
		// Not in a job (or the job cannot be queried): the direct children of the editor.
		HANDLE handle = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
		if (handle != INVALID_HANDLE_VALUE) {
			PROCESSENTRY32W entry = {};
			entry.dwSize = sizeof(entry);
			if (Process32FirstW(handle, &entry)) {
				do {
					if (entry.th32ParentProcessID == self && entry.th32ProcessID != self) {
						snapshot.images[entry.th32ProcessID] = process_image_name(entry.th32ProcessID);
					}
				} while (Process32NextW(handle, &entry));
			}
			CloseHandle(handle);
		}
		snapshot.active = snapshot.images.size();
	}
#endif
	return snapshot;
}

bool RAHSideEffects::ensure_job() {
#ifdef WINDOWS_ENABLED
	BOOL in_job = FALSE;
	if (IsProcessInJob(GetCurrentProcess(), nullptr, &in_job) && in_job) {
		return true;
	}
	static HANDLE job = nullptr;
	if (!job) {
		job = CreateJobObjectW(nullptr, nullptr);
	}
	return job && AssignProcessToJobObject(job, GetCurrentProcess());
#else
	return false;
#endif
}

RAHSideEffects::ProcessDiff RAHSideEffects::process_diff(const ProcessSnapshot &p_before, const ProcessSnapshot &p_after) {
	ProcessDiff diff;
	diff.observed = p_before.observed && p_after.observed;
	if (!diff.observed) {
		return diff;
	}
	Vector<String> images;
	int new_processes = 0;
	for (const KeyValue<int64_t, String> &kv : p_after.images) {
		if (!p_before.images.has(kv.key)) {
			images.push_back(kv.value);
			new_processes++;
		}
	}
	images.sort();
	for (const String &image : images) {
		diff.images.push_back(image);
	}
	if (p_before.has_total && p_after.has_total) {
		// TotalProcesses also counts a child that has already exited again.
		diff.started = (int)MAX<int64_t>(0, p_after.total - p_before.total);
	} else {
		diff.started = new_processes;
	}
	diff.active_delta = (int)(p_after.active - p_before.active);
	return diff;
}

Dictionary RAHSideEffects::ProcessDiff::to_dictionary() const {
	Dictionary result;
	result["observed"] = observed;
	result["started"] = started;
	result["active_delta"] = active_delta;
	result["images"] = images;
	return result;
}

// ---- Transient watcher -------------------------------------------------------------------------------------------

struct RAHSideEffects::Watcher::Impl {
	bool observed = false;
	bool overflow = false;
	bool stopped = false;
	int transient = 0;
	Mutex mutex;
#ifdef WINDOWS_ENABLED
	struct Root {
		String label;
		HANDLE dir = INVALID_HANDLE_VALUE;
		HANDLE event = nullptr;
		OVERLAPPED overlapped = {};
		bool pending = false;
		alignas(8) uint8_t buffer[65536];
	};
	Root roots[3];
	int root_count = 0;
	HANDLE stop_event = nullptr;
	Thread thread;
	bool thread_started = false;
	HashSet<String> created;

	static String key_of(const Root &p_root, const FILE_NOTIFY_INFORMATION *p_info) {
		const String name = String::utf16((const char16_t *)p_info->FileName, (int)(p_info->FileNameLength / sizeof(WCHAR)));
		return (p_root.label + "/" + name.replace("\\", "/")).to_lower();
	}

	bool issue(Root &r_root) {
		ResetEvent(r_root.event);
		r_root.overlapped = {};
		r_root.overlapped.hEvent = r_root.event;
		DWORD bytes = 0;
		r_root.pending = ReadDirectoryChangesW(r_root.dir, r_root.buffer, sizeof(r_root.buffer), TRUE, FILE_NOTIFY_CHANGE_FILE_NAME, &bytes, &r_root.overlapped, nullptr) != FALSE;
		return r_root.pending;
	}

	// Handles one completed read. Returns false when the root cannot be watched any more.
	bool process(Root &r_root) {
		DWORD bytes = 0;
		const BOOL ok = GetOverlappedResult(r_root.dir, &r_root.overlapped, &bytes, FALSE);
		r_root.pending = false;
		if (!ok) {
			return false;
		}
		MutexLock lock(mutex);
		if (bytes == 0) {
			// The buffer overflowed: some events were lost.
			overflow = true;
			return true;
		}
		const uint8_t *cursor = r_root.buffer;
		for (;;) {
			const FILE_NOTIFY_INFORMATION *info = (const FILE_NOTIFY_INFORMATION *)cursor;
			const String key = key_of(r_root, info);
			switch (info->Action) {
				case FILE_ACTION_ADDED:
				case FILE_ACTION_RENAMED_NEW_NAME: {
					if (created.size() < 200000) {
						created.insert(key);
					} else {
						overflow = true;
					}
				} break;
				case FILE_ACTION_REMOVED:
				case FILE_ACTION_RENAMED_OLD_NAME: {
					if (created.has(key)) {
						created.erase(key);
						transient++;
					}
				} break;
				default:
					break;
			}
			if (info->NextEntryOffset == 0) {
				break;
			}
			cursor += info->NextEntryOffset;
		}
		return true;
	}

	static void run(void *p_user) {
		Impl *self = (Impl *)p_user;
		for (;;) {
			HANDLE handles[4];
			Root *active[3];
			int count = 0;
			handles[count++] = self->stop_event;
			int actives = 0;
			for (int i = 0; i < self->root_count; i++) {
				if (self->roots[i].pending) {
					handles[count++] = self->roots[i].event;
					active[actives++] = &self->roots[i];
				}
			}
			if (actives == 0) {
				break;
			}
			const DWORD wait = WaitForMultipleObjects(count, handles, FALSE, INFINITE);
			if (wait == WAIT_OBJECT_0 || wait >= WAIT_OBJECT_0 + (DWORD)count) {
				break;
			}
			Root &root = *active[wait - WAIT_OBJECT_0 - 1];
			if (self->process(root)) {
				// The read was consumed: watch again. A root that cannot be re-armed (or failed) drops out.
				self->issue(root);
			}
		}
		// Final drain of events that arrived before the stop, then cancel what is left.
		for (int i = 0; i < self->root_count; i++) {
			Root &root = self->roots[i];
			if (root.pending && HasOverlappedIoCompleted(&root.overlapped)) {
				self->process(root);
			}
		}
		for (int i = 0; i < self->root_count; i++) {
			Root &root = self->roots[i];
			if (root.pending) {
				CancelIoEx(root.dir, &root.overlapped);
				DWORD bytes = 0;
				GetOverlappedResult(root.dir, &root.overlapped, &bytes, TRUE);
				root.pending = false;
			}
		}
	}
#endif
};

RAHSideEffects::Watcher::Watcher() {
	impl = memnew(Impl);
#ifdef WINDOWS_ENABLED
	const Vector<EnvRoot> candidates = env_roots();
	Vector<EnvRoot> roots;
	for (const EnvRoot &candidate : candidates) {
		// A root inside another watched root is already seen by it (TEMP is usually below LOCALAPPDATA).
		bool nested = false;
		for (const EnvRoot &other : candidates) {
			if (is_under(candidate.path, other.path)) {
				nested = true;
			}
		}
		if (!nested && roots.size() < 3) {
			roots.push_back(candidate);
		}
	}
	impl->stop_event = CreateEventW(nullptr, TRUE, FALSE, nullptr);
	if (!impl->stop_event) {
		return;
	}
	for (const EnvRoot &root : roots) {
		Impl::Root &slot = impl->roots[impl->root_count];
		slot.label = root.label;
		slot.dir = CreateFileW((LPCWSTR)root.path.utf16().get_data(), FILE_LIST_DIRECTORY, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OVERLAPPED, nullptr);
		if (slot.dir == INVALID_HANDLE_VALUE) {
			continue;
		}
		slot.event = CreateEventW(nullptr, TRUE, FALSE, nullptr);
		if (!slot.event || !impl->issue(slot)) {
			if (slot.event) {
				CloseHandle(slot.event);
				slot.event = nullptr;
			}
			CloseHandle(slot.dir);
			slot.dir = INVALID_HANDLE_VALUE;
			continue;
		}
		impl->root_count++;
	}
	if (impl->root_count > 0) {
		impl->observed = true;
		impl->thread.start(&Impl::run, impl);
		impl->thread_started = true;
	}
#endif
}

void RAHSideEffects::Watcher::stop() {
	if (!impl || impl->stopped) {
		return;
	}
	impl->stopped = true;
#ifdef WINDOWS_ENABLED
	if (impl->thread_started) {
		SetEvent(impl->stop_event);
		impl->thread.wait_to_finish();
		impl->thread_started = false;
	}
	for (int i = 0; i < impl->root_count; i++) {
		Impl::Root &root = impl->roots[i];
		if (root.dir != INVALID_HANDLE_VALUE) {
			if (root.pending) {
				// The thread never ran (or exited early): cancel here, with the buffer still alive.
				CancelIoEx(root.dir, &root.overlapped);
				DWORD bytes = 0;
				GetOverlappedResult(root.dir, &root.overlapped, &bytes, TRUE);
				root.pending = false;
			}
			CloseHandle(root.dir);
			root.dir = INVALID_HANDLE_VALUE;
		}
		if (root.event) {
			CloseHandle(root.event);
			root.event = nullptr;
		}
	}
	if (impl->stop_event) {
		CloseHandle(impl->stop_event);
		impl->stop_event = nullptr;
	}
#endif
}

RAHSideEffects::Watcher::~Watcher() {
	stop();
	memdelete(impl);
	impl = nullptr;
}

bool RAHSideEffects::Watcher::transient_observed() const {
	return impl && impl->observed;
}

int RAHSideEffects::Watcher::transient_count() const {
	if (!impl) {
		return 0;
	}
	MutexLock lock(impl->mutex);
	return impl->transient;
}

bool RAHSideEffects::Watcher::overflowed() const {
	if (!impl) {
		return false;
	}
	MutexLock lock(impl->mutex);
	return impl->overflow;
}

// ---- Snapshots and diffs -----------------------------------------------------------------------------------------

RAHSideEffects::Snapshot RAHSideEffects::snapshot() {
	return snapshot(Options());
}

RAHSideEffects::Snapshot RAHSideEffects::snapshot(const Options &p_options) {
	Snapshot snapshot;
	const auto budget = [&]() {
		Budget result;
		result.entries = p_options.limits.max_entries;
		result.bytes = p_options.limits.max_bytes;
		result.file_bytes = p_options.limits.max_file_bytes;
		return result;
	};
	OS *os = OS::get_singleton();
	if (p_options.workspace) {
		Budget scan = budget();
		HashSet<String> none;
		scan_folder("res://", "res://", 0, SCAN_WORKSPACE, none, snapshot.workspace, &snapshot.cache, scan);
		snapshot.limited = snapshot.limited || scan.limited;
	}
	if (p_options.user && os) {
		Budget scan = budget();
		HashSet<String> none;
		scan_folder("user://", "user://", 0, SCAN_PLAIN, none, snapshot.user, nullptr, scan);
		snapshot.limited = snapshot.limited || scan.limited;
	}
	if (p_options.env_folders && os) {
		const Vector<EnvRoot> roots = env_roots();
		ProjectSettings *settings = ProjectSettings::get_singleton();
		for (const EnvRoot &root : roots) {
			// The other roots, the user data folder and the project are scanned on their own.
			HashSet<String> skip;
			for (const EnvRoot &other : roots) {
				if (other.path != root.path) {
					skip.insert(simple_key(other.path));
				}
			}
			skip.insert(simple_key(os->get_user_data_dir()));
			if (settings) {
				skip.insert(simple_key(settings->get_resource_path()));
			}
			Budget scan = budget();
			scan_folder(root.path, root.label, 0, SCAN_PLAIN, skip, root.area == AREA_TEMP ? snapshot.temp : snapshot.appdata, nullptr, scan);
			snapshot.limited = snapshot.limited || scan.limited;
		}
	}
	snapshot.process = process_snapshot();
	return snapshot;
}

RAHSideEffects::Diff RAHSideEffects::diff(const Snapshot &p_before, const Snapshot &p_after, Watcher *p_watcher) {
	Diff result;
	result.limited = p_before.limited || p_after.limited;
	diff_maps(p_before.workspace, p_after.workspace, result.workspace);
	diff_maps(p_before.user, p_after.user, result.user);
	diff_maps(p_before.appdata, p_after.appdata, result.appdata);
	diff_maps(p_before.temp, p_after.temp, result.temp_persistent);
	sort_section(result.workspace);
	sort_section(result.user);
	sort_section(result.appdata);
	sort_section(result.temp_persistent);
	Section cache;
	diff_maps(p_before.cache, p_after.cache, cache);
	result.cache_added = cache.added.size();
	result.cache_changed = cache.changed.size();
	result.cache_deleted = cache.deleted.size();
	result.process = process_diff(p_before.process, p_after.process);
	if (p_watcher) {
		p_watcher->stop();
		result.transient_observed = p_watcher->transient_observed();
		result.transient_count = p_watcher->transient_count();
		result.transient_overflow = p_watcher->overflowed();
	}
	return result;
}

bool RAHSideEffects::Diff::is_empty() const {
	return workspace.is_empty() && user.is_empty() && appdata.is_empty() && temp_persistent.is_empty() && transient_count == 0 && process.started == 0;
}

bool RAHSideEffects::Diff::has_destructive_changes() const {
	const auto destructive = [](const Section &p_section) {
		return !p_section.deleted.is_empty() || !p_section.changed.is_empty();
	};
	return destructive(workspace) || destructive(user) || destructive(appdata) || destructive(temp_persistent);
}

Dictionary RAHSideEffects::Section::to_dictionary() const {
	Dictionary result;
	result["added"] = changes_to_array(added);
	result["changed"] = changes_to_array(changed);
	result["deleted"] = changes_to_array(deleted);
	return result;
}

Dictionary RAHSideEffects::Diff::to_dictionary() const {
	Dictionary result;
	result["limited"] = limited;
	result["workspace"] = workspace.to_dictionary();
	result["user"] = user.to_dictionary();
	result["appdata"] = appdata.to_dictionary();
	Dictionary temp;
	temp["persistent"] = temp_persistent.to_dictionary();
	temp["transient"] = transient_count;
	temp["transient_observed"] = transient_observed;
	if (transient_overflow) {
		temp["transient_overflow"] = true;
	}
	result["temp"] = temp;
	Dictionary cache;
	cache["added"] = cache_added;
	cache["changed"] = cache_changed;
	cache["deleted"] = cache_deleted;
	result["cache"] = cache;
	result["process"] = process.to_dictionary();
	return result;
}

// ---- Editor noise ------------------------------------------------------------------------------------------------

namespace {
// True for the engine's own log file names, in lower case and without a folder: godot.log, redot.log, and the copies the
// rotating logger keeps of them, named <base><YYYY-MM-DD>T<HH.MM.SS>.log (RotatedFileLogger::rotate_file). Nothing else
// that starts with the engine's name: not godot_addon.log, not redot-notes.log, not redot_custom.txt.
bool engine_log_name(const String &p_name) {
	static const char *extension = ".log";
	if (!p_name.ends_with(extension)) {
		return false;
	}
	const String stem = p_name.substr(0, p_name.length() - 4);
	if (!stem.begins_with("godot") && !stem.begins_with("redot")) {
		return false;
	}
	const String stamp = stem.substr(5);
	if (stamp.is_empty()) {
		return true;
	}
	static const char *pattern = "dddd-dd-ddtdd.dd.dd"; // d: a digit. The label is lower case, so the T is a t.
	if (stamp.length() != 19) {
		return false;
	}
	for (int i = 0; i < 19; i++) {
		if (pattern[i] == 'd' ? !is_digit(stamp[i]) : stamp[i] != char32_t(pattern[i])) {
			return false;
		}
	}
	return true;
}
} // namespace

bool RAHSideEffects::is_editor_noise(const String &p_label) {
	const String label = p_label.replace("\\", "/").to_lower();
	if (label.begins_with("res://")) {
		// The workspace is never noise, except the editor's cache that a scan could not skip.
		return label.begins_with("res://.godot/");
	}
	// The editor's own project cache folder, anchored at the root (never a subfolder named .godot/editor/).
	if (label.begins_with(".godot/") || label.begins_with("user://.godot/editor/")) {
		return true;
	}
	// The editor's own folder: Redot or Godot directly inside APPDATA, LOCALAPPDATA or TEMP.
	const PackedStringArray parts = label.split("/");
	const bool editor_folder = parts.size() >= 3 && (parts[0] == "appdata" || parts[0] == "localappdata" || parts[0] == "temp") && (parts[1] == "redot" || parts[1] == "godot");
	// The editor's bookkeeping files, by name, directly inside that folder and nowhere else (in the project they live
	// in .godot/editor/, which is covered above). A file of the same name in a subfolder, in user:// or in another
	// program's folder is somebody else's.
	if (editor_folder && parts.size() == 3) {
		static const char *names[] = {
			"editor_layout.cfg",
			"project_metadata.cfg",
			"script_editor_cache.cfg",
			"filesystem_cache10",
		};
		for (const char *noisy : names) {
			if (parts[2] == noisy) {
				return true;
			}
		}
	}
	// The engine's log file and the timestamped copies it rotates to, directly inside user://logs/ and nowhere else.
	// Any other *.log, and any other name that merely starts like the engine's, is an add-on's.
	static const char *log_folder = "user://logs/";
	if (label.begins_with(log_folder) && engine_log_name(label.substr(String(log_folder).length()))) {
		return true;
	}
	// The editor's thumbnail and editor_data caches: only directly inside the editor's own folder. A thumbnails/ or
	// editor_data/cache/ folder or a *.thumb file anywhere else is not covered.
	if (editor_folder && parts.size() >= 4 && parts[2] == "thumbnails") {
		return true;
	}
	if (editor_folder && parts.size() >= 5 && parts[2] == "editor_data" && parts[3] == "cache") {
		return true;
	}
	return false;
}

void RAHSideEffects::subtract_noise(Diff &r_diff) {
	subtract_noise(r_diff, Diff());
}

namespace {
void subtract_section(RAHSideEffects::Section &r_section, const RAHSideEffects::Section &p_calibration) {
	const auto filter = [&](Vector<RAHSideEffects::Change> &r_changes, const Vector<RAHSideEffects::Change> &p_same) {
		Vector<RAHSideEffects::Change> kept;
		for (const RAHSideEffects::Change &change : r_changes) {
			bool noise = RAHSideEffects::is_editor_noise(change.path);
			for (const RAHSideEffects::Change &other : p_same) {
				// The same work with no operation made the same change: the editor did it, not the operation.
				if (other.path == change.path && other.after == change.after) {
					noise = true;
				}
			}
			if (!noise) {
				kept.push_back(change);
			}
		}
		r_changes = kept;
	};
	filter(r_section.added, p_calibration.added);
	filter(r_section.changed, p_calibration.changed);
	filter(r_section.deleted, p_calibration.deleted);
}
} // namespace

void RAHSideEffects::subtract_noise(Diff &r_diff, const Diff &p_calibration) {
	subtract_section(r_diff.workspace, p_calibration.workspace);
	subtract_section(r_diff.user, p_calibration.user);
	subtract_section(r_diff.appdata, p_calibration.appdata);
	subtract_section(r_diff.temp_persistent, p_calibration.temp_persistent);
	r_diff.cache_added = MAX(0, r_diff.cache_added - p_calibration.cache_added);
	r_diff.cache_changed = MAX(0, r_diff.cache_changed - p_calibration.cache_changed);
	r_diff.cache_deleted = MAX(0, r_diff.cache_deleted - p_calibration.cache_deleted);
	r_diff.transient_count = MAX(0, r_diff.transient_count - p_calibration.transient_count);
	r_diff.process.started = MAX(0, r_diff.process.started - p_calibration.process.started);
	r_diff.process.active_delta = r_diff.process.active_delta - p_calibration.process.active_delta;
	PackedStringArray images;
	Vector<String> remaining;
	for (const String &image : p_calibration.process.images) {
		remaining.push_back(image);
	}
	for (const String &image : r_diff.process.images) {
		const int found = remaining.find(image);
		if (found >= 0) {
			remaining.remove_at(found);
		} else {
			images.push_back(image);
		}
	}
	r_diff.process.images = images;
}

// ---- Derived flags (M6D-D9) --------------------------------------------------------------------------------------

Dictionary RAHSideEffects::derive_capabilities(const Array &p_declared_requires, const String &p_mode, const Vector<Diff> &p_diffs, const Array &p_settings_diffs, const Array &p_undo_actions, bool p_idempotent_ok, bool p_destructive, bool p_declared_read_only) {
	HashSet<String> needs;
	for (const Variant &item : p_declared_requires) {
		needs.insert(String(item));
	}
	bool changed = !p_settings_diffs.is_empty() || !p_undo_actions.is_empty();
	bool destructive = p_destructive;
	// An incomplete measurement (a scan stopped at a bound) is a lower bound: it proves nothing is unchanged.
	bool any_limited = false;
	bool processes_unobserved = false;
	for (const Diff &diff : p_diffs) {
		any_limited = any_limited || diff.limited;
		processes_unobserved = processes_unobserved || !diff.process.observed;
		if (diff.process.started > 0) {
			needs.insert("external_process");
		}
		if (diff.has_external_writes()) {
			needs.insert("external_side_effects");
		}
		if (!diff.workspace.is_empty() || diff.has_external_writes() || diff.process.started > 0) {
			changed = true;
		}
		if (diff.has_destructive_changes()) {
			destructive = true;
		}
	}
	if (p_mode == "gpu") {
		needs.insert("gpu");
	}
	for (const Variant &item : p_settings_diffs) {
		const Dictionary setting = item;
		if (bool(setting.get("restart", false))) {
			needs.insert("restart");
		}
	}
	Vector<String> sorted;
	for (const String &name : needs) {
		sorted.push_back(name);
	}
	sorted.sort();
	Array required;
	for (const String &name : sorted) {
		required.push_back(name);
	}
	const bool read_only = p_declared_read_only && !changed && !any_limited && !processes_unobserved;
	Dictionary annotations;
	annotations["readOnlyHint"] = read_only;
	annotations["destructiveHint"] = !read_only && destructive;
	// Idempotence needs the same whole measurement: a second application that started a child process nobody could see
	// is not known to have changed nothing.
	annotations["idempotentHint"] = p_idempotent_ok && !any_limited && !processes_unobserved;
	Dictionary result;
	result["requires"] = required;
	result["annotations"] = annotations;
	return result;
}

// ---- Text resources ----------------------------------------------------------------------------------------------

String RAHSideEffects::normalize_text_resource(const String &p_text, const String &p_extension) {
	const String extension = p_extension.trim_prefix(".").to_lower();
	if (extension != "tscn" && extension != "tres") {
		return p_text;
	}
	const String text = p_text.replace("\r\n", "\n");
	const Vector<Header> headers = find_headers(text);
	HashMap<String, String> uids;
	IdTable ext_ids;
	IdTable sub_ids;
	const auto uid_for = [&](const String &p_uid) -> String {
		HashMap<String, String>::Iterator found = uids.find(p_uid);
		if (found) {
			return found->value;
		}
		const String placeholder = "<new-uid-" + itos(uids.size() + 1) + ">";
		uids[p_uid] = placeholder;
		return placeholder;
	};
	// Pass 1: numbering in declaration order. An ext_resource id with no "_" is a plain counter and stays as it is.
	for (const Header &header : headers) {
		const String head = text.substr(header.begin, header.end - header.begin);
		String uid;
		String id;
		bool has_uid = false;
		bool has_id = false;
		for (const Attribute &attribute : parse_attributes(head)) {
			if (attribute.key == "uid") {
				uid = attribute.value;
				has_uid = true;
			} else if (attribute.key == "id") {
				id = attribute.value;
				has_id = true;
			}
		}
		if (has_uid) {
			(void)uid_for(uid);
		}
		IdTable *table = header.kind == "ext_resource" ? &ext_ids : header.kind == "sub_resource" ? &sub_ids : nullptr;
		if (!table || !has_id) {
			continue;
		}
		if (header.kind == "ext_resource" && !id.contains("_")) {
			continue;
		}
		if (table->mapping.has(id)) {
			continue;
		}
		const String prefix = id.get_slicec('_', 0);
		const String marker = header.kind == "ext_resource" ? "e" : "s";
		int number = table->mapping.size() + 1;
		String candidate = prefix + "_<" + marker + "-" + itos(number) + ">";
		while (table->used.has(candidate)) {
			number++;
			candidate = prefix + "_<" + marker + "-" + itos(number) + ">";
		}
		table->mapping[id] = candidate;
		table->used.insert(candidate);
	}
	// Pass 2: rewrite the attributes of every header.
	String rewritten;
	int cursor = 0;
	for (const Header &header : headers) {
		rewritten += text.substr(cursor, header.begin - cursor);
		const String head = text.substr(header.begin, header.end - header.begin);
		IdTable *table = header.kind == "ext_resource" ? &ext_ids : header.kind == "sub_resource" ? &sub_ids : nullptr;
		String out_head;
		int head_cursor = 0;
		for (const Attribute &attribute : parse_attributes(head)) {
			String replacement;
			bool replace = false;
			if (attribute.key == "uid") {
				replacement = uid_for(attribute.value);
				replace = true;
			} else if (attribute.key == "id" && table && table->mapping.has(attribute.value)) {
				replacement = table->mapping[attribute.value];
				replace = true;
			}
			if (replace) {
				out_head += head.substr(head_cursor, attribute.value_begin - head_cursor) + "\"" + replacement + "\"";
				head_cursor = attribute.value_end;
			}
		}
		out_head += head.substr(head_cursor);
		rewritten += out_head;
		cursor = header.end;
	}
	rewritten += text.substr(cursor);
	// Pass 3: references outside strings and comments, then any uid://... left in a value.
	String result;
	const int length = rewritten.length();
	int i = 0;
	while (i < length) {
		const char32_t c = rewritten[i];
		if (c == '"') {
			int end = quoted_end(rewritten, i);
			if (end < 0) {
				end = i + 1;
			}
			String literal = rewritten.substr(i, end - i);
			// A uid inside a value is as random as one in a header.
			int at = literal.find("uid://");
			while (at >= 0) {
				int stop = at + 6;
				while (stop < literal.length() && ((literal[stop] >= 'a' && literal[stop] <= 'z') || (literal[stop] >= '0' && literal[stop] <= '9'))) {
					stop++;
				}
				if (stop > at + 6) {
					const String placeholder = uid_for(literal.substr(at, stop - at));
					literal = literal.substr(0, at) + placeholder + literal.substr(stop);
					at = literal.find("uid://", at + placeholder.length());
				} else {
					at = literal.find("uid://", at + 6);
				}
			}
			result += literal;
			i = end;
			continue;
		}
		if (c == ';') {
			int end = rewritten.find_char('\n', i);
			if (end < 0) {
				end = length;
			}
			result += rewritten.substr(i, end - i);
			i = end;
			continue;
		}
		if ((c == 'E' || c == 'S') && (i == 0 || !word_char(rewritten[i - 1]))) {
			const bool external = rewritten.substr(i, 11) == "ExtResource";
			const bool sub = rewritten.substr(i, 11) == "SubResource";
			int j = i + 11;
			if ((external || sub) && j < length && rewritten[j] == '(') {
				j++;
				while (j < length && is_whitespace(rewritten[j])) {
					j++;
				}
				if (j < length && rewritten[j] == '"') {
					// \b(ExtResource|SubResource)\(\s*"([^"\\]+)"\s*\)
					int k = j + 1;
					while (k < length && rewritten[k] != '"' && rewritten[k] != '\\') {
						k++;
					}
					int after = k + 1;
					while (k < length && rewritten[k] == '"' && after < length && is_whitespace(rewritten[after])) {
						after++;
					}
					if (k < length && rewritten[k] == '"' && k > j + 1 && after < length && rewritten[after] == ')') {
						const String id = rewritten.substr(j + 1, k - j - 1);
						IdTable &table = external ? ext_ids : sub_ids;
						HashMap<String, String>::Iterator found = table.mapping.find(id);
						const String body = rewritten.substr(i, after + 1 - i);
						result += found ? body.replace("\"" + id + "\"", "\"" + found->value + "\"") : body;
						i = after + 1;
						continue;
					}
				}
			}
		}
		result += String::chr(c);
		i++;
	}
	return result;
}

// ---- Path hygiene ------------------------------------------------------------------------------------------------

bool RAHSideEffects::contains_local_path(const String &p_text) {
	for (int i = 0; i < p_text.length(); i++) {
		if (local_path_starts(p_text, i)) {
			return true;
		}
	}
	return false;
}

bool RAHSideEffects::bytes_contain_local_path(const Vector<uint8_t> &p_bytes) {
	const int size = p_bytes.size();
	if (size == 0) {
		return false;
	}
	const uint8_t *bytes = p_bytes.ptr();
	// One byte per character: every local path pattern is ASCII, so this finds it in ASCII and UTF-8 text alike (a
	// multi-byte UTF-8 sequence becomes characters above 0x7f, which no pattern contains).
	{
		String text;
		text.resize_uninitialized(size + 1);
		char32_t *out = text.ptrw();
		for (int i = 0; i < size; i++) {
			out[i] = bytes[i] ? char32_t(bytes[i]) : char32_t(' ');
		}
		out[size] = 0;
		if (contains_local_path(text)) {
			return true;
		}
	}
	// UTF-16LE, both alignments (a blob may start mid-way into a text).
	for (int offset = 0; offset < 2 && offset + 1 < size; offset++) {
		const int count = (size - offset) / 2;
		String text;
		text.resize_uninitialized(count + 1);
		char32_t *out = text.ptrw();
		for (int i = 0; i < count; i++) {
			const char32_t c = char32_t(bytes[offset + 2 * i]) | (char32_t(bytes[offset + 2 * i + 1]) << 8);
			out[i] = c && (c < 0xd800 || c > 0xdfff) ? c : char32_t(' ');
		}
		out[count] = 0;
		if (contains_local_path(text)) {
			return true;
		}
	}
	return false;
}

String RAHSideEffects::redact_log_line(const String &p_line) {
	String result;
	const int length = p_line.length();
	int i = 0;
	while (i < length) {
		const char32_t c = p_line[i];
		const char32_t previous = i > 0 ? p_line[i - 1] : 0;
		if (local_path_starts(p_line, i)) {
			result += "<abs>";
			i = local_path_end(p_line, i);
			continue;
		}
		if (c == '0' && i + 2 < length && p_line[i + 1] == 'x' && hex_char(p_line[i + 2]) && !word_char(previous)) {
			int end = i + 2;
			while (end < length && hex_char(p_line[end])) {
				end++;
			}
			result += "<addr>";
			i = end;
			continue;
		}
		if (c == '@' && i + 1 < length && ((p_line[i + 1] >= 'A' && p_line[i + 1] <= 'Z') || (p_line[i + 1] >= 'a' && p_line[i + 1] <= 'z'))) {
			// @Class@123 auto-names.
			int end = i + 1;
			while (end < length && word_char(p_line[end])) {
				end++;
			}
			int digits = end + 1;
			if (end < length && p_line[end] == '@' && digits < length && p_line[digits] >= '0' && p_line[digits] <= '9') {
				while (digits < length && p_line[digits] >= '0' && p_line[digits] <= '9') {
					digits++;
				}
				result += p_line.substr(i, end + 1 - i) + "<n>";
				i = digits;
				continue;
			}
		}
		if (c == '#' && word_char(previous)) {
			// <Class#123456789>: an object instance id.
			int end = i + 1;
			if (end < length && p_line[end] == '-') {
				end++;
			}
			const int digits_start = end;
			while (end < length && p_line[end] >= '0' && p_line[end] <= '9') {
				end++;
			}
			if (end - digits_start >= 3) {
				result += "#<id>";
				i = end;
				continue;
			}
		}
		result += String::chr(c);
		i++;
	}
	return result;
}

String RAHSideEffects::file_sha256(const String &p_abs_path) {
	return FileAccess::get_sha256(p_abs_path);
}

String RAHSideEffects::text_sha256(const String &p_text) {
	return p_text.sha256_text();
}
