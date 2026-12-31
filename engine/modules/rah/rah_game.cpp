/**************************************************************************/
/*  Redot Application Harness (RAH). MIT License. See LICENSE.            */
/**************************************************************************/

#include "rah_game.h"
#include "rah_discover.h"
#include "rah_view_3d.h"
#include "rah_physics_3d.h"

#include "rah_registry.h"
#include "rah_game_registry.h"
#include "core/config/engine.h"
#include "core/config/project_settings.h"
#include "core/debugger/engine_debugger.h"
#include "core/input/input.h"
#include "core/input/input_map.h"
#include "core/io/dir_access.h"
#include "core/io/file_access.h"
#include "core/io/image.h"
#include "core/io/json.h"
#include "core/io/resource_loader.h"
#include "core/math/math_funcs.h"
#include "core/object/script_language.h"
#include "core/os/keyboard.h"
#include "core/os/os.h"
#include "modules/enet/enet_multiplayer_peer.h"
#include "modules/modules_enabled.gen.h"
#include "scene/animation/tween.h"
#include "scene/gui/control.h"
#include "scene/main/multiplayer_api.h"
#include "scene/main/window.h"
#include "scene/resources/packed_scene.h"
#include "scene/resources/texture.h"
#include "scene/resources/world_2d.h"
#ifndef _3D_DISABLED
#include "scene/resources/3d/world_3d.h"
#endif
#include "servers/audio/audio_server.h"
#include "servers/display/display_server.h"
#ifndef PHYSICS_2D_DISABLED
#include "servers/physics_2d/physics_server_2d.h"
#endif
#ifndef PHYSICS_3D_DISABLED
#include "servers/physics_3d/physics_server_3d.h"
#endif
#include "servers/rendering/rendering_server.h"
#ifdef MODULE_GDSCRIPT_ENABLED
#include "modules/gdscript/gdscript.h"
#endif

#include <cmath>
#include <cstdio>
#include <limits>

#ifdef WINDOWS_ENABLED
#include <windows.h>
#endif

using Read = RAHReadSupport;

namespace {
Dictionary field(const String &p_type) {
	Dictionary result;
	result["type"] = p_type;
	return result;
}
Dictionary object(const Dictionary &p_properties, const Array &p_required = Array()) {
	Dictionary result = field("object");
	result["properties"] = p_properties;
	result["required"] = p_required;
	return result;
}
Dictionary array(const Dictionary &p_items) {
	Dictionary result = field("array");
	result["items"] = p_items;
	return result;
}
bool number(const Variant &p_value, double p_min, double p_max) {
	return p_value.is_num() && std::isfinite(double(p_value)) && double(p_value) >= p_min && double(p_value) <= p_max;
}
Array wheel_directions() {
	return Array{ "up", "down", "left", "right" }; // MouseButton::WHEEL_UP through WHEEL_RIGHT.
}
bool check_scalar(const Variant &p_value) {
	// The JSON transport cannot distinguish consecutive integers outside this range.
	return p_value.get_type() == Variant::BOOL ||
			(p_value.get_type() == Variant::STRING && String(p_value).length() <= 256) ||
			number(p_value, -9007199254740991.0, 9007199254740991.0);
}
Dictionary invalid(const String &p_field, const Dictionary &p_details = Dictionary()) {
	return Read::error("bad_argument", "invalid " + Read::safe_text(p_field), p_details);
}
int64_t to_frame(double p_time, int p_fps) {
	return int64_t(std::round(p_time * p_fps));
}
// JSON has no literal for a non-finite number.
Variant reported_number(double p_value) {
	return std::isfinite(p_value) ? Variant(p_value) : Variant(String::num(p_value));
}
// Details for a timeline time that is unordered, outside the duration or on a
// frame the run never reaches. Every earlier event has already been validated.
Dictionary timeline_time_details(const RAHGamePlan &p_plan, int p_index, double p_previous, double p_duration, bool p_step) {
	const double t = Dictionary(p_plan.timeline[p_index])["t"];
	const bool inside = number(t, 0, p_duration);
	const bool unordered = inside && t < p_previous;
	// Times round to the nearest physics frame, so the last half frame can be out of reach.
	const double boundary = (p_plan.frames - 0.5) / p_plan.physics_fps;
	const bool exclusive = boundary <= p_duration;
	Dictionary details;
	details["argument"] = vformat("timeline[%d].t", p_index);
	details["reason"] = unordered ? "unordered" : (inside ? "outside_frames" : "outside_duration");
	details["index"] = p_index;
	details["t"] = reported_number(t);
	if (p_index > 0) { details["previous_t"] = p_previous; }
	// The range this event accepts at its current position in the list.
	details["min"] = MAX(0.0, p_previous);
	details["max"] = exclusive ? boundary : p_duration;
	details["max_exclusive"] = exclusive;
	details["duration"] = p_duration;
	const String range = vformat(exclusive ? "from %s up to but not including %s" : "from %s to %s", details["min"], details["max"]);
	String guidance;
	if (unordered) {
		int before = 0;
		while (double(Dictionary(p_plan.timeline[before])["t"]) <= t) { before++; }
		details["move_before"] = before;
		// Report every unordered event at once. Out-of-range times are separate errors.
		Array indices;
		int count = 0;
		double latest = p_previous;
		for (int i = p_index; i < p_plan.timeline.size(); i++) {
			const double time = Dictionary(p_plan.timeline[i])["t"];
			if (!number(time, 0, p_duration)) { continue; }
			if (time < latest) {
				count++;
				if (indices.size() < 32) { indices.push_back(i); }
			}
			latest = MAX(latest, time);
		}
		details["unordered_count"] = count;
		details["unordered_indices"] = indices; // First 32.
		guidance = vformat("List events in time order; equal times are allowed. Move timeline[%d] before timeline[%d], or set its t %s.", p_index, before, range);
		if (count > 1) { guidance += vformat(" %d events are out of order; fix every index in unordered_indices before retrying.", count); }
	} else {
		guidance = vformat("Set timeline[%d].t %s", p_index, range);
		if (inside) {
			details["frame"] = to_frame(t, p_plan.physics_fps);
			details["frames"] = p_plan.frames;
		}
		// 600 seconds is the longest run.
		if (number(t, 0, 600)) {
			const int64_t needed = to_frame(t, p_plan.physics_fps) + 1;
			const double seconds = double(needed) / p_plan.physics_fps;
			if (p_step) {
				guidance += vformat(", or increase frames to at least %d (within remaining_frames)", needed);
			} else if (seconds <= 600) {
				guidance += vformat(", or increase duration to at least %s", seconds);
			}
		}
		guidance += ".";
	}
	if (p_step) { guidance += " Times count from the start of this step, not the run."; }
	details["guidance"] = guidance;
	return details;
}
Dictionary probe_details(int p_index, const String &p_path, const String &p_field, const String &p_reason, const String &p_guidance) {
	Dictionary details;
	details["argument"] = vformat("probes[%d]", p_index) + p_field;
	details["reason"] = p_reason;
	details["index"] = p_index;
	details["path"] = Read::safe_text(p_path);
	details["guidance"] = p_guidance;
	return details;
}
bool valid_sample_paths(const Array &p_nodes) {
	HashSet<String> names;
	for (const String &path : p_nodes) {
		bool bad = path.is_empty() || path.length() > 512 || path.begins_with("/") || path.contains(":") || path.contains("\\") || names.has(path);
		for (const String &part : path.split("/", true)) { bad = bad || part.is_empty() || part.begins_with("%") || (part == "." && path != ".") || part == ".."; }
		if (bad) { return false; }
		names.insert(path);
	}
	return true;
}
Dictionary validate_3d_checks(const Dictionary &p_checks, const RAHGamePlan &p_plan) {
	if (p_checks.is_empty()) { return invalid("checks_3d requires movement, camera or pursuit"); }
	const Array nodes = p_plan.motion_3d.get("nodes", Array());
	if (p_checks.has("movement")) {
		const Dictionary movement = p_checks["movement"];
		if (p_plan.motion_frames.size() < 3 || !p_plan.motion_3d.has("forward_axis")) {
			return invalid("checks_3d.movement requires motion_3d.forward_axis and at least 3 sample times");
		}
		if (movement["model"] == movement["player"] || !nodes.has(movement["model"]) || !nodes.has(movement["player"])) {
			return invalid("checks_3d.movement requires distinct model and player paths in motion_3d.nodes");
		}
		for (const String &key : { "walk", "idle" }) {
			const String clip = movement[key];
			if (clip.strip_edges().is_empty() || clip.length() > 512 || movement["walk"] == movement["idle"]) {
				return invalid("checks_3d.movement requires distinct walk and idle clip names (1..512 characters)");
			}
		}
	}
	if (p_checks.has("camera")) {
		const Dictionary camera = p_checks["camera"];
		if (p_plan.view_frames.size() < 3 || !p_plan.view_3d.has("clearance") || !Array(p_plan.view_3d.get("nodes", Array())).has(camera["subject"])) {
			return invalid("checks_3d.camera requires the subject in view_3d.nodes, clearance=true and at least 3 sample times");
		}
	}
	if (p_checks.has("pursuit")) {
		const Dictionary pursuit = p_checks["pursuit"];
		const Array actors = pursuit["actors"];
		if (pursuit.has("hits") && !String(pursuit["hits"]).is_valid_unicode_identifier()) {
			return invalid("checks_3d.pursuit.hits requires a single hit counter property name");
		}
		if (actors.is_empty() || actors.size() > 2 || !number(pursuit["reach"], 0, 1e9) || double(pursuit["reach"]) <= 0) {
			return invalid("checks_3d.pursuit requires 1 or 2 actors and positive reach up to 1e9");
		}
		if (p_plan.motion_frames.size() < 3 || !p_plan.motion_3d.has("stuck_distance") || !nodes.has(pursuit["target"])) {
			return invalid("checks_3d.pursuit requires the target in motion_3d.nodes, stuck_distance and at least 3 sample times");
		}
		Array paths{ pursuit["target"] };
		for (const Dictionary &actor : actors) {
			for (const String &key : { "body", "agent" }) {
				if (!nodes.has(actor[key]) || paths.has(actor[key])) {
					return invalid("checks_3d.pursuit requires distinct target, body and agent paths in motion_3d.nodes");
				}
				paths.push_back(actor[key]);
			}
			// NavigationAgent3D tracks its immediate parent's movement.
			const String parent = String(actor["agent"]).get_base_dir();
			if ((parent.is_empty() ? String(".") : parent) != String(actor["body"])) {
				return invalid("checks_3d.pursuit requires each agent directly under its body");
			}
			if (actors.size() == 2 && (p_plan.physics_frames != p_plan.motion_frames || !Array(p_plan.physics_3d.get("nodes", Array())).has(actor["body"]))) {
				return invalid("checks_3d.pursuit with two actors requires both bodies in physics_3d.nodes at the motion_3d frames");
			}
		}
	}
	return Dictionary();
}

Dictionary validate_ray(const Dictionary &p_ray) {
	const Array from = p_ray["from"];
	const Array to = p_ray["to"];
	if (from.size() != 3 || to.size() != 3) { return invalid("physics_3d.rays (from and to require three coordinates)"); }
	bool distinct = false;
	for (int i = 0; i < 3; i++) {
		if (!number(from[i], -1e9, 1e9) || !number(to[i], -1e9, 1e9)) { return invalid("physics_3d.rays (coordinates within +/-1e9)"); }
		distinct |= real_t(from[i]) != real_t(to[i]);
	}
	if (!distinct) { return invalid("physics_3d.rays (distinct endpoints)"); }
	if (!number(p_ray.get("collision_mask", int64_t(UINT32_MAX)), 0, UINT32_MAX)) { return invalid("physics_3d.rays.collision_mask (unsigned 32-bit integer)"); }
	if (!bool(p_ray.get("bodies", true)) && !bool(p_ray.get("areas", false))) { return invalid("physics_3d.rays requires bodies or areas"); }
	const Array exclude = p_ray.get("exclude", Array());
	if (exclude.size() > 16 || !valid_sample_paths(exclude)) { return invalid("physics_3d.rays.exclude (up to 16 distinct scene-relative node paths)"); }
	return Dictionary();
}
#ifdef WINDOWS_ENABLED
String normalized_windows_path(const String &p_path) {
	String path = p_path.replace_char('\\', '/');
	if (path.begins_with("//?/UNC/")) {
		path = "//" + path.substr(8);
	} else if (path.begins_with("//?/")) {
		path = path.substr(4);
	}
	while (path.length() > 1 && path.ends_with("/") && !path.ends_with(":/")) { path = path.left(path.length() - 1); }
	return path.simplify_path().to_lower();
}

// The directory's final path (all links resolved) must equal its long-name spelling.
bool canonical_directory(const String &p_path) {
	const String local = p_path.replace_char('/', '\\');
	wchar_t long_name[32768];
	const DWORD long_size = GetLongPathNameW((LPCWSTR)local.utf16().get_data(), long_name, 32768);
	if (!long_size || long_size >= 32768) { return false; }
	HANDLE handle = CreateFileW((LPCWSTR)local.utf16().get_data(), 0, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr);
	if (handle == INVALID_HANDLE_VALUE) { return false; }
	wchar_t final_name[32768];
	const DWORD final_size = GetFinalPathNameByHandleW(handle, final_name, 32768, FILE_NAME_NORMALIZED | VOLUME_NAME_DOS);
	CloseHandle(handle);
	if (!final_size || final_size >= 32768) { return false; }
	return normalized_windows_path(String::utf16((const char16_t *)long_name)) == normalized_windows_path(String::utf16((const char16_t *)final_name));
}
#endif

// A directory that exists, is not a link, junction or other reparse point, and (on Windows)
// whose spelling is canonical, so nothing above it redirects the write either.
bool plain_directory(const String &p_path) {
	Ref<DirAccess> access = DirAccess::create_for_path(p_path);
	if (access.is_null() || !access->dir_exists(p_path) || access->is_link(p_path)) { return false; }
#ifdef WINDOWS_ENABLED
	return canonical_directory(p_path);
#else
	return true;
#endif
}

bool compare(const Variant &p_left, const String &p_op, const Variant &p_right, bool &r_valid) {
	Variant::Operator op = Variant::OP_EQUAL;
	if (p_op == "!=") { op = Variant::OP_NOT_EQUAL; }
	if (p_op == "<") { op = Variant::OP_LESS; }
	if (p_op == "<=") { op = Variant::OP_LESS_EQUAL; }
	if (p_op == ">") { op = Variant::OP_GREATER; }
	if (p_op == ">=") { op = Variant::OP_GREATER_EQUAL; }
	Variant result;
	Variant::evaluate(op, p_left, p_right, result, r_valid);
	return r_valid && bool(result);
}

// Returns the invalid part of an offline plan, or an empty string.
String offline_problem(const Variant &p_plan) {
	if (p_plan.get_type() != Variant::DICTIONARY) { return "offline plan"; }
	const Dictionary plan = p_plan;
	if (plan.get("discover", false).get_type() != Variant::BOOL) { return "discover must be a boolean"; }
	for (const Variant &key : plan.keys()) {
		if (!Array{ "duration", "fps", "timeline", "probes", "until", "view_3d", "physics_3d", "motion_3d", "discover" }.has(key)) {
			return "offline field: " + String(key);
		}
	}
	return String();
}

#ifdef MODULE_GDSCRIPT_ENABLED
bool has_static_state(const GDScript *p_script) {
	if (p_script->get_static_initializer()) { return true; }
	for (const KeyValue<StringName, Ref<GDScript>> &entry : p_script->get_subclasses()) {
		if (has_static_state(entry.value.ptr())) { return true; }
	}
	return false;
}
#endif

// Inspect scripts before unloading the scene. ObjectDB's debug enumeration can
// omit live objects. SceneTree also has no public way to clear pending timers.
bool batch_scripts_supported() {
	List<Ref<Resource>> cached;
	ResourceCache::get_cached_resources(&cached);
	for (const Ref<Resource> &resource : cached) {
		const Script *source = Object::cast_to<Script>(resource.ptr());
		if (!source) { continue; }
#ifdef MODULE_GDSCRIPT_ENABLED
		const GDScript *loaded = Object::cast_to<GDScript>(source);
		if (!loaded || has_static_state(loaded) || loaded->get_source_code().contains("create_timer")) { return false; }
#else
		return false;
#endif
	}
	return true;
}

Dictionary stored_properties(const Object *p_object) {
	List<PropertyInfo> properties;
	p_object->get_property_list(&properties);
	Dictionary result;
	for (const PropertyInfo &property : properties) {
		// Every plan gets a new world.
		if ((property.usage & PROPERTY_USAGE_STORAGE) && property.name != "world_3d") { result[property.name] = p_object->get(property.name); }
	}
	return result;
}

// Lists user:// with sizes and times. Returns false when there is too much to check.
bool list_user_files(const String &p_folder, bool p_top, PackedStringArray &r_files) {
	Ref<DirAccess> access = DirAccess::open(p_folder);
	if (access.is_null()) { return true; }
	access->list_dir_begin();
	for (String name = access->get_next(); !name.is_empty(); name = access->get_next()) {
		// The engine appends to its own log during every plan.
		if (name == "." || name == ".." || (p_top && name == "logs")) { continue; }
		if (r_files.size() >= 4096) { return false; }
		const String path = p_folder.path_join(name);
		if (!access->current_is_dir()) {
			r_files.push_back(path + "|" + itos(FileAccess::get_size(path)) + "|" + itos(FileAccess::get_modified_time(path)));
			continue;
		}
		r_files.push_back(path);
		if (!access->is_link(path) && !list_user_files(path, false, r_files)) { return false; }
	}
	return true;
}
}

