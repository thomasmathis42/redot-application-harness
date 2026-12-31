/**************************************************************************/
/*  rah_doc_tools.cpp                                                     */
/**************************************************************************/
/*  Redot Application Harness (RAH). MIT License. See LICENSE.            */
/**************************************************************************/

#include "rah_read_tools.h"

#include "rah_data.gen.h"
#include "rah_live.h"
#include "rah_read_support.h"

#include "core/io/json.h"
#include "core/io/resource_loader.h"
#include "core/object/script_language.h"
#include "core/variant/variant_parser.h"
#include "editor/doc/doc_data_compressed.gen.h"

using Read = RAHReadSupport;

namespace {

bool build_docs_loaded = false;

String embedded(const unsigned char *p_bytes, int p_size) {
	return String::utf8((const char *)p_bytes, p_size - 1);
}

Variant doc_default(const String &p_text, Read::Encoder &r_encoder) {
	if (p_text.is_empty()) {
		return Variant();
	}
	VariantParser::StreamString stream;
	stream.s = p_text;
	Variant value;
	String error;
	int line;
	return VariantParser::parse(&stream, value, error, line) == OK ? r_encoder.encode(value) : Variant(Read::safe_text(p_text));
}

String property_type(const PropertyInfo &p_property) {
	if (p_property.class_name != StringName()) {
		return String(p_property.class_name);
	}
	if (p_property.type == Variant::NIL) {
		return p_property.usage & PROPERTY_USAGE_NIL_IS_VARIANT ? "Variant" : "void";
	}
	return Variant::get_type_name(p_property.type);
}

const DocData::MethodDoc *method_doc(const Vector<DocData::MethodDoc> &p_methods, const String &p_name) {
	for (const DocData::MethodDoc &method : p_methods) {
		if (method.name == p_name) {
			return &method;
		}
	}
	return nullptr;
}

Array doc_arguments(const DocData::MethodDoc &p_method, Read::Encoder &r_encoder) {
	Array result;
	for (const DocData::ArgumentDoc &argument : p_method.arguments) {
		Dictionary arg;
		arg["name"] = argument.name;
		arg["type"] = argument.type;
		arg["default"] = doc_default(argument.default_value, r_encoder);
		result.push_back(arg);
	}
	return result;
}

Dictionary doc_method(const DocData::MethodDoc &p_method, Read::Encoder &r_encoder, bool p_signal = false) {
	Dictionary result;
	result["name"] = p_method.name;
	result["arguments"] = doc_arguments(p_method, r_encoder);
	result["description"] = Read::safe_text(p_method.description);
	if (!p_signal) {
		result["return_type"] = p_method.return_type;
		result["qualifiers"] = p_method.qualifiers;
	}
	return result;
}

bool selected(const Array &p_members, const String &p_name) {
	return p_members.is_empty() || p_members.has(p_name);
}

void append_documented_members(const DocData::ClassDoc &p_doc, const Array &p_members, Array &r_methods, Array &r_properties, Array &r_signals, Array &r_constants, HashSet<String> &r_seen, Read::Encoder &r_encoder) {
	for (const DocData::MethodDoc &method : p_doc.methods) {
		if (selected(p_members, method.name) && !r_seen.has("m:" + method.name)) {
			r_methods.push_back(doc_method(method, r_encoder));
			r_seen.insert("m:" + method.name);
		}
	}
	for (const DocData::PropertyDoc &property : p_doc.properties) {
		if (!selected(p_members, property.name) || r_seen.has("p:" + property.name)) {
			continue;
		}
		Dictionary item;
		item["name"] = property.name;
		item["type"] = property.type;
		item["default"] = doc_default(property.default_value, r_encoder);
		item["setter"] = property.setter;
		item["getter"] = property.getter;
		item["description"] = Read::safe_text(property.description);
		r_properties.push_back(item);
		r_seen.insert("p:" + property.name);
	}
	for (const DocData::MethodDoc &signal : p_doc.signals) {
		if (selected(p_members, signal.name) && !r_seen.has("s:" + signal.name)) {
			r_signals.push_back(doc_method(signal, r_encoder, true));
			r_seen.insert("s:" + signal.name);
		}
	}
	for (const DocData::ConstantDoc &constant : p_doc.constants) {
		if (!selected(p_members, constant.name) || r_seen.has("c:" + constant.name)) {
			continue;
		}
		Dictionary item;
		item["name"] = constant.name;
		item["value"] = doc_default(constant.value, r_encoder);
		item["enum"] = constant.enumeration;
		item["description"] = Read::safe_text(constant.description);
		r_constants.push_back(item);
		r_seen.insert("c:" + constant.name);
	}
}

} // namespace

