/**************************************************************************/
/*  Redot Application Harness (RAH). MIT License. See LICENSE.            */
/**************************************************************************/

#include "rah_export_tools.h"
#include "rah_data.gen.h"
#include "rah_game.h"
#include "rah_log_capture.h"
#include "rah_live.h"

#include "rah_game_tools.h"
#include "rah_read_support.h"
#include "rah_registry.h"
#include "rah_scene_context.h"
#include "core/config/project_settings.h"
#include "core/extension/gdextension_library_loader.h"
#include "core/io/config_file.h"
#include "core/io/dir_access.h"
#include "core/io/file_access.h"
#include "core/io/json.h"
#include "core/io/marshalls.h"
#include "core/io/resource_uid.h"
#include "core/os/os.h"
#include "core/version.h"
#include "editor/editor_node.h"
#include "editor/export/editor_export.h"
#include "editor/export/editor_export_platform.h"
#include "editor/export/editor_export_preset.h"
#include "editor/run/editor_run_bar.h"
#include "main/main.h"

#include <cmath>
#include <limits>

#ifdef WINDOWS_ENABLED
#include <windows.h>
#endif

using Read = RAHReadSupport;

namespace {
const int MAX_LOG_LINES = 2000;
const int MAX_LOG_LINE = 16384;
const int MAX_DIAGNOSTICS = 1000;
const int MAX_FILES = 512;
const int MAX_MESSAGES = 200;
// A log larger than head plus tail is read as its head and its tail only.
const int64_t LOG_HEAD_BYTES = 2 * 1024 * 1024;
const int64_t LOG_TAIL_BYTES = 512 * 1024;

// Redot 26.3 exports the UID cache verbatim. Its live map iterates in edit
// order, which can differ from the cold import of exactly the same sources.
// Sort complete records without changing their bytes or the live UID map.
bool save_export_uids(const String &p_path) {
	if (ResourceUID::get_singleton()->save_to_cache() != OK) { return false; }
	Ref<FileAccess> file = FileAccess::open(p_path, FileAccess::READ_WRITE);
	if (file.is_null()) { return false; }
	const PackedByteArray bytes = file->get_buffer(file->get_length());
	if (bytes.size() < 4 || uint64_t(bytes.size()) != file->get_length()) { return false; }
	struct Entry {
		String path;
		uint64_t id;
		int64_t start;
		int64_t length;
		bool operator<(const Entry &p_other) const {
			return path == p_other.path ? id < p_other.id : path < p_other.path;
		}
	};
	Vector<Entry> entries;
	const uint32_t count = decode_uint32(bytes.ptr());
	int64_t pos = 4;
	for (uint32_t i = 0; i < count; i++) {
		if (bytes.size() - pos < 12) { return false; }
		const uint8_t *record = bytes.ptr() + pos;
		const int64_t length = decode_uint32(record + 8);
		if (length > bytes.size() - pos - 12) { return false; }
		entries.push_back({ String::utf8((const char *)record + 12, length), decode_uint64(record), pos, length + 12 });
		pos += length + 12;
	}
	if (pos != bytes.size()) { return false; }
	entries.sort();
	file->seek(4);
	for (const Entry &entry : entries) {
		if (!file->store_buffer(bytes.ptr() + entry.start, entry.length)) { return false; }
	}
	file->flush();
	return file->get_error() == OK;
}
const int LOG_HEAD_LINES = 1000;
const int LOG_TAIL_LINES = 1000;
const int MAX_TREE_ENTRIES = 100000;
const int MAX_SCAN_ENTRIES = 1000000;

Dictionary field(const String &p_type) {
	Dictionary result;
	result["type"] = p_type;
	return result;
}

Dictionary bad(const String &p_field) {
	return Read::error("bad_argument", "invalid " + Read::safe_text(p_field));
}

bool number(const Variant &p_value, double p_min, double p_max) {
	return p_value.is_num() && std::isfinite(double(p_value)) && double(p_value) >= p_min && double(p_value) <= p_max;
}

// True when a Windows path segment names a legacy device.
bool reserved_name(const String &p_segment) {
	const String stem = p_segment.get_slicec('.', 0).to_upper();
	if (stem == "CON" || stem == "PRN" || stem == "AUX" || stem == "NUL") { return true; }
	if ((stem.begins_with("COM") || stem.begins_with("LPT")) && stem.length() == 4 && stem[3] >= '0' && stem[3] <= '9') { return true; }
	return false;
}

bool has_link(const String &p_path) {
	Ref<DirAccess> access = DirAccess::create(DirAccess::ACCESS_FILESYSTEM);
	return access.is_null() || access->is_link(p_path);
}

// Decodes UTF-8 without engine diagnostics: invalid or NUL bytes become U+FFFD.
String lossy_utf8(const uint8_t *p_bytes, int64_t p_size) {
	String out;
	int64_t i = 0;
	while (i < p_size) {
		const uint8_t b = p_bytes[i];
		int extra = 0;
		uint32_t code = 0;
		if (b == 0) { out += String::chr(0xFFFD); i++; continue; }
		if (b < 0x80) { out += String::chr(b); i++; continue; }
		if (b >= 0xC2 && b <= 0xDF) { extra = 1; code = b & 0x1F; }
		else if (b >= 0xE0 && b <= 0xEF) { extra = 2; code = b & 0x0F; }
		else if (b >= 0xF0 && b <= 0xF4) { extra = 3; code = b & 0x07; }
		else { out += String::chr(0xFFFD); i++; continue; }
		bool ok = i + extra < p_size;
		for (int k = 1; ok && k <= extra; k++) {
			if ((p_bytes[i + k] & 0xC0) != 0x80) { ok = false; break; }
			code = (code << 6) | (p_bytes[i + k] & 0x3F);
		}
		if (ok && ((extra == 2 && code < 0x800) || (extra == 3 && code < 0x10000) || code > 0x10FFFF || (code >= 0xD800 && code <= 0xDFFF))) { ok = false; }
		if (!ok) { out += String::chr(0xFFFD); i++; continue; }
		out += String::chr(code);
		i += extra + 1;
	}
	return out;
}

void list_files(const String &p_root, const String &p_prefix, Vector<String> &r_files, bool &r_truncated) {
	Ref<DirAccess> access = DirAccess::open(p_root.path_join(p_prefix));
	if (access.is_null()) { return; }
	PackedStringArray files, folders;
	access->list_dir_begin();
	String name = access->get_next();
	while (!name.is_empty()) {
		if (name != "." && name != "..") {
			if (access->current_is_dir()) { folders.push_back(name); }
			else { files.push_back(name); }
		}
		name = access->get_next();
	}
	access->list_dir_end();
	files.sort();
	folders.sort();
	for (const String &file : files) {
		if (r_files.size() >= MAX_FILES) { r_truncated = true; return; }
		r_files.push_back(p_prefix.is_empty() ? file : p_prefix + "/" + file);
	}
	for (const String &folder : folders) {
		list_files(p_root, p_prefix.is_empty() ? folder : p_prefix + "/" + folder, r_files, r_truncated);
	}
}
} // namespace

RAHExportTools *RAHExportTools::singleton = nullptr;

RAHExportTools::RAHExportTools() { singleton = this; }

RAHExportTools::~RAHExportTools() {
	for (TemplatePlayer &player : players) {
		if (player.child.pid) { player.child.terminate(); }
		player.child.close();
	}
	singleton = nullptr;
}

// ---- Child process ----------------------------------------------------------------

int RAHChildProcess::test_containment_failure = 0;

String RAHChildProcess::quote_argument(const String &p_argument) {
	// CommandLineToArgvW: backslashes are literal unless they precede a double quote, where
	// 2n of them mean n backslashes and 2n+1 mean n backslashes and a literal quote.
	bool plain = !p_argument.is_empty();
	for (int i = 0; i < p_argument.length() && plain; i++) {
		const char32_t c = p_argument[i];
		plain = c != ' ' && c != 0x09 && c != 0x0A && c != 0x0B && c != '"';
	}
	if (plain) { return p_argument; }
	String out = "\"";
	int backslashes = 0;
	for (int i = 0; i < p_argument.length(); i++) {
		const char32_t c = p_argument[i];
		if (c == '\\') {
			backslashes++;
			continue;
		}
		if (c == '"') {
			out += String("\\").repeat(backslashes * 2 + 1);
			out += "\"";
		} else {
			out += String("\\").repeat(backslashes);
			out += String::chr(c);
		}
		backslashes = 0;
	}
	out += String("\\").repeat(backslashes * 2);
	out += "\"";
	return out;
}