Dictionary RAHGamePlan::schema() {
	Dictionary event;
	event["t"] = field("number");
	for (const String &name : { "action", "key" }) { event[name] = field("string"); }
	for (const String &name : { "mouse_button", "touch", "touch_drag", "joy_button", "device" }) { event[name] = field("integer"); }
	event["pressed"] = field("boolean");
	event["strength"] = field("number");
	event["mouse_motion"] = field("boolean");
	Dictionary scroll = field("string");
	scroll["enum"] = wheel_directions();
	event["scroll"] = scroll;
	event["factor"] = field("number");
	event["position"] = array(field("number"));
	Dictionary space = field("string");
	space["enum"] = Array{ "window", "viewport", "normalized" };
	space["description"] = "Pointer coordinates in window pixels (default), logical root viewport pixels, or fractions of the visible viewport (0 to 1).";
	event["position_space"] = space;
	event["call"] = field("string");
	Dictionary call_args = field("object");
	call_args["additionalProperties"] = true; // Validated against the registered game tool.
	event["args"] = call_args;
	Dictionary probe;
	probe["path"] = field("string");
	probe["every"] = field("number");
	probe["at"] = array(field("number"));
	Dictionary until;
	until["path"] = field("string");
	until["op"] = field("string");
	until["value"] = Dictionary();
	until["signal"] = field("string");
	until["scene_changed"] = field("boolean");
	Dictionary props;
	Dictionary interactive = field("string");
	interactive["enum"] = Array{ "start", "inspect", "step", "resume", "pause" };
	props["interactive"] = interactive;
	props["run_id"] = field("string");
	props["frames"] = field("integer");
	props["paths"] = array(field("string"));
	props["capture"] = field("boolean");
	props["scene"] = field("string");
	props["instances"] = array(field("string"));
	Dictionary network;
	network["host"] = field("string");
	network["timeout"] = field("number");
	Dictionary check;
	check["path"] = field("string");
	check["expected"] = Dictionary();
	check["by"] = field("number");
	network["checks"] = array(object(check, Array{ "path", "expected" }));
	Dictionary cycle;
	cycle["instance"] = field("string");
	for (const String &key : { "disconnect", "reconnect", "by" }) { cycle[key] = field("number"); }
	network["reconnects"] = array(object(cycle, Array{ "instance", "disconnect", "reconnect" }));
	props["network"] = object(network, Array{ "host" });
	for (const String &name : { "duration", "timeout" }) { props[name] = field("number"); }
	props["fps"] = field("integer");
	props["save"] = field("boolean");
	props["log_limit_bytes"] = field("integer");
	props["timeline"] = array(object(event, Array{ "t" }));
	props["probes"] = array(object(probe, Array{ "path" }));
	Dictionary audio, window, expectation = field("string");
	expectation["enum"] = Array{ "sound", "silence" };
	window["expect"] = expectation;
	window["from"] = field("number");
	window["to"] = field("number");
	audio["checks"] = array(object(window, Array{ "from", "to", "expect" }));
	props["audio"] = object(audio);
	Dictionary screenshots;
	screenshots["at"] = array(field("number"));
	props["screenshots"] = object(screenshots, Array{ "at" });
	Dictionary member;
	member["instance"] = field("string");
	member["duration"] = field("number");
	member["timeline"] = props["timeline"];
	member["probes"] = props["probes"];
	member["screenshots"] = props["screenshots"];
	member["audio"] = props["audio"];
	props["plans"] = array(object(member, Array{ "instance" }));
	props["until"] = object(until);
	Dictionary view;
	view["at"] = array(field("number"));
	view["nodes"] = array(field("string"));
	view["points"] = array(array(field("number")));
	view["clearance"] = field("boolean");
	props["view_3d"] = object(view, Array{ "at" });
	Dictionary ray;
	ray["from"] = array(field("number"));
	ray["to"] = array(field("number"));
	ray["collision_mask"] = field("integer");
	ray["bodies"] = field("boolean");
	ray["areas"] = field("boolean");
	ray["exclude"] = array(field("string"));
	Dictionary physics;
	physics["at"] = view["at"];
	physics["nodes"] = view["nodes"];
	physics["rays"] = array(object(ray, Array{ "from", "to" }));
	props["physics_3d"] = object(physics, Array{ "at" });
	Dictionary motion;
	motion["at"] = view["at"];
	motion["nodes"] = view["nodes"];
	motion["stuck_distance"] = field("number");
	Dictionary axis = field("string");
	axis["enum"] = Array{ "-z", "+z" };
	motion["forward_axis"] = axis;
	props["motion_3d"] = object(motion, Array{ "at", "nodes" });
	Dictionary validations, movement, camera, pursuit, actor;
	for (const String &key : { "model", "player", "walk", "idle" }) { movement[key] = field("string"); }
	validations["movement"] = object(movement, movement.keys());
	camera["subject"] = field("string");
	validations["camera"] = object(camera, camera.keys());
	actor["body"] = field("string");
	actor["agent"] = field("string");
	pursuit["target"] = field("string");
	pursuit["reach"] = field("number");
	pursuit["actors"] = array(object(actor, actor.keys()));
	pursuit["hits"] = field("string");
	validations["pursuit"] = object(pursuit, Array{ "target", "reach", "actors" });
	props["checks_3d"] = object(validations);
	return object(props);
}

bool RAHGamePlan::needs_gpu(const Dictionary &p_args) {
	if (p_args.has("screenshots")) { return true; }
	for (const Dictionary &member : Array(p_args.get("plans", Array()))) {
		if (member.has("screenshots")) { return true; }
	}
	return false;
}

Dictionary RAHGamePlan::split_path(const String &p_path, String &r_node, Vector<StringName> &r_properties) {
	r_properties.clear();
	String path = p_path;
	if (!path.contains(":")) {
		const int dot = path.find(".");
		if (dot <= 0 || path.substr(0, dot).contains("/")) { return invalid("path: " + p_path); }
		path = "/root/" + path.substr(0, dot) + ":" + path.substr(dot + 1).replace(".", ":");
	}
	const PackedStringArray parts = path.split(":", true);
	r_node = parts[0];
	if (parts.size() < 2 || r_node.is_empty() || r_node.contains("\\") || (r_node.begins_with("/") && !r_node.begins_with("/root/"))) { return invalid("path: " + p_path); }
	for (const String &part : r_node.split("/", true)) {
		if (part == "..") { return invalid("path: " + p_path); }
	}
	for (int i = 1; i < parts.size(); i++) {
		if (parts[i].is_empty()) { return invalid("path: " + p_path); }
		r_properties.push_back(parts[i]);
	}
	return Dictionary();
}

