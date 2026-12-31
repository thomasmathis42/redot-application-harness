/**************************************************************************/
/*  register_types.cpp                                                    */
/**************************************************************************/
/*  Redot Application Harness (RAH) reference build.                      */
/*  MIT License. See LICENSE.                                             */
/**************************************************************************/

#include "register_types.h"

#include "rah_reference_driver.h"

#include "core/config/engine.h"
#include "core/object/class_db.h"
#include "core/os/os.h"
#include "editor/plugins/editor_plugin.h"

void initialize_rah_reference_module(ModuleInitializationLevel p_level) {
	if (p_level != MODULE_INITIALIZATION_LEVEL_EDITOR) {
		return;
	}
	GDREGISTER_INTERNAL_CLASS(RAHReferenceDriver);

	// The driver exists only when a step file is named. Without it the reference binary is a
	// stock editor (plus three friend declarations) and never touches the UI.
	if (!Engine::get_singleton()->is_editor_hint() || Engine::get_singleton()->is_project_manager_hint()) {
		return;
	}
	if (OS::get_singleton()->get_environment(RAHReferenceDriver::ENV_STEPS).is_empty()) {
		return;
	}
	EditorPlugins::add_by_type<RAHReferenceDriver>();
}

void uninitialize_rah_reference_module(ModuleInitializationLevel p_level) {
}
