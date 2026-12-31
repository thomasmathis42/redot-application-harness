/**************************************************************************/
/*  rah_core_tools.cpp                                                    */
/**************************************************************************/
/*  Redot Application Harness (RAH). MIT License. See LICENSE.            */
/**************************************************************************/

#include "rah_core_tools.h"

#include "rah_adapters.h"
#include "rah_build_info.gen.h"
#include "rah_live.h"
#include "rah_game_tools.h"
#include "rah_registry.h"
#include "rah_read_tools.h"

#include "core/config/engine.h"
#include "core/config/project_settings.h"
#include "core/os/os.h"
#include "editor/settings/editor_settings.h"
#include "servers/display/display_server.h"

Dictionary RAHCoreTools::_host_info(const Dictionary &p_args) {
	Dictionary info;
	info["server"] = "rah";
	info["rah_version"] = RAH_VERSION;
	info["build_id"] = RAH_MODULE_HASH;
	info["patch_series"] = RAH_PATCH_SERIES;
	// The live-mode API this build speaks (bridge /v1/live/*, sandbox live_status and live_call).
	info["live_api"] = 1;
	// The verified adapter format this build reads and writes (adapter.cfg [rah] api, recording rah_api).
	info["adapter_api"] = RAHAdapters::API;

	const Dictionary v = Engine::get_singleton()->get_version_info();
	Dictionary redot;
	redot["tag"] = RAH_REDOT_TAG;
	redot["version"] = v.get("string", "");
	redot["hash"] = v.get("hash", "");
	info["redot"] = redot;

	const bool headless = DisplayServer::get_singleton() && DisplayServer::get_singleton()->get_name() == "headless";
	info["mode"] = headless ? "data" : "gpu";
	info["pid"] = OS::get_singleton()->get_process_id();
	info["session"] = session_id;
	info["ready"] = editor_ready;
	info["docs"] = RAHReadTools::docs_info();
	if (RAHGameTools *games = RAHGameTools::get_singleton()) {
		const Array instances = games->instance_status();
		if (!instances.is_empty()) { info["game_instances"] = instances; }
	}

	Dictionary project;
	project["name"] = GLOBAL_GET("application/config/name");
	project["path"] = ProjectSettings::get_singleton()->get_resource_path();
	info["project"] = project;
	info["project_alias"] = project_alias;
	info["projects"] = projects;

	// Where this editor really reads and writes, so isolation can be checked (design, section 5).
	OS *os = OS::get_singleton();
	Dictionary paths;
	paths["user_data"] = os->get_user_data_dir();
	paths["config"] = os->get_config_path();
	paths["data"] = os->get_data_path();
	paths["cache"] = os->get_cache_path();
	paths["temp"] = os->get_temp_path();
	info["paths"] = paths;
	info["debugger_port"] = EditorSettings::get_singleton() ? int(EDITOR_GET("network/debug/remote_port")) : -1;

	RAHRegistry *reg = RAHRegistry::get_singleton();
	// Use the same unsaved-state and outstanding-job checks as project_switch.
	info["upgrade_ready"] = editor_ready && reg && !reg->has_deferred() && reg->check_project_switch().is_empty();
	info["tool_count"] = reg ? reg->get_tool_names().size() : 0;
	info["addons"] = reg ? reg->get_addon_groups() : Array();
	info["denied"] = reg ? reg->get_denied_capabilities() : PackedStringArray();
	return info;
}

Dictionary RAHCoreTools::_project_switch(const Dictionary &p_args) {
	if (String(p_args["project"]) == project_alias) {
		return _host_info(Dictionary());
	}
	const Dictionary blocked = RAHRegistry::get_singleton()->check_project_switch();
	if (!blocked.is_empty()) { return blocked; }
	// The launcher consumes this acknowledgement and substitutes the new editor's host_info.
	Dictionary result;
	result["project_alias"] = p_args["project"];
	return result;
}

Dictionary RAHCoreTools::_addons_enable(const Dictionary &p_args) {
	return RAHRegistry::get_singleton()->set_addons_enabled(p_args["addons"], true);
}

