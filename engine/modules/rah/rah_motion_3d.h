/**************************************************************************/
/*  rah_motion_3d.h                                                       */
/**************************************************************************/
/*  Redot Application Harness (RAH). MIT License. See LICENSE.            */
/**************************************************************************/

#pragma once

#include "core/object/object_id.h"
#include "core/variant/variant.h"

class Node;

// Implemented elsewhere: describes a node that is not a Node3D. Returns true
// when it set "status" and any extra fields on r_object.
bool rah_motion_state(Node *p_node, Dictionary &r_object);

// Tracks Node3D motion across physics frames. Call tick() every physics frame
// (including frame 0) with the same request, starting from a fresh object.
class RAHMotion3D {
	struct Pursuit {
		ObjectID agent_id;
		ObjectID parent_id;
		Vector3 last;
		double distance = 0.0;
		int start_frame = -1;

		void tick(Node *p_node, int p_frame, int p_fps, double p_threshold, Dictionary *r_sample);
	};

	struct Track {
		NodePath path;
		ObjectID id;
		Vector3 last;
		Vector3 start;
		int start_frame = 0;
		double distance = 0.0;
		// Step lengths taken against the facing since the last sample.
		double backward = 0.0;
		// False once a significant step had no usable facing.
		bool backward_valid = true;
		Pursuit pursuit;
		bool sampled = false;
	};
	Track tracks[16];

public:
	Dictionary tick(Node *p_scene, const Dictionary &p_request, int p_frame, int p_fps, bool p_sample);
};
