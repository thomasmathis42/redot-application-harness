/**************************************************************************/
/*  rah_editor_plugin.h                                                   */
/**************************************************************************/
/*  Redot Application Harness (RAH). MIT License. See LICENSE.            */
/**************************************************************************/

#pragma once

#include "rah_mcp_server.h"

class RAHReplay;

#include "editor/plugins/editor_plugin.h"

// Runs the sandbox's MCP server inside the editor. It is active only when the launcher
// started this editor (RAH_PORT and RAH_TOKEN are set); in a person's normal editor it
// does nothing. A replay editor (RAH_REPLAY_IO and RAH_REPLAY_ID set, no RAH_PORT) runs
// RAHReplay instead and exits when the replay is written.
class RAHEditorPlugin : public EditorPlugin {
	GDCLASS(RAHEditorPlugin, EditorPlugin);

	RAHMCPServer mcp;
	bool active = false;
	int port = 0;
	String token;
	uint64_t generated_check = 0;
	RAHReplay *replay = nullptr;
	bool exit_requested = false;

	bool _is_editor_ready() const;

protected:
	void _notification(int p_what);

public:
	virtual String get_plugin_name() const override { return "RAH"; }

	RAHEditorPlugin();
	~RAHEditorPlugin();
};
