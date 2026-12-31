/**************************************************************************/
/*  rah_live.h                                                            */
/**************************************************************************/
/*  Redot Application Harness (RAH). MIT License. See LICENSE.            */
/**************************************************************************/

#pragma once

#include "core/io/resource.h"
#include "core/object/object_id.h"
#include "core/templates/hash_map.h"
#include "core/templates/hash_set.h"
#include "core/variant/callable.h"
#include "core/variant/dictionary.h"
#include "core/variant/variant.h"

class Node;
class RAHRegistry;
class Resource;
class SceneState;

// Live mode (M6C-D37..D43): the policy and post-call guard for tool calls in a person's own
// editor. A plain class: nothing here is bound, so the extension API stays as it is.
//
// A live call may edit only the scene tab that is open and current, as exactly one
// EditorUndoRedoManager action, and never saves. RAHRegistry::call_tool hands every call in a
// person's editor to RAHLive::call, which refuses what live mode does not run, checks that
// the editor is idle, runs the handler, and takes the edit back if any rule was broken.
//
// Live mode also never runs project code and never loads from disk (M6C-D38): it refuses a scene that holds a
// @tool script, a value that would load or instantiate an object, and the tools that open scripts, instance
// scenes or load files. The flag RAHLive::in_live_call() stays set for the whole call, rollback included.
class RAHLive {
	friend struct RAHLiveTestAccess;

public:
	enum Kind {
		REFUSED, // Not a live tool; reason says why.
		READ, // Changes nothing.
		WRITE, // One scene action on the current scene, never saved.
		HISTORY, // editor_undo / editor_redo: one step of a live action on the current scene.
	};

	struct Policy {
		Kind kind = REFUSED;
		String reason; // not_live, files, addon, save or project_code, for a refused tool.
		// The argument that names the scene the call edits ("scene" or "path"); empty when the call names none.
		String scene_key;
		// True when the tool reads or edits objects of the current scene, so a @tool script in that scene refuses it.
		bool scene_objects = false;
	};

	// One undo history as a call found it.
	struct HistoryState {
		bool exists = false;
		uint64_t version = 0;
		int undo = 0;
		int redo = 0;
		bool operator==(const HistoryState &p_other) const { return exists == p_other.exists && version == p_other.version && undo == p_other.undo && redo == p_other.redo; }
	};

	// The tool's live policy. p_core is false for add-on, generated and compiled tools.
	static Policy policy(const String &p_tool, bool p_core = true);
	// The contexts a core tool declares: data and gpu, plus live exactly when live mode runs it.
	static Array contexts(const String &p_tool);
	// Every core tool live mode runs, sorted.
	static PackedStringArray allowed_tools();
	// True while a live call runs, from the first check to the last rollback step. Every path that writes a file or
	// loads from disk refuses to run then.
	static bool in_live_call();
	// An edit_failed / disk_write error when a live call is running, else empty. Call it before writing a file.
	static Dictionary disk_write_blocked();
	// An unsupported / object_value error when a live call is running, else empty. Call it before a value would load or
	// instantiate an object (a resource path, a new resource, or text that builds an object).
	static Dictionary object_value_blocked();
	// The unsupported / external_resource error for a resource that is not built into an open scene.
	static Dictionary external_blocked(const String &p_address);
	// An unsupported / project_code error when a live call is running and the object runs a @tool script, else empty.
	static Dictionary scripted_blocked(Object *p_object);
	// An unsupported / not_cached error when a live call is running and the resource is not already loaded, else empty.
	static Dictionary uncached_blocked(const String &p_path);
	// An unsupported / not_cached error unless the resource is already in the editor's resource cache; the cached resource is
	// found by ResourceCache::get_ref, never by a load. Only while a live call is running (empty, and no resource, otherwise).
	static Dictionary cached_resource(const String &p_path, Ref<Resource> &r_resource);
	// Direct dependencies of a resource from already-indexed or cached metadata (EditorFileSystem and a cached SceneState),
	// never calling ResourceLoader::get_dependencies.
	static Array indexed_dependencies(const String &p_path, const Ref<SceneState> &p_state = Ref<SceneState>());
	// An unsupported / project_code error stating why a tool answers nothing about this in live mode (always; callers check
	// in_live_call()).
	static Dictionary project_code_blocked(const String &p_tool, const String &p_reason);
	// An unsupported / project_code error when a live call is running and the node, or any node below it, is an instance of
	// another scene (copying one asks the resource loader for the scene file), else empty.
	static Dictionary instance_blocked(Node *p_node);
	// An unsupported / object_value error when a live call is running and the path is not an imported image.
	static Dictionary texture_blocked(const String &p_path);
	// The built-in resource of a scene that has this address (res://scene.tscn::Id), found among the scene's own objects.
	// Never a load: a resource only the disk copy has is not_found. An unsupported error when the scene holds a @tool script.
	static Dictionary scene_resource(Node *p_root, const String &p_address, Ref<Resource> &r_resource);
	// True when a text would build an object if it were parsed as a Variant.
	static bool text_builds_object(const String &p_text);
	// An unsupported / project_code error when the scene holds a @tool script (on a node or in a resource it stores).
	static Dictionary project_code_in(Node *p_root);

