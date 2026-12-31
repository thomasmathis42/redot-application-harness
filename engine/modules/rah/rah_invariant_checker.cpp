/**************************************************************************/
/*  rah_invariant_checker.cpp                                             */
/**************************************************************************/
/*  Redot Application Harness (RAH). MIT License. See LICENSE.            */
/**************************************************************************/

#include "rah_invariant_checker.h"

#include "rah_read_support.h"
#include "rah_scene_context.h"

#include "core/error/error_macros.h"
#include "core/io/config_file.h"
#include "core/io/dir_access.h"
#include "core/io/file_access.h"
#include "core/io/resource_loader.h"
#include "core/io/resource_saver.h"
#include "core/io/resource_uid.h"
#include "core/object/class_db.h"
#include "core/os/mutex.h"
#include "core/os/os.h"
#include "core/os/thread.h"
#include "scene/resources/resource_format_text.h"
#include "core/io/resource_format_binary.h"
#include "editor/editor_node.h"
#include "scene/main/node.h"
#include "scene/main/scene_tree.h"
#include "scene/main/window.h"
#include "scene/resources/packed_scene.h"

// Independent of the outer tool logger: a non-null load can still report errors.
void RAHInvariantChecker::LoadErrors::capture(void *p_self, const char *, const char *, int, const char *p_error, const char *p_message, bool, ErrorHandlerType p_type) {
	if (p_type == ERR_HANDLER_WARNING || !Thread::is_main_thread()) {
		return;
	}
	LoadErrors *self = static_cast<LoadErrors *>(p_self);
	MutexLock lock(self->mutex);
	self->errors.push_back(RAHReadSupport::safe_text(String::utf8(p_message && *p_message ? p_message : p_error)));
}

RAHInvariantChecker::LoadErrors::LoadErrors() {
	handler.errfunc = capture;
	handler.userdata = this;
	add_error_handler(&handler);
}

RAHInvariantChecker::LoadErrors::~LoadErrors() {
	remove_error_handler(&handler);
}

Array RAHInvariantChecker::LoadErrors::get_errors() {
	MutexLock lock(mutex);
	return errors.duplicate();
}

namespace {

String relative(const NodePath &p_path) {
	const String path = String(p_path).trim_prefix("./");
	return path.is_empty() ? String(".") : path;
}

void owned_nodes(Node *p_node, Node *p_root, Array &r_errors, bool p_omitted = false) {
	for (int i = 0; i < p_node->get_child_count(); i++) {
		Node *child = p_node->get_child(i);
		// A node about to be freed that the edited scene does not own is not scene data: saving a scene with a
		// RESET animation adds an unowned helper player that frees itself at the end of the frame (E32). A
		// scene-owned node is checked even when queued, with its subtree.
		if (child->is_queued_for_deletion() && child->get_owner() != p_root) {
			continue;
		}
		// Native internal helpers are recreated by their parent, not scene data.
		if (!child->get_owner() && !child->is_internal()) {
			r_errors.push_back("unowned node would be omitted by save: " + String(p_root->get_path_to(child)));
		} else if (p_omitted && child->get_owner() == p_root) {
			r_errors.push_back("owned node would be omitted by save: " + String(p_root->get_path_to(child)));
		}
		// Instanced scene internals have their own owners and are saved separately.
		if (p_omitted || !child->get_owner() || child->get_scene_file_path().is_empty()) {
			owned_nodes(child, p_root, r_errors, p_omitted || !child->get_owner());
		}
	}
}

void node_warnings(Node *p_node, Node *p_root, Array &r_warnings) {
	for (const String &warning : p_node->get_configuration_warnings()) {
		Dictionary item;
		item["node"] = String(p_root->get_path_to(p_node));
		item["warning"] = RAHReadSupport::safe_text(warning);
		r_warnings.push_back(item);
	}
	for (int i = 0; i < p_node->get_child_count(); i++) {
		node_warnings(p_node->get_child(i), p_root, r_warnings);
	}
}
} // namespace

bool RAHInvariantChecker::is_resource(const String &p_path) {
	const String ext = p_path.get_extension().to_lower();
	// The binary loader accepts every registered base extension, including res and scn.
	return ext == "tscn" || ext == "tres" || ClassDB::is_resource_extension(ext);
}

bool RAHInvariantChecker::is_resource_file(const String &p_path, bool p_has_baseline) {
	const String ext = p_path.get_extension().to_lower();
	if (ext == "tscn" || ext == "tres" || ext == "scn" || ext == "res") {
		return true;
	}
	if (!ClassDB::is_resource_extension(ext)) {
		return false;
	}
	// Other formats also use names like .mesh and .anim. Only auto-select
	// native binaries, but keep checking one if a write damaged its header.
	if (p_has_baseline) {
		return true;
	}
	const Ref<FileAccess> file = FileAccess::open(p_path, FileAccess::READ);
	uint8_t header[4];
	return file.is_valid() && file->get_buffer(header, 4) == 4 &&
			(!memcmp(header, "RSRC", 4) || !memcmp(header, "RSCC", 4));
}

