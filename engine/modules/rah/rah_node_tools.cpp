/**************************************************************************/
/*  rah_node_tools.cpp                                                    */
/**************************************************************************/
/*  Redot Application Harness (RAH). MIT License. See LICENSE.            */
/**************************************************************************/

#include "rah_node_tools.h"

#include "rah_read_support.h"
#include "rah_invariant_checker.h"
#include "rah_live.h"
#include "rah_mesh_collision.h"
#include "rah_registry.h"
#include "rah_write_tools.h"

#include "core/io/dir_access.h"
#include "core/io/file_access.h"
#include "core/io/resource_loader.h"
#include "core/object/script_language.h"
#include "core/object/undo_redo.h"
#include "editor/docks/scene_tree_dock.h"
#include "editor/debugger/editor_debugger_node.h"
#include "editor/editor_log.h"
#include "editor/editor_node.h"
#include "editor/editor_undo_redo_manager.h"
#include "editor/gui/create_dialog.h"
#include "editor/scene/scene_tree_editor.h"
#include "editor/script/script_create_dialog.h"
#include "editor/settings/editor_settings.h"
#include "scene/3d/mesh_instance_3d.h"
#include "scene/3d/node_3d.h"
#include "scene/animation/animation_mixer.h"
#include "scene/gui/container.h"
#include "scene/property_utils.h"
#include "scene/resources/packed_scene.h"

#include "modules/modules_enabled.gen.h"
#ifdef MODULE_GDSCRIPT_ENABLED
#include "modules/gdscript/gdscript_cache.h"
#endif

using Read = RAHReadSupport;

namespace {
Dictionary field(const String &p_type, const Variant &p_default, const String &p_description) {
	Dictionary result;
	result["type"] = p_type;
	result["default"] = p_default;
	result["description"] = p_description;
	if (p_type == "array") {
		Dictionary items;
		items["type"] = "string";
		result["items"] = items;
	}
	return result;
}

String address(Node *p_root, Node *p_node) {
	return String(p_root->get_path_to(p_node));
}

// A bad_argument error with a machine-readable reason, so clients needn't parse the message.
Dictionary type_refused(const String &p_reason, const String &p_message) {
	Dictionary details;
	details["reason"] = p_reason;
	return Read::error("bad_argument", p_message, details);
}

Dictionary refused(Node *p_root, Node *p_node, const String &p_reason, const String &p_message) {
	Dictionary details;
	details["reason"] = p_reason;
	details["node"] = address(p_root, p_node);
	return Read::error("not_editable", p_message, details);
}

bool animation_tracks() {
	return bool(EDITOR_GET("editors/animation/autorename_animation_tracks"));
}

void select(const Vector<Node *> &p_nodes) {
	EditorSelection *selection = EditorNode::get_singleton()->get_editor_selection();
	selection->clear();
	for (Node *node : p_nodes) {
		selection->add_node(node);
	}
}

// The script Change Type would copy onto the replacement, or null. SceneTreeDock::_replace_node copies
// each stored property whose value differs from a default instance of the old node's type, and of its
// custom type when it has one; the script property of a custom-type node therefore stays behind when
// it is that custom type's own script. This repeats the way the editor builds that default instance.
Ref<Script> transferred_script(Node *p_node) {
	const Ref<Script> script = p_node->get_script();
	if (script.is_null() || !p_node->has_meta(SceneStringName(_custom_type_script))) {
		return script;
	}
	const Ref<Script> custom = PropertyUtils::get_custom_type_script(p_node);
	if (custom.is_null()) {
		return script;
	}
	EditorData &data = EditorNode::get_editor_data();
	Node *default_node = Object::cast_to<Node>(static_cast<Object *>(data.script_class_instance(custom->get_global_name())));
	if (!default_node) {
		// A custom type registered with add_custom_type().
		const EditorData::CustomType *type = data.get_custom_type_by_path(custom->get_path());
		if (type) {
			default_node = Object::cast_to<Node>(static_cast<Object *>(data.instantiate_custom_type(type->name, custom->get_instance_base_type())));
		}
	}
	if (!default_node) {
		return script;
	}
	const Ref<Script> default_script = default_node->get_script();
	memdelete(default_node);
	return default_script == script ? Ref<Script>() : script;
}

void animations(Node *p_node, HashMap<ObjectID, Ref<Animation>> &r_animations) {
	if (AnimationMixer *mixer = Object::cast_to<AnimationMixer>(p_node)) {
		List<StringName> names;
		mixer->get_animation_list(&names);
		for (const StringName &name : names) {
			Ref<Animation> animation = mixer->get_animation(name);
			if (animation.is_valid()) {
				r_animations[animation->get_instance_id()] = animation;
			}
		}
	}
	for (int i = 0; i < p_node->get_child_count(); i++) {
		animations(p_node->get_child(i), r_animations);
	}
}

int track_count(const HashMap<ObjectID, Ref<Animation>> &p_animations) {
	int count = 0;
	for (const KeyValue<ObjectID, Ref<Animation>> &entry : p_animations) {
		count += entry.value->get_track_count();
	}
	return count;
}

Ref<EditorFeatureProfile> profile() {
	EditorFeatureProfileManager *manager = EditorFeatureProfileManager::get_singleton();
	return manager ? manager->get_current_profile() : Ref<EditorFeatureProfile>();
}

// Creation must execute before rename can resolve the child's path. Keep those
// editor actions in a retained sub-history, exposed as one scene-history action.
class CreationSteps : public RefCounted {
public:
	UndoRedo history;
	void redo() {
		while (history.has_redo()) {
			history.redo();
		}
	}
	void undo() {
		while (history.has_undo()) {
			history.undo();
		}
	}
};

class CreationHistory {
	EditorUndoRedoManager *manager = EditorUndoRedoManager::get_singleton();
	EditorUndoRedoManager::History previous;
	Ref<CreationSteps> steps;
	bool active = false;

public:
	explicit CreationHistory(int p_history, bool p_group) {
		if (!p_group) {
			return;
		}
		EditorUndoRedoManager::History &history = manager->get_or_create_history(p_history);
		previous = history;
		steps.instantiate();
		EditorNode::get_singleton()->get_log()->register_undo_redo(&steps->history);
		EditorDebuggerNode::get_singleton()->register_undo_redo(&steps->history);
		history.undo_redo = &steps->history;
		history.undo_stack.clear();
		history.redo_stack.clear();
		history.saved_version = steps->history.get_version();
		active = true;
	}

	void commit(const String &p_action) {
		if (!active) {
			return;
		}
		manager->get_or_create_history(previous.id) = previous;
		active = false;
		manager->create_action_for_history(p_action, previous.id);
		UndoRedo *outer = manager->get_history_undo_redo(previous.id);
		outer->add_do_method(callable_mp(steps.ptr(), &CreationSteps::redo));
		outer->add_undo_method(callable_mp(steps.ptr(), &CreationSteps::undo));
		manager->commit_action(false); // The extracted operations already executed.
	}

	~CreationHistory() {
		if (active) {
			steps->undo();
			manager->get_or_create_history(previous.id) = previous;
		}
	}
};
} // namespace

Dictionary RAHNodeTools::_address(Node *p_root, const String &p_address, Node *&r_node) {
	r_node = nullptr;
	const String value = p_address.is_empty() ? String(".") : p_address;
	const NodePath path(value);
	if (path.is_absolute() || path.get_subname_count() || value.contains("\\") || value.split("/").has("..")) {
		return Read::error("bad_argument", "node must be a relative path within the scene");
	}
	r_node = p_root->get_node_or_null(path);
	if (!r_node || (r_node != p_root && !p_root->is_ancestor_of(r_node))) {
		return Read::error("not_found", "node not found in scene: " + Read::safe_text(value));
	}
	return Dictionary();
}

Dictionary RAHNodeTools::_nodes(Node *p_root, const Array &p_addresses, Vector<Node *> &r_nodes, bool p_reduce) {
	r_nodes.clear();
	if (p_addresses.is_empty()) {
		return Read::error("bad_argument", "nodes must not be empty");
	}
	Vector<Node *> all;
	for (const Variant &value : p_addresses) {
		if (value.get_type() != Variant::STRING) {
			return Read::error("bad_argument", "nodes must contain strings");
		}
		Node *node = nullptr;
		Dictionary failure = _address(p_root, value, node);
		if (!failure.is_empty()) {
			return failure;
		}
		if (all.has(node)) {
			return Read::error("bad_argument", "nodes must not contain duplicates");
		}
		all.push_back(node);
	}
	for (Node *node : all) {
		bool covered = false;
		for (Node *ancestor = node->get_parent(); ancestor; ancestor = ancestor->get_parent()) {
			if (all.has(ancestor)) {
				covered = true;
				break;
			}
		}
		if (!p_reduce || !covered) {
			r_nodes.push_back(node);
		}
	}
	r_nodes.sort_custom<Node::Comparator>();
	return Dictionary();
}

Dictionary RAHNodeTools::_name(Node *p_root, Node *p_node, Node *p_parent, const String &p_name) {
	const bool unique = p_name.begins_with("%");
	const String name = unique ? p_name.substr(1) : p_name;
	if (name.is_empty() || name.strip_edges() != name || name.validate_node_name() != name) {
		return Read::error("bad_argument", "name must be nonempty without edge whitespace or invalid characters: " + String::get_invalid_node_name_characters());
	}
	if (unique && p_node == p_root) {
		return Read::error("bad_argument", "root cannot have a scene unique name");
	}
	const String final_name = p_parent->prevalidate_child_name(p_node, name);
	if (unique || (p_node && p_node->is_unique_name_in_owner())) {
		Node *existing = p_root->get_node_or_null(NodePath("%" + final_name));
		if (existing && existing != p_node) {
			Dictionary details;
			details["reason"] = "unique_name_taken";
			return Read::error("conflict", "a node with this unique name already exists: " + final_name, details);
		}
	}
	return Dictionary();
}

