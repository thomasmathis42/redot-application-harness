/**************************************************************************/
/*  rah_file_tools.cpp                                                    */
/**************************************************************************/
/*  Redot Application Harness (RAH). MIT License. See LICENSE.            */
/**************************************************************************/

#include "rah_file_tools.h"

#include "rah_read_support.h"
#include "rah_registry.h"
#include "rah_write_tools.h"

#include "core/config/project_settings.h"
#include "core/io/dir_access.h"
#include "core/io/file_access.h"
#include "core/io/resource_loader.h"
#include "core/io/resource_uid.h"
#include "editor/docks/filesystem_dock.h"
#include "editor/editor_data.h"
#include "editor/editor_node.h"
#include "editor/file_system/editor_file_system.h"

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

bool exists(const String &p_path) {
	return FileAccess::exists(p_path) || DirAccess::exists(p_path);
}

String slashed(const String &p_path) {
	return p_path.ends_with("/") ? p_path : p_path + "/";
}

// The limits of the reference scan (E26), reported with its result.
constexpr int64_t MAX_SCANNED_BYTES = 1024 * 1024;
constexpr int MAX_SCANNED_FILES = 3000;
constexpr int MAX_SCANNED_PATHS = 300;
constexpr int MAX_REFERENCES = 100;
constexpr int MAX_LISTED = 500;
constexpr int MAX_SKIPPED_LISTED = 50;

struct ScanState {
	HashSet<String> olds;
	Array found;
	Array skipped;
	int skipped_total = 0;
	int files = 0;
	String stopped; // Which limit ended the scan early: "files" or "references".
};

bool is_name_char(char32_t p_char) {
	return (p_char >= 'a' && p_char <= 'z') || (p_char >= 'A' && p_char <= 'Z') || (p_char >= '0' && p_char <= '9') || p_char == '_' || p_char == '-' || p_char == '.';
}

void add_reference(ScanState &r_state, HashSet<String> &r_reported, const String &p_file, const String &p_old, const String &p_text, int p_at, const String &p_spelling) {
	if (r_reported.has(p_old)) {
		return;
	}
	if (r_state.found.size() >= MAX_REFERENCES) {
		r_state.stopped = "references";
		return;
	}
	r_reported.insert(p_old);
	Dictionary item;
	item["file"] = p_file;
	item["path"] = p_old;
	item["line"] = p_text.substr(0, p_at).count("\n") + 1;
	if (!p_spelling.is_empty()) {
		item["spelling"] = p_spelling;
	}
	r_state.found.push_back(item);
}

// Quoted literals that are not complete resource paths, resolved against the folder of the file that holds
// them (how a script's preload("../x.tres") reads); a literal that names a moved file is a reference.
void scan_relative_literals(const String &p_text, const String &p_file, ScanState &r_state, HashSet<String> &r_reported) {
	const String folder = p_file.get_base_dir();
	const int length = p_text.length();
	int i = 0;
	while (i < length && r_state.stopped.is_empty()) {
		const char32_t quote = p_text[i];
		if (quote != '"' && quote != '\'') {
			i++;
			continue;
		}
		int j = i + 1;
		bool closed = false;
		while (j < length) {
			const char32_t c = p_text[j];
			if (c == '\\' && j + 1 < length) {
				j += 2;
				continue;
			}
			if (c == quote) {
				closed = true;
				break;
			}
			if (c == '\n') {
				break;
			}
			j++;
		}
		if (!closed) {
			i++;
			continue;
		}
		const String literal = p_text.substr(i + 1, j - i - 1);
		const int at = i + 1;
		i = j + 1;
		if (literal.is_empty() || literal.length() > 300 || literal.contains("://") || literal.contains_char('\\') || literal.begins_with("/")) {
			continue;
		}
		const String resolved = folder.path_join(literal).simplify_path();
		if (resolved.begins_with("res://") && r_state.olds.has(resolved)) {
			add_reference(r_state, r_reported, p_file, resolved, p_text, at, literal);
		}
	}
}

