/**************************************************************************/
/*  rah_live_tools.h                                                      */
/**************************************************************************/
/*  Redot Application Harness (RAH). MIT License. See LICENSE.            */
/**************************************************************************/

#pragma once

#include "core/variant/dictionary.h"
#include "core/variant/variant.h"

class RAHRegistry;

// live_status and live_call (M6C-D37, D44, D45): a sandbox agent's way into the person's editor. The tools
// find the editor's bridge the way the handoff tools do, check that it speaks live mode and the same RAH
// build, and forward one call to /v1/live/status or /v1/live/call. They keep no state and open no workspace
// transaction. A plain class: nothing here is bound, so the extension API stays as it is.
class RAHLiveTools {
	friend struct RAHLiveToolsTestAccess;

	// Empty when the discovered bridge can run live calls, else {code, reason, message, detail?}.
	static Dictionary _support(const Dictionary &p_hello, const Dictionary &p_version);
	// The version fields every POST to the bridge carries (Redot version information, live API, RAH build).
	static Dictionary _versions(const Dictionary &p_version);
	// An answer {ok: false, error, details} from the bridge as the tool error it stands for.
	static Dictionary _bridge_error(const Dictionary &p_reply, const String &p_call_id);
	// A support problem as the tool error live_call returns.
	static Dictionary _unsupported(const Dictionary &p_problem);
	// The tool result or error for the bridge's answer to /v1/live/call: p_sent is true once the request left,
	// p_code the HTTP status when a response came (0 when none).
	static Variant _outcome(const Dictionary &p_reply, bool p_sent, int p_code, const String &p_call_id, const String &p_tool);
	// A bridge reply stripped of discovery credentials, every text made path-safe.
	static Variant _public(const Variant &p_value, int p_depth = 0);
	static bool _call_id(const Variant &p_value);
	static Dictionary _live_status(const Dictionary &p_args);
	static Dictionary _live_call(const Dictionary &p_args);

public:
	static constexpr int MAX_BODY_BYTES = 256 * 1024;
	static void register_tools(RAHRegistry *p_registry);
};
