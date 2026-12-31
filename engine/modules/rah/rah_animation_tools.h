/**************************************************************************/
/*  rah_animation_tools.h                                                 */
/**************************************************************************/
/*  Redot Application Harness (RAH). MIT License. See LICENSE.            */
/**************************************************************************/

#pragma once

#include "core/math/vector2i.h"
#include "core/object/object.h"
#include "core/object/ref_counted.h"
#include "core/templates/vector.h"
#include "scene/resources/animation.h"

class AnimationPlayer;
class AnimationTrackEditor;
class Node;
class RAHRegistry;

// animation_keys, animation_key_insert, animation_key_delete and animation_key_move: the Animation
// editor's key commands (inspector key icon, Delete Keys, Move Keys) with explicit arguments (patch 0027).
// The commands run in the editor's own Animation panel, which the tools aim at the requested player and
// animation first, the way selecting the player and choosing the animation does.
class RAHAnimationTools : public Object {
	GDCLASS(RAHAnimationTools, Object);
	friend struct RAHAnimationToolsTestAccess;

	struct Target {
		String path; // The scene.
		int index = -1; // Its tab.
		Node *root = nullptr;
		AnimationPlayer *player = nullptr;
		String name; // The animation, with its library prefix.
		Ref<Animation> animation;
		AnimationTrackEditor *editor = nullptr;
		int history = 0; // The scene's undo history.
	};

	static Dictionary _refused(const String &p_code, const String &p_reason, const String &p_message, const Dictionary &p_details = Dictionary());
	static Dictionary _target(const Dictionary &p_args, Target &r_target, bool p_edit);
	static Dictionary _animation_owned(const Ref<Animation> &p_animation, const String &p_scene, const String &p_what);
	static Dictionary _focus(Target &r_target);
	static Dictionary _time(const Ref<Animation> &p_animation, const Variant &p_time, const String &p_name, float &r_time);
	static Dictionary _offset(const Variant &p_offset, float &r_offset);
	static bool _inexact(const Ref<Animation> &p_animation, int p_track, int p_key, float p_time);
	static Dictionary _inexact_refusal(const Array &p_keys);
	static Dictionary _keys(const Ref<Animation> &p_animation, const Variant &p_keys, Vector<Vector2i> &r_keys);
	static Dictionary _move_plan(const Ref<Animation> &p_animation, const Vector<Vector2i> &p_keys, float p_offset, Array &r_moves, Array &r_overlapped);
	static Dictionary _property(Node *p_node, const String &p_property);
	static Dictionary _describe(const Ref<Animation> &p_animation, bool p_keys);
	static Array _described_keys(const Ref<Animation> &p_animation, const Vector<Vector2i> &p_keys);
	static String _type_name(int p_type);
	Dictionary _list(const Dictionary &p_args);
	Dictionary _insert(const Dictionary &p_args);
	Dictionary _delete(const Dictionary &p_args);
	Dictionary _move(const Dictionary &p_args);
	Dictionary _test_pin(const Dictionary &p_args);

protected:
	static void _bind_methods() {}

public:
	void register_tools(RAHRegistry *p_registry);
};