void scan_folder(const String &p_folder, const Vector<String> &p_paths, ScanState &r_state) {
	Ref<DirAccess> directory = DirAccess::open(p_folder);
	if (directory.is_null()) {
		return;
	}
	Vector<String> folders;
	Vector<String> files;
	directory->list_dir_begin();
	for (String name = directory->get_next(); !name.is_empty(); name = directory->get_next()) {
		if (name.begins_with(".")) {
			continue;
		}
		if (directory->current_is_dir()) {
			folders.push_back(name);
		} else {
			files.push_back(name);
		}
	}
	directory->list_dir_end();
	folders.sort();
	files.sort();
	static const char *extensions[] = { "gd", "gdshader", "gdshaderinc", "cfg", "json", "txt", "md", "csv", "tscn", "tres", "godot", nullptr };
	// Scenes and resources spell their dependencies as full resource paths only.
	static const char *literal_extensions[] = { "gd", "gdshader", "gdshaderinc", "cfg", "json", "txt", "md", "csv", nullptr };
	for (const String &name : files) {
		const String extension = name.get_extension().to_lower();
		bool listed = false;
		bool literal = false;
		for (int i = 0; extensions[i]; i++) {
			listed = listed || extension == extensions[i];
		}
		for (int i = 0; literal_extensions[i]; i++) {
			literal = literal || extension == literal_extensions[i];
		}
		const String path = p_folder.path_join(name);
		if (!listed || path == "res://addons/rah_bridge" || path.begins_with("res://addons/rah_bridge/")) {
			continue;
		}
		Ref<FileAccess> file = FileAccess::open(path, FileAccess::READ);
		if (file.is_null() || int64_t(file->get_length()) > MAX_SCANNED_BYTES) {
			// A file the scan cannot read in full is named, not skipped silently.
			r_state.skipped_total++;
			if (r_state.skipped.size() < MAX_SKIPPED_LISTED) {
				r_state.skipped.push_back(path);
			}
			continue;
		}
		if (r_state.files >= MAX_SCANNED_FILES) {
			r_state.stopped = "files";
			return;
		}
		r_state.files++;
		const String text = file->get_as_text();
		HashSet<String> reported;
		for (const String &old : p_paths) {
			int from = 0;
			while (true) {
				const int at = text.find(old, from);
				if (at < 0) {
					break;
				}
				from = at + old.length();
				const char32_t next = from < text.length() ? text[from] : 0;
				if (is_name_char(next)) {
					continue;
				}
				add_reference(r_state, reported, path, old, text, at, String());
				if (!r_state.stopped.is_empty()) {
					return;
				}
				break;
			}
		}
		if (literal) {
			scan_relative_literals(text, path, r_state, reported);
			if (!r_state.stopped.is_empty()) {
				return;
			}
		}
	}
	for (const String &name : folders) {
		scan_folder(p_folder.path_join(name), p_paths, r_state);
		if (!r_state.stopped.is_empty()) {
			return;
		}
	}
}
} // namespace

Dictionary RAHFileTools::_refused(const String &p_code, const String &p_reason, const String &p_message, const Dictionary &p_details) {
	Dictionary details = p_details.duplicate();
	details["reason"] = p_reason;
	return Read::error(p_code, p_message, details);
}

bool RAHFileTools::_protected(const String &p_path) {
	const String lower = p_path.to_lower();
	return lower == "res://project.godot" || lower == "res://addons/rah_bridge" || lower.begins_with("res://addons/rah_bridge/");
}

bool RAHFileTools::_inside(const String &p_path, const String &p_folder) {
	return p_path.begins_with(p_folder == "res://" ? p_folder : p_folder + "/");
}

// The protected path a folder holds, if any: moving, renaming or deleting the folder would carry the bridge
// add-on (or project.godot) with it. Only an installed bridge counts; the folder may be named like its parent.
String RAHFileTools::_protected_descendant(const String &p_folder) {
	const String lower = p_folder.to_lower();
	const String bridge = "res://addons/rah_bridge";
	if (_inside(bridge, lower) && DirAccess::exists(bridge)) {
		return bridge;
	}
	return String();
}

// Sidecars (.import, .uid) are created, moved and removed with their file; they are never a target.
bool RAHFileTools::_sidecar_name(const String &p_name) {
	const String extension = p_name.get_extension().to_lower();
	return extension == "import" || extension == "uid";
}

RAHWriteTools *RAHFileTools::_pipeline() {
	RAHRegistry *registry = RAHRegistry::get_singleton();
	return registry ? registry->get_write_pipeline() : nullptr;
}

// Forget the cached time stamps of everything a call may replace, before the dock touches it, on every path:
// a file renamed over another of the same size and time must be hashed again, success or not.
void RAHFileTools::_forget(const Vector<String> &p_files, const Vector<String> &p_folders) {
	if (RAHWriteTools *pipeline = _pipeline()) {
		pipeline->forget_paths(p_files, p_folders);
	}
}

bool RAHFileTools::_inject_dock_failure() {
	RAHWriteTools *pipeline = _pipeline();
	return pipeline && pipeline->take_injection("after_dock");
}