Dictionary RAHNodeTools::_type(const String &p_type, EditorData &p_data, const Ref<EditorFeatureProfile> &p_profile, bool &r_custom, String &r_type) {
	r_custom = false;
	r_type = p_type;
	String base = p_type;
	bool script = ScriptServer::is_global_class(p_type);
	if (!ClassDB::class_exists(base) && !script) {
		for (const KeyValue<String, Vector<EditorData::CustomType>> &entry : p_data.get_custom_types()) {
			for (const EditorData::CustomType &custom : entry.value) {
				if (custom.name == p_type) {
					base = entry.key;
					r_custom = true;
					r_type = base;
					break;
				}
			}
			if (r_custom) {
				break;
			}
		}
	}
	if (!ClassDB::class_exists(base) && !script && !r_custom) {
		LocalVector<StringName> classes;
		ClassDB::get_class_list(classes);
		ScriptServer::get_global_class_list(classes);
		Array suggestions;
		Vector<String> nearest;
		for (const StringName &candidate : classes) {
			const String value = candidate;
			if (!ClassDB::is_parent_class(candidate, "Node") && !p_data.script_class_is_parent(value, "Node")) {
				continue;
			}
			int at = 0;
			while (at < nearest.size() && value.similarity(p_type) <= nearest[at].similarity(p_type)) {
				at++;
			}
			nearest.insert(at, value);
			if (nearest.size() > 5) {
				nearest.resize(5);
			}
		}
		for (const String &value : nearest) {
			suggestions.push_back(value);
		}
		Dictionary details;
		details["suggestions"] = suggestions;
		return Read::error("not_found", "unknown node type: " + Read::safe_text(p_type), details);
	}
	const String native_base = script ? String(ScriptServer::get_global_class_native_base(p_type)) : base;
	if ((p_profile.is_valid() && (p_profile->is_class_disabled(p_type) || p_profile->is_class_disabled(native_base))) || p_type.begins_with("Editor") || native_base.begins_with("Editor") || ClassDB::is_parent_class(native_base, "ScriptCreateDialog")) {
		return type_refused("hidden", "node type is hidden by CreateDialog: " + Read::safe_text(p_type));
	}
	if (script) {
		const String native = ScriptServer::get_global_class_native_base(p_type);
		if (!p_data.script_class_is_parent(p_type, "Node")) {
			return type_refused("not_node", "script class is not a Node: " + Read::safe_text(p_type));
		}
		if (!ClassDB::can_instantiate(native)) {
			return type_refused("abstract", "script class has an abstract native base: " + Read::safe_text(p_type));
		}
		const String path = ScriptServer::get_global_class_path(p_type);
		Dictionary failure = Read::check_dependencies(path);
		if (!failure.is_empty()) {
			return failure;
		}
		if (path.begins_with("res://addons/")) {
			for (int i = path.find_char('/', 13); i >= 0; i = path.find_char('/', i + 1)) {
				const String plugin = path.substr(0, i).path_join("plugin.cfg");
				if (FileAccess::exists(plugin)) {
					if (!EditorNode::get_singleton() || !EditorNode::get_singleton()->is_addon_plugin_enabled(plugin)) {
						return type_refused("disabled_addon", "script class belongs to a disabled add-on: " + Read::safe_text(p_type));
					}
					break;
				}
			}
		}
		Ref<Script> resource = _load_attachment(path);
		if (resource.is_null() || resource->is_abstract()) {
			return type_refused("abstract", "script class is abstract or unavailable: " + Read::safe_text(p_type));
		}
		r_custom = true;
	} else if (!ClassDB::is_parent_class(base, "Node")) {
		return type_refused("not_node", "type is not a Node: " + Read::safe_text(p_type));
	} else if (!ClassDB::is_class_exposed(base)) {
		return type_refused("hidden", "type is not exposed: " + Read::safe_text(p_type));
	} else if (!ClassDB::can_instantiate(base) || ClassDB::is_virtual(base)) {
		return type_refused("abstract", "type is abstract: " + Read::safe_text(p_type));
	}
	return Dictionary();
}

Dictionary RAHNodeTools::_open(const String &p_scene, String &r_path, int &r_index, Node *&r_root) {
	Dictionary failure = RAHWriteTools::open_scene(p_scene, r_path, r_index);
	if (!failure.is_empty()) {
		return failure;
	}
	SceneTreeDock *dock = SceneTreeDock::get_singleton();
	EditorData &data = EditorNode::get_editor_data();
	r_root = data.get_edited_scene_root(r_index);
	if (!dock || !dock->get_editor_data() || data.get_edited_scene() != r_index || !r_root || dock->get_editor_data()->get_edited_scene_root() != r_root || EditorNode::get_singleton()->get_edited_scene() != r_root) {
		return Read::error("not_ready", "requested scene is not current in the Scene dock");
	}
	const Ref<EditorFeatureProfile> current = profile();
	if (current.is_valid() && current->is_feature_disabled(EditorFeatureProfile::FEATURE_SCENE_TREE)) {
		return refused(r_root, r_root, "profile", "Scene tree editing is disabled by the feature profile");
	}
	return Dictionary();
}

Dictionary RAHNodeTools::_editable(Node *p_root, Node *p_node, bool p_refuse_root) {
	if (p_refuse_root && p_node == p_root) {
		return refused(p_root, p_node, "root", "this operation cannot be done on the scene root");
	}
	if (p_node->is_internal()) {
		return refused(p_root, p_node, "internal", "internal nodes cannot be edited");
	}
	List<Node *> nodes;
	nodes.push_back(p_node);
	const String message = SceneTreeDock::get_singleton()->foreign_node_error(nodes, false);
	if (!message.is_empty()) {
		return refused(p_root, p_node, p_node != p_root && p_node->get_owner() != p_root ? "foreign" : "inherited", message);
	}
	return Dictionary();
}

Dictionary RAHNodeTools::_parent(Node *p_root, Node *p_node) {
	for (Node *node = p_node; node != p_root; node = node->get_parent()) {
		if (node->is_internal()) {
			return refused(p_root, node, "internal", "internal nodes cannot receive saved children");
		}
		if (!node->get_owner()) {
			return refused(p_root, node, "foreign", "unowned nodes cannot receive saved children");
		}
	}
	return Dictionary();
}

Dictionary RAHNodeTools::_save(Dictionary p_result, const String &p_path, int p_index, bool p_save) {
	if (p_save) {
		const Dictionary saved = RAHWriteTools::save_scene(p_path, p_index);
		if (RAHRegistry::is_error(saved)) {
			return saved;
		}
		p_result.merge(saved);
	}
	return p_result;
}

Dictionary RAHNodeTools::_instantiate(const String &p_type, Node *&r_node) {
	bool custom;
	String type;
	Dictionary failure = _type(p_type, EditorNode::get_editor_data(), profile(), custom, type);
	if (!failure.is_empty()) {
		return failure;
	}
	Variant value = CreateDialog::instantiate_type(p_type, custom, type);
	r_node = Object::cast_to<Node>(value);
	if (!r_node) {
		return Read::error("load_failed", "node type could not be instantiated");
	}
	return Dictionary();
}

Dictionary RAHNodeTools::_add(const Dictionary &p_args) {
	String path;
	int index;
	Node *root = nullptr;
	Dictionary failure = _open(p_args["scene"], path, index, root);
	if (!failure.is_empty()) {
		return failure;
	}
	Node *parent = nullptr;
	failure = _address(root, p_args.get("parent", "."), parent);
	if (failure.is_empty()) {
		failure = _parent(root, parent);
	}
	if (!failure.is_empty()) {
		return failure;
	}
	const String name = p_args.get("name", "");
	if (!name.is_empty()) {
		failure = _name(root, nullptr, parent, name);
		if (!failure.is_empty()) {
			return failure;
		}
	}
	Node *child = nullptr;
	failure = _instantiate(p_args["type"], child);
	if (!failure.is_empty()) {
		return failure;
	}
	Array created;
	List<PropertyInfo> properties;
	child->get_property_list(&properties);
	for (const PropertyInfo &property : properties) {
		if ((property.usage & PROPERTY_USAGE_EDITOR_INSTANTIATE_OBJECT) && child->get(property.name).get_type() == Variant::OBJECT && child->get(property.name).operator Object *()) {
			created.push_back(property.name);
		}
	}
	SceneTreeDock *dock = SceneTreeDock::get_singleton();
	select(Vector<Node *>{ parent });
	dock->emit_signal(SNAME("add_node_used"));
	const int history_id = EditorNode::get_editor_data().get_scene_history_id(index);
	CreationHistory creation(history_id, !name.is_empty());
	dock->add_child_node(parent, child);
	if (!name.is_empty()) {
		// The child must be attached before the rename path computes NodePaths.
		EditorUndoRedoManager *manager = EditorUndoRedoManager::get_singleton();
		failure = _name(root, child, parent, name);
		if (!failure.is_empty()) {
			return failure;
		}
		manager->create_action_for_history(TTR("Rename Node"), history_id);
		const int issues = dock->get_tree_editor()->rename_node_checked(child, name, nullptr);
		manager->commit_action();
		if (issues) {
			return Read::error("conflict", "creation rename encountered an unexpected editor issue");
		}
	}
	creation.commit(TTR("Create Node"));
	Dictionary result;
	result["scene"] = path;
	result["node"] = address(root, child);
	result["name"] = child->get_name();
	result["type"] = child->get_class();
	const Ref<Script> attached_script = child->get_script();
	result["script"] = attached_script.is_valid() ? Read::resource_path(attached_script->get_path()) : Variant();
	result["created_properties"] = created;
	result["history"] = "scene";
	return _save(result, path, index, p_args.get("save", true));
}