Error RAHChildProcess::start(const String &p_executable, const Vector<String> &p_arguments, const String &p_working_directory, const Dictionary &p_environment, const Vector<String> &p_scrub_prefixes) {
#ifdef WINDOWS_ENABLED
	String command = quote_argument(p_executable);
	for (const String &argument : p_arguments) { command += " " + quote_argument(argument); }
	Char16String command16 = command.utf16();
	Vector<char16_t> command_buffer;
	command_buffer.resize(command16.length() + 1);
	memcpy(command_buffer.ptrw(), command16.get_data(), (command16.length() + 1) * sizeof(char16_t));

	// Start from this process's environment, then apply the overrides.
	HashMap<String, String> entries; // Upper-case name -> "NAME=value".
	LPWCH block = GetEnvironmentStringsW();
	if (!block) { return ERR_CANT_CREATE; }
	for (const wchar_t *p = block; *p; p += wcslen(p) + 1) {
		const String entry = String::utf16((const char16_t *)p);
		const int equals = entry.find("=", 1);
		if (equals <= 0) { continue; }
		const String upper = entry.substr(0, equals).to_upper();
		bool scrubbed = false;
		for (const String &prefix : p_scrub_prefixes) { scrubbed = scrubbed || upper.begins_with(prefix.to_upper()); }
		if (!scrubbed) { entries[upper] = entry; }
	}
	FreeEnvironmentStringsW(block);
	for (const Variant &key : p_environment.keys()) {
		const String name = key;
		const String value = p_environment[key];
		if (value.is_empty()) { entries.erase(name.to_upper()); }
		else { entries[name.to_upper()] = name + "=" + value; }
	}
	Vector<String> names;
	for (const KeyValue<String, String> &entry : entries) { names.push_back(entry.key); }
	names.sort();
	Vector<char16_t> environment;
	for (const String &name : names) {
		const Char16String entry16 = entries[name].utf16();
		for (int i = 0; i < entry16.length(); i++) { environment.push_back(entry16[i]); }
		environment.push_back(0);
	}
	environment.push_back(0);
	if (environment.size() < 2) { environment.push_back(0); }

	STARTUPINFOW startup = {};
	startup.cb = sizeof(startup);
	startup.dwFlags = STARTF_USESHOWWINDOW;
	startup.wShowWindow = SW_HIDE;
	PROCESS_INFORMATION information = {};
	const Char16String directory16 = p_working_directory.utf16();
	if (!CreateProcessW(nullptr, (LPWSTR)command_buffer.ptrw(), nullptr, nullptr, FALSE, CREATE_SUSPENDED | CREATE_NO_WINDOW | CREATE_UNICODE_ENVIRONMENT | CREATE_NEW_PROCESS_GROUP, environment.ptrw(), p_working_directory.is_empty() ? nullptr : (LPCWSTR)directory16.get_data(), &startup, &information)) {
		return ERR_CANT_CREATE;
	}
	// The process is still suspended: it runs only once it belongs to a kill-on-close job.
	job = test_containment_failure == 1 ? nullptr : CreateJobObjectW(nullptr, nullptr);
	JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits = {};
	limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
	contained = job && test_containment_failure != 2 && SetInformationJobObject((HANDLE)job, JobObjectExtendedLimitInformation, &limits, sizeof(limits)) &&
			test_containment_failure != 3 && AssignProcessToJobObject((HANDLE)job, information.hProcess);
	if (!contained) {
		if (job) {
			CloseHandle((HANDLE)job);
			job = nullptr;
		}
		TerminateProcess(information.hProcess, 1);
		WaitForSingleObject(information.hProcess, 10000);
		CloseHandle(information.hThread);
		CloseHandle(information.hProcess);
		process = nullptr;
		pid = 0;
		return ERR_CANT_ACQUIRE_RESOURCE;
	}
	process = information.hProcess;
	pid = information.dwProcessId;
	ResumeThread(information.hThread);
	CloseHandle(information.hThread);
	return OK;
#else
	List<String> arguments;
	for (const String &argument : p_arguments) { arguments.push_back(argument); }
	int64_t created = 0;
	const Error err = OS::get_singleton()->create_process(p_executable, arguments, &created);
	pid = created;
	return err;
#endif
}

bool RAHChildProcess::running() const {
#ifdef WINDOWS_ENABLED
	if (process) { return WaitForSingleObject((HANDLE)process, 0) != WAIT_OBJECT_0; }
	return false;
#else
	return pid && OS::get_singleton()->is_process_running(pid);
#endif
}

int64_t RAHChildProcess::exit_code() const {
	if (!pid || running()) { return -1; }
#ifdef WINDOWS_ENABLED
	DWORD code = 0;
	if (process && GetExitCodeProcess((HANDLE)process, &code)) { return code; }
	return -1;
#else
	return OS::get_singleton()->get_process_exit_code(pid);
#endif
}

bool RAHChildProcess::tree_running() const {
#ifdef WINDOWS_ENABLED
	if (job) {
		JOBOBJECT_BASIC_ACCOUNTING_INFORMATION info = {};
		// A failed query cannot establish that cleanup completed.
		if (!QueryInformationJobObject((HANDLE)job, JobObjectBasicAccountingInformation, &info, sizeof(info), nullptr) || info.ActiveProcesses) { return true; }
	}
#endif
	return running();
}

void RAHChildProcess::terminate() {
#ifdef WINDOWS_ENABLED
	if (job) { TerminateJobObject((HANDLE)job, 1); }
	else if (process && running()) { TerminateProcess((HANDLE)process, 1); }
#else
	if (pid && running()) { OS::get_singleton()->kill(pid); }
#endif
}

void RAHChildProcess::close() {
#ifdef WINDOWS_ENABLED
	if (job) { CloseHandle((HANDLE)job); job = nullptr; }
	if (process) { CloseHandle((HANDLE)process); process = nullptr; }
#endif
	pid = 0;
	contained = false;
}

// ---- Pure helpers -------------------------------------------------------------------

Dictionary RAHExportTools::relative_output(const String &p_path, String &r_path) {
	r_path = String();
	if (p_path.is_empty() || p_path.length() > 200) {
		return Read::error("path_escape", "path must be 1 to 200 characters inside the run folder");
	}
	if (p_path.begins_with("/") || p_path.begins_with("\\") || p_path.contains(":") || p_path.contains("\\")) {
		return Read::error("path_escape", "path must be relative to the run folder, with forward slashes");
	}
	for (const String &segment : p_path.split("/", true)) {
		if (segment.is_empty() || segment == "." || segment == "..") {
			return Read::error("path_escape", "path must not be empty, '.' or '..' in any segment (it would leave the run folder)");
		}
		if (segment.ends_with(".") || segment.ends_with(" ") || reserved_name(segment)) {
			return Read::error("path_escape", "path segment is not a valid file name");
		}
		for (int i = 0; i < segment.length(); i++) {
			const char32_t c = segment[i];
			if (c < 32 || c == '<' || c == '>' || c == '"' || c == '|' || c == '?' || c == '*') {
				return Read::error("path_escape", "path segment contains a character that is not allowed in file names");
			}
		}
	}
	r_path = p_path;
	return Dictionary();
}

String RAHExportTools::default_stem(const String &p_preset_name) {
	String stem;
	for (int i = 0; i < p_preset_name.length() && stem.length() < 64; i++) {
		const char32_t c = p_preset_name[i];
		const bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '-' || c == '_';
		stem += ok ? String::chr(c) : String("_");
	}
	if (stem.is_empty() || reserved_name(stem)) { stem = "export_" + stem; }
	return stem;
}

void RAHExportTools::parse_log(const String &p_text, Array &r_lines, Array &r_errors, Array &r_warnings, bool &r_truncated, int p_max_lines, bool p_banner) {
	const PackedStringArray lines = p_text.replace("\r\n", "\n").split("\n", true);
	int first = 0;
	if (p_banner && !lines.is_empty() && lines[0].begins_with("Redot Engine v")) {
		first = 1;
		if (lines.size() > 1 && lines[1].strip_edges().is_empty()) { first = 2; }
	}
	int end = lines.size();
	while (end > first && lines[end - 1].is_empty()) { end--; }
	static const char *ERROR_PREFIXES[] = { "ERROR: ", "SCRIPT ERROR: ", "USER ERROR: ", "USER SCRIPT ERROR: " };
	static const char *WARNING_PREFIXES[] = { "WARNING: ", "SCRIPT WARNING: ", "USER WARNING: ", "USER SCRIPT WARNING: " };
	Dictionary current;
	bool has_current = false;
	for (int i = first; i < end; i++) {
		const String line = lines[i];
		if (r_lines.size() < p_max_lines) { r_lines.push_back(Read::safe_text(line).left(MAX_LOG_LINE)); }
		else { r_truncated = true; }
		if (line.length() > MAX_LOG_LINE) { r_truncated = true; }
		bool matched = false;
		for (int warning = 0; warning < 2 && !matched; warning++) {
			for (int p = 0; p < 4 && !matched; p++) {
				const String prefix = warning ? WARNING_PREFIXES[p] : ERROR_PREFIXES[p];
				if (!line.begins_with(prefix)) { continue; }
				matched = true;
				Array &rows = warning ? r_warnings : r_errors;
				Dictionary diagnostic;
				diagnostic["message"] = Read::safe_text(line.substr(prefix.length())).left(4096);
				if (rows.size() < MAX_DIAGNOSTICS) {
					rows.push_back(diagnostic);
					current = diagnostic;
					has_current = true;
				} else {
					r_truncated = true;
					has_current = false;
				}
			}
		}
		if (matched) { continue; }
		const String stripped = line.strip_edges();
		if (has_current && stripped.begins_with("at: ")) {
			const String at = stripped.substr(4);
			current["at"] = Read::safe_text(at).left(1024);
			const int open = at.rfind(" (");
			if (open >= 0 && at.ends_with(")")) {
				const String location = at.substr(open + 2, at.length() - open - 3);
				const int colon = location.rfind(":");
				if (colon > 0 && location.substr(colon + 1).is_valid_int()) {
					current["function"] = at.left(open);
					current["file"] = Read::safe_text(location.left(colon));
					current["line"] = location.substr(colon + 1).to_int();
				}
			}
		}
		has_current = false;
	}
}