Dictionary RAHFileTools::_item(const Variant &p_input, Item &r_item, bool p_destructive) {
	if (p_input.get_type() != Variant::STRING) {
		return Read::error("bad_argument", "paths must be res:// strings");
	}
	String path;
	Dictionary failure = Read::path(p_input, path);
	if (!failure.is_empty()) {
		return failure;
	}
	if (path == "res://") {
		return _refused("bad_argument", "root", "the project root cannot be moved, renamed, duplicated or deleted");
	}
	if (_protected(path)) {
		return _refused("bad_argument", "protected", "protected project or bridge path: " + path);
	}
	const bool folder = DirAccess::exists(path);
	if (!folder && !FileAccess::exists(path)) {
		return Read::error("not_found", "path not found: " + path);
	}
	if (!folder && _sidecar_name(path)) {
		return _refused("bad_argument", "sidecar", "sidecars (.import, .uid) move, copy and disappear with their file; name the file instead: " + path);
	}
	if (folder && p_destructive) {
		const String inside = _protected_descendant(path);
		if (!inside.is_empty()) {
			Dictionary details;
			details["path"] = inside;
			return _refused("bad_argument", "protected_descendant", "the folder contains a protected path (" + inside + "); name the items inside it that you mean instead: " + path, details);
		}
	}
	String linked;
	failure = Read::existing_path(path, linked, folder);
	if (!failure.is_empty()) {
		return failure;
	}
	r_item.path = path;
	r_item.folder = folder;
	return Dictionary();
}

Dictionary RAHFileTools::_items(const Array &p_inputs, Vector<Item> &r_items) {
	r_items.clear();
	if (p_inputs.is_empty()) {
		return Read::error("bad_argument", "paths must not be empty");
	}
	Vector<Item> items;
	HashSet<String> seen;
	for (const Variant &input : p_inputs) {
		Item item;
		const Dictionary failure = _item(input, item);
		if (!failure.is_empty()) {
			return failure;
		}
		if (seen.has(item.path.to_lower())) {
			return _refused("bad_argument", "duplicate", "path listed twice: " + item.path);
		}
		seen.insert(item.path.to_lower());
		items.push_back(item);
	}
	// The dock drops items inside another selected folder.
	for (const Item &item : items) {
		bool nested = false;
		for (const Item &other : items) {
			nested = nested || (other.folder && other.path != item.path && _inside(item.path.to_lower(), other.path.to_lower()));
		}
		if (!nested) {
			r_items.push_back(item);
		}
	}
	struct Order {
		bool operator()(const Item &p_a, const Item &p_b) const {
			return p_a.path.filenocasecmp_to(p_b.path) < 0;
		}
	};
	r_items.sort_custom<Order>();
	return Dictionary();
}

// The Duplicate dialog's name rules for the parts of a path that do not exist yet, plus the
// characters no supported platform accepts (decision M6C-D5).
Dictionary RAHFileTools::_part_names(const String &p_path) {
	const PackedStringArray parts = p_path.trim_prefix("res://").split("/");
	String current = "res://";
	bool creating = false;
	for (const String &part : parts) {
		current = current.path_join(part);
		if (!creating && DirAccess::exists(current)) {
			continue;
		}
		creating = true;
		if (part.is_empty() || part.contains_char('\\') || part.contains_char(':') || part.contains_char('*') || part.contains_char('|') || part.contains_char('>') ||
				part.contains_char('<') || part.contains_char('?') || part.contains_char('"') || part.ends_with(".") || part.ends_with(" ")) {
			return _refused("bad_argument", "invalid_name", "name contains invalid characters: " + part);
		}
		if (part[0] == '.') {
			return _refused("bad_argument", "leading_dot", "names must not begin with a dot (the editor ignores such files): " + part);
		}
	}
	return Dictionary();
}

// The rename field's rules, in the dock's order, then RAH's.
Dictionary RAHFileTools::_new_name(const String &p_name, bool p_file, const String &p_old_name, String &r_name) {
	r_name = p_name.strip_edges();
	if (r_name.is_empty()) {
		return _refused("bad_argument", "empty_name", "No name provided.");
	}
	if (r_name.contains_char('/') || r_name.contains_char('\\') || r_name.contains_char(':')) {
		return _refused("bad_argument", "invalid_name", "Name contains invalid characters.");
	}
	if (r_name[0] == '.') {
		return _refused("bad_argument", "leading_dot", "This filename begins with a dot rendering the file invisible to the editor.");
	}
	if (p_file && _sidecar_name(r_name)) {
		return _refused("bad_argument", "sidecar_target", "sidecar names (.import, .uid) belong to the editor and cannot be the name of a file: " + r_name);
	}
	if (p_file && p_old_name.get_extension() != r_name.get_extension()) {
		EditorFileSystem *fs = EditorFileSystem::get_singleton();
		if (fs && !fs->get_valid_extensions().has(r_name.get_extension())) {
			return _refused("bad_argument", "extension", "This file extension is not recognized by the editor; the file would no longer be shown in it.");
		}
	}
	if (r_name.contains_char('*') || r_name.contains_char('|') || r_name.contains_char('>') || r_name.contains_char('<') || r_name.contains_char('?') || r_name.contains_char('"') || r_name.ends_with(".") || r_name.ends_with(" ")) {
		return _refused("bad_argument", "invalid_name", "Name contains invalid characters.");
	}
	return Dictionary();
}

