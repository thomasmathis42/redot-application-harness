/**************************************************************************/
/*  rah_action_bridge.cpp                                                 */
/**************************************************************************/
/*  Redot Application Harness (RAH). MIT License. See LICENSE.            */
/**************************************************************************/

#include "rah_action_bridge.h"

#include "rah_read_support.h"
#include "rah_side_effects.h"
#include "rah_write_tools.h"

#include "core/extension/gdextension_manager.h"
#include "core/input/input_event.h"
#include "core/io/json.h"
#include "core/io/resource_loader.h"
#include "core/object/class_db.h"
#include "core/object/script_language.h"
#include "core/os/os.h"
#include "core/os/thread.h"
#include "core/templates/safe_refcount.h"
#include "editor/docks/editor_dock_manager.h"
#include "editor/editor_data.h"
#include "editor/editor_interface.h"
#include "editor/editor_main_screen.h"
#include "editor/editor_node.h"
#include "editor/editor_undo_redo_manager.h"
#include "editor/file_system/editor_file_system.h"
#include "editor/gui/editor_bottom_panel.h"
#include "editor/gui/editor_file_dialog.h"
#include "editor/inspector/editor_inspector.h"
#include "editor/plugins/editor_plugin.h"
#include "editor/settings/editor_settings.h"
#include "scene/gui/base_button.h"
#include "scene/gui/button.h"
#include "scene/gui/check_box.h"
#include "scene/gui/check_button.h"
#include "scene/gui/container.h"
#include "scene/gui/dialogs.h"
#include "scene/gui/file_dialog.h"
#include "scene/gui/item_list.h"
#include "scene/gui/label.h"
#include "scene/gui/line_edit.h"
#include "scene/gui/menu_button.h"
#include "scene/gui/option_button.h"
#include "scene/gui/popup_menu.h"
#include "scene/gui/range.h"
#include "scene/gui/tab_container.h"
#include "scene/gui/text_edit.h"
#include "scene/gui/tree.h"
#include "scene/main/scene_tree.h"
#include "scene/main/window.h"
#include "servers/display/display_server.h"

#ifdef WINDOWS_ENABLED
#include <windows.h>
#endif

using Read = RAHReadSupport;

namespace {

typedef Vector<String> Claims;
typedef HashMap<StringName, String> ClassFolders;

RAHActionBridge::PendingProbe pending_probe = nullptr;

const int MAX_NODES = 40000;
const int MAX_ENTRIES = 5000;
const int MAX_DEPTH = 96;

// ---- Ownership --------------------------------------------------------------------------------------------------

String normalize_folder(const String &p_folder) {
	String folder = p_folder.replace("\\", "/").trim_suffix("/");
	if (!folder.begins_with("res://")) {
		folder = "res://addons/" + folder;
	}
	return folder;
}

// res://addons/foo/x.gd or res://addons/foo/x.tscn::Sub -> res://addons/foo.
String addon_folder_of(const String &p_path) {
	const String path = p_path.get_slice("::", 0);
	const String prefix = "res://addons/";
	if (!path.begins_with(prefix)) {
		return String();
	}
	const String rest = path.substr(prefix.length());
	const int slash = rest.find("/");
	return slash <= 0 ? String() : prefix + rest.substr(0, slash);
}

void add_claim(Claims &r_claims, const String &p_folder) {
	if (!p_folder.is_empty() && !r_claims.has(p_folder)) {
		r_claims.push_back(p_folder);
	}
}

ClassFolders extension_class_folders() {
	ClassFolders result;
	GDExtensionManager *manager = GDExtensionManager::get_singleton();
	if (!manager) {
		return result;
	}
	for (const String &path : manager->get_loaded_extensions()) {
		const String folder = addon_folder_of(path);
		if (folder.is_empty()) {
			continue;
		}
		List<StringName> classes;
		ClassDB::get_extension_class_list(manager->get_extension(path), &classes);
		for (const StringName &name : classes) {
			result[name] = folder;
		}
	}
	return result;
}

void object_claims(Object *p_object, const ClassFolders &p_classes, Claims &r_claims) {
	if (!p_object) {
		return;
	}
	Ref<Script> script = p_object->get_script();
	int guard = 0;
	while (script.is_valid() && guard++ < 16) {
		add_claim(r_claims, addon_folder_of(script->get_path()));
		script = script->get_base_script();
	}
	if (p_classes.is_empty()) {
		return;
	}
	StringName cls = p_object->get_class_name();
	guard = 0;
	while (cls != StringName() && guard++ < 64) {
		ClassFolders::ConstIterator found = p_classes.find(cls);
		if (found) {
			add_claim(r_claims, found->value);
		}
		cls = ClassDB::get_parent_class(cls);
	}
}

// What the node itself says about its owner: its script, its extension class, the scene it is the root of and the
// editor's provenance of the control (patch RAH-X20).
Claims direct_claims(Node *p_node, const ClassFolders &p_classes) {
	Claims claims;
	object_claims(p_node, p_classes, claims);
	add_claim(claims, addon_folder_of(p_node->get_scene_file_path()));
	if (Control *control = Object::cast_to<Control>(p_node)) {
		if (EditorPlugin *plugin = EditorPlugin::get_control_owner(control)) {
			object_claims(plugin, p_classes, claims);
		}
		if (Object *owner = EditorPlugin::get_inspector_control_owner(control)) {
			object_claims(owner, p_classes, claims);
		}
	}
	return claims;
}

// The claim of the nearest ancestor (or the node) that has one.
Claims nearest_claims(Node *p_node, const ClassFolders &p_classes) {
	for (Node *node = p_node; node; node = node->get_parent()) {
		Claims claims = direct_claims(node, p_classes);
		if (!claims.is_empty()) {
			return claims;
		}
	}
	return Claims();
}

bool owned_by(const Claims &p_claims, const String &p_folder) {
	return p_claims.size() == 1 && p_claims[0] == p_folder;
}

Dictionary ownership_error(const Claims &p_claims, const String &p_folder, const String &p_what) {
	Dictionary details;
	details["target"] = p_what;
	if (p_claims.size() > 1 && p_claims.has(p_folder)) {
		return Read::error("ambiguous_owner", "more than one add-on claims " + p_what, details);
	}
	return Read::error("not_addon_control", p_what + " does not belong to the add-on", details);
}

// True for a Tools menu item an add-on added through EditorPlugin::add_tool_menu_item or add_tool_submenu_item: EditorNode
// gives those (and only those) the id TOOLS_CUSTOM, with the add-on's Callable as metadata or the add-on's PopupMenu as
// submenu. A stock item is never one, whatever its label.
bool custom_tool_item(PopupMenu *p_menu, int p_index) {
	if (!p_menu || p_index < 0 || p_index >= p_menu->get_item_count() || p_menu->is_item_separator(p_index)) {
		return false;
	}
	if (p_menu->get_item_id(p_index) != EditorNode::TOOLS_CUSTOM) {
		return false;
	}
	return p_menu->get_item_metadata(p_index).get_type() == Variant::CALLABLE || p_menu->get_item_submenu_node(p_index) != nullptr;
}

// Items of the Tools menu that the add-on owns: the editor's record of who added the item, and the object the item's
// callable belongs to or the plugin that registered its submenu (patch RAH-X20). Only custom items have claims.
Claims tool_item_claims(PopupMenu *p_menu, int p_index, const ClassFolders &p_classes) {
	Claims claims;
	if (!custom_tool_item(p_menu, p_index)) {
		return claims;
	}
	const Variant metadata = p_menu->get_item_metadata(p_index);
	PopupMenu *submenu = p_menu->get_item_submenu_node(p_index);
	if (metadata.get_type() == Variant::CALLABLE) {
		const Callable callable = metadata;
		object_claims(callable.get_object(), p_classes, claims);
	} else if (submenu) {
		EditorPlugin *owner = EditorPlugin::get_tool_submenu_owner(submenu);
		if (!owner) {
			return Claims(); // A submenu nobody registered through EditorPlugin is not attributable.
		}
		object_claims(owner, p_classes, claims);
		object_claims(submenu, p_classes, claims);
	}
	if (EditorPlugin *plugin = EditorPlugin::get_tool_menu_item_owner(p_menu->get_item_text(p_index))) {
		object_claims(plugin, p_classes, claims);
	}
	return claims;
}

// The custom Tools menu items whose label is p_text.
Vector<int> custom_tool_items_named(PopupMenu *p_menu, const String &p_text) {
	Vector<int> result;
	for (int i = 0; p_menu && i < p_menu->get_item_count(); i++) {
		if (custom_tool_item(p_menu, i) && p_menu->get_item_text(i) == p_text) {
			result.push_back(i);
		}
	}
	return result;
}

// The ambiguous_owner error of the Tools item labelled p_text, or empty when the add-on's claim on it is clear (or it
// has none). The claim is ambiguous when the add-on claims a custom item of that label and another add-on claims the
// same item, or another custom item carries the same label: the editor records the owner of a Tools item by its label,
// so two items of one label cannot be told apart. Stock items never count.
Dictionary tool_item_ambiguity(PopupMenu *p_menu, const String &p_text, const String &p_folder, const ClassFolders &p_classes) {
	const Vector<int> named = custom_tool_items_named(p_menu, p_text);
	for (const int index : named) {
		const Claims claims = tool_item_claims(p_menu, index, p_classes);
		if (!claims.has(p_folder)) {
			continue;
		}
		Dictionary details;
		details["target"] = "Tools menu item " + p_text;
		if (named.size() > 1) {
			return Read::error("ambiguous_owner", "more than one Tools menu item is labelled " + p_text, details);
		}
		if (claims.size() > 1) {
			return Read::error("ambiguous_owner", "more than one add-on claims Tools menu item " + p_text, details);
		}
	}
	return Dictionary();
}

// ---- Names and locators -----------------------------------------------------------------------------------------

String segment_for(Node *p_parent, Node *p_child) {
	const String name = p_child->get_name();
	if (!name.begins_with("@")) {
		return name;
	}
	int count = 0;
	for (int i = 0; i < p_parent->get_child_count(); i++) {
		Node *sibling = p_parent->get_child(i);
		if (sibling == p_child) {
			break;
		}
		if (String(sibling->get_name()).begins_with("@") && sibling->get_class_name() == p_child->get_class_name()) {
			count++;
		}
	}
	return String(p_child->get_class_name()) + "#" + itos(count);
}

Node *child_for(Node *p_parent, const String &p_segment) {
	for (int i = 0; i < p_parent->get_child_count(); i++) {
		Node *child = p_parent->get_child(i);
		if (String(child->get_name()) == p_segment) {
			return child;
		}
	}
	const int hash = p_segment.rfind("#");
	if (hash <= 0 || !p_segment.substr(hash + 1).is_valid_int()) {
		return nullptr;
	}
	const String cls = p_segment.substr(0, hash);
	int wanted = p_segment.substr(hash + 1).to_int();
	for (int i = 0; i < p_parent->get_child_count(); i++) {
		Node *child = p_parent->get_child(i);
		if (String(child->get_name()).begins_with("@") && String(child->get_class_name()) == cls) {
			if (wanted-- == 0) {
				return child;
			}
		}
	}
	return nullptr;
}

String node_text(Node *p_node, bool &r_has) {
	r_has = true;
	if (Button *button = Object::cast_to<Button>(p_node)) {
		return button->get_text();
	}
	if (Label *label = Object::cast_to<Label>(p_node)) {
		return label->get_text();
	}
	r_has = false;
	return String();
}

void flatten_menu(PopupMenu *p_menu, const String &p_prefix, PackedStringArray &r_items, int p_depth) {
	if (!p_menu || p_depth > 6) {
		return;
	}
	for (int i = 0; i < p_menu->get_item_count() && r_items.size() < 64; i++) {
		if (p_menu->is_item_separator(i)) {
			continue;
		}
		const String path = p_prefix + p_menu->get_item_text(i);
		if (PopupMenu *submenu = p_menu->get_item_submenu_node(i)) {
			flatten_menu(submenu, path + "/", r_items, p_depth + 1);
		} else {
			r_items.push_back(path);
		}
	}
}

PackedStringArray items_of(Node *p_node) {
	PackedStringArray items;
	if (MenuButton *menu = Object::cast_to<MenuButton>(p_node)) {
		flatten_menu(menu->get_popup(), "", items, 0);
	} else if (PopupMenu *popup = Object::cast_to<PopupMenu>(p_node)) {
		flatten_menu(popup, "", items, 0);
	} else if (OptionButton *option = Object::cast_to<OptionButton>(p_node)) {
		for (int i = 0; i < option->get_item_count() && i < 64; i++) {
			items.push_back(option->get_item_text(i));
		}
	} else if (ItemList *list = Object::cast_to<ItemList>(p_node)) {
		for (int i = 0; i < list->get_item_count() && i < 64; i++) {
			items.push_back(list->get_item_text(i));
		}
	}
	return items;
}

bool is_structural(Node *p_node) {
	return RAHActionBridge::drive_kind(p_node) != "" || Object::cast_to<Container>(p_node);
}

// ---- Discovery --------------------------------------------------------------------------------------------------

struct Builder {
	String addon;
	String folder;
	bool inventory = true;
	ClassFolders classes;
	RAHActionBridge::Discovery *out = nullptr;
	Node *scene_root = nullptr; // The edited scene is the person's game, not the editor's UI.
	int nodes = 0;
	HashMap<String, int> root_ids;

