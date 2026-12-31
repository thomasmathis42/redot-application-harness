// rah: the Redot Application Harness launcher (design, section 5).
//
// The agent's MCP client starts `rah serve`. The launcher:
//   - creates or reopens a workspace (a copy of the project) for the session;
//   - gives the sandbox its own isolated user data (APPDATA, LOCALAPPDATA, TEMP);
//   - pins editor settings that affect saved output, and picks the debugger port;
//   - starts the RAH editor headless on the workspace;
//   - relays MCP between the client's stdio and the sandbox's local socket: from the
//     client only strict JSON objects that use no launcher name, and its own private lines
//     marked with a session secret that only the sandbox is given;
//   - restarts a sandbox that crashes, replaying the client's initialize;
//   - shortens one call's deadline when the sandbox asks for it over a private line;
//   - runs the sandbox's replay requests in a scratch editor with its own mirror of the
//     workspace, its own user data and its own job. The mirror reads and writes through
//     handles checked against links, and the job holds one process when external_process
//     is denied.
//
// Only this program writes to the client's stdout. The sandbox's output goes to log files.
//
// Redot Application Harness (RAH). MIT License. See LICENSE.

#ifndef _WIN32
#error "Only Windows is implemented so far."
#endif

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <bcrypt.h>
#include <fcntl.h>
#include <io.h>

#include "rah_json.h"
#include "../engine/modules/rah/rah_project_id.h"
#include "../engine/modules/rah/rah_atomic_file.h"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <climits>
#include <stdexcept>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <cwchar>
#include <deque>
#include <filesystem>
#include <fstream>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

namespace fs = std::filesystem;

static const char *RAH_LAUNCHER_VERSION = "0.1.0-alpha.1";
// One RAH release targets one Redot release (design, section 8).
static const int REDOT_MAJOR = 26;
static const int REDOT_MINOR = 3;

// ---------------------------------------------------------------------------------------
// Small helpers.

static std::wstring widen(const std::string &s) {
	if (s.empty()) {
		return std::wstring();
	}
	int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), nullptr, 0);
	std::wstring w(n, L'\0');
	MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), w.data(), n);
	return w;
}

static std::string narrow(const std::wstring &w) {
	if (w.empty()) {
		return std::string();
	}
	int n = WideCharToMultiByte(CP_UTF8, 0, w.data(), (int)w.size(), nullptr, 0, nullptr, nullptr);
	std::string s(n, '\0');
	WideCharToMultiByte(CP_UTF8, 0, w.data(), (int)w.size(), s.data(), n, nullptr, nullptr);
	return s;
}

static std::mutex g_log_mutex;
static std::ofstream g_log;

static void log_line(const std::string &msg, std::ofstream &output = g_log) {
	std::lock_guard<std::mutex> lock(g_log_mutex);
	std::time_t t = std::time(nullptr);
	char stamp[32];
	std::tm tm_buf;
	localtime_s(&tm_buf, &t);
	std::strftime(stamp, sizeof(stamp), "%H:%M:%S", &tm_buf);
	if (output.is_open()) {
		output << stamp << " " << msg << "\n";
		output.flush();
	}
	// stderr is shown by most MCP clients as server log output.
	std::fprintf(stderr, "[rah] %s\n", msg.c_str());
	std::fflush(stderr);
}

struct LauncherFailure {};

[[noreturn]] static void die(const std::string &msg) {
	log_line("error: " + msg);
	throw LauncherFailure{};
}

static std::string random_hex(size_t bytes) {
	std::vector<unsigned char> buf(bytes);
	if (BCryptGenRandom(nullptr, buf.data(), (ULONG)buf.size(), BCRYPT_USE_SYSTEM_PREFERRED_RNG) != 0) {
		die("could not get random bytes");
	}
	static const char *hex = "0123456789abcdef";
	std::string out;
	for (unsigned char c : buf) {
		out.push_back(hex[c >> 4]);
		out.push_back(hex[c & 15]);
	}
	return out;
}

static std::string json_string(const std::string &s) {
	std::string out = "\"";
	for (unsigned char c : s) {
		if (c == '"' || c == '\\') { out.push_back('\\'); out.push_back(c); }
		else if (c < 32) { char b[7]; std::snprintf(b, sizeof(b), "\\u%04x", c); out += b; }
		else { out.push_back(c); }
	}
	return out + "\"";
}

static std::string sha256(const std::string &bytes) {
	BCRYPT_ALG_HANDLE algorithm = nullptr;
	unsigned char hash[32];
	if (BCryptOpenAlgorithmProvider(&algorithm, BCRYPT_SHA256_ALGORITHM, nullptr, 0) != 0) { die("could not initialize SHA-256"); }
	const auto result = BCryptHash(algorithm, nullptr, 0, (PUCHAR)bytes.data(), (ULONG)bytes.size(), hash, sizeof(hash));
	BCryptCloseAlgorithmProvider(algorithm, 0);
	if (result != 0) { die("could not hash project data"); }
	static const char *hex = "0123456789abcdef";
	std::string out;
	for (unsigned char c : hash) { out.push_back(hex[c >> 4]); out.push_back(hex[c & 15]); }
	return out;
}

static std::string read_bytes(const fs::path &path) {
	std::ifstream file(path, std::ios::binary);
	if (!file) { die("could not read project data"); }
	return std::string(std::istreambuf_iterator<char>(file), {});
}

static void write_bytes(const fs::path &path, const std::string &bytes) {
	std::ofstream file(path, std::ios::binary | std::ios::trunc);
	file.write(bytes.data(), bytes.size());
	file.close();
	if (!file) { die("could not write session data"); }
}

