/**************************************************************************/
/*  rah_action_bridge.h                                                   */
/**************************************************************************/
/*  Redot Application Harness (RAH). MIT License. See LICENSE.            */
/**************************************************************************/

#pragma once

#include "core/object/object_id.h"
#include "core/string/ustring.h"
#include "core/templates/hash_map.h"
#include "core/templates/hash_set.h"
#include "core/templates/vector.h"
#include "core/variant/array.h"
#include "core/variant/dictionary.h"
#include "core/variant/variant.h"

class Node;
class Window;

// The narrow action bridge of verified adapters (M6D-D2, D5, D6, D7, D14, D20): finds the controls an add-on put into
// the editor, names them with locators that survive a restart, and activates them through the stock public input and
// action paths. A plain class: nothing here is bound, so the extension API stays as it is.
//
// Ownership. A control belongs to add-on A (folder res://addons/<folder>) when, walking up from the control to the nearest
// ancestor that has a claim, the claim names A only: EditorPlugin's unbound provenance of the control
// (get_control_owner / get_inspector_control_owner, patch RAH-X20) or the tool menu item owner belongs to A; or the
// node has a script under the folder, an instanced scene file under the folder, or is an instance of an extension class
// loaded from the folder. A control claimed by two add-ons is refused (ambiguous_owner), and a stock control is refused
// (not_addon_control). Ownership is checked again on the resolved object every time a locator is used.
//
// Activation. Buttons receive InputEventAction("ui_accept") press and release through Control::gui_input; menus use
// PopupMenu::activate_item; text uses select-all, insert_text_at_caret and the text_changed / ui_text_submit paths; ranges
// use set_value. Nothing emits confirmed, pressed or file_selected itself: a dialog is answered by pressing its OK or Cancel
// button the same way.
//
// Errors are the module's usual {"__rah_error": true, "message", "details": {"code", ...}} dictionaries (see
// RAHReadSupport::error); is_error() tells them apart. A result without that key is a success.
class RAHActionBridge {
public:
	static bool is_error(const Dictionary &p_result) { return p_result.has("__rah_error"); }

	// ---- Ownership, roots and locators -------------------------------------------------------------------------

	// One owned root: the top control an add-on put into the editor, or the tool menu.
	struct Root {
		String id; // dock:<title>, bottom:<title>, main:<screen>, container:<slot>, inspector:<class> or tool_menu.
		String kind; // dock, bottom, main, container, inspector or tool_menu.
		String title;
		String cls;
		ObjectID object; // The root control (or the Tools menu's PopupMenu).
		String fingerprint; // Hash of the root's drivable structure (see root_fingerprint).
	};

	// A stable relative address of a node inside a root. path is "." for the root itself, else names separated by "/";
	// an auto-named node ("@Button@12") is written Class#n, n counting the auto-named siblings of that class before it.
	// For tool_menu the path is the item path in the menu ("Sub/Item") and class is PopupMenu.
	struct Locator {
		String root;
		String path;
		String cls;
		String text;
		bool has_text = false;
		Dictionary to_dictionary() const;
		// An empty result means success.
		static Dictionary from_dictionary(const Dictionary &p_value, Locator &r_locator);
	};

	// One node of an owned root a step can name.
	struct Entry {
		Locator locator;
		String drive; // press, menu, set, select, or empty when the node is only structure.
		ObjectID object;
		bool visible = false;
		bool disabled = false;
		String fingerprint;
		PackedStringArray items; // Menu, option and list items an adapter may name ("Sub/Item" for menus).
		Dictionary to_dictionary() const;
	};

	struct Discovery {
		String addon;
		String folder;
		Vector<Root> roots;
		Vector<Entry> controls; // Bounded inventory of every named node below the roots (and tool menu items).
		Array refused; // [{path, class, code: ambiguous_owner}]: controls two add-ons claim.
		bool truncated = false; // The inventory stopped at its bound.
		const Root *find_root(const String &p_id) const;
		// Paged view for addons_adapter_draft: {roots, controls (page), total, truncated, refused}.
		Dictionary to_dictionary(int p_limit, int p_offset) const;
	};

