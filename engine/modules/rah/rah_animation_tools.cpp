/**************************************************************************/
/*  rah_animation_tools.cpp                                               */
/**************************************************************************/
/*  Redot Application Harness (RAH). MIT License. See LICENSE.            */
/**************************************************************************/

#include "rah_animation_tools.h"

#include "rah_live.h"
#include "rah_node_tools.h"
#include "rah_read_support.h"
#include "rah_registry.h"

#include "core/math/math_funcs.h"
#include "core/object/undo_redo.h"
#include "core/os/os.h"
#include "core/string/translation_server.h"
#include "editor/animation/animation_player_editor_plugin.h"
#include "editor/animation/animation_track_editor.h"
#include "editor/editor_data.h"
#include "editor/editor_node.h"
#include "editor/editor_undo_redo_manager.h"
#include "editor/settings/editor_settings.h"
#include "scene/animation/animation_player.h"
#include "scene/gui/button.h"
#include "scene/main/node.h"
#include "scene/scene_string_names.h"

using Read = RAHReadSupport;

namespace {
constexpr int MAX_LISTED_KEYS = 5000;

Dictionary field(const String &p_type, const Variant &p_default, const String &p_description) {
	Dictionary result;
	result["type"] = p_type;
	if (p_default.get_type() != Variant::NIL) {
		result["default"] = p_default;
	}
	result["description"] = p_description;
	if (p_type == "array") {
		Dictionary items;
		items["type"] = "string";
		result["items"] = items;
	}
	return result;
}

Dictionary key_items() {
	Dictionary track;
	track["type"] = "integer";
	track["description"] = "Track index, as animation_keys lists it.";
	Dictionary time;
	time["type"] = "number";
	time["description"] = "Time of an existing key on that track, in seconds.";
	Dictionary properties;
	properties["track"] = track;
	properties["time"] = time;
	Dictionary item;
	item["type"] = "object";
	item["properties"] = properties;
	item["required"] = Array{ "track", "time" };
	return item;
}

Dictionary keys_field(const String &p_description) {
	Dictionary result;
	result["type"] = "array";
	result["description"] = p_description;
	result["items"] = key_items();
	return result;
}

void select(const Vector<Node *> &p_nodes) {
	EditorSelection *selection = EditorNode::get_singleton()->get_editor_selection();
	selection->clear();
	for (Node *node : p_nodes) {
		selection->add_node(node);
	}
}

String interpolation_name(Animation::InterpolationType p_type) {
	switch (p_type) {
		case Animation::INTERPOLATION_NEAREST:
			return "nearest";
		case Animation::INTERPOLATION_LINEAR:
			return "linear";
		case Animation::INTERPOLATION_CUBIC:
			return "cubic";
		case Animation::INTERPOLATION_LINEAR_ANGLE:
			return "linear_angle";
		case Animation::INTERPOLATION_CUBIC_ANGLE:
			return "cubic_angle";
	}
	return "unknown";
}

String update_name(Animation::UpdateMode p_mode) {
	switch (p_mode) {
		case Animation::UPDATE_CONTINUOUS:
			return "continuous";
		case Animation::UPDATE_DISCRETE:
			return "discrete";
		case Animation::UPDATE_CAPTURE:
			return "capture";
	}
	return "unknown";
}

// The undo history of the scene, with its version, to see whether a command recorded an action.
struct HistoryMark {
	UndoRedo *undo = nullptr;
	uint64_t version = 0;
	explicit HistoryMark(int p_history) {
		undo = EditorUndoRedoManager::get_singleton()->get_or_create_history(p_history).undo_redo;
		version = undo ? undo->get_version() : 0;
	}
	bool changed() const { return undo && undo->get_version() != version; }
};

// The editor keeps key times and offsets as float. A finite double can overflow to infinity there, so
// the value is checked after the conversion the editor would make, and the range is tested first because
// converting an out-of-range double is not defined.
bool to_float(double p_value, float &r_value) {
	if (!Math::is_finite(p_value) || Math::abs(p_value) > double(FLT_MAX)) {
		return false;
	}
	r_value = float(p_value);
	return Math::is_finite(r_value);
}

// The Animation panel's pin toggle, found the way a person finds it: the toggle button with the pin tooltip.
Button *find_pin(Node *p_node) {
	Button *button = Object::cast_to<Button>(p_node);
	if (button && button->is_toggle_mode() && button->get_tooltip_text() == TTR("Pin AnimationPlayer")) {
		return button;
	}
	for (int i = 0; i < p_node->get_child_count(); i++) {
		Button *found = find_pin(p_node->get_child(i));
		if (found) {
			return found;
		}
	}
	return nullptr;
}

bool built_in_to(const Ref<Resource> &p_resource, const String &p_scene) {
	if (p_resource.is_null() || !p_resource->is_built_in()) {
		return false;
	}
	const String path = p_resource->get_path();
	return path.is_empty() || path.get_slice("::", 0) == p_scene;
}
} // namespace

Dictionary RAHAnimationTools::_refused(const String &p_code, const String &p_reason, const String &p_message, const Dictionary &p_details) {
	Dictionary details = p_details.duplicate();
	details["reason"] = p_reason;
	return Read::error(p_code, p_message, details);
}