void RAHReadTools::_load_docs() {
	if (docs_attempted) {
		return;
	}
	docs_attempted = true;
	// EditorHelp::get_doc_data() joins a private worker with no public readiness
	// query in this release. Read its immutable build input instead of waiting.
	docs_loaded = docs.load_compressed(_doc_data_compressed, _doc_data_compressed_size, _doc_data_uncompressed_size) == OK;
	build_docs_loaded = docs_loaded;
}

Dictionary RAHReadTools::docs_info() {
	Dictionary result;
	result["guide"] = rah_guide_hash;
	result["known_issues"] = rah_known_issues_hash;
	result["class_docs"] = build_docs_loaded ? "doc_data" : "classdb";
	return result;
}

Dictionary RAHReadTools::_class_docs(const Dictionary &p_args) {
	Read::Encoder encoder;
	if (p_args.has("class") == p_args.has("search") || (p_args.has("class") && p_args.has("limit"))) {
		return Read::error("bad_argument", "class_docs takes exactly one of class or search; limit is only valid with search");
	}
	_load_docs();
	PackedStringArray names;
	LocalVector<StringName> native_names;
	ClassDB::get_class_list(native_names);
	for (const StringName &name : native_names) {
		names.push_back(String(name));
	}
	// Live mode answers from the engine's built-in metadata only: a project's script classes are project code (M6C-D38).
	const bool live = RAHLive::in_live_call();
	if (!live) {
		LocalVector<StringName> script_names;
		ScriptServer::get_global_class_list(script_names);
		for (const StringName &name : script_names) {
			names.push_back(String(name));
		}
	}
	names.sort();
	if (p_args.has("search")) {
		int limit;
		if (!Read::integer(p_args, "limit", 50, 1, 1000, limit)) {
			return Read::error("bad_argument", "limit must be 1..1000");
		}
		Array matches;
		const String search = String(p_args["search"]).to_lower();
		for (const String &name : names) {
			if (name.to_lower().contains(search)) {
				matches.push_back(name);
			}
		}
		return Read::page(matches, "classes", limit, 0);
	}
	const String name = p_args["class"];
	const bool native = ClassDB::class_exists(name);
	const bool global = ScriptServer::is_global_class(name);
	if (live && global) {
		return RAHLive::project_code_blocked("class_docs", "the class is a project script class; live mode answers for built-in classes only");
	}
	if (!native && !global && !docs.class_list.has(name)) {
		Array suggestions;
		for (int i = 0; i < 5; i++) {
			String best;
			double score = 0;
			for (const String &candidate : names) {
				const double similarity = name.to_lower().similarity(candidate.to_lower());
				if (!suggestions.has(candidate) && similarity > score) {
					best = candidate;
					score = similarity;
				}
			}
			if (!best.is_empty()) {
				suggestions.push_back(best);
			}
		}
		Dictionary details;
		details["suggestions"] = suggestions;
		return Read::error("not_found", "class not found: " + name, details);
	}
	Dictionary result;
	result["class"] = name;
	result["brief"] = "";
	result["description"] = "";
	result["api"] = "core";
	result["source"] = "classdb";
	Array inherits;
	Array methods, properties, signals, constants;
	const Array members = p_args.get("members", Array());
	const bool inherited = p_args.get("include_inherited", false);
	HashSet<String> seen;
	if (global) {
		const String script_path = ScriptServer::get_global_class_path(name);
		result["script"] = Read::resource_path(script_path);
		result["base"] = String(ScriptServer::get_global_class_base(name));
		String base = ScriptServer::get_global_class_base(name);
		for (int i = 0; !base.is_empty() && i < 64; i++) {
			inherits.push_back(base);
			base = ScriptServer::is_global_class(base) ? String(ScriptServer::get_global_class_base(base)) : ClassDB::class_exists(base) ? String(ClassDB::get_parent_class(base)) : String();
		}
		Ref<Script> script_ref = ResourceLoader::load(script_path, "Script", ResourceFormatLoader::CACHE_MODE_REUSE);
		for (int i = 0; script_ref.is_valid() && i < 64; i++) {
			const Vector<DocData::ClassDoc> script_docs = script_ref->get_documentation();
			for (const DocData::ClassDoc &doc : script_docs) {
				if (doc.name == String(script_ref->get_global_name()) || doc.name == script_ref->get_doc_class_name()) {
					if (i == 0) {
						result["brief"] = Read::safe_text(doc.brief_description);
						result["description"] = Read::safe_text(doc.description);
						result["source"] = "doc_data";
					}
					append_documented_members(doc, members, methods, properties, signals, constants, seen, encoder);
					break;
				}
			}
			if (!inherited) {
				break;
			}
			script_ref = script_ref->get_base_script();
		}
		if (inherited) {
			for (const String &base_name : inherits) {
				const DocData::ClassDoc *doc = docs.class_list.getptr(base_name);
				if (doc) {
					append_documented_members(*doc, members, methods, properties, signals, constants, seen, encoder);
				}
			}
		}
	} else if (!native) {
		const DocData::ClassDoc &doc = docs.class_list[name];
		result["brief"] = Read::safe_text(doc.brief_description);
		result["description"] = Read::safe_text(doc.description);
		result["source"] = "doc_data";
		append_documented_members(doc, members, methods, properties, signals, constants, seen, encoder);
	} else {
		const ClassDB::APIType api = ClassDB::get_api_type(name);
		result["api"] = api == ClassDB::API_EDITOR ? "editor" : api == ClassDB::API_EXTENSION || api == ClassDB::API_EDITOR_EXTENSION ? "extension" : "core";
		for (StringName base = ClassDB::get_parent_class(name); base != StringName(); base = ClassDB::get_parent_class(base)) {
			inherits.push_back(String(base));
		}
		const DocData::ClassDoc *doc = docs.class_list.getptr(name);
		if (doc) {
			result["brief"] = Read::safe_text(doc->brief_description);
			result["description"] = Read::safe_text(doc->description);
			result["source"] = "doc_data";
		}
		PackedStringArray chain;
		chain.push_back(name);
		if (inherited) {
			for (const String &base : inherits) {
				chain.push_back(base);
			}
		}
		for (const String &owner : chain) {
			const DocData::ClassDoc *owner_doc = docs.class_list.getptr(owner);
			List<MethodInfo> method_list;
			ClassDB::get_method_list(owner, &method_list, true);
			for (const MethodInfo &method : method_list) {
				if (!selected(members, method.name) || seen.has("m:" + method.name)) {
					continue;
				}
				Dictionary item;
				item["name"] = method.name;
				item["return_type"] = property_type(method.return_val);
				const DocData::MethodDoc *description = owner_doc ? method_doc(owner_doc->methods, method.name) : nullptr;
				item["description"] = description ? Read::safe_text(description->description) : String();
				PackedStringArray qualifiers;
				if (method.flags & METHOD_FLAG_CONST) {
					qualifiers.push_back("const");
				}
				if (method.flags & METHOD_FLAG_STATIC) {
					qualifiers.push_back("static");
				}
				if (method.flags & METHOD_FLAG_VIRTUAL) {
					qualifiers.push_back("virtual");
				}
				if (method.flags & METHOD_FLAG_VARARG) {
					qualifiers.push_back("vararg");
				}
				item["qualifiers"] = String(" ").join(qualifiers);
				Array arguments;
				for (int i = 0; i < method.arguments.size(); i++) {
					Dictionary arg;
					arg["name"] = method.arguments[i].name;
					arg["type"] = property_type(method.arguments[i]);
					const int default_index = i - (method.arguments.size() - method.default_arguments.size());
					arg["default"] = default_index >= 0 ? encoder.encode(method.default_arguments[default_index]) : Variant();
					arguments.push_back(arg);
				}
				item["arguments"] = arguments;
				methods.push_back(item);
				seen.insert("m:" + method.name);
			}
			List<PropertyInfo> property_list;
			ClassDB::get_property_list(owner, &property_list, true);
			for (const PropertyInfo &property : property_list) {
				const String key = property.name;
				if (property.usage & (PROPERTY_USAGE_GROUP | PROPERTY_USAGE_SUBGROUP | PROPERTY_USAGE_CATEGORY) || !selected(members, key) || seen.has("p:" + key)) {
					continue;
				}
				Dictionary item;
				item["name"] = key;
				item["type"] = property_type(property);
				item["default"] = encoder.encode(ClassDB::class_get_default_property_value(name, property.name));
				item["setter"] = String(ClassDB::get_property_setter(owner, property.name));
				item["getter"] = String(ClassDB::get_property_getter(owner, property.name));
				item["description"] = "";
				if (owner_doc) {
					for (const DocData::PropertyDoc &prop : owner_doc->properties) {
						if (prop.name == key) {
							item["description"] = Read::safe_text(prop.description);
							break;
						}
					}
				}
				properties.push_back(item);
				seen.insert("p:" + key);
			}
			List<MethodInfo> signal_list;
			ClassDB::get_signal_list(owner, &signal_list, true);
			for (const MethodInfo &signal : signal_list) {
				if (!selected(members, signal.name) || seen.has("s:" + signal.name)) {
					continue;
				}
				const DocData::MethodDoc *description = owner_doc ? method_doc(owner_doc->signals, signal.name) : nullptr;
				DocData::MethodDoc converted;
				DocData::method_doc_from_methodinfo(converted, signal, description ? description->description : String());
				signals.push_back(doc_method(converted, encoder, true));
				seen.insert("s:" + signal.name);
			}
			List<String> constant_list;
			ClassDB::get_integer_constant_list(owner, &constant_list, true);
			for (const String &constant : constant_list) {
				if (!selected(members, constant) || seen.has("c:" + constant)) {
					continue;
				}
				Dictionary item;
				item["name"] = constant;
				item["value"] = ClassDB::get_integer_constant(owner, constant);
				item["enum"] = String(ClassDB::get_integer_constant_enum(owner, constant, true));
				item["description"] = "";
				if (owner_doc) {
					for (const DocData::ConstantDoc &value : owner_doc->constants) {
						if (value.name == constant) {
							item["description"] = Read::safe_text(value.description);
							break;
						}
					}
				}
				constants.push_back(item);
				seen.insert("c:" + constant);
			}
		}
	}
	result["inherits"] = inherits;
	result["methods"] = methods;
	result["properties"] = properties;
	result["signals"] = signals;
	result["constants"] = constants;
	return encoder.finish(result);
}