	String _unique_id(const String &p_id) {
		int &count = root_ids[p_id];
		count++;
		return count == 1 ? p_id : p_id + "#" + itos(count);
	}

	void _classify(Control *p_control, RAHActionBridge::Root &r_root) {
		const String raw_name = p_control->get_name();
		Node *parent = p_control->get_parent();
		EditorBottomPanel *bottom = EditorNode::get_bottom_panel();
		EditorMainScreen *main = EditorNode::get_editor_main_screen();
		r_root.cls = p_control->get_class_name();
		const String name = raw_name.begins_with("@") ? r_root.cls : raw_name;
		if (EditorPlugin::get_inspector_control_owner(p_control)) {
			r_root.kind = "inspector";
			r_root.title = r_root.cls;
		} else if (bottom && bottom->is_ancestor_of(p_control)) {
			r_root.kind = "bottom";
			r_root.title = name;
		} else if (main && parent && parent == main->get_control()) {
			r_root.kind = "main";
			r_root.title = name;
		} else if (TabContainer *tabs = Object::cast_to<TabContainer>(parent)) {
			r_root.kind = "dock";
			const int index = tabs->get_tab_idx_from_control(p_control);
			const String tab_title = index >= 0 ? tabs->get_tab_title(index) : String();
			r_root.title = !tab_title.is_empty() && !tab_title.begins_with("@") ? tab_title : name;
		} else {
			r_root.kind = "container";
			const String parent_name = parent ? String(parent->get_name()) : String();
			r_root.title = parent ? (parent_name.begins_with("@") ? String(parent->get_class_name()) : parent_name) : name;
		}
		r_root.id = _unique_id(r_root.kind + ":" + r_root.title);
	}

	// Collects the named nodes below (and including) a root, and its structure for the root fingerprint.
	void _collect(Node *p_node, const String &p_root_id, const String &p_path, int p_depth, Vector<String> &r_structure) {
		if (p_depth > MAX_DEPTH || ++nodes > MAX_NODES) {
			out->truncated = true;
			return;
		}
		const String kind = RAHActionBridge::drive_kind(p_node);
		if (is_structural(p_node)) {
			r_structure.push_back(p_path + "|" + String(p_node->get_class_name()));
		}
		if (inventory && !kind.is_empty()) {
			if (out->controls.size() >= MAX_ENTRIES) {
				out->truncated = true;
			} else {
				RAHActionBridge::Entry entry;
				entry.locator.root = p_root_id;
				entry.locator.path = p_path;
				entry.locator.cls = p_node->get_class_name();
				entry.locator.text = node_text(p_node, entry.locator.has_text);
				entry.drive = kind;
				entry.object = p_node->get_instance_id();
				if (Control *control = Object::cast_to<Control>(p_node)) {
					entry.visible = control->is_visible_in_tree();
				}
				if (BaseButton *button = Object::cast_to<BaseButton>(p_node)) {
					entry.disabled = button->is_disabled();
				}
				entry.fingerprint = RAHActionBridge::control_fingerprint(p_node);
				entry.items = items_of(p_node);
				out->controls.push_back(entry);
			}
		}
		for (int i = 0; i < p_node->get_child_count(); i++) {
			Node *child = p_node->get_child(i);
			// A subtree another add-on (or two) claims is not this add-on's.
			const Claims claims = direct_claims(child, classes);
			if (!claims.is_empty() && !owned_by(claims, folder)) {
				continue;
			}
			_collect(child, p_root_id, p_path == "." ? segment_for(p_node, child) : p_path + "/" + segment_for(p_node, child), p_depth + 1, r_structure);
		}
	}

	void _add_root(Control *p_control) {
		RAHActionBridge::Root root;
		_classify(p_control, root);
		root.object = p_control->get_instance_id();
		Vector<String> structure;
		_collect(p_control, root.id, ".", 0, structure);
		structure.sort();
		String joined;
		for (const String &line : structure) {
			joined += line + "\n";
		}
		root.fingerprint = joined.sha256_text();
		out->roots.push_back(root);
	}

	void _walk(Node *p_node, const Claims &p_parent, int p_depth) {
		if (p_node == scene_root) {
			return;
		}
		if (p_depth > MAX_DEPTH || ++nodes > MAX_NODES) {
			out->truncated = true;
			return;
		}
		const Claims direct = direct_claims(p_node, classes);
		const Claims &effective = direct.is_empty() ? p_parent : direct;
		Control *control = Object::cast_to<Control>(p_node);
		if (control && !direct.is_empty() && direct.size() > 1 && direct.has(folder)) {
			Dictionary refusal;
			refusal["path"] = String(p_node->get_name());
			refusal["class"] = String(p_node->get_class_name());
			refusal["code"] = "ambiguous_owner";
			out->refused.push_back(refusal);
		}
		if (control && owned_by(effective, folder) && !owned_by(p_parent, folder)) {
			_add_root(control);
			return;
		}
		for (int i = 0; i < p_node->get_child_count(); i++) {
			_walk(p_node->get_child(i), effective, p_depth + 1);
		}
	}