	// Walks the editor tree from the editor's base control and the Tools menu. p_folder is res://addons/<folder>.
	static Discovery discover(const String &p_addon, const String &p_folder);

	// Resolves a locator to its node and checks ownership on the resolved object, its class and its optional text. On
	// failure the result is ui_changed (up to five nearest r_candidates {locator, score}), not_addon_control or
	// ambiguous_owner. For a tool_menu locator r_node is the Tools menu's PopupMenu and the item path is checked by
	// execute_step. A Tools item the add-on claims together with another add-on, or whose label another custom item
	// carries too, is ambiguous_owner, also when it is the add-on's only Tools item and the discovery therefore lists no
	// tool_menu root (never ui_changed). r_node is a Control for every root except tool_menu and the windows below a root.
	static Dictionary resolve_locator(const String &p_addon, const String &p_folder, const Dictionary &p_locator, Node *&r_node, Array &r_candidates);

	// Checks the pinned fingerprints before anything is activated. p_ui_pins is
	// {"roots": {<root id>: fingerprint}, "controls": [{"locator": {...}, "fingerprint": "..."}]}. An empty result
	// means every pin matches; else ui_changed with the mismatches.
	static Dictionary verify_ui_pins(const String &p_addon, const String &p_folder, const Dictionary &p_ui_pins);

	static String control_fingerprint(Node *p_node);
	static String root_fingerprint(Node *p_root);

	// ---- Explicit editor state ---------------------------------------------------------------------------------

	// Whole-value @arg:<name> substitution (M6D-D14): a string that is exactly "@arg:<name>" becomes p_args[name];
	// "@arg:" inside a longer string is bad_argument (no interpolation). Recurses through arrays and dictionary values.
	static Variant substitute_args(const Variant &p_value, const Dictionary &p_args, Dictionary &r_error);

	// p_state: {"scenes": [res:// paths opened], "current": scene path made current, "selection": [node paths in the
	// current scene], "edit": {"node": path} or {"resource": res:// path}, "main_screen": "2D", "files": [res:// paths
	// selected in the FileSystem dock]}. p_args substitutes @arg: tokens first. Opening scenes goes through
	// RAHWriteTools::open_scene, so a scene that cannot load fails the same way as everywhere else.
	static Dictionary apply_editor_state(const Dictionary &p_state, const Dictionary &p_args);
	// Brings the root's dock tab or bottom panel tab to the front.
	static Dictionary bring_to_front(const String &p_addon, const String &p_folder, const String &p_root_id);
	// The current UI as a Dictionary restore_ui_state understands (current scene, selection, main screen, front tabs).
	static Dictionary snapshot_ui_state();
	// Best effort: puts that state back. Returns the parts it could not restore.
	static Array restore_ui_state(const Dictionary &p_snapshot);

	// ---- Dialogs ------------------------------------------------------------------------------------------------

	// Watches the windows one step opens. Taken before the activation: it records the visible Window ids, follows
	// SceneTree::node_added and polls the tracked windows every frame (call poll() once per frame).
	//
	// A handler is {"class": "FileDialog", "title"?: "...", "text_contains"?: "...", "owner": "addon" | "stock_picker",
	// "max"?: 1, "button"?: "ok" | "cancel" | <button text>, "path"?: "res://..." | "user://...", "fields"?: [{"path":
	// node path inside the dialog, "value": ...}]}. A dialog no handler matches is never confirmed: it is closed (close
	// request, close_requested, hide) and the session fails with unknown_dialog. A native FileDialog fails with native_dialog.
	// owner "stock_picker" matches only an unclaimed FileDialog or EditorFileDialog. A field path is relative, never "/..."
	// or "..", and must resolve to a node inside the dialog; a text field of a file dialog takes only a res:// or user://
	// path or a bare file name. Windows are held by object ID and looked up again after every callback.
	class DialogSession {
		struct Impl;
		Impl *impl = nullptr;
		DialogSession(const DialogSession &) = delete;
		DialogSession &operator=(const DialogSession &) = delete;