String RAHAnimationTools::_type_name(int p_type) {
	switch (p_type) {
		case Animation::TYPE_VALUE:
			return "value";
		case Animation::TYPE_POSITION_3D:
			return "position_3d";
		case Animation::TYPE_ROTATION_3D:
			return "rotation_3d";
		case Animation::TYPE_SCALE_3D:
			return "scale_3d";
		case Animation::TYPE_BLEND_SHAPE:
			return "blend_shape";
		case Animation::TYPE_METHOD:
			return "method";
		case Animation::TYPE_BEZIER:
			return "bezier";
		case Animation::TYPE_AUDIO:
			return "audio";
		case Animation::TYPE_ANIMATION:
			return "animation";
	}
	return "unknown";
}

// Only animations built into the open scene are edited: the scene's history holds their undo and the scene
// file carries them.
Dictionary RAHAnimationTools::_animation_owned(const Ref<Animation> &p_animation, const String &p_scene, const String &p_what) {
	if (!built_in_to(p_animation, p_scene)) {
		return _refused("not_editable", "external_animation", p_what + " is not stored in this scene (an external resource, or an instanced or inherited scene's); edit it where it is stored");
	}
	return Dictionary();
}

Dictionary RAHAnimationTools::_target(const Dictionary &p_args, Target &r_target, bool p_edit) {
	if (!EditorNode::get_singleton() || !AnimationPlayerEditor::get_singleton()) {
		return Read::error("not_ready", "animation editing requires the editor");
	}
	Node *player_node = nullptr;
	Dictionary failure;
	if (p_edit) {
		failure = RAHNodeTools::_open(p_args["scene"], r_target.path, r_target.index, r_target.root);
	} else {
		failure = Read::path(p_args["scene"], r_target.path);
		if (failure.is_empty()) {
			EditorData &data = EditorNode::get_editor_data();
			r_target.index = data.get_edited_scene_from_path(r_target.path);
			if (r_target.index < 0) {
				return Read::error("not_open", "scene must be open: " + r_target.path);
			}
			r_target.root = data.get_edited_scene_root(r_target.index);
		}
	}
	if (!failure.is_empty()) {
		return failure;
	}
	failure = RAHNodeTools::_address(r_target.root, p_args["player"], player_node);
	if (!failure.is_empty()) {
		return failure;
	}
	if (p_edit) {
		failure = RAHNodeTools::_visible(r_target.root, player_node, false);
		if (!failure.is_empty()) {
			return failure;
		}
	}
	r_target.player = Object::cast_to<AnimationPlayer>(player_node);
	if (!r_target.player) {
		return _refused("bad_argument", "not_animation_player", "player must be an AnimationPlayer: " + Read::safe_text(String(p_args["player"])));
	}
	r_target.name = p_args.get("animation", "");
	if (r_target.name.is_empty()) {
		return Read::error("bad_argument", "animation must not be empty");
	}
	if (!r_target.player->has_animation(r_target.name)) {
		return _refused("not_found", "animation", "animation not found: " + Read::safe_text(r_target.name));
	}
	r_target.animation = r_target.player->get_animation(r_target.name);
	r_target.history = EditorNode::get_editor_data().get_scene_history_id(r_target.index);
	if (!p_edit) {
		return Dictionary();
	}
	failure = _animation_owned(r_target.animation, r_target.path, "the animation");
	if (!failure.is_empty()) {
		return failure;
	}
	if (EditorNode::get_singleton()->is_resource_read_only(r_target.animation)) {
		return _refused("not_editable", "read_only", "the animation is read-only (imported)");
	}
	return _focus(r_target);
}

// Aims the Animation panel at the player and the animation: selecting the player node, then choosing the
// animation in the dropdown. Assigning the animation first keeps the dropdown from recording a Change
// Animation step, which is a view change and not an edit.
//
// A live call never aims the panel (M6C-D42): taking a player and an animation applies the animation's pose to the scene's
// nodes, a change no undo action holds, so the person must already have the player and the animation open in their
// Animation panel. The call refuses (not_ready / animation_panel_untargeted) before anything changes when they have not.
Dictionary RAHAnimationTools::_focus(Target &r_target) {
	AnimationPlayerEditor *panel = AnimationPlayerEditor::get_singleton();
	const bool live = RAHLive::in_live_call();
	if (live) {
		AnimationTrackEditor *track_editor = panel->get_track_editor();
		Node *animation_root = r_target.player->get_node_or_null(r_target.player->get_root_node());
		if (panel->get_player() != r_target.player || !track_editor || track_editor->get_current_animation() != r_target.animation || !animation_root || track_editor->get_root() != animation_root) {
			Dictionary details;
			details["player"] = Read::safe_text(String(r_target.root->get_path_to(r_target.player)));
			details["animation"] = Read::safe_text(r_target.name);
			return _refused("not_ready", "animation_panel_untargeted", "the person's Animation panel is not showing this AnimationPlayer and animation; opening them there applies the animation's pose to the scene, which no undo step takes back, so the person opens the animation in the Animation panel first, then live mode edits it", details);
		}
	} else {
		if (panel->is_pinned() && panel->get_player() != r_target.player) {
			return _refused("not_editable", "pinned", "the Animation panel is pinned to another player");
		}
		if (r_target.player->get_assigned_animation() != r_target.name) {
			r_target.player->set_assigned_animation(r_target.name);
		}
		Vector<Node *> player;
		player.push_back(r_target.player);
		select(player);
		EditorNode::get_singleton()->push_item(r_target.player);
	}
	r_target.editor = panel->get_track_editor();
	Node *animation_root = r_target.player->get_node_or_null(r_target.player->get_root_node());
	if (panel->get_player() != r_target.player || !r_target.editor || r_target.editor->get_current_animation() != r_target.animation || !animation_root || r_target.editor->get_root() != animation_root) {
		return Read::error("not_ready", "the Animation panel did not take the requested player and animation");
	}
	if (r_target.editor->is_read_only()) {
		return _refused("not_editable", "read_only", "the animation is read-only");
	}
	return Dictionary();
}

