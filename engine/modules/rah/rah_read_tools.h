/**************************************************************************/
/*  rah_read_tools.h                                                      */
/**************************************************************************/
/*  Redot Application Harness (RAH). MIT License. See LICENSE.            */
/**************************************************************************/

#pragma once

#include "core/object/object.h"
#include "editor/doc/doc_tools.h"

class RAHRegistry;

class RAHReadTools : public Object {
	GDCLASS(RAHReadTools, Object);
	friend struct RAHReadToolsTestAccess;

	DocTools docs;
	bool docs_loaded = false;
	bool docs_attempted = false;
	Dictionary _project_info(const Dictionary &p_args);
	Dictionary _settings_get(const Dictionary &p_args);
	Dictionary _class_docs(const Dictionary &p_args);
	Dictionary _file_list(const Dictionary &p_args);
	Dictionary _scene_read(const Dictionary &p_args);
	Dictionary _resource_read(const Dictionary &p_args);
	Dictionary _script_validate(const Dictionary &p_args);
	Dictionary _config_warnings(const Dictionary &p_args);
	Dictionary _log_read(const Dictionary &p_args);
	Dictionary _log_mark(const Dictionary &p_args);
	Dictionary _guide(const Dictionary &p_args);
	Dictionary _known_issues(const Dictionary &p_args);
	void _load_docs();
	static Dictionary _guide_section(const String &p_text, const String &p_section);
	static Dictionary _issues(const String &p_text, const Dictionary &p_args);

protected:
	static void _bind_methods() {}

public:
	static Dictionary docs_info();
	void register_tools(RAHRegistry *p_registry);
};
