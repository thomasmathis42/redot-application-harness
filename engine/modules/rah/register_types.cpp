/**************************************************************************/
/*  register_types.cpp                                                    */
/**************************************************************************/
/*  Redot Application Harness (RAH). MIT License. See LICENSE.            */
/**************************************************************************/

#include "register_types.h"

#include "rah_adapters.h"
#include "rah_animation_tools.h"
#include "rah_art_tools.h"
#include "rah_core_tools.h"
#include "rah_call_context.h"
#include "rah_export_tools.h"
#include "rah_file_tools.h"
#include "rah_game_tools.h"
#include "rah_game_registry.h"
#include "rah_handoff_tools.h"
#include "rah_live.h"
#include "rah_live_tools.h"
#include "rah_node_tools.h"
#include "rah_tile_tools.h"
#include "rah_debug_capture.h"
#include "rah_editor_plugin.h"
#include "rah_log_capture.h"
#include "rah_registry.h"
#include "rah_read_tools.h"
#include "rah_write_tools.h"

#include "core/config/engine.h"
#include "core/debugger/engine_debugger.h"
#include "core/debugger/remote_debugger_peer.h"
#include "core/io/image.h"
#include "core/object/class_db.h"
#include "core/os/os.h"
#include "editor/plugins/editor_plugin.h"

static RAHAnimationTools *rah_animation_tools = nullptr;
static RAHArtTools *rah_art_tools = nullptr;
static RAHTileTools *rah_tile_tools = nullptr;
static RAHExportTools *rah_export_tools = nullptr;
static RAHFileTools *rah_file_tools = nullptr;
static RAHGameTools *rah_game_tools = nullptr;
static RAHHandoffTools *rah_handoff_tools = nullptr;
static RAHNodeTools *rah_node_tools = nullptr;
static RAHDebugCapture *rah_debug_capture = nullptr;
static RAHRegistry *rah_registry = nullptr;
static RAHCoreTools *rah_core_tools = nullptr;
static RAHReadTools *rah_read_tools = nullptr;
static RAHWriteTools *rah_write_tools = nullptr;

// Keep the engine's debugger-dependent script checks without an editor or socket.
class RAHOfflinePeer final : public RemoteDebuggerPeer {
public:
	bool is_peer_connected() override { return true; }
	int get_max_message_size() const override { return 1 << 24; }
	bool has_message() override { return false; }
	Error put_message(const Array &) override { return OK; }
	Array get_message() override { return Array(); }
	void close() override {}
	void poll() override {}
	bool can_block() const override { return false; }
};

