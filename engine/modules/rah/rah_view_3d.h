/**************************************************************************/
/*  Redot Application Harness (RAH). MIT License. See LICENSE.            */
/**************************************************************************/

#pragma once

#include "core/variant/variant.h"

class Camera3D;
class MeshInstance3D;
class Node;

Dictionary rah_view_sample(Node *p_scene, const Dictionary &p_request);
Dictionary rah_view_bounds(Camera3D *p_camera, MeshInstance3D *p_mesh, const Vector2 &p_size);
Array rah_view_rays(Node *p_scene, Camera3D *p_camera, const Vector2 &p_size, const Vector<MeshInstance3D *> &p_meshes, Array p_objects, const Array &p_points);
