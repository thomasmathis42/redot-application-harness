/**************************************************************************/
/*  rah_invariant_checker.h                                               */
/**************************************************************************/
/*  Redot Application Harness (RAH). MIT License. See LICENSE.            */
/**************************************************************************/

#pragma once

#include "core/variant/dictionary.h"
#include "core/error/error_macros.h"
#include "core/os/mutex.h"

class Node;
class SceneState;

class RAHInvariantChecker {
	friend struct RAHInvariantCheckerTestAccess;
	friend class RAHNodeTools;
	friend class RAHWriteTools;
	class LoadErrors {
		ErrorHandlerList handler;
		Mutex mutex;
		Array errors;
		static void capture(void *p_self, const char *, const char *, int, const char *p_error, const char *p_message, bool, ErrorHandlerType p_type);

	public:
		LoadErrors();
		~LoadErrors();
		Array get_errors();
	};
	static Array _scene_state(const Ref<SceneState> &p_state, Node *p_instance);
	static String _stable_text(const String &p_text);

public:
	static bool is_resource(const String &p_path);
	static bool is_resource_file(const String &p_path, bool p_has_baseline = false);
	static bool tracks_dependencies(const String &p_path);
	static Dictionary check(const Array &p_paths, const Dictionary &p_copies = Dictionary());
	static Dictionary new_violations(const Dictionary &p_report, const Dictionary &p_baseline);
	static Array ownership(Node *p_root);
	static Array warnings(const String &p_path, const String &p_original = String());
	static Array dependents(const Dictionary &p_manifest, const Array &p_changes, bool &r_capped, int p_limit = 500);
};