Vector<String> RAHFileTools::_open_scenes() {
	Vector<String> paths;
	EditorData &data = EditorNode::get_editor_data();
	for (int i = 0; i < data.get_edited_scene_count(); i++) {
		paths.push_back(data.get_scene_path(i));
	}
	return paths;
}

// Open scenes whose path the operation changed (the dock updates them in place).
Dictionary RAHFileTools::_scene_changes(const Vector<String> &p_before) {
	Dictionary result;
	Array renamed;
	const Vector<String> after = _open_scenes();
	EditorData &data = EditorNode::get_editor_data();
	for (int i = 0; i < p_before.size() && i < after.size(); i++) {
		if (p_before[i] != after[i]) {
			// The dock moves the scene root's file path but leaves the tab's stored path behind, so the
			// tab could no longer be found by its new path (defect E29); store the new one.
			data.set_scene_path(i, after[i]);
			Dictionary item;
			item["from"] = p_before[i];
			item["to"] = after[i];
			renamed.push_back(item);
		}
	}
	result["renamed"] = renamed;
	return result;
}

Dictionary RAHFileTools::_fail(const Vector<String> &p_errors, const String &p_what) {
	Array errors;
	for (const String &error : p_errors) {
		errors.push_back(Read::safe_text(error.strip_edges()));
	}
	Dictionary details;
	details["errors"] = errors;
	return Read::error("file_operation_failed", p_what + " failed: " + (errors.is_empty() ? String("the editor reported no reason") : String(errors[0])), details);
}

// A failure after the dock may already have moved some items: the error carries the partial map and the
// scene paths, and hands the pipeline the map to rehash sources and destinations before it rolls back.
Dictionary RAHFileTools::_partial_failure(const Vector<String> &p_errors, const String &p_what, const HashMap<String, String> &p_files, const Dictionary &p_scenes) {
	Dictionary failure = _fail(p_errors, p_what);
	Dictionary details = failure["details"];
	_file_map(p_files, details);
	details["scenes"] = p_scenes;
	Dictionary renames;
	for (const KeyValue<String, String> &entry : p_files) {
		renames[entry.key] = entry.value;
	}
	details["_baseline_renames"] = renames;
	failure["details"] = details;
	return failure;
}

void RAHFileTools::_file_map(const HashMap<String, String> &p_files, Dictionary &r_result) {
	Vector<String> keys;
	for (const KeyValue<String, String> &entry : p_files) {
		keys.push_back(entry.key);
	}
	keys.sort();
	Dictionary listed;
	for (const String &key : keys) {
		if (listed.size() >= MAX_LISTED) {
			r_result["files_truncated"] = true;
			break;
		}
		listed[key] = p_files[key];
	}
	r_result["files"] = listed;
	r_result["files_total"] = p_files.size();
}

// A bounded literal search, not a parser: it finds the old paths as complete resource-path spellings in text
// and scripts, and quoted relative spellings resolved against the referencing file. What it could not cover
// (a limit reached, a file too large or unreadable) is reported in r_scan, never left out silently.
Array RAHFileTools::_text_references(const Vector<String> &p_paths, Dictionary &r_scan) {
	ScanState state;
	Vector<String> paths;
	bool paths_cut = false;
	for (const String &path : p_paths) {
		if (paths.size() >= MAX_SCANNED_PATHS) {
			paths_cut = true;
			break;
		}
		paths.push_back(path);
		state.olds.insert(path);
	}
	if (!paths.is_empty()) {
		scan_folder("res://", paths, state);
	}
	Dictionary limits;
	limits["max_file_bytes"] = MAX_SCANNED_BYTES;
	limits["max_files"] = MAX_SCANNED_FILES;
	limits["max_paths"] = MAX_SCANNED_PATHS;
	limits["max_references"] = MAX_REFERENCES;
	r_scan["incomplete"] = paths_cut || !state.stopped.is_empty() || state.skipped_total > 0;
	r_scan["stopped"] = (paths_cut && state.stopped.is_empty()) ? String("paths") : state.stopped;
	r_scan["skipped_files"] = state.skipped;
	r_scan["skipped_total"] = state.skipped_total;
	r_scan["files_scanned"] = state.files;
	r_scan["limits"] = limits;
	return state.found;
}

String RAHFileTools::_folder_argument(const Item &p_item) {
	return p_item.folder ? slashed(p_item.path) : p_item.path;
}

// --- Tools -------------------------------------------------------------------------------

