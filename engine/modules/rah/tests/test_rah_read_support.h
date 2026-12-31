/**************************************************************************/
/*  test_rah_read_support.h                                               */
/**************************************************************************/
/*  Redot Application Harness (RAH). MIT License. See LICENSE.            */
/**************************************************************************/

#pragma once

#include "tests/test_macros.h"

#include "../rah_read_support.h"
#include "../rah_registry.h"

#include "core/io/resource.h"
#include "core/io/resource_uid.h"
#include "core/variant/variant_parser.h"

#include <limits>

struct RAHReadSupportTestAccess {
	static int remaining(const RAHReadSupport::Encoder &p_encoder) { return p_encoder.remaining; }
	static String dependency_path(const String &p_dependency, const String &p_from) { return RAHReadSupport::_dependency_path(p_dependency, p_from); }
};

namespace TestRAHReadSupport {

TEST_CASE("[RAH] Container cycles use identity on the active recursion stack") {
	Array array;
	array.push_back(array);
	const Array encoded_array = RAHReadSupport::encode(array);
	CHECK(Dictionary(encoded_array[0])["type"] == Variant("Array"));
	CHECK(Dictionary(encoded_array[0])["cycle"] == Variant(true));
	array.clear();
	Dictionary dict;
	dict["self"] = dict;
	const Dictionary encoded_dict = RAHReadSupport::encode(dict);
	CHECK(Dictionary(encoded_dict["self"])["type"] == Variant("Dictionary"));
	CHECK(Dictionary(encoded_dict["self"])["cycle"] == Variant(true));
	dict.clear();
	array.push_back(dict);
	dict["back"] = array;
	const Array mixed = RAHReadSupport::encode(array);
	CHECK(Dictionary(Dictionary(mixed[0])["back"])["cycle"] == Variant(true));
	dict.clear();
	array.clear();
	// Repeated siblings are aliases, not cycles.
	const Array shared{ 1, 2 };
	CHECK(RAHReadSupport::encode(Array{ shared, shared }) == Variant(Array{ Array{ 1, 2 }, Array{ 1, 2 } }));
	dict[1] = dict;
	CHECK(Dictionary(RAHReadSupport::encode(dict))["cycle"] == Variant(true));
	dict.clear();
}

TEST_CASE("[RAH] Encoding shares a 20000 value budget across one result") {
	RAHReadSupport::Encoder encoder;
	Array values;
	values.resize(19999);
	CHECK(encoder.encode(values).get_type() == Variant::ARRAY);
	CHECK(RAHReadSupportTestAccess::remaining(encoder) == 0);
	CHECK_FALSE(encoder.finish(Dictionary()).has("encoder_truncated"));
	Dictionary marker = encoder.encode(123);
	CHECK(marker["type"] == Variant("int"));
	CHECK(marker["truncated"] == Variant(true));
	CHECK(encoder.finish(Dictionary())["encoder_truncated"] == Variant(true));
	Dictionary page;
	page["truncated"] = false;
	CHECK(encoder.finish(page)["truncated"] == Variant(true));
	CHECK_FALSE(encoder.finish(page).has("encoder_truncated"));
	values.resize(20000);
	RAHReadSupport::Encoder large;
	marker = large.encode(values);
	CHECK(marker["type"] == Variant("Array"));
	CHECK(marker["truncated"] == Variant(true));
	CHECK(large.finish(Dictionary())["encoder_truncated"] == Variant(true));
	Dictionary wide;
	wide["first"] = values;
	wide["second"] = values;
	CHECK(Dictionary(RAHReadSupport::encode(wide))["truncated"] == Variant(true));
	// A new tool result starts with a fresh budget.
	CHECK(RAHReadSupport::encode(Array{ 1 }) == Variant(Array{ 1 }));
}

TEST_CASE("[RAH] Source literal confinement handles quoting escapes comments and relative paths") {
	RAHRegistry registry;
	for (const String &source : { String("const X = preload(\"../x.gd\")"), String("var x = load('user://x.tres')"), String("var x = load(&\"user://x.tres\")"), String("var x = load(\"res://.godot/imported/x.res\")"), String("var x = preload(\"res://folder/../x.gd\")"), String("var x = load(\"res://\\u002e\\u002e/x.gd\")"), String("var x = preload(\"\"\"../x.gd\"\"\")") }) {
		const Dictionary result = RAHReadSupport::check_source_literals(source, "res://main.gd");
		CHECK(Dictionary(result["details"])["code"] == Variant("bad_path"));
		CHECK(String(result["message"]).contains("res://main.gd"));
	}
	for (const String &source : { String("# preload(\"../x.gd\")\nvar x = 1"), String("var text = 'load(\"../x.gd\")'"), String("var x = load(path_expression)"), String("var x = load(\"res:\" + computed_path)"), String("var x = preload(\"local_missing.gd\")"), String("var x = load(\"res://local_missing.tres\")") }) {
		CHECK(RAHReadSupport::check_source_literals(source, "res://scripts/main.gd").is_empty());
	}
	CHECK(RAHReadSupportTestAccess::dependency_path("child.tres", "res://data/root.tres") == "res://data/child.tres");
}

TEST_CASE("[RAH] Trait dependencies follow literal uses paths through mixed lists") {
	const String owner = "res://scripts/main.gd";
	const PackedStringArray refs = RAHReadSupport::source_literals(
			"uses 'ink.gd', Kit.Trim, \\\n    '../stroke.gd', 'ignored.gd'.Named\n"
			"uses Global, 'res://tip.gd'\n# uses 'comment.gd'\n"
			"class Inner: uses 'nested.gd'");
	REQUIRE(refs.size() == 4);
	CHECK(RAHReadSupport::dependency_resource_path(refs[0], owner) == Variant("res://scripts/ink.gd"));
	CHECK(RAHReadSupport::dependency_resource_path(refs[1], owner) == Variant("res://stroke.gd"));
	CHECK(refs[2] == "res://tip.gd");
	CHECK(refs[3] == "nested.gd");
	CHECK(RAHReadSupport::source_literals(
			"uses Named\nvar labels = ['uses', 'ordinary']\nvar key = data.uses\n'caption'\n"
			"var nodes = [$uses, %uses, $Parent/uses, 'label']").is_empty());
	CHECK(RAHReadSupport::check_source_literals("uses '../local.gd'", owner).is_empty());
	CHECK(!RAHReadSupport::check_source_literals("uses Named, '../../outside.gd'", owner).is_empty());
	CHECK(!RAHReadSupport::check_source_literals("uses 'user://trait.gd'", owner).is_empty());
}

TEST_CASE("[RAH] Live script names come only from roots of extends and uses chains") {
	RAHReadSupport::ScriptNames names;
	const String source =
			"extends BrushBase.Inner\nuses Kit.Trim, 'ink.gd', 'ignored.gd'.Palette.Shade, \\\n    BrushNib\n"
			"# uses Comment\nconst LABEL = 'extends Caption'\nvar value = data.uses\n"
			"var nodes = [$extends, %uses, $Parent/uses]\nclass Part extends 'base.gd'.Child: uses Local\n"
			"func inspect_nodes() -> void:"
			"\n    var _n = $Parent/extends\n    Spare.new()";
	const PackedStringArray paths = RAHReadSupport::source_literals(source, &names);
	REQUIRE(paths.size() == 2);
	CHECK(paths[0] == "ink.gd");
	CHECK(paths[1] == "base.gd");
	CHECK(paths == RAHReadSupport::source_literals(source));
	CHECK(names.bases.size() == 1);
	CHECK(names.bases.has("BrushBase"));
	CHECK(names.traits.size() == 4);
	for (const char *name : { "Kit", "Palette", "BrushNib", "Local" }) {
		CHECK(names.traits.has(name));
	}
}

TEST_CASE("[RAH] Threaded resource requests follow a literal first argument from the project root") {
	const String owner = "res://scripts/main.gd";
	const PackedStringArray refs = RAHReadSupport::source_literals(
			"ResourceLoader.load_threaded_request(\n    'palette.gd', 'Script', true)\n"
			"ResourceLoader.load_threaded_request(&'res://ink.tres')\n"
			"ResourceLoader.load_threaded_request('uid://abc')\n"
			"preload('local.gd')");
	REQUIRE(refs.size() == 4);
	CHECK(refs[0] == "res://palette.gd");
	CHECK(refs[1] == "res://ink.tres");
	CHECK(refs[2] == "uid://abc");
	CHECK(refs[3] == "local.gd");
	CHECK(RAHReadSupport::check_source_literals("ResourceLoader.load_threaded_request('local_missing.tres')", owner).is_empty());
	CHECK(RAHReadSupport::source_literals(
			"var message = '%s' % ResourceLoader.load_threaded_request('palette.gd')\n"
			"var a = ('%s'\n    % ResourceLoader.load_threaded_request('palette.gd'))\n"
			"var b = '%s' \\\n    % ResourceLoader.load_threaded_request('palette.gd')\n"
			"var ratio = count / ResourceLoader.load_threaded_request('dye.gd')").size() == 4);
	CHECK(!RAHReadSupport::check_source_literals("ResourceLoader.load_threaded_request('user://palette.gd')", owner).is_empty());
	CHECK(RAHReadSupport::source_literals(
			"ResourceLoader.load_threaded_request('folder/' + file)\n"
			"ResourceLoader.load_threaded_request(path, 'Resource')\n"
			"ResourceLoader.load_threaded_get('palette.gd')\n"
			"ResourceLoader.load_threaded_get_status('palette.gd')\n"
			"other.load_threaded_request('label')\nload_threaded_request('label')\n"
			"other.ResourceLoader.load_threaded_request('label')\n"
			"var loader = ResourceLoader\nloader.load_threaded_request('label')\n"
			"%ResourceLoader.load_threaded_request('label')\n"
			"$Parent/ResourceLoader.load_threaded_request('label')\n"
			"$\"Parent\"/ResourceLoader.load_threaded_request('label')\n"
			"$ResourceLoader.load_threaded_request('label')\n"
			"# ResourceLoader.load_threaded_request('label')").is_empty());
}

TEST_CASE("[RAH] Live dependencies follow literal project paths and unresolved UID fallbacks") {
	const String owner = "res://scripts/main.gd";
	const PackedStringArray refs = RAHReadSupport::source_literals(
			"extends 'base.gd'\n# load('ignored.gd')\nconst A = preload(\n    '../a.tres'\n)\n"
			"var b = load(&\"b.res\")\nvar c = load(path)\nvar d = ResourceLoader.load(\n    'd.res', 'Resource')\n");
	REQUIRE(refs.size() == 4);
	CHECK(RAHReadSupport::dependency_resource_path(refs[0], owner) == Variant("res://scripts/base.gd"));
	CHECK(RAHReadSupport::dependency_resource_path(refs[1], owner) == Variant("res://a.tres"));
	CHECK(RAHReadSupport::dependency_resource_path(refs[2], owner) == Variant("res://b.res"));
	CHECK(RAHReadSupport::dependency_resource_path(refs[3], owner) == Variant("res://d.res"));
	CHECK(!RAHReadSupport::check_source_literals("const A = preload(\n    'user://x.res'\n)", owner).is_empty());
	for (const String &suffix : { String(), String("\n") }) {
		const String source = "extends '../missing_base.gd'" + suffix;
		REQUIRE(RAHReadSupport::source_literals(source).size() == 1);
		CHECK(RAHReadSupport::check_source_literals(source, owner).is_empty());
	}
	CHECK(RAHReadSupport::check_source_literals("const A = preload(\n    '../missing.res'\n)", owner).is_empty());
	CHECK(!RAHReadSupport::check_source_literals("extends '../../outside.gd'", owner).is_empty());
	ResourceUID *uids = ResourceUID::get_singleton();
	const ResourceUID::ID id = uids->create_id();
	const String uid = uids->id_to_text(id);
	CHECK(RAHReadSupport::dependency_resource_path(uid + "::::leaf.tres", owner) == Variant("res://scripts/leaf.tres"));
	CHECK(RAHReadSupport::dependency_resource_path(uid + "::Texture2D::res://art.png", owner) == Variant("res://art.png"));
	CHECK(RAHReadSupport::dependency_resource_path(uid, owner).get_type() == Variant::NIL);
	CHECK(RAHReadSupport::dependency_resource_path(uid + "::::user://other.res", owner).get_type() == Variant::NIL);
	CHECK(RAHReadSupport::dependency_resource_path(uid + "::::res://.godot/private.res", owner).get_type() == Variant::NIL);
	uids->add_id(id, "res://moved.tres");
	CHECK(RAHReadSupport::dependency_resource_path(uid + "::::leaf.tres", owner) == Variant("res://moved.tres"));
	uids->remove_id(id);
}

TEST_CASE("[RAH] Value encoding keeps JSON primitives and recursively encodes containers") {
	CHECK(RAHReadSupport::encode(Variant()).get_type() == Variant::NIL);
	CHECK(RAHReadSupport::encode(true) == Variant(true));
	CHECK(RAHReadSupport::encode(int64_t(9007199254740991LL)) == Variant(int64_t(9007199254740991LL)));
	CHECK(RAHReadSupport::encode(1.5) == Variant(1.5));
	CHECK(RAHReadSupport::encode("text") == Variant("text"));
	CHECK(RAHReadSupport::encode(StringName("name")) == Variant("name"));
	Dictionary dict;
	dict[StringName("point")] = Vector2(100, 50);
	dict["items"] = Array{ 1, StringName("two"), false };
	const Dictionary encoded = RAHReadSupport::encode(dict);
	CHECK(Dictionary(encoded["point"])["type"] == Variant("Vector2"));
	CHECK(Dictionary(encoded["point"])["text"] == Variant("Vector2(100, 50)"));
	CHECK(encoded["items"] == Variant(Array{ 1, "two", false }));
	Array typed;
	typed.set_typed(Variant::INT, StringName(), Variant());
	typed.push_back(3);
	CHECK(RAHReadSupport::encode(typed) == Variant(Array{ 3 }));
}

TEST_CASE("[RAH] Mixed dictionary reads preserve object references and ordinary text values") {
	Ref<Resource> key;
	key.instantiate();
	RAHReadSupport::Encoder encoder;
	const Variant descriptor = encoder.encode(key);
	Dictionary mixed;
	mixed["label"] = 3;
	mixed[key] = 7;
	const Dictionary encoded = encoder.encode(mixed);
	CHECK(encoded["type"] == Variant("Dictionary"));
	CHECK(encoded["entries"] == Variant(Array{ Array{ "label", 3 }, Array{ descriptor, 7 } }));
	CHECK_FALSE(encoded.has("text"));
	Dictionary numeric;
	numeric[1] = Array{ key };
	Array expected;
	expected.push_back(Array{ 1, Array{ descriptor } });
	CHECK(Dictionary(encoder.encode(numeric))["entries"] == Variant(expected));
	numeric[1] = 2;
	CHECK(Dictionary(encoder.encode(numeric)).has("text"));
	mixed["large"] = String("x").repeat(4096);
	const Dictionary limited = encoder.encode(mixed);
	CHECK(limited["truncated"] == Variant(true));
	CHECK(int64_t(limited["size"]) > 4096);
	CHECK_FALSE(limited.has("entries"));
	mixed["cycle"] = mixed;
	CHECK(Dictionary(encoder.encode(mixed))["cycle"] == Variant(true));
	mixed.clear();
}

TEST_CASE("[RAH] Text values round trip and packed arrays enforce both size limits") {
	PackedStringArray tags;
	tags.push_back("fast");
	tags.push_back("small");
	const Dictionary encoded = RAHReadSupport::encode(tags);
	CHECK(encoded["text"] == Variant("PackedStringArray(\"fast\", \"small\")"));
	VariantParser::StreamString stream;
	stream.s = encoded["text"];
	Variant value;
	String error;
	int line;
	CHECK(VariantParser::parse(&stream, value, error, line) == OK);
	CHECK(value == Variant(tags));
	PackedByteArray bytes;
	bytes.resize(256);
	CHECK(Dictionary(RAHReadSupport::encode(bytes)).has("text"));
	bytes.resize(257);
	const Dictionary truncated = RAHReadSupport::encode(bytes);
	CHECK(truncated["type"] == Variant("PackedByteArray"));
	CHECK(int(truncated["size"]) == 257);
	CHECK(bool(truncated["truncated"]));
	CHECK_FALSE(truncated.has("text"));
	const Dictionary long_text = RAHReadSupport::encode(NodePath(String("x").repeat(4097)));
	CHECK(bool(long_text["truncated"]));
	CHECK(int(long_text["size"]) > 4096);
	Dictionary other_keys;
	other_keys[1] = "one";
	CHECK(Dictionary(RAHReadSupport::encode(other_keys))["type"] == Variant("Dictionary"));
}

TEST_CASE("[RAH] Nonfinite numbers and object values have explicit portable forms") {
	const Dictionary infinity = RAHReadSupport::encode(std::numeric_limits<double>::infinity());
	CHECK(infinity["type"] == Variant("float"));
	CHECK(infinity["text"] == Variant("inf"));
	CHECK(Dictionary(RAHReadSupport::encode(-std::numeric_limits<double>::infinity()))["text"] == Variant("-inf"));
	CHECK(Dictionary(RAHReadSupport::encode(std::numeric_limits<double>::quiet_NaN()))["text"] == Variant("nan"));
	Ref<Resource> resource;
	resource.instantiate();
	Dictionary encoded = RAHReadSupport::encode(resource);
	CHECK(encoded["type"] == Variant("Resource"));
	CHECK(encoded["class"] == Variant("Resource"));
	CHECK(encoded["path"].get_type() == Variant::NIL);
	resource->set_path("res://rah-unit.tres::Sub_1");
	encoded = RAHReadSupport::encode(resource);
	CHECK(encoded["path"] == Variant("res://rah-unit.tres::Sub_1"));
	Object object;
	encoded = RAHReadSupport::encode(&object);
	CHECK(encoded["type"] == Variant("Object"));
	CHECK(encoded["class"] == Variant("Object"));
	CHECK_FALSE(encoded.has("text"));
}

TEST_CASE("[RAH] Resource paths simplify without accepting traversal cache or absolute addresses") {
	RAHRegistry registry;
	String path;
	CHECK(RAHReadSupport::path("res://folder//./file.tres", path).is_empty());
	CHECK(path == "res://folder/file.tres");
	CHECK(RAHReadSupport::path("res://", path).is_empty());
	CHECK(path == "res://");
	for (const String &input : { String("res://../file"), String("res://folder/../file"), String("res://.godot/imported/file"), String("res://./.GODOT/file"), String("user://file"), String("relative.tres"), String("res://folder\\file"), String("res://file::"), String("res://file::id::extra"), String::chr('Z') + ":/external/file", String::chr('/') + "external/file" }) {
		const Dictionary result = RAHReadSupport::path(input, path);
		CHECK(RAHRegistry::is_error(result));
		CHECK(Dictionary(result["details"])["code"] == Variant("bad_path"));
		CHECK(path.is_empty());
	}
	CHECK(RAHReadSupport::path("res://file.tscn::Shape_1", path, true).is_empty());
	CHECK(path == "res://file.tscn::Shape_1");
	CHECK_FALSE(RAHReadSupport::path("res://file.tscn::../Shape", path, true).is_empty());
	CHECK_FALSE(RAHReadSupport::path("res://file.tscn::Shape", path).is_empty());
	CHECK(RAHReadSupport::resource_path("local://123").get_type() == Variant::NIL);
}

TEST_CASE("[RAH] Pagination preserves total and handles offsets beyond the end") {
	const Array values{ 1, 2, 3 };
	Dictionary page = RAHReadSupport::page(values, "items", 2, 0);
	CHECK(page["items"] == Variant(Array{ 1, 2 }));
	CHECK(int(page["total"]) == 3);
	CHECK(bool(page["truncated"]));
	page = RAHReadSupport::page(values, "items", 2, 3);
	CHECK(Array(page["items"]).is_empty());
	CHECK_FALSE(bool(page["truncated"]));
	page = RAHReadSupport::page(values, "items", 2, 100);
	CHECK(Array(page["items"]).is_empty());
	int integer;
	Dictionary args;
	args["limit"] = 1.5;
	CHECK_FALSE(RAHReadSupport::integer(args, "limit", 2, 1, 100, integer));
	args["limit"] = std::numeric_limits<double>::infinity();
	CHECK_FALSE(RAHReadSupport::integer(args, "limit", 2, 1, 100, integer));
}

TEST_CASE("[RAH] Diagnostic redaction preserves project addresses and public URLs") {
	CHECK(RAHReadSupport::safe_text("res://scripts/main.gd") == "res://scripts/main.gd");
	CHECK(RAHReadSupport::safe_text("https://example.org/reference") == "https://example.org/reference");
	const String external = String::chr('Z') + ":/external/file";
	CHECK_FALSE(RAHReadSupport::safe_text("Cannot open '" + external + "'.").contains(external));
	const String network = String::chr('\\') + "\\server\\share\\file";
	CHECK_FALSE(RAHReadSupport::safe_text(network).contains(network));
}

} // namespace TestRAHReadSupport