Dictionary RAHCoreTools::_addons_disable(const Dictionary &p_args) {
	return RAHRegistry::get_singleton()->set_addons_enabled(p_args["addons"], false);
}

Array RAHCoreTools::_addons_list(const Dictionary &p_args) {
	return RAHRegistry::get_singleton()->get_addon_groups();
}

Dictionary RAHCoreTools::_job_status(const Dictionary &p_args) { return RAHRegistry::get_singleton()->job_status(p_args); }
Array RAHCoreTools::_job_list(const Dictionary &p_args) { return RAHRegistry::get_singleton()->job_list(p_args); }
Variant RAHCoreTools::_job_result(const Dictionary &p_args) { return RAHRegistry::get_singleton()->job_result(p_args); }
Dictionary RAHCoreTools::_job_cancel(const Dictionary &p_args) { return RAHRegistry::get_singleton()->job_cancel(p_args); }

Dictionary RAHCoreTools::_manifest_draft(const Dictionary &p_args) { return RAHRegistry::get_singleton()->manifest_draft(p_args); }
Dictionary RAHCoreTools::_manifest_save(const Dictionary &p_args) { return RAHRegistry::get_singleton()->manifest_save(p_args); }
Dictionary RAHCoreTools::_manifest_pin(const Dictionary &p_args) { return RAHRegistry::get_singleton()->manifest_pin(p_args); }

namespace {
Dictionary adapters_unavailable() {
	Dictionary details;
	details["code"] = "unsupported";
	Dictionary error;
	error["__rah_error"] = true;
	error["message"] = "verified adapters are not available in this editor";
	error["details"] = details;
	return error;
}
} // namespace

Dictionary RAHCoreTools::_adapter_draft(const Dictionary &p_args) {
	RAHAdapters *adapters = RAHRegistry::get_singleton()->get_adapters();
	return adapters ? adapters->draft(p_args) : adapters_unavailable();
}

Dictionary RAHCoreTools::_adapter_record(const Dictionary &p_args) {
	RAHRegistry *registry = RAHRegistry::get_singleton();
	RAHAdapters *adapters = registry->get_adapters();
	return adapters ? adapters->record(p_args, registry->current_job()) : adapters_unavailable();
}

Dictionary RAHCoreTools::_adapter_save(const Dictionary &p_args) {
	RAHAdapters *adapters = RAHRegistry::get_singleton()->get_adapters();
	return adapters ? adapters->save(p_args) : adapters_unavailable();
}

Dictionary RAHCoreTools::_adapter_verify(const Dictionary &p_args) {
	RAHRegistry *registry = RAHRegistry::get_singleton();
	RAHAdapters *adapters = registry->get_adapters();
	return adapters ? adapters->verify(p_args, registry->current_job()) : adapters_unavailable();
}

