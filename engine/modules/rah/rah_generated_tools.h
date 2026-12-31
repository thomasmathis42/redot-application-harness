/**************************************************************************/
/*  rah_generated_tools.h                                                 */
/**************************************************************************/
/*  Redot Application Harness (RAH). MIT License. See LICENSE.            */
/**************************************************************************/

#pragma once

#include "core/io/config_file.h"
#include "core/templates/hash_set.h"
#include "core/object/script_language.h"
#include "editor/doc/doc_tools.h"

class RAHRegistry;

class RAHGeneratedTools : public Object {
	friend struct RAHGeneratedToolsTestAccess;
	struct Entry {
		String addon;
		String class_name;
		String object;
		MethodInfo method;
		Ref<Script> script;
		bool compiled_method = false;
		Array findings;
		Array warnings;
	};
	RAHRegistry *registry;
	HashMap<String, Entry> entries;
	HashMap<String, String> fingerprints;
	// Sources of entries that failed validation, so restoring a method revalidates.
	HashMap<String, Vector<String>> failed_sources;
	HashMap<String, Dictionary> states;
	HashMap<String, String> folders;
	HashMap<String, String> versions;
	HashMap<String, String> stale_tools;
	struct Observation {
		String addon;
		String reason;
	};
	// Keep call evidence until finish even if dispatch removes its registration.
	HashMap<String, Observation> observations;
	HashSet<String> loaded;
	HashSet<String> noticed;
	HashSet<String> recommended;
	Array pending_notices;
	DocTools docs;
	bool docs_loaded = false;
	bool refreshing = false;
	static Dictionary _argument_schema(const PropertyInfo &p_argument);
	static String _schema(const MethodInfo &p_method, Dictionary &r_schema);
	static bool _matches(Object *p_object, const Entry &p_entry);
	static Dictionary _resource(const String &p_address, Ref<Resource> &r_resource);
	static Dictionary _argument(const PropertyInfo &p_info, Variant &r_value);
	String _description(const Entry &p_entry);
	String _prepare(const String &p_addon, const String &p_key, const Ref<ConfigFile> &p_config, Entry &r_entry, Dictionary &r_descriptor, bool p_repin = false);
	String _generate(const String &p_addon, const String &p_key, const Ref<ConfigFile> &p_config);
	static String _sync_script(Ref<Script> &r_script);
	static String _pin(const Entry &p_entry, const Ref<ConfigFile> &p_config, const String &p_section);
	static Array _rescan(const Ref<Script> &p_script, const String &p_method, const String &p_folder);
	static Array _scan_warnings(const Array &p_findings, const Dictionary &p_descriptor);
	Object *_target(const Entry &p_entry) const;
	Dictionary _save(const String &p_addon, const Ref<ConfigFile> &p_config, bool p_shipped);
	Array _recommend(const String &p_name, const String &p_addon, const String &p_reason);
	Dictionary _invoke(const Dictionary &p_arguments, const String &p_name);
	void _remove(const String &p_addon);

public:
	explicit RAHGeneratedTools(RAHRegistry *p_registry) : registry(p_registry) {}
	void refresh();
	void forget(const String &p_addon);
	// Removes one generated tool now (a button-route adapter took its name).
	void drop(const String &p_name);
	// The next refresh generates this add-on's entries again (an adapter started or stopped replacing one).
	void invalidate(const String &p_addon) { fingerprints.erase(p_addon); }
	Dictionary state(const String &p_addon) const;
	Array take_notices();
	void restore_notices(const Array &p_notices) { pending_notices.append_array(p_notices); }
	Dictionary draft(const Dictionary &p_args);
	Dictionary save(const Dictionary &p_args);
	Dictionary pin(const Dictionary &p_args);
	void finish(const String &p_name, Variant &r_result, Dictionary &r_output);
	bool stale_call(const String &p_name, Dictionary &r_output);
};