bool RAHInvariantChecker::tracks_dependencies(const String &p_path) {
	const String ext = p_path.get_extension().to_lower();
	return ext == "gd" || ext == "gdshader" || ext == "gdshaderinc" || is_resource_file(p_path);
}

Array RAHInvariantChecker::ownership(Node *p_root) {
	Array errors;
	if (p_root) {
		owned_nodes(p_root, p_root, errors);
	}
	return errors;
}

Array RAHInvariantChecker::_scene_state(const Ref<SceneState> &p_state, Node *p_instance) {
	Array errors;
	HashSet<String> reachable;
	HashSet<String> saved_unique;
	for (int i = 0; i < p_state->get_node_count(); i++) {
		const String path = relative(p_state->get_node_path(i));
		const String parent = relative(p_state->get_node_path(i, true));
		if (i > 0 && !reachable.has(parent) && !(p_instance && p_instance->has_node(NodePath(parent)))) {
			errors.push_back("unreachable parent '" + parent + "' for node '" + path + "'");
		}
		reachable.insert(path);
		for (int j = 0; j < p_state->get_node_property_count(i); j++) {
			if (p_state->get_node_property_name(i, j) == SNAME("unique_name_in_owner") && bool(p_state->get_node_property_value(i, j))) {
				const String key = relative(p_state->get_node_owner_path(i)) + ":" + String(p_state->get_node_name(i));
				if (saved_unique.has(key)) {
					errors.push_back("duplicate saved unique name within owner: " + String(p_state->get_node_name(i)));
				}
				saved_unique.insert(key);
			}
		}
	}
	for (int i = 0; i < p_state->get_connection_count(); i++) {
		for (const NodePath &endpoint : { p_state->get_connection_source(i), p_state->get_connection_target(i) }) {
			const String path = relative(endpoint);
			if (!reachable.has(path) && !(p_instance && p_instance->has_node(endpoint))) {
				errors.push_back("connection endpoint does not exist: " + path);
			}
		}
	}
	if (p_instance) {
		HashSet<String> unique;
		Vector<Node *> nodes;
		nodes.push_back(p_instance);
		for (int i = 0; i < nodes.size(); i++) {
			Node *node = nodes[i];
			if (node->is_unique_name_in_owner() && node->get_owner()) {
				const String key = String(p_instance->get_path_to(node->get_owner())) + ":" + String(node->get_name());
				if (unique.has(key)) {
					errors.push_back("duplicate unique name within owner: " + String(node->get_name()));
				}
				unique.insert(key);
			}
			for (int j = 0; j < node->get_child_count(); j++) {
				nodes.push_back(node->get_child(j));
			}
		}
	}
	return errors;
}

String RAHInvariantChecker::_stable_text(const String &p_text) {
	// The editor's UID callback deliberately refuses files outside res://. A
	// relocated save therefore lacks its header UID; ext-resource UIDs can also
	// be added by indexing. Compare all remaining bytes, including cached IDs.
	String text = p_text.replace("\r\n", "\n");
	int from = 0;
	while (true) {
		const int start = text.find(" uid=\"", from);
		if (start < 0) {
			break;
		}
		const int end = text.find("\"", start + 6);
		if (end < 0) {
			break;
		}
		const String line = text.substr(0, start).get_slice("\n", text.substr(0, start).get_slice_count("\n") - 1);
		if (line.begins_with("[gd_scene ") || line.begins_with("[gd_resource ") || line.begins_with("[ext_resource ")) {
			text = text.substr(0, start) + text.substr(end + 1);
			from = start;
		} else {
			from = end + 1;
		}
	}
	return text;
}

