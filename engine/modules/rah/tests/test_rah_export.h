/**************************************************************************/
/*  Redot Application Harness (RAH). MIT License. See LICENSE.            */
/**************************************************************************/

#pragma once

#include "../rah_export_tools.h"
#include "../rah_registry.h"
#include "tests/test_macros.h"

#include "core/io/dir_access.h"
#include "core/io/file_access.h"
#include "core/io/image.h"
#include "core/os/os.h"

struct RAHExportToolsTestAccess {
	static Error begin(RAHExportTools &p_tools, const Vector<String> &p_arguments, double p_timeout, Dictionary *r_failure = nullptr) {
		auto &player = p_tools.players[0];
		player = RAHExportTools::TemplatePlayer();
		player.result["warnings"] = Array();
		player.timeout = p_timeout;
		player.start_msec = OS::get_singleton()->get_ticks_msec();
		const Dictionary failure = player._start_child("cmd.exe", p_arguments, String(), Dictionary(), Dictionary());
		if (r_failure) { *r_failure = failure; }
		p_tools.active = failure.is_empty();
		return failure.is_empty() ? OK : FAILED;
	}
	static Dictionary poll(RAHExportTools &p_tools) { return p_tools._poll_template(); }
};

namespace TestRAHExport {

// The unit gate's user data folder does not exist until something creates it.
static String scratch_root() {
	const String root = OS::get_singleton()->get_user_data_dir();
	DirAccess::make_dir_recursive_absolute(root);
	return root;
}

static String code_of(const Dictionary &p_reply) {
	return Dictionary(p_reply["details"]).get("code", "");
}

TEST_CASE("[RAH] Visual comparison counts each pixel once and includes alpha") {
	Ref<Image> before = Image::create_empty(4, 3, false, Image::FORMAT_RGBA8);
	before->fill(Color(0, 0, 0, 1));
	Ref<Image> after = Image::create_empty(4, 3, false, Image::FORMAT_RGBA8);
	after->fill(Color(0, 0, 0, 1));
	PackedByteArray diff;
	Dictionary exact = RAHExportTools::compare_frame(before, after, 0, 0, diff);
	CHECK(exact["status"] == Variant("identical"));
	CHECK(bool(exact["passed"]));
	CHECK(diff.is_empty());
	after->set_pixel(1, 0, Color(1, 1, 0, 1));
	after->set_pixel(3, 2, Color(0, 0, 0, 0));
	Dictionary changed = RAHExportTools::compare_frame(before, after, 0, 1, diff);
	CHECK_FALSE(bool(changed["passed"]));
	CHECK(int(changed["changed_pixels"]) == 2);
	CHECK(int(changed["max_delta"]) == 255);
	const Array bounds = { 1, 0, 3, 3 };
	CHECK(Array(changed["bounds"]) == bounds);
	Ref<Image> mask;
	mask.instantiate();
	REQUIRE(mask->load_png_from_buffer(diff) == OK);
	CHECK(mask->get_pixel(3, 2) == Color(1, 0, 1, 1));
	CHECK(mask->get_pixel(0, 1) == Color(0, 0, 0, 1));
	CHECK(after->get_pixel(3, 2) == Color(0, 0, 0, 0));
	Dictionary allowed = RAHExportTools::compare_frame(before, after, 0, 2, diff);
	CHECK(bool(allowed["passed"]));
	CHECK(allowed["status"] == Variant("tolerated"));
	CHECK(diff.is_empty());
	after->fill(Color(0, 0, 0, 1));
	after->set_pixel(2, 1, Color(0, 0, 1.0 / 255.0, 1));
	CHECK_FALSE(bool(RAHExportTools::compare_frame(before, after, 0, 0, diff)["passed"]));
	Dictionary nearby = RAHExportTools::compare_frame(before, after, 1, 0, diff);
	CHECK(bool(nearby["passed"]));
	CHECK(int(nearby["changed_pixels"]) == 0);
	CHECK(int(nearby["max_delta"]) == 1);
	after = Image::create_empty(3, 4, false, Image::FORMAT_RGBA8);
	Dictionary resized = RAHExportTools::compare_frame(before, after, 255, 12, diff);
	CHECK_FALSE(bool(resized["passed"]));
	CHECK(resized["status"] == Variant("size_mismatch"));
	CHECK(diff.is_empty());
}

TEST_CASE("[RAH] Export output paths stay inside the run folder") {
	String path;
	for (const String &ok : { String("game.exe"), String("sub/folder/game.exe"), String("a-b_c.1/x") }) {
		CHECK(RAHExportTools::relative_output(ok, path).is_empty());
		CHECK(path == ok);
	}
	const String escapes[] = {
		"", "/abs/game.exe", "\\game.exe", String("C") + ":/game.exe", String("c") + ":game.exe", "..", "../game.exe", "a/../b", "a/./b", "a//b", "a/",
		"a\\b", "game.exe.", "game.exe ", "CON", "nul.txt", "COM1", "lpt9.exe", "a<b", "a|b", "a?b", "a*b", "a\"b", "a\tb",
	};
	for (const String &bad : escapes) {
		const Dictionary failure = RAHExportTools::relative_output(bad, path);
		CHECK_MESSAGE(code_of(failure) == "path_escape", bad);
		CHECK(path.is_empty());
	}
	String too_long;
	for (int i = 0; i < 201; i++) { too_long += "a"; }
	CHECK(code_of(RAHExportTools::relative_output(too_long, path)) == "path_escape");
}

TEST_CASE("[RAH] Default export names are plain file name stems") {
	CHECK(RAHExportTools::default_stem("Windows Desktop") == "Windows_Desktop");
	CHECK(RAHExportTools::default_stem("a/b\\c:d") == "a_b_c_d");
	CHECK(RAHExportTools::default_stem("").begins_with("export_"));
	CHECK(RAHExportTools::default_stem("CON").begins_with("export_"));
	CHECK(RAHExportTools::default_stem(String("x").repeat(100)).length() == 64);
}

TEST_CASE("[RAH] Template logs drop the banner and parse diagnostics") {
	const String text =
			"Redot Engine v26.3.stable.official.85e520394 (2026-10-14 23:26:43 UTC) - https://redotengine.org\n"
			"\n"
			"RAH_FIXTURE_START\r\n"
			"ERROR: Something failed\n"
			"   at: do_work (res://scripts/work.gd:12)\n"
			"WARNING: Be careful\n"
			"SCRIPT ERROR: Parse Error: bad\n"
			"          at: GDScript::reload (res://scripts/bad.gd:3)\n"
			"plain ERROR: in the middle\n"
			"RAH_FIXTURE_OUTCOME win frame=83\n"
			"\n";
	Array lines, errors, warnings;
	bool truncated = false;
	RAHExportTools::parse_log(text, lines, errors, warnings, truncated);
	CHECK_FALSE(truncated);
	REQUIRE(lines.size() == 8);
	CHECK(lines[0] == Variant("RAH_FIXTURE_START"));
	CHECK(lines[lines.size() - 1] == Variant("RAH_FIXTURE_OUTCOME win frame=83"));
	REQUIRE(errors.size() == 2);
	CHECK(Dictionary(errors[0])["message"] == Variant("Something failed"));
	CHECK(Dictionary(errors[0])["function"] == Variant("do_work"));
	CHECK(Dictionary(errors[0])["file"] == Variant("res://scripts/work.gd"));
	CHECK(Dictionary(errors[0])["line"] == Variant(12));
	CHECK(Dictionary(errors[1])["message"] == Variant("Parse Error: bad"));
	CHECK(Dictionary(errors[1])["line"] == Variant(3));
	REQUIRE(warnings.size() == 1);
	CHECK(Dictionary(warnings[0])["message"] == Variant("Be careful"));
	CHECK_FALSE(Dictionary(warnings[0]).has("at"));
}

TEST_CASE("[RAH] Template logs are capped and report overflow") {
	String text;
	for (int i = 0; i < 2100; i++) { text += "line\n"; }
	Array lines, errors, warnings;
	bool truncated = false;
	RAHExportTools::parse_log(text, lines, errors, warnings, truncated);
	CHECK(lines.size() == 2000);
	CHECK(truncated);

	lines.clear();
	truncated = false;
	String errors_text;
	for (int i = 0; i < 1100; i++) { errors_text += "ERROR: e\n"; }
	RAHExportTools::parse_log(errors_text, lines, errors, warnings, truncated);
	CHECK(errors.size() == 1000);
	CHECK(truncated);

	lines.clear();
	errors.clear();
	truncated = false;
	RAHExportTools::parse_log(String("x").repeat(20000), lines, errors, warnings, truncated);
	CHECK(String(lines[0]).length() == 16384);
	CHECK(truncated);
}

TEST_CASE("[RAH] Template exits classify as duration, exited or crash") {
	CHECK(RAHExportTools::classify_exit(0) == "duration");
	CHECK(RAHExportTools::classify_exit(10) == "exited");
	CHECK(RAHExportTools::classify_exit(255) == "exited");
	CHECK(RAHExportTools::classify_exit(0xC0000005LL) == "crash");
	CHECK(RAHExportTools::classify_exit(-1) == "crash");
}

TEST_CASE("[RAH] Signing and keystore export problems are recognised") {
	CHECK(RAHExportTools::signing_text("Release keystore is not configured"));
	CHECK(RAHExportTools::signing_text("Invalid CodeSign identity"));
	CHECK(RAHExportTools::signing_text("Missing provisioning profile"));
	CHECK_FALSE(RAHExportTools::signing_text("Invalid icon path."));
	CHECK_FALSE(RAHExportTools::signing_text(""));
	CHECK(RAHExportTools::signing_gap(Ref<EditorExportPreset>(), false).is_empty());
}

TEST_CASE("[RAH] Signing preflight asks only for data the platform needs") {
	const String certificate = scratch_root().path_join("rah_export_sign.pfx");
	{
		Ref<FileAccess> file = FileAccess::open(certificate, FileAccess::WRITE);
		REQUIRE(file.is_valid());
		file->store_string("certificate");
	}
	const auto gap = [](const String &p_text, bool p_debug) {
		Dictionary options;
		const Vector<String> pairs = p_text.split(";", false);
		for (const String &pair : pairs) {
			const Vector<String> kv = pair.split("=", false, 1);
			const String value = kv.size() > 1 ? kv[1] : String();
			options[kv[0]] = value == "true" ? Variant(true) : value == "false" ? Variant(false) : value.is_valid_int() ? Variant(value.to_int()) : Variant(value);
		}
		return RAHExportTools::signing_gap_of(options, p_debug);
	};
	// Windows: automatic selection needs no option data.
	CHECK(gap("", false).is_empty());
	CHECK(gap("codesign/enable=false;codesign/identity_type=1", false).is_empty());
	CHECK(gap("codesign/enable=true", false).is_empty());
	CHECK(gap("codesign/enable=true;codesign/identity_type=0", false).is_empty());
	CHECK(gap("codesign/enable=true;codesign/identity_type=0;codesign/identity=", true).is_empty());
	// A PKCS12 identity must name a file that exists, a store identity needs a hash.
	CHECK(gap("codesign/enable=true;codesign/identity_type=1", false) == "codesign/identity");
	CHECK(gap("codesign/enable=true;codesign/identity_type=1;codesign/identity=  ", false) == "codesign/identity");
	CHECK(gap("codesign/enable=true;codesign/identity_type=1;codesign/identity=" + certificate + ".missing", false) == "codesign/identity");
	CHECK(gap("codesign/enable=true;codesign/identity_type=1;codesign/identity=" + certificate, false).is_empty());
	CHECK(gap("codesign/enable=true;codesign/identity_type=2", false) == "codesign/identity");
	CHECK(gap("codesign/enable=true;codesign/identity_type=2;codesign/identity=0123abcd", false).is_empty());
	// Android: only a signed release build needs a keystore.
	CHECK(gap("package/signed=false;keystore/release=", false).is_empty());
	CHECK(gap("package/signed=true;keystore/release=", false) == "keystore/release");
	CHECK(gap("package/signed=true;keystore/release=  ", false) == "keystore/release");
	CHECK(gap("package/signed=true;keystore/release=", true).is_empty());
	CHECK(gap("package/signed=true;keystore/release=release.keystore", false).is_empty());
	CHECK(gap("keystore/release=", false).is_empty());
	CHECK(gap("package/signed=true", false).is_empty());
	DirAccess::remove_absolute(certificate);
}

TEST_CASE("[RAH] Custom template options are recognised per flavour") {
	CHECK(RAHExportTools::custom_template_option(Ref<EditorExportPreset>(), false, true).is_empty());
	CHECK(RAHExportTools::custom_template_option(Ref<EditorExportPreset>(), true, false).is_empty());
}

TEST_CASE("[RAH] Dependency targets must stay inside the export folder") {
	for (const String &ok : { String(), String("libs"), String("libs/x64"), String("./libs"), String("a/../b"), String("a/b/../c") }) {
		CHECK_MESSAGE(RAHExportTools::dependency_target_problem(ok).is_empty(), ok);
	}
	const String absolute[] = { "/abs", "\\abs", String("C") + ":/abs", String("C") + ":abs", "res://libs", "user://libs", "libs/a:b" };
	for (const String &bad : absolute) { CHECK_MESSAGE(RAHExportTools::dependency_target_problem(bad) == "absolute", bad); }
	const char *escapes[] = { "..", "../x", "a/../../x", "a/b/../../../x", "..\\x", "./../x" };
	for (const char *bad : escapes) { CHECK_MESSAGE(RAHExportTools::dependency_target_problem(bad) == "escapes", bad); }
	const char *invalid[] = { ".. ", "...", "a /b", "a./b", "a<b", "a|b", "a?b" };
	for (const char *bad : invalid) { CHECK_MESSAGE(RAHExportTools::dependency_target_problem(bad) == "invalid", bad); }
}

TEST_CASE("[RAH] Path containment helpers compare whole components") {
	CHECK(RAHExportTools::is_inside("/aa/bb/cc", "/aa/bb"));
	CHECK(RAHExportTools::is_inside("/aa/bb", "/aa/bb"));
	CHECK(RAHExportTools::is_inside("/aa/bb/", "/aa/bb"));
	CHECK_FALSE(RAHExportTools::is_inside("/aa/bbcc", "/aa/bb"));
	CHECK_FALSE(RAHExportTools::is_inside("/aa", "/aa/bb"));
	CHECK(RAHExportTools::is_inside(String("D") + ":\\Work\\xx\\state", String("D") + ":/Work/xx"));
	// Workspace and state folder checks.
	const String root = scratch_root().replace("\\", "/");
	CHECK(code_of(RAHExportTools::validate_state_root(String(), root)) == "not_ready");
	for (const String &bad : { String("relative/state"), String("res://state"), String("user://state"), root + "/../state", root + "/./state", root + "//state" }) {
		CHECK_MESSAGE(code_of(RAHExportTools::validate_state_root(bad, root + "/workspace")) == "containment", bad);
	}
	CHECK(code_of(RAHExportTools::validate_state_root(root + "/workspace/state", root + "/workspace")) == "containment");
	CHECK(RAHExportTools::validate_state_root(root + "/session/state", root + "/workspace").is_empty());
	CHECK(RAHExportTools::validate_state_root(root + "/session/state/", root + "/workspace").is_empty());
}

#ifdef WINDOWS_ENABLED
static bool make_junction(const String &p_link, const String &p_target) {
	List<String> arguments;
	arguments.push_back("/d");
	arguments.push_back("/c");
	arguments.push_back("mklink");
	arguments.push_back("/J");
	arguments.push_back(p_link.replace("/", "\\"));
	arguments.push_back(p_target.replace("/", "\\"));
	String output;
	int code = -1;
	return OS::get_singleton()->execute("cmd.exe", arguments, &output, &code) == OK && code == 0;
}

TEST_CASE("[RAH] Junctions are found at any level of a path and inside a tree") {
	const String base = scratch_root().replace("\\", "/").path_join("rah_export_junctions");
	DirAccess::make_dir_recursive_absolute(base.path_join("real/inner"));
	DirAccess::make_dir_recursive_absolute(base.path_join("outside"));
	REQUIRE(make_junction(base.path_join("link"), base.path_join("real")));

	CHECK(RAHExportTools::first_link_component(base.path_join("real/inner")).is_empty());
	CHECK(RAHExportTools::first_link_component(base.path_join("not/created/yet")).is_empty());
	CHECK(RAHExportTools::first_link_component(base.path_join("link")) == "link");
	// The junction is an ancestor: every component after it is ordinary, but the path is redirected.
	CHECK(RAHExportTools::first_link_component(base.path_join("link/inner")) == "link");
	CHECK(RAHExportTools::first_link_component(base.path_join("link/a/b/c")) == "link");
	CHECK(code_of(RAHExportTools::validate_state_root(base.path_join("link/state"), String())) == "containment");
	CHECK(RAHExportTools::validate_state_root(base.path_join("real/state"), String()).is_empty());

	bool complete = false;
	CHECK(RAHExportTools::first_link_below(base.path_join("real"), complete).is_empty());
	CHECK(complete);
	REQUIRE(make_junction(base.path_join("real/inner/deep"), base.path_join("outside")));
	CHECK(RAHExportTools::first_link_below(base.path_join("real"), complete) == "inner/deep");
	CHECK(RAHExportTools::first_link_below(base, complete) == "link");

	// Remove the junctions without touching their targets, then the rest.
	DirAccess::remove_absolute(base.path_join("real/inner/deep"));
	DirAccess::remove_absolute(base.path_join("link"));
	CHECK(DirAccess::dir_exists_absolute(base.path_join("outside")));
	Ref<DirAccess> access = DirAccess::create(DirAccess::ACCESS_FILESYSTEM);
	access->change_dir(base);
	access->erase_contents_recursive();
	DirAccess::remove_absolute(base);
}
#endif

TEST_CASE("[RAH] Large template logs are read within a byte budget") {
	const String path = scratch_root().path_join("rah_export_big.log");
	const int64_t chunk_lines = 16384;
	{
		Ref<FileAccess> file = FileAccess::open(path, FileAccess::WRITE);
		REQUIRE(file.is_valid());
		file->store_string("Redot Engine v26.3.stable.official - https://redotengine.org\n\nRAH_FIXTURE_START\nERROR: head problem\n");
		const String filler = String("x").repeat(62) + "\n"; // 63 bytes a line.
		String chunk;
		for (int i = 0; i < chunk_lines; i++) { chunk += filler; }
		const int chunks = 104; // About 107 MB, past 100 MB.
		for (int c = 0; c < chunks; c++) {
			if (c == chunks / 2) { file->store_string("ERROR: middle problem\n"); }
			file->store_string(chunk);
		}
		// Bytes that are not UTF-8 must not upset the reader either.
		const uint8_t junk[] = { 0xFF, 0xFE, 'o', 'k', 0xC3, '\n' };
		file->store_buffer(junk, sizeof(junk));
		file->store_string("WARNING: tail warning\nRAH_FIXTURE_OUTCOME win frame=83\n");
	}
	Array lines, errors, warnings;
	bool truncated = false;
	int64_t size = 0, read = 0;
	const uint64_t start = OS::get_singleton()->get_ticks_msec();
	RAHExportTools::read_log(path, lines, errors, warnings, truncated, size, read);
	const uint64_t elapsed = OS::get_singleton()->get_ticks_msec() - start;
	CHECK(size > 100 * 1000 * 1000);
	CHECK(read <= 3 * 1024 * 1024);
	CHECK(elapsed < 5000);
	CHECK(truncated);
	CHECK(lines.size() <= 2000);
	CHECK(lines.size() > 1000);
	CHECK(lines[0] == Variant("RAH_FIXTURE_START"));
	CHECK(lines[lines.size() - 1] == Variant("RAH_FIXTURE_OUTCOME win frame=83"));
	REQUIRE(errors.size() == 1); // The middle of the file is skipped.
	CHECK(Dictionary(errors[0])["message"] == Variant("head problem"));
	REQUIRE(warnings.size() == 1);
	CHECK(Dictionary(warnings[0])["message"] == Variant("tail warning"));
	DirAccess::remove_absolute(path);

	// A small file is read whole and is not marked truncated.
	{
		Ref<FileAccess> file = FileAccess::open(path, FileAccess::WRITE);
		file->store_string("RAH_FIXTURE_START\nRAH_FIXTURE_OUTCOME win frame=83\n");
	}
	lines.clear();
	errors.clear();
	warnings.clear();
	truncated = false;
	RAHExportTools::read_log(path, lines, errors, warnings, truncated, size, read);
	CHECK_FALSE(truncated);
	CHECK(lines.size() == 2);
	CHECK(read == size);
	DirAccess::remove_absolute(path);

	// A missing file reads as empty.
	lines.clear();
	RAHExportTools::read_log(path, lines, errors, warnings, truncated, size, read);
	CHECK(lines.is_empty());
	CHECK(size == 0);
}

TEST_CASE("[RAH] One huge log line cannot exhaust the reader") {
	const String path = scratch_root().path_join("rah_export_wide.log");
	{
		Ref<FileAccess> file = FileAccess::open(path, FileAccess::WRITE);
		REQUIRE(file.is_valid());
		const String block = String("y").repeat(1024 * 1024);
		for (int i = 0; i < 24; i++) { file->store_string(block); }
		file->store_string("\nRAH_FIXTURE_OUTCOME win frame=83\n");
	}
	Array lines, errors, warnings;
	bool truncated = false;
	int64_t size = 0, read = 0;
	RAHExportTools::read_log(path, lines, errors, warnings, truncated, size, read);
	CHECK(truncated);
	CHECK(read <= 3 * 1024 * 1024);
	CHECK(String(lines[0]).length() == 16384);
	CHECK(lines[lines.size() - 1] == Variant("RAH_FIXTURE_OUTCOME win frame=83"));
	DirAccess::remove_absolute(path);
}

TEST_CASE("[RAH] Arguments are quoted by the CommandLineToArgvW rules") {
	const String backslash = "\\";
	// Exact forms, including the cases the old encoder doubled or dropped.
	CHECK(RAHChildProcess::quote_argument("plain") == "plain");
	CHECK(RAHChildProcess::quote_argument("a\\b") == "a\\b");
	CHECK(RAHChildProcess::quote_argument("a\\") == "a\\");
	CHECK(RAHChildProcess::quote_argument("") == "\"\"");
	CHECK(RAHChildProcess::quote_argument("a b") == "\"a b\"");
	CHECK(RAHChildProcess::quote_argument("a b\\") == "\"a b\\\\\"");
	CHECK(RAHChildProcess::quote_argument("a\\\\b c") == "\"a\\\\b c\"");
	CHECK(RAHChildProcess::quote_argument("say \"hi\"") == "\"say \\\"hi\\\"\"");
	CHECK(RAHChildProcess::quote_argument("a\\\"b") == "\"a\\\\\\\"b\"");
	CHECK(RAHChildProcess::quote_argument("\"") == "\"\\\"\"");
	CHECK(RAHChildProcess::quote_argument("tab\tx") == "\"tab\tx\"");

#ifdef WINDOWS_ENABLED
	// Round trip through the system's own parser.
	const String system = OS::get_singleton()->get_environment("SystemRoot").replace("\\", "/") + "/System32";
	void *shell = nullptr;
	void *symbol = nullptr;
	void *kernel = nullptr;
	void *free_symbol = nullptr;
	REQUIRE(OS::get_singleton()->open_dynamic_library(system + "/shell32.dll", shell) == OK);
	REQUIRE(OS::get_singleton()->get_dynamic_library_symbol_handle(shell, "CommandLineToArgvW", symbol) == OK);
	REQUIRE(OS::get_singleton()->open_dynamic_library(system + "/kernel32.dll", kernel) == OK);
	REQUIRE(OS::get_singleton()->get_dynamic_library_symbol_handle(kernel, "LocalFree", free_symbol) == OK);
	typedef wchar_t **(__stdcall * ParseFunction)(const wchar_t *, int *);
	typedef void *(__stdcall * FreeFunction)(void *);
	const ParseFunction parse = (ParseFunction)symbol;
	const FreeFunction release = (FreeFunction)free_symbol;

	Vector<String> arguments = {
		"plain", "", " ", "a b", "a\tb", "a\\b", "a\\", "a\\\\", "a b\\", "a b\\\\", "a\\\\b c", "\"", "\"\"", "\\\"", "\\\\\"", "a\\\"b", "a\"b", "say \"hi\"", "x \\\"y\\\" z",
		"Program Files\\Game\\", "a b\\c d\\", "--flag=\"quoted value\"", "end with quote\"", "\\\\server\\share\\", "  leading", "trailing  ", "\\ \\", "\"\\ \"", "unicode \xC3\xA9 \xE6\x97\xA5",
	};
	// Every length of backslash run before a quote, a space and the end.
	for (int run = 0; run < 7; run++) {
		const String slashes = backslash.repeat(run);
		arguments.push_back(slashes);
		arguments.push_back(slashes + "\"");
		arguments.push_back(slashes + "\" x");
		arguments.push_back("a b" + slashes);
		arguments.push_back("a b" + slashes + "\"" + slashes);
		arguments.push_back("\"" + slashes + "\"" + slashes + " " + slashes);
	}
	for (const String &argument : arguments) {
		const String command = "program.exe " + RAHChildProcess::quote_argument(argument) + " last";
		const Char16String command16 = command.utf16();
		int count = 0;
		wchar_t **parsed = parse((const wchar_t *)command16.get_data(), &count);
		REQUIRE(parsed != nullptr);
		REQUIRE(count == 3);
		CHECK_MESSAGE(String::utf16((const char16_t *)parsed[1]) == argument, command);
		CHECK(String::utf16((const char16_t *)parsed[2]) == "last");
		release(parsed);
	}
	OS::get_singleton()->close_dynamic_library(shell);
	OS::get_singleton()->close_dynamic_library(kernel);
#endif
}

TEST_CASE("[RAH] Template arguments are bounded, headless and muted") {
	PackedStringArray user_args;
	Vector<String> args = RAHExportTools::template_arguments("game.pck", 60, 302, "run.log", user_args);
	const Vector<String> expected = { "--main-pack", "game.pck", "--headless", "--audio-driver", "Dummy", "--fixed-fps", "60", "--quit-after", "302", "--log-file", "run.log" };
	REQUIRE(args.size() == expected.size());
	for (int i = 0; i < args.size(); i++) { CHECK(args[i] == expected[i]); }
	CHECK_FALSE(args.has("-d"));

	user_args.push_back("--rah-autoplay");
	args = RAHExportTools::template_arguments(String(), 30, 1, "run.log", user_args);
	CHECK(args[0] == "--headless");
	CHECK(args[args.find("--quit-after") + 1] == "2");
	CHECK(args[args.size() - 2] == "--");
	CHECK(args[args.size() - 1] == "--rah-autoplay");
	CHECK_FALSE(args.has("--main-pack"));
}

TEST_CASE("[RAH] Template runs isolate user data and hide the sandbox") {
	const Dictionary environment = RAHExportTools::isolated_environment("root");
	CHECK(environment["APPDATA"] == Variant("root/appdata"));
	CHECK(environment["LOCALAPPDATA"] == Variant("root/localappdata"));
	CHECK(environment["TEMP"] == Variant("root/temp"));
	CHECK(environment["TMP"] == Variant("root/temp"));
	for (const String &name : { String("RAH_PORT"), String("RAH_TOKEN"), String("RAH_STATE_DIR"), String("RAH_SESSION") }) {
		REQUIRE(environment.has(name));
		CHECK(String(environment[name]).is_empty());
	}
}

TEST_CASE("[RAH] User arguments are strings, few and short") {
	PackedStringArray out;
	CHECK(RAHExportTools::validate_user_args(Variant(), out).is_empty());
	CHECK(out.is_empty());
	CHECK(RAHExportTools::validate_user_args(Array{ "--a", "b" }, out).is_empty());
	CHECK(out.size() == 2);
	CHECK(code_of(RAHExportTools::validate_user_args(Array{ 1 }, out)) == "bad_argument");
	CHECK(code_of(RAHExportTools::validate_user_args(Array{ "a\nb" }, out)) == "bad_argument");
	CHECK(code_of(RAHExportTools::validate_user_args(Array{ String("x").repeat(257) }, out)) == "bad_argument");
	Array many;
	for (int i = 0; i < 17; i++) { many.push_back("a"); }
	CHECK(code_of(RAHExportTools::validate_user_args(many, out)) == "bad_argument");
}

TEST_CASE("[RAH] Export tools advertise strict read-only descriptors") {
	RAHRegistry registry(RAHRegistry::TestOnly{});
	RAHExportTools tools;
	tools.register_tools(&registry);
	for (const String &name : { String("project_export"), String("game_run_template") }) {
		REQUIRE(registry.has_tool(name));
		const Dictionary descriptor = registry.get_tool_descriptor(name);
		const Dictionary hints = descriptor["annotations"];
		CHECK(Array(descriptor["requires"]) == Array{ "external_process" });
		CHECK(bool(hints["readOnlyHint"]));
		CHECK_FALSE(bool(hints["openWorldHint"]));
		CHECK_FALSE(bool(hints["destructiveHint"]));
		Dictionary unexpected;
		unexpected["preset"] = "Windows Desktop";
		unexpected["typo"] = 1;
		CHECK_FALSE(RAHRegistry::validate_value(unexpected, descriptor["input_schema"], "").is_empty());
	}
	CHECK_FALSE(RAHRegistry::validate_value(Dictionary(), registry.get_tool_descriptor("project_export")["input_schema"], "").is_empty());
	Dictionary valid;
	valid["preset"] = "Windows Desktop";
	valid["path"] = "game.exe";
	valid["debug"] = true;
	CHECK(RAHRegistry::validate_value(valid, registry.get_tool_descriptor("project_export")["input_schema"], "").is_empty());
	Dictionary run;
	run["duration"] = 2;
	run["fps"] = 30;
	run["user_args"] = Array{ "--rah-autoplay" };
	CHECK(RAHRegistry::validate_value(run, registry.get_tool_descriptor("game_run_template")["input_schema"], "").is_empty());
	run["user_args"] = Array{ 3 };
	CHECK_FALSE(RAHRegistry::validate_value(run, registry.get_tool_descriptor("game_run_template")["input_schema"], "").is_empty());
}

TEST_CASE("[RAH] Movie requests are refused before any export") {
	RAHRegistry registry(RAHRegistry::TestOnly{});
	RAHExportTools tools;
	tools.register_tools(&registry);
	Dictionary movie;
	movie["path"] = "frames.png";
	Dictionary args;
	args["movie"] = movie;
	const Dictionary reply = registry.call_tool("game_run_template", args);
	CHECK_FALSE(bool(reply["ok"]));
	CHECK(code_of(reply) == "movie_unsupported_headless");
	CHECK(Dictionary(reply["details"])["alternative"] == Variant("game_run screenshots in GPU mode"));
	CHECK(String(reply["error"]).begins_with("unsupported"));
}

TEST_CASE("[RAH] Exports need the editor export system") {
	RAHRegistry registry(RAHRegistry::TestOnly{});
	RAHExportTools tools;
	tools.register_tools(&registry);
	Dictionary args;
	args["preset"] = "Anything";
	const Dictionary reply = registry.call_tool("project_export", args);
	CHECK_FALSE(bool(reply["ok"]));
	CHECK(code_of(reply) == "not_ready");
}

#ifdef WINDOWS_ENABLED
TEST_CASE("[RAH] Template groups validate membership and restrict per-player plans before export") {
	RAHRegistry registry(RAHRegistry::TestOnly{});
	RAHExportTools tools;
	tools.register_tools(&registry);
	const Dictionary schema = registry.get_tool_descriptor("game_run_template")["input_schema"];
	Dictionary args, network, member, event;
	args["instances"] = Array{ "guest", "host" };
	args["network"] = network;
	network["host"] = "guest";
	member["instance"] = "guest";
	event["t"] = 0.2;
	event["action"] = "move_right";
	member["timeline"] = Array{ event };
	args["plans"] = Array{ member };
	CHECK(RAHRegistry::validate_value(args, schema, "").is_empty());
	member["audio"] = Dictionary();
	CHECK_FALSE(RAHRegistry::validate_value(args, schema, "").is_empty());
	member.erase("audio");
	event["key"] = "X";
	CHECK_FALSE(RAHRegistry::validate_value(args, schema, "").is_empty());
	event.erase("key");
	network["reconnects"] = Array();
	CHECK_FALSE(RAHRegistry::validate_value(args, schema, "").is_empty());
	network.erase("reconnects");
	network["host"] = "unknown";
	CHECK(code_of(registry.call_tool("game_run_template", args)) == "bad_argument");
	network["host"] = "host";
	args["instances"] = Array{ "host", "host" };
	CHECK(code_of(registry.call_tool("game_run_template", args)) == "bad_argument");
	CHECK_FALSE(tools.is_active());
}

TEST_CASE("[RAH] Child processes report exit codes and join a job") {
	RAHChildProcess child;
	REQUIRE(child.start("cmd.exe", Vector<String>{ "/d", "/c", "exit 7" }, String(), Dictionary()) == OK);
	CHECK(child.contained);
	const uint64_t deadline = OS::get_singleton()->get_ticks_msec() + 10000;
	while (child.tree_running() && OS::get_singleton()->get_ticks_msec() < deadline) { OS::get_singleton()->delay_usec(1000); }
	CHECK_FALSE(child.running());
	CHECK(child.exit_code() == 7);
	child.close();
	CHECK(child.exit_code() == -1);
}

TEST_CASE("[RAH] Child processes terminate with their descendants and take isolated environments") {
	Dictionary environment;
	environment["RAH_EXPORT_TEST_VALUE"] = "from-test";
	environment["RAH_EXPORT_TEST_REMOVED"] = String();
	OS::get_singleton()->set_environment("RAH_EXPORT_TEST_REMOVED", "present");
	RAHChildProcess child;
	// The batch checks both overrides, then idles through a descendant.
	REQUIRE(child.start("cmd.exe", Vector<String>{ "/d", "/c", "if %RAH_EXPORT_TEST_VALUE%==from-test if not defined RAH_EXPORT_TEST_REMOVED ping -n 60 127.0.0.1 >nul" }, String(), environment) == OK);
	OS::get_singleton()->set_environment("RAH_EXPORT_TEST_REMOVED", "");
	OS::get_singleton()->delay_usec(500000);
	CHECK(child.running());
	CHECK(child.tree_running());
	child.terminate();
	const uint64_t deadline = OS::get_singleton()->get_ticks_msec() + 10000;
	while (child.tree_running() && OS::get_singleton()->get_ticks_msec() < deadline) { OS::get_singleton()->delay_usec(1000); }
	CHECK_FALSE(child.tree_running());
	CHECK_FALSE(child.running());
	child.close();
}

static Dictionary finish_template(RAHRegistry &p_registry, RAHExportTools &p_tools) {
	const uint64_t deadline = OS::get_singleton()->get_ticks_msec() + 20000;
	while (OS::get_singleton()->get_ticks_msec() < deadline) {
		const Dictionary result = RAHExportToolsTestAccess::poll(p_tools);
		if (!p_registry.has_deferred()) { return result; }
		p_registry.defer_completion(Callable()); // Drop the continuation; the loop polls again.
		OS::get_singleton()->delay_usec(1000);
	}
	return Dictionary();
}

static int exit_code_of(RAHChildProcess &p_child) {
	const uint64_t deadline = OS::get_singleton()->get_ticks_msec() + 10000;
	while (p_child.tree_running() && OS::get_singleton()->get_ticks_msec() < deadline) { OS::get_singleton()->delay_usec(1000); }
	return int(p_child.exit_code());
}

TEST_CASE("[RAH] Inherited RAH_ variables are removed from child environments") {
	OS::get_singleton()->set_environment("RAH_EXPORT_TEST_SCRUB", "present");
	OS::get_singleton()->set_environment("OTHER_EXPORT_TEST_KEEP", "present");
	const Vector<String> check = { "/d", "/c", "if defined RAH_EXPORT_TEST_SCRUB (exit 3) else if not defined OTHER_EXPORT_TEST_KEEP (exit 4) else (exit 5)" };
	RAHChildProcess unscrubbed;
	REQUIRE(unscrubbed.start("cmd.exe", check, String(), Dictionary()) == OK);
	CHECK(exit_code_of(unscrubbed) == 3);
	unscrubbed.close();
	RAHChildProcess scrubbed;
	REQUIRE(scrubbed.start("cmd.exe", check, String(), Dictionary(), Vector<String>{ "RAH_" }) == OK);
	CHECK(exit_code_of(scrubbed) == 5);
	scrubbed.close();
	// A name given explicitly still reaches the child.
	Dictionary explicit_value;
	explicit_value["RAH_EXPORT_TEST_SCRUB"] = "explicit";
	RAHChildProcess explicit_child;
	REQUIRE(explicit_child.start("cmd.exe", Vector<String>{ "/d", "/c", "if \"%RAH_EXPORT_TEST_SCRUB%\"==\"explicit\" (exit 6) else (exit 7)" }, String(), explicit_value, Vector<String>{ "RAH_" }) == OK);
	CHECK(exit_code_of(explicit_child) == 6);
	explicit_child.close();
	OS::get_singleton()->set_environment("RAH_EXPORT_TEST_SCRUB", "");
	OS::get_singleton()->set_environment("OTHER_EXPORT_TEST_KEEP", "");
}

TEST_CASE("[RAH] A process that cannot be contained is terminated before it runs") {
	const String marker = "rah_export_contained.txt"; // In the working directory.
	DirAccess::remove_absolute(marker);
	// If this command ever runs it leaves the marker behind.
	const Vector<String> writes_marker = { "/d", "/c", "echo ran> " + marker };

	RAHRegistry registry(RAHRegistry::TestOnly{});
	RAHExportTools tools;
	tools.register_tools(&registry);
	for (int failure = 1; failure <= 3; failure++) {
		RAHChildProcess::test_containment_failure = failure; // Job creation, configuration, assignment.
		Dictionary reply;
		CHECK(RAHExportToolsTestAccess::begin(tools, writes_marker, 30, &reply) != OK);
		RAHChildProcess::test_containment_failure = 0;
		CHECK_MESSAGE(code_of(reply) == "containment_unavailable", failure);
		CHECK_FALSE(tools.is_active());
		OS::get_singleton()->delay_usec(700000);
		CHECK_FALSE(FileAccess::exists(marker));
	}

	// The same command does run, in a job, when containment works.
	Dictionary reply;
	REQUIRE(RAHExportToolsTestAccess::begin(tools, writes_marker, 30, &reply) == OK);
	CHECK(reply.is_empty());
	const Dictionary result = finish_template(registry, tools);
	CHECK(result["ended_by"] == Variant("duration"));
	CHECK(FileAccess::exists(marker));
	DirAccess::remove_absolute(marker);

	// Direct start reports the failure and leaves nothing running.
	RAHChildProcess::test_containment_failure = 3;
	RAHChildProcess child;
	CHECK(child.start("cmd.exe", Vector<String>{ "/d", "/c", "exit 0" }, String(), Dictionary()) == ERR_CANT_ACQUIRE_RESOURCE);
	RAHChildProcess::test_containment_failure = 0;
	CHECK_FALSE(child.running());
	CHECK_FALSE(child.contained);
	CHECK(child.exit_code() == -1);
}

TEST_CASE("[RAH] Template runs end by timeout, stop or their own exit") {
	RAHRegistry registry(RAHRegistry::TestOnly{});
	RAHExportTools tools;
	tools.register_tools(&registry);
	const Vector<String> idle = { "/d", "/c", "ping -n 60 127.0.0.1 >nul" };

	SUBCASE("Own exit") {
		REQUIRE(RAHExportToolsTestAccess::begin(tools, Vector<String>{ "/d", "/c", "exit 10" }, 30) == OK);
		const Dictionary result = finish_template(registry, tools);
		CHECK(result["ended_by"] == Variant("exited"));
		CHECK(result["exit_code"] == Variant(10));
		CHECK_FALSE(tools.is_active());
	}
	SUBCASE("Timeout") {
		REQUIRE(RAHExportToolsTestAccess::begin(tools, idle, 1) == OK);
		const Dictionary result = finish_template(registry, tools);
		CHECK(result["ended_by"] == Variant("timeout"));
		CHECK_FALSE(tools.is_active());
	}
	SUBCASE("Stop") {
		REQUIRE(RAHExportToolsTestAccess::begin(tools, idle, 30) == OK);
		CHECK(tools.stop_run());
		CHECK_FALSE(tools.stop_run());
		const Dictionary result = finish_template(registry, tools);
		CHECK(result["ended_by"] == Variant("stopped"));
		CHECK_FALSE(tools.is_active());
		CHECK_FALSE(tools.stop_run());
	}
	SUBCASE("Stop after the process already exited") {
		REQUIRE(RAHExportToolsTestAccess::begin(tools, Vector<String>{ "/d", "/c", "exit 0" }, 30) == OK);
		OS::get_singleton()->delay_usec(1500000);
		CHECK_FALSE(tools.stop_run());
		const Dictionary result = finish_template(registry, tools);
		CHECK(result["ended_by"] == Variant("duration"));
	}
}
#endif

} // namespace TestRAHExport
