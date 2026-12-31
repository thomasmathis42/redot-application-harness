/**************************************************************************/
/*  test_rah_animation_tools.h                                            */
/**************************************************************************/
/*  Redot Application Harness (RAH). MIT License. See LICENSE.            */
/**************************************************************************/

#pragma once

#include "../rah_animation_tools.h"
#include "../rah_registry.h"
#include "core/object/undo_redo.h"
#include "scene/2d/node_2d.h"
#include "scene/main/node.h"
#include "scene/resources/animation.h"
#include "tests/test_macros.h"

struct RAHAnimationToolsTestAccess {
	static Dictionary time(const Ref<Animation> &p_animation, const Variant &p_time, float &r_time) { return RAHAnimationTools::_time(p_animation, p_time, "time", r_time); }
	static Dictionary offset(const Variant &p_offset, float &r_offset) { return RAHAnimationTools::_offset(p_offset, r_offset); }
	static bool inexact(const Ref<Animation> &p_animation, int p_track, int p_key, float p_time) { return RAHAnimationTools::_inexact(p_animation, p_track, p_key, p_time); }
	static Dictionary keys(const Ref<Animation> &p_animation, const Variant &p_keys, Vector<Vector2i> &r_keys) { return RAHAnimationTools::_keys(p_animation, p_keys, r_keys); }
	static Dictionary move_plan(const Ref<Animation> &p_animation, const Vector<Vector2i> &p_keys, float p_offset, Array &r_moves, Array &r_overlapped) { return RAHAnimationTools::_move_plan(p_animation, p_keys, p_offset, r_moves, r_overlapped); }
	static Dictionary property(Node *p_node, const String &p_property) { return RAHAnimationTools::_property(p_node, p_property); }
	static Dictionary describe(const Ref<Animation> &p_animation, bool p_keys) { return RAHAnimationTools::_describe(p_animation, p_keys); }
	static Dictionary animation_owned(const Ref<Animation> &p_animation, const String &p_scene) { return RAHAnimationTools::_animation_owned(p_animation, p_scene, "the animation"); }
	static String type_name(int p_type) { return RAHAnimationTools::_type_name(p_type); }
};