Dictionary RAHAnimationTools::_time(const Ref<Animation> &p_animation, const Variant &p_time, const String &p_name, float &r_time) {
	if (p_time.get_type() != Variant::INT && p_time.get_type() != Variant::FLOAT) {
		return Read::error("bad_argument", p_name + " must be a number");
	}
	if (!to_float(p_time, r_time)) {
		return _refused("bad_argument", "not_finite", p_name + " must be finite as a float; the editor's key times are 32-bit floats");
	}
	if (r_time < 0 || r_time > p_animation->get_length()) {
		Dictionary details;
		details["time"] = r_time;
		details["length"] = p_animation->get_length();
		return _refused("bad_argument", "time_out_of_range", p_name + " must lie within the animation, 0 to " + String::num(p_animation->get_length()), details);
	}
	return Dictionary();
}

// The move offset as the editor holds it: a nonzero float.
Dictionary RAHAnimationTools::_offset(const Variant &p_offset, float &r_offset) {
	if (p_offset.get_type() != Variant::INT && p_offset.get_type() != Variant::FLOAT) {
		return Read::error("bad_argument", "offset must be a number");
	}
	if (!to_float(p_offset, r_offset)) {
		return _refused("bad_argument", "not_finite", "offset must be finite as a float; the editor's key times are 32-bit floats");
	}
	if (Math::abs(r_offset) <= CMP_EPSILON) {
		return _refused("bad_argument", "zero_offset", "offset must not be zero; the editor commits no move for a zero offset");
	}
	return Dictionary();
}

// A key within the animation's time tolerance of a time but not at it: the editor replaces it (insert) or
// removes it (move), and its undo puts the key back at the requested time, not its own.
bool RAHAnimationTools::_inexact(const Ref<Animation> &p_animation, int p_track, int p_key, float p_time) {
	return p_animation->track_get_key_time(p_track, p_key) != p_time;
}

Dictionary RAHAnimationTools::_inexact_refusal(const Array &p_keys) {
	Dictionary details;
	details["keys"] = p_keys;
	const Dictionary first = p_keys[0];
	return _refused("conflict", "inexact_overlap", "the key on track " + itos(int(first["track"])) + " at " + String::num(double(first["time"])) + " lies within the animation's time tolerance of " + String::num(double(first["requested"])) + " but is not at that time; the editor would replace it and undo would restore it at the requested time, losing the key's own (known issue E33). Use the key's own time, or move it first", details);
}

Dictionary RAHAnimationTools::_keys(const Ref<Animation> &p_animation, const Variant &p_keys, Vector<Vector2i> &r_keys) {
	r_keys.clear();
	const Array keys = p_keys;
	if (keys.is_empty()) {
		return Read::error("bad_argument", "keys must not be empty");
	}
	for (int i = 0; i < keys.size(); i++) {
		const Dictionary item = keys[i];
		const int track = item["track"];
		const double time = item["time"];
		if (track < 0 || track >= p_animation->get_track_count()) {
			Dictionary details;
			details["track"] = track;
			details["tracks"] = p_animation->get_track_count();
			return _refused("not_found", "track", "no track " + itos(track) + " in the animation", details);
		}
		if (p_animation->track_is_compressed(track)) {
			return _refused("not_editable", "compressed", "track " + itos(track) + " is compressed; its keys cannot be edited");
		}
		if (!Math::is_finite(time)) {
			return _refused("bad_argument", "not_finite", "key times must be finite");
		}
		const int key = p_animation->track_find_key(track, time, Animation::FIND_MODE_APPROX);
		if (key < 0) {
			Dictionary details;
			details["track"] = track;
			details["time"] = time;
			return _refused("not_found", "key", "track " + itos(track) + " has no key at " + String::num(time), details);
		}
		const Vector2i address(track, key);
		if (r_keys.has(address)) {
			return Read::error("bad_argument", "keys must not name the same key twice");
		}
		r_keys.push_back(address);
	}
	return Dictionary();
}

Array RAHAnimationTools::_described_keys(const Ref<Animation> &p_animation, const Vector<Vector2i> &p_keys) {
	Array described;
	for (const Vector2i &address : p_keys) {
		Dictionary item;
		item["track"] = address.x;
		item["path"] = Read::safe_text(String(p_animation->track_get_path(address.x)));
		item["type"] = _type_name(p_animation->track_get_type(address.x));
		item["time"] = p_animation->track_get_key_time(address.x, address.y);
		described.push_back(item);
	}
	return described;
}