bool RAHGamePlan::read_path(Node *p_scene, Node *p_root, const String &p_path, Variant &r_value) {
	String node_path;
	Vector<StringName> properties;
	if (!split_path(p_path, node_path, properties).is_empty()) { return false; }
	Node *node = node_path.begins_with("/root/") ? p_root->get_node_or_null(NodePath(node_path.trim_prefix("/root/"))) : p_scene->get_node_or_null(NodePath(node_path));
	if (!node) { return false; }
	bool valid = false;
	r_value = node->get_indexed(properties, &valid);
	return valid;
}

static Dictionary parse_inputs(const Dictionary &p_args, RAHGamePlan &r_plan, double duration, HashSet<int> *p_contacts = nullptr) {
	const int physics_fps = r_plan.physics_fps;
	r_plan.capture_audio = p_args.has("audio");
	if (r_plan.capture_audio) {
		const Dictionary options = p_args["audio"];
		r_plan.audio_checks = options.get("checks", Array());
		if (options.has("checks") && (r_plan.audio_checks.is_empty() || r_plan.audio_checks.size() > 16)) { return invalid("audio.checks (1..16)"); }
		for (int i = 0; i < r_plan.audio_checks.size(); i++) {
			const Dictionary check = r_plan.audio_checks[i];
			if (!number(check["from"], 0, duration) || !number(check["to"], 0, duration) || double(check["from"]) >= double(check["to"])) {
				return invalid(vformat("audio.checks[%d] requires 0 <= from < to <= duration", i));
			}
		}
	}
	if (p_args.has("screenshots")) {
		r_plan.screenshots = Array(Dictionary(p_args["screenshots"])["at"]).duplicate();
		if (r_plan.screenshots.size() > 128) { return invalid("screenshots.at count (128 maximum)"); }
		for (const Variant &time : r_plan.screenshots) {
			if (!number(time, 0, duration)) { return invalid("screenshots.at (within duration)"); }
		}
		r_plan.screenshots.sort();
	}
	r_plan.timeline = Array(p_args.get("timeline", Array())).duplicate(true);
	r_plan.probes = Array(p_args.get("probes", Array())).duplicate(true);
	if (r_plan.timeline.size() > 10000 || r_plan.probes.size() > 128) { return invalid("timeline/probes count (10000/128 maximum)"); }
	HashSet<int> touches = p_contacts ? *p_contacts : HashSet<int>();
	double previous = -1;
	for (int i = 0; i < r_plan.timeline.size(); i++) {
		Dictionary e = r_plan.timeline[i];
		const String label = vformat("timeline[%d]", i);
		const double t = e["t"];
		if (!number(t, 0, duration) || t < previous) {
			return invalid(label + ".t (ordered, within duration)", timeline_time_details(r_plan, i, previous, duration, p_contacts != nullptr));
		}
		if (to_frame(t, physics_fps) >= r_plan.frames) {
			return invalid(label + ".t (frame outside run)", timeline_time_details(r_plan, i, previous, duration, p_contacts != nullptr));
		}
		previous = t;
		int kinds = 0;
		for (const String &kind : { "action", "key", "mouse_button", "mouse_motion", "scroll", "touch", "touch_drag", "joy_button", "call" }) { kinds += e.has(kind); }
		if (kinds != 1) { return invalid(label + " needs exactly one input or call kind"); }
		if (e.has("call")) {
			if (String(e["call"]).is_empty() || !e.has("args") || e.size() != 3) { return invalid(label + ".call requires only t, call and args"); }
		} else if (e.has("args")) { return invalid(label + ".args requires call"); }
		if (e.has("strength") && (!e.has("action") || !number(e["strength"], 0, 1))) { return invalid(label + ".strength"); }
		if (e.has("action") && String(e["action"]).is_empty()) { return invalid(label + ".action"); }
		if (e.has("key") && find_keycode(e["key"]) == Key::NONE) { return invalid(label + ".key: " + String(e["key"])); }
		int button;
		if (e.has("mouse_button") && !Read::integer(e, "mouse_button", 1, 1, 9, button)) { return invalid(label + ".mouse_button"); }
		if (e.has("mouse_motion") && e["mouse_motion"] != Variant(true)) { return invalid(label + ".mouse_motion must be true"); }
		if (e.has("scroll") && !wheel_directions().has(e["scroll"])) { return invalid(label + ".scroll (up, down, left or right)"); }
		if (e.has("factor") && (!e.has("scroll") || !number(e["factor"], 0, 1e7) || double(e["factor"]) <= 0)) { return invalid(label + ".factor (scroll only, greater than 0 up to 1e7)"); }
		if (e.has("pressed") && (e.has("mouse_motion") || e.has("scroll") || e.has("touch_drag"))) { return invalid(label + ".pressed is not valid for motion, scroll or touch_drag"); }
		if (e.has("touch") || e.has("touch_drag")) {
			const bool drag = e.has("touch_drag");
			const String key = drag ? "touch_drag" : "touch";
			int index;
			if (!Read::integer(e, key, 0, 0, 31, index)) { return invalid(label + "." + key + " (finger index 0..31)"); }
			if (!drag && bool(e.get("pressed", true))) {
				if (touches.has(index)) { return invalid(label + ".touch (finger already down)"); }
				touches.insert(index);
			} else {
				if (!touches.has(index)) { return invalid(label + "." + key + " (finger is not down)"); }
				if (!drag) { touches.erase(index); }
			}
		}
		const bool pointer = e.has("mouse_button") || e.has("mouse_motion") || e.has("scroll") || e.has("touch") || e.has("touch_drag");
		if (pointer != e.has("position")) { return invalid(label + ".position required for pointer events only"); }
		if (e.has("joy_button") && !Read::integer(e, "joy_button", 0, 0, int(JoyButton::MAX) - 1, button)) { return invalid(label + ".joy_button"); }
		if (e.has("device") && (!e.has("joy_button") || !Read::integer(e, "device", 0, 0, 255, button))) { return invalid(label + ".device"); }
		const String space = e.get("position_space", "window");
		if (e.has("position_space") && (!pointer || (space != "window" && space != "viewport" && space != "normalized"))) {
			return invalid(label + ".position_space (pointer events only: window, viewport or normalized)");
		}
		if (e.has("position")) {
			Array pos = e["position"];
			if (pos.size() != 2 || !number(pos[0], -1e7, 1e7) || !number(pos[1], -1e7, 1e7)) { return invalid(label + ".position [x, y]"); }
			if (space == "normalized" && (!number(pos[0], 0, 1) || !number(pos[1], 0, 1))) { return invalid(label + ".position (normalized coordinates must be in 0..1)"); }
		}
		e["frame"] = to_frame(t, physics_fps);
	}
	if (p_contacts) { *p_contacts = touches; }
	HashSet<String> paths;
	for (int i = 0; i < r_plan.probes.size(); i++) {
		Dictionary p = r_plan.probes[i];
		const String path = p["path"];
		String node;
		Vector<StringName> props;
		Dictionary failure = RAHGamePlan::split_path(path, node, props);
		if (!failure.is_empty()) { return failure; }
		if (paths.has(path)) {
			int first = 0;
			while (String(Dictionary(r_plan.probes[first])["path"]) != path) { first++; }
			Dictionary details = probe_details(i, path, ".path", "duplicate_path", vformat("List each path once. Merge the schedule of probes[%d] into probes[%d].", i, first));
			details["first_index"] = first;
			return invalid("probe: " + path, details);
		}
		if (p.has("every") && p.has("at")) {
			return invalid("probe: " + path, probe_details(i, path, "", "every_and_at", "Use either every (a repeating interval) or at (a list of times), not both."));
		}
		paths.insert(path);
		if (p.has("every")) {
			// Redot reads at most 18 decimal digits, including the leading zero.
			// An exact one-tick JSON interval such as 1/60 can lose its last digit.
			if (!number(p["every"], 1.0 / physics_fps - 1e-17, 600)) {
				// Round the reported minimum up so that a copied value is still at least one tick.
				const double minimum = std::ceil(1e6 / physics_fps) / 1e6;
				Dictionary details = probe_details(i, path, ".every", "outside_range", vformat("Set every from %s (one physics tick) to 600 seconds.", minimum));
				details["value"] = reported_number(p["every"]);
				details["min"] = minimum;
				details["max"] = 600.0;
				return invalid("probe every: " + path, details);
			}
			const int64_t interval = to_frame(p["every"], physics_fps);
			if (interval > std::numeric_limits<int>::max()) { return invalid("probe every/fps (frame limit exceeds 32-bit range)"); }
			p["interval"] = MAX(int64_t(1), interval);
		}
		Array at = p.get("at", Array());
		if (at.size() > 10000) {
			Dictionary details = probe_details(i, path, ".at", "too_many_times", "Use at most 10000 times, or replace at with every.");
			details["count"] = at.size();
			details["max"] = 10000;
			return invalid("probe at count: " + path, details);
		}
		for (int j = 0; j < at.size(); j++) {
			if (!number(at[j], 0, duration)) {
				String guidance = vformat("Set probes[%d].at[%d] from 0 to %s", i, j, duration);
				if (number(at[j], 0, 600)) { guidance += vformat(", or increase duration to at least %s", at[j]); }
				Dictionary details = probe_details(i, path, vformat(".at[%d]", j), "outside_duration", guidance + ". Probe times can be in any order.");
				details["at_index"] = j;
				details["value"] = reported_number(at[j]);
				details["min"] = 0.0;
				details["max"] = duration;
				details["duration"] = duration;
				return invalid("probe at: " + path, details);
			}
			at[j] = to_frame(at[j], physics_fps);
		}
	}
	return Dictionary();
}