void RAHExportTools::read_log(const String &p_path, Array &r_lines, Array &r_errors, Array &r_warnings, bool &r_truncated, int64_t &r_size, int64_t &r_read) {
	r_size = 0;
	r_read = 0;
	Ref<FileAccess> file = FileAccess::open(p_path, FileAccess::READ);
	if (file.is_null()) { return; }
	const int64_t size = int64_t(file->get_length());
	r_size = size;
	if (size <= LOG_HEAD_BYTES + LOG_TAIL_BYTES) {
		Vector<uint8_t> bytes;
		bytes.resize(size);
		const int64_t got = file->get_buffer(bytes.ptrw(), size);
		r_read = got;
		parse_log(lossy_utf8(bytes.ptr(), got), r_lines, r_errors, r_warnings, r_truncated);
		return;
	}

	// Head: whole lines only, up to the byte budget.
	Vector<uint8_t> head;
	head.resize(LOG_HEAD_BYTES);
	int64_t head_size = int64_t(file->get_buffer(head.ptrw(), LOG_HEAD_BYTES));
	int64_t cut = head_size;
	while (cut > 0 && head[cut - 1] != '\n') { cut--; }
	if (cut == 0) { cut = head_size; } // One enormous line: keep its start.
	r_truncated = true;
	parse_log(lossy_utf8(head.ptr(), cut), r_lines, r_errors, r_warnings, r_truncated, LOG_HEAD_LINES);

	// Tail: the last bytes, from the first whole line.
	Vector<uint8_t> tail;
	tail.resize(LOG_TAIL_BYTES);
	file->seek(uint64_t(size - LOG_TAIL_BYTES));
	const int64_t tail_size = int64_t(file->get_buffer(tail.ptrw(), LOG_TAIL_BYTES));
	int64_t skip = 0;
	while (skip < tail_size && tail[skip] != '\n') { skip++; }
	skip = MIN(skip + 1, tail_size);
	r_read = head_size + tail_size;
	Array tail_lines, tail_errors, tail_warnings;
	bool tail_truncated = false;
	parse_log(lossy_utf8(tail.ptr() + skip, tail_size - skip), tail_lines, tail_errors, tail_warnings, tail_truncated, std::numeric_limits<int>::max(), false);
	for (int i = MAX(0, tail_lines.size() - LOG_TAIL_LINES); i < tail_lines.size(); i++) { r_lines.push_back(tail_lines[i]); }
	for (int kind = 0; kind < 2; kind++) {
		Array &rows = kind ? r_warnings : r_errors;
		const Array &more = kind ? tail_warnings : tail_errors;
		for (const Variant &row : more) {
			if (rows.size() >= MAX_DIAGNOSTICS) { break; }
			rows.push_back(row);
		}
	}
}

String RAHExportTools::classify_exit(int64_t p_exit_code) {
	if (p_exit_code < 0 || uint64_t(p_exit_code) >= 0x80000000ULL) { return "crash"; }
	return p_exit_code == 0 ? "duration" : "exited";
}

bool RAHExportTools::signing_text(const String &p_text) {
	const String text = p_text.to_lower();
	for (const char *word : { "keystore", "codesign", "signtool", "osslsigncode", "signing", "certificate", "provisioning", "notariz" }) {
		if (text.contains(word)) { return true; }
	}
	return false;
}

String RAHExportTools::signing_gap(const Ref<EditorExportPreset> &p_preset, bool p_debug) {
	if (p_preset.is_null()) { return String(); }
	// The option values the decision needs, with the platform's environment overrides applied.
	Dictionary options;
	for (const char *name : { "codesign/enable", "package/signed" }) {
		if (p_preset->has(name)) { options[name] = p_preset->get(name); }
	}
	const char *overridable[][2] = {
		{ "codesign/identity_type", "GODOT_WINDOWS_CODESIGN_IDENTITY_TYPE" },
		{ "codesign/identity", "GODOT_WINDOWS_CODESIGN_IDENTITY" },
		{ "keystore/release", "GODOT_ANDROID_KEYSTORE_RELEASE_PATH" },
	};
	for (const auto &entry : overridable) {
		if (p_preset->has(entry[0])) { options[entry[0]] = p_preset->get_or_env(entry[0], entry[1]); }
	}
	return signing_gap_of(options, p_debug);
}

String RAHExportTools::signing_gap_of(const Dictionary &p_options, bool p_debug) {
	// Windows: identity type 0 selects a certificate automatically and needs no option data;
	// type 1 (PKCS12 file) needs an existing file and type 2 (certificate store) a hash.
	if (bool(p_options.get("codesign/enable", false))) {
		const int type = int(p_options.get("codesign/identity_type", 0));
		const String identity = String(p_options.get("codesign/identity", "")).strip_edges();
		if (type == 1 && (identity.is_empty() || !FileAccess::exists(ProjectSettings::get_singleton()->globalize_path(identity)))) { return "codesign/identity"; }
		if (type == 2 && identity.is_empty()) { return "codesign/identity"; }
	}
	// Android: the release keystore matters only when the package is signed at all.
	if (!p_debug && bool(p_options.get("package/signed", false)) && p_options.has("keystore/release")) {
		if (String(p_options["keystore/release"]).strip_edges().is_empty()) { return "keystore/release"; }
	}
	return String();
}

String RAHExportTools::first_link_component(const String &p_path) {
	const String path = p_path.replace("\\", "/");
	const Vector<String> parts = path.split("/", false);
	String current;
	int index = 0;
	if (path.begins_with("//")) {
		// Network path: the server and share are the root.
		if (parts.size() < 2) { return String(); }
		current = "//" + parts[0] + "/" + parts[1];
		index = 2;
	} else if (path.length() >= 2 && path[1] == ':') {
		current = parts.is_empty() ? String() : parts[0];
		index = 1;
	}
	for (int i = index; i < parts.size(); i++) {
		current += "/" + parts[i];
		if (has_link(current)) { return parts[i]; }
	}
	return String();
}

bool RAHExportTools::is_inside(const String &p_path, const String &p_parent) {
	String path = p_path.replace("\\", "/");
	String parent = p_parent.replace("\\", "/");
#ifdef WINDOWS_ENABLED
	path = path.to_lower();
	parent = parent.to_lower();
#endif
	if (!path.ends_with("/")) { path += "/"; }
	if (!parent.ends_with("/")) { parent += "/"; }
	return path.begins_with(parent);
}

Dictionary RAHExportTools::validate_state_root(const String &p_state, const String &p_workspace) {
	if (p_state.is_empty()) { return Read::error("not_ready", "this editor has no sandbox state folder for run output"); }
	const String state = p_state.replace("\\", "/");
	const bool drive = state.length() >= 3 && state[1] == ':' && state[2] == '/';
	const bool network = state.begins_with("//");
	const bool rooted = state.begins_with("/") && !network && OS::get_singleton()->get_name() != "Windows";
	if (!(drive || network || rooted)) { return Read::error("containment", "the sandbox state folder is not an absolute path"); }
	const Vector<String> parts = state.split("/", true);
	for (int i = 0; i < parts.size(); i++) {
		// Empty segments are fine only at the front (root, network path) or the very end.
		const bool edge = i == 0 || i == parts.size() - 1 || (state.begins_with("//") && i < 3);
		if (parts[i] == "." || parts[i] == ".." || (parts[i].is_empty() && !edge)) {
			return Read::error("containment", "the sandbox state folder path is not canonical");
		}
	}
	if (!p_workspace.is_empty() && is_inside(state, p_workspace)) {
		return Read::error("containment", "the sandbox state folder is inside the workspace");
	}
	const String link = first_link_component(state);
	if (!link.is_empty()) {
		return Read::error("containment", "the sandbox state folder path contains a link or junction at '" + Read::safe_text(link).left(128) + "'");
	}
	return Dictionary();
}

