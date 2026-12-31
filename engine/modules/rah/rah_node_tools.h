/**************************************************************************/
/*  rah_node_tools.h                                                      */
/**************************************************************************/
/*  Redot Application Harness (RAH). MIT License. See LICENSE.            */
/**************************************************************************/

#pragma once

#include "core/object/object.h"
#include "core/object/ref_counted.h"
#include "editor/settings/editor_feature_profile.h"

class EditorData;
class Node;
class RAHRegistry;
class Script;

class RAHNodeTools : public Object {
	GDCLASS(RAHNodeTools, Object);
	friend struct RAHNodeToolsTestAccess;
	friend class RAHGeneratedTools;
	friend class RAHAnimationTools;
	friend class RAHArtTools;
	friend class RAHTileTools;
	friend class RAHWriteTools;

	static Dictionary _instantiate(const String &p_type, Node *&r_node);

	static Dictionary _address(Node *p_root, const String &p_address, Node *&r_node);
	static Dictionary _nodes(Node *p_root, const Array &p_addresses, Vector<Node *> &r_nodes, bool p_reduce = true);
	static Dictionary _name(Node *p_root, Node *p_node, Node *p_parent, const String &p_name);
	static Dictionary _type(const String &p_type, EditorData &p_data, const Ref<EditorFeatureProfile> &p_profile, bool &r_custom, String &r_type);
	static Dictionary _open(const String &p_scene, String &r_path, int &r_index, Node *&r_root);
	static Dictionary _editable(Node *p_root, Node *p_node, bool p_refuse_root);
	static Dictionary _parent(Node *p_root, Node *p_node);
	static Dictionary _visible(Node *p_root, Node *p_node, bool p_refuse_root);
	static Dictionary _script_allowed(Node *p_root);
	static Dictionary _script_base(const String &p_inherits, EditorData &p_data, String &r_native);
	static bool _branch_cycle(Node *p_node, const String &p_target);
	static Dictionary _save(Dictionary p_result, const String &p_path, int p_index, bool p_save);
	Dictionary _add(const Dictionary &p_args);
	Dictionary _instance(const Dictionary &p_args);
	Dictionary _rename(const Dictionary &p_args);
	Dictionary _reparent(const Dictionary &p_args);
	Dictionary _delete(const Dictionary &p_args);
	Dictionary _duplicate(const Dictionary &p_args);
	Dictionary _change_type(const Dictionary &p_args);
	Dictionary _save_branch(const Dictionary &p_args);
	static Ref<Script> _load_attachment(const String &p_path);
	Dictionary _attach_script(const Dictionary &p_args);
	Dictionary _detach_script(const Dictionary &p_args);
	Dictionary _set_group(const Dictionary &p_args);
	Dictionary _set_connection(const Dictionary &p_args);
	Dictionary _mesh_collision(const Dictionary &p_args);
	Dictionary _look_at_3d(const Dictionary &p_args);
	static bool _vector3_arg(const Variant &p_value, Vector3 &r_vector);
	Dictionary _skeleton_info_3d(const Dictionary &p_args);
	Dictionary _animation_library_import(const Dictionary &p_args);
	Dictionary _navigation_bake_3d(const Dictionary &p_args);
	Dictionary _navigation_path_3d(const Dictionary &p_args);
	static Dictionary _local_node(Node *p_root, const String &p_address, Node *&r_node);
	void _register_scene_tools(RAHRegistry *p_registry);

protected:
	static void _bind_methods() {}

public:
	void register_tools(RAHRegistry *p_registry);
};
