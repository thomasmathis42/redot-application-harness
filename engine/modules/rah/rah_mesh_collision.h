/**************************************************************************/
/*  rah_mesh_collision.h                                                  */
/**************************************************************************/
/*  Redot Application Harness (RAH). MIT License. See LICENSE.            */
/**************************************************************************/

#pragma once

#include "core/string/ustring.h"
#include "core/variant/dictionary.h"

class MeshInstance3D;
class Node;

// Decomposition is refused above this many input triangles, and never yields more hulls than this.
constexpr int RAH_MESH_COLLISION_MAX_DECOMPOSE_TRIANGLES = 250000;
constexpr int RAH_MESH_COLLISION_MAX_HULLS = 32;

// Builds collision for p_mesh with Redot's own mesh collision functions. p_kind is "trimesh", "convex" or
// "multiple_convex". An empty result means success: r_body is then a new StaticBody3D outside any tree, with an
// identity transform and one or more CollisionShape3D children named CollisionShape3D, CollisionShape3D2 and so on.
// The caller names the body, adds it to the scene, sets owners and frees it if it is never added.
// On refusal the result is a RAHReadSupport::error, r_body is null and nothing is left allocated.
Dictionary rah_build_mesh_collision(MeshInstance3D *p_mesh, const String &p_kind, Node *&r_body);