Dictionary RAHGamePlan::parse(const Dictionary &p_args, RAHGamePlan &r_plan, int p_physics_fps) {
	const String schema_error = RAHRegistry::validate_value(p_args, schema(), "");
	if (!schema_error.is_empty()) { return invalid(schema_error); }
	if (p_args.has("instances")) {
		const Array names = p_args["instances"];
		if (names.size() < 2 || names.size() > 4) { return invalid("instances (2..4 names)"); }
		HashSet<String> seen;
		for (const String &name : names) {
			if (name.length() > 32 || !name.is_valid_ascii_identifier() || seen.has(name)) {
				return invalid("instances (unique ASCII identifiers, 1..32 characters)");
			}
			seen.insert(name);
		}
	}
	if (p_physics_fps < 1) { return invalid("project physics ticks per second"); }
	const bool interactive = p_args.has("interactive");
	if (p_args.has("checks_3d") && (interactive || p_args.has("instances") || p_args.has("plans") || p_args.has("until"))) {
		return invalid("checks_3d requires a single noninteractive duration run without until");
	}
	if (interactive && (String(p_args["interactive"]) != "start" || p_args.has("instances") || p_args.has("timeline"))) {
		return invalid("interactive start requires one game and no timeline; supply inputs on step");
	}
	for (const String &key : { "run_id", "frames", "paths", "capture" }) {
		if (p_args.has(key)) { return invalid(key + " requires an interactive control request"); }
	}
	const double duration = p_args.get("duration", interactive ? 60.0 : 5.0);
	const double timeout = p_args.get("timeout", interactive ? 300.0 : duration + 30.0);
	int fps = p_physics_fps;
	if (!number(duration, 0.000001, 600)) { return invalid("duration (0..600 seconds)"); }
	if (!number(timeout, 0.000001, 900)) { return invalid("timeout (0..900 seconds)"); }
	if (p_args.has("fps") && !Read::integer(p_args, "fps", p_physics_fps, 1, 1000, fps)) { return invalid("fps (1..1000)"); }
	const int64_t frames = int64_t(std::ceil(duration * p_physics_fps));
	const int64_t render_frames = int64_t(std::ceil(double(MAX(int64_t(1), frames)) * fps / p_physics_fps)) + 2;
	if (frames > std::numeric_limits<int>::max() || render_frames > std::numeric_limits<int>::max()) { return invalid("duration/fps (frame limit exceeds 32-bit range)"); }
	r_plan = RAHGamePlan();
	r_plan.interactive = interactive;
	r_plan.fps = fps;
	r_plan.physics_fps = p_physics_fps;
	r_plan.frames = int(MAX(int64_t(1), frames));
	r_plan.render_frames = int(MAX(int64_t(2), render_frames));
	r_plan.timeout = timeout;
	if (p_args.has("network")) {
		const Dictionary network = p_args["network"];
		r_plan.host = network["host"];
		if (!Array(p_args.get("instances", Array())).has(r_plan.host)) { return invalid("network.host must name one of instances"); }
		const Variant wait = network.get("timeout", 10.0);
		if (!number(wait, 0.001, 60)) { return invalid("network.timeout (0.001..60 seconds)"); }
		r_plan.network_timeout = MIN(double(wait), timeout);
		if (network.has("reconnects")) {
			r_plan.reconnects = Array(network["reconnects"]).duplicate(true);
			if (r_plan.reconnects.is_empty() || r_plan.reconnects.size() > 8) { return invalid("network.reconnects (1..8)"); }
			int64_t previous = 0;
			for (int i = 0; i < r_plan.reconnects.size(); i++) {
				Dictionary cycle = r_plan.reconnects[i];
				const String label = vformat("network.reconnects[%d]", i);
				const String target = cycle["instance"];
				if (target == r_plan.host || !Array(p_args["instances"]).has(target)) { return invalid(label + ".instance must name a client"); }
				for (const String &key : { "disconnect", "reconnect", "by" }) {
					const double time = cycle.get(key, duration);
					if (!number(time, 0, duration)) { return invalid(label + "." + key + " outside duration"); }
					const int64_t when = cycle.has(key) ? to_frame(time, p_physics_fps) : frames;
					if (when <= previous || (key != "by" && when >= frames)) { return invalid(label + "." + key + " must advance to a later physics frame within the run"); }
					cycle[key + "_frame"] = when;
					previous = when;
				}
			}
		}
		if (network.has("checks")) {
			r_plan.checks = Array(network["checks"]).duplicate(true);
			if (r_plan.checks.is_empty() || r_plan.checks.size() > 16) { return invalid("network.checks (1..16)"); }
			HashSet<String> paths;
			for (int i = 0; i < r_plan.checks.size(); i++) {
				Dictionary check = r_plan.checks[i];
				const String label = vformat("network.checks[%d]", i);
				const String path = check["path"];
				String node;
				Vector<StringName> props;
				if (path.length() > 512 || paths.has(path) || !split_path(path, node, props).is_empty()) { return invalid(label + ".path"); }
				paths.insert(path);
				if (!check_scalar(check["expected"])) { return invalid(label + ".expected (boolean, number or short string)"); }
				check["by_frame"] = r_plan.frames;
				if (check.has("by")) {
					const double by = check["by"];
					if (!number(by, 0, duration) || to_frame(by, p_physics_fps) < 1) { return invalid(label + ".by (frame 1 through duration)"); }
					check["by_frame"] = to_frame(by, p_physics_fps);
				}
			}
		}
	}
	r_plan.until = Dictionary(p_args.get("until", Dictionary())).duplicate(true);
	Dictionary input_error = parse_inputs(p_args, r_plan, duration);
	if (!input_error.is_empty()) { return input_error; }
	// The launcher shares one render limit. Budget an extra draw for each
	// capture in the longest schedule, including on-demand interactive steps.
	int captures = interactive ? 128 : r_plan.screenshots.size();
	if (p_args.has("plans")) {
		const Array names = p_args.get("instances", Array());
		const Array plans = p_args["plans"];
		if (names.is_empty()) { return invalid("plans requires instances"); }
		if (plans.is_empty() || plans.size() > names.size()) { return invalid("plans count (1 to the number of instances)"); }
		HashSet<String> seen;
		for (int i = 0; i < plans.size(); i++) {
			const Dictionary member = plans[i];
			const String name = member["instance"];
			if (!names.has(name) || seen.has(name)) { return invalid(vformat("plans[%d].instance must name a unique group member", i)); }
			if (!member.has("duration") && !member.has("timeline") && !member.has("probes") && !member.has("screenshots") && !member.has("audio")) { return invalid(vformat("plans[%d] needs duration, timeline, probes, screenshots or audio", i)); }
			seen.insert(name);
			// Validate before save or launch. The game needs original seconds, not the compiled frame numbers.
			RAHGamePlan local = r_plan;
			const double seconds = member.get("duration", duration);
			Dictionary inputs = member;
			if (member.has("duration")) {
				if (p_args.has("network") || !number(seconds, 0.000001, duration)) {
					return invalid(vformat("plans[%d].duration requires an offline run within the group duration", i));
				}
				// A shorter run must also fit every schedule inherited from the group.
				inputs = p_args.duplicate();
				inputs.merge(member, true);
				local.frames = int(std::ceil(seconds * p_physics_fps));
			}
			input_error = parse_inputs(inputs, local, seconds);
			if (!input_error.is_empty()) {
				input_error["message"] = vformat("plans[%d] (%s): %s", i, name, input_error["message"]);
				Dictionary details = input_error["details"];
				details["plan_index"] = i;
				details["instance"] = name;
				if (details.has("argument")) {
					const String argument = details["argument"];
					const String schedule = argument.get_slicec('[', 0);
					details["inherited"] = !member.has(schedule);
					if (member.has(schedule)) {
						details["argument"] = vformat("plans[%d].", i) + argument;
					} else {
						details["guidance"] = String(details["guidance"]) + vformat(" This schedule comes from the group. Alternatively, give plans[%d] its own %s.", i, schedule);
					}
				}
				return input_error;
			}
			captures = MAX(captures, local.screenshots.size());
		}
	}
	if (r_plan.render_frames > std::numeric_limits<int>::max() - captures) { return invalid("screenshot frame limit"); }
	r_plan.render_frames += captures;
	for (const String &key : { "view_3d", "physics_3d", "motion_3d" }) {
		if (!p_args.has(key)) { continue; }
		const Dictionary sample = p_args[key];
		const bool physics = key == "physics_3d";
		const bool motion = key == "motion_3d";
		Vector<int> &schedule = motion ? r_plan.motion_frames : (physics ? r_plan.physics_frames : r_plan.view_frames);
		if (interactive || p_args.has("instances") || p_args.has("plans")) { return invalid(key + " requires a single noninteractive game_run"); }
		const Array at = sample["at"];
		if (at.is_empty() || at.size() > 8) { return invalid(key + ".at (1..8 times)"); }
		for (const Variant &time : at) {
			if (!number(time, 0, duration)) { return invalid(key + ".at (0..duration seconds)"); }
			// The duration itself maps to the final frame even when it rounds up.
			const int when = double(time) == duration ? r_plan.frames : int(MIN(int64_t(r_plan.frames), to_frame(time, p_physics_fps)));
			if (schedule.has(when)) { return invalid(key + ".at (distinct physics frames)"); }
			schedule.push_back(when);
		}
		const Array nodes = sample.get("nodes", Array());
		if (motion) {
			if (nodes.is_empty() || nodes.size() > 16 || !valid_sample_paths(nodes)) { return invalid("motion_3d.nodes (1..16 distinct scene-relative paths)"); }
			r_plan.motion_3d["nodes"] = nodes.duplicate(true);
			if (sample.has("forward_axis")) { r_plan.motion_3d["forward_axis"] = sample["forward_axis"]; }
			if (sample.has("stuck_distance")) {
				if (!number(sample["stuck_distance"], 0, 1e9)) { return invalid("motion_3d.stuck_distance (0..1e9)"); }
				r_plan.motion_3d["stuck_distance"] = sample["stuck_distance"];
			}
			schedule.sort();
			continue;
		}
		const String queries = physics ? "rays" : "points";
		const Array items = sample.get(queries, Array());
		const bool clearance = !physics && bool(sample.get("clearance", false));
		if (nodes.is_empty() && items.is_empty() && !clearance) { return invalid(physics ? "physics_3d needs nodes or rays" : "view_3d needs nodes, points or clearance"); }
		if (nodes.size() > 16 || items.size() > 16) { return invalid(key + " nodes/" + queries + " (16 maximum each)"); }
		if (!valid_sample_paths(nodes)) { return invalid(key + ".nodes (distinct scene-relative node paths)"); }
		for (const Variant &item : items) {
			if (physics) {
				const Dictionary error = validate_ray(item);
				if (!error.is_empty()) { return error; }
			} else {
				const Array point = item;
				if (point.size() != 2 || !number(point[0], -1e9, 1e9) || !number(point[1], -1e9, 1e9)) { return invalid("view_3d.points ([x, y] finite numbers)"); }
			}
		}
		Dictionary &request = physics ? r_plan.physics_3d : r_plan.view_3d;
		if (clearance) { request["clearance"] = true; }
		if (!nodes.is_empty()) { request["nodes"] = nodes.duplicate(true); }
		if (!items.is_empty()) { request[queries] = items.duplicate(true); }
	}
	if (p_args.has("checks_3d")) {
		r_plan.view_frames.sort();
		r_plan.physics_frames.sort();
		r_plan.checks_3d = Dictionary(p_args["checks_3d"]).duplicate(true);
		const Dictionary error = validate_3d_checks(r_plan.checks_3d, r_plan);
		if (!error.is_empty()) { return error; }
	}
	const Dictionary u = r_plan.until;
	if (!u.is_empty()) {
		if (int(u.has("path")) + int(u.has("signal")) + int(u.has("scene_changed")) != 1) { return invalid("until needs exactly one condition"); }
		if (u.has("path")) {
			String node;
			Vector<StringName> props;
			Dictionary failure = split_path(u["path"], node, props);
			if (!failure.is_empty()) { return failure; }
			if (!u.has("value") || !Array{ "==", "!=", "<", "<=", ">", ">=" }.has(u.get("op", ""))) { return invalid("until.op/value"); }
		} else if (u.has("op") || u.has("value")) { return invalid("until.op/value require path"); }
		if (u.has("signal")) {
			String node;
			Vector<StringName> props;
			if (!split_path(u["signal"], node, props).is_empty() || props.size() != 1 || !String(u["signal"]).contains(":")) { return invalid("until.signal"); }
		}
		if (u.has("scene_changed") && !bool(u["scene_changed"])) { return invalid("until.scene_changed must be true"); }
	}
	return Dictionary();
}

String RAHGame::argument_run_id() {
	const List<String> args = OS::get_singleton()->get_cmdline_args();
	for (const List<String>::Element *e = args.front(); e; e = e->next()) {
		if (e->get() == "--rah-game" && e->next()) { return e->next()->get(); }
	}
	return String();
}

RAHGame::RAHGame(const String &p_run_id, bool p_offline) : run_id(p_run_id), offline(p_offline) {
	if (offline) {
		record_prefix = "\nRAH_OFFLINE_" + OS::get_singleton()->get_environment("RAH_RECORD_ID") + " ";
	}
	if (run_id.is_empty()) { return; }
	set_name("RAHGame");
	set_process_mode(PROCESS_MODE_ALWAYS);
	if (!offline) {
		EngineDebugger::register_message_capture("rah", EngineDebugger::Capture(this, &RAHGame::_capture));
	}
	error_handler.errfunc = &RAHGame::_error;
	error_handler.userdata = this;
	add_error_handler(&error_handler);
}