String RAHExportTools::first_link_below(const String &p_root, bool &r_complete) {
	r_complete = true;
	int budget = MAX_TREE_ENTRIES;
	Vector<String> pending;
	pending.push_back(String());
	while (!pending.is_empty()) {
		const String prefix = pending[pending.size() - 1];
		pending.resize(pending.size() - 1);
		Ref<DirAccess> access = DirAccess::open(prefix.is_empty() ? p_root : p_root.path_join(prefix));
		if (access.is_null()) { continue; }
		access->list_dir_begin();
		String name = access->get_next();
		while (!name.is_empty()) {
			if (name != "." && name != "..") {
				const String relative = prefix.is_empty() ? name : prefix + "/" + name;
				if (--budget < 0) {
					r_complete = false;
					access->list_dir_end();
					return String();
				}
				if (has_link(p_root.path_join(relative))) {
					access->list_dir_end();
					return relative;
				}
				if (access->current_is_dir()) { pending.push_back(relative); }
			}
			name = access->get_next();
		}
		access->list_dir_end();
	}
	return String();
}

String RAHExportTools::dependency_target_problem(const String &p_target) {
	const String target = p_target.replace("\\", "/");
	if (target.is_empty()) { return String(); }
	if (target.begins_with("/") || target.contains(":")) { return "absolute"; }
	int depth = 0;
	for (const String &segment : target.split("/", true)) {
		if (segment.is_empty() || segment == ".") { continue; }
		if (segment == "..") {
			if (--depth < 0) { return "escapes"; }
			continue;
		}
		// Windows drops trailing dots and spaces, which could turn a segment into "..".
		if (segment.ends_with(".") || segment.ends_with(" ")) { return "invalid"; }
		for (int i = 0; i < segment.length(); i++) {
			const char32_t c = segment[i];
			if (c < 32 || c == '<' || c == '>' || c == '"' || c == '|' || c == '?' || c == '*') { return "invalid"; }
		}
		depth++;
	}
	return String();
}

Dictionary RAHExportTools::check_extension_dependencies(const Ref<EditorExportPreset> &p_preset, bool p_debug) {
	const Ref<EditorExportPlatform> platform = p_preset->get_platform();
	// The same feature tags the exporter builds for the preset.
	HashSet<String> features;
	List<String> listed;
	platform->get_platform_features(&listed);
	platform->get_preset_features(p_preset, &listed);
	for (const String &feature : listed) { features.insert(feature); }
	features.insert("template");
	features.insert(p_debug ? "debug" : "release");
	features.insert(p_debug ? "template_debug" : "template_release");
	for (const String &custom : p_preset->get_custom_features().split(",")) {
		if (!custom.strip_edges().is_empty()) { features.insert(custom.strip_edges()); }
	}
	static const char *ARCHS[] = { "x86_32", "x86_64", "arm32", "arm64", "rv64", "ppc64", "wasm32", "loongarch64", "universal" };
	HashSet<String> archs;
	HashSet<String> others;
	for (const String &feature : features) {
		bool is_arch = false;
		for (const char *arch : ARCHS) { is_arch = is_arch || feature == arch; }
		(is_arch ? archs : others).insert(feature);
	}
	if (archs.is_empty()) { archs.insert("unknown_arch"); }

	// Every GDExtension configuration in the project, enabled or not, is checked: the
	// exporter copies dependencies of the ones it exports, and what it exports is decided
	// by filters and the editor's file system cache, neither of which this check trusts.
	Vector<String> configs;
	Vector<String> pending;
	pending.push_back("res://");
	int budget = MAX_SCAN_ENTRIES;
	while (!pending.is_empty()) {
		const String folder = pending[pending.size() - 1];
		pending.resize(pending.size() - 1);
		Ref<DirAccess> access = DirAccess::open(folder);
		if (access.is_null()) { continue; }
		access->list_dir_begin();
		String name = access->get_next();
		while (!name.is_empty()) {
			if (name != "." && name != ".." && !name.begins_with(".")) {
				if (--budget < 0) {
					access->list_dir_end();
					return Read::error("unconfigured", "the project has too many files to check its GDExtension dependency targets");
				}
				if (access->current_is_dir()) { pending.push_back(folder.path_join(name)); }
				else if (name.get_extension().to_lower() == "gdextension") { configs.push_back(folder.path_join(name)); }
			}
			name = access->get_next();
		}
		access->list_dir_end();
	}
	configs.sort();
	for (const String &config_path : configs) {
		Ref<ConfigFile> config;
		config.instantiate();
		if (config->load(config_path) != OK) { continue; }
		for (const String &arch : archs) {
			const Vector<SharedObject> dependencies = GDExtensionLibraryLoader::find_extension_dependencies(config_path, config, [&others, &arch](const String &p_feature) { return others.has(p_feature) || p_feature == arch; });
			for (const SharedObject &dependency : dependencies) {
				const String problem = dependency_target_problem(dependency.target);
				if (problem.is_empty()) { continue; }
				Dictionary details;
				details["extension"] = config_path;
				details["target"] = Read::safe_text(dependency.target).left(256);
				details["reason"] = problem;
				return Read::error("unsafe_dependency_target", "GDExtension '" + Read::safe_text(config_path).left(256) + "' has a dependency target '" + Read::safe_text(dependency.target).left(128) + "' that would be written outside the export folder (" + problem + ")", details);
			}
		}
	}
	return Dictionary();
}

String RAHExportTools::custom_template_option(const Ref<EditorExportPreset> &p_preset, bool p_debug, bool p_any) {
	if (p_preset.is_null()) { return String(); }
	const char *options[] = { "custom_template/debug", "custom_template/release" };
	for (int i = 0; i < 2; i++) {
		if (!p_any && (i == 0) != p_debug) { continue; }
		if (p_preset->has(options[i]) && !String(p_preset->get(options[i])).strip_edges().is_empty()) { return options[i]; }
	}
	return String();
}

Vector<String> RAHExportTools::template_arguments(const String &p_pack, int p_fps, int p_quit_after, const String &p_log, const PackedStringArray &p_user_args) {
	Vector<String> args;
	if (!p_pack.is_empty()) {
		args.push_back("--main-pack");
		args.push_back(p_pack);
	}
	for (const String &item : { String("--headless"), String("--audio-driver"), String("Dummy"), String("--fixed-fps"), itos(p_fps), String("--quit-after"), itos(MAX(2, p_quit_after)), String("--log-file"), p_log }) { args.push_back(item); }
	if (!p_user_args.is_empty()) {
		args.push_back("--");
		for (const String &argument : p_user_args) { args.push_back(argument); }
	}
	return args;
}

Dictionary RAHExportTools::isolated_environment(const String &p_root) {
	Dictionary environment;
	environment["APPDATA"] = p_root.path_join("appdata");
	environment["LOCALAPPDATA"] = p_root.path_join("localappdata");
	environment["TEMP"] = p_root.path_join("temp");
	environment["TMP"] = p_root.path_join("temp");
	// The template must not see the sandbox it was started from.
	for (const char *name : { "RAH_PORT", "RAH_TOKEN", "RAH_SESSION", "RAH_STATE_DIR", "RAH_DENY", "RAH_TEST_TOOLS", "RAH_LAUNCHER_SECRET" }) { environment[name] = String(); }
	return environment;
}

Dictionary RAHExportTools::validate_user_args(const Variant &p_value, PackedStringArray &r_args) {
	r_args.clear();
	if (p_value.get_type() == Variant::NIL) { return Dictionary(); }
	const Array values = p_value;
	if (values.size() > 16) { return bad("user_args (16 maximum)"); }
	for (const Variant &value : values) {
		if (value.get_type() != Variant::STRING) { return bad("user_args"); }
		const String text = value;
		if (text.length() > 256 || text.contains_char(0) || text.contains("\n") || text.contains("\r")) { return bad("user_args (256 characters, one line)"); }
		r_args.push_back(text);
	}
	return Dictionary();
}

// ---- project_export -----------------------------------------------------------------