// The keys a move displaces, found as Move Keys finds them: an unselected key at a moved key's new time.
Dictionary RAHAnimationTools::_move_plan(const Ref<Animation> &p_animation, const Vector<Vector2i> &p_keys, float p_offset, Array &r_moves, Array &r_overlapped) {
	r_moves.clear();
	r_overlapped.clear();
	Vector<float> sources;
	Vector<float> targets; // Each moved key's new time, as the editor adds it: float plus float.
	for (const Vector2i &address : p_keys) {
		float from = 0;
		if (!to_float(p_animation->track_get_key_time(address.x, address.y), from)) {
			Dictionary details;
			details["track"] = address.x;
			return _refused("bad_argument", "not_finite", "a key time is not finite as a float", details);
		}
		const float to = from + p_offset;
		sources.push_back(from);
		targets.push_back(to);
		Dictionary move;
		move["track"] = address.x;
		move["path"] = Read::safe_text(String(p_animation->track_get_path(address.x)));
		move["from"] = from;
		move["to"] = to;
		r_moves.push_back(move);
		if (!Math::is_finite(to)) {
			Dictionary details;
			details["track"] = address.x;
			details["from"] = from;
			return _refused("bad_argument", "not_finite", "a key would move to a time that is not finite as a float", details);
		}
		if (to < 0) {
			Dictionary details;
			details["track"] = address.x;
			details["from"] = from;
			details["to"] = to;
			return _refused("bad_argument", "time_out_of_range", "a key would move before time 0", details);
		}
	}
	Array inexact;
	Vector<Vector2i> seen_overlapped;
	Vector<Vector2i> seen_inexact;
	for (int i = 0; i < p_keys.size(); i++) {
		const Vector2i &address = p_keys[i];
		const float from = sources[i];
		const float to = targets[i];
		// Scan every key on the track rather than calling track_find_key(..., FIND_MODE_APPROX) once:
		// 1) At `to`: a selected key within CMP_EPSILON could shadow an unselected key that would be
		//    overwritten once selected keys are removed, or cause stock FIND_MODE_APPROX to skip recording it.
		// 2) At `from`: another key within CMP_EPSILON of `from` (e.g. serialized keys closer than CMP_EPSILON)
		//    would be erased when stock undo reinserts the moved key at `from` via track_insert_key.
		const int approx_found = p_animation->track_find_key(address.x, to, Animation::FIND_MODE_APPROX);
		const int count = p_animation->track_get_key_count(address.x);
		for (int other = 0; other < count; other++) {
			if (other == address.y) {
				continue;
			}
			const Vector2i other_key(address.x, other);
			const double other_time = p_animation->track_get_key_time(address.x, other);
			if (Math::is_equal_approx(other_time, double(from)) && !seen_inexact.has(other_key)) {
				seen_inexact.push_back(other_key);
				Dictionary approximate;
				approximate["track"] = address.x;
				approximate["path"] = Read::safe_text(String(p_animation->track_get_path(address.x)));
				approximate["time"] = other_time;
				approximate["requested"] = from;
				inexact.push_back(approximate);
			}
			if (p_keys.has(other_key) || !Math::is_equal_approx(other_time, double(to))) {
				continue;
			}
			Dictionary item;
			item["track"] = address.x;
			item["path"] = Read::safe_text(String(p_animation->track_get_path(address.x)));
			item["time"] = other_time;
			if (!seen_overlapped.has(other_key)) {
				seen_overlapped.push_back(other_key);
				r_overlapped.push_back(item);
			}
			if ((_inexact(p_animation, address.x, other, to) || approx_found != other) && !seen_inexact.has(other_key)) {
				seen_inexact.push_back(other_key);
				Dictionary approximate = item.duplicate();
				approximate["requested"] = to;
				inexact.push_back(approximate);
			}
		}
		// Co-moved keys landing within CMP_EPSILON of each other would collapse on track_insert_key.
		for (int j = 0; j < p_keys.size(); j++) {
			if (j == i || p_keys[j].x != address.x) {
				continue;
			}
			if (Math::is_equal_approx(double(targets[j]), double(to)) && !seen_inexact.has(p_keys[j])) {
				seen_inexact.push_back(p_keys[j]);
				Dictionary approximate;
				approximate["track"] = address.x;
				approximate["path"] = Read::safe_text(String(p_animation->track_get_path(address.x)));
				approximate["time"] = double(targets[j]);
				approximate["requested"] = to;
				inexact.push_back(approximate);
			}
		}
	}
	if (!inexact.is_empty()) {
		return _inexact_refusal(inexact);
	}
	return Dictionary();
}

// A property the Inspector lists for the node, named without a sub-path.
Dictionary RAHAnimationTools::_property(Node *p_node, const String &p_property) {
	if (p_property.is_empty()) {
		return Read::error("bad_argument", "property must not be empty");
	}
	if (p_property.contains_char(':')) {
		return _refused("bad_argument", "property_path", "property must be a plain property name; sub-resource paths are not supported: " + Read::safe_text(p_property));
	}
	List<PropertyInfo> properties;
	p_node->get_property_list(&properties);
	for (const PropertyInfo &info : properties) {
		if (info.name != p_property) {
			continue;
		}
		if (!(info.usage & PROPERTY_USAGE_EDITOR) || (info.usage & (PROPERTY_USAGE_GROUP | PROPERTY_USAGE_CATEGORY | PROPERTY_USAGE_SUBGROUP))) {
			break;
		}
		return Dictionary();
	}
	return _refused("bad_argument", "property", "the Inspector does not list this property for " + p_node->get_class() + ": " + Read::safe_text(p_property));
}