RAHGame::~RAHGame() {
	if (run_id.is_empty()) { return; }
	remove_error_handler(&error_handler);
	if (!offline) { EngineDebugger::unregister_message_capture("rah"); }
}

void RAHGame::_notification(int p_what) {
	// An embedder also gets a virtual focus-in whenever an embedded child releases focus, so
	// only count the notification when the operating system really focused the main window.
	if (p_what == NOTIFICATION_WM_WINDOW_FOCUS_IN && get_window() && get_window()->has_focus()) {
		had_focus = true;
		_send("focus", true);
	}
}

void RAHGame::_watch_window(Window *p_window) {
	if (!p_window) { return; }
	const ObjectID id = p_window->get_instance_id();
	if (watched_windows.has(id)) { return; }
	if (watched_windows.size() >= 64) {
		Vector<ObjectID> live;
		for (const ObjectID &watched : watched_windows) {
			if (ObjectDB::get_instance(watched)) { live.push_back(watched); }
		}
		watched_windows = live;
	}
	watched_windows.push_back(id);
	p_window->connect("focus_entered", callable_mp(this, &RAHGame::_window_focused).bind(id));
	p_window->connect("visibility_changed", callable_mp(this, &RAHGame::_window_visibility_changed).bind(id));
}

void RAHGame::_node_added(Node *p_node) {
	Window *window = Object::cast_to<Window>(p_node);
	if (!window) { return; }
	_watch_window(window);
	_check_native(window);
}

void RAHGame::_window_focused(ObjectID p_window) {
	const Window *window = Object::cast_to<Window>(ObjectDB::get_instance(p_window));
	// Embedded subwindows take focus only inside their embedder, never from the desktop, and an
	// embedder gets a virtual focus-in when an embedded child releases focus. Only the
	// operating system's focus of a native window counts.
	if (!window || window->is_embedded() || !window->has_focus()) { return; }
	had_focus = true;
	_send("focus", true);
}

void RAHGame::_window_visibility_changed(ObjectID p_window) {
	Window *window = Object::cast_to<Window>(ObjectDB::get_instance(p_window));
	if (window) { _check_native(window); }
}

void RAHGame::_check_native(Window *p_window) {
	// The root is the game's own main window, which the sandbox presents off-screen.
	if (!p_window->get_parent() || !p_window->is_inside_tree() || !p_window->is_visible() || p_window->is_embedded()) { return; }
	if (native_reported.has(p_window->get_instance_id())) { return; }
	native_reported.insert(p_window->get_instance_id());
	Dictionary row;
	row["path"] = Read::safe_text(String(p_window->get_path()));
	row["class"] = Read::safe_text(p_window->get_class());
	_send("native_window", row);
}

void RAHGame::_send(const String &p_message, const Variant &p_data) {
	if (offline) {
		// Bounded per plan. Keep game output separate from protocol records.
		if (p_message != "tick") {
			const CharString line = (record_prefix + JSON::stringify(Array{ p_message, p_data }, "", false, true) + "\n").utf8();
			if (record_bytes.fetch_add(line.length()) + line.length() > 16 * 1024 * 1024) {
				OS::get_singleton()->set_exit_code(1);
				return;
			}
			std::fwrite(line.get_data(), 1, line.length(), stdout);
			std::fflush(stdout);
		}
		return;
	}
	if (EngineDebugger::is_active()) {
		EngineDebugger::get_singleton()->send_message("rah:" + p_message, Array{ run_id, p_data });
	}
}

void RAHGame::_send_final(const String &p_message, const Dictionary &p_data) {
	finished = true;
	final_message = p_message;
	final_result = p_data;
	if (plan.capture_audio && (p_message == "finished" || p_message == "exiting") && !audio.finish(final_result)) {
		final_message = "invalid";
		final_result = invalid("audio write");
	}
	_send(final_message, final_result);
}

void RAHGame::_error(void *p_user, const char *p_function, const char *p_file, int p_line, const char *p_error, const char *p_description, bool p_editor_notify, ErrorHandlerType p_type) {
	static thread_local bool in_handler = false;
	if (in_handler) { return; }
	in_handler = true;
	RAHGame *self = static_cast<RAHGame *>(p_user);
	Array stack;
	for (int i = 0; i < ScriptServer::get_language_count(); i++) {
		const Vector<ScriptLanguage::StackInfo> info = ScriptServer::get_language(i)->debug_get_current_stack_info();
		for (const ScriptLanguage::StackInfo &entry : info) {
			Dictionary row;
			row["file"] = Read::resource_path(entry.file);
			row["function"] = Read::safe_text(entry.func);
			row["line"] = entry.line;
			stack.push_back(row);
		}
		if (!stack.is_empty()) { break; }
	}
	Dictionary error;
	const String description = String::utf8(p_description);
	error["message"] = Read::safe_text(description.is_empty() ? String::utf8(p_error) : description).left(16384);
	error["file"] = Read::resource_path(String::utf8(p_file));
	error["line"] = p_line;
	error["stack"] = stack;
	error["frame"] = self->frame.load();
	error["warning"] = p_type == ERR_HANDLER_WARNING;
	self->_send("diagnostic", error);
	in_handler = false;
}

Error RAHGame::_capture(void *p_user, const String &p_message, const Array &p_args, bool &r_captured) {
	r_captured = true;
	RAHGame *self = static_cast<RAHGame *>(p_user);
	if (p_args.size() < 1 || p_args[0] != Variant(self->run_id)) { return ERR_INVALID_PARAMETER; }
	if (p_message == "configure" && p_args.size() == 2 && !self->configured && p_args[1].get_type() == Variant::DICTIONARY) {
		self->_configure(p_args[1]);
	} else if (p_message == "start" && self->configured) {
		self->start_received = true;
	} else if (p_message == "control" && self->plan.interactive && p_args.size() == 2 && p_args[1].get_type() == Variant::DICTIONARY) {
		self->command = p_args[1];
	} else if (p_message == "ack") {
		self->acknowledged = true;
	} else if (p_message == "stop") {
		self->_finish("stopped");
	} else { return ERR_INVALID_PARAMETER; }
	return OK;
}

Dictionary RAHGame::_validate_events(const Array &p_events) const {
	for (const Dictionary &event : p_events) {
		if (event.has("action") && !InputMap::get_singleton()->has_action(event["action"])) { return invalid("timeline.action: " + String(event["action"])); }
		if (event.has("call")) {
			if (!registry) { return invalid("unknown game tool '" + String(event["call"]) + "'"); }
			const Dictionary failure = registry->validate_call(event["call"], event["args"]);
			if (!failure.is_empty()) { return failure; }
		}
	}
	return Dictionary();
}

void RAHGame::_configure(const Dictionary &p_args) {
	Dictionary failure = RAHGamePlan::parse(p_args, plan, Engine::get_singleton()->get_physics_ticks_per_second());
	Node *scene = get_tree()->get_current_scene();
	if (failure.is_empty() && !scene) { failure = invalid("scene root"); }
	if (failure.is_empty()) { failure = _validate_events(plan.timeline); }
	if (failure.is_empty()) {
		for (const Variant &v : plan.probes) {
			const String path = Dictionary(v)["path"];
			Variant value;
			if (!RAHGamePlan::read_path(scene, get_tree()->get_root(), path, value)) { failure = invalid("probe: " + path); break; }
		}
	}
	if (failure.is_empty()) { failure = _check_replication(); }
	if (failure.is_empty() && plan.until.has("path")) {
		Variant value;
		bool valid = false;
		if (RAHGamePlan::read_path(scene, get_tree()->get_root(), plan.until["path"], value)) { compare(value, plan.until["op"], plan.until["value"], valid); }
		if (!valid) { failure = invalid("until: " + String(plan.until["path"])); }
	}
	if (failure.is_empty() && plan.until.has("signal")) {
		String node_path;
		Vector<StringName> properties;
		RAHGamePlan::split_path(plan.until["signal"], node_path, properties);
		Node *node = node_path.begins_with("/root/") ? get_tree()->get_root()->get_node_or_null(NodePath(node_path.trim_prefix("/root/"))) : scene->get_node_or_null(NodePath(node_path));
		if (!node || !node->has_signal(properties[0])) { failure = invalid("until.signal: " + String(plan.until["signal"])); }
		else {
			List<MethodInfo> signals;
			node->get_signal_list(&signals);
			for (const MethodInfo &info : signals) {
				if (info.name == properties[0]) { node->connect(info.name, callable_mp(this, &RAHGame::_signal).unbind(info.arguments.size())); break; }
			}
		}
	}
	if (failure.is_empty() && plan.capture_audio) {
		String folder;
		if (!_capture_folder(folder) || !audio.begin(folder, plan)) {
			failure = invalid("audio capture (requires stereo Dummy output, a writable run folder and WAV up to 256 MiB)");
		}
	}
	configured = true;
	if (!failure.is_empty()) {
		_send_final("invalid", failure);
		get_tree()->quit();
		return;
	}
	had_focus = had_focus || DisplayServer::get_singleton()->window_is_focused();
	for (const ObjectID &id : watched_windows) {
		const Window *window = Object::cast_to<Window>(ObjectDB::get_instance(id));
		if (window && window->has_focus() && !window->is_embedded()) { had_focus = true; }
	}
	if (had_focus) { _send("focus", true); }
	initial_scene = scene->get_instance_id();
	Input::get_singleton()->set_use_accumulated_input(false);
	_sample(false);
	_send("game_tools", registry ? registry->get_tool_names() : PackedStringArray());
	_send("configured", 0);
}

void RAHGame::_input(const Dictionary &p_event) {
	const bool pressed = p_event.get("pressed", true);
	Input *input = Input::get_singleton();
	if (p_event.has("action")) {
		// parse_input_event delivers _input callbacks and updates the polled action state.
		Ref<InputEventAction> event;
		event.instantiate();
		event->set_action(p_event["action"]);
		event->set_pressed(pressed);
		event->set_strength(p_event.get("strength", 1.0));
		input->parse_input_event(event);
	} else if (p_event.has("key")) {
		Ref<InputEventKey> event;
		event.instantiate();
		const Key key = find_keycode(p_event["key"]);
		event->set_keycode(key);
		event->set_physical_keycode(key);
		event->set_pressed(pressed);
		input->parse_input_event(event);
	} else if (p_event.has("position")) {
		const Array position = p_event["position"];
		Vector2 point(position[0], position[1]);
		const String space = p_event.get("position_space", "window");
		if (space != "window") {
			Window *root = get_tree()->get_root();
			if (space == "normalized") {
				const Rect2 visible = root->get_visible_rect();
				point = visible.position + point * visible.size;
			}
			// Redot applies the inverse when dispatching window input to the viewport.
			point = root->get_final_transform().xform(point);
		}
		if (p_event.has("touch")) {
			const int index = p_event["touch"];
			Ref<InputEventScreenTouch> event;
			event.instantiate();
			event->set_index(index);
			event->set_position(point);
			event->set_pressed(pressed);
			if (pressed) { touch_positions[index] = point; }
			else { touch_positions.erase(index); }
			input->parse_input_event(event);
		} else if (p_event.has("touch_drag")) {
			const int index = p_event["touch_drag"];
			Ref<InputEventScreenDrag> event;
			event.instantiate();
			event->set_index(index);
			event->set_position(point);
			event->set_relative(point - touch_positions[index]);
			event->set_relative_screen_position(event->get_relative());
			touch_positions[index] = point;
			input->parse_input_event(event);
		} else {
			const int current = frame.load();
			if (p_event.has("mouse_motion")) {
				Ref<InputEventMouseMotion> event;
				event.instantiate();
				event->set_position(point);
				event->set_global_position(point);
				event->set_button_mask(input->get_mouse_button_mask());
				if (last_mouse_frame >= 0) {
					const Vector2 delta = point - last_mouse_position;
					event->set_relative(delta);
					event->set_relative_screen_position(delta);
					event->set_velocity(delta * plan.physics_fps / MAX(1, current - last_mouse_frame));
					event->set_screen_velocity(event->get_velocity());
				}
				input->parse_input_event(event);
			} else {
				const bool wheel = p_event.has("scroll");
				const MouseButton button = wheel ? MouseButton(int(MouseButton::WHEEL_UP) + wheel_directions().find(p_event["scroll"])) : MouseButton(int(p_event["mouse_button"]));
				Window *root = get_tree()->get_root();
				if (!pressed && button == MouseButton::LEFT && root->gui_is_dragging() && DisplayServer::get_singleton()->has_feature(DisplayServer::FEATURE_MOUSE)) {
					// Native GPU drops poll the desktop cursor. Complete the drag on the
					// hovered root control at the injected point, then dispatch release.
					Control *target = root->gui_get_hovered_control();
					const Vector2 local = root->get_final_transform().affine_inverse().xform(point);
					if (target && root->gui_find_control(local) == target) {
						root->gui_perform_drop_at(target->make_canvas_position_local(local), target);
					}
				}
				BitField<MouseButtonMask> mask = input->get_mouse_button_mask();
				for (int i = 0; i < (wheel ? 2 : 1); i++) {
					Ref<InputEventMouseButton> event;
					event.instantiate();
					event->set_position(point);
					event->set_global_position(point);
					event->set_button_index(button);
					event->set_pressed(pressed && i == 0);
					if (wheel) { event->set_factor(p_event.get("factor", 1.0)); }
					if (event->is_pressed()) { mask.set_flag(mouse_button_to_mask(button)); }
					else { mask.clear_flag(mouse_button_to_mask(button)); }
					event->set_button_mask(mask);
					input->parse_input_event(event);
				}
			}
			last_mouse_position = point;
			last_mouse_frame = current;
		}
	} else {
		Ref<InputEventJoypadButton> event;
		event.instantiate();
		event->set_device(p_event.get("device", 0));
		event->set_button_index(JoyButton(int(p_event["joy_button"])));
		event->set_pressed(pressed);
		input->parse_input_event(event);
	}
	input->flush_buffered_events();
}