Dictionary RAHNodeTools::_instance(const Dictionary &p_args) {
	String path;
	int index;
	Node *root = nullptr;
	Dictionary failure = _open(p_args["scene"], path, index, root);
	if (!failure.is_empty()) {
		return failure;
	}
	Node *parent = nullptr;
	failure = _address(root, p_args.get("parent", "."), parent);
	if (failure.is_empty()) {
		failure = _parent(root, parent);
	}
	if (!failure.is_empty()) {
		return failure;
	}
	const String single = p_args.get("path", "");
	Array paths = p_args.get("paths", Array());
	if (single.is_empty() == paths.is_empty()) {
		return Read::error("bad_argument", "provide exactly one nonempty path or paths");
	}
	if (!single.is_empty()) {
		paths.push_back(single);
	}
	int position;
	if (!Read::integer(p_args, "index", -1, -1, parent->get_child_count(false), position)) {
		return Read::error("bad_argument", "index must be -1 or within the parent's current children");
	}
	Vector<String> files;
	for (const Variant &value : paths) {
		String file;
		failure = Read::existing_path(value, file);
		if (failure.is_empty() && file.get_extension() != "tscn" && file.get_extension() != "scn") {
			failure = Read::error("bad_argument", "instance path must be .tscn or .scn");
		}
		if (failure.is_empty()) {
			failure = Read::check_dependencies(file);
		}
		if (!failure.is_empty()) {
			return failure;
		}
		// PackedScene can return a fallback root after an inherited base fails.
		// Refuse load diagnostics before the dock records any selection or undo action.
		RAHInvariantChecker::LoadErrors errors;
		Ref<PackedScene> scene = ResourceLoader::load(file, "PackedScene", ResourceFormatLoader::CACHE_MODE_IGNORE);
		Node *candidate = scene.is_valid() ? scene->instantiate(PackedScene::GEN_EDIT_STATE_INSTANCE) : nullptr;
		const bool valid = candidate && errors.get_errors().is_empty();
		if (candidate) {
			memdelete(candidate);
		}
		if (!valid) {
			return Read::error("load_failed", "could not instantiate scene: " + file);
		}
		files.push_back(file);
	}
	select(Vector<Node *>{ parent });
	SceneTreeDock *dock = SceneTreeDock::get_singleton();
	dock->emit_signal(SNAME("add_node_used"));
	Vector<Node *> instances;
	String message;
	const Error error = dock->instantiate_scenes_checked(files, parent, position, message, &instances);
	if (error != OK) {
		Dictionary details;
		if (error == ERR_CYCLIC_LINK) {
			details["reason"] = "cyclic";
		}
		return Read::error(error == ERR_CYCLIC_LINK ? "conflict" : "load_failed", message, details);
	}
	Array nodes;
	for (Node *node : instances) {
		nodes.push_back(address(root, node));
	}
	Dictionary result;
	result["scene"] = path;
	result["nodes"] = nodes;
	result["paths"] = paths;
	result["history"] = "scene";
	return _save(result, path, index, p_args.get("save", true));
}

Dictionary RAHNodeTools::_rename(const Dictionary &p_args) {
	String path;
	int index;
	Node *root = nullptr;
	Dictionary failure = _open(p_args["scene"], path, index, root);
	if (!failure.is_empty()) {
		return failure;
	}
	Node *node = nullptr;
	failure = _address(root, p_args["node"], node);
	if (failure.is_empty()) {
		failure = _editable(root, node, false);
	}
	if (failure.is_empty()) {
		failure = _name(root, node, node->get_parent(), p_args["name"]);
	}
	if (!failure.is_empty()) {
		return failure;
	}
	const String previous = address(root, node);
	const String old_name = node->get_name();
	const bool old_unique = node->is_unique_name_in_owner();
	select(Vector<Node *>{ node });
	SceneTreeEditor *tree = SceneTreeDock::get_singleton()->get_tree_editor();
	tree->update_tree();
	String final_name;
	EditorUndoRedoManager *manager = EditorUndoRedoManager::get_singleton();
	const int scene_history = EditorNode::get_editor_data().get_scene_history_id(index);
	UndoRedo *scene_undo = manager->get_or_create_history(scene_history).undo_redo;
	UndoRedo *global_undo = manager->get_or_create_history(EditorUndoRedoManager::GLOBAL_HISTORY).undo_redo;
	const uint64_t scene_version = scene_undo->get_version();
	const uint64_t global_version = global_undo->get_version();
	const int issues = tree->rename_node_checked(node, p_args["name"], nullptr, &final_name);
	if (issues) {
		if (scene_undo->get_version() != scene_version) {
			manager->undo_history(scene_history);
		}
		if (global_undo->get_version() != global_version) {
			manager->undo_history(EditorUndoRedoManager::GLOBAL_HISTORY);
		}
		return Read::error("conflict", "rename encountered an unexpected editor issue");
	}
	Dictionary result;
	result["scene"] = path;
	result["node"] = address(root, node);
	result["previous"] = previous;
	result["name"] = final_name;
	result["unique"] = node->is_unique_name_in_owner();
	const bool changed = old_name != final_name || old_unique != node->is_unique_name_in_owner();
	result["changed"] = changed;
	result["history"] = !changed ? "none" : global_undo->get_version() != global_version ? "global" : "scene";
	result["animation_tracks"] = animation_tracks() ? "renamed" : "kept";
	return _save(result, path, index, p_args.get("save", true));
}

Dictionary RAHNodeTools::_reparent(const Dictionary &p_args) {
	String path;
	int index;
	Node *root = nullptr;
	Dictionary failure = _open(p_args["scene"], path, index, root);
	if (!failure.is_empty()) {
		return failure;
	}
	Vector<Node *> nodes;
	failure = _nodes(root, p_args["nodes"], nodes);
	if (!failure.is_empty()) {
		return failure;
	}
	Node *parent = nullptr;
	failure = _address(root, p_args["new_parent"], parent);
	if (failure.is_empty()) {
		failure = _parent(root, parent);
	}
	if (!failure.is_empty()) {
		return failure;
	}
	Array previous;
	Vector<StringName> names;
	for (Node *node : nodes) {
		failure = _editable(root, node, true);
		if (!failure.is_empty()) {
			return failure;
		}
		if (node == parent || node->is_ancestor_of(parent)) {
			return Read::error("bad_argument", "new_parent cannot be a moved node or its descendant");
		}
		previous.push_back(address(root, node));
		names.push_back(node->get_name());
	}
	int position;
	if (!Read::integer(p_args, "index", -1, -1, parent->get_child_count(false), position)) {
		return Read::error("bad_argument", "index must be -1 or within the parent's current children");
	}
	select(nodes);
	UndoRedo *undo = EditorUndoRedoManager::get_singleton()->get_or_create_history(EditorNode::get_editor_data().get_scene_history_id(index)).undo_redo;
	const uint64_t version = undo->get_version();
	SceneTreeDock::get_singleton()->reparent_nodes(parent, position, nodes, p_args.get("keep_global_transform", true));
	Array current;
	Array renamed;
	for (int i = 0; i < nodes.size(); i++) {
		current.push_back(address(root, nodes[i]));
		if (names[i] != nodes[i]->get_name()) {
			Dictionary item;
			item["from"] = previous[i];
			item["to"] = current[i];
			renamed.push_back(item);
		}
	}
	Dictionary result;
	result["scene"] = path;
	result["nodes"] = current;
	result["previous"] = previous;
	result["changed"] = version != undo->get_version();
	result["renamed"] = renamed;
	result["history"] = "scene";
	result["animation_tracks"] = animation_tracks() ? "renamed" : "kept";
	if (bool(p_args.get("save", true)) && Object::cast_to<Container>(parent)) {
		// Return to the editor loop so the queued Container layout runs before save.
		RAHRegistry::get_singleton()->defer_completion(callable_mp_static(&RAHNodeTools::_save).bind(result, path, index, true));
		return result;
	}
	return _save(result, path, index, p_args.get("save", true));
}

Dictionary RAHNodeTools::_delete(const Dictionary &p_args) {
	String path;
	int index;
	Node *root = nullptr;
	Dictionary failure = _open(p_args["scene"], path, index, root);
	if (!failure.is_empty()) {
		return failure;
	}
	Vector<Node *> nodes;
	failure = _nodes(root, p_args["nodes"], nodes);
	if (!failure.is_empty()) {
		return failure;
	}
	List<Node *> selected;
	Array removed;
	for (Node *node : nodes) {
		failure = _editable(root, node, true);
		if (!failure.is_empty()) {
			return failure;
		}
		selected.push_back(node);
		removed.push_back(address(root, node));
	}
	HashMap<ObjectID, Ref<Animation>> resources;
	animations(root, resources);
	const int before = track_count(resources);
	select(nodes);
	const bool delete_tracks = p_args.get("delete_animation_tracks", true);
	SceneTreeDock::get_singleton()->delete_nodes(selected, delete_tracks);
	Dictionary result;
	result["scene"] = path;
	result["removed"] = removed;
	result["tracks_removed"] = before - track_count(resources);
	result["history"] = "scene";
	result["animation_tracks"] = delete_tracks && animation_tracks() ? "removed" : "kept";
	return _save(result, path, index, p_args.get("save", true));
}

