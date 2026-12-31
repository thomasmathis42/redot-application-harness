/**************************************************************************/
/*  Redot Application Harness (RAH). MIT License. See LICENSE.            */
/**************************************************************************/

#pragma once

#include "core/variant/dictionary.h"

class Node;

// Describe a loaded scene without changing it or running project code:
// {actions: [name], paths: [probe path], scripts: {node path: res:// path}, truncated}.
Dictionary rah_discover(Node *p_scene);
