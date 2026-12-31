/**************************************************************************/
/*  rah_core_tools.h                                                      */
/**************************************************************************/
/*  Redot Application Harness (RAH). MIT License. See LICENSE.            */
/**************************************************************************/

#pragma once

#include "core/object/class_db.h"

class RAHRegistry;

// RAH's own tools, registered through the same registry add-ons use.
class RAHCoreTools : public Object {
	GDCLASS(RAHCoreTools, Object);

	Dictionary _addons_enable(const Dictionary &p_args);
	Dictionary _addons_disable(const Dictionary &p_args);
	Array _addons_list(const Dictionary &p_args);
	Dictionary _manifest_draft(const Dictionary &p_args);
	Dictionary _manifest_save(const Dictionary &p_args);
	Dictionary _manifest_pin(const Dictionary &p_args);
	Dictionary _job_status(const Dictionary &p_args);
	Array _job_list(const Dictionary &p_args);
	Variant _job_result(const Dictionary &p_args);
	Dictionary _job_cancel(const Dictionary &p_args);
	Dictionary _host_info(const Dictionary &p_args);
	Dictionary _project_switch(const Dictionary &p_args);
	String project_alias;
	Array projects;
	// Verified adapters (M6D-D15); the work is RAHAdapters', reached through the registry.
	Dictionary _adapter_draft(const Dictionary &p_args);
	Dictionary _adapter_record(const Dictionary &p_args);
	Dictionary _adapter_save(const Dictionary &p_args);
	Dictionary _adapter_verify(const Dictionary &p_args);

protected:
	static void _bind_methods() {}

public:
	// Set by the editor plugin: whether the editor has finished starting, scanning and importing.
	static inline bool editor_ready = false;
	static inline String session_id;

	void register_tools(RAHRegistry *p_registry);
};