Dictionary RAHReadTools::_guide_section(const String &p_text, const String &p_section) {
	Array sections;
	String preamble;
	String selected_text;
	bool seen_heading = false;
	bool found = false;
	bool selecting = false;
	for (const String &line : p_text.split("\n")) {
		if (line.begins_with("## ")) {
			seen_heading = true;
			const String title = line.substr(3).strip_edges();
			sections.push_back(title);
			selecting = !p_section.is_empty() && title.nocasecmp_to(p_section) == 0;
			found = found || selecting;
		} else if (!seen_heading) {
			preamble += line + "\n";
		}
		if (selecting) {
			selected_text += line + "\n";
		}
	}
	Dictionary result;
	if (p_section.is_empty()) {
		if (sections.is_empty()) {
			result["text"] = p_text;
		} else {
			String toc = preamble.strip_edges(false, true);
			if (!toc.is_empty()) {
				toc += "\n\n";
			}
			toc += "## Sections\n";
			for (int i = 0; i < sections.size(); i++) {
				toc += "- " + String(sections[i]) + "\n";
			}
			toc += "\nCall guide with section set to one of these titles, or section=\"all\" for the full manual.\n";
			result["text"] = toc;
		}
		result["sections"] = sections;
		return result;
	}
	if (!found && p_section.nocasecmp_to("all") == 0) {
		result["text"] = p_text;
		result["sections"] = sections;
		return result;
	}
	if (!found) {
		Dictionary details;
		details["sections"] = sections;
		return Read::error("not_found", "guide section not found: " + p_section, details);
	}
	result["text"] = selected_text;
	result["sections"] = sections;
	return result;
}