Dictionary RAHFileTools::_move(const Dictionary &p_args) {
	FileSystemDock *dock = FileSystemDock::get_singleton();
	if (!dock || !EditorFileSystem::get_singleton()) {
		return Read::error("not_ready", "file operations require the editor");
	}
	Vector<Item> items;
	Dictionary failure = _items(p_args["paths"], items);
	if (!failure.is_empty()) {
		return failure;
	}
	String to;
	failure = Read::path(p_args["to"], to);
	if (!failure.is_empty()) {
		return failure;
	}
	if (_protected(to)) {
		return _refused("bad_argument", "protected", "protected project or bridge path: " + to);
	}
	const bool overwrite = p_args.get("overwrite", false);
	const bool create_folder = p_args.get("create_folder", false);
	if (FileAccess::exists(to)) {
		return _refused("bad_argument", "target_not_folder", "to is a file, not a folder: " + to);
	}
	const bool target_exists = DirAccess::exists(to);
	if (!target_exists && !create_folder) {
		return _refused("not_found", "target_folder", "target folder not found (pass create_folder: true to create it): " + to);
	}
	if (target_exists) {
		String linked;
		failure = Read::existing_path(to, linked, true);
		if (!failure.is_empty()) {
			return failure;
		}
	} else {
		failure = _part_names(to);
		if (!failure.is_empty()) {
			return failure;
		}
	}
	// Dock order: the Move dialog lists the selection in reverse.
	Vector<Item> ordered;
	for (int i = items.size() - 1; i >= 0; i--) {
		ordered.push_back(items[i]);
	}
	Vector<String> new_paths;
	HashSet<String> targets;
	for (const Item &item : ordered) {
		const String target = to.path_join(item.path.get_file());
		if (_protected(target)) {
			return _refused("bad_argument", "protected", "protected project or bridge path: " + target);
		}
		if (!item.folder && _sidecar_name(target)) {
			return _refused("bad_argument", "sidecar_target", "sidecar names (.import, .uid) cannot be the name of a moved file: " + target);
		}
		if (target == item.path) {
			return _refused("bad_argument", "same_path", "already in that folder: " + item.path);
		}
		if (item.folder && _inside(target, item.path)) {
			return _refused("conflict", "into_itself", "Cannot move a folder into itself.\n" + slashed(item.path) + "\n");
		}
		if (targets.has(target.to_lower())) {
			return _refused("conflict", "duplicate_target", "two items would receive the same path: " + target);
		}
		targets.insert(target.to_lower());
		const bool target_is_file = FileAccess::exists(target);
		const bool target_is_folder = DirAccess::exists(target);
		if (target_is_file || target_is_folder) {
			Dictionary details;
			details["path"] = target;
			if (!overwrite) {
				return _refused("conflict", "exists", "the target already exists (pass overwrite: true to replace a file): " + target, details);
			}
			if (item.folder || target_is_folder) {
				return _refused("conflict", "exists", "folders cannot be replaced; the target already exists: " + target, details);
			}
		} else if (!item.folder && (FileAccess::exists(target + ".import") || FileAccess::exists(target + ".uid"))) {
			return _refused("conflict", "sidecar_exists", "a sidecar of the target path exists without its file: " + target);
		}
		new_paths.push_back(target);
	}
	if (!target_exists) {
		const Error err = EditorFileSystem::get_singleton()->make_dir_recursive(to);
		if (err != OK && err != ERR_ALREADY_EXISTS) {
			return _fail(Vector<String>{ "Could not create folder: " + to }, "move");
		}
	}
	Vector<String> from;
	for (const Item &item : ordered) {
		from.push_back(_folder_argument(item));
	}
	const Vector<String> scenes = _open_scenes();
	Vector<String> forget_files;
	Vector<String> forget_folders;
	for (int i = 0; i < ordered.size(); i++) {
		(ordered[i].folder ? forget_folders : forget_files).push_back(ordered[i].path);
		(ordered[i].folder ? forget_folders : forget_files).push_back(new_paths[i]);
	}
	_forget(forget_files, forget_folders);
	Vector<String> errors;
	HashMap<String, String> files;
	HashMap<String, String> folders;
	dock->move_items(from, new_paths, &errors, &files, &folders);
	if (_inject_dock_failure()) {
		errors.push_back("Error moving: the failure was injected by the test tools.");
	}
	// The dock updates open scenes as it goes; keep the tabs in step even when a later item failed.
	const Dictionary scene_changes = _scene_changes(scenes);
	if (!errors.is_empty()) {
		return _partial_failure(errors, "move", files, scene_changes);
	}
	Array moved;
	for (int i = 0; i < ordered.size(); i++) {
		if (exists(ordered[i].path) || !exists(new_paths[i])) {
			return _partial_failure(Vector<String>{ "the item is not at its new path: " + ordered[i].path }, "move", files, scene_changes);
		}
		Dictionary item;
		item["from"] = ordered[i].path;
		item["to"] = new_paths[i];
		item["type"] = ordered[i].folder ? "folder" : "file";
		if (!ordered[i].folder) {
			item["uid"] = Read::uid(new_paths[i]);
		}
		moved.push_back(item);
	}
	Dictionary result;
	result["moved"] = moved;
	_file_map(files, result);
	result["scenes"] = scene_changes;
	Vector<String> old_files;
	Dictionary renames;
	for (const KeyValue<String, String> &entry : files) {
		old_files.push_back(entry.key);
		renames[entry.key] = entry.value;
	}
	old_files.sort();
	Dictionary scan;
	result["unrewritten_references"] = _text_references(old_files, scan);
	result["unrewritten_references_scan"] = scan;
	result["history"] = "none";
	result["_baseline_renames"] = renames;
	result["_filesystem_updated"] = true;
	return result;
}

