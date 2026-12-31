/**************************************************************************/
/*  rah_file_tools.h                                                      */
/**************************************************************************/
/*  Redot Application Harness (RAH). MIT License. See LICENSE.            */
/**************************************************************************/

#pragma once

#include "core/object/class_db.h"

class RAHRegistry;
class RAHWriteTools;

// file_move, file_rename, file_duplicate and file_delete: the FileSystem dock's operations with
// explicit paths (patches 0024-0026), so UIDs, sidecars, dependents, open scenes and project
// settings are fixed up the way the dock fixes them. The write pipeline records every touched file.
class RAHFileTools : public Object {
	GDCLASS(RAHFileTools, Object);
	friend struct RAHFileToolsTestAccess;

	struct Item {
		String path; // Normalized, without a trailing slash.
		bool folder = false;
	};

	static Dictionary _refused(const String &p_code, const String &p_reason, const String &p_message, const Dictionary &p_details = Dictionary());
	static bool _protected(const String &p_path);
	static bool _inside(const String &p_path, const String &p_folder);
	static Dictionary _item(const Variant &p_input, Item &r_item, bool p_destructive = true);
	static String _protected_descendant(const String &p_folder);
	static bool _sidecar_name(const String &p_name);
	static RAHWriteTools *_pipeline();
	static void _forget(const Vector<String> &p_files, const Vector<String> &p_folders);
	static bool _inject_dock_failure();
	static Dictionary _items(const Array &p_inputs, Vector<Item> &r_items);
	static Dictionary _new_name(const String &p_name, bool p_file, const String &p_old_name, String &r_name);
	static Dictionary _part_names(const String &p_path);
	static String _folder_argument(const Item &p_item);
	static Array _text_references(const Vector<String> &p_paths, Dictionary &r_scan);
	static Dictionary _scene_changes(const Vector<String> &p_before);
	static Vector<String> _open_scenes();
	static Dictionary _fail(const Vector<String> &p_errors, const String &p_what);
	static Dictionary _partial_failure(const Vector<String> &p_errors, const String &p_what, const HashMap<String, String> &p_files, const Dictionary &p_scenes);
	static void _file_map(const HashMap<String, String> &p_files, Dictionary &r_result);
	Dictionary _move(const Dictionary &p_args);
	Dictionary _rename(const Dictionary &p_args);
	Dictionary _duplicate(const Dictionary &p_args);
	Dictionary _delete(const Dictionary &p_args);

protected:
	static void _bind_methods() {}

public:
	void register_tools(RAHRegistry *p_registry);
};