Dictionary RAHNodeTools::_visible(Node *p_root, Node *p_node, bool p_refuse_root) {
	if (p_refuse_root && p_node == p_root) {
		return refused(p_root, p_node, "root", "this operation cannot be done on the scene root");
	}
	if (p_node->is_internal()) {
		return refused(p_root, p_node, "internal", "internal nodes cannot be edited");
	}
	// The Scene dock lists a node only when every node from the root down to it is listed: it stops
	// at the first ancestor it does not list and never reaches the descendants (SceneTreeEditor::
	// _update_node_subtree). A node it lists is owned by the scene or sits in an editable instance; an
	// unlisted ancestor hides even a node the scene owns. Check from the root down, so the reason is
	// that of the node that hides the target.
	Vector<Node *> chain;
	for (Node *node = p_node; node && node != p_root; node = node->get_parent()) {
		chain.push_back(node);
	}
	for (int i = chain.size() - 1; i >= 0; i--) {
		Node *node = chain[i];
		const char *reason = nullptr;
		if (node->is_internal()) {
			reason = "internal";
		} else if (!node->get_owner()) {
			reason = "unowned";
		} else if (node->get_owner() != p_root && !p_root->is_editable_instance(node->get_owner())) {
			reason = "non_editable_instance";
		}
		if (!reason) {
			continue;
		}
		if (node == p_node) {
			if (String(reason) == "internal") {
				return refused(p_root, p_node, reason, "internal nodes cannot be edited");
			}
			return refused(p_root, p_node, reason, String(reason) == "unowned" ? "unowned nodes are not shown in the Scene dock" : "the node is inside an instanced scene whose children are not editable");
		}
		Dictionary failure = refused(p_root, p_node, reason, vformat("the node is below %s, which the Scene dock does not list (%s)", address(p_root, node), reason));
		Dictionary details = failure["details"];
		details["hidden_by"] = address(p_root, node);
		return failure;
	}
	return Dictionary();
}

Dictionary RAHNodeTools::_script_allowed(Node *p_root) {
	if (ScriptServer::get_language_count() == 0) {
		return Read::error("unsupported", "no script languages are registered in this editor build");
	}
	const Ref<EditorFeatureProfile> current = profile();
	if (current.is_valid() && current->is_feature_disabled(EditorFeatureProfile::FEATURE_SCRIPT)) {
		return refused(p_root, p_root, "profile", "Script editing is disabled by the feature profile");
	}
	return Dictionary();
}

// The native class a new script's base resolves to, as the Script Create dialog validates it.
Dictionary RAHNodeTools::_script_base(const String &p_inherits, EditorData &p_data, String &r_native) {
	r_native = String();
	if (ClassDB::class_exists(p_inherits)) {
		r_native = p_inherits;
	} else if (ScriptServer::is_global_class(p_inherits)) {
		r_native = ScriptServer::get_global_class_native_base(p_inherits);
	} else if (p_inherits.is_quoted()) {
		String file;
		Dictionary failure = Read::existing_path(p_inherits.unquote(), file);
		if (failure.is_empty()) {
			failure = Read::check_dependencies(file);
		}
		if (!failure.is_empty()) {
			return failure;
		}
		Ref<Script> base = _load_attachment(file);
		if (base.is_null()) {
			return Read::error("load_failed", "could not load the base script: " + file);
		}
		r_native = base->get_instance_base_type();
	} else if (const EditorData::CustomType *custom = p_data.get_custom_type_by_name(p_inherits)) {
		r_native = custom->script.is_valid() ? String(custom->script->get_instance_base_type()) : String();
	}
	if (r_native.is_empty() || !ClassDB::class_exists(r_native)) {
		return type_refused("unknown_base", "the inherited base is not a known class, script class or script: " + Read::safe_text(p_inherits));
	}
	return Dictionary();
}

// True when saving p_node's branch over p_target would make the new scene contain itself.
bool RAHNodeTools::_branch_cycle(Node *p_node, const String &p_target) {
	Vector<String> pending;
	HashSet<String> seen;
	List<Node *> stack;
	stack.push_back(p_node);
	while (!stack.is_empty()) {
		Node *node = stack.front()->get();
		stack.pop_front();
		if (!node->get_scene_file_path().is_empty()) {
			pending.push_back(node->get_scene_file_path());
		}
		for (int i = 0; i < node->get_child_count(false); i++) {
			stack.push_back(node->get_child(i, false));
		}
	}
	while (!pending.is_empty() && seen.size() < 4000) {
		const String file = pending[pending.size() - 1];
		pending.resize(pending.size() - 1);
		if (seen.has(file)) {
			continue;
		}
		seen.insert(file);
		if (file == p_target) {
			return true;
		}
		for (const Variant &dependency : Read::dependencies(file)) {
			const String next = dependency;
			if (next.get_extension() == "tscn" || next.get_extension() == "scn") {
				pending.push_back(next);
			}
		}
	}
	return seen.has(p_target);
}

Dictionary RAHNodeTools::_duplicate(const Dictionary &p_args) {
	String path;
	int index;
	Node *root = nullptr;
	Dictionary failure = _open(p_args["scene"], path, index, root);
	if (!failure.is_empty()) {
		return failure;
	}
	Vector<Node *> nodes;
	failure = _nodes(root, p_args["nodes"], nodes);
	if (!failure.is_empty()) {
		return failure;
	}
	List<Node *> selected;
	Array sources;
	for (Node *node : nodes) {
		failure = _visible(root, node, true);
		if (!failure.is_empty()) {
			return failure;
		}
		selected.push_back(node);
		sources.push_back(address(root, node));
	}
	// A copy of a scene instance asks the resource loader for the scene file; live mode never loads from disk.
	for (Node *node : nodes) {
		failure = RAHLive::instance_blocked(node);
		if (!failure.is_empty()) {
			return failure;
		}
	}
	select(nodes);
	EditorUndoRedoManager *manager = EditorUndoRedoManager::get_singleton();
	const int history_id = EditorNode::get_editor_data().get_scene_history_id(index);
	UndoRedo *undo = manager->get_or_create_history(history_id).undo_redo;
	const uint64_t version = undo->get_version();
	Vector<Node *> duplicates;
	SceneTreeDock::get_singleton()->duplicate_nodes(selected, &duplicates);
	if (duplicates.size() != nodes.size()) {
		if (undo->get_version() != version) {
			manager->undo_history(history_id);
		}
		return Read::error("conflict", "the editor could not duplicate every node");
	}
	Array created;
	for (Node *node : duplicates) {
		created.push_back(address(root, node));
	}
	Dictionary result;
	result["scene"] = path;
	result["nodes"] = sources;
	result["duplicates"] = created;
	result["history"] = "scene";
	return _save(result, path, index, p_args.get("save", true));
}

Dictionary RAHNodeTools::_change_type(const Dictionary &p_args) {
	String path;
	int index;
	Node *root = nullptr;
	Dictionary failure = _open(p_args["scene"], path, index, root);
	if (!failure.is_empty()) {
		return failure;
	}
	Vector<Node *> nodes;
	failure = _nodes(root, p_args["nodes"], nodes);
	if (!failure.is_empty()) {
		return failure;
	}
	bool custom;
	String native;
	failure = _type(p_args["type"], EditorNode::get_editor_data(), profile(), custom, native);
	if (!failure.is_empty()) {
		return failure;
	}
	SceneTreeDock *dock = SceneTreeDock::get_singleton();
	// The Change Type command checks foreign (and inherited) nodes first, then instances.
	for (Node *node : nodes) {
		if (node->is_internal()) {
			return refused(root, node, "internal", "internal nodes cannot be edited");
		}
	}
	for (Node *node : nodes) {
		List<Node *> one;
		one.push_back(node);
		const String message = dock->foreign_node_error(one, true);
		if (!message.is_empty()) {
			return refused(root, node, node != root && node->get_owner() != root ? "foreign" : "inherited", message);
		}
	}
	for (Node *node : nodes) {
		if (node != root && !node->get_scene_file_path().is_empty()) {
			return refused(root, node, "instance", "This operation can't be done on instantiated scenes.");
		}
	}
	// The editor copies a script that it transfers onto the new node even when the script cannot extend
	// the new type, saving a scene that logs an error on load (E24). Refuse that. A script the transfer
	// drops (a custom type's own, unchanged script) is not a problem.
	const String new_native = ScriptServer::is_global_class(native) ? String(ScriptServer::get_global_class_native_base(native)) : native;
	for (Node *node : nodes) {
		const Ref<Script> script = transferred_script(node);
		if (script.is_valid() && !ClassDB::is_parent_class(new_native, script->get_instance_base_type())) {
			Dictionary details;
			details["reason"] = "script_incompatible";
			details["node"] = address(root, node);
			details["script_base"] = String(script->get_instance_base_type());
			return Read::error("bad_argument", vformat("the script of %s extends %s, which %s does not", address(root, node), String(script->get_instance_base_type()), new_native), details);
		}
	}
	Vector<Node *> created;
	for (int i = 0; i < nodes.size(); i++) {
		Node *replacement = Object::cast_to<Node>(CreateDialog::instantiate_type(p_args["type"], custom, native));
		if (!replacement) {
			for (Node *node : created) {
				memdelete(node);
			}
			return Read::error("load_failed", "node type could not be instantiated");
		}
		created.push_back(replacement);
	}
	Array previous_types;
	for (Node *node : nodes) {
		previous_types.push_back(node->get_class());
	}
	select(nodes);
	EditorUndoRedoManager *manager = EditorUndoRedoManager::get_singleton();
	manager->create_action(TTR("Change type of node(s)"), UndoRedo::MERGE_DISABLE, nodes[0]);
	for (int i = 0; i < nodes.size(); i++) {
		dock->replace_node(nodes[i], created[i]);
	}
	manager->commit_action(false);
	Node *current_root = EditorNode::get_singleton()->get_edited_scene();
	Array changed;
	Array scripts;
	for (Node *node : created) {
		changed.push_back(address(current_root, node));
		const Ref<Script> kept = node->get_script();
		scripts.push_back(kept.is_valid() ? Read::resource_path(kept->get_path()) : Variant());
	}
	Dictionary result;
	result["scene"] = path;
	result["nodes"] = changed;
	result["previous_types"] = previous_types;
	result["type"] = p_args["type"];
	result["scripts"] = scripts;
	result["history"] = "scene";
	return _save(result, path, index, p_args.get("save", true));
}

