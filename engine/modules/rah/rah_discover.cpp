/**************************************************************************/
/*  Redot Application Harness (RAH). MIT License. See LICENSE.            */
/**************************************************************************/

#include "rah_discover.h"

#include "core/config/project_settings.h"
#include "core/input/input_map.h"
#include "core/object/script_language.h"
#include "modules/modules_enabled.gen.h"
#include "scene/2d/node_2d.h"
#include "scene/3d/node_3d.h"
#include "scene/gui/label.h"
#include "scene/main/viewport.h"
#ifdef MODULE_GDSCRIPT_ENABLED
#include "modules/gdscript/gdscript.h"
#endif

namespace {
constexpr int MAX_NODES = 256;
constexpr int MAX_ACTIONS = 64;
constexpr int MAX_PATHS = 64;
constexpr int MAX_PATH_LENGTH = 512; // The probe path limit in RAHGamePlan.

struct Entry {
	Node *node = nullptr;
	String path;
};

bool scalar(Variant::Type p_type) {
	return p_type == Variant::BOOL || p_type == Variant::INT || p_type == Variant::FLOAT || p_type == Variant::STRING;
}

#ifdef MODULE_GDSCRIPT_ENABLED
// Ask the script, not the node: Node::get_property_list can call a project's
// _get_property_list. A variable with a getter is skipped because reading it runs code.
void script_scalars(const Entry &p_entry, const GDScript *p_script, PackedStringArray &r_paths) {
	if (!p_script->is_valid()) { return; }
	List<PropertyInfo> properties;
	p_script->get_script_property_list(&properties);
	for (const PropertyInfo &property : properties) {
		if (!(property.usage & PROPERTY_USAGE_SCRIPT_VARIABLE) || property.name.begins_with("_")) { continue; }
		const auto *member = p_script->debug_get_member_indices().getptr(property.name);
		if (!member || member->getter != StringName()) { continue; }
		// `var x = 0` declares no type, so use the type of the stored value.
		const Variant::Type type = property.type == Variant::NIL ? p_entry.node->get(property.name).get_type() : property.type;
		if (scalar(type)) { r_paths.push_back(p_entry.path + ":" + property.name); }
	}
}
#endif

Array project_actions(bool &r_truncated) {
	Array actions;
	const ProjectSettings *settings = ProjectSettings::get_singleton();
	for (const KeyValue<StringName, InputMap::Action> &action : InputMap::get_singleton()->get_action_map()) {
		// Engine defaults stay built in even when the project overrides their events.
		const String setting = "input/" + String(action.key);
		if (!settings->has_setting(setting) || settings->is_builtin_setting(setting)) { continue; }
		if (actions.size() == MAX_ACTIONS) {
			r_truncated = true;
			break;
		}
		actions.push_back(String(action.key));
	}
	return actions;
}
} // namespace

Dictionary rah_discover(Node *p_scene) {
	bool truncated = false;
	Dictionary scripts;
	PackedStringArray scalars, positions, labels;
	Vector<Entry> entries;
	if (p_scene) { entries.push_back({ p_scene, "." }); }
	// Breadth first, in tree order, so the main scene's own state comes first.
	for (int i = 0; i < entries.size(); i++) {
		const Entry entry = entries[i];
		const Ref<Script> script = entry.node->get_script();
		String script_path;
		if (script.is_valid()) {
			script_path = script->get_path();
#ifdef MODULE_GDSCRIPT_ENABLED
			const GDScript *gdscript = Object::cast_to<GDScript>(script.ptr());
			if (gdscript) { script_path = gdscript->get_script_path(); } // Also set for inner classes.
			if (gdscript && script_path.begins_with("res://")) { script_scalars(entry, gdscript, scalars); }
#endif
		}
		if (script_path.begins_with("res://")) {
			// A script embedded in a scene has no source file of its own.
			if (!script_path.contains("::")) { scripts[entry.path] = script_path; }
			const bool spatial = Object::cast_to<Node3D>(entry.node) != nullptr;
			if (spatial || Object::cast_to<Node2D>(entry.node)) {
				positions.push_back(entry.path + ":position:x");
				positions.push_back(entry.path + ":position:y");
				if (spatial) { positions.push_back(entry.path + ":position:z"); }
			}
		}
		if (Object::cast_to<Label>(entry.node)) { labels.push_back(entry.path + ":text"); }

		const int children = entry.node->get_child_count(false);
		for (int j = 0; j < children; j++) {
			Node *child = entry.node->get_child(j, false);
			const String name = child->get_name();
			// Generated @Name@id names are not stable between runs. Other viewports are separate views.
			if (name.begins_with("@") || name.contains("\\") || child->is_queued_for_deletion() || Object::cast_to<Viewport>(child)) { continue; }
			if (entries.size() == MAX_NODES) {
				truncated = true;
				break;
			}
			entries.push_back({ child, i == 0 ? name : entry.path + "/" + name });
		}
	}

	Array paths;
	for (const PackedStringArray &group : { scalars, positions, labels }) {
		for (const String &path : group) {
			if (path.length() > MAX_PATH_LENGTH || paths.size() == MAX_PATHS) {
				truncated = true;
				continue;
			}
			paths.push_back(path);
		}
	}

	Dictionary result;
	result["actions"] = project_actions(truncated);
	result["paths"] = paths;
	result["scripts"] = scripts;
	result["truncated"] = truncated;
	return result;
}