Dictionary RAHAnimationTools::_describe(const Ref<Animation> &p_animation, bool p_keys) {
	Array tracks;
	int listed = 0;
	bool truncated = false;
	Read::Encoder encoder;
	for (int i = 0; i < p_animation->get_track_count(); i++) {
		Dictionary track;
		const Animation::TrackType type = p_animation->track_get_type(i);
		track["index"] = i;
		track["type"] = _type_name(type);
		track["path"] = Read::safe_text(String(p_animation->track_get_path(i)));
		track["interpolation"] = interpolation_name(p_animation->track_get_interpolation_type(i));
		track["loop_wrap"] = p_animation->track_get_interpolation_loop_wrap(i);
		track["enabled"] = p_animation->track_is_enabled(i);
		track["imported"] = p_animation->track_is_imported(i);
		const bool compressed = p_animation->track_is_compressed(i);
		track["compressed"] = compressed;
		if (type == Animation::TYPE_VALUE) {
			track["update"] = update_name(p_animation->value_track_get_update_mode(i));
		}
		const int count = compressed ? 0 : p_animation->track_get_key_count(i);
		track["key_count"] = compressed ? p_animation->track_get_key_count(i) : count;
		if (p_keys && !compressed) {
			Array keys;
			for (int k = 0; k < count; k++) {
				if (listed >= MAX_LISTED_KEYS) {
					truncated = true;
					break;
				}
				Dictionary key;
				key["time"] = p_animation->track_get_key_time(i, k);
				key["transition"] = p_animation->track_get_key_transition(i, k);
				key["value"] = encoder.encode(p_animation->track_get_key_value(i, k));
				keys.push_back(key);
				listed++;
			}
			track["keys"] = keys;
		}
		tracks.push_back(track);
	}
	Dictionary result;
	result["name"] = Read::safe_text(p_animation->get_name());
	result["length"] = p_animation->get_length();
	result["loop_mode"] = int(p_animation->get_loop_mode());
	result["step"] = p_animation->get_step();
	result["tracks"] = tracks;
	if (truncated) {
		result["truncated"] = true;
	}
	return encoder.finish(result);
}

Dictionary RAHAnimationTools::_list(const Dictionary &p_args) {
	Target target;
	// The animation is optional for the listing; the lookup wants one, so find the player alone first.
	Dictionary arguments = p_args.duplicate();
	const String name = p_args.get("animation", "");
	if (name.is_empty()) {
		Dictionary failure = Read::path(p_args["scene"], target.path);
		if (!failure.is_empty()) {
			return failure;
		}
		EditorData &data = EditorNode::get_editor_data();
		target.index = data.get_edited_scene_from_path(target.path);
		if (target.index < 0) {
			return Read::error("not_open", "scene must be open: " + target.path);
		}
		target.root = data.get_edited_scene_root(target.index);
		Node *node = nullptr;
		failure = RAHNodeTools::_address(target.root, p_args["player"], node);
		if (!failure.is_empty()) {
			return failure;
		}
		AnimationPlayer *player = Object::cast_to<AnimationPlayer>(node);
		if (!player) {
			return _refused("bad_argument", "not_animation_player", "player must be an AnimationPlayer: " + Read::safe_text(String(p_args["player"])));
		}
		List<StringName> names;
		player->get_animation_list(&names);
		Vector<String> sorted;
		for (const StringName &entry : names) {
			sorted.push_back(entry);
		}
		sorted.sort();
		Array animations;
		for (const String &entry : sorted) {
			const Ref<Animation> animation = player->get_animation(entry);
			Dictionary item;
			item["name"] = Read::safe_text(entry);
			item["length"] = animation->get_length();
			item["tracks"] = animation->get_track_count();
			item["in_scene"] = built_in_to(animation, target.path);
			animations.push_back(item);
		}
		Dictionary result;
		result["scene"] = target.path;
		result["player"] = String(target.root->get_path_to(player));
		result["animations"] = animations;
		result["assigned"] = Read::safe_text(player->get_assigned_animation());
		return result;
	}
	Dictionary failure = _target(p_args, target, false);
	if (!failure.is_empty()) {
		return failure;
	}
	Dictionary result = _describe(target.animation, true);
	result["scene"] = target.path;
	result["player"] = String(target.root->get_path_to(target.player));
	result["animation"] = Read::safe_text(target.name);
	result["in_scene"] = built_in_to(target.animation, target.path);
	return result;
}