Dictionary RAHNodeTools::_save_branch(const Dictionary &p_args) {
	String path;
	int index;
	Node *root = nullptr;
	Dictionary failure = _open(p_args["scene"], path, index, root);
	if (!failure.is_empty()) {
		return failure;
	}
	Node *node = nullptr;
	failure = _address(root, p_args["node"], node);
	if (!failure.is_empty()) {
		return failure;
	}
	SceneTreeDock *dock = SceneTreeDock::get_singleton();
	// The Save Branch as Scene command's own refusals, in its order.
	const String message = dock->save_branch_error(node);
	if (!message.is_empty()) {
		const char *reason = node == root ? "root" : !node->get_scene_file_path().is_empty() ? "instance" : node->get_owner() != root ? "foreign" : "inherited";
		return refused(root, node, reason, message);
	}
	if (node->is_internal()) {
		return refused(root, node, "internal", "internal nodes cannot be saved as a branch");
	}
	String file;
	failure = Read::path(p_args["path"], file);
	if (!failure.is_empty()) {
		return failure;
	}
	if (file.get_extension() != "tscn" && file.get_extension() != "scn") {
		return Read::error("bad_argument", "path must end in .tscn or .scn");
	}
	if (file.get_file().get_basename().is_empty() || !file.get_file().get_basename().is_valid_filename() || file.get_file().begins_with(".")) {
		return Read::error("bad_argument", "the file name is empty or invalid");
	}
	String folder;
	failure = Read::existing_path(file.get_base_dir(), folder, true);
	if (!failure.is_empty()) {
		return failure;
	}
	if (EditorNode::get_singleton()->is_scene_open(file)) {
		Dictionary details;
		details["reason"] = "scene_open";
		return Read::error("conflict", "Can't overwrite scene that is still open!", details);
	}
	if (_branch_cycle(node, file)) {
		Dictionary details;
		details["reason"] = "cyclic";
		return Read::error("conflict", "the branch contains the scene it would be saved over, so the new scene would contain itself: " + file, details);
	}
	if (DirAccess::dir_exists_absolute(file)) {
		return Read::error("bad_argument", "path is a directory: " + file);
	}
	if (FileAccess::exists(file)) {
		if (!bool(p_args.get("overwrite", false))) {
			Dictionary details;
			details["reason"] = "exists";
			return Read::error("conflict", "scene file already exists (pass overwrite: true to replace it): " + file, details);
		}
		String linked_file;
		const Dictionary linked = Read::existing_path(file, linked_file);
		if (!linked.is_empty()) {
			return linked;
		}
	}
	Node *parent = node->get_parent();
	const int position = node->get_index(false);
	const String previous = address(root, node);
	select(Vector<Node *>{ node });
	String error;
	const Error err = dock->save_branch_as_scene(node, file, p_args.get("reset_position", true), p_args.get("reset_scale", false), p_args.get("reset_rotation", false), error);
	if (err != OK) {
		Dictionary details;
		details["error"] = int(err);
		return Read::error(err == ERR_CANT_OPEN || err == ERR_CANT_CREATE ? "load_failed" : "save_failed", error.is_empty() ? String("could not save the branch as a scene") : error, details);
	}
	Node *instance = parent->get_child(position, false);
	Dictionary result;
	result["scene"] = path;
	result["file"] = file;
	result["uid"] = Read::uid(file);
	result["previous"] = previous;
	result["node"] = instance ? Variant(address(root, instance)) : Variant();
	result["history"] = "scene";
	return _save(result, path, index, p_args.get("save", true));
}

Ref<Script> RAHNodeTools::_load_attachment(const String &p_path) {
#ifdef MODULE_GDSCRIPT_ENABLED
	// Resolving an inner class during validation can register a shallow
	// script in ResourceCache. REUSE returns it without invoking the loader.
	Ref<GDScript> cached = ResourceCache::get_ref(p_path);
	if (cached.is_valid() && !cached->is_valid() && GDScriptCache::get_cached_script(p_path) == cached) {
		const Ref<FileAccess> file = FileAccess::open(p_path, FileAccess::READ);
		if (file.is_valid() && file->get_as_text() == cached->get_source_code()) {
			// Finish compilation in place without reloading editor text from disk.
			Error err = OK;
			Ref<GDScript> full = GDScriptCache::get_full_script(p_path, err);
			// Match the format loader. Callers check validity separately
			// because compilation can also report dependency errors.
			if (full != cached) {
				return Ref<Script>();
			}
		}
		return RAHWriteTools::prepare_attachment(cached);
	}
#endif
	return RAHWriteTools::prepare_attachment(ResourceLoader::load(p_path, "Script"));
}

Dictionary RAHNodeTools::_attach_script(const Dictionary &p_args) {
	String path;
	int index;
	Node *root = nullptr;
	Dictionary failure = _open(p_args["scene"], path, index, root);
	if (!failure.is_empty()) {
		return failure;
	}
	failure = _script_allowed(root);
	if (!failure.is_empty()) {
		return failure;
	}
	Vector<Node *> nodes;
	failure = _nodes(root, p_args["nodes"], nodes);
	if (!failure.is_empty()) {
		return failure;
	}
	for (Node *node : nodes) {
		failure = _visible(root, node, false);
		if (!failure.is_empty()) {
			return failure;
		}
	}
	const String existing_argument = p_args.get("script", "");
	const String new_argument = p_args.get("new_script", "");
	if (existing_argument.is_empty() == new_argument.is_empty()) {
		return Read::error("bad_argument", "provide exactly one of script (an existing script) or new_script (a path to create)");
	}
	SceneTreeDock *dock = SceneTreeDock::get_singleton();
	Ref<Script> script;
	String script_path;
	bool created = false;
	if (!existing_argument.is_empty()) {
		failure = Read::existing_path(existing_argument, script_path);
		if (failure.is_empty() && !ClassDB::is_parent_class(ResourceLoader::get_resource_type(script_path), "Script")) {
			failure = Read::error("bad_argument", "script is not a Script resource: " + script_path);
		}
		if (failure.is_empty()) {
			failure = Read::check_dependencies(script_path);
		}
		if (!failure.is_empty()) {
			return failure;
		}
		script = _load_attachment(script_path);
		if (script.is_null()) {
			return Read::error("load_failed", "could not load script: " + script_path);
		}
		if (!script->is_valid() || script->is_abstract()) {
			return type_refused("script_invalid", "the script is invalid or abstract: " + script_path);
		}
		const String base = script->get_instance_base_type();
		for (Node *node : nodes) {
			if (base.is_empty() || !ClassDB::is_parent_class(node->get_class(), base)) {
				Dictionary details;
				details["reason"] = "incompatible_base";
				details["node"] = address(root, node);
				details["script_base"] = base;
				details["node_type"] = node->get_class();
				return Read::error("bad_argument", vformat("script inherits %s, which %s (%s) is not", base, address(root, node), node->get_class()), details);
			}
		}
	} else {
		String file;
		failure = Read::path(new_argument, file);
		if (!failure.is_empty()) {
			return failure;
		}
		String folder;
		failure = Read::existing_path(file.get_base_dir(), folder, true);
		if (!failure.is_empty()) {
			return failure;
		}
		const String inherits = String(p_args.get("inherits", "")).is_empty() ? String(nodes[0]->get_class()) : String(p_args["inherits"]);
		String native;
		failure = _script_base(inherits, EditorNode::get_editor_data(), native);
		if (!failure.is_empty()) {
			return failure;
		}
		for (Node *node : nodes) {
			if (!ClassDB::is_parent_class(node->get_class(), native)) {
				Dictionary details;
				details["reason"] = "incompatible_base";
				details["node"] = address(root, node);
				details["script_base"] = native;
				details["node_type"] = node->get_class();
				return Read::error("bad_argument", vformat("the new script would inherit %s, which %s (%s) is not", native, address(root, node), node->get_class()), details);
			}
		}
		ScriptCreateDialog *dialog = dock->get_script_create_dialog();
		String error;
		const Error err = dialog->create_script(inherits, file, p_args.get("template", ""), script, error, &script_path);
		if (err != OK) {
			Dictionary details;
			details["reason"] = err == ERR_ALREADY_EXISTS ? "exists" : err == ERR_DOES_NOT_EXIST ? "template_not_found" : err == ERR_INVALID_PARAMETER ? "invalid" : "failed";
			const char *code = err == ERR_ALREADY_EXISTS ? "conflict" : err == ERR_UNAVAILABLE ? "unsupported" : err == ERR_DOES_NOT_EXIST || err == ERR_INVALID_PARAMETER ? "bad_argument" : "save_failed";
			return Read::error(code, error.is_empty() ? String("could not create the script") : error, details);
		}
		created = true;
	}
	List<Node *> selected;
	Array previous;
	for (Node *node : nodes) {
		selected.push_back(node);
		const Ref<Script> old = node->get_script();
		previous.push_back(old.is_valid() ? Read::resource_path(old->get_path()) : Variant());
	}
	select(nodes);
	EditorUndoRedoManager *manager = EditorUndoRedoManager::get_singleton();
	const int history_id = EditorNode::get_editor_data().get_scene_history_id(index);
	UndoRedo *undo = manager->get_or_create_history(history_id).undo_redo;
	const uint64_t version = undo->get_version();
	dock->attach_script_to_nodes(selected, script);
	if (nodes.size() > 1) {
		EditorNode::get_singleton()->get_editor_selection()->clear(); // See node_detach_script.
	}
	Array attached;
	for (Node *node : nodes) {
		const Ref<Script> current = node->get_script();
		if (current != script) {
			if (undo->get_version() != version) {
				manager->undo_history(history_id);
			}
			return Read::error("conflict", "the editor could not attach the script to " + address(root, node));
		}
		attached.push_back(address(root, node));
	}
	Dictionary result;
	result["scene"] = path;
	result["nodes"] = attached;
	result["script"] = Read::resource_path(script_path);
	result["created"] = created;
	result["previous_scripts"] = previous;
	result["history"] = "scene";
	return _save(result, path, index, p_args.get("save", true));
}