// Samples only at the requested frames, never twice per frame.
void RAHGame::_sample_view() {
	if (plan.view_3d.is_empty() || finished) { return; }
	const int current_frame = frame.load();
	if (current_frame == last_view_frame || !plan.view_frames.has(current_frame)) { return; }
	last_view_frame = current_frame;
	Node *scene = get_tree()->get_current_scene();
	Dictionary row = scene ? rah_view_sample(scene, plan.view_3d) : Dictionary();
	if (!scene) { row["status"] = "no_scene"; }
	row["frame"] = current_frame;
	row["t"] = double(current_frame) / plan.physics_fps;
	// Bound each sample independently; at most 8 rows reach the debugger.
	Read::Encoder view_encoder;
	_send("view_3d", view_encoder.finish(view_encoder.encode(row)));
}

void RAHGame::_sample(bool p_final) {
	// A pending capture includes idle processing, which can move the camera.
	if (!screenshot_pending) { _sample_view(); }
	Dictionary values;
	const int current_frame = frame.load();
	for (const Variant &v : plan.probes) {
		const Dictionary p = v;
		const Array at = p.get("at", Array());
		if (!p_final && !(p.has("interval") && current_frame % int(p["interval"]) == 0) && !at.has(current_frame)) { continue; }
		Variant value;
		Node *scene = get_tree()->get_current_scene();
		const String path = p["path"];
		if (!scene || !RAHGamePlan::read_path(scene, get_tree()->get_root(), path, value)) {
			_send_final("invalid", invalid("probe: " + path));
			get_tree()->quit();
			return;
		}
		values[path] = encoder.encode(value);
	}
	if (!values.is_empty()) {
		Dictionary row;
		row["t"] = double(current_frame) / plan.physics_fps;
		row["frame"] = current_frame;
		row["values"] = values;
		_send("probe", encoder.finish(row));
	}
}

// Keep only the last uninterrupted match. A transient match or an unchanged
// starting value cannot establish that a replicated transition took place.
Dictionary RAHGame::_check_replication() {
	const int current = frame.load();
	for (Dictionary check : plan.checks) {
		const String path = check["path"];
		Node *scene = get_tree()->get_current_scene();
		Variant value;
		if (!scene || !RAHGamePlan::read_path(scene, get_tree()->get_root(), path, value) || !check_scalar(value)) {
			return invalid("network.checks needs a readable scalar: " + path);
		}
		const Variant expected = check["expected"];
		const bool match = value.is_num() && expected.is_num() ? double(value) == double(expected) : value == expected;
		check["actual"] = Read::encode(value);
		if (current == 0) {
			check["initial"] = check["actual"];
			check["settled_frame"] = Variant();
			check["status"] = match ? "already_matched" : "mismatch";
		} else if (check["status"] != Variant("already_matched")) {
			if (!match) {
				check["settled_frame"] = Variant();
				check["status"] = "mismatch";
			} else if (check["settled_frame"].get_type() == Variant::NIL) {
				check["settled_frame"] = current;
				check["status"] = current <= int(check["by_frame"]) ? "passed" : "late";
			}
		}
	}
	return Dictionary();
}

// Sample changes on every member, including idle bystanders. Keep the same
// game, SceneMultiplayer and ENet object across a scheduled client outage.
void RAHGame::_network_frame(int p_frame) {
	Ref<MultiplayerAPI> api = get_tree()->get_multiplayer();
	Ref<ENetMultiplayerPeer> peer = api->get_multiplayer_peer();
	Dictionary snapshot;
	String action;
	if (peer.is_null() || peer->get_instance_id() != managed_peer) {
		snapshot["state"] = "replaced";
	} else {
		for (const Dictionary &cycle : plan.reconnects) {
			if (String(cycle["instance"]) != instance_name) { continue; }
			if (p_frame == int(cycle["disconnect_frame"]) && peer->get_connection_status() == MultiplayerPeer::CONNECTION_CONNECTED) {
				peer->close();
				api->poll(); // Deliver server_disconnected and clear the old membership.
				action = "disconnect";
			} else if (p_frame == int(cycle["reconnect_frame"]) && peer->get_connection_status() == MultiplayerPeer::CONNECTION_DISCONNECTED) {
				action = peer->create_client("127.0.0.1", server_port) == OK ? "reconnect" : "connect_failed";
			}
		}
		const MultiplayerPeer::ConnectionStatus status = peer->get_connection_status();
		snapshot["state"] = status == MultiplayerPeer::CONNECTION_CONNECTED ? "connected" : status == MultiplayerPeer::CONNECTION_CONNECTING ? "connecting" : "disconnected";
		if (status != MultiplayerPeer::CONNECTION_DISCONNECTED) { snapshot["peer_id"] = peer->get_unique_id(); }
		if (status == MultiplayerPeer::CONNECTION_CONNECTED) {
			Array peers;
			for (int id : api->get_peer_ids()) { peers.push_back(id); }
			peers.sort();
			snapshot["peers"] = peers;
		}
	}
	if (snapshot == last_membership && action.is_empty()) { return; }
	last_membership = snapshot.duplicate();
	if (!action.is_empty()) { snapshot["action"] = action; }
	snapshot["frame"] = p_frame;
	_send("membership", snapshot);
}

Dictionary RAHGame::_snapshot(const Array &p_paths) {
	Array paths = p_paths.duplicate();
	if (paths.is_empty()) {
		for (const Dictionary &probe : plan.probes) { paths.push_back(probe["path"]); }
	}
	Read::Encoder snapshot;
	Dictionary values;
	Array missing;
	Node *scene = get_tree()->get_current_scene();
	for (const String &path : paths) {
		Variant value;
		if (!scene || !RAHGamePlan::read_path(scene, get_tree()->get_root(), path, value)) {
			// An explicit inspection can fail. A committed step or state
			// change must still report its actual position to the editor.
			if (!p_paths.is_empty()) { return invalid("probe: " + path); }
			missing.push_back(path);
			continue;
		}
		values[path] = snapshot.encode(value);
	}
	Dictionary row;
	row["state"] = pause_frame < 0 ? "running" : "paused";
	row["frames"] = frame.load();
	row["remaining_frames"] = plan.frames - frame.load();
	row["seconds"] = double(frame.load()) / plan.physics_fps;
	row["scene"] = scene ? scene->get_scene_file_path() : String();
	row["values"] = values;
	if (!missing.is_empty()) { row["missing_probes"] = missing; }
	return snapshot.finish(row);
}

Dictionary RAHGame::_step(const Dictionary &p_args) {
	const int current = frame.load();
	int frames;
	if (!Read::integer(p_args, "frames", 1, 1, plan.frames - current, frames)) { return invalid("frames (1 through remaining_frames)"); }
	const bool capture = p_args.get("capture", false);
	if (capture && (plan.screenshots.size() >= 128 || DisplayServer::get_singleton()->get_name() == "headless")) {
		return invalid("capture requires GPU mode and fewer than 128 scheduled screenshots");
	}
	RAHGamePlan segment;
	segment.physics_fps = plan.physics_fps;
	segment.frames = frames;
	HashSet<int> contacts = active_touches;
	Dictionary failure = parse_inputs(p_args, segment, double(frames) / plan.physics_fps, &contacts);
	if (!failure.is_empty()) { return failure; }
	if (event_count + segment.timeline.size() > 10000) { return invalid("timeline (10000 events per run maximum)"); }
	failure = _validate_events(segment.timeline);
	if (!failure.is_empty()) { return failure; }
	// Commit only after the entire segment validates, including held contacts.
	for (Dictionary event : segment.timeline) {
		event["frame"] = current + int(event["frame"]);
		event["t"] = double(current) / plan.physics_fps + double(event["t"]);
	}
	active_touches = contacts;
	event_count += segment.timeline.size();
	plan.timeline = segment.timeline;
	timeline_index = 0;
	pause_frame = current + frames;
	if (capture) {
		plan.screenshots.push_back(double(pause_frame) / plan.physics_fps);
		plan.screenshots.sort();
	}
	return Dictionary();
}

void RAHGame::_interactive_frame() {
	const int current = frame.load();
	if (current == pause_frame) { _send("checkpoint", _snapshot(Array())); }
	OS *os = OS::get_singleton();
	while (!finished) {
		if (!command.is_empty()) {
			const Dictionary request = command;
			command = Dictionary();
			const String op = request["interactive"];
			if (op == "step") {
				const Dictionary failure = _step(request);
				if (!failure.is_empty()) { _send("checkpoint", failure); }
			} else {
				if (op == "resume") { pause_frame = -1; }
				if (op == "pause") { pause_frame = current; }
				_send("checkpoint", _snapshot(request.get("paths", Array())));
			}
		}
		if (pause_frame != current) { break; }
		// Holding this boundary freezes idle processing too, including always-processing nodes.
		EngineDebugger::get_singleton()->poll_events(true);
		if (!finished && command.is_empty()) {
			DisplayServer::get_singleton()->process_events();
			os->delay_usec(5000);
		}
	}
	if (!finished && pause_frame < 0) {
		const uint64_t now = os->get_ticks_usec();
		const uint64_t next = paced_start_usec + 1000000 / plan.physics_fps;
		if (next > now) { os->delay_usec(next - now); }
		paced_start_usec = os->get_ticks_usec();
	}
}

// Direct physics state is only valid inside the physics callback, never
// in the screenshot callback or during debugger configuration.
void RAHGame::_sample_physics(int p_frame) {
	const bool physics = plan.physics_frames.has(p_frame);
	const bool tracking = !plan.motion_frames.is_empty() && p_frame >= plan.motion_frames[0] && p_frame <= plan.motion_frames[plan.motion_frames.size() - 1];
	if (!physics && !tracking) { return; }
	Node *scene = get_tree()->get_current_scene();
	auto send_sample = [&](const String &p_name, Dictionary p_row) {
		if (!scene) { p_row["status"] = "no_scene"; }
		p_row["frame"] = p_frame;
		p_row["t"] = double(p_frame) / plan.physics_fps;
		Read::Encoder sample_encoder;
		_send(p_name, sample_encoder.finish(sample_encoder.encode(p_row)));
	};
	if (physics) {
		send_sample("physics_3d", scene ? rah_physics_sample(scene, plan.physics_3d) : Dictionary());
	}
	if (tracking) {
		const bool sample = plan.motion_frames.has(p_frame);
		Dictionary row = motion.tick(scene, plan.motion_3d, p_frame, plan.physics_fps, sample);
		if (sample) { send_sample("motion_3d", row); }
	}
}