void initialize_rah_module(ModuleInitializationLevel p_level) {
	if (p_level == MODULE_INITIALIZATION_LEVEL_CORE) {
		EngineDebugger::register_uri_handler("rah-offline://", [](const String &) -> RemoteDebuggerPeer * { return memnew(RAHOfflinePeer); });
		return;
	}
	if (p_level == MODULE_INITIALIZATION_LEVEL_SERVERS) {
		RAHGameAudio::prepare_driver();
		return;
	}
	if (p_level == MODULE_INITIALIZATION_LEVEL_SCENE) {
		GDREGISTER_INTERNAL_CLASS(RAHGame);
		GDREGISTER_ABSTRACT_CLASS(RAHGameRegistry);
		// --main-loop is instantiated through the public ClassDB path.
		GDREGISTER_CLASS(RAHGameTree);
		return;
	}
	if (p_level != MODULE_INITIALIZATION_LEVEL_EDITOR) {
		return;
	}
	// Classes are registered in every editor-binary process, so the extension API dump lists
	// them. They do nothing until used.
	GDREGISTER_ABSTRACT_CLASS(RAHRegistry);
	GDREGISTER_CLASS(RAHCallContext);
	GDREGISTER_INTERNAL_CLASS(RAHCoreTools);
	GDREGISTER_INTERNAL_CLASS(RAHHandoffTools);
	GDREGISTER_INTERNAL_CLASS(RAHReadTools);
	GDREGISTER_INTERNAL_CLASS(RAHWriteTools);
	GDREGISTER_INTERNAL_CLASS(RAHNodeTools);
	GDREGISTER_INTERNAL_CLASS(RAHFileTools);
	GDREGISTER_INTERNAL_CLASS(RAHAnimationTools);
	GDREGISTER_INTERNAL_CLASS(RAHArtTools);
	GDREGISTER_INTERNAL_CLASS(RAHTileTools);
	GDREGISTER_INTERNAL_CLASS(RAHDebugCapture);
	GDREGISTER_INTERNAL_CLASS(RAHEditorPlugin);
	GDREGISTER_INTERNAL_CLASS(RAHGameTools);
	GDREGISTER_INTERNAL_CLASS(RAHExportTools);
	GDREGISTER_INTERNAL_CLASS(RAHGameDebuggerPlugin);

	// Game processes run on the editor binary too. RAH stays inert there (design, section 11).
	if (!Engine::get_singleton()->is_editor_hint() || Engine::get_singleton()->is_project_manager_hint()) {
		return;
	}

	// Match the cold verifier's CPU encoders before the first sandbox import.
	// Leave the project's compression settings and the player's renderer alone.
	if (!OS::get_singleton()->get_environment("RAH_SESSION").is_empty()) {
		Image::_image_compress_bc_rd_func = nullptr;
		Image::_image_compress_bptc_rd_func = nullptr;
	}

	// The capture logger is owned by the OS logger from here on; it is never deleted by RAH.
	OS::get_singleton()->add_logger(RAHLogCapture::create_singleton());

	rah_registry = memnew(RAHRegistry);
	Engine::get_singleton()->add_singleton(Engine::Singleton("RAHRegistry", rah_registry));

	rah_handoff_tools = memnew(RAHHandoffTools);
	rah_handoff_tools->register_tools(rah_registry);
	RAHLiveTools::register_tools(rah_registry);
	rah_core_tools = memnew(RAHCoreTools);
	rah_core_tools->register_tools(rah_registry);
	rah_read_tools = memnew(RAHReadTools);
	rah_read_tools->register_tools(rah_registry);
	rah_write_tools = memnew(RAHWriteTools);
	rah_write_tools->register_tools(rah_registry);
	rah_registry->set_write_pipeline(rah_write_tools);
	rah_node_tools = memnew(RAHNodeTools);
	rah_node_tools->register_tools(rah_registry);
	rah_file_tools = memnew(RAHFileTools);
	rah_file_tools->register_tools(rah_registry);
	rah_animation_tools = memnew(RAHAnimationTools);
	rah_animation_tools->register_tools(rah_registry);
	rah_art_tools = memnew(RAHArtTools);
	rah_art_tools->register_tools(rah_registry);
	rah_tile_tools = memnew(RAHTileTools);
	rah_tile_tools->register_tools(rah_registry);
	rah_debug_capture = memnew(RAHDebugCapture);
	rah_debug_capture->register_tools(rah_registry);
	rah_game_tools = memnew(RAHGameTools);
	rah_game_tools->register_tools(rah_registry);
	rah_export_tools = memnew(RAHExportTools);
	rah_export_tools->register_tools(rah_registry);

	EditorPlugins::add_by_type<RAHEditorPlugin>();
}

void uninitialize_rah_module(ModuleInitializationLevel p_level) {
	if (p_level != MODULE_INITIALIZATION_LEVEL_EDITOR) {
		return;
	}
	// The live observer is connected to the editor's undo manager; it is the first thing to let go.
	RAHLive::unobserve();
	// Verified adapters cancel their replay requests and drop their native tools before the tool owners go.
	if (rah_registry) {
		rah_registry->shutdown_adapters();
	}
	if (rah_export_tools) {
		memdelete(rah_export_tools);
		rah_export_tools = nullptr;
	}
	if (rah_game_tools) {
		memdelete(rah_game_tools);
		rah_game_tools = nullptr;
	}
	if (rah_registry) {
		Engine::get_singleton()->remove_singleton("RAHRegistry");
		memdelete(rah_registry);
		rah_registry = nullptr;
	}
	if (rah_handoff_tools) {
		memdelete(rah_handoff_tools);
		rah_handoff_tools = nullptr;
	}
	if (rah_core_tools) {
		memdelete(rah_core_tools);
		rah_core_tools = nullptr;
	}
	if (rah_write_tools) {
		memdelete(rah_write_tools);
		rah_write_tools = nullptr;
	}
	if (rah_node_tools) {
		memdelete(rah_node_tools);
		rah_node_tools = nullptr;
	}
	if (rah_file_tools) {
		memdelete(rah_file_tools);
		rah_file_tools = nullptr;
	}
	if (rah_animation_tools) {
		memdelete(rah_animation_tools);
		rah_animation_tools = nullptr;
	}
	if (rah_tile_tools) {
		memdelete(rah_tile_tools);
		rah_tile_tools = nullptr;
	}
	if (rah_art_tools) {
		memdelete(rah_art_tools);
		rah_art_tools = nullptr;
	}
	if (rah_debug_capture) {
		memdelete(rah_debug_capture);
		rah_debug_capture = nullptr;
	}
	RAHLogCapture::shutdown();
	if (rah_read_tools) {
		memdelete(rah_read_tools);
		rah_read_tools = nullptr;
	}
}