Dictionary RAHNodeTools::_detach_script(const Dictionary &p_args) {
	String path;
	int index;
	Node *root = nullptr;
	Dictionary failure = _open(p_args["scene"], path, index, root);
	if (!failure.is_empty()) {
		return failure;
	}
	failure = _script_allowed(root);
	if (!failure.is_empty()) {
		return failure;
	}
	Vector<Node *> nodes;
	failure = _nodes(root, p_args["nodes"], nodes, false);
	if (!failure.is_empty()) {
		return failure;
	}
	Array targets;
	Array detached;
	Array removed;
	for (Node *node : nodes) {
		failure = _visible(root, node, false);
		if (!failure.is_empty()) {
			return failure;
		}
		targets.push_back(node);
		const Ref<Script> existing = node->get_script();
		// A custom type keeps its own base script, as the Detach Script command does.
		const Ref<Script> base = EditorNode::get_singleton()->get_object_custom_type_base(node);
		if (existing != base) {
			detached.push_back(address(root, node));
			removed.push_back(existing.is_valid() ? Read::resource_path(existing->get_path()) : Variant());
		}
	}
	if (detached.is_empty()) {
		Dictionary details;
		details["reason"] = "no_script";
		return Read::error("bad_argument", "none of the nodes has a script to detach", details);
	}
	select(nodes);
	SceneTreeDock::get_singleton()->detach_script_from_nodes(targets);
	// Leave no multi-node selection behind: the editor would keep editing it by NodePath through
	// scene reloads and tab changes and log errors when those paths stop resolving. A single
	// selected node stays selected, as it does after the Detach Script command (M6C-D8).
	if (nodes.size() > 1) {
		EditorNode::get_singleton()->get_editor_selection()->clear();
	}
	Dictionary result;
	result["scene"] = path;
	result["nodes"] = detached;
	result["removed_scripts"] = removed;
	result["history"] = "scene";
	return _save(result, path, index, p_args.get("save", true));
}

Dictionary RAHNodeTools::_local_node(Node *p_root, const String &p_address, Node *&r_node) {
	Dictionary failure = _address(p_root, p_address, r_node);
	if (!failure.is_empty()) { return failure; }
	if (p_root->get_scene_inherited_state().is_valid() ||
			(r_node != p_root && (r_node->get_owner() != p_root || !r_node->get_scene_file_path().is_empty()))) {
		return Read::error("not_editable", "edit local nodes in the original scene");
	}
	return _editable(p_root, r_node, false);
}

Dictionary RAHNodeTools::_set_group(const Dictionary &p_args) {
	const String group = p_args["group"];
	const bool enabled = p_args["enabled"];
	if (group.is_empty() || group != group.strip_edges() || group.begins_with("_") || group.contains("\n") || group.contains("\r")) {
		return Read::error("bad_argument", "use a nonempty group without surrounding whitespace, line breaks or a reserved leading underscore");
	}
	String path;
	int index;
	Node *root = nullptr;
	Node *node = nullptr;
	Dictionary failure = _open(p_args["scene"], path, index, root);
	if (!failure.is_empty()) { return failure; }
	failure = _local_node(root, p_args["node"], node);
	if (!failure.is_empty()) { return failure; }
	List<Node::GroupInfo> groups;
	node->get_groups(&groups);
	bool member = false;
	for (const Node::GroupInfo &entry : groups) {
		if (entry.name != StringName(group)) { continue; }
		if (!entry.persistent) { return Read::error("conflict", "group membership belongs to runtime code"); }
		member = true;
	}
	Dictionary result = p_args.duplicate();
	result["changed"] = enabled != member;
	if (enabled == member) { return result; }
	EditorUndoRedoManager *manager = EditorUndoRedoManager::get_singleton();
	manager->create_action(enabled ? "Add node to group" : "Remove node from group", UndoRedo::MERGE_DISABLE, node);
	if (enabled) {
		manager->add_do_method(node, "add_to_group", group, true);
		manager->add_undo_method(node, "remove_from_group", group);
	} else {
		manager->add_do_method(node, "remove_from_group", group);
		manager->add_undo_method(node, "add_to_group", group, true);
	}
	manager->commit_action();
	result["history"] = "scene";
	return _save(result, path, index, p_args.get("save", true));
}

Dictionary RAHNodeTools::_mesh_collision(const Dictionary &p_args) {
	const String kind = p_args["kind"];
	String path;
	int index;
	Node *root = nullptr;
	Node *node = nullptr;
	Dictionary failure = _open(p_args["scene"], path, index, root);
	if (!failure.is_empty()) { return failure; }
	failure = _local_node(root, p_args["node"], node);
	if (!failure.is_empty()) { return failure; }
	MeshInstance3D *mesh = Object::cast_to<MeshInstance3D>(node);
	if (!mesh) {
		return type_refused("not_mesh", "node must be a MeshInstance3D");
	}
	failure = _parent(root, mesh);
	if (!failure.is_empty()) { return failure; }
	const String name = String(mesh->get_name()) + "_col";
	for (int i = 0; i < mesh->get_child_count(true); i++) {
		if (String(mesh->get_child(i, true)->get_name()) == name) {
			Dictionary details;
			details["reason"] = "exists";
			details["node"] = address(root, mesh->get_child(i, true));
			return Read::error("conflict", "the mesh already has a child named " + name, details);
		}
	}
	Node *body = nullptr;
	failure = rah_build_mesh_collision(mesh, kind, body);
	if (!failure.is_empty()) { return failure; }
	body->set_name(name);
	Vector<Node *> shapes;
	for (int i = 0; i < body->get_child_count(false); i++) {
		shapes.push_back(body->get_child(i, false));
	}
	EditorUndoRedoManager *manager = EditorUndoRedoManager::get_singleton();
	// Keep the scene's undo and redo stacks intact until ownership is confirmed.
	const int history_id = EditorNode::get_editor_data().get_scene_history_id(index);
	CreationHistory creation(history_id, true);
	manager->create_action_for_history(TTR("Create Collision"), history_id);
	manager->add_do_method(mesh, "add_child", body, true);
	manager->add_do_method(body, "set_owner", root);
	for (Node *shape : shapes) {
		manager->add_do_method(shape, "set_owner", root);
	}
	manager->add_do_reference(body);
	manager->add_undo_method(mesh, "remove_child", body);
	manager->commit_action();
	bool owned = body->get_parent() == mesh && body->get_owner() == root && String(body->get_name()) == name;
	for (Node *shape : shapes) {
		owned = owned && shape->get_parent() == body && shape->get_owner() == root;
	}
	if (!owned) {
		return Read::error("internal", "collision body was not inserted with scene ownership");
	}
	creation.commit(TTR("Create Collision"));
	Array shape_paths;
	for (Node *shape : shapes) {
		shape_paths.push_back(address(root, shape));
	}
	Dictionary result = p_args.duplicate();
	result["node"] = address(root, mesh);
	result["body"] = address(root, body);
	result["shapes"] = shape_paths;
	result["shape_count"] = shape_paths.size();
	result["history"] = "scene";
	return _save(result, path, index, p_args.get("save", true));
}

bool RAHNodeTools::_vector3_arg(const Variant &p_value, Vector3 &r_vector) {
	if (p_value.get_type() != Variant::ARRAY) { return false; }
	const Array values = p_value;
	if (values.size() != 3) { return false; }
	for (int i = 0; i < 3; i++) {
		const Variant::Type type = values[i].get_type();
		if (type != Variant::INT && type != Variant::FLOAT) { return false; }
		r_vector[i] = real_t(values[i]);
	}
	return r_vector.is_finite();
}

namespace {
// True for a rotation times a positive uniform scale; r_scale receives that scale.
bool uniform_basis(const Basis &p_basis, real_t &r_scale) {
	const Vector3 x = p_basis.get_column(0);
	const Vector3 y = p_basis.get_column(1);
	const Vector3 z = p_basis.get_column(2);
	r_scale = x.length();
	if (!Math::is_finite(r_scale) || r_scale <= (real_t)CMP_EPSILON || p_basis.determinant() <= 0) { return false; }
	const real_t tolerance = (real_t)1e-4 * r_scale * r_scale;
	return Math::abs(y.length_squared() - r_scale * r_scale) <= tolerance && Math::abs(z.length_squared() - r_scale * r_scale) <= tolerance &&
			Math::abs(x.dot(y)) <= tolerance && Math::abs(x.dot(z)) <= tolerance && Math::abs(y.dot(z)) <= tolerance;
}
} // namespace

Dictionary RAHNodeTools::_look_at_3d(const Dictionary &p_args) {
	Vector3 target;
	Vector3 up(0, 1, 0);
	if (!_vector3_arg(p_args.get("target", Variant()), target)) {
		return type_refused("bad_vector", "target must be an array of three finite numbers");
	}
	if (p_args.has("up") && !_vector3_arg(p_args["up"], up)) {
		return type_refused("bad_vector", "up must be an array of three finite numbers");
	}
	String path;
	int index;
	Node *root = nullptr;
	Node *node = nullptr;
	Dictionary failure = _open(p_args["scene"], path, index, root);
	if (!failure.is_empty()) { return failure; }
	failure = _local_node(root, p_args["node"], node);
	if (!failure.is_empty()) { return failure; }
	Node3D *spatial = Object::cast_to<Node3D>(node);
	if (!spatial) {
		return type_refused("not_node_3d", "node must be a Node3D");
	}
	const Transform3D local = spatial->get_transform();
	Node3D *parent = spatial->get_parent_node_3d();
	const Transform3D parent_global = parent ? parent->get_global_transform() : Transform3D();
	real_t scale = 1;
	real_t parent_scale = 1;
	if (!uniform_basis(local.basis, scale) || !uniform_basis(parent_global.basis, parent_scale)) {
		return type_refused("nonuniform", "node and parent transforms must be rotations with a positive uniform scale");
	}
	Vector3 direction = target - parent_global.xform(local.origin);
	if (!Math::is_finite(direction.length_squared()) || !Math::is_finite(up.length_squared())) {
		return type_refused("bad_vector", "target direction or up exceeds the engine's numeric range");
	}
	if (direction.is_zero_approx() || up.is_zero_approx()) {
		return type_refused("degenerate", "target must differ from the node position and up must be nonzero");
	}
	direction.normalize();
	up.normalize();
	if (direction.cross(up).length() <= real_t(1e-4)) {
		return type_refused("degenerate", "view direction and up must not be parallel");
	}
	const Basis rotation = (parent_global.basis.orthonormalized().transposed() * Basis::looking_at(direction, up)).orthonormalized();
	Transform3D aimed = local;
	aimed.basis = rotation.scaled(Vector3(scale, scale, scale));
	Dictionary result;
	result["scene"] = path;
	result["node"] = address(root, spatial);
	result["changed"] = !rotation.is_equal_approx(local.basis.orthonormalized());
	result["history"] = "scene";
	if (!bool(result["changed"])) { return result; }
	EditorUndoRedoManager *manager = EditorUndoRedoManager::get_singleton();
	manager->create_action(TTR("Look At"), UndoRedo::MERGE_DISABLE, spatial);
	manager->add_do_property(spatial, "transform", aimed);
	manager->add_undo_property(spatial, "transform", local);
	manager->commit_action();
	return _save(result, path, index, p_args.get("save", true));
}

