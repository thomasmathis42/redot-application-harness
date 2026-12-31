/**************************************************************************/
/*  rah_write_tools.h                                                     */
/**************************************************************************/
/*  Redot Application Harness (RAH). MIT License. See LICENSE.            */
/**************************************************************************/

#pragma once

#include "rah_transaction_store.h"
#include "core/io/resource.h"
#include "core/object/object.h"
#include "core/templates/hash_map.h"
#include "core/templates/hash_set.h"
#include "core/templates/vector.h"

class RAHRegistry;
class Node;
class Script;

class RAHWriteTools : public Object {
	GDCLASS(RAHWriteTools, Object);
	friend struct RAHWriteToolsTestAccess;
	friend struct RAHLiveTestAccess;
	friend class RAHTileTools;

public:
	// An open scene tab as a call found it. The editor's history id never changes while the tab is open, so it
	// identifies the scene even after a file operation has moved it to another path.
	struct SceneTab {
		int history_id = 0;
		String path;
		bool unsaved = false;
	};

private:
	RAHTransactionStore store;
	bool store_ready = false;
	bool writing = false;
	Dictionary before;
	Dictionary settings_before;
	static Dictionary _prepare_setting(const String &p_key, Variant &r_value, bool p_create);
	Dictionary _settings_set_many(const Dictionary &p_args);
	Dictionary _scene_build(const Dictionary &p_args);
	Dictionary _resource_create_many(const Dictionary &p_args);
	static Dictionary _node_values(Node *p_node, const Dictionary &p_properties, const String &p_path, Dictionary &r_values, HashSet<String> &r_refresh);
	Dictionary invariant_baseline;
	Dictionary ownership_baseline;
	Error _capture_invariant_baseline();
	void _rekey_baselines(const Dictionary &p_renames);
	Array _new_ownership(const String &p_path, Node *p_root) const;
	Vector<SceneTab> tabs_before;
	// A new scene or resource action can discard the only redo reference
	// to a file whose undo has not yet been saved.
	HashSet<Ref<Resource>> pending_owners;
	// Undo can retain an old external object as the value of a property.
	// Track its identity without keeping the displaced instance alive.
	HashMap<ObjectID, String> displaced_resources;
	static bool _compatible_replacement(const Ref<Resource> &p_previous, const Ref<Resource> &p_current, const HashSet<String> &p_restored = {});
	Error _replace_external(const Ref<Resource> &p_previous, const Ref<Resource> &p_current, const String &p_path, bool p_save);
	bool _repair_history_links(Object *p_target);
	struct SceneSaveState {
		HashSet<String> files;
		HashSet<int> histories;
		ObjectID resource_action;
		uint64_t resource_version = 0;
		bool resource_was_clean = false;
		void capture(int p_scene);
		void restore(RAHWriteTools *p_pipeline = nullptr) const;
	};
	SceneSaveState pending_save;
	Dictionary move_hints; // Old to new file paths of the call that is finishing, for finding moved or reloaded tabs.
	HashSet<String> injected;
	Array reverts;
	struct SourceReload {
		HashSet<String> owners;
		HashSet<String> discarded;
		HashMap<StringName, String> traits;

		void collect_traits(const String &p_path, const String &p_source);
		bool uses_source(const Object *p_object, const HashSet<String> &p_changed) const;
		Vector<String> script_order(const HashSet<String> &p_scripts, const HashSet<String> &p_preserve, Array &r_stale) const;
	};
	SourceReload source_reload;
	Dictionary _ensure_store();
	Dictionary _scene_open(const Dictionary &p_args);
	Dictionary _scene_list_open(const Dictionary &p_args);
	Dictionary _scene_save(const Dictionary &p_args);
	Dictionary _scene_close(const Dictionary &p_args);
	Dictionary _settings_set(const Dictionary &p_args);
	Dictionary _node_set_property(const Dictionary &p_args);
	Dictionary _node_set_properties(const Dictionary &p_args);
	Dictionary _scene_create(const Dictionary &p_args);
	Dictionary _save_source(const String &p_path, const Dictionary &p_args, const PackedByteArray &p_bytes);
	Dictionary _script_write(const Dictionary &p_args);
	Dictionary _shader_write(const Dictionary &p_args);
	Dictionary _asset_import(const Dictionary &p_args);
	Dictionary _asset_import_chunk(const Dictionary &p_args);
	// One ephemeral in-memory chunked upload per editor; never persisted or logged.
	struct ChunkUpload {
		bool active = false;
		String path;
		String sha256;
		int64_t total = 0;
		PackedByteArray bytes;
	};
	ChunkUpload upload;
	Dictionary _export_preset_create(const Dictionary &p_args);
	Dictionary _node_get_property(const Dictionary &p_args);
	Dictionary _property_list(const Dictionary &p_args);
	Dictionary _resource_set_property(const Dictionary &p_args);
	Dictionary _resource_create(const Dictionary &p_args);
	Dictionary _import_set_options(const Dictionary &p_args);
	void _register_resource_tools(RAHRegistry *p_registry);
	static Dictionary _resource(const String &p_input, const String &p_sub, String &r_path, Ref<Resource> &r_base, Ref<Resource> &r_resource);
	static Dictionary _new_resource(const String &p_class, const Dictionary &p_properties, const String &p_owner, Ref<Resource> &r_resource, int p_depth = 0);
	static Dictionary _decode_property(const PropertyInfo &p_info, Variant &r_value, const String &p_owner, int p_depth = 0);
	Dictionary _editor_history(const Dictionary &p_args);
	Dictionary _editor_undo(const Dictionary &p_args);
	Dictionary _editor_redo(const Dictionary &p_args);
	Dictionary _history_step(const Dictionary &p_args, bool p_redo);
	// Only an isolated, persisted global action can move the shared save point.
	struct ResourceCheckpoint {
		Ref<Resource> target;
		uint64_t version = 0;
		bool clean = false;
		bool target_was_clean = false;
		HashMap<ObjectID, uint32_t> dirty;