	public:
		DialogSession(const String &p_addon, const String &p_folder, const Array &p_handlers);
		~DialogSession();
		// Looks at the windows that became visible since the last poll and answers or refuses them. The result is
		// empty while all is well; once a dialog failed it is that error every time.
		Dictionary poll();
		// The final check of a step: polls once more, then fails with window_left_open for a step-opened window that
		// is still visible (after hiding it) and undo_action_open for an editor history with an open action.
		Dictionary finish();
		// After a failure: closes (close request, close_requested, hide) every dialog-like window that became visible
		// during the session and is still visible. Returns [{class, title}] of the windows it closed.
		Array close_opened();
		// True while a window the session has not answered is visible (the step is not idle).
		bool has_unanswered() const;
		// [{class, title, text, handler (index or -1)}] in the order the dialogs appeared (text redacted, <= 512).
		Array dialogs_seen() const;
		// The first failure, or empty.
		Dictionary failure() const;
	};

	// ---- Steps --------------------------------------------------------------------------------------------------

	// Frame state of one step. execute_step starts it; step_tick advances it once per frame until it returns true.
	struct StepState {
		String action;
		bool pending = false;
		int frame = 0;
		int wait_frames = 0; // For wait with frames.
		bool until_idle = true;
		int idle_streak = 0;
		int timeout_frames = 600;
		double timeout_s = 0; // 0 = no wall-clock budget.
		uint64_t started_msec = 0;
		Dictionary details; // What the activation reported; merged into the final result.
	};

	// A step: {"action": "press" | "menu" | "set" | "select" | "wait", "target": locator, "item": "Sub/Item" | index (menu),
	// "value": ... (set), "index" or "text" (select), "frames": n | "until": "idle" (wait), "timeout_frames"?, "timeout_s"?}.
	// Starts the step: resolves and checks the target, then activates it once through the stock path. The step is
	// complete only when step_tick returns true. An error here means nothing was activated or the activation was refused.
	// The target and every control the step touches are held by object ID and looked up again after each call that runs
	// the add-on's callbacks: a target freed while its panel was brought to the front is ui_changed (reason
	// target_freed), a field or list freed before its value or selection was delivered is control_freed, and a control
	// its own activation callback freed is a success.
	static Dictionary execute_step(const String &p_addon, const String &p_folder, const Dictionary &p_step, DialogSession &p_session, StepState &r_state);
	// One frame later. Returns true when the step is complete (r_result is the success details or the error: a dialog
	// failure, timeout, window_left_open or undo_action_open). A step is complete when its wait ended, or the editor was
	// idle for three consecutive frames: no unanswered window, no scanning or importing, no pending deferral.
	static bool step_tick(DialogSession &p_session, StepState &r_state, Dictionary &r_result);

	// The caller (RAH's registry) tells the bridge whether a deferred completion of its own is still pending.
	typedef bool (*PendingProbe)();
	static void set_pending_probe(PendingProbe p_probe);

	// Windows only: closes the OS message boxes (#32770, owned by the thread that built the watchdog) that stay open
	// longer than the timeout, e.g. OS.alert blocking the main loop during a step. Elsewhere it does nothing.
	class ModalWatchdog {
		struct Impl;
		Impl *impl = nullptr;
		ModalWatchdog(const ModalWatchdog &) = delete;
		ModalWatchdog &operator=(const ModalWatchdog &) = delete;

	public:
		explicit ModalWatchdog(int p_timeout_msec = 5000);
		~ModalWatchdog();
		// How many message boxes the watchdog closed.
		int closed() const;
	};

	// The class of every control and window a handler may name, for tests.
	static String drive_kind(Node *p_node);

	// Dialog handler rules, shared by the session and the recording validation. A field path is relative to its dialog:
	// not empty, not "/...", no "..", no "\\", no ":" property subpath and no @arg: token.
	static bool dialog_field_path_valid(const String &p_path);
	// What a text field of a FileDialog or EditorFileDialog may receive: res:// or user:// without ".." or a host path, or
	// a bare file name (no "/", "\\", ":" or "..").
	static bool file_dialog_value_valid(const Variant &p_value);
	// owner "stock_picker": an unclaimed FileDialog or EditorFileDialog, nothing else.
	static bool stock_picker_matches(Window *p_window);
};