Dictionary RAHNodeTools::_set_connection(const Dictionary &p_args) {
	const StringName signal = p_args["signal"];
	const StringName method = p_args["method"];
	const bool enabled = p_args["enabled"];
	if (signal == StringName() || method == StringName() || (!enabled && (p_args.has("deferred") || p_args.has("one_shot")))) {
		return Read::error("bad_argument", "signal and method are required. Supply flags only when connecting");
	}
	String path;
	int index;
	Node *root = nullptr;
	Node *from = nullptr;
	Node *to = nullptr;
	Dictionary failure = _open(p_args["scene"], path, index, root);
	if (!failure.is_empty()) { return failure; }
	failure = _local_node(root, p_args["from"], from);
	if (!failure.is_empty()) { return failure; }
	failure = _local_node(root, p_args["to"], to);
	if (!failure.is_empty()) { return failure; }

	const Callable callback(to, method);
	uint32_t flags = CONNECT_PERSIST;
	if (bool(p_args.get("deferred", false))) { flags |= CONNECT_DEFERRED; }
	if (bool(p_args.get("one_shot", false))) { flags |= CONNECT_ONE_SHOT; }
	bool connected = false;
	List<Object::Connection> outgoing;
	from->get_signal_connection_list(signal, &outgoing);
	for (const Object::Connection &entry : outgoing) {
		if (*entry.callable.get_base_comparator() != callback) { continue; }
		if (entry.callable != callback || !(entry.flags & CONNECT_PERSIST) ||
				(entry.flags & ~(CONNECT_PERSIST | CONNECT_DEFERRED | CONNECT_ONE_SHOT))) {
			return Read::error("conflict", "cannot edit a bound, inherited, transient or specialized connection");
		}
		if (enabled && flags != entry.flags) { return Read::error("conflict", "disconnect first to change connection flags"); }
		flags = entry.flags;
		connected = true;
	}
	// Non-tool scripts use placeholders in the editor. Inspect their declarations
	// without instantiating them or calling the receiver.
	List<MethodInfo> signals;
	from->get_signal_list(&signals);
	const MethodInfo *declaration = nullptr;
	for (const MethodInfo &info : signals) {
		if (info.name == signal) { declaration = &info; break; }
	}
	if (!declaration && (enabled || !connected)) { return Read::error("bad_argument", "unknown signal"); }
	if (enabled) {
		MethodInfo info;
		for (Ref<Script> receiver = to->get_script(); receiver.is_valid(); receiver = receiver->get_base_script()) {
			if (receiver->has_method(method)) { info = receiver->get_method_info(method); break; }
		}
		if (info.name.is_empty() && !ClassDB::get_method_info(to->get_class(), method, &info)) {
			return Read::error("bad_argument", "unknown target method");
		}
		const int count = declaration->arguments.size();
		if ((info.flags & (METHOD_FLAG_STATIC | METHOD_FLAG_VIRTUAL)) ||
				count < info.arguments.size() - info.default_arguments.size() ||
				(count > info.arguments.size() && !(info.flags & METHOD_FLAG_VARARG))) {
			return Read::error("bad_argument", "target must be an instance method accepting the signal's argument count");
		}
		for (int i = 0; i < count && i < info.arguments.size(); i++) {
			const Variant::Type sent = declaration->arguments[i].type;
			const Variant::Type received = info.arguments[i].type;
			if (sent != Variant::NIL && received != Variant::NIL && !Variant::can_convert_strict(sent, received)) {
				return Read::error("bad_argument", "incompatible signal argument " + itos(i + 1));
			}
		}
	}
	Dictionary result = p_args.duplicate();
	result["changed"] = connected != enabled;
	result["flags"] = flags;
	if (enabled == connected) { return result; }
	EditorUndoRedoManager *manager = EditorUndoRedoManager::get_singleton();
	manager->create_action(enabled ? "Connect signal" : "Disconnect signal", UndoRedo::MERGE_DISABLE, from);
	if (enabled) {
		manager->add_do_method(from, "connect", signal, callback, flags);
		manager->add_undo_method(from, "disconnect", signal, callback);
	} else {
		manager->add_do_method(from, "disconnect", signal, callback);
		manager->add_undo_method(from, "connect", signal, callback, flags);
	}
	manager->commit_action();
	result["history"] = "scene";
	return _save(result, path, index, p_args.get("save", true));
}