		void begin(const Ref<Resource> &p_target);
		void saved(bool p_undo = false);
		Dictionary persist(const Ref<Resource> &p_owner, const String &p_path, bool p_save, bool p_undo = false);
	};
	Dictionary _check_invariants(const Dictionary &p_args);
	Dictionary _transaction_list(const Dictionary &p_args);
	Dictionary _transaction_revert(const Dictionary &p_args);
	Dictionary _test_corrupt(const Dictionary &p_args);
	Dictionary _test_write(const Dictionary &p_args);
	Dictionary _test_inject(const Dictionary &p_args);
	static Dictionary _node(const Dictionary &p_args, int p_index, Node *&r_node);
	static Dictionary _property_value(const String &p_property, Variant::Type p_type, Variant &r_value, bool p_node_property = true);
	static bool _editable(Node *p_root, Node *p_node);
	static bool _affected(const String &p_scene, const Array &p_changes);
	Dictionary _prepare_reload(const Array &p_changes, bool p_discard = false);
	static Array _reload_targets(const Vector<SceneTab> &p_open, const Array &p_changes, const Vector<SceneTab> &p_recorded, const Dictionary &p_moves, Array &r_stale);
	static Vector<SceneTab> _open_tabs();
	static int _find_tab(const SceneTab &p_recorded, const Vector<SceneTab> &p_recorded_all, const Vector<SceneTab> &p_open, const Dictionary &p_moves);
	static void _restore_tab_paths(const Vector<SceneTab> &p_recorded, const Dictionary &p_moves);
	static Error _settle(const Array &p_changes, bool p_restore_imports = false, const Dictionary &p_moved = Dictionary(), bool p_dock_updated = false, const String &p_new_asset = String(), bool p_dock_copy = false);
	Error _remove_copy_backup(const String &p_sidecar, const Dictionary &p_copied, Dictionary &r_after);
	Dictionary _rollback(const Array &p_changes, const Dictionary &p_failure);
	Error _restore(const Array &p_changes);
	static Dictionary _open(const String &p_input, String &r_path, int &r_index);
	static Dictionary _save(const String &p_path, int p_index);
	Dictionary _reload(const Array &p_changes, const SourceReload &p_sources, const Vector<SceneTab> &p_recorded = Vector<SceneTab>(), const Dictionary &p_moves = Dictionary(), bool p_discard = false);

protected:
	static void _bind_methods() {}

public:
	static Ref<Script> prepare_attachment(const Ref<Script> &p_script);
	static Dictionary open_scene(const String &p_input, String &r_path, int &r_index) { return _open(p_input, r_path, r_index); }
	static Dictionary save_scene(const String &p_path, int p_index) { return _save(p_path, p_index); }
	Dictionary begin(const String &p_tool);
	// Drops the cached size and time stamps of paths (and their .import and .uid sidecars) that a call is about
	// to replace, so the next scan hashes their bytes instead of trusting a stamp the new file may share.
	void forget_paths(const Vector<String> &p_paths, const Vector<String> &p_folders = Vector<String>());
	// Test-only one-shot failure points armed by rah_test_inject (RAH_TEST_TOOLS=1); each is consumed once.
	bool take_injection(const String &p_point);
	Variant finish(const String &p_tool, const Dictionary &p_arguments, const Variant &p_result);
	void register_tools(RAHRegistry *p_registry);
};