	void _tool_menu() {
		EditorNode *editor = EditorNode::get_singleton();
		PopupMenu *menu = editor ? editor->get_tool_menu() : nullptr;
		if (!menu) {
			return;
		}
		Vector<String> structure;
		int added = 0;
		for (int i = 0; i < menu->get_item_count(); i++) {
			if (!custom_tool_item(menu, i)) {
				continue; // Stock Tools items are never an add-on's, even with the same label.
			}
			const Claims claims = tool_item_claims(menu, i, classes);
			// The same rule as tool_item_ambiguity: the add-on claims the item, and so does another add-on or another
			// item of the same label. Such an item is listed as refused, never as a control; resolve_locator names it
			// ambiguous_owner even when it leaves the add-on without a Tools root.
			if (claims.has(folder) && (claims.size() > 1 || custom_tool_items_named(menu, menu->get_item_text(i)).size() > 1)) {
				Dictionary refusal;
				refusal["path"] = menu->get_item_text(i);
				refusal["class"] = "PopupMenu";
				refusal["code"] = "ambiguous_owner";
				out->refused.push_back(refusal);
				continue;
			}
			if (!owned_by(claims, folder)) {
				continue;
			}
			PackedStringArray leaves;
			if (PopupMenu *submenu = menu->get_item_submenu_node(i)) {
				flatten_menu(submenu, menu->get_item_text(i) + "/", leaves, 1);
			} else {
				leaves.push_back(menu->get_item_text(i));
			}
			for (const String &path : leaves) {
				structure.push_back(path);
				added++;
				if (!inventory) {
					continue;
				}
				RAHActionBridge::Entry entry;
				entry.locator.root = "tool_menu";
				entry.locator.path = path;
				entry.locator.cls = "PopupMenu";
				entry.locator.text = path.get_file();
				entry.locator.has_text = true;
				entry.drive = "menu";
				entry.object = menu->get_instance_id();
				entry.visible = true;
				entry.fingerprint = ("tool_menu_item|" + path).sha256_text();
				out->controls.push_back(entry);
			}
		}
		if (added == 0) {
			return;
		}
		structure.sort();
		String joined;
		for (const String &line : structure) {
			joined += line + "\n";
		}
		RAHActionBridge::Root root;
		root.id = "tool_menu";
		root.kind = "tool_menu";
		root.title = "Tools";
		root.cls = "PopupMenu";
		root.object = menu->get_instance_id();
		root.fingerprint = joined.sha256_text();
		out->roots.push_back(root);
	}
};

RAHActionBridge::Discovery build_discovery(const String &p_addon, const String &p_folder, bool p_inventory) {
	RAHActionBridge::Discovery discovery;
	discovery.addon = p_addon;
	discovery.folder = normalize_folder(p_folder);
	EditorNode *editor = EditorNode::get_singleton();
	if (!editor) {
		return discovery;
	}
	Builder builder;
	builder.addon = p_addon;
	builder.folder = discovery.folder;
	builder.inventory = p_inventory;
	builder.classes = extension_class_folders();
	builder.out = &discovery;
	builder.scene_root = editor->get_scene_root();
	if (Control *base = editor->get_gui_base()) {
		builder._walk(base, Claims(), 0);
	}
	builder._tool_menu();
	return discovery;
}

String locator_text(const Dictionary &p_locator) {
	return JSON::stringify(p_locator, "", true);
}

Dictionary candidate_of(const RAHActionBridge::Entry &p_entry, int p_score) {
	Dictionary candidate;
	candidate["locator"] = p_entry.locator.to_dictionary();
	candidate["score"] = p_score;
	return candidate;
}

struct CandidateLess {
	bool operator()(const Dictionary &p_a, const Dictionary &p_b) const { return int(p_a["score"]) > int(p_b["score"]); }
};

Array nearest_candidates(const RAHActionBridge::Locator &p_wanted, const RAHActionBridge::Discovery &p_discovery) {
	Vector<Dictionary> scored;
	const PackedStringArray wanted = p_wanted.path.split("/");
	for (const RAHActionBridge::Entry &entry : p_discovery.controls) {
		int score = 0;
		if (entry.locator.cls == p_wanted.cls) {
			score += 4;
		}
		if (p_wanted.has_text && entry.locator.has_text && entry.locator.text == p_wanted.text) {
			score += 3;
		}
		if (entry.locator.root == p_wanted.root) {
			score += 2;
		}
		const PackedStringArray have = entry.locator.path.split("/");
		for (int i = 0; i < wanted.size() && i < have.size() && wanted[i] == have[i]; i++) {
			score++;
		}
		if (score >= 4) {
			scored.push_back(candidate_of(entry, score));
		}
	}
	scored.sort_custom<CandidateLess>();
	Array result;
	for (int i = 0; i < scored.size() && i < 5; i++) {
		result.push_back(scored[i]);
	}
	return result;
}

Dictionary ui_changed(const String &p_reason, const RAHActionBridge::Locator &p_locator, const Array &p_candidates) {
	Dictionary details;
	details["reason"] = p_reason;
	details["locator"] = p_locator.to_dictionary();
	details["candidates"] = p_candidates;
	return Read::error("ui_changed", "the add-on's UI is not what the adapter recorded (" + p_reason + ")", details);
}

// Walks a tool menu item path ("Sub/Item") and checks that the add-on owns the top-level item.
Dictionary tool_menu_item(const String &p_folder, const String &p_path, PopupMenu *&r_menu, int &r_index) {
	EditorNode *editor = EditorNode::get_singleton();
	PopupMenu *menu = editor ? editor->get_tool_menu() : nullptr;
	if (!menu) {
		return Read::error("not_ready", "the Tools menu is not available");
	}
	const ClassFolders classes = extension_class_folders();
	const PackedStringArray segments = p_path.split("/");
	PopupMenu *current = menu;
	for (int s = 0; s < segments.size(); s++) {
		int index = -1;
		if (s == 0) {
			// Only items an add-on added (id TOOLS_CUSTOM); a stock item of the same label is never a candidate.
			const Vector<int> named = custom_tool_items_named(menu, segments[0]);
			if (named.size() > 1) {
				Dictionary details;
				details["target"] = "Tools menu item " + segments[0];
				return Read::error("ambiguous_owner", "more than one Tools menu item is labelled " + segments[0], details);
			}
			index = named.is_empty() ? -1 : named[0];
		} else {
			index = current->get_item_idx_from_text(segments[s]);
		}
		if (index < 0 || current->is_item_separator(index)) {
			Dictionary details;
			details["item"] = p_path;
			return Read::error("ui_changed", "the menu item is gone: " + p_path, details);
		}
		if (s == 0) {
			const Claims claims = tool_item_claims(menu, index, classes);
			if (!owned_by(claims, p_folder)) {
				return ownership_error(claims, p_folder, "Tools menu item " + segments[0]);
			}
		}
		if (s == segments.size() - 1) {
			r_menu = current;
			r_index = index;
			return Dictionary();
		}
		current = current->get_item_submenu_node(index);
		if (!current) {
			Dictionary details;
			details["item"] = p_path;
			return Read::error("ui_changed", "the menu item has no submenu: " + p_path, details);
		}
	}
	return Read::error("bad_argument", "empty menu item path");
}

// ---- Activation -------------------------------------------------------------------------------------------------

Ref<InputEventAction> accept_event(bool p_pressed) {
	Ref<InputEventAction> event;
	event.instantiate();
	event->set_action("ui_accept");
	event->set_pressed(p_pressed);
	return event;
}

bool gpu_mode() {
	DisplayServer *display = DisplayServer::get_singleton();
	return display && display->window_can_draw();
}

// The object an ID still names, as T, or null. Every call that can run a callback of the add-on (a signal, an input
// event, a visibility change) may free the control it was made on: a pointer is never used again after such a call, it
// is looked up again by its ID.
template <typename T>
T *object_of(ObjectID p_id) {
	return Object::cast_to<T>(ObjectDB::get_instance(p_id));
}

// ui_accept press then release through Control::gui_input: the path a keyboard activation takes.
Dictionary press_button(BaseButton *p_button) {
	if (!p_button->is_visible_in_tree()) {
		return Read::error("not_visible", "the button is not visible: " + String(p_button->get_name()));
	}
	if (gpu_mode() && (p_button->get_global_rect().size.x <= 0 || p_button->get_global_rect().size.y <= 0)) {
		return Read::error("not_visible", "the button has no area on screen: " + String(p_button->get_name()));
	}
	if (p_button->is_disabled()) {
		return Read::error("disabled", "the button is disabled: " + String(p_button->get_name()));
	}
	// Control::gui_input is public; the button's own override is reached through it. The press may run a callback that
	// frees the button, so the release goes to the object the ID still names, or nowhere.
	const ObjectID id = p_button->get_instance_id();
	Control *control = p_button;
	control->gui_input(accept_event(true));
	control = object_of<Control>(id);
	if (control) {
		control->gui_input(accept_event(false));
	}
	return Dictionary();
}

// Enter press then release. By object ID: the press may run a callback (text_submitted) that frees the control.
void send_enter(ObjectID p_control) {
	for (int pressed = 1; pressed >= 0; pressed--) {
		Control *control = object_of<Control>(p_control);
		if (!control) {
			return;
		}
		Ref<InputEventKey> key;
		key.instantiate();
		key->set_keycode(Key::ENTER);
		key->set_physical_keycode(Key::ENTER);
		key->set_pressed(pressed == 1);
		control->gui_input(key);
	}
}

int option_index(OptionButton *p_option, const Variant &p_value) {
	if (p_value.get_type() == Variant::INT || p_value.get_type() == Variant::FLOAT) {
		const int index = int(p_value);
		return index >= 0 && index < p_option->get_item_count() ? index : -1;
	}
	const String text = p_value;
	for (int i = 0; i < p_option->get_item_count(); i++) {
		if (p_option->get_item_text(i) == text) {
			return i;
		}
	}
	return -1;
}

Dictionary set_value_on(Node *p_node, const Variant &p_value, bool p_submit) {
	if (Control *control = Object::cast_to<Control>(p_node)) {
		if (!control->is_visible_in_tree()) {
			return Read::error("not_visible", "the control is not visible: " + String(p_node->get_name()));
		}
	}
	if (LineEdit *edit = Object::cast_to<LineEdit>(p_node)) {
		if (!edit->is_editable()) {
			return Read::error("disabled", "the field is read-only: " + String(p_node->get_name()));
		}
		// Select all, replace, and let the stock deferred text_changed run. Inserting (text_change_rejected), taking the
		// focus (focus_entered, editing_toggled) and Enter (text_submitted) run the add-on's callbacks, and any of them
		// may free the field: it is looked up again by its ID after each one.
		const ObjectID id = edit->get_instance_id();
		const String name = p_node->get_name();
		const auto freed = [&name]() {
			return Read::error("control_freed", "the field was freed while it was set: " + name);
		};
		edit->select_all();
		edit->delete_text(0, edit->get_text().length());
		edit->deselect();
		edit = object_of<LineEdit>(id);
		if (!edit) {
			return freed();
		}
		edit->insert_text_at_caret(String(p_value));
		if (!p_submit) {
			return Dictionary();
		}
		edit = object_of<LineEdit>(id);
		if (!edit) {
			return freed(); // The text went in, but there is nothing left to submit.
		}
		const bool editing_before = edit->is_editing();
		if (!editing_before) {
			edit->edit();
			if (!object_of<LineEdit>(id)) {
				return freed();
			}
		}
		send_enter(id);
		edit = object_of<LineEdit>(id);
		if (edit && !editing_before && edit->is_editing()) {
			// The first Enter only started editing.
			send_enter(id);
		}
		// A field its own submit callback freed was submitted all the same.
		return Dictionary();
	}
	if (TextEdit *edit = Object::cast_to<TextEdit>(p_node)) {
		if (!edit->is_editable()) {
			return Read::error("disabled", "the field is read-only: " + String(p_node->get_name()));
		}
		const ObjectID id = edit->get_instance_id();
		const String name = p_node->get_name();
		edit->select_all();
		edit = object_of<TextEdit>(id);
		if (!edit) {
			return Read::error("control_freed", "the field was freed while it was set: " + name);
		}
		edit->insert_text_at_caret(String(p_value)); // Replaces the selection.
		return Dictionary();
	}
	if (OptionButton *option = Object::cast_to<OptionButton>(p_node)) {
		if (option->is_disabled()) {
			return Read::error("disabled", "the option button is disabled: " + String(p_node->get_name()));
		}
		const int index = option_index(option, p_value);
		if (index < 0) {
			return Read::error("not_found", "the option button has no such item: " + String(p_value));
		}
		if (option->is_item_disabled(index)) {
			return Read::error("disabled", "the option is disabled: " + option->get_item_text(index));
		}
		option->get_popup()->activate_item(index);
		return Dictionary();
	}
	if (Range *range = Object::cast_to<Range>(p_node)) {
		if (p_value.get_type() != Variant::INT && p_value.get_type() != Variant::FLOAT) {
			return Read::error("bad_argument", "a range takes a number");
		}
		const double value = p_value;
		if (value < range->get_min() || value > range->get_max()) {
			Dictionary details;
			details["min"] = range->get_min();
			details["max"] = range->get_max();
			return Read::error("out_of_range", "the value is outside the range", details);
		}
		range->set_value(value);
		return Dictionary();
	}
	if (BaseButton *button = Object::cast_to<BaseButton>(p_node)) {
		if (!button->is_toggle_mode()) {
			return Read::error("unsupported", "set needs a toggle button, a field, a range or an option button: " + String(p_node->get_class_name()));
		}
		if (p_value.get_type() != Variant::BOOL) {
			return Read::error("bad_argument", "a toggle takes true or false");
		}
		if (button->is_pressed() != bool(p_value)) {
			return press_button(button);
		}
		return Dictionary();
	}
	return Read::error("unsupported", "set does not support " + String(p_node->get_class_name()));
}

Dictionary activate_menu(PopupMenu *p_menu, const Variant &p_item) {
	if (p_item.get_type() == Variant::INT) {
		const int index = p_item;
		if (index < 0 || index >= p_menu->get_item_count() || p_menu->is_item_separator(index)) {
			return Read::error("not_found", "the menu has no such item: " + itos(index));
		}
		if (p_menu->is_item_disabled(index)) {
			return Read::error("disabled", "the menu item is disabled: " + p_menu->get_item_text(index));
		}
		p_menu->activate_item(index);
		return Dictionary();
	}
	const String path = p_item;
	if (path.is_empty()) {
		return Read::error("bad_argument", "menu needs an item");
	}
	const PackedStringArray segments = path.split("/");
	PopupMenu *current = p_menu;
	for (int s = 0; s < segments.size(); s++) {
		const int index = current->get_item_idx_from_text(segments[s]);
		if (index < 0 || current->is_item_separator(index)) {
			Dictionary details;
			details["item"] = path;
			return Read::error("not_found", "the menu has no item " + path, details);
		}
		if (s == segments.size() - 1) {
			if (current->is_item_disabled(index)) {
				return Read::error("disabled", "the menu item is disabled: " + path);
			}
			current->activate_item(index);
			return Dictionary();
		}
		current = current->get_item_submenu_node(index);
		if (!current) {
			return Read::error("not_found", "the menu item has no submenu: " + path);
		}
	}
	return Dictionary();
}

// By object ID: hiding a popup runs its callbacks, which may free a menu.
void hide_popups(ObjectID p_menu, int p_depth) {
	PopupMenu *menu = Object::cast_to<PopupMenu>(ObjectDB::get_instance(p_menu));
	if (!menu || p_depth > 6) {
		return;
	}
	Vector<ObjectID> submenus;
	for (int i = 0; i < menu->get_item_count(); i++) {
		if (PopupMenu *submenu = menu->get_item_submenu_node(i)) {
			submenus.push_back(submenu->get_instance_id());
		}
	}
	for (const ObjectID &id : submenus) {
		hide_popups(id, p_depth + 1);
	}
	menu = Object::cast_to<PopupMenu>(ObjectDB::get_instance(p_menu));
	if (menu && menu->is_visible()) {
		menu->hide();
	}
}

Dictionary select_item(Node *p_node, const Dictionary &p_step) {
	if (Control *control = Object::cast_to<Control>(p_node)) {
		if (!control->is_visible_in_tree()) {
			return Read::error("not_visible", "the control is not visible: " + String(p_node->get_name()));
		}
	}
	if (ItemList *list = Object::cast_to<ItemList>(p_node)) {
		int index = -1;
		if (p_step.has("index")) {
			index = int(p_step["index"]);
		} else if (p_step.has("text")) {
			const String text = p_step["text"];
			for (int i = 0; i < list->get_item_count(); i++) {
				if (list->get_item_text(i) == text) {
					index = i;
					break;
				}
			}
		}
		if (index < 0 || index >= list->get_item_count()) {
			return Read::error("not_found", "the list has no such item");
		}
		if (list->get_select_mode() != ItemList::SELECT_SINGLE || !list->is_item_selectable(index) || list->is_item_disabled(index)) {
			return Read::error("undrivable", "the list item cannot be selected without a gesture the bridge does not make");
		}
		const ObjectID id = list->get_instance_id();
		const String name = p_node->get_name();
		list->select(index, true);
		list = object_of<ItemList>(id);
		if (!list) {
			return Read::error("control_freed", "the list was freed while its item was selected: " + name);
		}
		list->emit_signal(SNAME("item_selected"), index);
		return Dictionary();
	}
	if (Tree *tree = Object::cast_to<Tree>(p_node)) {
		if (tree->get_select_mode() == Tree::SELECT_MULTI || !tree->get_root()) {
			return Read::error("undrivable", "the tree cannot be selected without a gesture the bridge does not make");
		}
		const String path = p_step.get("item", "");
		const int column = p_step.get("column", 0);
		if (path.is_empty() || column < 0 || column >= tree->get_columns()) {
			return Read::error("bad_argument", "select on a tree needs item (\"A/B\") and an optional column");
		}
		TreeItem *item = tree->get_root();
		for (const String &segment : path.split("/")) {
			TreeItem *next = nullptr;
			for (TreeItem *child = item->get_first_child(); child; child = child->get_next()) {
				if (child->get_text(column) == segment) {
					next = child;
					break;
				}
			}
			if (!next) {
				return Read::error("not_found", "the tree has no item " + path);
			}
			item = next;
		}
		if (!item->is_selectable(column)) {
			return Read::error("undrivable", "the tree item is not selectable");
		}
		// Selecting emits item_selected or cell_selected at once: the add-on's callback may free the tree or rebuild its
		// items, so both are looked up again by their IDs before the selection is checked.
		const ObjectID tree_id = tree->get_instance_id();
		const ObjectID item_id = item->get_instance_id();
		item->select(column);
		tree = object_of<Tree>(tree_id);
		item = object_of<TreeItem>(item_id);
		if (!tree || !item) {
			return Dictionary(); // The selection was delivered; its callback removed what was selected.
		}
		if (tree->get_selected() != item) {
			return Read::error("undrivable", "the tree did not take the selection");
		}
		return Dictionary();
	}
	return Read::error("unsupported", "select supports ItemList and Tree, not " + String(p_node->get_class_name()));
}

// Brings an add-on's panel to the front: the bottom panel tab, then every tab container above it. Showing a panel or
// changing a tab runs visibility and tab_changed callbacks, which may free a control of the chain: the chain is taken
// as object IDs first, and each control is looked up again after every such call.
void reveal(Node *p_node) {
	Vector<ObjectID> chain;
	for (Node *node = p_node; node; node = node->get_parent()) {
		if (Object::cast_to<Control>(node)) {
			chain.push_back(node->get_instance_id());
		}
	}
	for (const ObjectID &id : chain) {
		Control *control = object_of<Control>(id);
		if (!control) {
			continue;
		}
		if (EditorBottomPanel *bottom = EditorNode::get_bottom_panel()) {
			if (bottom->is_ancestor_of(control)) {
				// A no-op for a control that is not a bottom panel item.
				bottom->make_item_visible(control, true, true);
				control = object_of<Control>(id);
				if (!control) {
					continue;
				}
			}
		}
		if (TabContainer *tabs = Object::cast_to<TabContainer>(control->get_parent())) {
			const int index = tabs->get_tab_idx_from_control(control);
			if (index >= 0 && tabs->get_current_tab() != index) {
				tabs->set_current_tab(index);
			}
		}
	}
}

// ---- Dialogs ----------------------------------------------------------------------------------------------------

bool dialog_like(Window *p_window) {
	return Object::cast_to<AcceptDialog>(p_window) || (p_window->is_class("Window") && !p_window->is_class("Popup"));
}

String clipped(const String &p_text, int p_length) {
	const String text = RAHSideEffects::redact_log_line(p_text);
	return text.length() > p_length ? text.substr(0, p_length) : text;
}

Dictionary describe_dialog(Window *p_window) {
	Dictionary info;
	info["class"] = String(p_window->get_class_name());
	info["title"] = clipped(p_window->get_title(), 128);
	String text;
	if (AcceptDialog *dialog = Object::cast_to<AcceptDialog>(p_window)) {
		text = dialog->get_text();
	}
	info["text"] = clipped(text, 512);
	Array buttons;
	Array fields;
	Vector<Node *> stack;
	stack.push_back(p_window);
	int budget = 400;
	while (!stack.is_empty() && budget-- > 0) {
		Node *node = stack[stack.size() - 1];
		stack.remove_at(stack.size() - 1);
		if (Button *button = Object::cast_to<Button>(node)) {
			if (buttons.size() < 16 && !button->get_text().is_empty()) {
				buttons.push_back(clipped(button->get_text(), 64));
			}
		}
		if ((Object::cast_to<LineEdit>(node) || Object::cast_to<TextEdit>(node) || Object::cast_to<Range>(node) || Object::cast_to<OptionButton>(node)) && fields.size() < 16) {
			Dictionary field;
			field["class"] = String(node->get_class_name());
			field["path"] = String(p_window->get_path_to(node));
			fields.push_back(field);
		}
		for (int i = node->get_child_count() - 1; i >= 0; i--) {
			stack.push_back(node->get_child(i));
		}
	}
	info["buttons"] = buttons;
	info["fields"] = fields;
	return info;
}

Window *window_of(ObjectID p_id) {
	return Object::cast_to<Window>(ObjectDB::get_instance(p_id));
}

void close_dialog(ObjectID p_id) {
	// What the window manager's close button does: the notification, the signal, then hide. Each callback may free the
	// window, so it is looked up again before every step.
	if (Window *window = window_of(p_id)) {
		window->notification(Node::NOTIFICATION_WM_CLOSE_REQUEST);
	}
	if (Window *window = window_of(p_id)) {
		window->emit_signal(SNAME("close_requested"));
	}
	if (Window *window = window_of(p_id)) {
		if (window->is_visible()) {
			window->hide();
		}
	}
}

bool is_file_dialog(Window *p_window) {
	return Object::cast_to<FileDialog>(p_window) || Object::cast_to<EditorFileDialog>(p_window);
}

// A handler field names a node inside its dialog by a relative path: never empty, absolute, a parent step or a
// property subpath. Resolution checks again that the node is inside the dialog.
bool dialog_field_path_ok(const String &p_path) {
	return !p_path.is_empty() && !p_path.begins_with("/") && !p_path.contains("..") && !p_path.contains("\\") && !p_path.contains(":") &&
			!p_path.contains("@arg:");
}

// What a file dialog's path or name field may receive: a res:// or user:// path without "..", or a bare file name.
// Never a host path.
bool file_dialog_value_ok(const Variant &p_value) {
	if (p_value.get_type() != Variant::STRING && p_value.get_type() != Variant::STRING_NAME) {
		return false;
	}
	const String text = p_value;
	if (text.is_empty() || text.contains("..") || RAHSideEffects::contains_local_path(text)) {
		return false;
	}
	if (text.begins_with("res://") || text.begins_with("user://")) {
		return true;
	}
	return !text.contains("/") && !text.contains("\\") && !text.contains(":");
}

bool native_file_dialog(Window *p_window) {
	if (FileDialog *file = Object::cast_to<FileDialog>(p_window)) {
		return file->get_use_native_dialog();
	}
	if (Object::cast_to<EditorFileDialog>(p_window)) {
		return DisplayServer::get_singleton()->has_feature(DisplayServer::FEATURE_NATIVE_DIALOG_FILE) && (bool(EDITOR_GET("interface/editor/use_native_file_dialogs")) || OS::get_singleton()->is_sandboxed());
	}
	return false;
}

Button *button_by_text(Node *p_root, const String &p_text) {
	Vector<Node *> stack;
	stack.push_back(p_root);
	int budget = 400;
	while (!stack.is_empty() && budget-- > 0) {
		Node *node = stack[stack.size() - 1];
		stack.remove_at(stack.size() - 1);
		if (Button *button = Object::cast_to<Button>(node)) {
			if (button->get_text() == p_text) {
				return button;
			}
		}
		for (int i = node->get_child_count() - 1; i >= 0; i--) {
			stack.push_back(node->get_child(i));
		}
	}
	return nullptr;
}

// An open undo action means a step left the editor half way through an edit.
Dictionary open_history_action() {
	EditorUndoRedoManager *manager = EditorUndoRedoManager::get_singleton();
	if (!manager) {
		return Dictionary();
	}
	Vector<int> ids;
	ids.push_back(EditorUndoRedoManager::GLOBAL_HISTORY);
	ids.push_back(EditorUndoRedoManager::REMOTE_HISTORY);
	EditorData &data = EditorNode::get_editor_data();
	for (int i = 0; i < data.get_edited_scene_count(); i++) {
		ids.push_back(data.get_scene_history_id(i));
	}
	for (const int id : ids) {
		if (!manager->has_history(id)) {
			continue;
		}
		UndoRedo *history = manager->get_history_undo_redo(id);
		if (history && history->get_action_level() != 0) {
			Dictionary details;
			details["history"] = id;
			details["level"] = history->get_action_level();
			return Read::error("undo_action_open", "an editor history was left with an open action", details);
		}
	}
	if (manager->is_committing_action()) {
		return Read::error("undo_action_open", "an editor action was still committing");
	}
	return Dictionary();
}

// Lets the session follow windows that appear: it records every Window node the tree gets.
class DialogWatch : public Object {
public:
	HashSet<ObjectID> windows;
	void on_node_added(Node *p_node) {
		if (Object::cast_to<Window>(p_node)) {
			windows.insert(p_node->get_instance_id());
		}
	}
};

void collect_windows(Node *p_node, HashSet<ObjectID> &r_all, HashSet<ObjectID> &r_visible, int &r_budget) {
	if (!p_node || --r_budget < 0) {
		return;
	}
	if (Window *window = Object::cast_to<Window>(p_node)) {
		if (window != p_node->get_tree()->get_root()) {
			r_all.insert(window->get_instance_id());
			if (window->is_visible()) {
				r_visible.insert(window->get_instance_id());
			}
		}
	}
	for (int i = 0; i < p_node->get_child_count(); i++) {
		collect_windows(p_node->get_child(i), r_all, r_visible, r_budget);
	}
}

struct Handler {
	String cls;
	String title;
	bool has_title = false;
	String text_contains;
	String owner;
	int max = 1;
	int used = 0;
	String button = "ok";
	String path;
	bool has_path = false;
	Array fields;
};

} // namespace