Dictionary RAHFileTools::_rename(const Dictionary &p_args) {
	FileSystemDock *dock = FileSystemDock::get_singleton();
	if (!dock || !EditorFileSystem::get_singleton()) {
		return Read::error("not_ready", "file operations require the editor");
	}
	Item item;
	Dictionary failure = _item(p_args["path"], item);
	if (!failure.is_empty()) {
		return failure;
	}
	String name;
	failure = _new_name(p_args["name"], !item.folder, item.path.get_file(), name);
	if (!failure.is_empty()) {
		return failure;
	}
	const String target = item.path.get_base_dir().path_join(name);
	if (target == item.path) {
		return _refused("bad_argument", "same_name", "the name is unchanged: " + item.path);
	}
	if (target.to_lower() == item.path.to_lower()) {
		return _refused("bad_argument", "case_only", "case-only renames are not supported (platform file systems differ): " + item.path);
	}
	if (_protected(target)) {
		return _refused("bad_argument", "protected", "protected project or bridge path: " + target);
	}
	if (exists(target)) {
		Dictionary details;
		details["path"] = target;
		return _refused("conflict", "exists", "A file or folder with this name already exists.", details);
	}
	if (!item.folder && (FileAccess::exists(target + ".import") || FileAccess::exists(target + ".uid"))) {
		return _refused("conflict", "sidecar_exists", "a sidecar of the target path exists without its file: " + target);
	}
	const Vector<String> scenes = _open_scenes();
	_forget(item.folder ? Vector<String>() : Vector<String>{ item.path, target }, item.folder ? Vector<String>{ item.path, target } : Vector<String>());
	Vector<String> errors;
	HashMap<String, String> files;
	HashMap<String, String> folders;
	dock->move_items(Vector<String>{ _folder_argument(item) }, Vector<String>{ target }, &errors, &files, &folders);
	if (_inject_dock_failure()) {
		errors.push_back("Error moving: the failure was injected by the test tools.");
	}
	const Dictionary scene_changes = _scene_changes(scenes);
	if (!errors.is_empty()) {
		return _partial_failure(errors, "rename", files, scene_changes);
	}
	if (exists(item.path) || !exists(target)) {
		return _partial_failure(Vector<String>{ "the item is not at its new path: " + item.path }, "rename", files, scene_changes);
	}
	Dictionary result;
	result["from"] = item.path;
	result["to"] = target;
	result["type"] = item.folder ? "folder" : "file";
	if (!item.folder) {
		result["uid"] = Read::uid(target);
	}
	_file_map(files, result);
	result["scenes"] = scene_changes;
	Vector<String> old_files;
	Dictionary renames;
	for (const KeyValue<String, String> &entry : files) {
		old_files.push_back(entry.key);
		renames[entry.key] = entry.value;
	}
	old_files.sort();
	Dictionary scan;
	result["unrewritten_references"] = _text_references(old_files, scan);
	result["unrewritten_references_scan"] = scan;
	result["history"] = "none";
	result["_baseline_renames"] = renames;
	result["_filesystem_updated"] = true;
	return result;
}