Dictionary RAHInvariantChecker::check(const Array &p_paths, const Dictionary &p_copies) {
	// A saved scene (including a baseline copy) owns its local resources.
	// Never resolve them against the unrelated tab being edited.
	RAHSceneContext scope;
	Array reports;
	bool valid = true;
	for (const String &input : p_paths) {
		Dictionary report;
		report["path"] = RAHReadSupport::safe_text(input);
		Array errors;
		const String copy = p_copies.get(input, input);
		String path;
		const Dictionary invalid = RAHReadSupport::existing_path(input, path);
		if (!invalid.is_empty()) {
			errors.push_back(invalid["message"]);
		} else if (path == "res://project.godot") {
			Ref<ConfigFile> config;
			config.instantiate();
			if (config->load(copy) != OK) {
				errors.push_back("project.godot failed ConfigFile reload");
			}
		} else if (!is_resource(path)) {
			errors.push_back("path must be a scene, resource or project.godot");
		} else {
			LoadErrors capture;
			const String ext = path.get_extension().to_lower();
			const bool text = ext == "tscn" || ext == "tres";
			const bool native_binary = !text && ext != "scn" && ext != "res";
			const Dictionary dependency_error = RAHReadSupport::check_dependencies(path);
			if (!dependency_error.is_empty()) {
				errors.push_back(dependency_error["message"]);
			} else {
				Vector<String> pending;
				HashSet<String> seen;
				pending.push_back(path);
				for (int i = 0; i < pending.size(); i++) {
					const String file = pending[i];
					if (seen.has(file)) {
						continue;
					}
					seen.insert(file);
					List<String> dependencies;
					ResourceLoader::get_dependencies(file, &dependencies);
					for (const String &dependency : dependencies) {
						const String address = dependency.get_slice("::", 0);
						if (address.begins_with("uid://")) {
							ResourceUID *uids = ResourceUID::get_singleton();
							const ResourceUID::ID id = uids->text_to_id(address);
							if (!uids->has_id(id) || !FileAccess::exists(uids->get_id_path(id))) {
								errors.push_back("unresolved dependency UID: " + address + " referenced by " + file);
							}
						}
					}
					for (const String &dependency : RAHReadSupport::dependencies(file)) {
						pending.push_back(dependency);
					}
				}
				for (const String &dep : RAHReadSupport::dependencies(path)) {
					if (!FileAccess::exists(dep)) {
						errors.push_back("missing dependency: " + dep);
					}
				}
				Error error;
				Ref<Resource> resource;
				// Use the same binary loader as the baseline for native suffixes.
				// Otherwise a rename can add a wrapper error for an existing load failure.
				if (copy == path && !native_binary) {
					resource = ResourceLoader::load(path, "", ResourceFormatLoader::CACHE_MODE_IGNORE, &error);
				} else if (text) {
					Ref<ResourceFormatLoaderText> loader;
					loader.instantiate();
					resource = loader->load(copy, path, &error, false, nullptr, ResourceFormatLoader::CACHE_MODE_IGNORE);
				} else {
					Ref<ResourceFormatLoaderBinary> loader;
					loader.instantiate();
					resource = loader->load(copy, path, &error, false, nullptr, ResourceFormatLoader::CACHE_MODE_IGNORE);
				}
				if (resource.is_null() || error != OK) {
					errors.push_back("resource failed uncached reload");
				} else {
					const Ref<PackedScene> scene = resource;
					if (scene.is_valid()) {
						Node *instance = scene->instantiate(PackedScene::GEN_EDIT_STATE_INSTANCE);
						errors.append_array(_scene_state(scene->get_state(), instance));
						if (!instance) {
							errors.push_back("scene failed instantiation");
						} else {
							memdelete(instance);
						}
					}
					const String temp_dir = OS::get_singleton()->get_temp_path().path_join("rah-invariants");
					// A renamed binary can load even when its type's saver needs the generic suffix.
					const String temp = temp_dir.path_join(native_binary ? path.get_file() + ".res" : path.get_file());
					DirAccess::make_dir_recursive_absolute(temp_dir);
					// Preserve IDs keyed by the referrer's path across relocation.
					for (const String &dep : RAHReadSupport::dependencies(path)) {
						Ref<Resource> external = ResourceCache::get_ref(dep);
						if (external.is_valid()) {
							external->set_id_for_path(temp, external->get_id_for_path(path));
						}
					}
					error = ResourceSaver::save(resource, temp);
					if (error != OK) {
						errors.push_back("resource failed temporary re-save");
					} else if (text) {
						const String source = FileAccess::get_file_as_string(copy);
						const String saved = FileAccess::get_file_as_string(temp);
						report["byte_identical"] = source == saved;
						report["comparison"] = "all bytes except location-dependent UID attributes and CRLF line endings";
						if (_stable_text(source) != _stable_text(saved)) {
							errors.push_back("load-and-save changed stable serialized bytes");
						}
					} else {
						const Vector<uint8_t> first = FileAccess::get_file_as_bytes(temp);
						Ref<Resource> second = ResourceLoader::load(temp, "", ResourceFormatLoader::CACHE_MODE_IGNORE, &error);
						if (second.is_valid()) {
							// The binary saver embeds the main resource's path in its
							// internal table. Preserve that identity across relocation.
							second->set_path_cache(resource->get_path());
						}
						if (second.is_null() || error != OK || ResourceSaver::save(second, temp) != OK || first != FileAccess::get_file_as_bytes(temp)) {
							errors.push_back("binary temporary re-save is not byte-stable");
						}
						report["byte_identical"] = FileAccess::get_file_as_bytes(copy) == first;
						report["comparison"] = "two saves at the same temporary location (binary paths and UID are location-dependent)";
					}
					if (FileAccess::exists(temp)) {
						DirAccess::remove_absolute(temp);
					}
				}
			}
			errors.append_array(capture.get_errors());
		}
		report["valid"] = errors.is_empty();
		report["errors"] = errors;
		valid = valid && errors.is_empty();
		reports.push_back(report);
	}
	Dictionary result;
	result["valid"] = valid;
	result["files"] = reports;
	return result;
}

