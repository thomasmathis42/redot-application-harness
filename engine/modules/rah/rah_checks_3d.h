/**************************************************************************/
/*  Redot Application Harness (RAH). MIT License. See LICENSE.            */
/**************************************************************************/

#pragma once

#include "core/variant/variant.h"

struct RAHGamePlan;

// Run after exit in the editor, using only the evidence returned to the caller.
struct RAHChecks3D {
	static Dictionary report(const RAHGamePlan &p_plan, const Dictionary &p_result);

	static void movement(const Dictionary &p_check, const Array &p_rows, Array &r_findings);
	static void camera(const Dictionary &p_check, const Array &p_rows, Array &r_findings);
	static void pursuit(const Dictionary &p_check, const Array &p_motion, const Array &p_physics, const Array &p_probes, Array &r_findings);

	static bool number(const Variant &p_value);
	static bool vector(const Variant &p_value, Vector3 &r_vector);
	static Dictionary object(const Dictionary &p_row, const String &p_node);
	static void add(Array &r_findings, const String &p_code, const String &p_node, int p_frame, const String &p_message, bool p_incomplete = false);
};