Dictionary RAHExportTools::_export(const String &p_preset_name, const Variant &p_path, bool p_debug, bool p_official_only, Dictionary &r_info, String &r_primary) {
	EditorExport *exporter = EditorExport::get_singleton();
	if (!exporter || !EditorNode::get_singleton() || !registry) { return Read::error("not_ready", "the editor export system is not available"); }
	if (!FileAccess::exists("res://export_presets.cfg")) { return Read::error("unknown_preset", "no export presets on disk"); }
	if (!exporter->get_export_preset_count()) { exporter->load_config(); }
	Ref<EditorExportPreset> preset;
	Array names;
	for (int i = 0; i < exporter->get_export_preset_count(); i++) {
		Ref<EditorExportPreset> candidate = exporter->get_export_preset(i);
		names.push_back(candidate->get_name());
		if (preset.is_null() && candidate->get_name() == p_preset_name) { preset = candidate; }
	}
	if (preset.is_null()) {
		Dictionary details;
		details["presets"] = names;
		return Read::error("unknown_preset", "no export preset named '" + Read::safe_text(p_preset_name) + "'", details);
	}
	const Ref<EditorExportPlatform> platform = preset->get_platform();
	if (platform.is_null()) { return Read::error("unsupported", "the preset has no matching export platform"); }

	String relative;
	if (p_path.get_type() != Variant::NIL) {
		const Dictionary failure = relative_output(p_path, relative);
		if (!failure.is_empty()) { return failure; }
	}

	// A release-parity run must execute the official template, so any custom template the
	// preset names (which the platform would prefer over the installed one) is refused.
	if (p_official_only) {
		const String option = custom_template_option(preset, p_debug, true);
		if (!option.is_empty()) {
			Dictionary details;
			details["option"] = option;
			return Read::error("custom_template_refused", "the preset sets '" + option + "'; game_run_template runs only the official export template (clear the option, or use project_export for a custom template)", details);
		}
	}

	// Exports read saved files only, so unsaved edits would silently be missing.
	Array unsaved;
	EditorData &data = EditorNode::get_editor_data();
	for (int i = 0; i < data.get_edited_scene_count(); i++) {
		const String scene = data.get_scene_path(i);
		if (!scene.is_empty() && registry->is_scene_unsaved(scene)) { unsaved.push_back(scene); }
	}
	if (!unsaved.is_empty()) {
		Dictionary details;
		details["scenes"] = unsaved;
		return Read::error("unsaved", "scenes have unsaved edits; save them before exporting", details);
	}

	// Signing data the preset needs and the sandbox lacks, then the platform's own validation.
	const String gap = signing_gap(preset, p_debug);
	if (!gap.is_empty()) {
		Dictionary details;
		details["option"] = gap;
		return Read::error("signing_required", "the preset signs the export but '" + gap + "' names no usable signing data; the sandbox has no signing material", details);
	}
	String config_error;
	bool missing_templates = false;
	if (!platform->can_export(preset, config_error, missing_templates, p_debug)) {
		Dictionary details;
		if (missing_templates) {
			details["version"] = REDOT_VERSION_FULL_CONFIG;
			details["folder"] = String("export_templates/") + REDOT_VERSION_FULL_CONFIG;
			return Read::error("templates_missing", String("export templates for ") + REDOT_VERSION_FULL_CONFIG + " are not installed in the sandbox user data (folder export_templates/" + REDOT_VERSION_FULL_CONFIG + ")", details);
		}
		details["detail"] = Read::safe_text(config_error).left(4096);
		if (signing_text(config_error)) { return Read::error("signing_required", "signing or keystore data the preset requires is absent: " + Read::safe_text(config_error).left(512), details); }
		return Read::error("unconfigured", "the preset is not exportable: " + Read::safe_text(config_error).left(512), details);
	}

	// The exporter copies GDExtension dependencies to targets taken from the extension's own
	// configuration; none may leave the export folder.
	const Dictionary dependency_failure = check_extension_dependencies(preset, p_debug);
	if (!dependency_failure.is_empty()) { return dependency_failure; }

	// The run folder lives under the sandbox state folder, which must be a plain absolute
	// path outside the workspace with no link at any level. All of that is established
	// before anything is created, and the new folder is made exclusively.
	const String state = OS::get_singleton()->get_environment("RAH_STATE_DIR");
	const Dictionary state_failure = validate_state_root(state, ProjectSettings::get_singleton()->get_resource_path());
	if (!state_failure.is_empty()) { return state_failure; }
	const String runs = state.replace("\\", "/").path_join("runs");
	// The runs folder itself is checked before anything is made in it: a redirected one must
	// not receive even an empty folder.
	String redirected = first_link_component(runs);
	if (!redirected.is_empty()) { return Read::error("containment", "the run output folder path contains a link or junction at '" + Read::safe_text(redirected).left(128) + "'"); }
	if (!DirAccess::dir_exists_absolute(state) && DirAccess::make_dir_recursive_absolute(state) != OK) { return Read::error("export_failed", "could not create the sandbox state folder"); }
	if (!DirAccess::dir_exists_absolute(runs) && DirAccess::make_dir_absolute(runs) != OK && !DirAccess::dir_exists_absolute(runs)) { return Read::error("export_failed", "could not create the run output folder"); }
	redirected = first_link_component(runs);
	if (!redirected.is_empty()) { return Read::error("containment", "the run output folder path contains a link or junction at '" + Read::safe_text(redirected).left(128) + "'"); }
	uint8_t entropy[8];
	if (OS::get_singleton()->get_entropy(entropy, sizeof(entropy)) != OK) { return Read::error("export_failed", "no random source for a run folder name"); }
	String suffix;
	for (uint8_t byte : entropy) {
		suffix += String::chr("0123456789abcdef"[byte >> 4]);
		suffix += String::chr("0123456789abcdef"[byte & 15]);
	}
	const String name = vformat("export-%d-%d-%s", next_export++, OS::get_singleton()->get_process_id(), suffix);
	const String folder = runs.path_join(name);
	if (DirAccess::make_dir_absolute(folder) != OK) { return Read::error("export_failed", "could not create a fresh run folder"); }
	const String link = first_link_component(folder);
	if (!link.is_empty()) { return Read::error("containment", "the run folder path contains a link or junction at '" + Read::safe_text(link).left(128) + "'"); }

	String file = relative;
	if (file.is_empty()) {
		file = default_stem(p_preset_name);
		const List<String> extensions = platform->get_binary_extensions(preset);
		if (!extensions.is_empty()) { file += "." + extensions.front()->get(); }
	}
	const String output = folder.path_join(file);
	// Subfolders of the output are made one level at a time, each checked as it appears.
	String made = folder;
	const Vector<String> segments = file.get_base_dir().is_empty() ? Vector<String>() : file.get_base_dir().split("/", false);
	for (const String &segment : segments) {
		made = made.path_join(segment);
		if (DirAccess::make_dir_absolute(made) != OK || has_link(made)) { return Read::error("export_failed", "could not create the output folder"); }
	}

	// The incremental UID cache appends entries but does not remove deleted
	// scenes. Export copies that file verbatim, so flush the live index first.
	const String uid_cache = ProjectSettings::get_singleton()->globalize_path(ResourceUID::get_cache_file());
	if (!first_link_component(uid_cache).is_empty()) { return Read::error("containment", "linked UID cache"); }
	if (!save_export_uids(uid_cache)) { return Read::error("export_failed", "could not refresh the UID cache"); }
	preset->update_value_overrides();
	platform->clear_messages();
	RAHLogCapture *capture = RAHLogCapture::get_singleton();
	const int64_t since = capture ? capture->cursor() : 0;
	Error err;
	{
		RAHSceneContext scope;
		err = platform->export_project(preset, p_debug, output);
	}
	// Platform messages omit resource loader and script diagnostics. Keep these
	// separate so nonfatal editor output does not suppress a playable export.
	Array editor_errors, editor_warnings;
	bool incomplete = !capture;
	if (capture) {
		const Dictionary log = capture->read(since, true, 2000);
		incomplete = int64_t(log["dropped"]) > 0 || int64_t(log["next"]) < capture->cursor();
		const Array lines = log["lines"];
		for (const Variant &item : lines) {
			const String text = String(Dictionary(item)["text"]).strip_edges();
			const String prefix = text.get_slice(":", 0);
			if (!prefix.ends_with("ERROR") && !prefix.ends_with("WARNING")) { continue; }
			Array &rows = prefix.ends_with("WARNING") ? editor_warnings : editor_errors;
			if (rows.size() >= MAX_MESSAGES) { incomplete = true; continue; }
			if (text.length() > 2048) { incomplete = true; }
			rows.push_back(text.left(2048));
		}
	}

	Array errors, warnings;
	bool signing_error = false;
	for (int i = 0; i < platform->get_message_count(); i++) {
		const EditorExportPlatform::ExportMessage message = platform->get_message(i);
		if (message.msg_type != EditorExportPlatform::EXPORT_MESSAGE_ERROR && message.msg_type != EditorExportPlatform::EXPORT_MESSAGE_WARNING) { continue; }
		Array &rows = message.msg_type == EditorExportPlatform::EXPORT_MESSAGE_ERROR ? errors : warnings;
		signing_error = signing_error || (message.msg_type == EditorExportPlatform::EXPORT_MESSAGE_ERROR && signing_text(message.category + " " + message.text));
		if (rows.size() >= MAX_MESSAGES) { continue; }
		Dictionary row;
		row["category"] = Read::safe_text(message.category).left(256);
		row["message"] = Read::safe_text(message.text).left(2048);
		rows.push_back(row);
	}

	// Everything the export produced must still be plain files and folders inside the run
	// folder before it is read back.
	bool complete = true;
	const String escaped = first_link_below(folder, complete);
	if (!escaped.is_empty()) { return Read::error("containment", "the export produced a link or junction at '" + Read::safe_text(escaped).left(128) + "' in the run folder"); }
	if (!complete) { return Read::error("containment", "the export produced too many entries to check the run folder"); }

	Vector<String> listing;
	bool truncated = false;
	list_files(folder, String(), listing, truncated);
	Array files;
	for (const String &item : listing) {
		const String path = folder.path_join(item);
		Dictionary row;
		row["name"] = item;
		row["path"] = path;
		Ref<FileAccess> access = FileAccess::open(path, FileAccess::READ);
		row["size"] = access.is_valid() ? int64_t(access->get_length()) : int64_t(0);
		row["sha256"] = FileAccess::get_sha256(path);
		files.push_back(row);
	}

	r_info = Dictionary();
	r_info["export_id"] = name;
	r_info["preset"] = p_preset_name;
	r_info["platform"] = platform->get_name();
	r_info["debug"] = p_debug;
	const String custom = custom_template_option(preset, p_debug, false);
	Dictionary template_info;
	template_info["source"] = custom.is_empty() ? String("official") : String("custom");
	if (!custom.is_empty()) { template_info["option"] = custom; }
	r_info["template"] = template_info;
	r_info["output_dir"] = folder;
	r_info["output"] = file;
	r_info["files"] = files;
	r_info["errors"] = errors;
	r_info["warnings"] = warnings;
	r_info["editor_errors"] = editor_errors;
	r_info["editor_warnings"] = editor_warnings;
	if (incomplete) { r_info["editor_diagnostics_truncated"] = true; }
	if (truncated) { r_info["truncated"] = true; }
	r_primary = output;
	if (err != OK) {
		Dictionary details = r_info.duplicate();
		details["error"] = String(error_names[err]);
		if (signing_error) { return Read::error("signing_required", "the export failed on signing data the sandbox does not have (" + String(error_names[err]) + ")", details); }
		return Read::error("export_failed", "the export failed (" + String(error_names[err]) + ")", details);
	}
	return Dictionary();
}

