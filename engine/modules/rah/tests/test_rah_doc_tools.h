/**************************************************************************/
/*  test_rah_doc_tools.h                                                  */
/**************************************************************************/
/*  Redot Application Harness (RAH). MIT License. See LICENSE.            */
/**************************************************************************/

#pragma once

#include "tests/test_macros.h"

#include "../rah_read_tools.h"
#include "../rah_registry.h"

struct RAHReadToolsTestAccess {
	static Dictionary settings(RAHReadTools &p_tools, const Dictionary &p_args) { return p_tools._settings_get(p_args); }
	static Dictionary files(RAHReadTools &p_tools, const Dictionary &p_args) { return p_tools._file_list(p_args); }
	static Dictionary classes(RAHReadTools &p_tools, const Dictionary &p_args) { return p_tools._class_docs(p_args); }
	// Skips loading the build's compressed doc data, which a unit run need not have: ClassDB answers alone.
	static void without_docs(RAHReadTools &p_tools) { p_tools.docs_attempted = true; }
	static Dictionary logs(RAHReadTools &p_tools, const Dictionary &p_args) { return p_tools._log_read(p_args); }
	static Dictionary section(const String &p_text, const String &p_section) { return RAHReadTools::_guide_section(p_text, p_section); }
	static Dictionary issues(const String &p_text, const Dictionary &p_args = Dictionary()) { return RAHReadTools::_issues(p_text, p_args); }
	static Dictionary guide(RAHReadTools &p_tools, const Dictionary &p_args = Dictionary()) { return p_tools._guide(p_args); }
	static Dictionary known_issue(RAHReadTools &p_tools, const Dictionary &p_args) { return p_tools._known_issues(p_args); }
};