// ---- Locators ---------------------------------------------------------------------------------------------------

Dictionary RAHActionBridge::Locator::to_dictionary() const {
	Dictionary result;
	result["root"] = root;
	result["path"] = path;
	result["class"] = cls;
	if (has_text) {
		result["text"] = text;
	}
	return result;
}

Dictionary RAHActionBridge::Locator::from_dictionary(const Dictionary &p_value, Locator &r_locator) {
	for (const Variant &key : p_value.keys()) {
		const String name = key;
		if (name != "root" && name != "path" && name != "class" && name != "text") {
			return Read::error("bad_argument", "unknown locator key: " + name);
		}
	}
	if (p_value.get("root", Variant()).get_type() != Variant::STRING || p_value.get("class", Variant()).get_type() != Variant::STRING) {
		return Read::error("bad_argument", "a locator needs string root and class");
	}
	r_locator.root = p_value["root"];
	r_locator.cls = p_value["class"];
	r_locator.path = p_value.get("path", ".");
	r_locator.has_text = p_value.has("text");
	r_locator.text = p_value.get("text", "");
	if (r_locator.root.is_empty() || r_locator.cls.is_empty() || r_locator.path.is_empty()) {
		return Read::error("bad_argument", "a locator needs a root, a path and a class");
	}
	if (RAHSideEffects::contains_local_path(locator_text(p_value))) {
		return Read::error("bad_argument", "a locator must not contain a local path");
	}
	return Dictionary();
}