void RAHGame::_before_frame() {
	if (!configured || finished) { return; }
	const int previous_frame = frame.load();
	if (previous_frame == 0) { _sample_physics(0); }
	if (managed_peer.is_valid()) {
		// Fixed FPS otherwise lets a headless child finish before its peers can exchange packets.
		OS *os = OS::get_singleton();
		const uint64_t now = os->get_ticks_usec();
		if (!previous_frame) { paced_start_usec = now; }
		const uint64_t target = paced_start_usec + uint64_t(previous_frame) * 1000000 / plan.physics_fps;
		if (target > now) { os->delay_usec(target - now); }
	}
	if (!plan.reconnects.is_empty()) { _network_frame(previous_frame); }
	frame++;
	while (timeline_index < plan.timeline.size()) {
		const Dictionary e = plan.timeline[timeline_index];
		if (int(e["frame"]) > previous_frame) { break; }
		if (e.has("call")) {
			_send("call", _call(e, previous_frame));
		} else { _input(e); }
		timeline_index++;
	}
}

Dictionary RAHGame::_call(const Dictionary &p_event, int p_frame) {
	Dictionary row = registry->call_tool(p_event["call"], p_event["args"]);
	Read::Encoder call_encoder;
	const String key = row.has("error") ? "error" : "result";
	row[key] = call_encoder.encode(row[key]);
	row["t"] = p_event["t"];
	row["frame"] = p_frame;
	row["tool"] = p_event["call"];
	// Bound each result independently so earlier probes cannot exhaust call metadata.
	return call_encoder.finish(row);
}

void RAHGame::_after_frame() {
	if (!configured || finished) { return; }
	_send("tick", frame.load());
	if (!plan.checks.is_empty()) {
		const Dictionary failure = _check_replication();
		if (!failure.is_empty()) {
			_send_final("invalid", failure);
			get_tree()->quit();
			return;
		}
	}
	Node *scene = get_tree()->get_current_scene();
	Variant value;
	bool until = signal_fired || (bool(plan.until.get("scene_changed", false)) && (!scene || scene->get_instance_id() != initial_scene));
	if (plan.until.has("path")) {
		bool valid = false;
		if (scene && RAHGamePlan::read_path(scene, get_tree()->get_root(), plan.until["path"], value)) { until = compare(value, plan.until["op"], plan.until["value"], valid); }
		if (!valid) {
			_send_final("invalid", invalid("until: " + String(plan.until["path"])));
			get_tree()->quit();
			return;
		}
	}
	const int current = frame.load();
	if (screenshot_index < plan.screenshots.size() && MAX(int64_t(1), to_frame(plan.screenshots[screenshot_index], plan.physics_fps)) <= current) {
		screenshot_pending = true;
		RenderingServer::get_singleton()->request_frame_drawn_callback(callable_mp(this, &RAHGame::_capture_screenshots));
	}
	if (until || frame >= plan.frames) {
		if (screenshot_pending) {
			finish_after_screenshot = until ? "until" : "duration";
			until_after_screenshot = value;
		} else { _finish(until ? "until" : "duration", value); }
	} else { _sample(false); }
}

bool RAHGame::_capture_folder(String &r_root) const {
	OS *os = OS::get_singleton();
	return _output_directory(os->get_environment("RAH_STATE_DIR"), run_id + "-" + itos(os->get_process_id()), r_root);
}

void RAHGame::_capture_screenshots() {
	if (finished) { return; }
	const Ref<Image> image = get_tree()->get_root()->get_texture()->get_image();
	String root;
	if (image.is_null() || image->is_empty() || !_capture_folder(root)) {
		_send_final("invalid", invalid("screenshot capture"));
		get_tree()->quit();
		return;
	}
	while (screenshot_index < plan.screenshots.size() && MAX(int64_t(1), to_frame(plan.screenshots[screenshot_index], plan.physics_fps)) <= frame.load()) {
		const String path = root.path_join(vformat("frame-%d-%d.png", frame.load(), screenshot_index));
		if (Ref<DirAccess>(DirAccess::create_for_path(path))->is_link(path) || image->save_png(path) != OK) {
			_send_final("invalid", invalid("screenshot write"));
			get_tree()->quit();
			return;
		}
		Dictionary row;
		row["t"] = double(frame.load()) / plan.physics_fps;
		row["frame"] = frame.load();
		row["path"] = path;
		row["width"] = image->get_width();
		row["height"] = image->get_height();
		row["sha256"] = FileAccess::get_sha256(path);
		_send("screenshot", row);
		screenshot_index++;
	}
	screenshot_pending = false;
	_sample_view();
	if (!finish_after_screenshot.is_empty()) { _finish(finish_after_screenshot, until_after_screenshot); }
}

bool RAHGame::_output_directory(const String &p_state_root, const String &p_run_directory, String &r_directory) {
	// Fail closed: the state root must come from the sandbox, be absolute, and every level
	// from it down to the run directory must be a plain directory found or created here.
	if (p_state_root.is_empty() || !p_state_root.is_absolute_path() || p_run_directory.is_empty() || p_run_directory.contains("/") || p_run_directory.contains("\\") || p_run_directory.contains("..")) { return false; }
	if (!plain_directory(p_state_root)) { return false; }
	String directory = p_state_root;
	Ref<DirAccess> access = DirAccess::create_for_path(p_state_root);
	for (const String &segment : { String("runs"), p_run_directory }) {
		directory = directory.path_join(segment);
		// Another player may create the shared runs directory between these calls.
		if (!access->dir_exists(directory) && access->make_dir(directory) != OK && !access->dir_exists(directory)) { return false; }
		if (!plain_directory(directory)) { return false; }
	}
	r_directory = directory;
	return true;
}

void RAHGame::_finish(const String &p_reason, const Variant &p_until) {
	if (finished) {
		_send(final_message, final_result);
		return;
	}
	_sample(true);
	if (finished) { return; }
	Dictionary result;
	result["ended_by"] = p_reason;
	result["focus"] = had_focus;
	result["frames"] = frame.load();
	result["until_value"] = encoder.encode(p_until);
	if (!plan.checks.is_empty()) {
		for (Dictionary check : plan.checks) {
			check["expected"] = Read::encode(check["expected"]);
			check["path"] = Read::safe_text(check["path"]);
		}
		result["replication"] = plan.checks;
	}
	_send_final("finished", encoder.finish(result));
	if (!more_plans) { get_tree()->quit(); }
}

RAHGameTree::RAHGameTree() {
	const String id = RAHGame::argument_run_id();
	const bool offline = OS::get_singleton()->get_cmdline_args().find("--rah-offline") != nullptr;
	if (offline) {
		if (!id.is_empty() || !EngineDebugger::is_active() || DisplayServer::get_singleton()->get_name() != "headless") {
			quit(1);
			return;
		}
		Ref<FileAccess> file = FileAccess::open("res://.rah_run/plan.json", FileAccess::READ);
		// 1 MiB for one plan, 32 MiB for an array.
		if (file.is_valid() && file->get_length() <= 32 * 1048576) {
			offline_plan = JSON::parse_string(file->get_as_text());
			if (offline_plan.get_type() != Variant::ARRAY && file->get_length() > 1048576) { offline_plan = Variant(); }
		}
		if (offline_plan.get_type() == Variant::ARRAY) {
			const Array plans = offline_plan;
			if (plans.size() >= 2 && plans.size() <= 32) {
				batch = plans;
				offline_plan = Variant();
				batch_failed = !list_user_files(OS::get_singleton()->get_user_data_dir(), true, batch_files);
			}
		}
	}
	if (offline || (!id.is_empty() && EngineDebugger::is_active())) {
		// Main instantiates the loop before loading project scenes and autoloads.
		// Capture startup errors too, without needing the tree to be initialized.
		_create_agent(offline ? String("offline") : id, offline);
		if (!batch.is_empty()) { agent->_send("batch", 0); }
	}
}

void RAHGameTree::_create_agent(const String &p_id, bool p_offline) {
	registry = memnew(RAHGameRegistry);
	Engine::get_singleton()->add_singleton(Engine::Singleton("RAHGameRegistry", registry));
	agent = memnew(RAHGame(p_id, p_offline));
	agent->registry = registry;
	// Windows created by autoloads and the main scene enter the tree during initialize().
	connect("node_added", callable_mp(agent, &RAHGame::_node_added));
}

RAHGameTree::~RAHGameTree() {
	if (agent && !agent->is_inside_tree()) {
		memdelete(agent);
	}
	if (registry) {
		Engine::get_singleton()->remove_singleton("RAHGameRegistry");
		memdelete(registry);
	}
}

void RAHGameTree::initialize() {
	// The editor starts clients only after this server has bound its actual port.
	// Install the peer before scene entry so _ready can observe the correct role.
	OS *os = OS::get_singleton();
	const int members = agent && !agent->offline && os->get_cmdline_args().find("--rah-network") ? os->get_environment("RAH_GAME_COUNT").to_int() : 0;
	Ref<ENetMultiplayerPeer> peer;
	String problem;
	int port = 0;
	if (members) {
		const bool server = os->get_environment("RAH_GAME_ROLE") == "host";
		const String address = "127.0.0.1";
		peer.instantiate();
		agent->managed_peer = peer->get_instance_id();
		agent->instance_name = os->get_environment("RAH_INSTANCE");
		agent->server_port = os->get_environment("RAH_GAME_PORT").to_int();
		peer->set_bind_ip(IPAddress(address));
		if (server) {
			if (peer->create_server(0, members - 1) == OK) { port = peer->get_host()->get_local_port(); }
			if (!port) { problem = "bind_failed"; }
		} else if (peer->create_client(address, agent->server_port) != OK) {
			problem = "connect_failed";
		}
		if (problem.is_empty()) { get_multiplayer()->set_multiplayer_peer(peer); }
	}
	Node *batch_first = nullptr;
	String batch_problem;
	if (!batch.is_empty()) {
		batch_problem = _batch_setup_problem();
		if (batch_problem.is_empty()) {
			// The first scene enters a running tree like every later one, so all plans start
			// alike and the state to restore is recorded before any game code is ready.
			batch_first = get_current_scene();
			batch_scene = batch_first->get_scene_file_path();
			get_root()->remove_child(batch_first);
			set_current_scene(nullptr);
		}
	}
	SceneTree::initialize();
	if (!agent) { return; }
	if (batch_first) {
		batch_state = _batch_state();
		AudioServer::get_singleton()->add_update_callback(&RAHGameTree::_batch_iteration_end, this);
		_start_batch_plan(batch_first);
		return;
	}
	get_root()->add_child(agent, false, Node::INTERNAL_MODE_BACK);
	agent->_watch_window(get_root());
	if (agent->offline) {
		const String problem = batch_problem.is_empty() ? offline_problem(offline_plan) : batch_problem;
		if (!problem.is_empty()) {
			agent->_send_final("invalid", invalid(problem));
			quit(1);
			return;
		}
		const Dictionary args = offline_plan;
		offline_plan = Variant();
		_start_offline(args);
		return;
	}
	agent->_send("ready", os->get_process_id());
	if (port) { agent->_send("listening", port); }
	// Poll only the debugger and multiplayer API until the editor releases the
	// validated group. No fixed-step physics or timeline advances during setup.
	const uint64_t deadline = os->get_ticks_msec() + (members ? 65000 : 10000);
	bool reported = false;
	while (!agent->finished && os->get_ticks_msec() < deadline) {
		EngineDebugger::get_singleton()->poll_events(true);
		if (agent->finished || (agent->configured && (!members || agent->start_received))) { break; }
		if (members) {
			Ref<MultiplayerAPI> api = get_multiplayer();
			if (problem.is_empty()) {
				if (api->get_multiplayer_peer() != peer) { problem = "peer_replaced"; }
				else if (api->poll() != OK || peer->get_connection_status() == MultiplayerPeer::CONNECTION_DISCONNECTED) { problem = "disconnected"; }
				else if (peer->get_connection_status() == MultiplayerPeer::CONNECTION_CONNECTED) {
					const Vector<int> ids = api->get_peer_ids();
					if (ids.size() == members - 1 && !reported) {
						Dictionary membership;
						membership["peer_id"] = peer->get_unique_id();
						Array peers;
						for (int id : ids) { peers.push_back(id); }
						peers.sort();
						membership["peers"] = peers;
						agent->_send("joined", membership);
						reported = true;
					} else if (reported && ids.size() != members - 1) { problem = "disconnected"; }
				}
			}
			if (!problem.is_empty()) {
				Dictionary failure;
				failure["reason"] = problem;
				agent->_send_final("network_error", failure);
				quit(1);
				return;
			}
		}
		os->delay_usec(1000);
	}
	if (members && !agent->start_received && !agent->finished) { quit(1); }
	_finish_startup();
}