Dictionary RAHFileTools::_duplicate(const Dictionary &p_args) {
	FileSystemDock *dock = FileSystemDock::get_singleton();
	if (!dock || !EditorFileSystem::get_singleton()) {
		return Read::error("not_ready", "file operations require the editor");
	}
	Item item;
	Dictionary failure = _item(p_args["path"], item, false);
	if (!failure.is_empty()) {
		return failure;
	}
	String target;
	failure = Read::path(p_args["to"], target);
	if (!failure.is_empty()) {
		return failure;
	}
	if (target == "res://") {
		return _refused("bad_argument", "root", "the project root cannot be a duplicate");
	}
	if (_protected(target)) {
		return _refused("bad_argument", "protected", "protected project or bridge path: " + target);
	}
	if (!item.folder && _sidecar_name(target)) {
		return _refused("bad_argument", "sidecar_target", "sidecar names (.import, .uid) cannot be the name of a copy: " + target);
	}
	if (target.to_lower() == item.path.to_lower()) {
		return _refused("bad_argument", "same_path", "the copy needs a different path: " + target);
	}
	if (item.folder && _inside(target.to_lower(), item.path.to_lower())) {
		return _refused("conflict", "into_itself", "Cannot move a folder into itself.\n" + slashed(item.path) + "\n");
	}
	if (exists(target)) {
		Dictionary details;
		details["path"] = target;
		return _refused("conflict", "exists", String(FileAccess::exists(target) ? "File" : "Folder") + " with that name already exists.", details);
	}
	failure = _part_names(target);
	if (!failure.is_empty()) {
		return failure;
	}
	String parent;
	failure = Read::path(target.get_base_dir(), parent);
	if (!failure.is_empty()) {
		return failure;
	}
	// A file under an existing file is not a folder the dock can create.
	String ancestor = parent;
	while (ancestor != "res://" && !DirAccess::exists(ancestor)) {
		if (FileAccess::exists(ancestor)) {
			return _refused("bad_argument", "target_not_folder", "a file is in the way of the new folder: " + ancestor);
		}
		ancestor = ancestor.get_base_dir();
	}
	if (!item.folder && (FileAccess::exists(target + ".import") || FileAccess::exists(target + ".uid"))) {
		return _refused("conflict", "sidecar_exists", "a sidecar of the target path exists without its file: " + target);
	}
	_forget(item.folder ? Vector<String>() : Vector<String>{ target }, item.folder ? Vector<String>{ target } : Vector<String>());
	Vector<String> errors;
	const Error err = dock->duplicate_item(_folder_argument(item), target, &errors);
	if (_inject_dock_failure()) {
		errors.push_back("Error duplicating: the failure was injected by the test tools.");
	}
	if (err != OK || !errors.is_empty()) {
		return _fail(errors, "duplicate");
	}
	if (!exists(target)) {
		return _fail(Vector<String>{ "the copy is missing: " + target }, "duplicate");
	}
	Dictionary result;
	result["from"] = item.path;
	result["to"] = target;
	result["type"] = item.folder ? "folder" : "file";
	if (!item.folder) {
		result["uid"] = Read::uid(target);
		result["source_uid"] = Read::uid(item.path);
	}
	result["history"] = "none";
	return result;
}

Dictionary RAHFileTools::_delete(const Dictionary &p_args) {
	FileSystemDock *dock = FileSystemDock::get_singleton();
	if (!dock || !EditorFileSystem::get_singleton()) {
		return Read::error("not_ready", "file operations require the editor");
	}
	Vector<Item> items;
	Dictionary failure = _items(p_args["paths"], items);
	if (!failure.is_empty()) {
		return failure;
	}
	const bool force = p_args.get("force", false);
	Vector<String> folders;
	Vector<String> files;
	for (const Item &item : items) {
		if (item.folder) {
			folders.push_back(slashed(item.path));
		} else {
			files.push_back(item.path);
		}
	}
	// The dock leaves the tab of a deleted open scene behind, unsaved; RAH asks for it to be closed first.
	for (const String &path : _open_scenes()) {
		for (const Item &item : items) {
			if (!path.is_empty() && (item.folder ? _inside(path, item.path) : path == item.path)) {
				Dictionary details;
				details["path"] = path;
				return _refused("conflict", "open_scene", "the scene is open; close it first (scene_close): " + path, details);
			}
		}
	}
	// What the Remove dialog warns about, then the references it does not look at: autoload entries.
	Array dependents = dock->get_removal_dependents(folders, files);
	const auto removed = [&](const String &p_path) {
		for (const Item &item : items) {
			if (item.folder ? (p_path == item.path || _inside(p_path, item.path)) : p_path == item.path) {
				return true;
			}
		}
		return false;
	};
	List<PropertyInfo> settings;
	ProjectSettings::get_singleton()->get_property_list(&settings);
	for (const PropertyInfo &setting : settings) {
		if (!setting.name.begins_with("autoload/")) {
			continue;
		}
		String value = String(ProjectSettings::get_singleton()->get_setting(setting.name)).trim_prefix("*");
		value = ResourceUID::ensure_path(value);
		if (removed(value)) {
			Dictionary item;
			item["file"] = "res://project.godot";
			item["file_type"] = "";
			item["dependency"] = value;
			item["dependency_folder"] = "";
			item["setting"] = setting.name;
			dependents.push_back(item);
		}
	}
	Array listed;
	for (const Dictionary item : dependents) {
		if (listed.size() >= 50) {
			break;
		}
		Dictionary entry;
		entry["file"] = Read::safe_text(item["file"]);
		entry["dependency"] = item["dependency"];
		if (item.has("setting")) {
			entry["setting"] = item["setting"];
		}
		listed.push_back(entry);
	}
	if (!dependents.is_empty() && !force) {
		Dictionary details;
		details["dependents"] = listed;
		details["dependents_total"] = dependents.size();
		return _refused("conflict", "dependents", "the files being removed are required by other resources (pass force: true to remove them anyway and leave those references broken)", details);
	}
	_forget(files, folders);
	Vector<String> errors;
	const Error err = dock->delete_items(folders, files, false, &errors);
	if (_inject_dock_failure()) {
		errors.push_back("Error removing: the failure was injected by the test tools.");
	}
	if (err != OK || !errors.is_empty()) {
		return _fail(errors, "delete");
	}
	Array deleted;
	for (const Item &item : items) {
		if (exists(item.path)) {
			return _fail(Vector<String>{ "the item still exists: " + item.path }, "delete");
		}
		Dictionary entry;
		entry["path"] = item.path;
		entry["type"] = item.folder ? "folder" : "file";
		deleted.push_back(entry);
	}
	Dictionary result;
	result["deleted"] = deleted;
	result["dependents"] = listed;
	result["dependents_total"] = dependents.size();
	result["forced"] = force && !dependents.is_empty();
	result["history"] = "none";
	if (!dependents.is_empty()) {
		result["_accept_dependent_breakage"] = true;
	}
	result["_filesystem_updated"] = true;
	return result;
}