namespace TestRAHAnimationTools {

static String reason(const Dictionary &p_failure) {
	return Dictionary(p_failure["details"]).get("reason", "");
}

static Dictionary key(int p_track, double p_time) {
	Dictionary item;
	item["track"] = p_track;
	item["time"] = p_time;
	return item;
}

// Two value tracks: Sprite:position with keys at 0, 0.5 and 1, and Sprite:modulate with keys at 0 and 1.
static Ref<Animation> sample() {
	Ref<Animation> animation;
	animation.instantiate();
	animation->set_length(2.0);
	const int position = animation->add_track(Animation::TYPE_VALUE);
	animation->track_set_path(position, NodePath("Sprite:position"));
	animation->track_insert_key(position, 0.0, Vector2(0, 0));
	animation->track_insert_key(position, 0.5, Vector2(5, 5));
	animation->track_insert_key(position, 1.0, Vector2(10, 10));
	const int modulate = animation->add_track(Animation::TYPE_VALUE);
	animation->track_set_path(modulate, NodePath("Sprite:modulate"));
	animation->track_insert_key(modulate, 0.0, Color(1, 1, 1, 1));
	animation->track_insert_key(modulate, 1.0, Color(1, 0, 0, 1));
	return animation;
}

TEST_CASE("[RAH] Animation tool descriptors are strict and the readers are read-only") {
	RAHRegistry registry;
	RAHAnimationTools tools;
	tools.register_tools(&registry);
	for (const String &name : { "animation_keys", "animation_key_insert", "animation_key_delete", "animation_key_move" }) {
		CHECK(registry.has_tool(name));
		const Dictionary descriptor = registry.get_tool_descriptor(name);
		CHECK(bool(Dictionary(descriptor["annotations"])["readOnlyHint"]) == (name == "animation_keys"));
		CHECK(bool(registry.call_tool(name, Dictionary())["protocol_error"]));
		Dictionary args;
		args["scene"] = "res://main.tscn";
		args["player"] = "Player";
		args["extra"] = true;
		CHECK(bool(registry.call_tool(name, args)["protocol_error"]));
	}
	Dictionary args;
	args["scene"] = "res://main.tscn";
	args["player"] = "Player";
	args["animation"] = "walk";
	args["keys"] = Array{ key(0, 0.5) };
	CHECK(bool(registry.call_tool("animation_key_delete", args)["protocol_error"]) == false);
	args["keys"] = Array{ 1 };
	CHECK(bool(registry.call_tool("animation_key_delete", args)["protocol_error"]));
	args["keys"] = Array{ Dictionary() };
	CHECK(bool(registry.call_tool("animation_key_delete", args)["protocol_error"]));
	Dictionary extra_key = key(0, 0.5);
	extra_key["extra"] = 1;
	args["keys"] = Array{ extra_key };
	CHECK(bool(registry.call_tool("animation_key_delete", args)["protocol_error"]));
	args["keys"] = Array{ key(0, 0.5) };
	CHECK(bool(registry.call_tool("animation_key_move", args)["protocol_error"])); // offset is required.
	args["offset"] = "later";
	CHECK(bool(registry.call_tool("animation_key_move", args)["protocol_error"]));
	Dictionary insert;
	insert["scene"] = "res://main.tscn";
	insert["player"] = "Player";
	insert["animation"] = "walk";
	insert["nodes"] = Array{ "Sprite" };
	insert["property"] = "position";
	CHECK(bool(registry.call_tool("animation_key_insert", insert)["protocol_error"])); // time is required.
	insert["time"] = 0.5;
	insert["reset"] = "yes";
	CHECK(bool(registry.call_tool("animation_key_insert", insert)["protocol_error"]));
}

TEST_CASE("[RAH] Key times lie within the animation, at float precision") {
	const Ref<Animation> animation = sample();
	float time = -1;
	CHECK(RAHAnimationToolsTestAccess::time(animation, 0, time).is_empty());
	CHECK(time == 0.0f);
	CHECK(RAHAnimationToolsTestAccess::time(animation, 2.0, time).is_empty());
	CHECK(RAHAnimationToolsTestAccess::time(animation, 0.1, time).is_empty());
	CHECK(time == float(0.1));
	CHECK(reason(RAHAnimationToolsTestAccess::time(animation, -0.001, time)) == "time_out_of_range");
	CHECK(reason(RAHAnimationToolsTestAccess::time(animation, 2.001, time)) == "time_out_of_range");
	CHECK_FALSE(RAHAnimationToolsTestAccess::time(animation, "1", time).is_empty());
	CHECK_FALSE(RAHAnimationToolsTestAccess::time(animation, Math::INF, time).is_empty());
	CHECK_FALSE(RAHAnimationToolsTestAccess::time(animation, Math::NaN, time).is_empty());
}

TEST_CASE("[RAH] Times and offsets are validated after conversion to the editor's float") {
	const Ref<Animation> animation = sample();
	float time = 0;
	// Finite as a double, infinite as a float.
	CHECK(reason(RAHAnimationToolsTestAccess::time(animation, 1e100, time)) == "not_finite");
	CHECK(reason(RAHAnimationToolsTestAccess::time(animation, -1e100, time)) == "not_finite");
	CHECK(reason(RAHAnimationToolsTestAccess::time(animation, 3.5e38, time)) == "not_finite");
	CHECK(reason(RAHAnimationToolsTestAccess::time(animation, Math::INF, time)) == "not_finite");
	CHECK(reason(RAHAnimationToolsTestAccess::time(animation, Math::NaN, time)) == "not_finite");
	// A huge float is finite, and then outside the animation: a different refusal.
	CHECK(reason(RAHAnimationToolsTestAccess::time(animation, 3.0e38, time)) == "time_out_of_range");
	CHECK(RAHAnimationToolsTestAccess::time(animation, 1.5, time).is_empty());

	float offset = 0;
	CHECK(RAHAnimationToolsTestAccess::offset(0.25, offset).is_empty());
	CHECK(offset == 0.25f);
	CHECK(RAHAnimationToolsTestAccess::offset(-2, offset).is_empty());
	CHECK(offset == -2.0f);
	CHECK(reason(RAHAnimationToolsTestAccess::offset(1e100, offset)) == "not_finite");
	CHECK(reason(RAHAnimationToolsTestAccess::offset(-1e100, offset)) == "not_finite");
	CHECK(reason(RAHAnimationToolsTestAccess::offset(Math::INF, offset)) == "not_finite");
	CHECK(reason(RAHAnimationToolsTestAccess::offset(Math::NaN, offset)) == "not_finite");
	CHECK(reason(RAHAnimationToolsTestAccess::offset(0.0, offset)) == "zero_offset");
	CHECK(reason(RAHAnimationToolsTestAccess::offset(1e-9, offset)) == "zero_offset");
	CHECK_FALSE(RAHAnimationToolsTestAccess::offset("1", offset).is_empty());

	// A destination that overflows although the key time and the offset are both finite floats.
	Ref<Animation> far_key;
	far_key.instantiate();
	const int track = far_key->add_track(Animation::TYPE_VALUE);
	far_key->track_set_path(track, NodePath("Sprite:position"));
	far_key->track_insert_key(track, 3.0e38, Vector2(1, 1));
	Array moves;
	Array overlapped;
	CHECK(RAHAnimationToolsTestAccess::offset(3.0e38, offset).is_empty());
	CHECK(reason(RAHAnimationToolsTestAccess::move_plan(far_key, Vector<Vector2i>{ Vector2i(0, 0) }, offset, moves, overlapped)) == "not_finite");
	// A finite destination is still accepted.
	CHECK(RAHAnimationToolsTestAccess::move_plan(far_key, Vector<Vector2i>{ Vector2i(0, 0) }, -1.0e38f, moves, overlapped).is_empty());
}

// Move Keys as the editor records it (the undo of a replaced key restores it at the destination time),
// replayed on the animation so the result of its undo can be compared with the original.
static void stock_move_and_undo(const Ref<Animation> &p_animation, Vector<Vector2i> p_keys, float p_offset) {
	p_keys.sort();
	struct Restore {
		int track;
		float time;
		Variant value;
		float transition;
	};
	Vector<Restore> restore;
	Vector<float> positions;
	for (const Vector2i &key : p_keys) {
		positions.push_back(p_animation->track_get_key_time(key.x, key.y));
	}
	UndoRedo *undo_redo = memnew(UndoRedo);
	undo_redo->create_action("Animation Move Keys");
	for (int i = p_keys.size() - 1; i >= 0; i--) {
		undo_redo->add_do_method(callable_mp(p_animation.ptr(), &Animation::track_remove_key).bind(p_keys[i].x, p_keys[i].y));
	}
	for (int i = p_keys.size() - 1; i >= 0; i--) {
		const float to = positions[i] + p_offset;
		const int other = p_animation->track_find_key(p_keys[i].x, to, Animation::FIND_MODE_APPROX);
		if (other == -1 || p_keys.has(Vector2i(p_keys[i].x, other))) {
			continue;
		}
		undo_redo->add_do_method(callable_mp(p_animation.ptr(), &Animation::track_remove_key_at_time).bind(p_keys[i].x, to));
		restore.push_back({ p_keys[i].x, to, p_animation->track_get_key_value(p_keys[i].x, other), p_animation->track_get_key_transition(p_keys[i].x, other) });
	}
	for (int i = p_keys.size() - 1; i >= 0; i--) {
		undo_redo->add_do_method(callable_mp(p_animation.ptr(), &Animation::track_insert_key).bind(p_keys[i].x, positions[i] + p_offset, p_animation->track_get_key_value(p_keys[i].x, p_keys[i].y), p_animation->track_get_key_transition(p_keys[i].x, p_keys[i].y)));
	}
	for (int i = p_keys.size() - 1; i >= 0; i--) {
		undo_redo->add_undo_method(callable_mp(p_animation.ptr(), &Animation::track_remove_key_at_time).bind(p_keys[i].x, positions[i] + p_offset));
	}
	for (int i = p_keys.size() - 1; i >= 0; i--) {
		undo_redo->add_undo_method(callable_mp(p_animation.ptr(), &Animation::track_insert_key).bind(p_keys[i].x, positions[i], p_animation->track_get_key_value(p_keys[i].x, p_keys[i].y), p_animation->track_get_key_transition(p_keys[i].x, p_keys[i].y)));
	}
	for (const Restore &entry : restore) {
		undo_redo->add_undo_method(callable_mp(p_animation.ptr(), &Animation::track_insert_key).bind(entry.track, entry.time, entry.value, entry.transition));
	}
	undo_redo->commit_action();
	undo_redo->undo();
	memdelete(undo_redo);
}

TEST_CASE("[RAH] An exact overlap overwrite undoes to the original animation, an approximate one does not") {
	// Exact: moving the key at 0 by 0.5 displaces the key at 0.5, and the undo restores it at its own time.
	Ref<Animation> animation = sample();
	animation->track_set_key_transition(0, 1, 2.5f); // A transition that must come back too.
	const Dictionary original = RAHAnimationToolsTestAccess::describe(animation, true);
	Array moves;
	Array overlapped;
	CHECK(RAHAnimationToolsTestAccess::move_plan(animation, Vector<Vector2i>{ Vector2i(0, 0) }, 0.5f, moves, overlapped).is_empty());
	REQUIRE(overlapped.size() == 1);
	CHECK_FALSE(RAHAnimationToolsTestAccess::inexact(animation, 0, 1, 0.5f));
	stock_move_and_undo(animation, Vector<Vector2i>{ Vector2i(0, 0) }, 0.5f);
	CHECK(RAHAnimationToolsTestAccess::describe(animation, true) == original);
	CHECK(animation->track_get_key_transition(0, 1) == 2.5f);

	// Approximate: a key at 0.500001 is displaced by the same move. The editor's undo puts it back at 0.5,
	// which the tool refuses beforehand (E33).
	Ref<Animation> approximate = sample();
	approximate->track_remove_key(0, 1);
	approximate->track_insert_key(0, 0.500001, Vector2(5, 5), 2.5f);
	const Dictionary approximate_original = RAHAnimationToolsTestAccess::describe(approximate, true);
	CHECK(RAHAnimationToolsTestAccess::inexact(approximate, 0, 1, 0.5f));
	const Dictionary refusal = RAHAnimationToolsTestAccess::move_plan(approximate, Vector<Vector2i>{ Vector2i(0, 0) }, 0.5f, moves, overlapped);
	CHECK(reason(refusal) == "inexact_overlap");
	const Array near_keys = Dictionary(refusal["details"])["keys"];
	REQUIRE(near_keys.size() == 1);
	CHECK(int(Dictionary(near_keys[0])["track"]) == 0);
	CHECK(float(Dictionary(near_keys[0])["time"]) == 0.500001f);
	CHECK(float(Dictionary(near_keys[0])["requested"]) == 0.5f);
	stock_move_and_undo(approximate, Vector<Vector2i>{ Vector2i(0, 0) }, 0.5f);
	CHECK_FALSE(RAHAnimationToolsTestAccess::describe(approximate, true) == approximate_original);
	CHECK(approximate->track_get_key_time(0, 1) == 0.5f); // The key's own time is lost.
}

TEST_CASE("[RAH] Multi-key move detects unselected keys shadowed by a selected key within CMP_EPSILON") {
	// Track with keys at 0, 0.5 and 0.500015: moving {0, 0.5} by 0.5000075 lands key 0 at 0.5000075,
	// within CMP_EPSILON of both the selected 0.5 key and the unselected 0.500015 key.
	Ref<Animation> shadowed_inexact = memnew(Animation);
	shadowed_inexact->set_length(2.0f);
	shadowed_inexact->add_track(Animation::TYPE_VALUE);
	shadowed_inexact->track_set_path(0, NodePath("Sprite:position"));
	shadowed_inexact->track_insert_key(0, 0.0f, Vector2(0, 0));
	shadowed_inexact->track_insert_key(0, 0.5f, Vector2(10, 10));
	shadowed_inexact->track_insert_key(0, 0.500015f, Vector2(20, 20));

	Array moves;
	Array overlapped;
	const Dictionary refusal = RAHAnimationToolsTestAccess::move_plan(
			shadowed_inexact, Vector<Vector2i>{ Vector2i(0, 0), Vector2i(0, 1) }, 0.5000075f, moves, overlapped);
	CHECK(reason(refusal) == "inexact_overlap");
	const Array near_keys = Dictionary(refusal["details"])["keys"];
	REQUIRE(near_keys.size() == 1);
	CHECK(int(Dictionary(near_keys[0])["track"]) == 0);
	CHECK(Math::is_equal_approx(double(Dictionary(near_keys[0])["time"]), double(0.500015f)));

	// Exact landing on the same 0.500015 key (offset = 0.500015) is governed by overwrite, not refused as inexact.
	const Dictionary exact_ok = RAHAnimationToolsTestAccess::move_plan(
			shadowed_inexact, Vector<Vector2i>{ Vector2i(0, 0), Vector2i(0, 1) }, 0.500015f, moves, overlapped);
	CHECK(exact_ok.is_empty());
	REQUIRE(overlapped.size() == 1);
	if (overlapped.size() == 1) {
		CHECK(Math::is_equal_approx(double(Dictionary(overlapped[0])["time"]), double(0.500015f)));
	}

	// Serialized key times closer than CMP_EPSILON (bypassing track_insert_key): keys at 0, 0.5 and 0.500005.
	// Moving {0, 0.5} by 0.500005 lands key 0 exactly on 0.500005, but stock FIND_MODE_APPROX resolves to the
	// selected 0.5 key and would skip recording 0.500005 for undo. Must be refused as inexact_overlap.
	Ref<Animation> serialized_close = memnew(Animation);
	serialized_close->set_length(2.0f);
	serialized_close->add_track(Animation::TYPE_VALUE);
	serialized_close->track_set_path(0, NodePath("Sprite:position"));
	Dictionary serialized_keys;
	serialized_keys["times"] = PackedFloat32Array{ 0.0f, 0.5f, 0.500005f };
	serialized_keys["transitions"] = PackedFloat32Array{ 1.0f, 1.0f, 1.0f };
	serialized_keys["update"] = 0;
	serialized_keys["values"] = Array{ Vector2(0, 0), Vector2(10, 10), Vector2(20, 20) };
	serialized_close->set("tracks/0/keys", serialized_keys);
	REQUIRE(serialized_close->track_get_key_count(0) == 3);
	const Dictionary shadowed_exact_refusal = RAHAnimationToolsTestAccess::move_plan(
			serialized_close, Vector<Vector2i>{ Vector2i(0, 0), Vector2i(0, 1) }, 0.500005f, moves, overlapped);
	CHECK(reason(shadowed_exact_refusal) == "inexact_overlap");
	const Array shadowed_near_keys = Dictionary(shadowed_exact_refusal["details"])["keys"];
	REQUIRE(shadowed_near_keys.size() == 1);
	if (shadowed_near_keys.size() == 1) {
		CHECK(float(Dictionary(shadowed_near_keys[0])["time"]) == 0.500005f);
	}

	// Moving only the 0.5 key to a clear destination (1.0): undo reinserts at 0.5 via track_insert_key,
	// which would erase the neighboring serialized key at 0.500005. Must be refused as inexact_overlap.
	const Dictionary source_shadow_refusal = RAHAnimationToolsTestAccess::move_plan(
			serialized_close, Vector<Vector2i>{ Vector2i(0, 1) }, 0.5f, moves, overlapped);
	CHECK(reason(source_shadow_refusal) == "inexact_overlap");
	const Array source_near_keys = Dictionary(source_shadow_refusal["details"])["keys"];
	REQUIRE(source_near_keys.size() == 1);
	if (source_near_keys.size() == 1) {
		CHECK(float(Dictionary(source_near_keys[0])["time"]) == 0.500005f);
		CHECK(float(Dictionary(source_near_keys[0])["requested"]) == 0.5f);
	}

	// Moving both 0.5 and 0.500005 together to a clear destination (1.0, 1.000005): both do and undo
	// would collapse them on track_insert_key. Must be refused as inexact_overlap.
	const Dictionary comoved_refusal = RAHAnimationToolsTestAccess::move_plan(
			serialized_close, Vector<Vector2i>{ Vector2i(0, 1), Vector2i(0, 2) }, 0.5f, moves, overlapped);
	CHECK(reason(comoved_refusal) == "inexact_overlap");
}

TEST_CASE("[RAH] Keys are found by track and approximate time, the way the selection identifies them") {
	const Ref<Animation> animation = sample();
	Vector<Vector2i> keys;
	CHECK(RAHAnimationToolsTestAccess::keys(animation, Array{ key(0, 0.5), key(1, 1.0) }, keys).is_empty());
	REQUIRE(keys.size() == 2);
	CHECK(keys[0] == Vector2i(0, 1));
	CHECK(keys[1] == Vector2i(1, 1));
	// A time that differs by float noise names the same key.
	CHECK(RAHAnimationToolsTestAccess::keys(animation, Array{ key(0, 0.5 + 1e-9) }, keys).is_empty());
	CHECK(keys[0] == Vector2i(0, 1));
	CHECK(reason(RAHAnimationToolsTestAccess::keys(animation, Array{ key(0, 0.25) }, keys)) == "key");
	CHECK(reason(RAHAnimationToolsTestAccess::keys(animation, Array{ key(2, 0.0) }, keys)) == "track");
	CHECK(reason(RAHAnimationToolsTestAccess::keys(animation, Array{ key(-1, 0.0) }, keys)) == "track");
	CHECK_FALSE(RAHAnimationToolsTestAccess::keys(animation, Array{ key(0, 0.5), key(0, 0.5) }, keys).is_empty());
	CHECK_FALSE(RAHAnimationToolsTestAccess::keys(animation, Array(), keys).is_empty());
	CHECK(keys.is_empty());
}

TEST_CASE("[RAH] A move refuses negative times and finds the keys it would replace like Move Keys") {
	const Ref<Animation> animation = sample();
	Array moves;
	Array overlapped;
	// Position keys at 0, 0.5, 1: moving the key at 0 by 0.5 lands on the key at 0.5.
	CHECK(RAHAnimationToolsTestAccess::move_plan(animation, Vector<Vector2i>{ Vector2i(0, 0) }, 0.5f, moves, overlapped).is_empty());
	CHECK(moves.size() == 1);
	CHECK(float(Dictionary(moves[0])["to"]) == 0.5f);
	REQUIRE(overlapped.size() == 1);
	CHECK(float(Dictionary(overlapped[0])["time"]) == 0.5f);
	// Moving the keys at 0 and 0.5 together by 0.5: the first lands on a key that moves too, the second on the key at 1.
	CHECK(RAHAnimationToolsTestAccess::move_plan(animation, Vector<Vector2i>{ Vector2i(0, 0), Vector2i(0, 1) }, 0.5f, moves, overlapped).is_empty());
	REQUIRE(overlapped.size() == 1);
	CHECK(float(Dictionary(overlapped[0])["time"]) == 1.0f);
	// Nothing in the way.
	CHECK(RAHAnimationToolsTestAccess::move_plan(animation, Vector<Vector2i>{ Vector2i(1, 0) }, 0.25f, moves, overlapped).is_empty());
	CHECK(overlapped.is_empty());
	// Before 0 is refused, past the end is not.
	CHECK(reason(RAHAnimationToolsTestAccess::move_plan(animation, Vector<Vector2i>{ Vector2i(0, 1) }, -0.75f, moves, overlapped)) == "time_out_of_range");
	CHECK(RAHAnimationToolsTestAccess::move_plan(animation, Vector<Vector2i>{ Vector2i(0, 2) }, 5.0f, moves, overlapped).is_empty());
	CHECK(float(Dictionary(moves[0])["to"]) == 6.0f);
	// A key may move to exactly 0.
	CHECK(RAHAnimationToolsTestAccess::move_plan(animation, Vector<Vector2i>{ Vector2i(1, 1) }, -1.0f, moves, overlapped).is_empty());
	REQUIRE(overlapped.size() == 1); // The key at 0 on the same track.
}

TEST_CASE("[SceneTree][RAH] Keyed properties are plain names the Inspector lists") {
	Node2D *sprite = memnew(Node2D);
	CHECK(RAHAnimationToolsTestAccess::property(sprite, "position").is_empty());
	CHECK(RAHAnimationToolsTestAccess::property(sprite, "modulate").is_empty());
	CHECK(RAHAnimationToolsTestAccess::property(sprite, "visible").is_empty());
	CHECK(reason(RAHAnimationToolsTestAccess::property(sprite, "position:x")) == "property_path");
	CHECK(reason(RAHAnimationToolsTestAccess::property(sprite, "no_such_property")) == "property");
	CHECK(reason(RAHAnimationToolsTestAccess::property(sprite, "script")) != "property_path");
	CHECK(reason(RAHAnimationToolsTestAccess::property(sprite, "Transform")) == "property"); // A group heading is not a property.
	CHECK_FALSE(RAHAnimationToolsTestAccess::property(sprite, "").is_empty());
	memdelete(sprite);
}

TEST_CASE("[RAH] Animations are listed with track and key details") {
	const Ref<Animation> animation = sample();
	Dictionary listing = RAHAnimationToolsTestAccess::describe(animation, true);
	CHECK(float(listing["length"]) == 2.0f);
	const Array tracks = listing["tracks"];
	REQUIRE(tracks.size() == 2);
	const Dictionary first = tracks[0];
	CHECK(first["type"] == Variant("value"));
	CHECK(first["path"] == Variant("Sprite:position"));
	CHECK(first["interpolation"] == Variant("linear"));
	CHECK(first["update"] == Variant("continuous"));
	CHECK(int(first["key_count"]) == 3);
	CHECK(bool(first["compressed"]) == false);
	const Array keys = first["keys"];
	REQUIRE(keys.size() == 3);
	CHECK(float(Dictionary(keys[1])["time"]) == 0.5f);
	CHECK(float(Dictionary(keys[1])["transition"]) == 1.0f);
	CHECK_FALSE(listing.has("truncated"));
	// Without keys the listing stops at the tracks.
	listing = RAHAnimationToolsTestAccess::describe(animation, false);
	CHECK_FALSE(Dictionary(Array(listing["tracks"])[0]).has("keys"));
	CHECK(RAHAnimationToolsTestAccess::type_name(Animation::TYPE_BEZIER) == "bezier");
	CHECK(RAHAnimationToolsTestAccess::type_name(Animation::TYPE_POSITION_3D) == "position_3d");
}

TEST_CASE("[RAH] Only animations stored in the open scene are edited") {
	Ref<Animation> animation;
	animation.instantiate();
	CHECK(RAHAnimationToolsTestAccess::animation_owned(animation, "res://main.tscn").is_empty()); // No path: built in.
	animation->set_path("res://main.tscn::Animation_one", true);
	CHECK(RAHAnimationToolsTestAccess::animation_owned(animation, "res://main.tscn").is_empty());
	CHECK(reason(RAHAnimationToolsTestAccess::animation_owned(animation, "res://other.tscn")) == "external_animation");
	animation->set_path("res://library.tres::Animation_two", true);
	CHECK(reason(RAHAnimationToolsTestAccess::animation_owned(animation, "res://main.tscn")) == "external_animation");
	animation->set_path("res://walk.tres", true);
	CHECK(reason(RAHAnimationToolsTestAccess::animation_owned(animation, "res://main.tscn")) == "external_animation");
	CHECK(reason(RAHAnimationToolsTestAccess::animation_owned(Ref<Animation>(), "res://main.tscn")) == "external_animation");
}

} // namespace TestRAHAnimationTools
