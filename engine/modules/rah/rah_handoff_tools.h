/**************************************************************************/
/*  Redot Application Harness (RAH). MIT License. See LICENSE.            */
/**************************************************************************/

#pragma once
#include "core/object/class_db.h"
#include "core/variant/dictionary.h"

class RAHRegistry;
class RAHHandoffTools : public Object {
	GDCLASS(RAHHandoffTools, Object);
	friend struct RAHHandoffToolsTestAccess;
	friend class RAHLiveTools; // live_status and live_call reuse discovery, the proof check and the HTTP client.
	static bool _excluded(const String &p_path);
	static Error _scan(const String &p_directory, Dictionary &r_files);
	static Array _diff(const Dictionary &p_origin, const Dictionary &p_current);
	static Dictionary _settings(const String &p_text);
	static Array _settings_diff(const String &p_before, const String &p_after);
	static Array _select_settings(const Array &p_changes, const Dictionary &p_keys, Array &r_skipped);
	static Array _case_refusals(const Dictionary &p_origin, const Dictionary &p_current, const Array &p_changes);
	static bool _proof(const String &p_token, const String &p_nonce, const Variant &p_proof);
	static Dictionary _hello(const Dictionary &p_bridge);
	static Dictionary _stage_chunk(const String &p_id, const Dictionary &p_change, int64_t p_size, int64_t p_offset, const Vector<uint8_t> &p_bytes);
	static bool _stage(const Dictionary &p_bridge, const Dictionary &p_request);
	static Dictionary _reconcile(const String &p_id, const Dictionary &p_list, bool p_idle = false, bool p_expired = false);
	static Dictionary _reconcile_pending(const Dictionary &p_pending, const Dictionary &p_list, const Dictionary &p_hello, double p_now);
	static bool _revert_origin(const Dictionary &p_entry, Dictionary &r_origin);
	static bool _record_revert(Dictionary &r_result, const Dictionary &p_entry);
	static Dictionary _read_json(const String &p_path);
	static Error _write_json(const String &p_path, const Dictionary &p_value);
	static bool _clear_pending();
	static bool _record_result(Dictionary &r_result, const Dictionary &p_entry);
	static String _text_diff(const String &p_path, const String &p_before, const String &p_after, int &r_budget, bool &r_truncated);
	static bool _compatible(const Dictionary &p_local, const Dictionary &p_remote, Array &r_warnings);
	static Dictionary _http(const Dictionary &p_bridge, const String &p_endpoint, const Dictionary &p_body, bool p_authenticated = true, bool *r_sent = nullptr, int *r_code = nullptr, bool p_full_precision = false);
	static Dictionary _prepare(Dictionary &r_current);
	Dictionary _handoff_prepare(const Dictionary &p_args);
	Dictionary _handoff_apply(const Dictionary &p_args);
	Dictionary _handoff_revert(const Dictionary &p_args);
	Dictionary _handoff_status(const Dictionary &p_args);
protected:
	static void _bind_methods() {}
public:
	static Error record_setting_key(const String &p_key) { return record_setting_keys(Array{ p_key }); }
	static Error record_setting_keys(const Array &p_keys);
	static bool valid_setting_value(const String &p_key, const Variant &p_value);
	static bool valid_setting_text(const String &p_text, bool p_project_file = false);
	void register_tools(RAHRegistry *p_registry);
};
