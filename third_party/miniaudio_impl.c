// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

// Compiles miniaudio with bundled stb_vorbis decoding enabled so .ogg clips
// advertised by AudioSource and AssetImporter decode cleanly across platforms.
#define STB_VORBIS_HEADER_ONLY
#include "miniaudio/extras/stb_vorbis.c"

#define MINIAUDIO_IMPLEMENTATION
#include "miniaudio/miniaudio.h"

#undef STB_VORBIS_HEADER_ONLY
#include "miniaudio/extras/stb_vorbis.c"