	// Person edits (M6C-D42): live mode steps only the actions it made. Any history or version change outside a live call
	// is the person's (a new action, a merge into a live action, an undo or redo, a replaced redo branch), so every
	// live action stops being undoable by live mode. Connected on the first live call; undone at editor shutdown.
	static void observe();
	static void unobserve();
	static int person_epoch() { return epoch; }

	// What a scene history did during a call, from its own numbers: "" (nothing changed, or exactly one new action),
	// "merged" (commits were announced but the history did not move: the edit joined an earlier action) or
	// "multiple_actions". A tool may group several editor actions into one, so the announcements are only counted
	// to tell a merge from no action.
	static String classify_commit(const HistoryState &p_before, const HistoryState &p_after, int p_commits);
	// The same for editor_undo / editor_redo: "" for no change or exactly one step, else "multiple_actions".
	static String classify_step(const HistoryState &p_before, const HistoryState &p_after, bool p_redo);

	// History and save announcements are counted only while a call runs (connected by the call itself).
	static void note_commit() { commits++; }
	static void note_history_commit(int p_history_id) { touched_histories.insert(p_history_id); }
	static void note_save() { saves++; }

	// Runs one tool call under the live policy. p_out holds the call envelope started by call_tool.
	static Dictionary call(RAHRegistry *p_registry, const String &p_name, const Dictionary &p_arguments, bool p_core, const Callable &p_handler, const Dictionary &p_descriptor, const Dictionary &p_output_schema, Dictionary p_out);

private:
	struct Snapshot;
	static bool active;
	static int commits; // history_changed announcements, counted while a call runs.
	static HashSet<int> touched_histories; // Per-history version_changed announcements, counted while a call runs.
	static int saves; // scene_saved and resource_saved announcements, counted while a call runs.
	// history id -> version -> time stamp of every action a live call committed and no person edit has touched since.
	static HashMap<int, HashMap<uint64_t, double>> owned;
	static int epoch; // Counts the person edits seen outside live calls.
	static ObjectID observed; // The undo manager the observer is connected to.
	// Test-only seam (RAHLiveTestAccess): lets call-level unit tests exercise the post-guard without EditorNode.
	static bool test_track;
	static HistoryState test_before_state;
	static bool test_before_unsaved;

	static void _person_changed();
	static void _own(int p_history, uint64_t p_version, double p_stamp);
	static bool _owns(int p_history, uint64_t p_version, double p_stamp);
	static Dictionary _redo_blocked(int p_scene_history);
#ifdef WINDOWS_ENABLED
	static String _windows_sha256(const String &p_path);
#endif
	static String _file_stamp(const String &p_path);
	static bool _files_changed(const HashMap<String, String> &p_before);
	static String _named_script_path(const StringName &p_name, bool p_base);
	static HashMap<String, String> _watched(const String &p_scene, const Dictionary &p_args);
	static void _collect_paths(const Variant &p_value, HashSet<String> &r_paths, int p_depth, int &r_budget);
	static Dictionary _scope(const String &p_scene, String &r_path, int &r_index);
	static Dictionary _prepare(const String &p_tool, const Policy &p_policy, const Dictionary &p_descriptor, Dictionary &r_args, int &r_index);
	static Dictionary _busy();
	static Dictionary _owned_step(int p_index, bool p_redo);
	static HistoryState _state(int p_history);
	static bool _restore(int p_history, const HistoryState &p_before, bool p_before_unsaved, bool p_discard_redo);
	// True when a history, put back as far as a rollback can, is what a call found: undo count, redo count, version.
	static bool _restored(const HistoryState &p_before, const HistoryState &p_now);
	static void _restore_selection(const Snapshot &p_snapshot);
};