Dictionary RAHActionBridge::Entry::to_dictionary() const {
	Dictionary result;
	result["locator"] = locator.to_dictionary();
	result["drive"] = drive;
	result["visible"] = visible;
	result["disabled"] = disabled;
	result["fingerprint"] = fingerprint;
	if (!items.is_empty()) {
		result["items"] = items;
	}
	return result;
}

const RAHActionBridge::Root *RAHActionBridge::Discovery::find_root(const String &p_id) const {
	for (const Root &root : roots) {
		if (root.id == p_id) {
			return &root;
		}
	}
	return nullptr;
}

Dictionary RAHActionBridge::Discovery::to_dictionary(int p_limit, int p_offset) const {
	Array root_list;
	for (const Root &root : roots) {
		Dictionary item;
		item["id"] = root.id;
		item["kind"] = root.kind;
		item["title"] = root.title;
		item["class"] = root.cls;
		item["fingerprint"] = root.fingerprint;
		root_list.push_back(item);
	}
	Array control_list;
	for (const Entry &entry : controls) {
		control_list.push_back(entry.to_dictionary());
	}
	Dictionary result = Read::page(control_list, "controls", p_limit, p_offset);
	result["roots"] = root_list;
	result["refused"] = refused;
	if (truncated) {
		result["inventory_truncated"] = true;
	}
	return result;
}

RAHActionBridge::Discovery RAHActionBridge::discover(const String &p_addon, const String &p_folder) {
	return build_discovery(p_addon, p_folder, true);
}

Dictionary RAHActionBridge::resolve_locator(const String &p_addon, const String &p_folder, const Dictionary &p_locator, Node *&r_node, Array &r_candidates) {
	r_node = nullptr;
	r_candidates.clear();
	Locator locator;
	Dictionary failure = Locator::from_dictionary(p_locator, locator);
	if (!failure.is_empty()) {
		return failure;
	}
	const String folder = normalize_folder(p_folder);
	Discovery discovery = build_discovery(p_addon, folder, false);
	const Root *root = discovery.find_root(locator.root);
	const auto fail = [&](const String &p_reason) {
		// Only now is the full inventory worth building, for the nearest candidates.
		r_candidates = nearest_candidates(locator, build_discovery(p_addon, folder, true));
		return ui_changed(p_reason, locator, r_candidates);
	};
	if (!root && locator.root == "tool_menu" && locator.path != ".") {
		// The Tools root is listed only while the add-on has an item it alone owns. An item whose owner is ambiguous is
		// refused by the discovery, so it may leave no root at all: naming it is still ambiguous_owner, not a UI change.
		EditorNode *editor = EditorNode::get_singleton();
		if (PopupMenu *menu = editor ? editor->get_tool_menu() : nullptr) {
			failure = tool_item_ambiguity(menu, locator.path.get_slice("/", 0), folder, extension_class_folders());
			if (!failure.is_empty()) {
				return failure;
			}
		}
	}
	if (!root) {
		return fail("root_missing");
	}
	Object *root_object = ObjectDB::get_instance(root->object);
	Node *node = Object::cast_to<Node>(root_object);
	if (!node) {
		return fail("root_missing");
	}
	if (root->kind == "tool_menu") {
		if (locator.cls != "PopupMenu") {
			return fail("class_changed");
		}
		if (locator.path != ".") {
			PopupMenu *menu = nullptr;
			int index = -1;
			failure = tool_menu_item(folder, locator.path, menu, index);
			if (!failure.is_empty()) {
				return failure;
			}
			if (locator.has_text && menu->get_item_text(index) != locator.text) {
				return fail("text_changed");
			}
		}
		r_node = node;
		return Dictionary();
	}
	if (locator.path != ".") {
		for (const String &segment : locator.path.split("/")) {
			node = child_for(node, segment);
			if (!node) {
				return fail("path_missing");
			}
		}
	}
	if (String(node->get_class_name()) != locator.cls) {
		return fail("class_changed");
	}
	if (locator.has_text) {
		bool has = false;
		const String text = node_text(node, has);
		if (!has || text != locator.text) {
			return fail("text_changed");
		}
	}
	// Ownership is decided again on the object itself, whatever the discovery said a moment ago.
	const Claims claims = nearest_claims(node, extension_class_folders());
	if (!owned_by(claims, folder)) {
		return ownership_error(claims, folder, String(node->get_class_name()) + " " + String(node->get_name()));
	}
	r_node = node;
	return Dictionary();
}

bool RAHActionBridge::dialog_field_path_valid(const String &p_path) {
	return dialog_field_path_ok(p_path);
}

bool RAHActionBridge::file_dialog_value_valid(const Variant &p_value) {
	return file_dialog_value_ok(p_value);
}

bool RAHActionBridge::stock_picker_matches(Window *p_window) {
	return p_window && is_file_dialog(p_window) && nearest_claims(p_window, extension_class_folders()).is_empty();
}

String RAHActionBridge::drive_kind(Node *p_node) {
	if (!p_node) {
		return String();
	}
	if (Object::cast_to<MenuButton>(p_node) || Object::cast_to<PopupMenu>(p_node)) {
		return "menu";
	}
	if (Object::cast_to<OptionButton>(p_node) || Object::cast_to<CheckBox>(p_node) || Object::cast_to<CheckButton>(p_node)) {
		return "set";
	}
	if (Object::cast_to<BaseButton>(p_node)) {
		return "press";
	}
	if (Object::cast_to<LineEdit>(p_node) || Object::cast_to<TextEdit>(p_node) || Object::cast_to<Range>(p_node)) {
		return "set";
	}
	if (Object::cast_to<ItemList>(p_node) || Object::cast_to<Tree>(p_node)) {
		return "select";
	}
	return String();
}

String RAHActionBridge::control_fingerprint(Node *p_node) {
	Dictionary description;
	if (!p_node) {
		return String();
	}
	description["class"] = String(p_node->get_class_name());
	bool has = false;
	const String text = node_text(p_node, has);
	if (has) {
		description["text"] = text;
	}
	if (Control *control = Object::cast_to<Control>(p_node)) {
		description["tooltip"] = control->get_tooltip_text();
	}
	if (BaseButton *button = Object::cast_to<BaseButton>(p_node)) {
		description["toggle"] = button->is_toggle_mode();
	}
	if (Range *range = Object::cast_to<Range>(p_node)) {
		description["min"] = range->get_min();
		description["max"] = range->get_max();
		description["step"] = range->get_step();
	}
	if (LineEdit *edit = Object::cast_to<LineEdit>(p_node)) {
		description["placeholder"] = edit->get_placeholder();
	}
	if (TextEdit *edit = Object::cast_to<TextEdit>(p_node)) {
		description["placeholder"] = edit->get_placeholder();
	}
	const PackedStringArray items = items_of(p_node);
	if (!items.is_empty()) {
		description["items"] = items;
	}
	return JSON::stringify(description, "", true).sha256_text();
}

String RAHActionBridge::root_fingerprint(Node *p_root) {
	if (!p_root) {
		return String();
	}
	Vector<String> structure;
	Vector<Node *> stack;
	Vector<String> paths;
	stack.push_back(p_root);
	paths.push_back(".");
	int budget = MAX_NODES;
	while (!stack.is_empty() && budget-- > 0) {
		Node *node = stack[stack.size() - 1];
		const String path = paths[paths.size() - 1];
		stack.remove_at(stack.size() - 1);
		paths.remove_at(paths.size() - 1);
		if (is_structural(node)) {
			structure.push_back(path + "|" + String(node->get_class_name()));
		}
		for (int i = 0; i < node->get_child_count(); i++) {
			Node *child = node->get_child(i);
			stack.push_back(child);
			paths.push_back(path == "." ? segment_for(node, child) : path + "/" + segment_for(node, child));
		}
	}
	structure.sort();
	String joined;
	for (const String &line : structure) {
		joined += line + "\n";
	}
	return joined.sha256_text();
}