Dictionary RAHExportTools::_project_export(const Dictionary &p_args) {
	if (active) { return Read::error("busy", "a template run is active"); }
	if (RAHGameTools::get_singleton() && RAHGameTools::get_singleton()->is_active()) { return Read::error("busy", "a game run is active"); }
	Dictionary info;
	String primary;
	const Dictionary failure = _export(p_args["preset"], p_args.has("path") ? p_args["path"] : Variant(), bool(p_args.get("debug", false)), false, info, primary);
	if (!failure.is_empty()) { return failure; }
	if (!bool(info.get("truncated", false))) {
		Artifact artifact;
		artifact.folder = info["output_dir"];
		for (const Dictionary &row : Array(info["files"])) { artifact.hashes[row["name"]] = row["sha256"]; }
		if (!OS::get_singleton()->get_environment("RAH_VERIFY_PYTHON").is_empty()) { _remember_notices(artifact); }
		artifacts.insert(info["export_id"], artifact);
	}
	return info;
}

// ---- game_run_template --------------------------------------------------------------

void RAHExportTools::TemplatePlayer::_warning(const String &p_code, const String &p_message) {
	Dictionary warning;
	warning["code"] = p_code;
	warning["message"] = p_message;
	Array warnings = result.get("warnings", Array());
	warnings.push_back(warning);
	result["warnings"] = warnings;
}

Dictionary RAHExportTools::TemplatePlayer::_start_child(const String &p_executable, const Vector<String> &p_arguments, const String &p_working_directory, const Dictionary &p_environment, const Dictionary &p_info) {
	// Every RAH_ variable of the sandbox is removed from the game's environment.
	const Error err = child.start(p_executable, p_arguments, p_working_directory, p_environment, Vector<String>{ "RAH_" });
	if (err == OK) { return Dictionary(); }
	child.close();
	if (err == ERR_CANT_ACQUIRE_RESOURCE) {
		return Read::error("containment_unavailable", "the game process could not be placed in a kill-on-close job, so it was not started", p_info);
	}
	return Read::error("run_failed", "could not start the exported game", p_info);
}

Dictionary RAHExportTools::_game_run_template(const Dictionary &p_args) {
	if (active || (RAHGameTools::get_singleton() && RAHGameTools::get_singleton()->is_active()) || (EditorRunBar::get_singleton() && EditorRunBar::get_singleton()->is_playing())) {
		return Read::error("busy", "a run is already active");
	}
	if (p_args.has("movie")) {
		Dictionary details;
		details["alternative"] = "game_run screenshots in GPU mode";
		return Read::error("movie_unsupported_headless", "unsupported: Movie Maker cannot write frames from an official template running headless (it crashes in the dummy renderer); use game_run screenshots in GPU mode", details);
	}
	const double duration = p_args.get("duration", 5.0);
	const double run_timeout = p_args.get("timeout", duration + 30.0);
	const int physics_fps = int(GLOBAL_GET("physics/common/physics_ticks_per_second"));
	if (!number(duration, 0.000001, 600)) { return bad("duration (0..600 seconds)"); }
	if (!number(run_timeout, 0.000001, 900)) { return bad("timeout (0..900 seconds)"); }
	if (physics_fps < 1) { return bad("project physics ticks per second"); }
	int fps = physics_fps;
	if (p_args.has("fps")) {
		if (!number(p_args["fps"], 1, 1000) || double(p_args["fps"]) != std::floor(double(p_args["fps"]))) { return bad("fps (1..1000)"); }
		fps = int(p_args["fps"]);
	}
	PackedStringArray user_args;
	Dictionary failure = validate_user_args(p_args.get("user_args", Variant()), user_args);
	if (!failure.is_empty()) { return failure; }
	const int64_t frames = MAX(int64_t(1), int64_t(std::ceil(duration * physics_fps)));
	const Array names = p_args.get("instances", Array());
	const bool grouped = p_args.has("instances");
#ifndef WINDOWS_ENABLED
	if (grouped) { return Read::error("unsupported", "template groups require Windows process containment"); }
#endif
	const bool scripted = grouped || p_args.has("network") || p_args.has("plans") ||
			!Array(p_args.get("timeline", Array())).is_empty() || !Array(p_args.get("probes", Array())).is_empty();
	// The external SceneTree awaits the main scene, then samples both physics
	// frame zero and the final frame. The driver quits at the requested time.
	const int64_t render_frames = int64_t(std::ceil(double(frames + int(scripted)) * fps / physics_fps)) + (scripted ? 8 : 2);
	if (render_frames > std::numeric_limits<int>::max()) { return bad("duration/fps (frame limit exceeds 32-bit range)"); }
	Dictionary drivers[4];
	RAHGamePlan shared;
	if (scripted) {
		Dictionary request;
		for (const char *key : { "duration", "fps", "timeout", "timeline", "probes", "instances", "network", "plans" }) {
			if (p_args.has(key)) { request[key] = p_args[key]; }
		}
		failure = RAHGamePlan::parse(request, shared, physics_fps);
		if (!failure.is_empty()) { return failure; }
		if (!shared.host.is_empty() && registry->get_denied_capabilities().has("network")) {
			Dictionary details;
			details["capability"] = "network";
			return Read::error("denied", "capability 'network' is denied for this session", details);
		}
		const Array plans = request.get("plans", Array());
		request.erase("plans");
		for (int i = 0; i < MAX(1, names.size()); i++) {
			Dictionary member = request.duplicate();
			for (const Dictionary &override_plan : plans) {
				if (override_plan["instance"] != names[i]) { continue; }
				for (const char *key : { "timeline", "probes" }) {
					if (override_plan.has(key)) { member[key] = override_plan[key]; }
				}
			}
			RAHGamePlan plan;
			failure = RAHGamePlan::parse(member, plan, physics_fps);
			if (!failure.is_empty()) { return failure; }
			for (const Variant &item : plan.timeline) {
				if (!Dictionary(item).has("action")) { return bad("template timeline supports action events only"); }
			}
			Array paths = plan.probes.duplicate();
			paths.append_array(plan.checks);
			for (Dictionary probe : paths) {
				String node;
				Vector<StringName> properties;
				failure = RAHGamePlan::split_path(probe["path"], node, properties);
				if (!failure.is_empty()) { return failure; }
				String property;
				for (const StringName &part : properties) {
					if (!property.is_empty()) { property += ":"; }
					property += String(part);
				}
				probe["node"] = node;
				probe["property"] = property;
			}
			Dictionary &driver = drivers[i];
			driver["timeline"] = plan.timeline;
			driver["probes"] = plan.probes;
			driver["frames"] = plan.frames;
			driver["hz"] = physics_fps;
			if (!plan.host.is_empty()) {
				driver["checks"] = plan.checks;
				driver["server"] = names[i] == Variant(plan.host);
				driver["index"] = i;
				driver["count"] = names.size();
				driver["wait_ms"] = MAX(1, int(plan.network_timeout * 1000));
			}
		}
	}

	EditorExport *exporter = EditorExport::get_singleton();
	if (!exporter) { return Read::error("not_ready", "the editor export system is not available"); }
	if (!FileAccess::exists("res://export_presets.cfg")) { return Read::error("unknown_preset", "no export presets on disk"); }
	if (!exporter->get_export_preset_count()) { exporter->load_config(); }
	// Without a preset, run the first one built for this platform.
	String preset_name = p_args.get("preset", "");
	const String host = OS::get_singleton()->get_name().to_lower();
	if (preset_name.is_empty()) {
		for (int i = 0; i < exporter->get_export_preset_count() && preset_name.is_empty(); i++) {
			const Ref<EditorExportPreset> candidate = exporter->get_export_preset(i);
			if (candidate->get_platform().is_valid() && candidate->get_platform()->get_os_name().to_lower() == host) { preset_name = candidate->get_name(); }
		}
		if (preset_name.is_empty()) { return Read::error("unknown_preset", "the project has no export preset for this platform"); }
	}
	for (int i = 0; i < exporter->get_export_preset_count(); i++) {
		const Ref<EditorExportPreset> candidate = exporter->get_export_preset(i);
		if (candidate->get_name() == preset_name && candidate->get_platform().is_valid() && candidate->get_platform()->get_os_name().to_lower() != host) {
			return Read::error("unsupported", "game_run_template runs the exported game on this machine, so the preset must target " + OS::get_singleton()->get_name());
		}
	}

	Dictionary info;
	String primary;
	failure = _export(preset_name, Variant(), bool(p_args.get("debug", false)), true, info, primary);
	if (!failure.is_empty()) { return failure; }
	if (!Array(info["errors"]).is_empty()) {
		return Read::error("export_failed", "the export reported errors", info);
	}

	const String pack = primary.get_basename() + ".pck";
	const String folder = info["output_dir"];
	const String run_id = vformat("template-%d", next_run++);
	player_count = MAX(1, names.size());
	network_host = shared.host;
	check_count = shared.checks.size();
	group = Dictionary();
	group["run_id"] = run_id;
	group["preset"] = preset_name;
	group["fps"] = fps;
	group["physics_fps"] = physics_fps;
	group["export"] = info;
	group["scripted"] = scripted;
	Vector<String> arguments[4];
	String roots[4];
	// Stage every input before launching the first process. Numeric subfolders
	// keep player labels out of paths, including case aliases and device names.
	const String users = folder.path_join("user");
	if (grouped && DirAccess::make_dir_absolute(users) != OK) {
		return Read::error("run_failed", "could not reserve group user data");
	}
	for (int i = 0; i < player_count; i++) {
		TemplatePlayer &player = players[i];
		player = TemplatePlayer();
		const String user_root = grouped ? users.path_join(itos(i)) : users;
		roots[i] = user_root;
		for (const char *sub : { "appdata", "localappdata", "temp" }) {
			const String made = user_root.path_join(sub);
			if (DirAccess::make_dir_recursive_absolute(made) != OK || has_link(user_root) || has_link(made)) { return Read::error("run_failed", "could not create the isolated user data folders"); }
		}
		player.log_path = (grouped ? user_root : folder).path_join("template.log");
		Vector<String> &args = arguments[i];
		args = template_arguments(FileAccess::exists(pack) ? pack : String(), fps, int(render_frames), player.log_path, user_args);
		if (scripted) {
			player.probe_prefix = "RAH_" + String(info["export_id"]) + " ";
			Dictionary &driver = drivers[i];
			driver["prefix"] = player.probe_prefix;
			if (!network_host.is_empty()) { driver["exchange"] = users; }
			const String driver_path = user_root.path_join("driver.gd");
			Ref<FileAccess> code = FileAccess::open(driver_path, FileAccess::WRITE);
			Ref<FileAccess> data = FileAccess::open(user_root.path_join("plan.json"), FileAccess::WRITE);
			if (code.is_null() || data.is_null() || !code->store_string(String::utf8((const char *)rah_template_driver_data)) ||
					!data->store_string(JSON::stringify(driver))) {
				return Read::error("run_failed", "could not stage the template test driver");
			}
			args.insert(0, "--script");
			args.insert(1, driver_path);
		}
		Dictionary &result = player.result;
		if (grouped) {
			result["instance"] = names[i];
			result["run_id"] = run_id + "-" + itos(i);
			if (!network_host.is_empty()) { result["role"] = names[i] == Variant(network_host) ? "host" : "client"; }
		} else {
			result = group;
		}
		result["ended_by"] = "crash";
		result["exit_code"] = Variant();
		result["seconds"] = 0.0;
		for (const char *key : { "errors", "warnings", "log" }) { result[key] = Array(); }
		player.timeout = run_timeout;
	}
	const uint64_t start = OS::get_singleton()->get_ticks_msec();
	for (int i = 0; i < player_count; i++) {
		TemplatePlayer &player = players[i];
		player.start_msec = start;
		failure = player._start_child(primary, arguments[i], folder, isolated_environment(roots[i]), info);
		if (!failure.is_empty()) {
			for (int j = 0; j < i; j++) {
				players[j].child.terminate();
				players[j].child.close();
			}
			return failure;
		}
		if (grouped) { player.result["pid"] = player.child.pid; }
	}
	active = true;
	registry->defer_completion(callable_mp(this, &RAHExportTools::_poll_template));
	return Dictionary();
}

