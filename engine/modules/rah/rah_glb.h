/**************************************************************************/
/*  rah_glb.h                                                             */
/**************************************************************************/
/*  Redot Application Harness (RAH). MIT License. See LICENSE.            */
/**************************************************************************/
#pragma once

#include "core/variant/variant.h"

// True for a self-contained glTF 2.0 binary: one JSON chunk, one BIN chunk,
// one in-file buffer, no URIs and no extensions. Textures must be PNG or JPEG
// images stored in buffer views. Images are decoded once to prove they load.
bool rah_validate_glb(const PackedByteArray &p_bytes);
