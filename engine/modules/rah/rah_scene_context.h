/**************************************************************************/
/*  rah_scene_context.h                                                   */
/**************************************************************************/
/*  Redot Application Harness (RAH). MIT License. See LICENSE.            */
/**************************************************************************/

#pragma once

#include "core/io/resource_loader.h"

// Saved resources have no owning scene until instantiation. Resolving their
// local paths against the editor's current tab can bind an unrelated viewport.
class RAHSceneContext {
	inline static thread_local bool isolated = false;
	const bool previous = isolated;

public:
	// Install once during editor startup. Never swap a shared callback during
	// a request. Resource::get_local_scene still prefers an actual owner.
	static void install() {
		static auto editor_scene = Resource::_get_local_scene_func;
		Resource::_get_local_scene_func = []() -> Node * {
			return isolated || !editor_scene ? nullptr : editor_scene();
		};
	}

	RAHSceneContext() { isolated = true; }
	~RAHSceneContext() { isolated = previous; }
	RAHSceneContext(const RAHSceneContext &) = delete;

	static Ref<Resource> load(const String &p_path, const String &p_type = "") {
		RAHSceneContext scope;
		return ResourceLoader::load(p_path, p_type, ResourceFormatLoader::CACHE_MODE_REUSE);
	}
};