Dictionary RAHReadTools::_guide(const Dictionary &p_args) {
	return _guide_section(embedded(rah_guide_data, sizeof(rah_guide_data)), p_args.get("section", ""));
}

Dictionary RAHReadTools::_issues(const String &p_text, const Dictionary &p_args) {
	Read::Encoder encoder;
	if (p_args.has("id") && p_args.has("search")) {
		return Read::error("bad_argument", "known_issues takes id or search, not both");
	}
	Ref<JSON> parser;
	parser.instantiate();
	if (parser->parse(p_text) != OK || parser->get_data().get_type() != Variant::DICTIONARY) {
		return Read::error("load_failed", "embedded known_issues data is not a JSON object");
	}
	const Dictionary data = parser->get_data();
	const Variant format = data.get("format", Variant());
	if ((format.get_type() != Variant::INT && format.get_type() != Variant::FLOAT) || double(format) != 1.0 || data.get("issues", Variant()).get_type() != Variant::ARRAY) {
		return Read::error("load_failed", "embedded known_issues data requires format 1 and an issues array");
	}
	Array issues;
	const String search = String(p_args.get("search", "")).to_lower();
	for (const Variant &value : Array(data["issues"])) {
		if (value.get_type() != Variant::DICTIONARY) {
			return Read::error("load_failed", "embedded known_issues entry is not an object");
		}
		const Dictionary issue = value;
		for (const char *key : { "id", "title", "area", "status", "symptom", "workaround" }) {
			if (issue.get(key, Variant()).get_type() != Variant::STRING) {
				return Read::error("load_failed", String("embedded known_issues entry requires string ") + key);
			}
		}
		if ((p_args.has("id") && issue["id"] != p_args["id"]) ||
				(!search.is_empty() && !(String(issue["title"]) + "\n" + String(issue["symptom"]) + "\n" + String(issue["workaround"])).to_lower().contains(search))) {
			continue;
		}
		issues.push_back(issue);
	}
	if (p_args.has("id") && issues.is_empty()) {
		return Read::error("not_found", "known_issues id not found: " + String(p_args["id"]));
	}
	Dictionary result;
	result["issues"] = encoder.encode(issues);
	result["total"] = issues.size();
	return encoder.finish(result);
}

Dictionary RAHReadTools::_known_issues(const Dictionary &p_args) {
	return _issues(embedded(rah_known_issues_data, sizeof(rah_known_issues_data)), p_args);
}