Dictionary RAHActionBridge::verify_ui_pins(const String &p_addon, const String &p_folder, const Dictionary &p_ui_pins) {
	const String folder = normalize_folder(p_folder);
	const Discovery discovery = build_discovery(p_addon, folder, false);
	Array mismatches;
	const Dictionary roots = p_ui_pins.get("roots", Dictionary());
	for (const Variant &key : roots.keys()) {
		const String id = key;
		const String expected = roots[key];
		const Root *root = discovery.find_root(id);
		if (!root || root->fingerprint != expected) {
			Dictionary mismatch;
			mismatch["kind"] = "root";
			mismatch["id"] = id;
			mismatch["expected"] = expected;
			mismatch["actual"] = root ? Variant(root->fingerprint) : Variant("missing");
			mismatches.push_back(mismatch);
		}
	}
	const Array controls = p_ui_pins.get("controls", Array());
	for (const Variant &item : controls) {
		const Dictionary pin = item;
		const Dictionary locator = pin.get("locator", Dictionary());
		const String expected = pin.get("fingerprint", "");
		Node *node = nullptr;
		Array candidates;
		const Dictionary failure = resolve_locator(p_addon, folder, locator, node, candidates);
		Dictionary mismatch;
		if (!failure.is_empty()) {
			mismatch["kind"] = "control";
			mismatch["locator"] = locator;
			mismatch["code"] = Dictionary(failure["details"]).get("code", "ui_changed");
			mismatch["candidates"] = candidates;
			mismatches.push_back(mismatch);
			continue;
		}
		String actual;
		if (String(locator.get("root", "")) == "tool_menu" && String(locator.get("path", ".")) != ".") {
			actual = ("tool_menu_item|" + String(locator["path"])).sha256_text();
		} else {
			actual = control_fingerprint(node);
		}
		if (actual != expected) {
			mismatch["kind"] = "control";
			mismatch["locator"] = locator;
			mismatch["expected"] = expected;
			mismatch["actual"] = actual;
			mismatches.push_back(mismatch);
		}
		if (mismatches.size() >= 16) {
			break;
		}
	}
	if (mismatches.is_empty()) {
		return Dictionary();
	}
	Dictionary details;
	details["mismatches"] = mismatches;
	return Read::error("ui_changed", "the add-on's UI differs from the pinned fingerprints", details);
}

// ---- Editor state -----------------------------------------------------------------------------------------------

Variant RAHActionBridge::substitute_args(const Variant &p_value, const Dictionary &p_args, Dictionary &r_error) {
	switch (p_value.get_type()) {
		case Variant::STRING:
		case Variant::STRING_NAME: {
			const String text = p_value;
			const int token = text.find("@arg:");
			if (token < 0) {
				return p_value;
			}
			const String name = text.substr(5);
			bool valid = token == 0 && !name.is_empty() && !(name[0] >= '0' && name[0] <= '9');
			for (int i = 0; i < name.length() && valid; i++) {
				const char32_t c = name[i];
				valid = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_';
			}
			if (!valid) {
				r_error = Read::error("bad_argument", "@arg: must be the whole value (no interpolation): " + text);
				return Variant();
			}
			if (!p_args.has(name)) {
				r_error = Read::error("bad_argument", "missing argument: " + name);
				return Variant();
			}
			return p_args[name];
		}
		case Variant::ARRAY: {
			Array result;
			for (const Variant &item : Array(p_value)) {
				result.push_back(substitute_args(item, p_args, r_error));
				if (!r_error.is_empty()) {
					return Variant();
				}
			}
			return result;
		}
		case Variant::DICTIONARY: {
			Dictionary result;
			const Dictionary source = p_value;
			for (const Variant &key : source.keys()) {
				if (key.get_type() == Variant::STRING && String(key).contains("@arg:")) {
					r_error = Read::error("bad_argument", "@arg: cannot be a key");
					return Variant();
				}
				result[key] = substitute_args(source[key], p_args, r_error);
				if (!r_error.is_empty()) {
					return Variant();
				}
			}
			return result;
		}
		default:
			return p_value;
	}
}

Dictionary RAHActionBridge::apply_editor_state(const Dictionary &p_state, const Dictionary &p_args) {
	Dictionary error;
	const Variant substituted = substitute_args(p_state, p_args, error);
	if (!error.is_empty()) {
		return error;
	}
	const Dictionary state = substituted;
	const char *allowed[] = { "scenes", "current", "selection", "edit", "main_screen", "files" };
	for (const Variant &key : state.keys()) {
		bool known = false;
		for (const char *name : allowed) {
			known = known || String(key) == name;
		}
		if (!known) {
			return Read::error("bad_argument", "unknown editor state key: " + String(key));
		}
	}
	if (state.is_empty()) {
		return Dictionary();
	}
	EditorNode *editor = EditorNode::get_singleton();
	if (!editor) {
		return Read::error("not_ready", "editor state needs the editor");
	}
	EditorData &data = EditorNode::get_editor_data();
	const auto open = [&](const String &p_input) -> Dictionary {
		String path;
		int index = -1;
		return RAHWriteTools::open_scene(p_input, path, index);
	};
	for (const Variant &scene : Array(state.get("scenes", Array()))) {
		Dictionary failure = open(scene);
		if (!failure.is_empty()) {
			return failure;
		}
	}
	if (state.has("current")) {
		Dictionary failure = open(state["current"]);
		if (!failure.is_empty()) {
			return failure;
		}
	}
	// Selecting and editing run editor plugin callbacks: the scene root is asked for again at each use, never kept.
	if (state.has("selection")) {
		if (!data.get_edited_scene_root()) {
			return Read::error("not_open", "selection needs an open scene");
		}
		EditorSelection *selection = editor->get_editor_selection();
		selection->clear();
		for (const Variant &item : Array(state["selection"])) {
			Node *root = data.get_edited_scene_root();
			Node *node = root ? root->get_node_or_null(NodePath(String(item))) : nullptr;
			if (!node) {
				return Read::error("not_found", "no node " + String(item) + " in the current scene");
			}
			selection->add_node(node);
		}
	}
	EditorInterface *editor_interface = EditorInterface::get_singleton();
	if (state.has("edit") && editor_interface) {
		const Dictionary edit = state["edit"];
		if (edit.has("node")) {
			Node *root = data.get_edited_scene_root();
			Node *node = root ? root->get_node_or_null(NodePath(String(edit["node"]))) : nullptr;
			if (!node) {
				return Read::error("not_found", "no node " + String(edit["node"]) + " in the current scene");
			}
			editor_interface->edit_node(node);
		} else if (edit.has("resource")) {
			String path;
			Dictionary failure = Read::existing_path(edit["resource"], path);
			if (!failure.is_empty()) {
				return failure;
			}
			Ref<Resource> resource = ResourceLoader::load(path);
			if (resource.is_null()) {
				return Read::error("load_failed", "could not load resource: " + path);
			}
			editor_interface->edit_resource(resource);
		} else {
			return Read::error("bad_argument", "edit needs node or resource");
		}
		if (EditorInspector *inspector = editor_interface->get_inspector()) {
			inspector->update_tree(); // Builds the property editors, so the inspector plugins' controls exist.
		}
	}
	if (state.has("main_screen") && editor_interface) {
		editor_interface->set_main_screen_editor(String(state["main_screen"]));
	}
	if (state.has("files") && editor_interface) {
		for (const Variant &item : Array(state["files"])) {
			String path;
			Dictionary failure = Read::existing_path(item, path);
			if (!failure.is_empty()) {
				return failure;
			}
			editor_interface->select_file(path);
		}
	}
	return Dictionary();
}

Dictionary RAHActionBridge::bring_to_front(const String &p_addon, const String &p_folder, const String &p_root_id) {
	const Discovery discovery = build_discovery(p_addon, p_folder, false);
	const Root *root = discovery.find_root(p_root_id);
	Node *node = root ? Object::cast_to<Node>(ObjectDB::get_instance(root->object)) : nullptr;
	if (!node) {
		Dictionary details;
		details["root"] = p_root_id;
		return Read::error("ui_changed", "the root is gone: " + p_root_id, details);
	}
	reveal(node);
	return Dictionary();
}

Dictionary RAHActionBridge::snapshot_ui_state() {
	Dictionary snapshot;
	if (!EditorNode::get_singleton()) {
		return snapshot;
	}
	EditorData &data = EditorNode::get_editor_data();
	const int current = data.get_edited_scene();
	snapshot["current"] = current >= 0 ? data.get_scene_path(current) : String();
	Array selected;
	Node *root = current >= 0 ? data.get_edited_scene_root(current) : nullptr;
	if (root) {
		for (Node *node : EditorNode::get_singleton()->get_editor_selection()->get_full_selected_node_list()) {
			if (node == root || root->is_ancestor_of(node)) {
				selected.push_back(String(root->get_path_to(node)));
			}
		}
	}
	snapshot["selection"] = selected;
	if (EditorMainScreen *screen = EditorNode::get_editor_main_screen()) {
		if (EditorPlugin *plugin = screen->get_selected_plugin()) {
			snapshot["main_screen"] = plugin->get_plugin_name();
		}
	}
	return snapshot;
}

Array RAHActionBridge::restore_ui_state(const Dictionary &p_snapshot) {
	Array failures;
	if (!EditorNode::get_singleton()) {
		return failures;
	}
	EditorData &data = EditorNode::get_editor_data();
	const String current = p_snapshot.get("current", "");
	if (!current.is_empty()) {
		if (data.get_edited_scene_from_path(current) >= 0) {
			String path;
			int index = -1;
			if (!RAHWriteTools::open_scene(current, path, index).is_empty()) {
				failures.push_back("current");
			}
		} else {
			failures.push_back("current");
		}
	}
	EditorSelection *selection = EditorNode::get_singleton()->get_editor_selection();
	selection->clear();
	for (const Variant &item : Array(p_snapshot.get("selection", Array()))) {
		Node *root = data.get_edited_scene_root(); // Asked for again: selecting runs editor plugin callbacks.
		Node *node = root ? root->get_node_or_null(NodePath(String(item))) : nullptr;
		if (node) {
			selection->add_node(node);
		} else {
			failures.push_back("selection");
		}
	}
	const String screen = p_snapshot.get("main_screen", "");
	if (!screen.is_empty() && EditorInterface::get_singleton()) {
		EditorInterface::get_singleton()->set_main_screen_editor(screen);
	}
	return failures;
}

// ---- Dialog session ---------------------------------------------------------------------------------------------

struct RAHActionBridge::DialogSession::Impl {
	String addon;
	String folder;
	Vector<Handler> handlers;
	DialogWatch *watch = nullptr;
	HashSet<ObjectID> initial; // Every window that existed when the session began.
	HashSet<ObjectID> visible_before;
	HashSet<ObjectID> handled;
	Array seen;
	Dictionary failed;
	ClassFolders classes;

