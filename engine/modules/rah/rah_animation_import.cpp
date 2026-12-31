/**************************************************************************/
/*  rah_animation_import.cpp                                              */
/**************************************************************************/
/*  Redot Application Harness (RAH). MIT License. See LICENSE.            */
/**************************************************************************/

#include "rah_node_tools.h"

#include "rah_read_support.h"

#include "core/object/undo_redo.h"
#include "editor/editor_node.h"
#include "editor/editor_undo_redo_manager.h"
#include "scene/animation/animation_player.h"
#include "scene/resources/animation.h"
#include "scene/resources/animation_library.h"

#include "scene/3d/skeleton_3d.h"

using Read = RAHReadSupport;

namespace {

Dictionary import_refused(const String &p_reason, const String &p_message, Dictionary p_details = Dictionary()) {
	p_details["reason"] = p_reason;
	return Read::error("bad_argument", p_message, p_details);
}

Node *mixer_root(Node *p_scene_root, AnimationMixer *p_mixer) {
	Node *node = p_mixer->get_node_or_null(p_mixer->get_root_node());
	if (!node || (node != p_scene_root && !p_scene_root->is_ancestor_of(node))) {
		return nullptr;
	}
	return node;
}

} // namespace

Dictionary RAHNodeTools::_skeleton_info_3d(const Dictionary &p_args) {
	String path;
	int index;
	Node *root = nullptr;
	Node *node = nullptr;
	Dictionary failure = _open(p_args["scene"], path, index, root);
	if (!failure.is_empty()) { return failure; }
	failure = _address(root, p_args["node"], node);
	if (!failure.is_empty()) { return failure; }
	Skeleton3D *skeleton = Object::cast_to<Skeleton3D>(node);
	if (!skeleton) {
		return import_refused("not_skeleton", "node must be a Skeleton3D");
	}
	Array bones;
	for (int i = 0; i < skeleton->get_bone_count(); i++) {
		Dictionary bone;
		bone["index"] = i;
		bone["name"] = Read::safe_text(skeleton->get_bone_name(i));
		bone["parent"] = skeleton->get_bone_parent(i);
		bone["rest"] = Read::encode(skeleton->get_bone_rest(i));
		bone["pose"] = Read::encode(skeleton->get_bone_pose(i));
		bones.push_back(bone);
	}
	Dictionary result;
	result["scene"] = path;
	result["node"] = String(root->get_path_to(node));
	result["bone_count"] = bones.size();
	result["bones"] = bones;
	return result;
}