Dictionary RAHInvariantChecker::new_violations(const Dictionary &p_report, const Dictionary &p_baseline) {
	Dictionary result = p_report.duplicate(true);
	Array files = result["files"];
	bool valid = true;
	for (Dictionary file : files) {
		const Array old = p_baseline.get(file["path"], Array());
		Array errors;
		Array existing;
		// Each diagnostic identifies a check kind and its subject (node, UID or dependency).
		for (const Variant &error : Array(file["errors"])) {
			if (old.has(error)) {
				existing.push_back(error);
			} else {
				errors.push_back(error);
			}
		}
		file["errors"] = errors;
		file["baseline_errors"] = existing;
		file["valid"] = errors.is_empty();
		valid = valid && errors.is_empty();
	}
	result["valid"] = valid;
	return result;
}

Array RAHInvariantChecker::warnings(const String &p_path, const String &p_original) {
	Array warnings;
	if (p_path.get_extension() != "tscn" && p_path.get_extension() != "scn") {
		return warnings;
	}
	Node *root = nullptr;
	if (p_original.is_empty() && EditorNode::get_singleton()) {
		EditorData &data = EditorNode::get_editor_data();
		const int index = data.get_edited_scene_from_path(p_path);
		if (index >= 0) {
			root = data.get_edited_scene_root(index);
		}
	}
	bool temporary = !root;
	Node *holder = nullptr;
	if (temporary && (p_original.is_empty() ? RAHReadSupport::check_dependencies(p_path).is_empty() : true)) {
		RAHSceneContext scope;
		Ref<PackedScene> scene;
		if (p_original.is_empty()) {
			scene = ResourceLoader::load(p_path, "PackedScene", ResourceFormatLoader::CACHE_MODE_IGNORE);
		} else if (p_path.get_extension() == "tscn") {
			Ref<ResourceFormatLoaderText> loader;
			loader.instantiate();
			scene = loader->load(p_path, p_original, nullptr, false, nullptr, ResourceFormatLoader::CACHE_MODE_IGNORE);
		} else {
			Ref<ResourceFormatLoaderBinary> loader;
			loader.instantiate();
			scene = loader->load(p_path, p_original, nullptr, false, nullptr, ResourceFormatLoader::CACHE_MODE_IGNORE);
		}
		if (scene.is_valid()) {
			root = scene->instantiate(PackedScene::GEN_EDIT_STATE_INSTANCE);
		}
	}
	if (root) {
		if (temporary && SceneTree::get_singleton()) {
			holder = memnew(Node);
			holder->set_name("RAHInvariantWarnings");
			SceneTree::get_singleton()->get_root()->add_child(holder);
			holder->add_child(root);
		}
		node_warnings(root, root, warnings);
		if (holder) {
			holder->get_parent()->remove_child(holder);
			memdelete(holder);
		} else if (temporary) {
			memdelete(root);
		}
	}
	return warnings;
}

Array RAHInvariantChecker::dependents(const Dictionary &p_manifest, const Array &p_changes, bool &r_capped, int p_limit) {
	HashMap<String, Array> reverse;
	for (const String &path : p_manifest.keys()) {
		String checked;
		if (!FileAccess::exists(path) || !RAHReadSupport::path(path, checked).is_empty()) {
			continue;
		}
		if (!tracks_dependencies(path)) {
			continue;
		}
		for (const String &dependency : RAHReadSupport::dependencies(path)) {
			if (!reverse.has(dependency)) {
				reverse[dependency] = Array();
			}
			reverse[dependency].push_back(path);
		}
	}
	HashSet<String> seen;
	Array pending;
	for (const Dictionary &change : p_changes) {
		const String path = change["path"];
		seen.insert(path);
		pending.push_back(path);
		if (path.ends_with(".import")) {
			const String source = path.trim_suffix(".import");
			seen.insert(source);
			pending.push_back(source);
		}
	}
	Array result;
	r_capped = false;
	for (int i = 0; i < pending.size(); i++) {
		const Array *edges = reverse.getptr(pending[i]);
		if (!edges) {
			continue;
		}
		for (const String &path : *edges) {
			if (seen.has(path)) {
				continue;
			}
			seen.insert(path);
			pending.push_back(path);
			if (is_resource(path)) {
				if (p_limit >= 0 && result.size() >= p_limit) {
					r_capped = true;
				} else {
					result.push_back(path);
				}
			}
		}
	}
	result.sort();
	return result;
}