void RAHFileTools::register_tools(RAHRegistry *p_registry) {
	for (const String &name : { "file_move", "file_rename", "file_duplicate", "file_delete" }) {
		Dictionary properties;
		Array required;
		Callable handler;
		String description;
		bool destructive = false;
		if (name == "file_move") {
			properties["paths"] = field("array", Array(), "Nonempty res:// files and folders to move; items inside another listed folder are dropped, as the dock does.");
			properties["to"] = field("string", "", "Destination folder; every item keeps its name. Must exist unless create_folder is set.");
			properties["overwrite"] = field("boolean", false, "Replace an existing file at the destination (the Move dialog's Overwrite). Folders are never replaced.");
			properties["create_folder"] = field("boolean", false, "Create the destination folder (and parents) first.");
			required = Array{ "paths", "to" };
			handler = callable_mp(this, &RAHFileTools::_move);
			description = "Move files and folders as the FileSystem dock does: .import and .uid sidecars move with their file, UIDs are kept, scenes and resources that depend on them are rewritten, open scenes are updated, FILE-typed project settings and autoloads follow. Refused: the root, project.godot, the bridge add-on and any folder that contains it, sidecars, a folder into itself, an existing target without overwrite. Reports unrewritten_references as a bounded literal search (unrewritten_references_scan gives the limits, the skipped files and incomplete). The dock records no editor undo; transaction_revert restores every touched file.";
			destructive = true;
		} else if (name == "file_rename") {
			properties["path"] = field("string", "", "res:// file or folder to rename.");
			properties["name"] = field("string", "", "New file or folder name (not a path). A changed file extension must be one the editor recognizes.");
			required = Array{ "path", "name" };
			handler = callable_mp(this, &RAHFileTools::_rename);
			description = "Rename a file or folder with the dock's fix-ups (see file_move). Refused: empty or invalid names, sidecar names (.import, .uid), a leading dot, an unrecognized extension, case-only changes, an existing target, a folder that contains the bridge add-on. No editor undo; transaction_revert restores every touched file.";
			destructive = true;
		} else if (name == "file_duplicate") {
			properties["path"] = field("string", "", "res:// file or folder to copy.");
			properties["to"] = field("string", "", "Complete res:// path of the copy; missing folders are created. Must not exist.");
			required = Array{ "path", "to" };
			handler = callable_mp(this, &RAHFileTools::_duplicate);
			description = "Duplicate a file or folder as the dock does: copies get new UIDs, imported files get a new .import, a copied folder's internal references point at the copy. Refused: an existing target, a folder into itself, invalid names, a sidecar name (.import, .uid) as the copy's name.";
		} else {
			properties["paths"] = field("array", Array(), "Nonempty res:// files and folders to delete; items inside another listed folder are dropped.");
			properties["force"] = field("boolean", false, "Delete even when other files, autoloads or settings depend on them. Those references are left broken, as the Remove dialog's \"Remove them anyway\" leaves them.");
			required = Array{ "paths" };
			handler = callable_mp(this, &RAHFileTools::_delete);
			description = "Delete files and folders as the Remove dialog does, but permanently (the workspace is a copy and transaction_revert restores the bytes); sidecars and imported data go with their file and a main scene setting that named it is cleared. Refused without force when files depend on them (conflict, reason dependents). The root, project.godot, sidecars and any folder that contains the bridge add-on are refused.";
			destructive = true;
		}
		Dictionary schema;
		schema["type"] = "object";
		schema["properties"] = properties;
		schema["required"] = required;
		Dictionary annotations;
		annotations["readOnlyHint"] = false;
		annotations["destructiveHint"] = destructive;
		annotations["idempotentHint"] = false;
		annotations["openWorldHint"] = false;
		Dictionary descriptor;
		descriptor["name"] = name;
		descriptor["description"] = description;
		descriptor["input_schema"] = schema;
		descriptor["annotations"] = annotations;
		// File changes span the project, so there is no live (open-scene-only) variant.
		descriptor["contexts"] = Array{ "data", "gpu" };
		p_registry->register_core_tool(descriptor, handler);
	}
}