bool RAHExportTools::stop_run() {
	if (!active) { return false; }
	bool any = false;
	for (int i = 0; i < player_count; i++) {
		TemplatePlayer &player = players[i];
		if (player.finished || player.killed || !player.child.running()) { continue; }
		player.killed = true;
		player.stopped = true;
		player.child.terminate();
		player.cleanup_deadline_msec = OS::get_singleton()->get_ticks_msec() + 10000;
		any = true;
	}
	return any;
}

void RAHExportTools::TemplatePlayer::_finish_template() {
	const int64_t code = child.exit_code();
	result["exit_code"] = code >= 0 ? Variant(code) : Variant();
	result["ended_by"] = stopped ? String("stopped") : killed ? String("timeout") : classify_exit(code);
	result["seconds"] = double(OS::get_singleton()->get_ticks_msec() - start_msec) / 1000.0;
	Array lines, errors, warnings;
	bool truncated = false;
	int64_t log_size = 0;
	int64_t log_read = 0;
	if (FileAccess::exists(log_path)) {
		// Bounded: a game can write a log of any size.
		read_log(log_path, lines, errors, warnings, truncated, log_size, log_read);
	}
	result["log_bytes"] = log_size;
	if (!probe_prefix.is_empty()) {
		Array probes, output;
		bool complete = false;
		for (const Variant &entry : lines) {
			const String line = entry;
			if (!line.begins_with(probe_prefix)) { output.push_back(line); continue; }
			const String payload = line.substr(probe_prefix.length());
			if (payload == "done") { complete = true; continue; }
			const Variant sample = JSON::parse_string(payload);
			if (sample.get_type() != Variant::DICTIONARY) { truncated = true; continue; }
			const Dictionary row = sample;
			if (row.has("peer_id") && row.has("peers") && row.has("port")) {
				// JSON numbers arrive as floats. Array equality and erase require
				// the same Variant types as the integer IDs from the editor.
				result["peer_id"] = int(row["peer_id"]);
				result["port"] = int(row.get("port", 0));
				Array peers;
				for (const Variant &id : Array(row.get("peers", Array()))) { peers.push_back(int(id)); }
				result["peers"] = peers;
			} else if (row.has("replication")) {
				result["replication"] = row["replication"];
			} else {
				probes.push_back(sample);
			}
		}
		result["probes"] = probes;
		result["scripted_complete"] = complete && !truncated;
		lines = output;
		if (!complete || truncated) {
			Dictionary failure;
			failure["message"] = "template test driver did not return complete results";
			errors.push_back(failure);
		}
	}
	result["log"] = lines;
	result["errors"] = errors;
	Array process_warnings = result["warnings"];
	for (const Variant &warning : warnings) { process_warnings.push_back(warning); }
	result["warnings"] = process_warnings;
	if (truncated) { result["truncated"] = true; }
	child.close();
	finished = true;
}

bool RAHExportTools::TemplatePlayer::poll(uint64_t now) {
	const bool running = child.running();
	if (running && !killed && now - start_msec >= uint64_t(timeout * 1000)) {
		killed = true;
		child.terminate();
		if (!cleanup_deadline_msec) { cleanup_deadline_msec = now + 10000; }
	}
	if (!running) {
		// Remaining descendants never outlive the run.
		child.terminate();
		if (!cleanup_deadline_msec) { cleanup_deadline_msec = now + 10000; }
	}
	if (child.tree_running()) {
		if (cleanup_deadline_msec && now >= cleanup_deadline_msec) {
			_warning("cleanup_failed", "game process cleanup did not complete within 10 seconds");
		} else {
			return false;
		}
	}
	_finish_template();
	return true;
}

