/**************************************************************************/
/*  Redot Application Harness (RAH). MIT License. See LICENSE.            */
/**************************************************************************/

#pragma once

#include "rah_registry.h"

// Exists only for an instrumented game. Reuse descriptor/schema validation, but
// never the editor dispatch, transactions, groups or jobs.
class RAHGameRegistry : public Object {
	GDCLASS(RAHGameRegistry, Object);
	RAHRegistry registry{ RAHRegistry::TestOnly{} };

protected:
	static void _bind_methods();

public:
	Error register_game_tool(const Dictionary &p_descriptor, const Callable &p_handler);
	Dictionary make_error(const String &p_message, const Dictionary &p_details = Dictionary()) const;
	PackedStringArray get_tool_names() const { return registry.get_tool_names(); }
	Dictionary validate_call(const String &p_name, const Dictionary &p_args) const;
	// Returns exactly one of result/error for the timeline row.
	Dictionary call_tool(const String &p_name, const Dictionary &p_args);
};