	bool _owner_ok(Window *p_window, const Handler &p_handler, bool p_created_in_session) {
		const Claims claims = nearest_claims(p_window, classes);
		if (p_handler.owner == "addon") {
			if (claims.is_empty()) {
				// A stock dialog class the add-on instantiated during the step.
				return p_created_in_session;
			}
			return owned_by(claims, folder);
		}
		if (p_handler.owner == "stock_picker") {
			// Strictly the editor's own file pickers: never a generic AcceptDialog or ConfirmationDialog nobody claims.
			return claims.is_empty() && is_file_dialog(p_window);
		}
		return false;
	}

	int _match(Window *p_window, bool p_created_in_session) {
		for (int i = 0; i < handlers.size(); i++) {
			const Handler &handler = handlers[i];
			if (handler.used >= handler.max || !p_window->is_class(handler.cls)) {
				continue;
			}
			if (handler.has_title && p_window->get_title() != handler.title) {
				continue;
			}
			if (!handler.text_contains.is_empty()) {
				AcceptDialog *dialog = Object::cast_to<AcceptDialog>(p_window);
				if (!dialog || !dialog->get_text().contains(handler.text_contains)) {
					continue;
				}
			}
			if (_owner_ok(p_window, handler, p_created_in_session)) {
				return i;
			}
		}
		return -1;
	}

	// Answers the dialog p_id names. Every callback (a field's text_changed, the OK button) may free the dialog, so it is
	// looked up again by its object ID before each use.
	Dictionary _answer(ObjectID p_id, const Handler &p_handler) {
		Window *window = window_of(p_id);
		if (!window) {
			return Read::error("dialog_failed", "the dialog was freed before it was answered");
		}
		const bool file_dialog = is_file_dialog(window);
		for (const Variant &item : p_handler.fields) {
			if (item.get_type() != Variant::DICTIONARY) {
				return Read::error("dialog_failed", "a dialog field must be {path, value}");
			}
			const Dictionary field = item;
			const Variant path_value = field.get("path", Variant());
			const String path = path_value.get_type() == Variant::STRING ? String(path_value) : String();
			if (!dialog_field_path_ok(path)) {
				return Read::error("dialog_failed", "a dialog field path must name a node inside the dialog: " + clipped(path, 128));
			}
			window = window_of(p_id);
			if (!window) {
				return Read::error("dialog_failed", "the dialog was freed while it was answered");
			}
			Node *node = window->get_node_or_null(NodePath(path));
			if (!node || !window->is_ancestor_of(node)) {
				// Missing, or a unique-name lookup that left the dialog.
				return Read::error("dialog_failed", "the dialog has no field " + clipped(path, 128));
			}
			const Variant value = field.get("value", Variant());
			if (file_dialog && (Object::cast_to<LineEdit>(node) || Object::cast_to<TextEdit>(node)) && !file_dialog_value_ok(value)) {
				return Read::error("dialog_failed", "a file dialog field takes a res:// or user:// path or a bare file name");
			}
			Dictionary failure = set_value_on(node, value, false);
			if (!failure.is_empty()) {
				return failure;
			}
		}
		if (p_handler.has_path) {
			// Strictly the project's own folders; a picker never receives a host path.
			const String path = p_handler.path;
			if ((!path.begins_with("res://") && !path.begins_with("user://")) || path.contains("..") || RAHSideEffects::contains_local_path(path)) {
				return Read::error("dialog_failed", "a dialog path must stay inside res:// or user://");
			}
			window = window_of(p_id);
			if (!window) {
				return Read::error("dialog_failed", "the dialog was freed while it was answered");
			}
			// set_current_path changes the folder and refreshes the list, which may run callbacks of the dialog's owner:
			// nothing is read from the dialog's pointer after it. The mode is read before, the filename field after, from
			// the dialog its ID still names.
			bool open_mode = false;
			if (FileDialog *file = Object::cast_to<FileDialog>(window)) {
				open_mode = file->get_file_mode() == FileDialog::FILE_MODE_OPEN_FILE || file->get_file_mode() == FileDialog::FILE_MODE_OPEN_ANY;
				file->set_current_path(path);
			} else if (EditorFileDialog *editor_file = Object::cast_to<EditorFileDialog>(window)) {
				open_mode = editor_file->get_file_mode() == EditorFileDialog::FILE_MODE_OPEN_FILE || editor_file->get_file_mode() == EditorFileDialog::FILE_MODE_OPEN_ANY;
				editor_file->set_current_path(path);
			} else {
				return Read::error("dialog_failed", "only a file dialog takes a path");
			}
			window = window_of(p_id);
			if (!window) {
				return Read::error("dialog_failed", "the dialog was freed while it was answered");
			}
			LineEdit *edit = nullptr;
			if (FileDialog *file = Object::cast_to<FileDialog>(window)) {
				edit = file->get_line_edit();
			} else if (EditorFileDialog *editor_file = Object::cast_to<EditorFileDialog>(window)) {
				edit = editor_file->get_line_edit();
			}
			// In open-file mode set_current_path clears the filename field and leaves OK disabled until a file is chosen;
			// typing the basename into the file LineEdit and submitting Enter drives the stock open path cleanly.
			AcceptDialog *accept = Object::cast_to<AcceptDialog>(window);
			if (p_handler.button == "ok" && open_mode && edit && accept && accept->get_ok_button() && accept->get_ok_button()->is_disabled()) {
				const String name = path.get_file();
				if (!file_dialog_value_ok(name)) {
					return Read::error("dialog_failed", "a file dialog path must end in a file name");
				}
				Dictionary failure = set_value_on(edit, name, true);
				if (!failure.is_empty()) {
					return Read::error("dialog_failed", "the file dialog's filename field could not be submitted", Dictionary(failure["details"]));
				}
				window = window_of(p_id);
				if (!window || !window->is_visible()) {
					return Dictionary();
				}
			}
		}
		AcceptDialog *dialog = Object::cast_to<AcceptDialog>(window_of(p_id));
		if (!dialog) {
			return Read::error("dialog_failed", "the dialog has no buttons to press");
		}
		Button *button = nullptr;
		if (p_handler.button == "ok") {
			button = dialog->get_ok_button();
		} else if (p_handler.button == "cancel") {
			ConfirmationDialog *confirmation = Object::cast_to<ConfirmationDialog>(dialog);
			button = confirmation ? confirmation->get_cancel_button() : nullptr;
		} else {
			button = button_by_text(dialog, p_handler.button);
		}
		if (!button) {
			return Read::error("dialog_failed", "the dialog has no button " + p_handler.button);
		}
		// The button is pressed like a key press would, never by emitting confirmed or file_selected.
		Dictionary failure = press_button(button);
		if (!failure.is_empty()) {
			return Read::error("dialog_failed", "the dialog's " + p_handler.button + " button could not be pressed", Dictionary(failure["details"]));
		}
		return Dictionary();
	}

	Dictionary _fail_unknown(ObjectID p_id, const Dictionary &p_info, const String &p_code, const String &p_message) {
		close_dialog(p_id);
		return Read::error(p_code, p_message, p_info);
	}

	Dictionary _new_dialog(ObjectID p_id) {
		Window *window = window_of(p_id);
		if (!window) {
			return Dictionary();
		}
		handled.insert(p_id);
		Dictionary info = describe_dialog(window);
		if (native_file_dialog(window)) {
			info["handler"] = -1;
			seen.push_back(info);
			return _fail_unknown(p_id, info, "native_dialog", "an OS-native file dialog opened; adapters need the non-native dialog");
		}
		const bool created = !initial.has(p_id);
		const int index = _match(window, created);
		info["handler"] = index;
		seen.push_back(info);
		if (index < 0) {
			return _fail_unknown(p_id, info, "unknown_dialog", "a dialog opened that the adapter does not name: " + String(info["class"]));
		}
		handlers.write[index].used++;
		const Handler handler = handlers[index];
		Dictionary failure = _answer(p_id, handler);
		if (!failure.is_empty()) {
			close_dialog(p_id);
			return failure;
		}
		return Dictionary();
	}

	// The dialog-like windows visible now that were not visible when the session began (or that hid and showed
	// again), as object IDs: a caller resolves each again before it touches it.
	Vector<ObjectID> _visible_new() {
		Vector<ObjectID> result;
		Vector<ObjectID> gone;
		for (const ObjectID &id : watch->windows) {
			Window *window = window_of(id);
			if (!window) {
				gone.push_back(id);
				continue;
			}
			if (!window->is_visible()) {
				// Hidden: a dialog that shows again is a new appearance.
				handled.erase(id);
				visible_before.erase(id);
				continue;
			}
			if (visible_before.has(id) || !dialog_like(window)) {
				continue;
			}
			result.push_back(id);
		}
		for (const ObjectID &id : gone) {
			watch->windows.erase(id);
			handled.erase(id);
			visible_before.erase(id);
		}
		return result;
	}
};

RAHActionBridge::DialogSession::DialogSession(const String &p_addon, const String &p_folder, const Array &p_handlers) {
	impl = memnew(Impl);
	impl->addon = p_addon;
	impl->folder = normalize_folder(p_folder);
	impl->classes = extension_class_folders();
	for (const Variant &item : p_handlers) {
		const Dictionary source = item;
		Handler handler;
		handler.cls = source.get("class", "");
		handler.has_title = source.has("title");
		handler.title = source.get("title", "");
		handler.text_contains = source.get("text_contains", "");
		handler.owner = source.get("owner", "addon");
		handler.max = MAX(1, int(source.get("max", 1)));
		handler.button = source.get("button", "ok");
		handler.has_path = source.has("path");
		handler.path = source.get("path", "");
		handler.fields = source.get("fields", Array());
		impl->handlers.push_back(handler);
	}
	impl->watch = memnew(DialogWatch);
	SceneTree *tree = SceneTree::get_singleton();
	if (tree) {
		int budget = 200000;
		collect_windows(tree->get_root(), impl->initial, impl->visible_before, budget);
		impl->watch->windows = impl->initial;
		tree->connect(SNAME("node_added"), callable_mp(impl->watch, &DialogWatch::on_node_added));
	}
}

RAHActionBridge::DialogSession::~DialogSession() {
	SceneTree *tree = SceneTree::get_singleton();
	if (tree && impl->watch) {
		const Callable callable = callable_mp(impl->watch, &DialogWatch::on_node_added);
		if (tree->is_connected(SNAME("node_added"), callable)) {
			tree->disconnect(SNAME("node_added"), callable);
		}
	}
	memdelete(impl->watch);
	memdelete(impl);
	impl = nullptr;
}

Dictionary RAHActionBridge::DialogSession::poll() {
	if (!impl->failed.is_empty()) {
		return impl->failed;
	}
	for (const ObjectID &id : impl->_visible_new()) {
		if (impl->handled.has(id) || !window_of(id)) {
			continue; // Answered already, or freed by an earlier answer's callbacks.
		}
		Dictionary failure = impl->_new_dialog(id);
		if (!failure.is_empty()) {
			impl->failed = failure;
			return impl->failed;
		}
	}
	return Dictionary();
}