Dictionary RAHAnimationTools::_insert(const Dictionary &p_args) {
	Target target;
	Dictionary failure = _target(p_args, target, true);
	if (!failure.is_empty()) {
		return failure;
	}
	const String property = p_args["property"];
	Vector<Node *> nodes;
	failure = RAHNodeTools::_nodes(target.root, p_args["nodes"], nodes, false);
	if (!failure.is_empty()) {
		return failure;
	}
	for (Node *node : nodes) {
		failure = RAHNodeTools::_visible(target.root, node, false);
		if (!failure.is_empty()) {
			return failure;
		}
		failure = _property(node, property);
		if (!failure.is_empty()) {
			return failure;
		}
		if (property == "current_animation" && node == target.player) {
			return _refused("bad_argument", "self_animation", "an AnimationPlayer cannot animate itself, only other players");
		}
	}
	float time = 0;
	failure = _time(target.animation, p_args["time"], "time", time);
	if (!failure.is_empty()) {
		return failure;
	}

	// Queue the keys as the Inspector's key icon does, then read what the confirmation would ask.
	EditorNode::get_singleton()->push_item(nodes[0]);
	target.editor->make_insert_queue();
	for (Node *node : nodes) {
		target.editor->insert_node_value_key(node, property, false, false, time);
	}
	const AnimationTrackEditor::InsertOptions options = target.editor->get_insert_options();
	if (options.plans.is_empty()) {
		target.editor->cancel_insert_queue();
		return Read::error("conflict", "the editor queued no key for this property");
	}
	const bool reset_explicit = p_args.has("reset");
	const bool bezier_explicit = p_args.has("bezier");
	const bool reset = reset_explicit ? bool(p_args["reset"]) : (options.reset_allowed && bool(EDITOR_GET("editors/animation/default_create_reset_tracks")));
	const bool bezier = bezier_explicit ? bool(p_args["bezier"]) : (options.bezier_allowed && bool(EDITOR_GET("editors/animation/default_create_bezier_tracks")));
	if (reset_explicit && reset && !options.reset_allowed) {
		target.editor->cancel_insert_queue();
		return _refused("bad_argument", "reset_unavailable", "the dialog would not offer RESET tracks here (read-only library, the RESET animation itself, or no resettable track)");
	}
	if (bezier_explicit && bezier && !options.bezier_allowed) {
		target.editor->cancel_insert_queue();
		return _refused("bad_argument", "bezier_unavailable", "the dialog would not offer Bezier curves here (only int, float, Vector2, Vector3, Quaternion, Plane and Color values qualify)");
	}
	if (reset) {
		// The RESET animation and the library that would receive it must live in this scene.
		const StringName reset_name = SceneStringName(RESET);
		bool outside = false;
		if (target.player->has_animation(reset_name)) {
			outside = !built_in_to(target.player->get_animation(reset_name), target.path);
		} else if (target.player->has_animation_library(StringName())) {
			outside = !built_in_to(target.player->get_animation_library(StringName()), target.path);
		}
		if (outside) {
			target.editor->cancel_insert_queue();
			return _refused("not_editable", "external_reset", "the RESET animation, or the library that would receive it, is not stored in this scene");
		}
	}
	Array conflicts;
	Array inexact;
	for (const AnimationTrackEditor::InsertPlan &plan : options.plans) {
		if (plan.track_idx < 0) {
			continue;
		}
		const int approx_found = target.animation->track_find_key(plan.track_idx, time, Animation::FIND_MODE_APPROX);
		const int count = target.animation->track_get_key_count(plan.track_idx);
		for (int existing = 0; existing < count; existing++) {
			const double existing_time = target.animation->track_get_key_time(plan.track_idx, existing);
			if (!Math::is_equal_approx(existing_time, double(time))) {
				continue;
			}
			Dictionary item;
			item["track"] = plan.track_idx;
			item["path"] = Read::safe_text(String(plan.path));
			item["time"] = existing_time;
			conflicts.push_back(item);
			if (_inexact(target.animation, plan.track_idx, existing, time) || approx_found != existing) {
				Dictionary approximate = item.duplicate();
				approximate["requested"] = time;
				inexact.push_back(approximate);
			}
		}
	}
	// Refused with or without overwrite: the editor's undo would lose the key's own time (E33).
	if (!inexact.is_empty()) {
		target.editor->cancel_insert_queue();
		return _inexact_refusal(inexact);
	}
	if (!conflicts.is_empty() && !bool(p_args.get("overwrite", false))) {
		target.editor->cancel_insert_queue();
		Dictionary details;
		details["keys"] = conflicts;
		return _refused("conflict", "key_exists", "a key already exists at this time; pass overwrite to replace its value (its transition stays)", details);
	}

	const int tracks_before = target.animation->get_track_count();
	const bool reset_before = target.player->has_animation(SceneStringName(RESET));
	const int reset_tracks_before = reset_before ? target.player->get_animation(SceneStringName(RESET))->get_track_count() : 0;
	const HistoryMark mark(target.history);
	target.editor->commit_insert_queue_with(reset, bezier);
	if (!mark.changed()) {
		return Read::error("conflict", "the editor recorded no animation action");
	}
	if (nodes.size() == 1) {
		select(nodes);
	} else {
		// Several keyed nodes leave the editor's multi-node edit, which resolves its nodes against whatever
		// scene is current and logs errors once a revert or close replaces the scene (M6C-D13, as D8).
		EditorNode::get_singleton()->get_editor_selection()->clear();
	}

	Array keys;
	for (const AnimationTrackEditor::InsertPlan &plan : options.plans) {
		if (plan.track_idx < 0) {
			continue;
		}
		Dictionary item;
		item["track"] = plan.track_idx;
		item["path"] = Read::safe_text(String(plan.path));
		item["type"] = _type_name(plan.type);
		item["time"] = time;
		item["created"] = false;
		bool replaced = false;
		for (const Variant &entry : conflicts) {
			replaced = replaced || int(Dictionary(entry)["track"]) == plan.track_idx;
		}
		item["replaced"] = replaced;
		keys.push_back(item);
	}
	Array created;
	for (int i = tracks_before; i < target.animation->get_track_count(); i++) {
		Dictionary item;
		item["track"] = i;
		item["path"] = Read::safe_text(String(target.animation->track_get_path(i)));
		item["type"] = _type_name(target.animation->track_get_type(i));
		created.push_back(item);
		Dictionary key = item.duplicate();
		key["time"] = time;
		key["created"] = true;
		key["replaced"] = false;
		keys.push_back(key);
	}
	Dictionary reset_result;
	reset_result["enabled"] = reset;
	reset_result["animation_created"] = !reset_before && target.player->has_animation(SceneStringName(RESET));
	reset_result["tracks_added"] = target.player->has_animation(SceneStringName(RESET)) ? target.player->get_animation(SceneStringName(RESET))->get_track_count() - reset_tracks_before : 0;
	Dictionary result;
	result["scene"] = target.path;
	result["player"] = String(target.root->get_path_to(target.player));
	result["animation"] = Read::safe_text(target.name);
	result["time"] = time;
	result["keys"] = keys;
	result["tracks_created"] = created;
	result["reset"] = reset_result;
	result["bezier"] = bezier;
	result["history"] = "scene";
	return RAHNodeTools::_save(result, target.path, target.index, p_args.get("save", true));
}