namespace TestRAHDocTools {

TEST_CASE("[RAH] List tool limits and offsets return named bad_argument errors") {
	RAHRegistry registry;
	RAHReadTools tools;
	for (const int limit : { -1, 0, 1001 }) {
		Dictionary args;
		args["limit"] = limit;
		args["prefix"] = "";
		Dictionary result = RAHReadToolsTestAccess::settings(tools, args);
		CHECK(Dictionary(result["details"])["code"] == Variant("bad_argument"));
		CHECK(String(result["message"]).contains("limit"));
		args.erase("prefix");
		args["search"] = "Node";
		result = RAHReadToolsTestAccess::classes(tools, args);
		CHECK(Dictionary(result["details"])["code"] == Variant("bad_argument"));
		CHECK(String(result["message"]).contains("limit"));
	}
	for (const int limit : { -1, 0, 5001 }) {
		Dictionary args;
		args["limit"] = limit;
		const Dictionary result = RAHReadToolsTestAccess::files(tools, args);
		CHECK(Dictionary(result["details"])["code"] == Variant("bad_argument"));
		CHECK(String(result["message"]).contains("limit"));
	}
	for (const int limit : { -1, 0, 2001 }) {
		Dictionary args;
		args["limit"] = limit;
		const Dictionary result = RAHReadToolsTestAccess::logs(tools, args);
		CHECK(Dictionary(result["details"])["code"] == Variant("bad_argument"));
		CHECK(String(result["message"]).contains("limit"));
	}
	Dictionary args;
	args["prefix"] = "";
	args["offset"] = -1;
	Dictionary result = RAHReadToolsTestAccess::settings(tools, args);
	CHECK(Dictionary(result["details"])["code"] == Variant("bad_argument"));
	CHECK(String(result["message"]).contains("offset"));
	args.erase("prefix");
	result = RAHReadToolsTestAccess::files(tools, args);
	CHECK(Dictionary(result["details"])["code"] == Variant("bad_argument"));
	CHECK(String(result["message"]).contains("offset"));
}

TEST_CASE("[RAH] Embedded guide headings select case insensitive sections and list alternatives") {
	RAHRegistry registry;
	const String text = "# Manual\n\nIntro\n## First\nOne\n### Detail\nMore\n## Second\nTwo\n";
	Dictionary result = RAHReadToolsTestAccess::section(text, "");
	const String toc = result["text"];
	CHECK(toc.contains("# Manual\n\nIntro"));
	CHECK(toc.contains("- First\n"));
	CHECK(toc.contains("- Second\n"));
	CHECK_FALSE(toc.contains("### Detail"));
	CHECK(result["sections"] == Variant(Array{ "First", "Second" }));
	result = RAHReadToolsTestAccess::section(text, "ALL");
	CHECK(result["text"] == Variant(text));
	CHECK(result["sections"] == Variant(Array{ "First", "Second" }));
	result = RAHReadToolsTestAccess::section(text, "fIRSt");
	CHECK(result["text"] == Variant("## First\nOne\n### Detail\nMore\n"));
	result = RAHReadToolsTestAccess::section(text, "missing");
	CHECK(RAHRegistry::is_error(result));
	CHECK(Dictionary(result["details"])["code"] == Variant("not_found"));
	CHECK(Dictionary(result["details"])["sections"] == Variant(Array{ "First", "Second" }));
}

TEST_CASE("[RAH] Known issue data parses its version and preserves arbitrary issue entries") {
	RAHRegistry registry;
	const String text = "{\"format\":1,\"issues\":[{\"id\":\"E1\",\"title\":\"Title\",\"area\":\"scene\",\"status\":\"open\",\"symptom\":\"Lost owner\",\"workaround\":\"Set owner\",\"affects\":[\"scene\"],\"upstream\":null}]}";
	Dictionary result = RAHReadToolsTestAccess::issues(text);
	REQUIRE(int(result["total"]) == 1);
	CHECK(Dictionary(Array(result["issues"])[0])["upstream"].get_type() == Variant::NIL);
	Dictionary args;
	args["search"] = "OWNER";
	CHECK(int(RAHReadToolsTestAccess::issues(text, args)["total"]) == 1);
	args["search"] = "missing";
	CHECK(int(RAHReadToolsTestAccess::issues(text, args)["total"]) == 0);
	args.clear();
	args["id"] = "E1";
	CHECK(int(RAHReadToolsTestAccess::issues(text, args)["total"]) == 1);
	args["id"] = "absent";
	result = RAHReadToolsTestAccess::issues(text, args);
	CHECK(Dictionary(result["details"])["code"] == Variant("not_found"));
	args["search"] = "owner";
	result = RAHReadToolsTestAccess::issues(text, args);
	CHECK(Dictionary(result["details"])["code"] == Variant("bad_argument"));
	for (const String &bad : { String("{"), String("[]"), String("{\"format\":2,\"issues\":[]}"), String("{\"format\":1,\"issues\":[7]}"), String("{\"format\":1,\"issues\":[{}]}") }) {
		result = RAHReadToolsTestAccess::issues(bad);
		CHECK(RAHRegistry::is_error(result));
		CHECK(Dictionary(result["details"])["code"] == Variant("load_failed"));
	}
}

TEST_CASE("[RAH] Embedded handoff guide states experimental backup and storage race limits") {
	RAHReadTools tools;
	const String toc = RAHReadToolsTestAccess::guide(tools)["text"];
	CHECK(toc.contains("Handoff is experimental"));
	CHECK(toc.contains("Keep version control or a backup of your project"));
	CHECK(toc.contains("power loss or an OS crash"));
	CHECK(toc.contains("last file check and replacement"));
	Dictionary all_args;
	all_args["section"] = "all";
	const String text = RAHReadToolsTestAccess::guide(tools, all_args)["text"];
	CHECK(toc.length() < text.length());
	CHECK_FALSE(text.contains("handoff) is planned"));
	CHECK_FALSE(text.contains("which is planned (M3)"));
}

TEST_CASE("[RAH] Embedded E21 records independently reproduced stock shutdown crash and patches") {
	RAHReadTools tools;
	Dictionary args; args["id"] = "E21";
	const Dictionary result = RAHReadToolsTestAccess::known_issue(tools, args);
	REQUIRE_FALSE(RAHRegistry::is_error(result));
	const Array issues = result["issues"];
	REQUIRE(issues.size() == 1);
	const Dictionary issue = issues[0];
	CHECK(issue["status"] == Variant("patched_in_rah"));
	CHECK(String(issue["symptom"]).contains("access violation"));
	CHECK(String(issue["symptom"]).contains("without the bridge"));
	CHECK(String(issue["workaround"]).contains("0001-0003"));
}

} // namespace TestRAHDocTools
