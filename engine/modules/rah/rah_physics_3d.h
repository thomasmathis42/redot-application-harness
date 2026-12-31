/**************************************************************************/
/*  Redot Application Harness (RAH). MIT License. See LICENSE.            */
/**************************************************************************/

#pragma once

#include "core/variant/variant.h"

class Node;

inline Array rah_physics_vector(const Vector3 &p_value) {
	return Array{ p_value.x, p_value.y, p_value.z };
}

Variant rah_physics_path(Node *p_scene, Object *p_object);

Dictionary rah_physics_object(Node *p_scene, const String &p_path);
Dictionary rah_physics_sample(Node *p_scene, const Dictionary &p_request);