Dictionary RAHAnimationTools::_delete(const Dictionary &p_args) {
	Target target;
	Dictionary failure = _target(p_args, target, true);
	if (!failure.is_empty()) {
		return failure;
	}
	Vector<Vector2i> keys;
	failure = _keys(target.animation, p_args["keys"], keys);
	if (!failure.is_empty()) {
		return failure;
	}
	const Array deleted = _described_keys(target.animation, keys);
	const HistoryMark mark(target.history);
	target.editor->select_keys(keys);
	target.editor->delete_selected_keys();
	if (!mark.changed()) {
		target.editor->_clear_selection(true);
		return Read::error("conflict", "the editor recorded no animation action");
	}
	Dictionary result;
	result["scene"] = target.path;
	result["player"] = String(target.root->get_path_to(target.player));
	result["animation"] = Read::safe_text(target.name);
	result["deleted"] = deleted;
	result["history"] = "scene";
	return RAHNodeTools::_save(result, target.path, target.index, p_args.get("save", true));
}

Dictionary RAHAnimationTools::_move(const Dictionary &p_args) {
	Target target;
	Dictionary failure = _target(p_args, target, true);
	if (!failure.is_empty()) {
		return failure;
	}
	Vector<Vector2i> keys;
	failure = _keys(target.animation, p_args["keys"], keys);
	if (!failure.is_empty()) {
		return failure;
	}
	float offset = 0;
	failure = _offset(p_args["offset"], offset);
	if (!failure.is_empty()) {
		return failure;
	}
	Array moves;
	Array overlapped;
	failure = _move_plan(target.animation, keys, offset, moves, overlapped);
	if (!failure.is_empty()) {
		return failure;
	}
	if (!overlapped.is_empty() && !bool(p_args.get("overwrite", false))) {
		Dictionary details;
		details["keys"] = overlapped;
		return _refused("conflict", "key_exists", "a moved key would replace another key; pass overwrite to remove the replaced key", details);
	}
	const HistoryMark mark(target.history);
	target.editor->select_keys(keys);
	target.editor->move_selected_keys(offset);
	if (!mark.changed()) {
		target.editor->_clear_selection(true);
		return Read::error("conflict", "the editor recorded no animation action");
	}
	Dictionary result;
	result["scene"] = target.path;
	result["player"] = String(target.root->get_path_to(target.player));
	result["animation"] = Read::safe_text(target.name);
	result["offset"] = offset;
	result["moved"] = moves;
	result["replaced"] = overlapped;
	result["history"] = "scene";
	return RAHNodeTools::_save(result, target.path, target.index, p_args.get("save", true));
}

// Test-only: pins or unpins the Animation panel as the pin button does, so a gate can reach the pinned refusal.
Dictionary RAHAnimationTools::_test_pin(const Dictionary &p_args) {
	AnimationPlayerEditor *panel = AnimationPlayerEditor::get_singleton();
	Button *pin = panel ? find_pin(panel) : nullptr;
	if (!pin) {
		return Read::error("not_ready", "the Animation panel's pin button is not available");
	}
	pin->set_pressed(bool(p_args["pinned"]));
	pin->emit_signal(SceneStringName(pressed));
	Dictionary result;
	result["pinned"] = panel->is_pinned();
	return result;
}

