/**************************************************************************/
/*  rah_editor_plugin.cpp                                                 */
/**************************************************************************/
/*  Redot Application Harness (RAH). MIT License. See LICENSE.            */
/**************************************************************************/

#include "rah_editor_plugin.h"

#include "rah_core_tools.h"
#include "rah_debug_capture.h"
#include "rah_game_tools.h"
#include "rah_registry.h"
#include "rah_replay.h"
#include "rah_scene_context.h"

#include "core/os/os.h"
#include "editor/editor_node.h"
#include "editor/file_system/editor_file_system.h"
#include "scene/main/scene_tree.h"

RAHEditorPlugin::RAHEditorPlugin() {
	RAHSceneContext::install();
	OS *os = OS::get_singleton();
	const String port_text = os->get_environment("RAH_PORT");
	token = os->get_environment("RAH_TOKEN");
	RAHCoreTools::session_id = os->get_environment("RAH_SESSION");
	// Game processes the sandbox starts must not inherit the token.
	os->unset_environment("RAH_TOKEN");
	// The launcher's replay editor serves no MCP client; it replays one request and exits.
	if (RAHReplay::requested()) {
		replay = memnew(RAHReplay);
		return;
	}
	if (port_text.is_empty() || token.is_empty()) {
		return;
	}
	port = port_text.to_int();
	active = port > 0 && port < 65536;
	if (!active) {
		ERR_PRINT("RAH: RAH_PORT is not a valid port.");
	}
}

RAHEditorPlugin::~RAHEditorPlugin() {
	if (replay) {
		memdelete(replay);
		replay = nullptr;
	}
}

bool RAHEditorPlugin::_is_editor_ready() const {
	EditorNode *en = EditorNode::get_singleton();
	EditorFileSystem *efs = EditorFileSystem::get_singleton();
	return en && en->is_editor_ready() && efs && !efs->doing_first_scan() && !efs->is_scanning() && !efs->is_importing();
}

void RAHEditorPlugin::_notification(int p_what) {
	switch (p_what) {
		case NOTIFICATION_ENTER_TREE: {
			// Owner cleanup also applies to direct registry use in a normal editor.
			set_process_internal(true);
			if (!active) {
				return;
			}
			if (mcp.start(port, token) != OK) {
				active = false;
				return;
			}
			print_verbose(vformat("RAH: sandbox listening on 127.0.0.1:%d.", port));
			if (RAHDebugCapture::get_singleton()) {
				RAHDebugCapture::get_singleton()->attach();
			}
			if (RAHGameTools::get_singleton()) {
				RAHGameTools::get_singleton()->attach();
			}
		} break;
		case NOTIFICATION_INTERNAL_PROCESS: {
			if (RAHRegistry::get_singleton()) { RAHRegistry::get_singleton()->poll_jobs(); }
			if (replay) {
				// Frame-driven; RAHReplay ignores the nested ticks a ProgressDialog causes.
				replay->tick(_is_editor_ready());
				if (replay->is_finished() && !exit_requested && is_inside_tree()) {
					exit_requested = true;
					set_process_internal(false);
					EditorNode::get_singleton()->exit_editor_with_code(replay->get_exit_code());
				}
				return;
			}
			if (!active) { return; }
			const bool ready = _is_editor_ready();
			RAHCoreTools::editor_ready = ready;
			if (ready && RAHRegistry::get_singleton() && OS::get_singleton()->get_ticks_msec() >= generated_check) {
				generated_check = OS::get_singleton()->get_ticks_msec() + 500;
				RAHRegistry::get_singleton()->refresh_generated_tools();
			}
			mcp.poll(ready);
			if (mcp.is_quit_requested() && is_inside_tree()) {
				set_process_internal(false);
				EditorNode::get_singleton()->exit_editor_with_code(0);
			}
		} break;
		case NOTIFICATION_EXIT_TREE: {
			if (RAHRegistry::get_singleton()) { RAHRegistry::get_singleton()->shutdown_jobs(); }
			mcp.stop();
		} break;
	}
}