Dictionary RAHNodeTools::_animation_library_import(const Dictionary &p_args) {
	const String library = p_args.get("library", String());
	if (library.is_empty() || AnimationLibrary::validate_library_name(library) != library || library != library.strip_edges()) {
		return import_refused("bad_name", "library must be a nonempty valid animation library name");
	}
	String path;
	int index;
	Node *root = nullptr;
	Node *node = nullptr;
	Dictionary failure = _open(p_args["scene"], path, index, root);
	if (!failure.is_empty()) { return failure; }
	failure = _local_node(root, p_args["player"], node);
	if (!failure.is_empty()) { return failure; }
	AnimationPlayer *destination = Object::cast_to<AnimationPlayer>(node);
	if (!destination) {
		return import_refused("not_animation_player", "player must be a local AnimationPlayer");
	}
	failure = _parent(root, destination);
	if (!failure.is_empty()) { return failure; }

	Node *source_node = nullptr;
	failure = _address(root, p_args["source"], source_node);
	if (!failure.is_empty()) { return failure; }
	AnimationPlayer *source = Object::cast_to<AnimationPlayer>(source_node);
	if (!source) {
		return import_refused("not_animation_player", "source must be an AnimationPlayer");
	}
	if (source == destination || source->get_owner() == root || !source->get_owner()) {
		return import_refused("not_instanced", "source must be inside an instanced scene");
	}
	if (destination->has_animation_library(library)) {
		return import_refused("collision", "destination already has this animation library", Dictionary{ { "library", library } });
	}
	if (!source->has_animation_library(StringName())) {
		return import_refused("no_default_library", "source has no default animation library");
	}
	const Ref<AnimationLibrary> source_library = source->get_animation_library(StringName());
	if (source_library.is_null()) {
		return import_refused("no_default_library", "source has no default animation library");
	}
	List<StringName> names;
	source_library->get_animation_list(&names);
	if (names.is_empty()) {
		return import_refused("empty_library", "source default library has no animations");
	}

	Node *source_root = mixer_root(root, source);
	Node *destination_root = mixer_root(root, destination);
	if (!source_root || !destination_root) {
		return import_refused("bad_root", "animation player root nodes must resolve inside the scene");
	}

	Ref<AnimationLibrary> copied;
	copied.instantiate();
	Array full_names;
	for (const StringName &name : names) {
		const Ref<Animation> original = source_library->get_animation(name);
		Dictionary details;
		details["animation"] = String(name);
		if (original.is_null()) {
			return import_refused("missing_animation", "source animation could not be read", details);
		}
		Ref<Animation> animation = original->duplicate(false);
		if (animation.is_null()) {
			return Read::error("internal", "source animation could not be copied", details);
		}
		for (int track = 0; track < animation->get_track_count(); track++) {
			details["track"] = track;
			const Animation::TrackType type = animation->track_get_type(track);
			if (type != Animation::TYPE_POSITION_3D && type != Animation::TYPE_ROTATION_3D && type != Animation::TYPE_SCALE_3D) {
				return import_refused("unsupported_track", "only position, rotation and scale 3D tracks can be imported", details);
			}
			if (animation->track_is_compressed(track)) {
				return import_refused("compressed", "compressed animation tracks cannot be imported", details);
			}
			const NodePath track_path = animation->track_get_path(track);
			details["path"] = String(track_path);
			Node *target = source_root->get_node_or_null(NodePath(track_path.get_names(), false));
			if (track_path.is_absolute() || !Object::cast_to<Node3D>(target) || (target != root && !root->is_ancestor_of(target))) {
				return import_refused("missing_target", "animation track target not found in scene", details);
			}
			const Vector<StringName> subnames = track_path.get_subnames();
			if (subnames.size() > 1) {
				return import_refused("unsupported_track", "track path has too many subnames", details);
			}
			if (subnames.size() == 1) {
				Skeleton3D *skeleton = Object::cast_to<Skeleton3D>(target);
				if (!skeleton || skeleton->find_bone(subnames[0]) < 0) {
					return import_refused("missing_bone", "animation track bone not found", details);
				}
			}
			const NodePath relative = destination_root->get_path_to(target);
			animation->track_set_path(track, NodePath(relative.get_names(), subnames, false));
			animation->track_set_imported(track, false);
		}
		if (!AnimationLibrary::is_valid_animation_name(name) || copied->add_animation(name, animation) != OK) {
			return import_refused("bad_name", "animation name is not valid", details);
		}
		full_names.push_back(library + "/" + String(name));
	}

	EditorUndoRedoManager *manager = EditorUndoRedoManager::get_singleton();
	manager->create_action(TTR("Add Animation Library"), UndoRedo::MERGE_DISABLE, destination);
	manager->add_do_method(destination, "add_animation_library", library, copied);
	manager->add_undo_method(destination, "remove_animation_library", library);
	manager->commit_action();
	if (destination->get_animation_library(library) != copied) {
		return Read::error("internal", "animation library was not added to the player");
	}

	Dictionary result;
	result["scene"] = path;
	result["player"] = String(root->get_path_to(destination));
	result["source"] = String(root->get_path_to(source));
	result["library"] = library;
	result["animations"] = full_names;
	result["history"] = "scene";
	return _save(result, path, index, p_args.get("save", true));
}