Dictionary RAHExportTools::_poll_template() {
	const uint64_t now = OS::get_singleton()->get_ticks_msec();
	bool pending = false;
	for (int i = 0; i < player_count; i++) {
		if (!players[i].finished && !players[i].poll(now)) { pending = true; }
	}
	if (pending) {
		registry->defer_completion(callable_mp(this, &RAHExportTools::_poll_template));
		return Dictionary();
	}
	active = false;
	if (player_count == 1) { return players[0].result; }
	Array rows;
	bool passed = true;
	for (int i = 0; i < player_count; i++) {
		const Dictionary &row = players[i].result;
		rows.push_back(row);
		passed &= row["ended_by"] == Variant("duration") && row["exit_code"] == Variant(0) &&
				bool(row["scripted_complete"]) && Array(row["errors"]).is_empty() && Array(row["warnings"]).is_empty();
	}
	group["instances"] = rows;
	if (!network_host.is_empty()) {
		Dictionary network;
		network["host"] = network_host;
		Array ids;
		const int port = players[0].result.get("port", 0);
		bool ready = port > 0 && port <= 65535;
		for (const Dictionary &row : rows) {
			const int id = row.get("peer_id", 0);
			ready &= id > 0 && !ids.has(id) && (id == 1) == (row["instance"] == Variant(network_host)) && int(row.get("port", 0)) == port;
			ids.push_back(id);
		}
		ids.sort();
		for (const Dictionary &row : rows) {
			Array expected = ids.duplicate();
			expected.erase(row.get("peer_id", 0));
			ready &= expected == Array(row.get("peers", Array()));
		}
		network["status"] = ready ? "ready" : "failed";
		if (ready) { network["port"] = port; }
		RAHGameTools::report_replication(network, rows, check_count);
		passed &= ready && (!check_count || bool(Dictionary(network["replication"])["passed"]));
		group["network"] = network;
	}
	group["passed"] = passed;
	return group;
}

void RAHExportTools::register_tools(RAHRegistry *p_registry) {
	registry = p_registry;
	_register_delivery_tools();
	for (const String &name : { "project_export", "game_run_template" }) {
		const bool export_tool = name == "project_export";
		Dictionary descriptor;
		descriptor["name"] = name;
		Dictionary props;
		props["preset"] = field("string");
		props["debug"] = field("boolean");
		Array required;
		if (export_tool) {
			props["path"] = field("string");
			required.push_back("preset");
			descriptor["description"] = "Export a preset of export_presets.cfg in process through the editor's export platform: no dialogs, output in a new run folder (created exclusively, with an unpredictable name) under the sandbox state folder, outside the workspace. path is a file name inside that folder (relative, no escapes; default: the preset name with the platform extension); debug selects the debug template (default false). Returns template {source: official|custom, option} (a preset that sets custom_template/debug or custom_template/release exports with that custom template, as the editor does), output_dir, files [{name, path, size, sha256}] (the executable, the separate pack and other outputs), errors and warnings from the export platform, plus editor_errors and editor_warnings from the export interval. Refusals, all before the run folder is created or anything is written: unknown_preset (lists presets), path_escape, unsaved (lists scenes), signing_required (the preset signs with an explicit identity or a signed Android release but names no usable signing data; also a failed export whose errors are about signing), templates_missing (details.version and details.folder name export_templates/<version> in the sandbox's user data, where the official templates are read from unless the preset names a custom template), unconfigured, unsafe_dependency_target (a GDExtension dependency target in the project is absolute or leaves the export folder; details name the extension and target), containment (the state folder or run folder path contains a link or junction, or the state folder is inside the workspace); an export that fails or produces a link is export_failed or containment. Read-only for project files. Blocks the editor while exporting (the connection keeps being serviced, but other calls wait); one run or export at a time. Export plugins that copy files to destinations of their own are outside these checks.";
		} else {
			props["duration"] = field("number");
			props["timeout"] = field("number");
			props["fps"] = field("integer");
			Dictionary strings = field("array");
			strings["items"] = field("string");
			props["user_args"] = strings;
			const Dictionary game = RAHGamePlan::schema()["properties"];
			props["instances"] = game["instances"];
			Dictionary network = game["network"];
			Dictionary(network["properties"]).erase("reconnects");
			props["network"] = network;
			Dictionary plans = game["plans"];
			Dictionary member = Dictionary(plans["items"])["properties"];
			member.erase("duration");
			member.erase("screenshots");
			member.erase("audio");
			props["plans"] = plans;
			props["probes"] = game["probes"];
			Dictionary timeline = game["timeline"];
			Dictionary event = timeline["items"];
			Dictionary inputs = event["properties"];
			for (const char *key : { "key", "mouse_button", "mouse_motion", "scroll", "factor", "touch", "touch_drag", "joy_button", "device", "position", "position_space", "call", "args" }) { inputs.erase(key); }
			event["required"] = Array{ "t", "action" };
			props["timeline"] = timeline;
			Dictionary movie = field("object");
			movie["additionalProperties"] = true; // Any request is refused with one specific code.
			props["movie"] = movie;
			descriptor["description"] = "Release-parity run: export the preset (default: the first preset for this platform) as project_export does, then run the official export template, not the RAH binary, with --main-pack on the exported pack, --headless, --audio-driver Dummy, --fixed-fps, a --quit-after limit, a log file, isolated user data and a wall-clock timeout. A preset that sets custom_template/debug or custom_template/release is refused with custom_template_refused, so the template that runs is always the installed official one. A timeline (action events only), probes (scalar properties, at/every in seconds) or instances enables an external main-scene driver. Check scripted_complete and probes. On Windows, instances names 2-4 isolated players sharing one export. Optional plans override timeline and probes by instance. Optional network {host, timeout?, checks?} runs loopback ENet. Inspect passed, instances, network.status and network.replication. game_stop ends the whole template group. No driver on ordinary runs. Check export.editor_errors and export.editor_warnings separately. user_args follow --. Defaults: duration=5 (max 600), fps=project physics rate, timeout=duration+30 (max 900), debug=false. Returns export (as project_export), the capped log, parsed errors and warnings, log_bytes, exit_code and ended_by: duration (clean exit 0, the limit or a quit with code 0), exited (other code), stopped (game_stop), timeout or crash. The log is read within a byte budget: a log larger than about 2.5 MiB keeps its first 1000 lines and its last 1000 lines and sets truncated. A movie request returns movie_unsupported_headless: Movie Maker crashes in the dummy renderer and writes no frames; use game_run screenshots in GPU mode. On Windows the game starts suspended and runs only inside a kill-on-close job (containment_unavailable, and the game is not started, when the job cannot be set up); it gets isolated APPDATA, LOCALAPPDATA and TEMP, and every inherited RAH_ variable is removed. The log file is flushed by the engine at exit, so a killed run may lose its last lines. Same refusals as project_export. Read-only for project files; one run at a time.";
		}
		Dictionary schema = field("object");
		schema["properties"] = props;
		schema["required"] = required;
		descriptor["input_schema"] = schema;
		descriptor["contexts"] = Array{ "data", "gpu" };
		descriptor["requires"] = Array{ "external_process" };
		Dictionary annotations;
		annotations["readOnlyHint"] = true;
		annotations["destructiveHint"] = false;
		annotations["idempotentHint"] = false;
		annotations["openWorldHint"] = false;
		descriptor["annotations"] = annotations;
		registry->register_core_tool(descriptor, export_tool ? callable_mp(this, &RAHExportTools::_project_export) : callable_mp(this, &RAHExportTools::_game_run_template));
	}	if (OS::get_singleton()->get_environment("RAH_TEST_TOOLS") == "1") {
		// Test-only: a synchronous call that keeps iterating the main loop, as the export
		// progress dialog does, so the transport tests need no real export.
		Dictionary descriptor;
		descriptor["name"] = "rah_test_block";
		descriptor["description"] = "Test-only synchronous call that iterates the main loop for the given seconds (0-120), guarded by RAH_TEST_TOOLS=1.";
		Dictionary props;
		props["seconds"] = field("number");
		Dictionary schema = field("object");
		schema["properties"] = props;
		schema["required"] = Array{ "seconds" };
		descriptor["input_schema"] = schema;
		descriptor["contexts"] = RAHLive::contexts("rah_test_block");
		Dictionary annotations;
		annotations["readOnlyHint"] = true;
		annotations["destructiveHint"] = false;
		annotations["idempotentHint"] = true;
		annotations["openWorldHint"] = false;
		descriptor["annotations"] = annotations;
		registry->register_core_tool(descriptor, callable_mp(this, &RAHExportTools::_test_block));
	}
}

Dictionary RAHExportTools::_test_block(const Dictionary &p_args) {
	const double seconds = p_args.get("seconds", 0.0);
	if (!number(seconds, 0, 120)) { return bad("seconds (0..120)"); }
	const uint64_t start = OS::get_singleton()->get_ticks_msec();
	const uint64_t end = start + uint64_t(seconds * 1000);
	int iterations = 0;
	while (OS::get_singleton()->get_ticks_msec() < end) {
		Main::iteration();
		iterations++;
		OS::get_singleton()->delay_usec(2000);
	}
	Dictionary reply;
	reply["blocked_ms"] = int64_t(OS::get_singleton()->get_ticks_msec() - start);
	reply["iterations"] = iterations;
	return reply;
}