void RAHGameTree::_finish_startup() {
	if (!agent->configured && !agent->finished) { quit(1); }
}

void RAHGameTree::_start_offline(Dictionary p_args) {
	const bool discover = p_args.get("discover", false);
	p_args.erase("discover");
	agent->_send("physics_fps", Engine::get_singleton()->get_physics_ticks_per_second());
	if (discover && get_current_scene()) {
		agent->_send("catalog", rah_discover(get_current_scene()));
	}
	agent->_configure(p_args);
}

String RAHGameTree::_batch_setup_problem() const {
	if (batch_failed) { return "batch: too many user files"; }
	if (!ProjectSettings::get_singleton()->get_autoload_list().is_empty()) { return "batch: the project has autoloads"; }
	const Node *scene = get_current_scene();
	if (!scene || scene->get_scene_file_path().is_empty() || get_root()->get_child_count() != 1) { return "batch: needs a main scene file and no other root nodes"; }
	const int ticks = Engine::get_singleton()->get_physics_ticks_per_second();
	for (int i = 0; i < batch.size(); i++) {
		const String label = vformat("batch plan %d: ", i);
		const String problem = offline_problem(batch[i]);
		if (!problem.is_empty()) { return label + problem; }
		const Dictionary args = batch[i];
		// Other ratios start each process with an irregular mix of physics and render frames.
		if (double(args.get("fps", ticks)) != double(ticks)) { return label + "fps must equal the physics rate"; }
		for (const Variant &event : Array(args.get("timeline", Array()))) {
			// Pointer, key and joypad input leaves viewport and device state behind.
			if (event.get_type() != Variant::DICTIONARY || !Dictionary(event).has("action")) { return label + "timeline supports action events only"; }
		}
	}
	return String();
}

Array RAHGameTree::_batch_state() const {
	return Array{ stored_properties(this), stored_properties(get_root()), stored_properties(Input::get_singleton()),
		stored_properties(Engine::get_singleton()->get_singleton_object("Engine")) };
}

void RAHGameTree::_start_batch_plan(Node *p_scene) {
	add_current_scene(p_scene);
	get_root()->add_child(agent, false, Node::INTERNAL_MODE_BACK);
	agent->_watch_window(get_root());
	agent->more_plans = batch_index + 1 < batch.size();
	_start_offline(batch[batch_index]);
}

void RAHGameTree::_fail_batch(const String &p_reason) {
	batch_failed = true;
	batch_wait = 0;
	OS::get_singleton()->printerr("RAH batch stopped after plan %d: %s\n", batch_index, p_reason.utf8().get_data());
	quit(1);
}

// Runs at the end of the physics callback, where the tree also frees queued nodes. The old
// agent stays until the next plan so that errors from freeing the scene are still reported.
void RAHGameTree::_clear_batch_plan() {
	const Node *scene = get_current_scene();
	if (!scene || scene->get_instance_id() != agent->initial_scene || get_root()->get_child_count() != 2) {
		_fail_batch("the current scene or the root nodes changed");
		return;
	}
	if (!batch_scripts_supported()) {
		_fail_batch("a script uses static state, timers or an unsupported language");
		return;
	}
	unload_current_scene();
	set_pause(false);
	Engine::get_singleton()->set_time_scale(Dictionary(batch_state[3])["time_scale"]);
	for (const Variant &value : get_processed_tweens()) {
		Ref<Tween> tween = value;
		if (tween.is_valid()) { tween->kill(); }
	}
	Input *input = Input::get_singleton();
	input->release_pressed_events();
	input->set_use_accumulated_input(Dictionary(batch_state[2])["use_accumulated_input"]);
	InputMap::get_singleton()->load_from_project_settings();
	set_multiplayer(MultiplayerAPI::create_default_interface());
	// A Camera2D leaves its last transform on the viewport.
	get_root()->set_canvas_transform(Transform2D());
	get_root()->set_global_canvas_transform(Transform2D());
	// Finish this iteration and one empty one: servers and queues drain, and no release
	// counts as "just released" in the next plan.
	batch_wait = 2;
}

// Finds state that would make the next plan differ from a run in its own process.
String RAHGameTree::_batch_leftovers() const {
	if (get_current_scene() || get_root()->get_child_count() != 1) { return "nodes were added while the scene was freed"; }
	if (_batch_state() != batch_state) { return "the game changed tree, root window, input or engine properties"; }
	for (const Object *source : { static_cast<const Object *>(this), static_cast<const Object *>(get_root()) }) {
		List<Object::Connection> signal_connections;
		source->get_all_signal_connections(&signal_connections);
		for (const Object::Connection &connection : signal_connections) {
			const Object *target = connection.callable.get_object();
			if (target != this && target != get_root() && target != agent) { return "a tree or root window signal is still connected"; }
		}
	}
	if (ResourceCache::has(batch_scene)) { return "the main scene is still loaded"; }
	List<Ref<Resource>> cached;
	ResourceCache::get_cached_resources(&cached);
	for (const Ref<Resource> &resource : cached) {
		if (!resource->get_script().is_null()) { return "a custom resource is still loaded"; }
	}
	PackedStringArray files;
	if (!list_user_files(OS::get_singleton()->get_user_data_dir(), true, files) || files != batch_files) { return "the game changed user files"; }
	return String();
}

void RAHGameTree::_next_batch_plan() {
	const String problem = _batch_leftovers();
	if (!problem.is_empty()) {
		_fail_batch(problem);
		return;
	}
	memdelete(agent);
	Engine::get_singleton()->remove_singleton("RAHGameRegistry");
	memdelete(registry);
	_create_agent("offline", true);
	agent->_send("batch", ++batch_index);
	// New worlds have new physics spaces and navigation maps.
	Ref<World2D> world_2d;
	world_2d.instantiate();
	get_root()->set_world_2d(world_2d);
#ifndef _3D_DISABLED
	// Keep the old scenario alive until the viewport has detached from it.
	const Ref<World3D> old_world = get_root()->get_world_3d();
	Ref<World3D> world_3d;
	world_3d.instantiate();
	world_3d->set_fallback_environment(old_world->get_fallback_environment());
	get_root()->set_world_3d(world_3d);
#endif
	Math::randomize(); // As the tree does when a process starts.
	Node *scene = nullptr;
	{
		const Ref<PackedScene> packed = ResourceLoader::load(batch_scene);
		if (packed.is_valid()) { scene = packed->instantiate(); }
	}
	if (!scene) {
		agent->_send_final("invalid", invalid("batch: main scene"));
		quit(1);
		return;
	}
	_start_batch_plan(scene);
}

// The audio server updates once per iteration, after the last message queue flush. A scene
// added here meets the first physics step just as one added by a new process does.
void RAHGameTree::_batch_iteration_end(void *p_tree) {
	RAHGameTree *self = static_cast<RAHGameTree *>(p_tree);
	if (self->batch_wait > 0 && --self->batch_wait == 0) { self->_next_batch_plan(); }
}

static void set_capture_physics_active(bool p_active) {
#ifndef PHYSICS_2D_DISABLED
	PhysicsServer2D::get_singleton()->set_active(p_active);
#endif
#ifndef PHYSICS_3D_DISABLED
	PhysicsServer3D::get_singleton()->set_active(p_active);
#endif
}

void RAHGameTree::iteration_end() {
	if (holding_physics) {
		set_capture_physics_active(!is_paused() && !is_suspended());
		holding_physics = false;
	}
	SceneTree::iteration_end();
}

bool RAHGameTree::physics_process(double p_time) {
	if (!agent) { return SceneTree::physics_process(p_time); }
	batch_steps++;
	if (batch_wait > 0) { return SceneTree::physics_process(p_time); }
	if (agent->finished || !agent->configured) { return true; }
	if (agent->screenshot_pending) {
		// Main still steps both physics servers after this callback. Hold
		// them until iteration_end so a slow render cannot add a hidden tick.
		if (!is_paused() && !is_suspended()) {
			set_capture_physics_active(false);
			holding_physics = true;
		}
		return false;
	}
	if (agent->plan.interactive) {
		agent->_interactive_frame();
		if (agent->finished) { return true; }
	}
	agent->_before_frame();
	const bool exiting = SceneTree::physics_process(p_time);
	if (!agent->finished) { agent->_sample_physics(agent->frame.load()); }
	if (!agent->finished && agent->plan.capture_audio && !agent->audio.mix(agent->frame.load())) {
		agent->_send_final("invalid", invalid("audio write"));
		return true;
	}
	if (!exiting) { agent->_after_frame(); }
	if (!exiting && agent->more_plans && agent->final_message == "finished") {
		_clear_batch_plan();
		return batch_failed;
	}
	return exiting || agent->finished;
}

bool RAHGameTree::process(double p_time) {
	// Plans can only start alike when every iteration has exactly one physics step.
	if (!batch.is_empty() && !batch_failed && batch_steps != 1) { _fail_batch("render and physics frames are not aligned"); }
	batch_steps = 0;
	const bool exiting = SceneTree::process(p_time);
	if (exiting) { batch_wait = 0; } // Do not start a plan that cannot run.
	return exiting;
}

void RAHGameTree::finalize() {
	if (agent && !agent->finished) {
		agent->_sample(true);
		if (!agent->finished) {
			Dictionary result;
			result["frames"] = agent->frame.load();
			result["exit_code"] = OS::get_singleton()->get_exit_code();
			agent->_send_final("exiting", result);
		}
	}
	if (agent && agent->offline && agent->final_message == "invalid") {
		OS::get_singleton()->set_exit_code(1);
	}
	if (!batch.is_empty()) {
		AudioServer::get_singleton()->remove_update_callback(&RAHGameTree::_batch_iteration_end, this);
		// A game that quits, or the frame limit, leaves the batch incomplete.
		if (batch_failed || !agent || agent->more_plans || agent->final_message != "finished") {
			OS::get_singleton()->set_exit_code(1);
		}
	}
	if (agent && !agent->offline && EngineDebugger::is_active()) {
		const uint64_t deadline = OS::get_singleton()->get_ticks_msec() + 2000;
		while (!agent->acknowledged && OS::get_singleton()->get_ticks_msec() < deadline) {
			EngineDebugger::get_singleton()->poll_events(true);
			OS::get_singleton()->delay_usec(1000);
		}
	}
	const bool managed = agent != nullptr;
	agent = nullptr;
	SceneTree::finalize();
	// The last sample and WAV are final. Deleting the scene has now stopped its players.
	if (managed) { RAHGameAudio::drain_stopped_playbacks(); }
}