void RAHNodeTools::_register_scene_tools(RAHRegistry *p_registry) {
	Dictionary common;
	common["scene"] = field("string", "", "Scene res:// path; opened and made current before editing.");
	common["save"] = field("boolean", true, "Save through the editor; false leaves unsaved edits.");
	for (const String &name : { "node_duplicate", "node_change_type", "node_save_branch", "node_attach_script", "node_detach_script", "node_set_group", "node_set_connection", "mesh_create_collision", "node_look_at_3d", "navigation_bake_3d", "navigation_path_3d", "skeleton_info_3d", "animation_library_import" }) {
		Dictionary properties = common.duplicate(true);
		Array required{ "scene" };
		Callable handler;
		String description;
		bool destructive = false;
		if (name == "node_set_group" || name == "node_set_connection") {
			properties["enabled"] = field("boolean", true, "True adds, false removes.");
			required.push_back("enabled");
			if (name == "node_set_group") {
				properties["node"] = field("string", ".", "Local node relative to the root.");
				properties["group"] = field("string", "", "Persistent group name.");
				required.append_array(Array{ "node", "group" });
				handler = callable_mp(this, &RAHNodeTools::_set_group);
				description = "Set persistent membership of a local node in one group. Returns changed. One scene undo action per change.";
			} else {
				properties["from"] = field("string", ".", "Local emitter relative to the root.");
				properties["to"] = field("string", ".", "Local receiver relative to the root.");
				properties["signal"] = field("string", "", "Declared signal name.");
				properties["method"] = field("string", "", "Existing receiver method.");
				properties["deferred"] = field("boolean", false, "Call deferred.");
				properties["one_shot"] = field("boolean", false, "Disconnect after one emission.");
				required.append_array(Array{ "from", "signal", "to", "method" });
				handler = callable_mp(this, &RAHNodeTools::_set_connection);
				description = "Connect or disconnect a persistent, unbound signal between local nodes. Checks argument count. Supply flags only when connecting. One scene undo action per change.";
			}
		} else if (name == "skeleton_info_3d") {
			properties.erase("save");
			properties["node"] = field("string", ".", "Skeleton3D path relative to the scene root.");
			required.push_back("node");
			handler = callable_mp(this, &RAHNodeTools::_skeleton_info_3d);
			description = "Open a scene and inspect a Skeleton3D, including inside a model instance. Returns bone_count and bones with index, name, parent index (-1 for a root), local rest and current local pose. Does not play or save.";
		} else if (name == "animation_library_import") {
			properties["player"] = field("string", "", "Local destination AnimationPlayer path relative to the scene root.");
			properties["source"] = field("string", "", "AnimationPlayer inside a scene instance, relative to the scene root.");
			properties["library"] = field("string", "", "New nonempty library name on the destination.");
			required.append_array(Array{ "player", "source", "library" });
			handler = callable_mp(this, &RAHNodeTools::_animation_library_import);
			description = "Copy an instanced player's default animation library into a local player in one undo step. Rebase uncompressed 3D transform tracks to the same nodes and bones. Returns full animation names. Never replaces an existing library.";
		} else if (name == "navigation_bake_3d") {
			properties["node"] = field("string", ".", "Local NavigationRegion3D relative to the scene root.");
			required.push_back("node");
			handler = callable_mp(this, &RAHNodeTools::_navigation_bake_3d);
			description = "Bake child geometry into a new built-in NavigationMesh in one undo step. Uses the region's current bake settings or defaults and leaves shared resources untouched. Returns vertex_count and polygon_count.";
		} else if (name == "navigation_path_3d") {
			properties.erase("save");
			properties["node"] = field("string", ".", "NavigationRegion3D relative to the scene root.");
			for (const String &key : { "start", "end" }) {
				Dictionary point = field("array", Array(), "World-space " + key + " point [x, y, z].");
				point.erase("default");
				Dictionary number;
				number["type"] = "number";
				point["items"] = number;
				properties[key] = point;
			}
			properties["tolerance"] = field("number", 0.5, "Maximum distance from each requested endpoint to the route, in world units.");
			required.append_array(Array{ "node", "start", "end" });
			handler = callable_mp(this, &RAHNodeTools::_navigation_path_3d);
			description = "Open a scene and query one enabled region's current baked mesh in isolation, including unsaved edits. Returns reachable, path and distance. Check reachable because a disconnected destination can yield a partial path. Does not save.";
		} else if (name == "node_look_at_3d") {
			properties["node"] = field("string", ".", "Local Node3D relative to the root.");
			Dictionary vector;
			vector["type"] = "array";
			Dictionary number;
			number["type"] = "number";
			vector["items"] = number;
			Dictionary target = vector.duplicate(true);
			target["description"] = "World-space point [x, y, z] to aim the node's -Z axis at.";
			properties["target"] = target;
			Dictionary up_axis = vector.duplicate(true);
			up_axis["default"] = Array{ 0, 1, 0 };
			up_axis["description"] = "World-space up direction [x, y, z].";
			properties["up"] = up_axis;
			required.append_array(Array{ "node", "target" });
			handler = callable_mp(this, &RAHNodeTools::_look_at_3d);
			description = "Aim a local Node3D's -Z axis at a world-space target in one scene undo step. Keeps position and uniform scale. Requires a distinct target, a nonparallel up direction and positive uniform node and parent scales. Returns changed=false without saving if already aimed.";
		} else if (name == "mesh_create_collision") {
			properties["node"] = field("string", ".", "Local MeshInstance3D relative to the root; the root or an editable local child.");
			Dictionary kind = field("string", "trimesh", "Collision shape kind.");
			kind.erase("default");
			kind["enum"] = Array{ "trimesh", "convex", "multiple_convex" };
			properties["kind"] = kind;
			required.append_array(Array{ "node", "kind" });
			handler = callable_mp(this, &RAHNodeTools::_mesh_collision);
			description = "Create a StaticBody3D named <mesh>_col with collision shapes under a MeshInstance3D, as the mesh editor's Create Collision does, in one scene undo action. Returns body, shapes and shape_count. An existing <mesh>_col child is conflict (exists); non-mesh nodes are bad_argument (not_mesh); inherited, foreign or instanced nodes are not_editable.";
		} else if (name == "node_save_branch") {
			properties["node"] = field("string", ".", "Branch root path relative to the scene root.");
			properties["path"] = field("string", "", "New scene res:// path ending in .tscn or .scn; the folder must exist.");
			properties["overwrite"] = field("boolean", false, "Replace an existing scene file at path, as confirming the file dialog's overwrite prompt does.");
			properties["reset_position"] = field("boolean", true, "Reset the saved root's position (Node2D, Node3D), as the file dialog's Reset Position option.");
			properties["reset_rotation"] = field("boolean", false, "Reset the saved root's rotation.");
			properties["reset_scale"] = field("boolean", false, "Reset the saved root's scale.");
			required.append_array(Array{ "node", "path" });
			handler = callable_mp(this, &RAHNodeTools::_save_branch);
			description = "Save a branch as a new scene and replace it with an instance of it (Save Branch as Scene), in one Replace with Branch Scene undo action. The new scene file is written immediately; editor undo restores the branch but leaves the file. Refusals: root, instanced or inherited branches (not_editable), an open scene, an existing file without overwrite, or a cycle (conflict), a path outside res:// (bad_path).";
			destructive = true;
		} else {
			if (name == "node_attach_script") {
				properties["nodes"] = field("array", Array(), "Nonempty relative node paths; descendants of selected ancestors are reduced as the editor's selection does.");
				properties["script"] = field("string", "", "Existing script res:// path to attach; use script or new_script.");
				properties["new_script"] = field("string", "", "res:// path of a new script to create from a template and attach; the file must not exist. The file name follows the project's script naming setting; read result.script.");
				properties["inherits"] = field("string", "", "Base for a new script: a class, script class or quoted script path. Default: the first node's class.");
				properties["template"] = field("string", "", "Template name for a new script, such as Default or Empty; empty selects the dialog's default.");
				required.append_array(Array{ "nodes" });
				handler = callable_mp(this, &RAHNodeTools::_attach_script);
				description = "Attach an existing script, or create one from a template without the Script Create dialog, with the Attach Script undo action and property carry-over. Incompatible bases return bad_argument (incompatible_base); a new script over an existing file is conflict (exists).";
			} else if (name == "node_detach_script") {
				properties["nodes"] = field("array", Array(), "Nonempty relative node paths; every listed node is processed.");
				required.append_array(Array{ "nodes" });
				handler = callable_mp(this, &RAHNodeTools::_detach_script);
				description = "Detach scripts (custom types keep their own base script) with the Detach Script undo action. Nodes without a script are skipped; none to detach is bad_argument (no_script).";
			} else if (name == "node_change_type") {
				properties["nodes"] = field("array", Array(), "Nonempty relative node paths; descendants of selected ancestors are reduced.");
				properties["type"] = field("string", "", "New Node type, script class or registered add-on custom type; CreateDialog filtering applies.");
				required.append_array(Array{ "nodes", "type" });
				handler = callable_mp(this, &RAHNodeTools::_change_type);
				description = "Change node types (Change Type) keeping changed storage properties, persistent connections, groups and children, in one Change type of node(s) undo action. The root may change; instanced scenes and foreign or inherited nodes are refused (not_editable).";
			} else {
				properties["nodes"] = field("array", Array(), "Nonempty relative node paths; descendants of selected ancestors are reduced. The root is refused.");
				handler = callable_mp(this, &RAHNodeTools::_duplicate);
				required.append_array(Array{ "nodes" });
				description = "Duplicate nodes as the editor does (signals, groups, scripts, instancing), inserted after the last selected sibling with serial names, in one Duplicate Node(s) undo action. NodePaths and animation tracks are not rewritten, as in the editor. Root, internal and non-editable-instance nodes are not_editable.";
			}
		}
		Dictionary schema;
		schema["type"] = "object";
		schema["properties"] = properties;
		schema["required"] = required;
		Dictionary annotations;
		annotations["readOnlyHint"] = false;
		annotations["destructiveHint"] = destructive;
		annotations["idempotentHint"] = name == "navigation_path_3d" || name == "skeleton_info_3d";
		annotations["openWorldHint"] = false;
		Dictionary descriptor;
		descriptor["name"] = name;
		descriptor["description"] = description;
		descriptor["input_schema"] = schema;
		descriptor["annotations"] = annotations;
		descriptor["contexts"] = RAHLive::contexts(name);
		p_registry->register_core_tool(descriptor, handler);
	}
}

void RAHNodeTools::register_tools(RAHRegistry *p_registry) {
	Dictionary common;
	common["scene"] = field("string", "", "Scene res:// path; opened and made current before editing.");
	common["save"] = field("boolean", true, "Save through the editor; false leaves unsaved edits.");
	for (const String &name : { "node_add", "node_instance", "node_rename", "node_reparent", "node_delete" }) {
		Dictionary properties = common.duplicate(true);
		Array required{ "scene" };
		Callable handler;
		String description;
		if (name == "node_add" || name == "node_instance") {
			properties["parent"] = field("string", ".", "Parent path relative to scene root.");
		}
		if (name == "node_add") {
			properties["type"] = field("string", "", "Built-in Node, script class or registered add-on custom type; CreateDialog filtering applies.");
			properties["name"] = field("string", "", "Optional node name; a leading % enables scene unique naming.");
			required.push_back("type");
			handler = callable_mp(this, &RAHNodeTools::_add);
			description = "Add a node with editor naming, ownership, Control sizing and auto-created properties. Optional name is part of the same Create Node undo action. Disabled scene-tree profiles return not_editable (profile).";
		} else if (name == "node_instance") {
			properties["path"] = field("string", "", "One .tscn/.scn res:// path; use path or paths.");
			properties["paths"] = field("array", Array(), "Nonempty scene paths; all instantiated or none.");
			properties["index"] = field("integer", -1, "Index among current parent children; -1 appends.");
			handler = callable_mp(this, &RAHNodeTools::_instance);
			description = "Instance scenes with the editor's cyclic check, naming, ownership and one Instantiate Scene(s) undo action. Cycles return conflict (cyclic).";
		} else if (name == "node_rename") {
			properties["node"] = field("string", ".", "Node path relative to scene root.");
			properties["name"] = field("string", "", "Nonempty valid name; % enables unique naming. Sibling collisions receive a serial name.");
			required.append_array(Array{ "node", "name" });
			handler = callable_mp(this, &RAHNodeTools::_rename);
			description = "Rename with editor NodePath and animation-track fix-ups. Same-name % enablement uses global history; ordinary rename uses scene history. Invalid names return bad_argument; unique collisions return conflict.";
		} else {
			properties["nodes"] = field("array", Array(), "Nonempty relative node paths; duplicates refused, descendants of selected ancestors reduced.");
			required.push_back("nodes");
			if (name == "node_reparent") {
				properties["new_parent"] = field("string", ".", "Destination relative to scene root.");
				properties["index"] = field("integer", -1, "Index among destination children before the move; -1 appends.");
				properties["keep_global_transform"] = field("boolean", true, "Preserve global transform as in the Reparent dialog.");
				required.push_back("new_parent");
				handler = callable_mp(this, &RAHNodeTools::_reparent);
				description = "Reparent with editor owners, NodePath and animation-track fix-ups and one Reparent Node undo action. Invalid indices or descendant destinations return bad_argument.";
			} else {
				properties["delete_animation_tracks"] = field("boolean", true, "Remove related animation tracks and rewrite NodePaths, as the delete checkbox does.");
				handler = callable_mp(this, &RAHNodeTools::_delete);
				description = "Delete nodes with editor track cleanup and one Remove Node(s) undo action. Root deletion is refused. Foreign, inherited, internal and root nodes return not_editable with reason.";
			}
		}
		Dictionary schema;
		schema["type"] = "object";
		schema["properties"] = properties;
		schema["required"] = required;
		Dictionary annotations;
		annotations["readOnlyHint"] = false;
		annotations["destructiveHint"] = name == "node_delete";
		annotations["idempotentHint"] = false;
		annotations["openWorldHint"] = false;
		Dictionary descriptor;
		descriptor["name"] = name;
		descriptor["description"] = description;
		descriptor["input_schema"] = schema;
		descriptor["annotations"] = annotations;
		descriptor["contexts"] = RAHLive::contexts(name);
		p_registry->register_core_tool(descriptor, handler);
	}
	_register_scene_tools(p_registry);
}