Dictionary RAHActionBridge::DialogSession::finish() {
	Dictionary failure = poll();
	if (!failure.is_empty()) {
		return failure;
	}
	Array left;
	for (const ObjectID &id : impl->_visible_new()) {
		Window *window = window_of(id);
		if (!window) {
			continue;
		}
		Dictionary info;
		info["class"] = String(window->get_class_name());
		info["title"] = clipped(window->get_title(), 128);
		left.push_back(info);
		window->hide();
	}
	if (!left.is_empty()) {
		Dictionary details;
		details["windows"] = left;
		impl->failed = Read::error("window_left_open", "a window the step opened was still visible", details);
		return impl->failed;
	}
	return open_history_action();
}

Array RAHActionBridge::DialogSession::close_opened() {
	Array closed;
	for (const ObjectID &id : impl->_visible_new()) {
		Window *window = window_of(id);
		if (!window) {
			continue;
		}
		Dictionary info;
		info["class"] = String(window->get_class_name());
		info["title"] = clipped(window->get_title(), 128);
		closed.push_back(info);
		close_dialog(id);
	}
	return closed;
}

bool RAHActionBridge::DialogSession::has_unanswered() const {
	return !impl->_visible_new().is_empty();
}

Array RAHActionBridge::DialogSession::dialogs_seen() const {
	return impl->seen.duplicate();
}

Dictionary RAHActionBridge::DialogSession::failure() const {
	return impl->failed;
}

// ---- Steps ------------------------------------------------------------------------------------------------------

void RAHActionBridge::set_pending_probe(PendingProbe p_probe) {
	pending_probe = p_probe;
}

Dictionary RAHActionBridge::execute_step(const String &p_addon, const String &p_folder, const Dictionary &p_step, DialogSession &p_session, StepState &r_state) {
	r_state = StepState();
	const String folder = normalize_folder(p_folder);
	const String action = p_step.get("action", "");
	r_state.action = action;
	r_state.started_msec = OS::get_singleton()->get_ticks_msec();
	if (!Read::integer(p_step, "timeout_frames", 600, 1, 100000, r_state.timeout_frames)) {
		return Read::error("bad_argument", "timeout_frames must be an integer from 1 to 100000");
	}
	r_state.timeout_s = p_step.get("timeout_s", 0.0);
	if (r_state.timeout_s < 0 || r_state.timeout_s > 600) {
		return Read::error("bad_argument", "timeout_s must be from 0 to 600");
	}
	Dictionary result;
	result["action"] = action;
	if (action == "wait") {
		if (p_step.has("frames")) {
			if (!Read::integer(p_step, "frames", 1, 0, 100000, r_state.wait_frames)) {
				return Read::error("bad_argument", "frames must be an integer from 0 to 100000");
			}
			r_state.until_idle = false;
		} else if (String(p_step.get("until", "idle")) != "idle") {
			return Read::error("bad_argument", "wait takes frames or until: \"idle\"");
		}
		r_state.pending = true;
		return result;
	}
	if (action != "press" && action != "menu" && action != "set" && action != "select") {
		return Read::error("bad_argument", "unknown step action: " + action);
	}
	if (!p_step.has("target") || p_step["target"].get_type() != Variant::DICTIONARY) {
		return Read::error("bad_argument", "a step needs a target locator");
	}
	const Dictionary locator_dictionary = p_step["target"];
	Locator locator;
	Dictionary failure = Locator::from_dictionary(locator_dictionary, locator);
	if (!failure.is_empty()) {
		return failure;
	}
	Node *node = nullptr;
	Array candidates;
	failure = resolve_locator(p_addon, folder, locator_dictionary, node, candidates);
	if (!failure.is_empty()) {
		return failure;
	}
	if (locator.root != "tool_menu") {
		// Bringing the panel to the front runs visibility and tab callbacks, which may free the target.
		const ObjectID target = node->get_instance_id();
		reveal(node);
		node = object_of<Node>(target);
		if (!node) {
			return ui_changed("target_freed", locator, Array());
		}
	}
	if (action == "press") {
		BaseButton *button = Object::cast_to<BaseButton>(node);
		if (!button) {
			return Read::error("unsupported", "press needs a button, not " + String(node->get_class_name()));
		}
		failure = press_button(button);
	} else if (action == "menu") {
		Variant item = p_step.get("item", Variant());
		ObjectID popup_id; // Looked up again after every callback: showing or activating may free the popup.
		if (locator.root == "tool_menu") {
			if (item.get_type() == Variant::NIL && locator.path != ".") {
				item = locator.path;
			}
			const String item_path = item;
			PopupMenu *menu = nullptr;
			int index = -1;
			failure = tool_menu_item(folder, item_path, menu, index);
			if (failure.is_empty() && menu->is_item_disabled(index)) {
				failure = Read::error("disabled", "the menu item is disabled: " + item_path);
			}
			if (failure.is_empty()) {
				menu->activate_item(index);
			}
		} else if (MenuButton *button = Object::cast_to<MenuButton>(node)) {
			if (!button->is_visible_in_tree()) {
				failure = Read::error("not_visible", "the menu button is not visible");
			} else if (button->is_disabled()) {
				failure = Read::error("disabled", "the menu button is disabled");
			} else {
				popup_id = button->get_popup()->get_instance_id();
				button->show_popup();
				PopupMenu *popup = Object::cast_to<PopupMenu>(ObjectDB::get_instance(popup_id));
				failure = popup ? activate_menu(popup, item) : Read::error("ui_changed", "the menu button's popup is gone");
			}
		} else if (PopupMenu *menu = Object::cast_to<PopupMenu>(node)) {
			popup_id = menu->get_instance_id();
			failure = activate_menu(menu, item);
		} else {
			failure = Read::error("unsupported", "menu needs a MenuButton, a PopupMenu or the Tools menu, not " + String(node->get_class_name()));
		}
		hide_popups(popup_id, 0);
	} else if (action == "set") {
		if (!p_step.has("value")) {
			return Read::error("bad_argument", "set needs a value");
		}
		failure = set_value_on(node, p_step["value"], bool(p_step.get("submit", false)));
	} else {
		failure = select_item(node, p_step);
	}
	if (!failure.is_empty()) {
		return failure;
	}
	// A dialog the activation opened is answered on this frame already when the add-on opened it synchronously.
	failure = p_session.poll();
	if (!failure.is_empty()) {
		return failure;
	}
	r_state.pending = true;
	r_state.details = result;
	return result;
}

bool RAHActionBridge::step_tick(DialogSession &p_session, StepState &r_state, Dictionary &r_result) {
	r_state.frame++;
	Dictionary failure = p_session.poll();
	if (!failure.is_empty()) {
		r_state.pending = false;
		r_result = failure;
		return true;
	}
	const bool over_frames = r_state.frame > r_state.timeout_frames;
	const bool over_time = r_state.timeout_s > 0 && double(OS::get_singleton()->get_ticks_msec() - r_state.started_msec) / 1000.0 > r_state.timeout_s;
	if (over_frames || over_time) {
		Dictionary details;
		details["frames"] = r_state.frame;
		details["unanswered_windows"] = p_session.has_unanswered();
		r_state.pending = false;
		r_result = Read::error("timeout", "the step did not finish in time", details);
		return true;
	}
	bool done = false;
	if (r_state.action == "wait" && !r_state.until_idle) {
		done = r_state.frame >= r_state.wait_frames;
	} else {
		EditorFileSystem *files = EditorFileSystem::get_singleton();
		const bool idle = !p_session.has_unanswered() && !(files && (files->is_scanning() || files->is_importing())) && !(pending_probe && pending_probe());
		r_state.idle_streak = idle ? r_state.idle_streak + 1 : 0;
		done = r_state.idle_streak >= 3;
	}
	if (!done) {
		return false;
	}
	r_state.pending = false;
	failure = p_session.finish();
	r_result = failure.is_empty() ? r_state.details : failure;
	return true;
}

// ---- Modal watchdog ---------------------------------------------------------------------------------------------

struct RAHActionBridge::ModalWatchdog::Impl {
	SafeNumeric<int> closed;
#ifdef WINDOWS_ENABLED
	HANDLE stop = nullptr;
	Thread thread;
	bool started = false;
	int timeout_msec = 5000;
	DWORD main_thread = 0;
	HashSet<uint64_t> preexisting;
	HashMap<uint64_t, uint64_t> first_seen;

	struct Collect {
		DWORD thread = 0;
		Vector<HWND> windows;
	};

	static BOOL CALLBACK enum_proc(HWND p_window, LPARAM p_param) {
		Collect *collect = (Collect *)p_param;
		wchar_t name[16] = {};
		if (!IsWindowVisible(p_window) || GetClassNameW(p_window, name, 16) == 0 || wcscmp(name, L"#32770") != 0) {
			return TRUE;
		}
		DWORD process = 0;
		if (GetWindowThreadProcessId(p_window, &process) == collect->thread) {
			collect->windows.push_back(p_window);
		}
		return TRUE;
	}

	Vector<HWND> _modals() {
		Collect collect;
		collect.thread = main_thread;
		EnumWindows(enum_proc, (LPARAM)&collect);
		return collect.windows;
	}

	static void run(void *p_user) {
		Impl *self = (Impl *)p_user;
		while (WaitForSingleObject(self->stop, 200) == WAIT_TIMEOUT) {
			const uint64_t now = GetTickCount64();
			HashMap<uint64_t, uint64_t> still_open;
			for (HWND window : self->_modals()) {
				const uint64_t key = (uint64_t)(uintptr_t)window;
				if (self->preexisting.has(key)) {
					continue;
				}
				const uint64_t since = self->first_seen.has(key) ? self->first_seen[key] : now;
				still_open[key] = since;
				if (now - since >= (uint64_t)self->timeout_msec) {
					// A message box (OS.alert) that has blocked the main loop for the whole timeout.
					PostMessageW(window, WM_CLOSE, 0, 0);
					self->closed.increment();
					still_open.erase(key);
				}
			}
			self->first_seen = still_open;
		}
	}
#endif
};

RAHActionBridge::ModalWatchdog::ModalWatchdog(int p_timeout_msec) {
	impl = memnew(Impl);
#ifdef WINDOWS_ENABLED
	impl->timeout_msec = MAX(250, p_timeout_msec);
	impl->main_thread = GetCurrentThreadId();
	for (HWND window : impl->_modals()) {
		impl->preexisting.insert((uint64_t)(uintptr_t)window);
	}
	impl->stop = CreateEventW(nullptr, TRUE, FALSE, nullptr);
	if (impl->stop) {
		impl->thread.start(&Impl::run, impl);
		impl->started = true;
	}
#endif
}

RAHActionBridge::ModalWatchdog::~ModalWatchdog() {
#ifdef WINDOWS_ENABLED
	if (impl->started) {
		SetEvent(impl->stop);
		impl->thread.wait_to_finish();
	}
	if (impl->stop) {
		CloseHandle(impl->stop);
	}
#endif
	memdelete(impl);
	impl = nullptr;
}

int RAHActionBridge::ModalWatchdog::closed() const {
	return impl->closed.get();
}
