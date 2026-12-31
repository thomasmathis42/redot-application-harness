/**************************************************************************/
/*  rah_read_support.h                                                    */
/**************************************************************************/
/*  Redot Application Harness (RAH). MIT License. See LICENSE.            */
/**************************************************************************/

#pragma once

#include "core/io/resource.h"
#include "core/templates/hash_set.h"
#include "core/variant/dictionary.h"
#include "core/variant/variant.h"

class RAHReadSupport {
	friend struct RAHReadSupportTestAccess;

	static Dictionary _path(const String &p_input, String &r_path, bool p_subresource, bool p_imported);
	static Dictionary _existing_path(const String &p_input, String &r_path, bool p_directory, bool p_subresource, bool p_imported);
	static String _dependency_path(const String &p_dependency, const String &p_from);
	static Dictionary _dependency_error(const String &p_dependency, const String &p_from);

public:
	class Encoder {
		friend struct RAHReadSupportTestAccess;
		HashSet<const void *> stack;
		int remaining = 20000;
		int cycles = 0;
		int objects = 0;
		bool truncated = false;
		Variant _encode(const Variant &p_value, int p_depth);

	public:
		Variant encode(const Variant &p_value) { return _encode(p_value, 0); }
		Dictionary finish(Dictionary p_result) const;
		void mark_truncated() { truncated = true; }
	};

	static Variant encode(const Variant &p_value) { return Encoder().encode(p_value); }
	static String safe_text(const String &p_text);
	static Variant resource_path(const String &p_path);
	static Variant dependency_resource_path(const String &p_dependency, const String &p_from);
	struct ScriptNames {
		HashSet<StringName> bases;
		HashSet<StringName> traits;
	};
	static PackedStringArray source_literals(const String &p_source, ScriptNames *r_names = nullptr, bool p_static_only = false);
	static Dictionary error(const String &p_code, const String &p_message, const Dictionary &p_details = Dictionary());
	// An empty result means success; existence is checked separately by each caller.
	static Dictionary path(const String &p_input, String &r_path, bool p_subresource = false);
	static Dictionary existing_path(const String &p_input, String &r_path, bool p_directory = false, bool p_subresource = false);
	static Array dependencies(const String &p_path);
	static Dictionary check_dependencies(const String &p_path);
	static HashMap<String, Ref<Resource>> embedded_resources(const Ref<Resource> &p_root, bool p_include_unregistered = false);
	static Ref<Resource> subresource(const Ref<Resource> &p_root, const String &p_address);
	static Dictionary check_source_literals(const String &p_source, const String &p_path);
	static Variant uid(const String &p_path);
	static Dictionary page(const Array &p_items, const String &p_key, int p_limit, int p_offset);
	static bool integer(const Dictionary &p_args, const String &p_key, int p_default, int p_min, int p_max, int &r_value);
};