static void write_json(const fs::path &path, const std::string &bytes) {
	const fs::path paths[] = {path, fs::path(path.wstring() + L".tmp"), fs::path(path.wstring() + L".rah-old-" + widen(random_hex(16)))};
	const auto hash = sha256(bytes);
	const bool saved = RAHAtomicFile::replace([&]() {
		HANDLE file = CreateFileW(paths[RAHAtomicFile::TEMPORARY].c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
		if (file == INVALID_HANDLE_VALUE) { return false; }
		DWORD written = 0;
		const bool ok = bytes.size() <= MAXDWORD && WriteFile(file, bytes.data(), (DWORD)bytes.size(), &written, nullptr) && written == bytes.size() && FlushFileBuffers(file);
		const bool closed = CloseHandle(file) != 0;
		return ok && closed;
	}, [&](RAHAtomicFile::Slot slot) {
		std::ifstream file(paths[slot], std::ios::binary);
		if (!file) { return false; }
		const std::string actual(std::istreambuf_iterator<char>(file), {});
		return !file.bad() && sha256(actual) == hash;
	}, [&](RAHAtomicFile::Slot slot) {
		return fs::exists(paths[slot]);
	}, [&](RAHAtomicFile::Slot from, RAHAtomicFile::Slot to) {
		// MoveFileW refuses an existing destination; never invoke overwrite semantics.
		return MoveFileW(paths[from].c_str(), paths[to].c_str()) != 0;
	}, [&](RAHAtomicFile::Slot slot) {
		return !fs::exists(paths[slot]) || DeleteFileW(paths[slot].c_str());
	}, [](int milliseconds) {
		std::this_thread::sleep_for(std::chrono::milliseconds(milliseconds));
	});
	if (!saved) { die("could not replace session JSON; recovery copies retained if needed"); }
}

static bool pending_handoff_exists(const fs::path &state) {
	for (const auto &entry : fs::directory_iterator(state)) {
		const auto name = entry.path().filename().wstring();
		if (name == L"pending-handoff.json" || name == L"pending-handoff.json.tmp" || name.rfind(L"pending-handoff.json.rah-old-", 0) == 0) { return true; }
	}
	return false;
}

static std::string project_id(const fs::path &project) {
	return RAHProjectId::compute(project.generic_wstring(), true, [](const std::wstring &key) {
		if (key.empty()) { return key; }
		std::wstring lower(key.size(), L'\0');
		if (LCMapStringEx(LOCALE_NAME_INVARIANT, LCMAP_LOWERCASE, key.data(), static_cast<int>(key.size()), lower.data(), static_cast<int>(lower.size()), nullptr, nullptr, 0) != static_cast<int>(key.size())) {
			die("could not normalize the project id");
		}
		return lower;
	}, [](const std::wstring &key) { return sha256(narrow(key)); });
}

using Clock = std::chrono::steady_clock;
using Deadline = Clock::time_point;
static constexpr size_t MAX_LINE_BYTES = 16 * 1024 * 1024;
static constexpr size_t MAX_QUEUE_BYTES = 32 * 1024 * 1024;
static constexpr size_t MAX_QUEUE_LINES = 1024;
static constexpr size_t MAX_IN_FLIGHT = 1024;
static constexpr int SEND_TIMEOUT_S = 10;

static std::mutex g_stdin_mutex;
static HANDLE g_stdin_event = nullptr;
static std::deque<std::string> g_stdin_lines;
static size_t g_stdin_bytes = 0;
static bool g_stdin_eof = false;
static bool g_stdin_stop = false;
static bool g_stdin_failed = false;

static bool client_disconnected() {
	std::lock_guard<std::mutex> lock(g_stdin_mutex);
	return g_stdin_eof || g_stdin_failed || g_stdin_stop;
}

struct OrdinalLess {
	bool operator()(const std::wstring &a, const std::wstring &b) const {
		const int result = CompareStringOrdinal(a.data(), static_cast<int>(a.size()), b.data(), static_cast<int>(b.size()), TRUE);
		if (!result) { die("ordinal comparison failed"); }
		return result == CSTR_LESS_THAN;
	}
};

static bool same_name(const std::wstring &a, const std::wstring &b) {
	return !OrdinalLess{}(a, b) && !OrdinalLess{}(b, a);
}

static fs::path absolute_path(const fs::path &p) {
	fs::path result = fs::weakly_canonical(fs::absolute(p)).lexically_normal();
	if (result.has_relative_path() && result.filename().empty()) { result = result.parent_path(); }
	return result;
}

static bool inside(const fs::path &path, const fs::path &root) {
	auto p = path.begin();
	for (const auto &part : root) {
		if (p == path.end() || !same_name(p->wstring(), part.wstring())) { return false; }
		++p;
	}
	return true;
}

// Refuse existing destination links, including junctions in any parent component.
static void no_reparse_parents(const fs::path &path) {
	fs::path current;
	for (const auto &part : path) {
		current /= part;
		const DWORD attr = GetFileAttributesW(current.c_str());
		if (attr == INVALID_FILE_ATTRIBUTES) {
			const DWORD error = GetLastError();
			if (error == ERROR_FILE_NOT_FOUND || error == ERROR_PATH_NOT_FOUND) { continue; }
			die("could not inspect a destination entry (error " + std::to_string(error) + ")");
		}
		if (attr & FILE_ATTRIBUTE_REPARSE_POINT) { die("a destination entry is a link or reparse point"); }
	}
}

static void make_directories(const fs::path &path) {
	no_reparse_parents(path);
	fs::create_directories(path);
	no_reparse_parents(path);
}

struct Handle {
	HANDLE value = nullptr;
	Handle() = default;
	explicit Handle(HANDLE h) : value(h) {}
	Handle(const Handle &) = delete;
	Handle &operator=(const Handle &) = delete;
	Handle(Handle &&other) noexcept : value(other.value) { other.value = nullptr; }
	~Handle() { reset(); }
	void reset(HANDLE h = nullptr) {
		if (value && value != INVALID_HANDLE_VALUE && !CloseHandle(value)) {
			log_line("could not close a Windows handle");
		}
		value = h;
	}
};

// ---------------------------------------------------------------------------------------
// Handle-checked file access (the replay mirror). A path can be swapped for a link between
// a check and its use, so the decision is made on the open handle: the entry itself is
// opened (a link is never followed), it is not a reparse point, and its final path lies
// inside a root whose own final path was taken the same way. Bytes are then read, written
// or deleted through that handle only, never by reopening the name.

static constexpr DWORD SHARE_ALL = FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE;

// The path Windows resolved the handle to, with every link in it followed and no trailing
// separator.
static bool final_path(HANDLE h, std::wstring &out) {
	// A volume without a drive letter has no DOS name. The root and what it holds then both
	// get the volume GUID form, and anything on another volume differs from it.
	static const DWORD volumes[] = { VOLUME_NAME_DOS, VOLUME_NAME_GUID };
	for (const DWORD volume : volumes) {
		std::wstring buf(1024, L'\0');
		for (;;) {
			const DWORD n = GetFinalPathNameByHandleW(h, buf.data(), static_cast<DWORD>(buf.size()), FILE_NAME_NORMALIZED | volume);
			if (n == 0) { break; }
			if (n < buf.size()) {
				buf.resize(n);
				while (buf.size() > 1 && buf.back() == L'\\') { buf.pop_back(); }
				out = std::move(buf);
				return true;
			}
			buf.assign(n, L'\0');
		}
	}
	return false;
}

static bool final_same(const std::wstring &a, const std::wstring &b) {
	return CompareStringOrdinal(a.data(), static_cast<int>(a.size()), b.data(), static_cast<int>(b.size()), TRUE) == CSTR_EQUAL;
}

// Strictly below `root`: the same leading names, compared as Windows compares them, and
// then a separator.
static bool final_inside(const std::wstring &path, const std::wstring &root) {
	return path.size() > root.size() && path[root.size()] == L'\\' &&
			CompareStringOrdinal(path.data(), static_cast<int>(root.size()), root.data(), static_cast<int>(root.size()), TRUE) == CSTR_EQUAL;
}

static bool delete_on_close(HANDLE h) {
	FILE_DISPOSITION_INFO gone{ TRUE };
	return SetFileInformationByHandle(h, FileDispositionInfo, &gone, sizeof(gone)) != 0;
}

enum class Checked {
	ok, // A plain file or folder inside the root; the handle is open.
	link, // A reparse point that itself lies inside the root; the handle is on the link.
	outside, // Reached through a link: the final path is not inside the root.
	missing,
	busy,
	failed,
};

struct CheckedFile {
	Handle handle;
	bool directory = false;
	bool created = false;
	DWORD attributes = 0;
	unsigned long long size = 0;
	FILETIME written{};
	std::wstring final;
	DWORD error = 0;
};

// Opens the entry at `path` and checks it against `root`, the final path of a folder. The
// facts in `out` come from the handle. An entry this call created and then found outside
// the root is removed again when `access` includes DELETE.
static Checked open_checked(const fs::path &path, const std::wstring &root, DWORD access, DWORD disposition, DWORD flags, CheckedFile &out, DWORD share = SHARE_ALL) {
	out.handle.reset(CreateFileW(path.c_str(), access, share, nullptr, disposition, flags | FILE_FLAG_OPEN_REPARSE_POINT, nullptr));
	out.error = GetLastError();
	if (out.handle.value == INVALID_HANDLE_VALUE) {
		out.handle.value = nullptr;
		if (out.error == ERROR_FILE_NOT_FOUND || out.error == ERROR_PATH_NOT_FOUND) { return Checked::missing; }
		return out.error == ERROR_SHARING_VIOLATION || out.error == ERROR_LOCK_VIOLATION ? Checked::busy : Checked::failed;
	}
	out.created = disposition != OPEN_EXISTING && out.error != ERROR_ALREADY_EXISTS;
	FILE_BASIC_INFO basic{};
	FILE_STANDARD_INFO standard{};
	if (!GetFileInformationByHandleEx(out.handle.value, FileBasicInfo, &basic, sizeof(basic)) ||
			!GetFileInformationByHandleEx(out.handle.value, FileStandardInfo, &standard, sizeof(standard)) ||
			!final_path(out.handle.value, out.final)) {
		out.error = GetLastError();
		if (out.created) { delete_on_close(out.handle.value); }
		out.handle.reset();
		return Checked::failed;
	}
	out.attributes = basic.FileAttributes;
	out.directory = standard.Directory != 0;
	out.size = static_cast<unsigned long long>(standard.EndOfFile.QuadPart);
	out.written.dwLowDateTime = basic.LastWriteTime.LowPart;
	out.written.dwHighDateTime = static_cast<DWORD>(basic.LastWriteTime.HighPart);
	if (!final_inside(out.final, root)) {
		if (out.created) { delete_on_close(out.handle.value); }
		return Checked::outside;
	}
	return (basic.FileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) ? Checked::link : Checked::ok;
}

// The final path of a folder that must be a real directory, not a link to one.
static std::wstring final_directory(const fs::path &path) {
	Handle dir(CreateFileW(path.c_str(), FILE_READ_ATTRIBUTES, SHARE_ALL, nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, nullptr));
	FILE_BASIC_INFO basic{};
	std::wstring out;
	if (dir.value == INVALID_HANDLE_VALUE || !GetFileInformationByHandleEx(dir.value, FileBasicInfo, &basic, sizeof(basic)) ||
			!(basic.FileAttributes & FILE_ATTRIBUTE_DIRECTORY) || (basic.FileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) || !final_path(dir.value, out)) {
		die("a session folder is missing, is a link or could not be resolved");
	}
	return out;
}

// Dies unless `path` is still the plain folder whose final path is `expected`.
static void require_directory(const fs::path &path, const std::wstring &expected) {
	if (!final_same(final_directory(path), expected)) { die("a session folder was moved or replaced by a link"); }
}

// Creates a folder and dies unless it is then a plain folder inside `root`.
static void make_checked_directories(const fs::path &path, const std::wstring &root) {
	make_directories(path);
	CheckedFile dir;
	if (open_checked(path, root, FILE_READ_ATTRIBUTES, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, dir) != Checked::ok || !dir.directory) {
		die("a replay folder is a link or lies outside the replay folder");
	}
}

// Reads a whole plain file of at most `limit` bytes inside `root`. False when there is no
// such file or it could not be read.
static bool read_checked(const fs::path &path, const std::wstring &root, size_t limit, std::string &out) {
	CheckedFile file;
	if (open_checked(path, root, GENERIC_READ, OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, file) != Checked::ok || file.directory || file.size > limit) { return false; }
	out.clear();
	char buf[65536];
	for (;;) {
		DWORD n = 0;
		if (!ReadFile(file.handle.value, buf, sizeof(buf), &n, nullptr) || out.size() + n > limit) { return false; }
		if (n == 0) { return true; }
		out.append(buf, n);
	}
}

// Replaces a plain file inside `root` with `bytes`; an existing link is refused, not followed.
static void write_checked(const fs::path &path, const std::wstring &root, const std::string &bytes) {
	CheckedFile file;
	DWORD written = 0;
	if (open_checked(path, root, GENERIC_WRITE | DELETE | FILE_READ_ATTRIBUTES, OPEN_ALWAYS, 0, file, FILE_SHARE_READ) != Checked::ok || file.directory ||
			bytes.size() > MAXDWORD || !WriteFile(file.handle.value, bytes.data(), static_cast<DWORD>(bytes.size()), &written, nullptr) ||
			written != bytes.size() || !SetEndOfFile(file.handle.value)) {
		die("could not write replay session data");
	}
}

// ---------------------------------------------------------------------------------------
// Options.

struct Options {
	fs::path project;
	std::string alias = "initial";
	std::map<std::string, fs::path> projects;
	fs::path editor;
	fs::path data_root;
	fs::path template_config, template_python, template_helper;
	fs::path delivery_root;
	std::string mode = "data";
	std::string session;
	std::string deny;
	bool fresh = false;
	bool test_tools = false;
	bool allow_mode_switch = false;
	int startup_timeout_s = 600;
	int call_timeout_s = 1800;
};

static void usage() {
	std::fprintf(stderr,
			"rah %s: Redot Application Harness launcher\n\n"
			"Usage:\n"
			"  rah serve --project <dir> --redot <RAH editor executable> [options]\n"
			"  rah version\n"
			"  rah clean [--older-than <days>] [--dry-run] [--force] [--data-root <dir>]\n\n"
			"Options for serve:\n"
			"  --projects <file>      Trusted project aliases (default: rah-projects.json next to rah)\n"
			"  --delivery-root <dir>  Parent for new deliveries (default: deliveries under the data root)\n"
			"  --template-config <ini> Verified templates archive configuration (portable bundle)\n"
			"  --template-python <exe> Trusted Python executable for the template installer\n"
			"  --mode <data|gpu>      Sandbox mode (default data)\n"
			"  --allow-mode-switch    Restart in GPU mode when required\n"
			"  --session <id>         Reopen or name a session (default: a new one)\n"
			"  --fresh                Recopy the workspace even if it exists\n"
			"  --test-tools           Permit explicitly enabled internal test tools\n"
			"  --deny <capabilities>  Deny a comma-separated set of capabilities\n"
			"  --data-root <dir>      Where workspaces live (default: %%LOCALAPPDATA%%\\rah)\n"
			"  --startup-timeout <s>  How long to wait for the editor to start (default 600)\n"
			"  --call-timeout <s>     Restart after an unanswered call (default 1800)\n",
			RAH_LAUNCHER_VERSION);
}

static int positive_seconds(const std::wstring &value) {
	if (value.empty() || value.find_first_not_of(L"0123456789") != std::wstring::npos) {
		die("timeouts must be positive whole seconds");
	}
	try {
		const auto n = std::stoull(value);
		if (n == 0 || n > INT_MAX) { die("timeout is out of range"); }
		return static_cast<int>(n);
	} catch (const std::invalid_argument &) { die("timeout is out of range"); }
	catch (const std::out_of_range &) { die("timeout is out of range"); }
}

static Options parse_options(int argc, wchar_t **argv) {
	Options o;
	fs::path catalog;
	for (int i = 2; i < argc; i++) {
		std::wstring a = argv[i];
		auto next = [&](const char *what) -> std::wstring {
			if (i + 1 >= argc) {
				die(std::string("missing value for ") + what);
			}
			return argv[++i];
		};
		if (a == L"--project") {
			o.project = next("--project");
		} else if (a == L"--delivery-root") {
			o.delivery_root = absolute_path(next("--delivery-root"));
		} else if (a == L"--template-python") {
			o.template_python = absolute_path(next("--template-python"));
		} else if (a == L"--template-config") {
			o.template_config = absolute_path(next("--template-config"));
		} else if (a == L"--projects") {
			catalog = fs::absolute(next("--projects"));
		} else if (a == L"--redot") {
			o.editor = next("--redot");
		} else if (a == L"--mode") {
			o.mode = narrow(next("--mode"));
		} else if (a == L"--session") {
			o.session = narrow(next("--session"));
		} else if (a == L"--deny") {
			o.deny = narrow(next("--deny"));
		} else if (a == L"--data-root") {
			o.data_root = next("--data-root");
		} else if (a == L"--allow-mode-switch") {
			o.allow_mode_switch = true;
		} else if (a == L"--test-tools") {
			o.test_tools = true;
		} else if (a == L"--fresh") {
			o.fresh = true;
		} else if (a == L"--startup-timeout") {
			o.startup_timeout_s = positive_seconds(next("--startup-timeout"));
		} else if (a == L"--call-timeout") {
			o.call_timeout_s = positive_seconds(next("--call-timeout"));
		} else {
			usage();
			die("unknown option");
		}
	}
	if (o.project.empty() || o.editor.empty()) {
		usage();
		die("serve needs --project and --redot");
	}
	if (o.mode != "data" && o.mode != "gpu") {
		die("mode must be data or gpu");
	}
	o.project = absolute_path(o.project);
	o.projects.emplace(o.alias, o.project);
	if (o.template_config.empty() != o.template_python.empty()) { die("pass --template-config and --template-python together"); }
	if (catalog.empty() || !o.template_config.empty()) {
		wchar_t exe[32768];
		const DWORD n = GetModuleFileNameW(nullptr, exe, 32768);
		if (!n || n >= 32768) { die("cannot locate the launcher"); }
		o.template_helper = fs::path(exe).parent_path() / L"tools" / L"rah_templates.py";
		if (catalog.empty()) {
			catalog = fs::path(exe).parent_path() / L"rah-projects.json";
			if (!fs::exists(catalog)) { catalog.clear(); }
		}
	}
	if (!catalog.empty()) {
		std::string json;
		if (!read_checked(catalog, final_directory(catalog.parent_path()), 65536, json)) { die("cannot read the project catalog"); }
		rah_json::Parser parser(json);
		const auto doc = parser.parse();
		if (!doc.valid || doc.duplicate_fields) { die("project catalog must be a JSON object with unique aliases"); }
		for (const auto &[alias, path] : parser.get_fields()) {
			if (alias.empty() || alias == "initial" || alias.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_-") != std::string::npos ||
					path.type != rah_json::Type::string || path.text.empty() || path.text.find('\0') != std::string::npos) {
				die("expected a project alias (letters, digits, dash or underscore, except initial) and a folder");
			}
			o.projects.emplace(alias, absolute_path(catalog.parent_path() / widen(path.text)));
		}
	}
	o.editor = absolute_path(o.editor);
	if (!o.data_root.empty()) { o.data_root = absolute_path(o.data_root); }
	return o;
}

// ---------------------------------------------------------------------------------------
// Workspace and isolation (design, sections 5 and 6).

struct Session {
	Handle lock;
	std::ofstream log;
	std::string id;
	fs::path dir;
	fs::path workspace; // The project copy.
	fs::path appdata;
	fs::path localappdata;
	fs::path temp;
	fs::path logs;
	std::string project_id;
	fs::path bridge_file;
	fs::path delivery_root;
	int debug_port = 0;
	// Final paths of the session folder and the workspace, taken on open handles before any
	// sandbox runs. Replay file access is checked against them.
	std::wstring final_dir;
	std::wstring final_workspace;
	// 64 random hex digits made once per launcher session. Only the launcher and its session
	// sandbox hold them (see private_line); they are never logged or sent to the client.
	std::string secret;
};

static bool is_skipped(const fs::path &rel) {
	size_t depth = 0;
	for (auto it = rel.begin(); it != rel.end(); ++it, ++depth) {
		const std::wstring name = it->wstring();
		if (same_name(name, L".git") || same_name(name, L".svn") || same_name(name, L".hg") || same_name(name, L".rah")) {
			return true;
		}
		if (same_name(name, L".godot")) {
			auto next = it;
			++next;
			if (depth != 0 || (next != rel.end() && !same_name(next->wstring(), L"imported"))) { return true; }
		}
	}
	return false;
}

static void copy_project(const fs::path &from, const fs::path &to) {
	try {
		make_directories(to);
		size_t files = 0;
		size_t links = 0;
		// No skip_permission_denied: an unreadable entry makes the copy fail.
		for (auto it = fs::recursive_directory_iterator(from); it != fs::recursive_directory_iterator(); ++it) {
			const fs::path rel = it->path().lexically_relative(from);
			const DWORD attr = GetFileAttributesW(it->path().c_str());
			if (attr == INVALID_FILE_ATTRIBUTES) { die("could not inspect a source entry; workspace copy failed"); }
			if (attr & FILE_ATTRIBUTE_REPARSE_POINT) {
				it.disable_recursion_pending();
				++links;
				continue;
			}
			if (is_skipped(rel)) {
				it.disable_recursion_pending();
				continue;
			}
			const fs::path dest = (to / rel).lexically_normal();
			if (rel.empty() || !inside(dest, to) || dest == to) { die("a copy destination escaped the workspace"); }
			no_reparse_parents(dest);
			if (it->is_directory()) { make_directories(dest); }
			else if (it->is_regular_file()) {
				make_directories(dest.parent_path());
				fs::copy_file(it->path(), dest, fs::copy_options::none);
				++files;
			} else { die("unsupported source entry; workspace copy failed"); }
		}
		log_line("workspace copied (" + std::to_string(files) + " files; " + std::to_string(links) + " links/reparse points skipped)");
	} catch (const fs::filesystem_error &) {
		die("workspace copy failed; a source or destination entry could not be accessed");
	}
}

static int free_local_port() {
	SOCKET s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
	if (s == INVALID_SOCKET) { die("could not create a port reservation socket"); }
	sockaddr_in a{};
	a.sin_family = AF_INET;
	a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
	a.sin_port = 0;
	if (bind(s, (sockaddr *)&a, sizeof(a)) != 0) {
		if (closesocket(s) != 0) { log_line("could not close the port reservation socket"); }
		die("could not find a free local port");
	}
	int len = sizeof(a);
	const bool found = getsockname(s, (sockaddr *)&a, &len) == 0;
	if (closesocket(s) != 0) { die("could not close the port reservation socket"); }
	if (!found) { die("could not read the reserved local port"); }
	return ntohs(a.sin_port);
}

// Editor settings that change saved output, pinned so every sandbox saves the same way
// (design, sections 5 and 14), plus the sandbox's own debugger port.
static void write_editor_settings(const Session &s) {
	const fs::path dir = s.appdata / "redot";
	make_directories(dir);
	char name[64];
	std::snprintf(name, sizeof(name), "editor_settings-%d.%d.tres", REDOT_MAJOR, REDOT_MINOR);
	no_reparse_parents(dir / name);
	std::ofstream f(dir / name, std::ios::binary);
	f << "[gd_resource type=\"EditorSettings\" format=3]\n\n[resource]\n";
	f << "network/debug/remote_port = " << s.debug_port << "\n";
	f << "filesystem/on_save/compress_binary_resources = true\n";
	f.close();
	if (!f) { die("could not write sandbox editor settings"); }
}

static fs::path data_root(const fs::path &option) {
	if (!option.empty()) { return absolute_path(option); }
	wchar_t value[32768];
	const DWORD n = GetEnvironmentVariableW(L"LOCALAPPDATA", value, 32768);
	if (!n || n >= 32768) { die("LOCALAPPDATA is not set; pass --data-root"); }
	return absolute_path(fs::path(value) / L"rah");
}

static double marker_time(const fs::path &path) {
	std::ifstream file(path);
	double value = 0;
	file >> value;
	return file ? value : 0;
}

static void clean_workspaces(const fs::path &root, int days, bool dry_run, bool force) {
	no_reparse_parents(root);
	const fs::path workspaces = root / L"workspaces";
	if (!fs::is_directory(workspaces)) { return; }
	no_reparse_parents(workspaces);
	const auto now = std::time(nullptr);
	for (const auto &project : fs::directory_iterator(workspaces)) {
		no_reparse_parents(project.path());
		if (!project.is_directory()) { continue; }
		for (const auto &session : fs::directory_iterator(project.path())) {
			const auto dir = session.path();
			no_reparse_parents(dir);
			if (!session.is_directory() || !inside(dir, workspaces) || dir == workspaces) { continue; }
			const auto used = marker_time(dir / L"last-used");
			if (used <= 0 || now - used < static_cast<long long>(days) * 86400) { continue; }
			const auto transaction = marker_time(dir / L"last-transaction");
			const bool pending = fs::exists(dir / L"state" / L"transactions" / L"pending.json");
			const bool pending_handoff = fs::is_directory(dir / L"state") && pending_handoff_exists(dir / L"state");
			const bool unhanded = transaction > 0 && marker_time(dir / L"last-handoff") <= transaction;
			if (!force && (pending || pending_handoff || unhanded)) { continue; }
			const auto lock_path = root / L"locks" / (project.path().filename().wstring() + L"-" + dir.filename().wstring() + L".lock");
			make_directories(lock_path.parent_path());
			no_reparse_parents(lock_path);
			Handle lock(CreateFileW(lock_path.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr));
			if (lock.value == INVALID_HANDLE_VALUE) { continue; }
			// Reject the complete tree before recursive deletion, including junctions.
			bool safe = true;
			for (auto it = fs::recursive_directory_iterator(dir); it != fs::recursive_directory_iterator(); ++it) {
				const DWORD attr = GetFileAttributesW(it->path().c_str());
				if (attr == INVALID_FILE_ATTRIBUTES || (attr & FILE_ATTRIBUTE_REPARSE_POINT)) { safe = false; break; }
			}
			if (!safe) { log_line("cleanup skipped a workspace containing links"); continue; }
			if (!dry_run) { fs::remove_all(dir); }
			const std::string name = project.path().filename().string() + "/" + dir.filename().string();
			const std::string reason = pending ? "pending transaction" : pending_handoff ? "pending handoff outcome" : unhanded ? "transactions after the last applied handoff" : "idle and no unhanded-off transactions";
			log_line(std::string(dry_run ? "cleanup would remove workspace " : "cleanup removed workspace ") + name + ": " + reason + (force && (pending || pending_handoff || unhanded) ? " (--force overrides protection)" : ""));
		}
	}
}

static Session prepare_session(const Options &o) {
	Session s;
	fs::path root = o.data_root;
	if (root.empty()) {
		wchar_t buf[32768];
		DWORD n = GetEnvironmentVariableW(L"LOCALAPPDATA", buf, 32768);
		if (n == 0 || n >= 32768) {
			die("LOCALAPPDATA is not set; pass --data-root");
		}
		root = fs::path(buf) / L"rah";
	}
	root = absolute_path(root);
	s.delivery_root = o.delivery_root.empty() ? root / L"deliveries" : o.delivery_root;
	if (inside(s.delivery_root, root / L"workspaces") || inside(s.delivery_root, root / L"locks")) {
		die("delivery root must be outside managed workspaces and locks");
	}
	for (const auto &entry : o.projects) {
		if (!entry.second.empty() && inside(s.delivery_root, entry.second)) { die("delivery root must be outside source projects"); }
	}
	no_reparse_parents(s.delivery_root);
	const fs::path project = o.project;
	const bool created = project.empty(); // Private aliases have no host source directory.
	if (!created && inside(root, project)) { die("the data root must be outside the source project"); }
	no_reparse_parents(root);
	if (!created && !fs::exists(project / L"project.godot")) {
		die("no project.godot in the project folder");
	}
	const std::string pid = created ? sha256("created:" + project_id(o.projects.at("initial")) + ":" + o.alias).substr(0, 16) : project_id(project);
	s.project_id = pid;
	wchar_t person_data[32768];
	const DWORD person_length = GetEnvironmentVariableW(L"APPDATA", person_data, 32768);
	if (!created && person_length > 0 && person_length < 32768) { s.bridge_file = fs::path(person_data) / L"Redot" / L"rah" / widen("bridge-" + pid + ".json"); }

	s.id = o.session;
	if (s.id.empty()) {
		std::time_t t = std::time(nullptr);
		std::tm tm_buf;
		localtime_s(&tm_buf, &t);
		char b[32];
		std::strftime(b, sizeof(b), "%Y%m%d-%H%M%S", &tm_buf);
		s.id = std::string(b) + "-" + random_hex(2);
	}
	for (char c : s.id) {
		if (!isalnum((unsigned char)c) && c != '-' && c != '_') {
			die("session ids may only contain letters, digits, '-' and '_'");
		}
	}
	s.dir = root / L"workspaces" / widen(pid) / widen(s.id);
	const fs::path locks = root / L"locks";
	if (!created && (inside(s.dir, project) || inside(project, s.dir) || inside(locks, project) || inside(project, locks))) {
		die("the session and lock directories must not overlap the source project");
	}
	// The lock lives outside the session tree, so --fresh can never remove it.
	make_directories(locks);
	const fs::path lock_path = locks / (widen(pid + "-" + s.id) + L".lock");
	no_reparse_parents(lock_path);
	s.lock.value = CreateFileW(lock_path.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
	if (s.lock.value == INVALID_HANDLE_VALUE) {
		const DWORD error = GetLastError();
		if (error == ERROR_SHARING_VIOLATION || error == ERROR_LOCK_VIOLATION) {
			die("this session is already in use by another launcher");
		}
		die("could not acquire the exclusive session lock (error " + std::to_string(error) + ")");
	}
	no_reparse_parents(s.dir);
	s.workspace = s.dir / L"project";
	s.appdata = s.dir / L"user" / L"appdata";
	s.localappdata = s.dir / L"user" / L"localappdata";
	s.temp = s.dir / L"user" / L"temp";
	s.logs = s.dir / L"logs";
	make_directories(s.logs);
	make_directories(s.appdata);
	make_directories(s.localappdata);
	make_directories(s.temp);
	// Tools that install files into the sandbox's user data (the export template installer)
	// accept only a folder that carries this marker, so the person's own data is never one.
	no_reparse_parents(s.dir / L"user" / L"rah-sandbox");
	write_bytes(s.dir / L"user" / L"rah-sandbox", "rah-sandbox-session 1\n" + s.id + "\n" + pid + "\n");

	no_reparse_parents(s.logs / L"launcher.log");
	s.log.open(s.logs / L"launcher.log", std::ios::app);
	if (!s.log) { die("could not open the launcher log"); }

	no_reparse_parents(s.workspace);
	if (o.fresh) {
		for (const auto &target : { s.workspace, s.dir / L"state" }) {
			if (!fs::exists(target)) { continue; }
			no_reparse_parents(target);
			if (!inside(target, s.dir) || target == s.dir) { die("fresh target escaped the session"); }
			for (auto it = fs::recursive_directory_iterator(target); it != fs::recursive_directory_iterator(); ++it) {
				no_reparse_parents(it->path());
			}
			fs::remove_all(target);
		}
		fs::remove(s.dir / L"last-handoff");
		fs::remove(s.dir / L"last-transaction");
	}
	const fs::path copying = s.dir / L"copy-incomplete";
	no_reparse_parents(copying);
	if (o.fresh) { fs::remove(copying); }
	if (fs::exists(copying)) { die("a previous workspace copy failed; retry with --fresh"); }
	no_reparse_parents(s.workspace / L"project.godot");
	if (!fs::exists(s.workspace / L"project.godot")) {
		std::ofstream marker(copying, std::ios::binary);
		marker.close();
		if (!marker) { die("could not mark the workspace copy in progress"); }
		if (created) {
			make_directories(s.workspace);
			write_bytes(s.workspace / L"project.godot", "config_version=5\n\n[application]\nconfig/name=\"" + o.alias +
					"\"\n\n[rendering]\nrenderer/rendering_method=\"gl_compatibility\"\n");
		} else {
			copy_project(project, s.workspace);
		}
		const fs::path state = s.dir / L"state";
		make_directories(state / L"origin-blobs");
		std::string manifest = "{\"format\":1,\"files\":{";
		bool first = true;
		for (auto it = fs::recursive_directory_iterator(s.workspace); it != fs::recursive_directory_iterator(); ++it) {
			const auto rel = it->path().lexically_relative(s.workspace);
			if (same_name(rel.begin()->wstring(), L".godot")) { it.disable_recursion_pending(); continue; }
			if (!it->is_regular_file()) { continue; }
			const std::string bytes = read_bytes(it->path());
			const std::string hash = sha256(bytes);
			write_bytes(state / L"origin-blobs" / widen(hash), bytes);
			if (!first) { manifest += ","; }
			first = false;
			manifest += json_string(narrow(rel.generic_wstring())) + ":" + json_string(hash);
		}
		write_json(state / L"origin.json", manifest + "}}");
		if (!fs::is_regular_file(s.workspace / L"project.godot")) { die("workspace copy failed: project.godot is missing or was skipped"); }
		if (!fs::remove(copying)) { die("could not complete the workspace copy"); }
	} else {
		log_line("reopening the existing workspace");
	}
	write_bytes(s.dir / L"last-used", std::to_string(std::time(nullptr)));
	s.debug_port = free_local_port();
	write_editor_settings(s);
	s.final_dir = final_directory(s.dir);
	s.final_workspace = final_directory(s.workspace);
	if (!final_inside(s.final_workspace, s.final_dir)) { die("the workspace is not inside its session folder"); }
	s.secret = random_hex(32);
	return s;
}

// ---------------------------------------------------------------------------------------
// The sandbox process.

struct Sandbox {
	fs::path players;
	CheckedFile player_dir;
	void clear_players();

	PROCESS_INFORMATION pi{};
	HANDLE job = nullptr;
	bool assigned = false;
	int port = 0;
	std::string token;
	int generation = 0;

	bool running() const {
		if (!pi.hProcess) { return false; }
		const DWORD state = WaitForSingleObject(pi.hProcess, 0);
		if (state == WAIT_FAILED) { die("could not query the sandbox process"); }
		return state == WAIT_TIMEOUT;
	}

	DWORD exit_code() const {
		DWORD code = 0;
		if (pi.hProcess && !GetExitCodeProcess(pi.hProcess, &code)) { die("could not read the sandbox exit code"); }
		return code;
	}

	void stop() {
		if (job && !TerminateJobObject(job, 1)) { die("could not terminate the sandbox job"); }
		if (pi.hProcess) {
			if (!assigned && running() && !TerminateProcess(pi.hProcess, 1)) { die("could not terminate the suspended sandbox"); }
			if (WaitForSingleObject(pi.hProcess, 10000) != WAIT_OBJECT_0) { die("could not reap the sandbox process"); }
		}
		if (job) {
			const auto deadline = Clock::now() + std::chrono::seconds(10);
			for (;;) {
				JOBOBJECT_BASIC_ACCOUNTING_INFORMATION info{};
				if (!QueryInformationJobObject(job, JobObjectBasicAccountingInformation, &info, sizeof(info), nullptr)) {
					die("could not inspect the sandbox job while draining it");
				}
				if (info.ActiveProcesses == 0) { break; }
				if (Clock::now() >= deadline) { die("the old sandbox job did not drain; refusing to start another writer"); }
				std::this_thread::sleep_for(std::chrono::milliseconds(10));
			}
		}
		auto close = [](HANDLE &h) {
			if (h) {
				if (!CloseHandle(h)) { die("could not close a sandbox handle"); }
				h = nullptr;
			}
		};
		close(pi.hThread);
		close(pi.hProcess);
		close(job);
		if (player_dir.handle.value) {
			try { clear_players(); }
			catch (...) { log_line("private player folder retained after sandbox shutdown"); }
			player_dir.handle.reset();
		}
		pi = PROCESS_INFORMATION{};
		assigned = false;
	}

	~Sandbox() {
		try { stop(); }
		catch (...) {
			// Closing the job remains the final kill-on-close containment fallback.
			if (job && !CloseHandle(job)) { log_line("could not close the sandbox job during cleanup"); }
			if (pi.hThread && !CloseHandle(pi.hThread)) { log_line("could not close the sandbox thread during cleanup"); }
			if (pi.hProcess && !CloseHandle(pi.hProcess)) { log_line("could not close the sandbox process during cleanup"); }
		}
	}
};

static std::wstring quote_arg(const std::wstring &a) {
	if (!a.empty() && a.find_first_of(L" \t\"") == std::wstring::npos) {
		return a;
	}
	std::wstring o = L"\"";
	size_t backslashes = 0;
	for (wchar_t c : a) {
		if (c == L'\\') {
			backslashes++;
		} else if (c == L'"') {
			o.append(backslashes * 2 + 1, L'\\');
			o.push_back(L'"');
			backslashes = 0;
			continue;
		} else {
			backslashes = 0;
		}
		o.push_back(c);
	}
	o.append(backslashes, L'\\');
	o.push_back(L'"');
	return o;
}

using Environment = std::map<std::wstring, std::wstring, OrdinalLess>;

// The launcher's own environment with the settings every editor it starts shares.
static Environment inherited_environment(const Options &o) {
	Environment vars;
	wchar_t *block = GetEnvironmentStringsW();
	if (!block) { die("could not read the process environment"); }
	for (const wchar_t *p = block; *p; p += wcslen(p) + 1) {
		const std::wstring entry = p;
		// Starting at one preserves special drive-directory names beginning with '='.
		const size_t eq = entry.find(L'=', 1);
		if (eq != std::wstring::npos) { vars[entry.substr(0, eq)] = entry.substr(eq + 1); }
	}
	if (!FreeEnvironmentStringsW(block)) { die("could not free the process environment"); }
	if (!o.test_tools) { vars.erase(L"RAH_TEST_TOOLS"); }
	vars[L"RAH_DENY"] = widen(o.deny);
	// Only build_environment hands out the session secret; a value the launcher itself was
	// started with reaches no editor.
	vars.erase(L"RAH_LAUNCHER_SECRET");
	return vars;
}

// True when the comma-separated capability list names `capability`, which is lower case.
// Spaces around an item and the case of its ASCII letters do not matter.
static bool denies(const std::string &list, const std::string &capability) {
	for (size_t start = 0;;) {
		const size_t comma = list.find(',', start);
		std::string item = list.substr(start, comma == std::string::npos ? std::string::npos : comma - start);
		const size_t first = item.find_first_not_of(" \t");
		const size_t last = item.find_last_not_of(" \t");
		item = first == std::string::npos ? std::string() : item.substr(first, last - first + 1);
		for (char &c : item) {
			if (c >= 'A' && c <= 'Z') { c = static_cast<char>(c - 'A' + 'a'); }
		}
		if (item == capability) { return true; }
		if (comma == std::string::npos) { return false; }
		start = comma + 1;
	}
}

// A line of the private launcher protocol as only the launcher can write it. Every such
// line carries the session secret, which the session sandbox was given in
// RAH_LAUNCHER_SECRET and which no client ever sees, so the sandbox can tell the launcher's
// lines from anything a client managed to get relayed. `members` is the object's content
// without its braces. Never log the result.
static std::string private_line(const Session &s, const std::string &members) {
	return "{" + members + ",\"rah_secret\":\"" + s.secret + "\"}";
}

static std::wstring environment_block(const Environment &vars) {
	std::wstring out;
	for (const auto &kv : vars) {
		out += kv.first + L"=" + kv.second;
		out.push_back(L'\0');
	}
	out.push_back(L'\0');
	return out;
}

static std::wstring build_environment(const Options &o, const Session &s, const Sandbox &sb) {
	Environment vars = inherited_environment(o);
	vars[L"APPDATA"] = s.appdata.wstring();
	vars[L"LOCALAPPDATA"] = s.localappdata.wstring();
	vars[L"TEMP"] = s.temp.wstring();
	vars[L"TMP"] = s.temp.wstring();
	vars[L"RAH_PORT"] = std::to_wstring(sb.port);
	vars[L"RAH_TOKEN"] = widen(sb.token);
	vars[L"RAH_LAUNCHER_SECRET"] = widen(s.secret);
	vars[L"RAH_SESSION"] = widen(s.id);
	vars[L"RAH_PROJECT_ALIAS"] = widen(o.alias);
	std::wstring aliases;
	for (const auto &entry : o.projects) {
		if (!aliases.empty()) { aliases += L","; }
		aliases += widen(entry.first);
	}
	vars[L"RAH_PROJECTS"] = aliases;
	vars[L"RAH_STATE_DIR"] = (s.dir / L"state").wstring();
	vars[L"RAH_PLAYER_DIR"] = sb.players.wstring();
	vars[L"RAH_DELIVERY_ROOT"] = s.delivery_root.wstring();
	// Only the trusted portable installation supplies the delivery verifier.
	vars[L"RAH_VERIFY_PYTHON"] = o.template_python.wstring();
	vars[L"RAH_VERIFY_CONFIG"] = o.template_config.wstring();
	vars[L"RAH_VERIFY_ROOT"] = o.template_helper.parent_path().parent_path().wstring();
	return environment_block(vars);
}

struct ProcessAttributes {
	std::vector<unsigned char> storage;
	LPPROC_THREAD_ATTRIBUTE_LIST list = nullptr;
	ProcessAttributes(HANDLE (&handles)[2]) {
		SIZE_T size = 0;
		if (InitializeProcThreadAttributeList(nullptr, 1, 0, &size) || GetLastError() != ERROR_INSUFFICIENT_BUFFER) {
			die("could not size the child handle list");
		}
		storage.resize(size);
		list = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(storage.data());
		if (!InitializeProcThreadAttributeList(list, 1, 0, &size)) {
			list = nullptr;
			die("could not initialize the child handle list");
		}
		if (!UpdateProcThreadAttribute(list, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST, handles, sizeof(handles), nullptr, nullptr)) {
			const DWORD error = GetLastError();
			DeleteProcThreadAttributeList(list);
			list = nullptr;
			die("could not restrict child handle inheritance (error " + std::to_string(error) + ")");
		}
	}
	~ProcessAttributes() { if (list) { DeleteProcThreadAttributeList(list); } }
};

// Create the next <kind>-<n>.log; each kind has its own numbers. Logs outlive the launcher, so
// the number continues after the highest one in the folder and an existing entry of any kind is
// never opened.
static Handle create_numbered_log(const fs::path &logs, const std::wstring &kind, SECURITY_ATTRIBUTES &sa, fs::path &path) {
	const std::wstring prefix = kind + L"-", suffix = L".log";
	for (int attempt = 0; attempt < 16; attempt++) {
		no_reparse_parents(logs);
		unsigned long long highest = 0;
		for (const auto &entry : fs::directory_iterator(logs)) {
			const std::wstring name = entry.path().filename().wstring();
			if (name.size() <= prefix.size() + suffix.size() || !same_name(name.substr(0, prefix.size()), prefix) ||
					!same_name(name.substr(name.size() - suffix.size()), suffix)) { continue; }
			const std::wstring digits = name.substr(prefix.size(), name.size() - prefix.size() - suffix.size());
			if (digits.find_first_not_of(L"0123456789") != std::wstring::npos) { continue; }
			// A number that is out of range reads as ULLONG_MAX.
			highest = std::max(highest, std::wcstoull(digits.c_str(), nullptr, 10));
		}
		if (highest == ULLONG_MAX) { die("the " + narrow(kind) + " log numbers are used up; remove the highest numbered " + narrow(kind) + " log"); }
		path = logs / (prefix + std::to_wstring(highest + 1) + suffix);
		no_reparse_parents(path);
		// With the reparse flag, a link that appears after the check is a collision and is not followed.
		Handle file(CreateFileW(path.c_str(), GENERIC_WRITE, FILE_SHARE_READ, &sa, CREATE_NEW, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT, nullptr));
		if (file.value != INVALID_HANDLE_VALUE) { return file; }
		const DWORD error = GetLastError();
		if (error != ERROR_FILE_EXISTS) { die("could not create the " + narrow(kind) + " log file (error " + std::to_string(error) + ")"); }
	}
	die("could not reserve a new " + narrow(kind) + " log file");
}

static void start_sandbox(const Options &o, const Session &s, Sandbox &sb, std::ofstream &launch_log = g_log) {
	// Pin this generation's scratch directory against rename until its job drains.
	const std::wstring name = L"players-" + widen(random_hex(8));
	sb.players = s.dir / L"state" / name;
	no_reparse_parents(sb.players.parent_path());
	if (!CreateDirectoryW(sb.players.c_str(), nullptr) ||
			open_checked(sb.players, s.final_dir, DELETE | FILE_READ_ATTRIBUTES, OPEN_EXISTING,
					FILE_FLAG_BACKUP_SEMANTICS, sb.player_dir, FILE_SHARE_READ | FILE_SHARE_WRITE) != Checked::ok ||
			!sb.player_dir.directory || !final_same(sb.player_dir.final, s.final_dir + L"\\state\\" + name)) {
		sb.player_dir.handle.reset();
		die("could not reserve the private player directory");
	}
	sb.generation++;
	sb.port = free_local_port();
	sb.token = random_hex(32);

	std::vector<std::wstring> args = { o.editor.wstring() };
	if (o.mode == "gpu") {
		// --single-window embeds the editor's dialogs, popups and tooltips in its hidden main window.
		args.insert(args.end(), { L"--rah-background", L"--single-window" });
	} else {
		args.push_back(L"--headless");
	}
	args.insert(args.end(), { L"--editor", L"--path", s.workspace.wstring(), L"--audio-driver", L"Dummy", L"--quit-after", L"2147483647" });
	std::wstring cmd;
	for (auto &a : args) {
		if (!cmd.empty()) {
			cmd.push_back(L' ');
		}
		cmd += quote_arg(a);
	}
	std::wstring env = build_environment(o, s, sb);

	SECURITY_ATTRIBUTES sa{ sizeof(sa), nullptr, TRUE };
	fs::path log_path;
	Handle log_file = create_numbered_log(s.logs, L"sandbox", sa, log_path);
	Handle nul_in(CreateFileW(L"NUL", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, &sa, OPEN_EXISTING, 0, nullptr));
	if (nul_in.value == INVALID_HANDLE_VALUE) { die("could not open the sandbox null input"); }
	HANDLE handles[] = { nul_in.value, log_file.value };
	ProcessAttributes attributes(handles);
	STARTUPINFOEXW si{};
	si.StartupInfo.cb = sizeof(si);
	si.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
	si.StartupInfo.hStdInput = nul_in.value;
	si.StartupInfo.hStdOutput = log_file.value;
	si.StartupInfo.hStdError = log_file.value;
	si.lpAttributeList = attributes.list;

	if (sb.job || sb.pi.hProcess) { die("the previous sandbox generation has not been drained"); }
	sb.job = CreateJobObjectW(nullptr, nullptr);
	if (!sb.job) { die("could not create the sandbox job"); }
	JOBOBJECT_EXTENDED_LIMIT_INFORMATION li{};
	li.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
	if (!SetInformationJobObject(sb.job, JobObjectExtendedLimitInformation, &li, sizeof(li))) {
		die("could not enable sandbox job containment");
	}

	std::vector<wchar_t> cmd_buf(cmd.begin(), cmd.end());
	cmd_buf.push_back(L'\0');
	if (client_disconnected()) { return; }
	if (!CreateProcessW(o.editor.c_str(), cmd_buf.data(), nullptr, nullptr, TRUE,
			CREATE_UNICODE_ENVIRONMENT | CREATE_NO_WINDOW | CREATE_SUSPENDED | EXTENDED_STARTUPINFO_PRESENT,
			env.data(), s.workspace.c_str(), &si.StartupInfo, &sb.pi)) {
		const DWORD error = GetLastError();
		die("could not start the RAH editor (error " + std::to_string(error) + ")");
	}
	if (!AssignProcessToJobObject(sb.job, sb.pi.hProcess)) {
		const DWORD error = GetLastError();
		die("could not contain the suspended sandbox (error " + std::to_string(error) + ")");
	}
	sb.assigned = true;
	if (ResumeThread(sb.pi.hThread) == static_cast<DWORD>(-1)) {
		const DWORD error = GetLastError();
		die("could not resume the sandbox (error " + std::to_string(error) + ")");
	}
	log_line("sandbox generation " + std::to_string(sb.generation) + " started (" + narrow(log_path.filename().wstring()) + ")", launch_log);
}

// ---------------------------------------------------------------------------------------
// Socket connection to the sandbox.

struct Link {
	SOCKET sock = INVALID_SOCKET;
	WSAEVENT event = WSA_INVALID_EVENT;
	std::string inbuf;

	void close() {
		if (event != WSA_INVALID_EVENT) {
			if (sock != INVALID_SOCKET && WSAEventSelect(sock, nullptr, 0) != 0) {
				log_line("could not detach the sandbox socket event");
			}
			if (!WSACloseEvent(event)) { log_line("could not close the sandbox socket event"); }
			event = WSA_INVALID_EVENT;
		}
		if (sock != INVALID_SOCKET) {
			if (closesocket(sock) != 0) { log_line("could not close the sandbox socket"); }
			sock = INVALID_SOCKET;
		}
		inbuf.clear();
	}
	~Link() { close(); }

	WSAEVENT ready_event() {
		if (sock == INVALID_SOCKET) { return WSA_INVALID_EVENT; }
		if (event == WSA_INVALID_EVENT) {
			event = WSACreateEvent();
			if (event == WSA_INVALID_EVENT || WSAEventSelect(sock, event, FD_READ | FD_CLOSE) != 0) {
				if (event != WSA_INVALID_EVENT) {
					WSACloseEvent(event);
					event = WSA_INVALID_EVENT;
				}
				die("could not watch the sandbox socket");
			}
		}
		return event;
	}

	bool send_line(const std::string &line, Deadline deadline = Deadline::max(), bool cancel_on_eof = false) {
		deadline = std::min(deadline, Clock::now() + std::chrono::seconds(SEND_TIMEOUT_S));
		std::string data = line;
		data.push_back('\n');
		size_t sent = 0;
		while (sock != INVALID_SOCKET && sent < data.size() && Clock::now() < deadline && (!cancel_on_eof || !client_disconnected())) {
			const int chunk = static_cast<int>(std::min<size_t>(65536, data.size() - sent));
			const int n = send(sock, data.data() + sent, chunk, 0);
			if (n > 0) { sent += static_cast<size_t>(n); continue; }
			if (n == 0 || WSAGetLastError() != WSAEWOULDBLOCK) { break; }
			fd_set wf;
			FD_ZERO(&wf);
			FD_SET(sock, &wf);
			timeval tv{ 0, 10000 };
			if (select(0, nullptr, &wf, nullptr, &tv) == SOCKET_ERROR) { break; }
		}
		if (sent == data.size() && Clock::now() <= deadline) { return true; }
		log_line("sandbox send failed or exceeded its deadline");
		close();
		return false;
	}

	// Drains available lines up to a per-call cap so the relay stays responsive to client input and deadlines.
	bool read_lines(std::vector<std::string> &out, int timeout_ms, bool *more = nullptr) {
		if (more) { *more = false; }
		if (sock == INVALID_SOCKET) { return false; }
		if (timeout_ms > 0) {
			fd_set rf;
			FD_ZERO(&rf);
			FD_SET(sock, &rf);
			timeval tv{ timeout_ms / 1000, (timeout_ms % 1000) * 1000 };
			const int r = select(0, &rf, nullptr, nullptr, &tv);
			if (r == SOCKET_ERROR) { return false; }
			if (r == 0) { return true; }
		}
		bool closed_event = false;
		if (event != WSA_INVALID_EVENT) {
			WSANETWORKEVENTS net_events{};
			if (WSAEnumNetworkEvents(sock, event, &net_events) == SOCKET_ERROR) { return false; }
			if ((net_events.lNetworkEvents & FD_CLOSE) && net_events.iErrorCode[FD_CLOSE_BIT] != 0) {
				closed_event = true;
			}
		}
		char buf[65536];
		size_t total_read = 0;
		static constexpr size_t MAX_READ_BURST = 4 * 1024 * 1024;
		for (;;) {
			const int n = recv(sock, buf, sizeof(buf), 0);
			if (n == SOCKET_ERROR) {
				if (WSAGetLastError() == WSAEWOULDBLOCK) { return !closed_event; }
				return false;
			}
			if (n == 0) { return false; }
			const size_t prev_size = inbuf.size();
			inbuf.append(buf, static_cast<size_t>(n));
			size_t consumed = 0;
			size_t scan = prev_size;
			for (;;) {
				const size_t pos = inbuf.find('\n', scan);
				if (pos == std::string::npos) { break; }
				if (pos - consumed > MAX_LINE_BYTES) { log_line("sandbox message exceeded the line limit"); return false; }
				std::string line = inbuf.substr(consumed, pos - consumed);
				consumed = pos + 1;
				scan = consumed;
				if (!line.empty() && line.back() == '\r') { line.pop_back(); }
				if (!line.empty()) { out.push_back(std::move(line)); }
			}
			if (consumed > 0) { inbuf.erase(0, consumed); }
			if (inbuf.size() > MAX_LINE_BYTES) { log_line("sandbox message exceeded the line limit"); return false; }
			total_read += static_cast<size_t>(n);
			if (total_read >= MAX_READ_BURST || out.size() >= MAX_QUEUE_LINES) {
				if (more) { *more = true; }
				return true;
			}
		}
	}
};

static bool bridge_control(const Session &s, Link &link, const std::string &line) {
	const auto message = rah_json::parse(line);
	if (!message.bridge_control) { return false; }
	if (!message.bridge_query) { return true; }
	std::string reply = "\"rah_bridge_reply\":" + std::to_string(*message.bridge_query) + ",\"project_id\":" + json_string(s.project_id);
	bool found = false;
	try {
		if (!s.bridge_file.empty() && fs::is_regular_file(s.bridge_file) && fs::file_size(s.bridge_file) <= 16384) {
			const std::string bytes = read_bytes(s.bridge_file);
			rah_json::Parser parser(bytes);
			const auto parsed_message = parser.parse();
			if (parsed_message.valid && !parsed_message.duplicate_fields) {
				const auto &f = parser.get_fields();
				const auto port = f.find("port"), token = f.find("token"), id = f.find("project_id"), pid = f.find("pid");
				if (port != f.end() && token != f.end() && id != f.end() && pid != f.end() && pid->second.type == rah_json::Type::number && port->second.type == rah_json::Type::number &&
						token->second.type == rah_json::Type::string && id->second.type == rah_json::Type::string && id->second.text == s.project_id &&
						token->second.text.size() == 64 && token->second.text.find_first_not_of("0123456789abcdefABCDEF") == std::string::npos) {
					unsigned n = 0;
					const auto &text = port->second.text;
					const auto parsed = std::from_chars(text.data(), text.data() + text.size(), n);
					DWORD process_id = 0;
					const auto &pid_text = pid->second.text;
					const auto parsed_pid = std::from_chars(pid_text.data(), pid_text.data() + pid_text.size(), process_id);
					Handle process(parsed_pid.ec == std::errc() && parsed_pid.ptr == pid_text.data() + pid_text.size() && process_id > 0 ? OpenProcess(SYNCHRONIZE, FALSE, process_id) : nullptr);
					if (parsed.ec == std::errc() && parsed.ptr == text.data() + text.size() && n > 0 && n <= 65535 &&
							process.value && process.value != INVALID_HANDLE_VALUE && WaitForSingleObject(process.value, 0) == WAIT_TIMEOUT) {
						reply += ",\"port\":" + std::to_string(n) + ",\"token\":" + json_string(token->second.text);
						found = true;
					}
				}
			}
		}
	} catch (...) { /* A stale or unreadable bridge is unavailable. */ }
	if (!found) { reply += ",\"port\":0,\"token\":\"\""; }
	link.send_line(private_line(s, reply + ",\"found\":" + (found ? "true" : "false")));
	return true;
}

static bool connect_sandbox(const Session &s, Sandbox &sb, Link &link, Deadline deadline) {
	while (Clock::now() < deadline && !client_disconnected()) {
		if (!sb.running()) {
			log_line("the sandbox exited during startup (exit code " + std::to_string(sb.exit_code()) + "); see its log");
			return false;
		}
		link.sock = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
		if (link.sock == INVALID_SOCKET) { die("could not create the sandbox socket"); }
		u_long nonblocking = 1;
		if (ioctlsocket(link.sock, FIONBIO, &nonblocking) != 0) { die("could not make the sandbox socket nonblocking"); }
		sockaddr_in a{};
		a.sin_family = AF_INET;
		a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
		a.sin_port = htons(static_cast<u_short>(sb.port));
		bool connected = connect(link.sock, reinterpret_cast<sockaddr *>(&a), sizeof(a)) == 0;
		if (!connected && WSAGetLastError() == WSAEWOULDBLOCK) {
			while (Clock::now() < deadline && !client_disconnected()) {
				fd_set wf, ef;
				FD_ZERO(&wf); FD_ZERO(&ef);
				FD_SET(link.sock, &wf); FD_SET(link.sock, &ef);
				timeval tv{ 0, 10000 };
				const int ready = select(0, nullptr, &wf, &ef, &tv);
				if (ready == SOCKET_ERROR) { break; }
				if (ready > 0) {
					int error = 0;
					int length = sizeof(error);
					connected = getsockopt(link.sock, SOL_SOCKET, SO_ERROR, reinterpret_cast<char *>(&error), &length) == 0 && error == 0;
					break;
				}
			}
		}
		if (connected && Clock::now() < deadline && !client_disconnected()) {
			BOOL nodelay = TRUE;
			if (setsockopt(link.sock, IPPROTO_TCP, TCP_NODELAY, reinterpret_cast<const char *>(&nodelay), sizeof(nodelay)) != 0) {
				die("could not configure the sandbox socket");
			}
			if (!link.send_line(private_line(s, "\"rah_token\":\"" + sb.token + "\""), deadline, true)) { return false; }
			while (Clock::now() < deadline && !client_disconnected()) {
				std::vector<std::string> lines;
				if (!link.read_lines(lines, 10)) { return false; }
				if (!lines.empty()) {
					if (Clock::now() < deadline && lines.size() == 1 && rah_json::parse(lines[0]).handshake_ok) {
						log_line("connected to the sandbox");
						return true;
					}
					log_line("the sandbox refused the session token or sent an invalid handshake");
					return false;
				}
			}
			break;
		}
		link.close();
		std::this_thread::sleep_for(std::chrono::milliseconds(10));
	}
	if (!client_disconnected()) { log_line("the sandbox startup deadline expired"); }
	return false;
}

// ---------------------------------------------------------------------------------------
// The relay. The queue and EOF are always read or changed under the same mutex.

static void stdin_reader() {
	char buf[65536];
	std::string pending;
	const HANDLE in = GetStdHandle(STD_INPUT_HANDLE);
	for (;;) {
		{
			std::lock_guard<std::mutex> lock(g_stdin_mutex);
			if (g_stdin_stop) { break; }
		}
		DWORD n = 0;
		if (!ReadFile(in, buf, sizeof(buf), &n, nullptr) || n == 0) { break; }
		pending.append(buf, n);
		size_t consumed = 0;
		bool failed = false;
		for (;;) {
			const size_t pos = pending.find('\n', consumed);
			if (pos == std::string::npos) { break; }
			if (pos - consumed > MAX_LINE_BYTES) { failed = true; break; }
			std::string line = pending.substr(consumed, pos - consumed);
			consumed = pos + 1;
			if (!line.empty() && line.back() == '\r') { line.pop_back(); }
			if (line.empty()) { continue; }
			std::lock_guard<std::mutex> lock(g_stdin_mutex);
			if (g_stdin_lines.size() == MAX_QUEUE_LINES || line.size() > MAX_QUEUE_BYTES - g_stdin_bytes) { failed = true; break; }
			g_stdin_bytes += line.size();
			g_stdin_lines.push_back(std::move(line));
			if (g_stdin_event && !SetEvent(g_stdin_event)) { log_line("could not signal the input event"); }
		}
		pending.erase(0, consumed);
		if (failed || pending.size() > MAX_LINE_BYTES) {
			std::lock_guard<std::mutex> lock(g_stdin_mutex);
			g_stdin_failed = true;
			if (g_stdin_event && !SetEvent(g_stdin_event)) { log_line("could not signal the input event"); }
			break;
		}
	}
	std::lock_guard<std::mutex> lock(g_stdin_mutex);
	g_stdin_eof = true;
	if (g_stdin_event && !SetEvent(g_stdin_event)) { log_line("could not signal the input event"); }
}

struct InputReader {
	Handle event;
	std::thread thread;
	InputReader() : event(CreateEventW(nullptr, TRUE, FALSE, nullptr)) {
		if (!event.value) { die("could not create the input event"); }
		{
			std::lock_guard<std::mutex> lock(g_stdin_mutex);
			g_stdin_event = event.value;
		}
		try {
			thread = std::thread(stdin_reader);
		} catch (...) {
			std::lock_guard<std::mutex> lock(g_stdin_mutex);
			g_stdin_event = nullptr;
			throw;
		}
	}
	~InputReader() {
		{
			std::lock_guard<std::mutex> lock(g_stdin_mutex);
			g_stdin_stop = true;
		}
		// Cancellation can race entry into ReadFile; retry until the reader exits.
		for (;;) {
			const DWORD result = WaitForSingleObject(thread.native_handle(), 10);
			if (result == WAIT_OBJECT_0) { break; }
			if (result == WAIT_FAILED) { log_line("could not wait for the input reader"); std::terminate(); }
			if (!CancelSynchronousIo(thread.native_handle()) && GetLastError() != ERROR_NOT_FOUND) {
				log_line("could not cancel the input reader");
				std::terminate();
			}
		}
		thread.join();
		std::lock_guard<std::mutex> lock(g_stdin_mutex);
		g_stdin_event = nullptr;
	}
};

static void write_stdout(const std::string &line) {
	std::fwrite(line.data(), 1, line.size(), stdout);
	std::fputc('\n', stdout);
	std::fflush(stdout);
}

struct PendingCall {
	std::string raw_id;
	std::string request;
	Deadline sent;
	// Set by the sandbox's rah_call_deadline line; it only ever moves earlier.
	Deadline due = Deadline::max();
};
using Calls = std::map<rah_json::Id, PendingCall>;

static bool successful_tool_result(const std::string &line);

// ---------------------------------------------------------------------------------------
// The replay sandbox (verified adapters). Over private lines the session sandbox asks for a
// scratch editor: it works on a mirror of the workspace with its own user data and its own
// job, so recording and verifying never touch the agent's editor or the person's data.
//
//   sandbox -> launcher  {"rah_replay_request": n, "mode": "data|gpu", "base": "project|minimal",
//                         "addon_folder": "addons/<folder>", "base_files": [...],
//                         "deadline_s": s, "runs": k}
//   sandbox -> launcher  {"rah_replay_cancel": n}
//   launcher -> sandbox  {"rah_replay_reply": n, "status": "done|timeout|crashed|cancelled|error",
//                         "exit_code": c, "rah_secret": "<the session secret>"}
//
// One request runs at a time; the others wait in arrival order. A request starts `runs`
// editors one after another, each from the same reset state and each with its own deadline.

static constexpr int PRIVATE_SECONDS_MIN = 5;
static constexpr int PRIVATE_SECONDS_MAX = 600;
static constexpr int REPLAY_DEFAULT_DEADLINE_S = 120;
static constexpr int REPLAY_MAX_RUNS = 64;
static constexpr size_t REPLAY_MAX_QUEUED = 64;
static constexpr size_t REPLAY_MAX_BASE_FILES = 4096;

struct ReplayJob {
	unsigned long long id = 0;
	std::string mode = "data";
	bool minimal = false;
	std::vector<fs::path> base_files; // Validated, relative to the workspace.
	int deadline_s = REPLAY_DEFAULT_DEADLINE_S;
	int runs = 1;
};

struct ReplayCancelled {};
// The live workspace changed while it was being mirrored; the mirror starts over.
struct ReplayRetry {};

static void replay_checkpoint(HANDLE cancel) {
	if (WaitForSingleObject(cancel, 0) != WAIT_TIMEOUT) { throw ReplayCancelled{}; }
}

// A workspace-relative path as the sandbox spells it: forward slashes only, no drive, no
// dot segments, nothing Windows would rewrite, and not inside a folder the workspace skips.
static bool replay_relative_path(const std::string &text, fs::path &out) {
	if (text.empty() || text.size() > 1024) { return false; }
	fs::path result;
	size_t start = 0;
	for (;;) {
		const size_t slash = text.find('/', start);
		const std::string part = text.substr(start, slash == std::string::npos ? std::string::npos : slash - start);
		if (part.empty() || part.back() == '.' || part.back() == ' ' || part.find_first_of("\\:*?\"<>|") != std::string::npos) { return false; }
		for (unsigned char c : part) {
			if (c < 32 || c == 127) { return false; }
		}
		result /= widen(part);
		if (slash == std::string::npos) { break; }
		start = slash + 1;
	}
	if (is_skipped(result)) { return false; }
	out = result;
	return true;
}

// The replay folder: its path and its final path, checked on a handle before each run.
struct ReplayRoot {
	fs::path path;
	std::wstring final;
};

// Deletes one entry of the replay folder through a checked handle. A link is unlinked,
// never followed, and nothing that resolves outside the replay folder is touched.
static bool remove_replay_entry(const fs::path &path, const ReplayRoot &root, HANDLE cancel) {
	CheckedFile entry;
	const Checked state = open_checked(path, root.final, DELETE | FILE_READ_ATTRIBUTES | FILE_WRITE_ATTRIBUTES, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, entry);
	if (state == Checked::missing) { return true; }
	if (state == Checked::outside) { die("a replay cleanup target resolved outside the replay folder"); }
	if (state != Checked::ok && state != Checked::link) { return false; }
	if (state == Checked::ok && entry.directory) {
		std::vector<fs::path> children;
		std::error_code ec;
		for (fs::directory_iterator it(path, ec), end; !ec && it != end; it.increment(ec)) { children.push_back(it->path()); }
		if (ec) { return false; }
		// A child listed through a folder that was swapped for a link fails its own check.
		for (const auto &child : children) {
			if (cancel) { replay_checkpoint(cancel); }
			if (!remove_replay_entry(child, root, cancel)) { return false; }
		}
	}
	if (entry.attributes & FILE_ATTRIBUTE_READONLY) {
		// A failure to clear the attribute shows up as a failed delete.
		FILE_BASIC_INFO basic{};
		basic.FileAttributes = FILE_ATTRIBUTE_NORMAL;
		SetFileInformationByHandle(entry.handle.value, FileBasicInfo, &basic, sizeof(basic));
	}
	return delete_on_close(entry.handle.value);
}

// A replay that just ended can hold its files for a moment, so removal is retried.
static void clear_replay_entry(const fs::path &path, const ReplayRoot &root, HANDLE cancel) {
	if (!inside(path, root.path) || path == root.path) { die("a replay cleanup target escaped the replay folder"); }
	for (int attempt = 0; !remove_replay_entry(path, root, cancel); ++attempt) {
		if (attempt == 19) { die("could not clear a replay entry; another process may hold it"); }
		if (!cancel) { std::this_thread::sleep_for(std::chrono::milliseconds(100)); }
		else if (WaitForSingleObject(cancel, 100) != WAIT_TIMEOUT) { throw ReplayCancelled{}; }
	}
}

void Sandbox::clear_players() {
	// Reuse the checked replay walker. Never scan other generations or session data.
	const ReplayRoot root{ players, player_dir.final };
	for (const auto &child : fs::directory_iterator(players)) {
		clear_replay_entry(child.path(), root, nullptr);
	}
	if (!delete_on_close(player_dir.handle.value)) { log_line("could not remove the private player directory"); }
}

struct MirrorEntry {
	bool directory = false;
	unsigned long long size = 0;
	FILETIME written{};
};
// Keyed by the forward-slash relative path, so a folder sorts before what it holds.
using MirrorSet = std::map<std::wstring, MirrorEntry, OrdinalLess>;

// What the replay project must hold: the whole workspace, or for a minimal base only
// project.godot, the add-ons, the project adapters, the import cache and the listed files.
static MirrorSet replay_source_entries(const Session &s, const ReplayJob &job, HANDLE cancel) {
	std::vector<fs::path> roots;
	if (job.minimal) {
		roots = { fs::path(L"project.godot"), fs::path(L"addons"), fs::path(L"rah") / L"adapters", fs::path(L".godot") };
		roots.insert(roots.end(), job.base_files.begin(), job.base_files.end());
	}
	const size_t fixed_roots = roots.size() - job.base_files.size();
	std::vector<bool> found(roots.size(), false);
	MirrorSet entries;
	std::error_code ec;
	fs::recursive_directory_iterator it(s.workspace, ec), end;
	for (; !ec && it != end; it.increment(ec)) {
		replay_checkpoint(cancel);
		const fs::path rel = it->path().lexically_relative(s.workspace);
		if (is_skipped(rel)) {
			it.disable_recursion_pending();
			continue;
		}
		// The entry's kind, size and time come from a handle on the entry itself. A link is
		// left out with everything below it. An entry that is gone, or that resolves outside
		// the workspace because a folder above it became a link, restarts the walk.
		CheckedFile data;
		const Checked state = open_checked(it->path(), s.final_workspace, FILE_READ_ATTRIBUTES, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, data);
		if (state == Checked::link) {
			it.disable_recursion_pending();
			continue;
		}
		if (state != Checked::ok) { throw ReplayRetry{}; }
		data.handle.reset();
		const bool directory = data.directory;
		if (job.minimal) {
			bool selected = false;
			bool ancestor = false;
			for (size_t i = 0; i < roots.size(); ++i) {
				if (inside(rel, roots[i])) {
					selected = true;
					found[i] = true;
				} else if (directory && inside(roots[i], rel)) {
					ancestor = true;
				}
			}
			if (!selected && !ancestor) {
				it.disable_recursion_pending();
				continue;
			}
		}
		MirrorEntry entry;
		entry.directory = directory;
		entry.size = data.size;
		entry.written = data.written;
		entries[rel.generic_wstring()] = entry;
	}
	if (ec) { throw ReplayRetry{}; }
	for (size_t i = fixed_roots; i < roots.size(); ++i) {
		if (!found[i]) { die("a listed replay base file is not in the workspace"); }
	}
	return entries;
}

// Removes what the replay project should not hold: extras, entries whose kind changed, and
// every link, so that nothing is ever written through one.
static void prune_replay_project(const fs::path &dir, const std::wstring &prefix, const MirrorSet &wanted, const ReplayRoot &root, HANDLE cancel, size_t &removed) {
	std::vector<fs::path> children;
	for (const auto &entry : fs::directory_iterator(dir)) { children.push_back(entry.path()); }
	for (const auto &child : children) {
		replay_checkpoint(cancel);
		CheckedFile have;
		const Checked state = open_checked(child, root.final, FILE_READ_ATTRIBUTES, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, have);
		if (state == Checked::missing) { continue; }
		if (state != Checked::ok && state != Checked::link) { die("could not inspect a replay project entry, or it lies outside the replay folder"); }
		have.handle.reset();
		const std::wstring key = prefix + child.filename().wstring();
		const auto want = wanted.find(key);
		if (state == Checked::link || want == wanted.end() || want->second.directory != have.directory) {
			clear_replay_entry(child, root, cancel);
			++removed;
		} else if (have.directory) {
			prune_replay_project(child, key + L"/", wanted, root, cancel, removed);
		}
	}
}

// Compares two open files from their current positions to their ends.
static bool same_file_bytes(HANDLE a, HANDLE b, HANDLE cancel) {
	std::vector<char> first_bytes(1 << 16), second_bytes(1 << 16);
	for (;;) {
		replay_checkpoint(cancel);
		DWORD first = 0;
		DWORD second = 0;
		if (!ReadFile(a, first_bytes.data(), static_cast<DWORD>(first_bytes.size()), &first, nullptr) ||
				!ReadFile(b, second_bytes.data(), static_cast<DWORD>(second_bytes.size()), &second, nullptr)) { return false; }
		if (first != second || std::memcmp(first_bytes.data(), second_bytes.data(), first) != 0) { return false; }
		if (first == 0) { return true; }
	}
}

enum class Mirrored { same, copied, failed };

// One attempt to make `target` hold what the workspace file `source` holds. A file is left
// alone when its size and write time match, restamped when only its bytes match, and copied
// otherwise; the copy keeps the write time, so the next mirror is cheap.
//
// The workspace file is opened once, as itself: a link is refused, and so is a file whose
// final path is not inside the workspace. Its bytes are read from that handle only. The
// replay file is written the same way, through a handle that was checked before the first
// byte. `error` says why an attempt failed.
static Mirrored mirror_file(const Session &s, const ReplayRoot &root, const std::wstring &project_final, const fs::path &source, const fs::path &target,
		const MirrorEntry &want, bool cache, HANDLE cancel, DWORD &error) {
	CheckedFile have;
	Checked state = open_checked(target, project_final, FILE_READ_ATTRIBUTES | FILE_WRITE_ATTRIBUTES, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, have);
	if (state == Checked::outside) { die("a replay project entry resolved outside the replay project"); }
	if (state == Checked::link || (state == Checked::ok && have.directory)) {
		have.handle.reset();
		clear_replay_entry(target, root, cancel);
		state = Checked::missing;
	}
	if (state != Checked::ok && state != Checked::missing) {
		error = have.error;
		return Mirrored::failed;
	}
	const bool exists = state == Checked::ok;
	if (exists && have.size == want.size && CompareFileTime(&have.written, &want.written) == 0) { return Mirrored::same; }

	CheckedFile in;
	state = open_checked(source, s.final_workspace, GENERIC_READ, OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, in);
	if (state == Checked::missing || state == Checked::link || state == Checked::outside) {
		// The workspace changed under the mirror. An import cache file is simply left out.
		if (!cache) { throw ReplayRetry{}; }
		error = ERROR_FILE_NOT_FOUND;
		return Mirrored::failed;
	}
	if (state != Checked::ok) {
		error = in.error;
		return Mirrored::failed;
	}

	if (exists && have.size == in.size) {
		CheckedFile old;
		if (open_checked(target, project_final, GENERIC_READ, OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, old) == Checked::ok &&
				same_file_bytes(in.handle.value, old.handle.value, cancel)) {
			// Without the stamp the next mirror only compares the bytes again.
			SetFileTime(have.handle.value, nullptr, nullptr, &in.written);
			return Mirrored::same;
		}
		LARGE_INTEGER start{};
		if (!SetFilePointerEx(in.handle.value, start, nullptr, FILE_BEGIN)) {
			error = GetLastError();
			return Mirrored::failed;
		}
	}
	if (exists && (have.attributes & (FILE_ATTRIBUTE_READONLY | FILE_ATTRIBUTE_HIDDEN | FILE_ATTRIBUTE_SYSTEM))) {
		// A failure to clear the attributes shows up as a failed open below.
		FILE_BASIC_INFO basic{};
		basic.FileAttributes = FILE_ATTRIBUTE_NORMAL;
		SetFileInformationByHandle(have.handle.value, FileBasicInfo, &basic, sizeof(basic));
	}
	have.handle.reset();

	// OPEN_ALWAYS never truncates on open, so nothing is changed before the check passes.
	CheckedFile out;
	state = open_checked(target, project_final, GENERIC_WRITE | DELETE | FILE_READ_ATTRIBUTES, OPEN_ALWAYS, FILE_FLAG_SEQUENTIAL_SCAN, out, FILE_SHARE_READ);
	if (state == Checked::outside || state == Checked::link) { die("a replay project entry became a link while the project was mirrored"); }
	if (state != Checked::ok || out.directory) {
		error = out.error;
		return Mirrored::failed;
	}
	std::vector<char> bytes(1 << 20);
	for (;;) {
		replay_checkpoint(cancel);
		DWORD got = 0;
		DWORD put = 0;
		if (!ReadFile(in.handle.value, bytes.data(), static_cast<DWORD>(bytes.size()), &got, nullptr)) {
			error = GetLastError();
			return Mirrored::failed;
		}
		if (got == 0) { break; }
		if (!WriteFile(out.handle.value, bytes.data(), got, &put, nullptr) || put != got) {
			error = GetLastError();
			return Mirrored::failed;
		}
	}
	if (!SetEndOfFile(out.handle.value) || !SetFileTime(out.handle.value, nullptr, nullptr, &in.written)) {
		error = GetLastError();
		return Mirrored::failed;
	}
	return Mirrored::copied;
}

// Brings <session>/replay/project back to the workspace's current state.
static void mirror_replay_project(const Session &s, const ReplayJob &job, const ReplayRoot &root, HANDLE cancel) {
	const fs::path project = root.path / L"project";
	const std::wstring project_final = root.final + L"\\project";
	make_directories(project);
	require_directory(project, project_final);
	// The workspace is still the folder the session started with, not a link put in its place.
	require_directory(s.workspace, s.final_workspace);
	const MirrorSet wanted = replay_source_entries(s, job, cancel);
	size_t removed = 0;
	size_t copied = 0;
	prune_replay_project(project, L"", wanted, root, cancel, removed);
	for (const auto &item : wanted) {
		replay_checkpoint(cancel);
		const fs::path rel(item.first);
		const fs::path target = project / rel;
		if (item.second.directory) {
			const bool made = CreateDirectoryW(target.c_str(), nullptr) != 0;
			if (!made && GetLastError() != ERROR_ALREADY_EXISTS) { die("could not create a replay project folder"); }
			CheckedFile dir;
			const Checked state = open_checked(target, project_final, FILE_READ_ATTRIBUTES | (made ? DELETE : 0), OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, dir);
			if (state != Checked::ok || !dir.directory) {
				// A folder just made through a link is taken away again.
				if (made && state == Checked::outside) { delete_on_close(dir.handle.value); }
				die("a replay project folder is a link or lies outside the replay project");
			}
			continue;
		}
		// The session editor may be rewriting its import cache; the replay editor reimports
		// whatever could not be copied. Any other file must arrive intact.
		const bool cache = same_name(rel.begin()->wstring(), L".godot");
		for (int attempt = 0;; ++attempt) {
			DWORD error = 0;
			const Mirrored result = mirror_file(s, root, project_final, s.workspace / rel, target, item.second, cache, cancel, error);
			if (result == Mirrored::copied) { ++copied; }
			if (result != Mirrored::failed) { break; }
			if ((error == ERROR_SHARING_VIOLATION || error == ERROR_LOCK_VIOLATION) && attempt < (cache ? 4 : 40)) {
				if (WaitForSingleObject(cancel, 50) != WAIT_TIMEOUT) { throw ReplayCancelled{}; }
				continue;
			}
			if (cache) {
				clear_replay_entry(target, root, cancel);
				break;
			}
			die("could not mirror a workspace file into the replay project (error " + std::to_string(error) + ")");
		}
	}
	CheckedFile settings;
	if (open_checked(project / L"project.godot", project_final, FILE_READ_ATTRIBUTES, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, settings) != Checked::ok || settings.directory) {
		die("the replay project has no project.godot");
	}
	log_line("replay project mirrored (" + std::to_string(copied) + " files copied; " + std::to_string(removed) + " entries removed)");
}

// The session's editor settings with the replay pins: English UI text and built-in file
// dialogs, which recorded locators and dialog handling rely on, and a debugger port of its
// own. Every other line is kept.
static std::string replay_editor_settings(const std::string &text, int debug_port) {
	static const char *const keys[] = { "interface/editor/editor_language", "interface/editor/use_native_file_dialogs", "network/debug/remote_port" };
	const std::string pins = "interface/editor/editor_language = \"en\"\ninterface/editor/use_native_file_dialogs = false\nnetwork/debug/remote_port = " + std::to_string(debug_port) + "\n";
	std::string out;
	bool in_resource = false;
	bool placed = false;
	for (size_t pos = 0; pos < text.size();) {
		const size_t newline = text.find('\n', pos);
		const size_t next = newline == std::string::npos ? text.size() : newline + 1;
		std::string line = text.substr(pos, next - pos);
		pos = next;
		std::string bare = line;
		while (!bare.empty() && (bare.back() == '\n' || bare.back() == '\r')) { bare.pop_back(); }
		if (!bare.empty() && bare.front() == '[') {
			in_resource = bare == "[resource]";
			if (line.back() != '\n') { line.push_back('\n'); }
			out += line;
			if (in_resource && !placed) {
				out += pins;
				placed = true;
			}
			continue;
		}
		bool pinned = false;
		for (const char *key : keys) {
			const size_t length = std::char_traits<char>::length(key);
			const size_t after = bare.compare(0, length, key) == 0 ? bare.find_first_not_of(" \t", length) : std::string::npos;
			pinned = pinned || (after != std::string::npos && bare[after] == '=');
		}
		if (!in_resource || !pinned) { out += line; }
	}
	if (!placed) {
		if (!out.empty() && out.back() != '\n') { out.push_back('\n'); }
		out += "\n[resource]\n" + pins;
	}
	return out;
}

static void write_replay_editor_settings(const Session &s, const ReplayRoot &root) {
	const fs::path to = root.path / L"appdata" / "redot";
	make_checked_directories(to, root.final);
	const int debug_port = free_local_port();
	bool written = false;
	std::error_code ec;
	for (fs::directory_iterator it(s.appdata / "redot", ec), end; !ec && it != end; it.increment(ec)) {
		const std::wstring name = it->path().filename().wstring();
		if (name.rfind(L"editor_settings-", 0) != 0 || name.size() < 5 || name.compare(name.size() - 5, 5, L".tres") != 0) { continue; }
		// The session editor may be saving this file right now; an unreadable copy is skipped,
		// and so is a link or anything that resolves outside the session folder.
		std::string text;
		if (!read_checked(it->path(), s.final_dir, MAX_LINE_BYTES, text) || text.find("[gd_resource") == std::string::npos) { continue; }
		write_checked(to / name, root.final, replay_editor_settings(text, debug_port));
		written = true;
	}
	if (!written) {
		char name[64];
		std::snprintf(name, sizeof(name), "editor_settings-%d.%d.tres", REDOT_MAJOR, REDOT_MINOR);
		write_checked(to / name, root.final, replay_editor_settings("[gd_resource type=\"EditorSettings\" format=3]\n\n[resource]\nfilesystem/on_save/compress_binary_resources = true\n", debug_port));
	}
}

// Every run starts from the same state: the project as the workspace has it now, and empty
// user data, temp and state folders that hold only the pinned editor settings.
static void prepare_replay_run(const Session &s, const ReplayJob &job, const ReplayRoot &root, HANDLE cancel) {
	make_directories(root.path);
	// The replay folder is still the launcher's own folder, not a link put in its place.
	require_directory(s.dir, s.final_dir);
	require_directory(root.path, root.final);
	for (int attempt = 0;; ++attempt) {
		try {
			mirror_replay_project(s, job, root, cancel);
			break;
		} catch (const ReplayRetry &) {
			if (attempt == 2) { die("the workspace kept changing while the replay project was mirrored"); }
		}
	}
	for (const wchar_t *name : { L"appdata", L"localappdata", L"temp", L"state" }) {
		clear_replay_entry(root.path / name, root, cancel);
		make_checked_directories(root.path / name, root.final);
	}
	write_replay_editor_settings(s, root);
}

// With child processes refused the editor has to be the single process of its job. The
// console wrapper (<name>.console.exe) cannot be: it starts <name>.exe as a child and brings
// a console host with it. The editor it wraps is started directly instead.
static fs::path unwrapped_editor(const fs::path &editor) {
	static const std::wstring suffix = L".console.exe";
	const std::wstring name = editor.filename().wstring();
	if (name.size() <= suffix.size() || !same_name(name.substr(name.size() - suffix.size()), suffix)) { return editor; }
	const fs::path inner = editor.parent_path() / (name.substr(0, name.size() - suffix.size()) + L".exe");
	std::error_code ec;
	if (!fs::is_regular_file(inner, ec)) { die("with external_process denied, --redot must name the editor itself, not its console wrapper"); }
	return inner;
}

static void start_replay_editor(const Options &o, const Session &s, const ReplayJob &job, const fs::path &root, int run, Sandbox &sb) {
	const fs::path project = root / L"project";
	// With external_process denied the replay editor is the only process its job may hold.
	const bool no_children = denies(o.deny, "external_process");
	const fs::path editor = no_children ? unwrapped_editor(o.editor) : o.editor;
	// The same editor and flags as the session sandbox of that mode, and never -d.
	std::vector<std::wstring> args = { editor.wstring() };
	if (job.mode == "gpu") {
		args.insert(args.end(), { L"--rah-background", L"--single-window" });
	} else {
		args.push_back(L"--headless");
	}
	args.insert(args.end(), { L"--editor", L"--path", project.wstring(), L"--audio-driver", L"Dummy", L"--quit-after", L"2147483647" });
	std::wstring cmd;
	for (auto &a : args) {
		if (!cmd.empty()) {
			cmd.push_back(L' ');
		}
		cmd += quote_arg(a);
	}

	// No port and no token: the replay editor serves no MCP client. It shares only the
	// request and result folder with the session sandbox.
	Environment vars = inherited_environment(o);
	for (const wchar_t *name : { L"RAH_PORT", L"RAH_TOKEN", L"RAH_SOCKET", L"RAH_LAUNCHER_SECRET", L"RAH_UPGRADE_TOKEN" }) { vars.erase(name); }
	// An editor that knows of a JDK runs its keytool at startup to make a debug keystore in
	// its (here always empty) user data. Where no child may start, that only fails and logs
	// an error on every run, so this editor is not told where the JDK is.
	if (no_children) { vars.erase(L"JAVA_HOME"); }
	vars[L"APPDATA"] = (root / L"appdata").wstring();
	vars[L"LOCALAPPDATA"] = (root / L"localappdata").wstring();
	vars[L"TEMP"] = (root / L"temp").wstring();
	vars[L"TMP"] = (root / L"temp").wstring();
	vars[L"RAH_SESSION"] = widen(s.id);
	vars[L"RAH_STATE_DIR"] = (root / L"state").wstring();
	const fs::path io = s.dir / L"state" / L"adapters" / L"replay";
	make_directories(io / L"results");
	vars[L"RAH_REPLAY_IO"] = io.wstring();
	vars[L"RAH_REPLAY_ID"] = std::to_wstring(job.id);
	vars[L"RAH_REPLAY_RUN"] = std::to_wstring(run);
	vars[L"RAH_REPLAY_RUNS"] = std::to_wstring(job.runs);
	std::wstring env = environment_block(vars);

	SECURITY_ATTRIBUTES sa{ sizeof(sa), nullptr, TRUE };
	fs::path log_path;
	Handle log_file = create_numbered_log(s.logs, L"replay", sa, log_path);
	Handle nul_in(CreateFileW(L"NUL", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, &sa, OPEN_EXISTING, 0, nullptr));
	if (nul_in.value == INVALID_HANDLE_VALUE) { die("could not open the replay null input"); }
	HANDLE handles[] = { nul_in.value, log_file.value };
	ProcessAttributes attributes(handles);
	STARTUPINFOEXW si{};
	si.StartupInfo.cb = sizeof(si);
	si.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
	si.StartupInfo.hStdInput = nul_in.value;
	si.StartupInfo.hStdOutput = log_file.value;
	si.StartupInfo.hStdError = log_file.value;
	si.lpAttributeList = attributes.list;

	sb.job = CreateJobObjectW(nullptr, nullptr);
	if (!sb.job) { die("could not create the replay job"); }
	JOBOBJECT_EXTENDED_LIMIT_INFORMATION li{};
	li.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
	// Windows then refuses every child the editor tries to start, before that child runs.
	// The job grants no breakaway, so a child cannot be started outside it either.
	if (no_children) {
		li.BasicLimitInformation.LimitFlags |= JOB_OBJECT_LIMIT_ACTIVE_PROCESS;
		li.BasicLimitInformation.ActiveProcessLimit = 1;
	}
	if (!SetInformationJobObject(sb.job, JobObjectExtendedLimitInformation, &li, sizeof(li))) {
		die("could not enable replay job containment");
	}

	std::vector<wchar_t> cmd_buf(cmd.begin(), cmd.end());
	cmd_buf.push_back(L'\0');
	if (!CreateProcessW(editor.c_str(), cmd_buf.data(), nullptr, nullptr, TRUE,
			CREATE_UNICODE_ENVIRONMENT | CREATE_NO_WINDOW | CREATE_SUSPENDED | EXTENDED_STARTUPINFO_PRESENT,
			env.data(), project.c_str(), &si.StartupInfo, &sb.pi)) {
		const DWORD error = GetLastError();
		die("could not start the replay editor (error " + std::to_string(error) + ")");
	}
	// Contained before its first instruction runs; Sandbox::stop ends it if this fails.
	if (!AssignProcessToJobObject(sb.job, sb.pi.hProcess)) {
		const DWORD error = GetLastError();
		die("could not contain the suspended replay editor (error " + std::to_string(error) + ")");
	}
	sb.assigned = true;
	if (ResumeThread(sb.pi.hThread) == static_cast<DWORD>(-1)) {
		const DWORD error = GetLastError();
		die("could not resume the replay editor (error " + std::to_string(error) + ")");
	}
	log_line("replay " + std::to_string(job.id) + " run " + std::to_string(run) + " of " + std::to_string(job.runs) + " started (" + narrow(log_path.filename().wstring()) + (no_children ? "; child processes refused)" : ")"));
}

// Runs on the replay thread. It throws ReplayCancelled when the request is cancelled and
// LauncherFailure when the replay could not be prepared or started.
static void run_replay(const Options &o, const Session &s, const ReplayJob &job, HANDLE cancel, std::string &status, int &exit_code) {
	const ReplayRoot root{ s.dir / L"replay", s.final_dir + L"\\replay" };
	no_reparse_parents(root.path);
	for (int run = 1; run <= job.runs; ++run) {
		prepare_replay_run(s, job, root, cancel);
		replay_checkpoint(cancel);
		// Its destructor ends the job on every way out of this block.
		Sandbox sb;
		start_replay_editor(o, s, job, root.path, run, sb);
		HANDLE waits[] = { sb.pi.hProcess, cancel };
		const DWORD result = WaitForMultipleObjects(2, waits, FALSE, static_cast<DWORD>(job.deadline_s) * 1000);
		if (result == WAIT_OBJECT_0) {
			const DWORD code = sb.exit_code();
			sb.stop();
			if (code != 0) {
				status = "crashed";
				exit_code = static_cast<int>(code);
				return;
			}
		} else if (result == WAIT_OBJECT_0 + 1) {
			sb.stop();
			throw ReplayCancelled{};
		} else if (result == WAIT_TIMEOUT) {
			sb.stop();
			status = "timeout";
			exit_code = -1;
			return;
		} else {
			die("could not wait for the replay editor");
		}
	}
	status = "done";
	exit_code = 0;
}

struct ReplayWorker {
	ReplayJob job;
	Handle cancel; // Manual-reset event; set to end the request.
	std::atomic<bool> finished{ false };
	// Written by the thread before `finished`, read by the relay after it.
	std::string status = "error";
	int exit_code = -1;
	std::thread thread;
};

// Owned and called by the relay thread only. Each request's work happens on its own
// thread, so the relay never waits on a mirror or an editor; only the relay thread writes
// to the sandbox socket.
class ReplayQueue {
	const Options &o;
	const Session &s;
	// A data session that may not switch modes never gets a GPU process of any kind.
	const bool gpu_allowed;
	Handle done_event;
	std::deque<ReplayJob> queued;
	std::unique_ptr<ReplayWorker> active;

	bool reply(Link &link, unsigned long long id, const std::string &status, int exit_code) const {
		if (link.sock == INVALID_SOCKET) { return true; }
		return link.send_line(private_line(s, "\"rah_replay_reply\":" + std::to_string(id) + ",\"status\":\"" + status + "\",\"exit_code\":" + std::to_string(exit_code)));
	}

	bool start(ReplayJob job) {
		auto worker = std::make_unique<ReplayWorker>();
		worker->job = std::move(job);
		worker->cancel.value = CreateEventW(nullptr, TRUE, FALSE, nullptr);
		if (!worker->cancel.value) { return false; }
		if (!ResetEvent(done_event.value)) { return false; }
		ReplayWorker *const w = worker.get();
		const Options &options = o;
		const Session &session = s;
		HANDLE const done = done_event.value;
		try {
			w->thread = std::thread([w, &options, &session, done] {
				try { run_replay(options, session, w->job, w->cancel.value, w->status, w->exit_code); }
				catch (const ReplayCancelled &) { w->status = "cancelled"; w->exit_code = -1; }
				catch (const LauncherFailure &) { w->status = "error"; w->exit_code = -1; }
				catch (const fs::filesystem_error &) { log_line("replay: a filesystem operation failed"); w->status = "error"; w->exit_code = -1; }
				catch (...) { log_line("replay: an unexpected failure occurred"); w->status = "error"; w->exit_code = -1; }
				w->finished.store(true);
				if (!SetEvent(done)) { log_line("could not signal replay completion"); }
			});
		} catch (const std::system_error &) { return false; }
		active = std::move(worker);
		return true;
	}

public:
	ReplayQueue(const Options &options, const Session &session) :
			o(options), s(session), gpu_allowed(options.mode == "gpu" || options.allow_mode_switch),
			done_event(CreateEventW(nullptr, TRUE, FALSE, nullptr)) {
		if (!done_event.value) { die("could not create the replay completion event"); }
	}
	ReplayQueue(const ReplayQueue &) = delete;
	ReplayQueue &operator=(const ReplayQueue &) = delete;
	~ReplayQueue() { abort_all(); }

	HANDLE wait_handle() const { return active ? done_event.value : nullptr; }

	void refuse(unsigned long long id, Link &link) { reply(link, id, "error", -1); }

	void request(ReplayJob job, Link &link) {
		bool known = active && active->job.id == job.id;
		for (const auto &waiting : queued) { known = known || waiting.id == job.id; }
		if (known) {
			log_line("ignored a replay request that reuses an unanswered id");
			return;
		}
		if (queued.size() >= REPLAY_MAX_QUEUED || (job.mode == "gpu" && !gpu_allowed)) {
			log_line(queued.size() >= REPLAY_MAX_QUEUED ? "refused a replay request: too many are waiting" : "refused a GPU replay request: this session is limited to data mode");
			refuse(job.id, link);
			return;
		}
		queued.push_back(std::move(job));
		poll(link);
	}

	// A waiting request is answered at once. The running one ends its job and is answered
	// by the next poll. An id that was already answered is ignored.
	void cancel(unsigned long long id, Link &link) {
		for (auto it = queued.begin(); it != queued.end(); ++it) {
			if (it->id == id) {
				queued.erase(it);
				reply(link, id, "cancelled", -1);
				return;
			}
		}
		if (active && active->job.id == id && !SetEvent(active->cancel.value)) { log_line("could not signal the replay to stop"); }
	}

	// Answers a finished request and starts the next one. False when the sandbox could not
	// be told.
	bool poll(Link &link) {
		bool sent = true;
		if (active && active->finished.load()) {
			active->thread.join();
			if (!ResetEvent(done_event.value)) { log_line("could not reset the replay completion event"); }
			log_line("replay " + std::to_string(active->job.id) + " ended: " + active->status + " (exit code " + std::to_string(active->exit_code) + ")");
			sent = reply(link, active->job.id, active->status, active->exit_code);
			active.reset();
		}
		while (!active && !queued.empty()) {
			ReplayJob job = std::move(queued.front());
			queued.pop_front();
			const unsigned long long id = job.id;
			if (!start(std::move(job))) {
				log_line("could not start a replay thread");
				sent = reply(link, id, "error", -1) && sent;
			}
		}
		return sent;
	}

	// The sandbox that asked is going away: end the running replay's job and drop the rest
	// without answering.
	void abort_all() noexcept {
		queued.clear();
		if (!active) { return; }
		if (!SetEvent(active->cancel.value)) { log_line("could not signal the replay to stop"); }
		active->thread.join();
		if (done_event.value && !ResetEvent(done_event.value)) { log_line("could not reset the replay completion event"); }
		active.reset();
		log_line("the replay ended with its session sandbox");
	}
};

static std::optional<unsigned long long> private_id(const rah_json::Value &v) {
	if (v.type != rah_json::Type::number) { return std::nullopt; }
	unsigned long long id = 0;
	const auto r = std::from_chars(v.text.data(), v.text.data() + v.text.size(), id);
	if (r.ec != std::errc() || r.ptr != v.text.data() + v.text.size() || id == 0 || id > 9007199254740991ULL) { return std::nullopt; }
	return id;
}

// JSON seconds held to the range a sandbox may ask for.
static int private_seconds(const rah_json::Value &v) {
	const double n = std::strtod(v.text.c_str(), nullptr);
	return static_cast<int>(std::min<double>(PRIVATE_SECONDS_MAX, std::max<double>(PRIVATE_SECONDS_MIN, n)));
}

static bool parse_replay_job(const std::string &line, const std::map<std::string, rah_json::Value> &f, ReplayJob &job) {
	const auto text = [&f](const char *name) -> const std::string * {
		const auto it = f.find(name);
		return it != f.end() && it->second.type == rah_json::Type::string ? &it->second.text : nullptr;
	};
	const std::string *const mode = text("mode");
	const std::string *const base = text("base");
	const std::string *const folder = text("addon_folder");
	fs::path checked;
	if (!mode || (*mode != "data" && *mode != "gpu") || !base || (*base != "project" && *base != "minimal") ||
			!folder || folder->rfind("addons/", 0) != 0 || !replay_relative_path(*folder, checked)) { return false; }
	job.mode = *mode;
	job.minimal = *base == "minimal";
	const auto files = f.find("base_files");
	if (files != f.end()) {
		if (files->second.type != rah_json::Type::array) { return false; }
		const std::string span = line.substr(files->second.begin, files->second.end - files->second.begin);
		std::vector<std::string> names;
		if (!rah_json::Parser(span).string_array(names) || names.size() > REPLAY_MAX_BASE_FILES) { return false; }
		for (const auto &name : names) {
			if (!replay_relative_path(name, checked)) { return false; }
			job.base_files.push_back(checked);
		}
	}
	const auto deadline = f.find("deadline_s");
	if (deadline != f.end()) {
		if (deadline->second.type != rah_json::Type::number) { return false; }
		job.deadline_s = private_seconds(deadline->second);
	}
	const auto runs = f.find("runs");
	if (runs != f.end()) {
		const std::string &n = runs->second.text;
		const auto r = runs->second.type == rah_json::Type::number ? std::from_chars(n.data(), n.data() + n.size(), job.runs) : std::from_chars_result{ n.data(), std::errc::invalid_argument };
		if (r.ec != std::errc() || r.ptr != n.data() + n.size() || job.runs < 1 || job.runs > REPLAY_MAX_RUNS) { return false; }
	}
	return true;
}

// Lines only the sandbox sends and only the launcher reads: a handled line is never relayed
// to the client, whatever it holds.
static bool private_control(const std::string &line, Calls &in_flight, ReplayQueue &replays, Link &link) {
	rah_json::Parser parser(line);
	const auto message = parser.parse();
	if (!message.private_control) { return false; }
	const auto &f = parser.get_fields();
	const auto deadline = f.find("rah_call_deadline");
	const auto request = f.find("rah_replay_request");
	const auto cancel = f.find("rah_replay_cancel");
	const size_t kinds = f.count("rah_call_deadline") + f.count("rah_replay_request") + f.count("rah_replay_cancel") + f.count("rah_replay_reply");
	// A reply only ever travels from the launcher to the sandbox.
	if (message.duplicate_fields || kinds != 1 || f.count("rah_replay_reply")) {
		log_line("ignored a malformed private sandbox line");
	} else if (deadline != f.end()) {
		// {"rah_call_deadline": <json-rpc id>, "seconds": n}: the call's deadline moves to
		// n seconds from now when that is earlier; it is never moved later.
		const auto seconds = f.find("seconds");
		const rah_json::Type type = deadline->second.type;
		rah_json::Id key;
		if (f.size() != 2 || seconds == f.end() || seconds->second.type != rah_json::Type::number ||
				(type != rah_json::Type::string && type != rah_json::Type::number) || !rah_json::Parser::to_id(deadline->second, key)) {
			log_line("ignored a malformed call deadline line");
		} else {
			const auto call = in_flight.find(key);
			if (call != in_flight.end()) {
				call->second.due = std::min(call->second.due, Clock::now() + std::chrono::seconds(private_seconds(seconds->second)));
			}
		}
	} else if (request != f.end()) {
		const auto id = private_id(request->second);
		ReplayJob job;
		if (!id) {
			log_line("ignored a replay request without a usable id");
		} else if (!parse_replay_job(line, f, job)) {
			log_line("refused an invalid replay request");
			replays.refuse(*id, link);
		} else {
			job.id = *id;
			replays.request(std::move(job), link);
		}
	} else {
		const auto id = private_id(cancel->second);
		if (!id || f.size() != 1) { log_line("ignored a malformed replay cancel line"); }
		else { replays.cancel(*id, link); }
	}
	return true;
}

// The sandbox only ever speaks strict JSON objects to the client, with no duplicate top-level
// keys and none of the names reserved for the launcher. Failing closed here guarantees that a
// malformed, over-depth or non-object sandbox line cannot slip past bridge_control/private_control
// onto stdout.
static bool sandbox_line_relayed(const rah_json::Message &m) {
	static bool reported = false;
	if (!m.valid || m.duplicate_fields || m.bridge_control || m.private_control || m.reserved) {
		if (!reported) { log_line("dropped a non-object, malformed or reserved sandbox line (reported once)"); }
		reported = true;
		return false;
	}
	return true;
}

static bool replay_request(const Options &o, const Session &s, Sandbox &sb, Link &link, ReplayQueue &replays, const std::string &initialize,
		bool client_initialized, const Calls &in_flight, Deadline startup_deadline, bool is_initialize = true, std::string *private_reply = nullptr) {
	const auto original = rah_json::parse(initialize);
	if (original.kind != rah_json::Kind::request || (is_initialize && original.method != "initialize") || (!is_initialize && original.method != "tools/call")) { die("cached request is invalid"); }
	rah_json::Id replay_id;
	replay_id.type = rah_json::Type::string;
	// Check queued client ids under the queue mutex too: no client traffic is sent
	// until this response has been consumed, so later arrivals cannot collide on wire.
	std::string raw_id;
	for (;;) {
		replay_id.text = "rah-replay-" + random_hex(16);
		bool collision = in_flight.count(replay_id) != 0;
		{
			std::lock_guard<std::mutex> lock(g_stdin_mutex);
			for (const auto &line : g_stdin_lines) {
				const auto m = rah_json::parse(line);
				if (m.id && *m.id == replay_id) { collision = true; break; }
			}
		}
		if (!collision) { break; }
	}
	raw_id = "\"" + replay_id.text + "\"";
	std::string replay = initialize;
	replay.replace(original.id_begin, original.id_end - original.id_begin, raw_id);
	const auto deadline = std::min(startup_deadline, Clock::now() + std::chrono::seconds(o.call_timeout_s));
	if (!link.send_line(replay, deadline, true)) { return false; }
	// No client call is outstanding while a cached request is replayed.
	Calls no_calls;
	while (Clock::now() < deadline && !client_disconnected() && sb.running()) {
		std::vector<std::string> out;
		if (!link.read_lines(out, 10)) { return false; }
		bool complete = false;
		for (const auto &line : out) {
			if (bridge_control(s, link, line) || private_control(line, no_calls, replays, link)) { continue; }
			const auto m = rah_json::parse(line);
			if (!sandbox_line_relayed(m)) { continue; }
			if (m.kind == rah_json::Kind::response && m.id && *m.id == replay_id) {
				if (!m.success || (!is_initialize && !successful_tool_result(line)) || complete || Clock::now() >= deadline) { return false; }
				if (private_reply) { *private_reply = line; }
				complete = true;
			} else if (!private_reply) { write_stdout(line); }
		}
		if (complete) {
			return !is_initialize || !client_initialized || link.send_line("{\"jsonrpc\":\"2.0\",\"method\":\"notifications/initialized\"}", deadline, true);
		}
	}
	return false;
}

static std::string tool_name(const std::string &line) {
	rah_json::Parser top(line);
	const auto message = top.parse();
	if (message.kind != rah_json::Kind::request || message.method != "tools/call") { return {}; }
	const auto params = top.get_fields().find("params");
	if (params == top.get_fields().end() || params->second.type != rah_json::Type::object) { return {}; }
	const std::string text = line.substr(params->second.begin, params->second.end - params->second.begin);
	rah_json::Parser body(text);
	body.parse();
	const auto name = body.get_fields().find("name");
	return name != body.get_fields().end() && name->second.type == rah_json::Type::string ? name->second.text : std::string();
}

static bool successful_tool_result(const std::string &line) {
	rah_json::Parser top(line);
	if (!top.parse().success) { return false; }
	const auto result = top.get_fields().find("result");
	if (result == top.get_fields().end() || result->second.type != rah_json::Type::object) { return false; }
	const std::string text = line.substr(result->second.begin, result->second.end - result->second.begin);
	rah_json::Parser body(text);
	body.parse();
	const auto error = body.get_fields().find("isError");
	return error == body.get_fields().end() || (error->second.type == rah_json::Type::boolean && !error->second.boolean);
}

static bool requires_gpu_mode(const std::string &line) {
	rah_json::Parser top(line);
	if (top.parse().kind != rah_json::Kind::response) { return false; }
	const auto result = top.get_fields().find("result");
	if (result == top.get_fields().end() || result->second.type != rah_json::Type::object) { return false; }
	const std::string body_text = line.substr(result->second.begin, result->second.end - result->second.begin);
	rah_json::Parser body(body_text);
	body.parse();
	const auto meta = body.get_fields().find("_meta");
	if (meta == body.get_fields().end() || meta->second.type != rah_json::Type::object) { return false; }
	const std::string meta_text = body_text.substr(meta->second.begin, meta->second.end - meta->second.begin);
	rah_json::Parser metadata(meta_text);
	metadata.parse();
	const auto mode = metadata.get_fields().find("rah/mode_required");
	return mode != metadata.get_fields().end() && mode->second.type == rah_json::Type::string && mode->second.text == "gpu";
}

// Test seam, honored only with --test-tools: hold a pending mode switch for this many
// milliseconds so a gate can kill the sandbox inside the switch window.
static std::chrono::milliseconds test_switch_hold(const Options &o) {
	if (!o.test_tools) { return std::chrono::milliseconds(0); }
	wchar_t value[16] = {};
	const DWORD n = GetEnvironmentVariableW(L"RAH_TEST_SWITCH_HOLD_MS", value, 16);
	if (n == 0 || n > 8 || std::wstring(value).find_first_not_of(L"0123456789") != std::wstring::npos) { return std::chrono::milliseconds(0); }
	return std::chrono::milliseconds(std::stoi(value));
}

// Decides whether a client line goes to the sandbox, and answers the ones that do not.
//
// The sandbox reads its socket with the engine's JSON parser, which accepts more than JSON
// (a trailing comma, unknown escapes, raw control characters). A line the launcher could not
// read might therefore still be read there, as anything, including a private line. So the
// sandbox only ever receives a client line that is one strict JSON object and uses none of
// the names the launcher and its sandbox keep for themselves. Even such a line could not pass
// for the launcher's: it would also need the session secret, which no client is given.
static bool client_line_relayed(const std::string &line, const rah_json::Message &m) {
	static bool reported = false;
	if (!m.well_formed) {
		// The sandbox ignores a blank line; so does the launcher.
		if (line.find_first_not_of(" \t\r") != std::string::npos) {
			write_stdout("{\"jsonrpc\":\"2.0\",\"id\":null,\"error\":{\"code\":-32700,\"message\":\"parse error: the message is not valid JSON\"}}");
		}
		return false;
	}
	if (!m.valid) {
		// The sandbox's own answers to these, given here so that only objects reach it.
		write_stdout(std::string("{\"jsonrpc\":\"2.0\",\"id\":null,\"error\":{\"code\":-32600,\"message\":\"") +
				(m.root == rah_json::Type::array ? "batch requests are not supported" : "a message must be a JSON object") + "\"}}");
		return false;
	}
	// A client can never forge a line of the private launcher protocol.
	if (m.bridge_control || m.private_control || m.reserved) {
		if (!reported) { log_line("dropped a client message that used a name reserved for the launcher (reported once)"); }
		reported = true;
		return false;
	}
	return true;
}

// Only the launcher operator can supply installer inputs. Keep all MCP handles private.
static void install_templates(const Options &o, const Session &s) {
	if (o.template_config.empty()) { return; }
	if (denies(o.deny, "external_process")) { die("template installation requires external_process"); }
	if (!fs::is_regular_file(o.template_helper)) { die("use the portable bundle for template installation"); }
	std::wstring cmd = quote_arg(o.template_python.wstring()) + L" -I " + quote_arg(o.template_helper.wstring()) +
			L" install --config " + quote_arg(o.template_config.wstring()) + L" --user-data " + quote_arg(s.appdata.wstring());
	STARTUPINFOW si{};
	si.cb = sizeof(si);
	PROCESS_INFORMATION pi{};
	if (!CreateProcessW(o.template_python.c_str(), cmd.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi)) {
		die("cannot start the template installer");
	}
	Handle process(pi.hProcess);
	Handle thread(pi.hThread);
	if (WaitForSingleObject(process.value, 120000) != WAIT_OBJECT_0) {
		TerminateProcess(process.value, 1);
		WaitForSingleObject(process.value, 5000);
		die("template installation timed out");
	}
	DWORD code = 0;
	if (!GetExitCodeProcess(process.value, &code) || code != 0) { die("template installation failed. Check the archive, digest and Python executable"); }
}

// Session owns the exclusive lock. Destroy the replay worker, link and sandbox before releasing it.
struct Project {
	Options options;
	Session session;
	Sandbox sandbox;
	Link link;
	ReplayQueue replays;

	explicit Project(const Options &o) : options(o), session(prepare_session(options)), replays(options, session) { install_templates(options, session); }

	void activate_log() {
		{
			std::lock_guard<std::mutex> lock(g_log_mutex);
			g_log = std::move(session.log);
		}
		log_line(std::string("rah ") + RAH_LAUNCHER_VERSION + " session started");
	}
};

static std::string object_member(const std::string &json, const char *name) {
	rah_json::Parser parser(json);
	const auto doc = parser.parse();
	if (!doc.valid || doc.duplicate_fields) { return {}; }
	const auto it = parser.get_fields().find(name);
	if (it == parser.get_fields().end() || it->second.type != rah_json::Type::object) { return {}; }
	return json.substr(it->second.begin, it->second.end - it->second.begin);
}

static std::string switch_error(const std::string &id, const std::string &message) {
	return "{\"jsonrpc\":\"2.0\",\"id\":" + id + ",\"result\":{\"isError\":true,\"content\":[{\"type\":\"text\",\"text\":" + json_string(message) + "}]}}";
}

// No traffic is forwarded until we know which project will answer it. In particular, never
// send the old project's add-on requests to a new editor, even if a group name matches.
static bool switch_project(std::unique_ptr<Project> &active, const PendingCall &call, const std::string &initialize, std::string &reply) {
	const auto args = object_member(object_member(call.request, "params"), "arguments");
	rah_json::Parser parser(args);
	parser.parse();
	const auto &fields = parser.get_fields();
	const auto &current = active->options;
	const bool create = tool_name(call.request) == "project_create";
	if (fields.size() != 1 || !fields.count("project") || fields.at("project").type != rah_json::Type::string ||
			(!create && !current.projects.count(fields.at("project").text))) {
		reply = switch_error(call.raw_id, "Use a project alias from host_info.projects.");
		return false;
	}
	const auto &alias = fields.at("project").text;
	if (create && (alias.empty() || alias.size() > 48 || alias.front() < 'a' || alias.front() > 'z' ||
			alias.find_first_not_of("abcdefghijklmnopqrstuvwxyz0123456789_-") != std::string::npos ||
			(current.projects.count(alias) && !current.projects.at(alias).empty()))) {
		reply = switch_error(call.raw_id, "Use a private alias of 1-48 lowercase letters, digits, dash or underscore starting with a letter. Configured aliases are reserved.");
		return false;
	}
	if (alias == current.alias) { return false; }

	std::unique_ptr<Project> next;
	try {
		Options target = current;
		target.alias = alias;
		if (create) { target.projects.emplace(alias, fs::path{}); }
		target.project = target.projects.at(alias);
		target.session = active->session.id;
		target.fresh = false;
		if (!target.project.empty()) { no_reparse_parents(target.project); }
		next = std::make_unique<Project>(target);
		const auto deadline = Clock::now() + std::chrono::seconds(target.startup_timeout_s);
		// Until the switch succeeds the active log still belongs to the previous project.
		start_sandbox(target, next->session, next->sandbox, next->session.log);
		const std::string probe = R"({"jsonrpc":"2.0","id":0,"method":"tools/call","params":{"name":"host_info","arguments":{}}})";
		if (!connect_sandbox(next->session, next->sandbox, next->link, deadline) ||
				!replay_request(target, next->session, next->sandbox, next->link, next->replays, initialize, true, {}, deadline, true, &reply) ||
				!replay_request(target, next->session, next->sandbox, next->link, next->replays, probe, false, {}, deadline, false, &reply)) {
			die("project startup or initialization failed");
		}
		const auto info = object_member(object_member(reply, "result"), "structuredContent");
		rah_json::Parser host(info);
		host.parse();
		const auto &identity = host.get_fields();
		if (!identity.count("ready") || !identity.at("ready").boolean || !identity.count("project_alias") ||
				identity.at("project_alias").text != alias || !identity.count("session") || identity.at("session").text != target.session ||
				!next->sandbox.running()) { die("new project did not confirm its identity"); }
		const auto response = rah_json::parse(reply);
		reply.replace(response.id_begin, response.id_end - response.id_begin, call.raw_id);
		write_bytes(active->session.dir / L"last-used", std::to_string(std::time(nullptr)));
	} catch (const LauncherFailure &) {
		reply = switch_error(call.raw_id, "Project switch failed. Check the project folder, session lock and startup logs. The current project is unchanged.");
		return false;
	} catch (const fs::filesystem_error &) {
		reply = switch_error(call.raw_id, "Cannot access the target workspace. The current project is unchanged.");
		return false;
	}
	active->replays.abort_all();
	if (active->link.send_line("{\"jsonrpc\":\"2.0\",\"method\":\"rah/shutdown\"}")) {
		WaitForSingleObject(active->sandbox.pi.hProcess, 30000);
	}
	active = std::move(next);
	active->activate_log();
	return true;
}

static int serve(const Options &o) {
	WSADATA wsa{};
	if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) { die("could not initialize Windows sockets"); }
	struct WinsockCleanup {
		~WinsockCleanup() { if (WSACleanup() != 0) { log_line("could not clean up Windows sockets"); } }
	} winsock_cleanup;

	const fs::path editor_dir = o.editor.parent_path();
	if (fs::exists(editor_dir / L"_sc_") || fs::exists(editor_dir / L"._sc_")) {
		die("the editor is in self-contained mode (_sc_ file next to it); use a normal RAH build");
	}
	if (!fs::is_regular_file(o.editor)) { die("the RAH editor executable does not exist"); }

	InputReader reader;
	clean_workspaces(data_root(o.data_root), 7, false, false);
	auto active = std::make_unique<Project>(o);
	active->activate_log();
	if (client_disconnected()) { return 0; }
	const auto startup_deadline = Clock::now() + std::chrono::seconds(o.startup_timeout_s);
	start_sandbox(o, active->session, active->sandbox);
	if (!connect_sandbox(active->session, active->sandbox, active->link, startup_deadline)) {
		active->sandbox.stop();
		if (client_disconnected()) {
			std::lock_guard<std::mutex> lock(g_stdin_mutex);
			if (g_stdin_failed) { die("client input exceeded the line or restart queue limit"); }
			return 0;
		}
		die("the sandbox did not start within the overall startup deadline");
	}

	std::optional<std::string> initialize_request;
	bool client_initialized = false;
	bool project_pending = false;
	// A tool call queued before the switch reply may target either project. Reject it
	// even on failure, so a pipelined edit cannot land in the wrong workspace.
	size_t ambiguous_lines = 0;
	auto finish_switch = [&](const std::string &reply) {
		{
			std::lock_guard<std::mutex> lock(g_stdin_mutex);
			ambiguous_lines = g_stdin_lines.size();
		}
		write_stdout(reply);
	};
	Calls in_flight;
	Calls switching;
	Deadline switch_due = Clock::now();
	const auto switch_hold = test_switch_hold(o);
	std::vector<std::string> addon_requests;
	size_t addon_bytes = 0;
	size_t in_flight_bytes = 0;
	int restarts = 0;
	auto first_restart = Clock::now();
	auto last_used = Clock::now();

	for (;;) {
		auto &current = active->options;
		auto &s = active->session;
		auto &sb = active->sandbox;
		auto &link = active->link;
		auto &replays = active->replays;
		bool eof = false;
		std::optional<std::string> input;
		{
			std::lock_guard<std::mutex> lock(g_stdin_mutex);
			if (g_stdin_failed) { die("client input exceeded the line or restart queue limit"); }
			if (!project_pending && switching.empty() && !g_stdin_lines.empty()) {
				g_stdin_bytes -= g_stdin_lines.front().size();
				input = std::move(g_stdin_lines.front());
				g_stdin_lines.pop_front();
			}
			eof = !project_pending && switching.empty() && g_stdin_eof && g_stdin_lines.empty() && !input;
			if (g_stdin_event && g_stdin_lines.empty() && !g_stdin_eof && !g_stdin_failed && !ResetEvent(g_stdin_event)) {
				log_line("could not reset the input event");
			}
		}
		bool alive = link.sock != INVALID_SOCKET;
		const auto sent = input ? rah_json::parse(*input) : rah_json::Message();
		const bool ambiguous = input && ambiguous_lines > 0;
		if (ambiguous) { --ambiguous_lines; }
		if (input && !client_line_relayed(*input, sent)) { input.reset(); }
		if (input) {
			if (sent.kind == rah_json::Kind::request) {
				const std::string raw_id = input->substr(sent.id_begin, sent.id_end - sent.id_begin);
				if (ambiguous && sent.method == "tools/call") {
					write_stdout(switch_error(raw_id, "Call queued during project switch. Check host_info and retry."));
					continue;
				}
				const auto requested_tool = sent.method == "tools/call" ? tool_name(*input) : std::string();
				if (requested_tool == "project_switch" || requested_tool == "project_create") {
					if (!initialize_request || !client_initialized || !in_flight.empty() || sent.duplicate_fields) {
						finish_switch(switch_error(raw_id, "Initialize first, finish outstanding calls and send one unambiguous project_switch request."));
						continue;
					}
					project_pending = true;
				}
				const size_t bytes = raw_id.size() + sent.id->text.size() + input->size();
				if (in_flight.size() == MAX_IN_FLIGHT || bytes > MAX_QUEUE_BYTES - in_flight_bytes) {
					die("too many unanswered client requests or request id bytes");
				}
				if (!in_flight.emplace(*sent.id, PendingCall{ raw_id, *input, Clock::now() }).second) { die("client reused an outstanding request id"); }
				in_flight_bytes += bytes;
				if (sent.method == "initialize") { initialize_request = *input; }
			}
			if (sent.kind == rah_json::Kind::notification && sent.method == "notifications/initialized") { client_initialized = true; }
			alive = link.send_line(*input);
		}

		std::vector<std::string> out;
		bool socket_more = false;
		if (alive) { link.ready_event(); }
		alive = alive && link.read_lines(out, 0, &socket_more);
		std::optional<PendingCall> change;
		std::string switch_reply;
		for (const auto &line : out) {
			if (bridge_control(s, link, line) || private_control(line, in_flight, replays, link)) { continue; }
			const auto m = rah_json::parse(line);
			if (!sandbox_line_relayed(m)) { continue; }
			if (m.kind == rah_json::Kind::response) {
				const auto it = in_flight.find(*m.id);
				if (it != in_flight.end()) {
					in_flight_bytes -= it->second.raw_id.size() + it->first.text.size() + it->second.request.size();
					if (project_pending) {
						project_pending = false;
						change = std::move(it->second);
						switch_reply = line;
						in_flight.erase(it);
						continue;
					}
					if (o.allow_mode_switch && current.mode == "data" && requires_gpu_mode(line)) {
						if (switching.empty()) { switch_due = Clock::now() + switch_hold; }
						switching.emplace(it->first, it->second);
						in_flight.erase(it);
						continue;
					}
					const std::string name = tool_name(it->second.request);
					if (o.allow_mode_switch && current.mode == "data" && (name == "addons_enable" || name == "addons_disable") && successful_tool_result(line)) {
						if (it->second.request.size() > MAX_QUEUE_BYTES - addon_bytes) { die("add-on state replay limit exceeded"); }
						addon_bytes += it->second.request.size();
						addon_requests.push_back(it->second.request);
					}
					in_flight.erase(it);
				}
			}
			write_stdout(line);
		}
		alive = replays.poll(link) && alive;
		if (change) {
			const bool switched = successful_tool_result(switch_reply) && switch_project(active, *change, *initialize_request, switch_reply);
			finish_switch(switch_reply);
			if (switched) {
				write_stdout("{\"jsonrpc\":\"2.0\",\"method\":\"notifications/tools/list_changed\"}");
				addon_requests.clear();
				addon_bytes = 0;
				restarts = 0;
				first_restart = last_used = Clock::now();
				continue;
			}
		}

		if (!switching.empty() && in_flight.empty() && alive && sb.running() && Clock::now() >= switch_due) {
			// The data sandbox is about to be replaced; its replays go with it.
			replays.abort_all();
			// A sandbox that is already gone is a crash: the crash path below fails the pending calls.
			if (!link.send_line("{\"jsonrpc\":\"2.0\",\"method\":\"rah/shutdown\"}")) {
				alive = false;
			} else {
				if (WaitForSingleObject(sb.pi.hProcess, 30000) != WAIT_OBJECT_0) { die("data sandbox did not stop for mode switch"); }
				link.close();
				sb.stop();
				current.mode = "gpu";
				const auto deadline = Clock::now() + std::chrono::seconds(o.startup_timeout_s);
				start_sandbox(current, s, sb);
				if (!connect_sandbox(s, sb, link, deadline) || (initialize_request && !replay_request(current, s, sb, link, replays, *initialize_request, client_initialized, in_flight, deadline))) {
					die("GPU sandbox failed to start after mode switch");
				}
				for (const std::string &request : addon_requests) {
					if (!replay_request(current, s, sb, link, replays, request, false, in_flight, deadline, false)) { die("could not restore add-on groups after mode switch"); }
				}
				for (auto &entry : switching) {
					entry.second.sent = Clock::now();
					entry.second.due = Deadline::max();
					in_flight_bytes += entry.second.raw_id.size() + entry.first.text.size() + entry.second.request.size();
					if (!link.send_line(entry.second.request)) { die("could not replay call after mode switch"); }
					in_flight.emplace(entry.first, entry.second);
				}
				switching.clear();
				socket_more = false;
				write_stdout("{\"jsonrpc\":\"2.0\",\"method\":\"notifications/message\",\"params\":{\"level\":\"warning\",\"logger\":\"rah\",\"data\":\"Sandbox switched to GPU mode; unsaved editor state was reset.\"}}");
			}
		}

		if (eof) {
			write_bytes(s.dir / L"last-used", std::to_string(std::time(nullptr)));
			log_line("the client closed its input; shutting the sandbox down");
			replays.abort_all();
			if (link.send_line("{\"jsonrpc\":\"2.0\",\"method\":\"rah/shutdown\"}")) {
				const DWORD result = WaitForSingleObject(sb.pi.hProcess, 30000);
				if (result == WAIT_FAILED) { die("could not wait for sandbox shutdown"); }
				if (result == WAIT_TIMEOUT) { log_line("the sandbox did not quit in time; ending its job"); }
				else { log_line("the sandbox exited on shutdown (exit code " + std::to_string(sb.exit_code()) + ")"); }
			}
			link.close();
			sb.stop();
			return 0;
		}

		const auto now = Clock::now();
		if (now - last_used >= std::chrono::minutes(1)) { write_bytes(s.dir / L"last-used", std::to_string(std::time(nullptr))); last_used = now; }
		for (const auto &call : in_flight) {
			if (now - call.second.sent >= std::chrono::seconds(o.call_timeout_s)) {
				log_line("an unanswered call exceeded --call-timeout; treating the sandbox as hung");
				alive = false;
				break;
			}
			if (now >= call.second.due) {
				log_line("an unanswered call exceeded the deadline its sandbox set; treating the sandbox as hung");
				alive = false;
				break;
			}
		}
		if (!alive || !sb.running()) {
			log_line("the sandbox stopped responding (exit code " + std::to_string(sb.exit_code()) + "); draining its job");
			link.close();
			sb.stop();
			replays.abort_all();
			// Calls waiting for a mode switch fail like in-flight ones: the replacement sandbox no
			// longer has the add-on groups they relied on, so replaying them would misreport.
			for (const Calls *pending : { &in_flight, &switching }) {
				for (const auto &call : *pending) {
					write_stdout("{\"jsonrpc\":\"2.0\",\"id\":" + call.second.raw_id + ",\"error\":{\"code\":-32603,\"message\":\"the sandbox stopped during this call; the interrupted call's outcome is unknown and workspace files may have changed\"}}");
				}
			}
			in_flight.clear();
			project_pending = false;
			switching.clear();
			in_flight_bytes = 0;
			addon_requests.clear();
			addon_bytes = 0;
			if (client_disconnected()) {
				std::lock_guard<std::mutex> lock(g_stdin_mutex);
				if (g_stdin_failed) { die("client input exceeded the line or restart queue limit"); }
				return 0;
			}
			if (now - first_restart > std::chrono::minutes(10)) { first_restart = now; restarts = 0; }
			if (++restarts > 3) { die("the sandbox stopped more than 3 times in 10 minutes; giving up"); }
			const auto restart_deadline = Clock::now() + std::chrono::seconds(o.startup_timeout_s);
			start_sandbox(current, s, sb);
			bool ready = connect_sandbox(s, sb, link, restart_deadline);
			if (ready && initialize_request) {
				ready = replay_request(o, s, sb, link, replays, *initialize_request, client_initialized, in_flight, restart_deadline);
			}
			if (!ready) {
				sb.stop();
				if (client_disconnected()) {
					std::lock_guard<std::mutex> lock(g_stdin_mutex);
					if (g_stdin_failed) { die("client input exceeded the line or restart queue limit"); }
					return 0;
				}
				die("sandbox restart or initialize replay failed; queued messages were not sent");
			}
			if (client_initialized) {
				write_stdout("{\"jsonrpc\":\"2.0\",\"method\":\"notifications/message\",\"params\":{\"level\":\"warning\",\"logger\":\"rah\",\"data\":\"The sandbox was restarted. Unsaved in-editor state was lost; interrupted calls have unknown outcomes.\"}}");
			}
			continue;
		}

		if (socket_more) { continue; }
		const bool can_read_stdin = !project_pending && switching.empty();
		DWORD wait_ms = can_read_stdin ? 1000 : 50;
		const auto wait_now = Clock::now();
		auto clamp_remaining = [&](Clock::duration remaining) {
			if (remaining <= Clock::duration::zero()) {
				wait_ms = 0;
				return;
			}
			if (remaining < std::chrono::milliseconds(wait_ms)) {
				const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(remaining).count();
				wait_ms = static_cast<DWORD>(ms + (remaining > std::chrono::milliseconds(ms) ? 1 : 0));
			}
		};
		if (!switching.empty() && in_flight.empty()) { clamp_remaining(switch_due - wait_now); }
		for (const auto &call : in_flight) {
			const auto elapsed = wait_now - call.second.sent;
			const auto limit = std::chrono::seconds(o.call_timeout_s);
			clamp_remaining(elapsed >= limit ? Clock::duration::zero() : limit - elapsed);
			if (call.second.due != Deadline::max()) { clamp_remaining(call.second.due - wait_now); }
			if (wait_ms == 0) { break; }
		}
		if (wait_ms == 0) { continue; }
		HANDLE waits[4];
		DWORD wait_count = 0;
		HANDLE sock_event = link.ready_event();
		if (sock_event != WSA_INVALID_EVENT) { waits[wait_count++] = sock_event; }
		if (sb.pi.hProcess) { waits[wait_count++] = sb.pi.hProcess; }
		if (can_read_stdin && reader.event.value) { waits[wait_count++] = reader.event.value; }
		HANDLE replay_event = replays.wait_handle();
		if (replay_event) { waits[wait_count++] = replay_event; }
		if (wait_count > 0 && WaitForMultipleObjects(wait_count, waits, FALSE, wait_ms) == WAIT_FAILED) {
			die("could not wait for sandbox or client activity");
		}
	}
}

static int launcher_main(int argc, wchar_t **argv) {
	_setmode(_fileno(stdin), _O_BINARY);
	_setmode(_fileno(stdout), _O_BINARY);
	if (argc < 2) {
		usage();
		return 2;
	}
	const std::wstring cmd = argv[1];
	if (cmd == L"version") {
		std::printf("rah %s (Redot %d.%d)\n", RAH_LAUNCHER_VERSION, REDOT_MAJOR, REDOT_MINOR);
		return 0;
	}
	if (cmd == L"clean") {
		fs::path root;
		int days = 30;
		bool dry_run = false, force = false;
		for (int i = 2; i < argc; i++) {
			const std::wstring arg = argv[i];
			if (arg == L"--dry-run") { dry_run = true; }
			else if (arg == L"--force") { force = true; }
			else if (arg == L"--older-than" && i + 1 < argc) { const std::wstring value = argv[++i]; days = value == L"0" ? 0 : positive_seconds(value); }
			else if (arg == L"--data-root" && i + 1 < argc) { root = argv[++i]; }
			else { die("unknown or incomplete clean option"); }
		}
		clean_workspaces(data_root(root), days, dry_run, force);
		return 0;
	}
	if (cmd == L"serve") {
		return serve(parse_options(argc, argv));
	}
	usage();
	return 2;
}

int wmain(int argc, wchar_t **argv) {
	try { return launcher_main(argc, argv); }
	catch (const fs::filesystem_error &) { log_line("error: a filesystem operation failed"); }
	catch (const LauncherFailure &) { /* die already logged a neutral diagnostic. */ }
	catch (...) { log_line("error: an unexpected launcher failure occurred"); }
	return 1;
}