void RAHCoreTools::register_tools(RAHRegistry *p_registry) {
	Dictionary d;
	d["name"] = "host_info";
	d["title"] = "Host information";
	d["description"] = "Describe this RAH sandbox: the Redot release and build, the RAH version and patch series, "
					   "build_id (module SHA-256), upgrade_ready (saved edits and collected jobs), mode, process id, session, readiness and project. "
					   "Call this first in every session, and again after rebuilding RAH to check you are not talking to an old build.";
	Dictionary schema;
	schema["type"] = "object";
	schema["properties"] = Dictionary();
	d["input_schema"] = schema;
	Dictionary ann;
	ann["readOnlyHint"] = true;
	ann["idempotentHint"] = true;
	ann["destructiveHint"] = false;
	ann["openWorldHint"] = false;
	d["annotations"] = ann;
	d["contexts"] = RAHLive::contexts("host_info");
	p_registry->register_core_tool(d, callable_mp(this, &RAHCoreTools::_host_info));
	// The tools below are sandbox bookkeeping; none runs in a person's editor (M6C-D43).
	d["contexts"] = Array{ "data", "gpu" };
	project_alias = OS::get_singleton()->get_environment("RAH_PROJECT_ALIAS");
	projects.clear();
	for (const String &alias : OS::get_singleton()->get_environment("RAH_PROJECTS").split(",", false)) {
		projects.push_back(alias);
	}
	if (!project_alias.is_empty() && projects.has(project_alias)) {
		Dictionary target;
		target["type"] = "string";
		target["enum"] = projects;
		Dictionary fields;
		fields["project"] = target;
		Dictionary input;
		input["type"] = "object";
		input["properties"] = fields;
		input["required"] = Array{ "project" };
		input["additionalProperties"] = false;
		Dictionary tool;
		tool["name"] = "project_switch";
		tool["title"] = "Switch sandbox project";
		tool["description"] = "Switch this connection to a trusted alias from host_info.projects and return the active host_info. Save edits and collect jobs first. Saved work stays in each project's session. Refresh tools after switching.";
		tool["contexts"] = d["contexts"];
		tool["input_schema"] = input;
		Dictionary hints;
		hints["readOnlyHint"] = false;
		hints["destructiveHint"] = true;
		hints["idempotentHint"] = true;
		hints["openWorldHint"] = true;
		tool["annotations"] = hints;
		p_registry->register_core_tool(tool, callable_mp(this, &RAHCoreTools::_project_switch));
		tool = tool.duplicate(true);
		target = target.duplicate();
		target.erase("enum");
		Dictionary create_fields;
		create_fields["project"] = target;
		input = input.duplicate();
		input["properties"] = create_fields;
		tool["input_schema"] = input;
		tool["name"] = "project_create";
		tool["title"] = "Create sandbox project";
		tool["description"] = "Create or resume a private blank project by alias in this session. Use lowercase letters, digits, dash or underscore, starting with a letter. Returns host_info. Refresh tools after switching.";
		p_registry->register_core_tool(tool, callable_mp(this, &RAHCoreTools::_project_switch));
	}
	d["name"] = "addons_list";
	d["title"] = "Add-on groups";
	d["description"] = "List add-on tool groups: id, tools, enabled, and generated tool names. Group state resets on sandbox restart.";
	p_registry->register_core_tool(d, callable_mp(this, &RAHCoreTools::_addons_list));

	d["name"] = "job_list";
	d["title"] = "Jobs";
	d["description"] = "List this sandbox session's running and finished jobs. Jobs are forgotten on sandbox restart.";
	p_registry->register_core_tool(d, callable_mp(this, &RAHCoreTools::_job_list));
	Dictionary job_field;
	job_field["type"] = "string";
	Dictionary job_properties;
	job_properties["job"] = job_field;
	Dictionary job_schema;
	job_schema["type"] = "object";
	job_schema["properties"] = job_properties;
	job_schema["required"] = Array{ "job" };
	job_schema["additionalProperties"] = false;
	d["input_schema"] = job_schema;
	d["name"] = "job_status";
	d["title"] = "Job status";
	d["description"] = "Read job, tool, state (running/done/failed/cancelled), progress, message and started/finished Unix seconds. finished is null while running. Unknown or pre-restart ids return not_found.";
	p_registry->register_core_tool(d, callable_mp(this, &RAHCoreTools::_job_status));
	d["name"] = "job_result";
	d["title"] = "Job result";
	d["description"] = "Read a finished job's tool result or error, including captured logs. Returns busy while running and not_found for unknown ids.";
	p_registry->register_core_tool(d, callable_mp(this, &RAHCoreTools::_job_result));
	d["name"] = "job_cancel";
	d["title"] = "Cancel job";
	d["description"] = "Request cooperative cancellation through the handler context. Optional force=true aborts and rolls back after the current synchronous segment returns. Verified GDScript await chains are severed; unverified continuations quarantine writes and game_run until completion, state destruction or sandbox restart. job_status reports the quarantine. Finished jobs are unchanged. Returns the job status.";
	Dictionary cancel_schema = job_schema.duplicate(true);
	Dictionary cancel_properties = cancel_schema["properties"];
	Dictionary force;
	force["type"] = "boolean";
	force["default"] = false;
	cancel_properties["force"] = force;
	d["input_schema"] = cancel_schema;
	p_registry->register_core_tool(d, callable_mp(this, &RAHCoreTools::_job_cancel));
	// Cancellation changes session state only; it never enters the write pipeline.
	d["input_schema"] = schema;

	Dictionary item;
	item["type"] = "string";
	Dictionary addons;
	addons["type"] = "array";
	addons["items"] = item;
	Dictionary properties;
	properties["addons"] = addons;
	schema["properties"] = properties;
	schema["required"] = Array{ "addons" };
	d["input_schema"] = schema;
	d["name"] = "addons_enable";
	d["title"] = "Enable add-on groups";
	d["description"] = "Show the named add-on groups in tools/list and allow calls to them for this session; sends tools/list_changed. Core tools are always visible.";
	p_registry->register_core_tool(d, callable_mp(this, &RAHCoreTools::_addons_enable));
	d["name"] = "addons_disable";
	d["title"] = "Disable add-on groups";
	d["description"] = "Hide the named add-on groups and refuse their calls with not_enabled; sends tools/list_changed. Core tools remain visible.";
	p_registry->register_core_tool(d, callable_mp(this, &RAHCoreTools::_addons_disable));
	Dictionary field;
	field["type"] = "string";
	Dictionary props;
	props["addon"] = field;
	Dictionary manifest_schema;
	manifest_schema["type"] = "object";
	manifest_schema["properties"] = props;
	manifest_schema["required"] = Array{ "addon" };
	manifest_schema["additionalProperties"] = false;
	Dictionary descriptor;
	descriptor["name"] = "addons_manifest_draft";
	descriptor["description"] = "Draft a manifest: framework, refusal and drift rules, coverage and a paged inventory of add-on classes and methods. Calls the method, not the add-on's button.";
	Dictionary paging;
	paging["type"] = "integer";
	props["limit"] = paging;
	props["offset"] = paging;
	descriptor["input_schema"] = manifest_schema.duplicate(true);
	descriptor["annotations"] = ann;
	p_registry->register_core_tool(descriptor, callable_mp(this, &RAHCoreTools::_manifest_draft));
	props.erase("limit");
	props.erase("offset");
	descriptor["name"] = "addons_manifest_pin";
	descriptor["description"] = "Explicitly pin valid entries in this add-on's active manifest (shipped first, otherwise overlay) to current signatures and description overrides; records plugin_version. Workspace write transaction.";
	descriptor["input_schema"] = manifest_schema.duplicate(true);
	Dictionary write_annotations;
	write_annotations["readOnlyHint"] = false;
	descriptor["annotations"] = write_annotations;
	p_registry->register_core_tool(descriptor, callable_mp(this, &RAHCoreTools::_manifest_pin));
	props["text"] = field;
	manifest_schema["required"] = Array{ "addon", "text" };
	descriptor["name"] = "addons_manifest_save";
	descriptor["description"] = "Validate a manifest and write accepted entries with pins and plugin_version to res://rah/addons/<id>/rah_tools.cfg in a transaction. Returns rejected reasons; writes nothing when none are valid. Refuses add-ons shipping a manifest.";
	descriptor["input_schema"] = manifest_schema;
	p_registry->register_core_tool(descriptor, callable_mp(this, &RAHCoreTools::_manifest_save));

	// M6D-D15: the four verified adapter tools, all sandbox-only ([data, gpu]).
	for (const Variant &item : RAHAdapters::tool_descriptors()) {
		const Dictionary adapter_tool = item;
		const String name = adapter_tool["name"];
		Callable handler;
		if (name == "addons_adapter_draft") {
			handler = callable_mp(this, &RAHCoreTools::_adapter_draft);
		} else if (name == "addons_adapter_record") {
			handler = callable_mp(this, &RAHCoreTools::_adapter_record);
		} else if (name == "addons_adapter_save") {
			handler = callable_mp(this, &RAHCoreTools::_adapter_save);
		} else {
			handler = callable_mp(this, &RAHCoreTools::_adapter_verify);
		}
		p_registry->register_core_tool(adapter_tool, handler);
	}

}