void RAHAnimationTools::register_tools(RAHRegistry *p_registry) {
	if (OS::get_singleton()->get_environment("RAH_TEST_TOOLS") == "1") {
		Dictionary pinned;
		pinned["type"] = "boolean";
		pinned["description"] = "Whether the Animation panel is pinned to its current player.";
		Dictionary properties;
		properties["pinned"] = pinned;
		Dictionary schema;
		schema["type"] = "object";
		schema["properties"] = properties;
		schema["required"] = Array{ "pinned" };
		Dictionary annotations;
		annotations["readOnlyHint"] = false;
		annotations["destructiveHint"] = false;
		annotations["idempotentHint"] = true;
		annotations["openWorldHint"] = false;
		Dictionary descriptor;
		descriptor["name"] = "rah_test_animation_pin";
		descriptor["description"] = "Test-only: pin or unpin the Animation panel, guarded by RAH_TEST_TOOLS=1.";
		descriptor["input_schema"] = schema;
		descriptor["annotations"] = annotations;
		descriptor["contexts"] = RAHLive::contexts("rah_test_animation_pin");
		p_registry->register_core_tool(descriptor, callable_mp(this, &RAHAnimationTools::_test_pin));
	}
	for (const String &name : { "animation_keys", "animation_key_insert", "animation_key_delete", "animation_key_move" }) {
		Dictionary properties;
		Array required{ "scene", "player" };
		properties["scene"] = field("string", Variant(), "Scene res:// path of an open scene (animation_keys) or one to open and make current (the editing tools).");
		properties["player"] = field("string", Variant(), "AnimationPlayer path relative to the scene root.");
		Callable handler;
		String description;
		bool read_only = false;
		bool destructive = false;
		if (name == "animation_keys") {
			properties["animation"] = field("string", "", "Animation name with its library prefix (\"library/name\"); empty lists the player's animations.");
			handler = callable_mp(this, &RAHAnimationTools::_list);
			description = "List a player's animations, or one animation's tracks (index, type, path, interpolation, update mode, loop wrap) and keys (time, transition, encoded value), from the live scene including unsaved edits. Use the track index and key time with the animation_key_* tools. in_scene says whether the editing tools can edit the animation.";
			read_only = true;
		} else {
			properties["animation"] = field("string", Variant(), "Animation name with its library prefix (\"library/name\"). Must be stored in the scene.");
			properties["save"] = field("boolean", true, "Save through the editor; false leaves unsaved edits.");
			required.push_back("animation");
			if (name == "animation_key_insert") {
				properties["nodes"] = field("array", Array(), "Nonempty relative node paths; every node's property is keyed in one action (the Inspector's multi-node key).");
				properties["property"] = field("string", Variant(), "A plain property name the Inspector lists, such as position or modulate. The key holds the node's current value; change it first with node_set_property.");
				properties["time"] = field("number", Variant(), "Key time in seconds, from 0 to the animation's length (float precision, as the editor's cursor).");
				properties["reset"] = field("boolean", Variant(), "Answer to the dialog's Create RESET Track(s). Default: the editor setting default_create_reset_tracks, where the dialog would offer it; true where it would not is refused.");
				properties["bezier"] = field("boolean", Variant(), "Answer to the dialog's Use Bezier Curves, for new tracks. Default: the editor setting default_create_bezier_tracks, where offered; true where it would not be is refused.");
				properties["overwrite"] = field("boolean", false, "Replace a value already keyed at that time (the editor replaces silently and keeps the key's transition); otherwise refused as conflict (key_exists). A key that is only approximately at that time, not exactly, is refused as conflict (inexact_overlap) either way.");
				required.append_array(Array{ "nodes", "property", "time" });
				handler = callable_mp(this, &RAHAnimationTools::_insert);
				description = "Key node properties as the Inspector's key icon does: every existing value or Bezier track for the property is keyed, else a new value track is created (Bezier tracks per component when asked), with the editor's update mode and interpolation, and RESET tracks when answered. One Animation Insert Key undo action. The value is the node's current value. Refused: animations outside the scene, read-only or pinned panels, nodes the Scene dock does not list, properties the Inspector does not list, times outside the animation or not finite, keys only approximately at the time.";
			} else {
				properties["keys"] = keys_field("Nonempty list of existing keys, each {track, time}; the editor's selection of keys.");
				required.push_back("keys");
				if (name == "animation_key_delete") {
					handler = callable_mp(this, &RAHAnimationTools::_delete);
					description = "Delete keys as Delete Selection does, in one Animation Delete Keys undo action. Tracks stay, even when empty. A missing key is not_found.";
					destructive = true;
				} else {
					properties["offset"] = field("number", Variant(), "Seconds to move every listed key by, positive or negative, nonzero.");
					properties["overwrite"] = field("boolean", false, "Let a moved key replace an unselected key at its new time (the editor does so silently, and undo restores it); otherwise refused as conflict (key_exists). A key that would land only approximately on, not exactly at, another key is refused as conflict (inexact_overlap) either way.");
					required.push_back("offset");
					handler = callable_mp(this, &RAHAnimationTools::_move);
					description = "Move keys by an offset as dragging the selection does, in one Animation Move Keys undo action. A key may not move before 0 (time_out_of_range); past the animation's length is allowed, as in the editor. An offset or destination that is not finite as a float is refused (not_finite).";
					destructive = true;
				}
			}
		}
		Dictionary schema;
		schema["type"] = "object";
		schema["properties"] = properties;
		schema["required"] = required;
		Dictionary annotations;
		annotations["readOnlyHint"] = read_only;
		annotations["destructiveHint"] = destructive;
		annotations["idempotentHint"] = read_only;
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
