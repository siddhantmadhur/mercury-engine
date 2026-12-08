// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#ifndef MERCURY_AUDIO_MINIAUDIO_BACKEND_H
#define MERCURY_AUDIO_MINIAUDIO_BACKEND_H

#include <memory>

#include "audio/audio_backend.h"

namespace Mercury {

// Declared in audio_backend.h; implemented in miniaudio_backend.cc.
std::unique_ptr<IAudioBackend> CreateMiniaudioBackend();

}  // namespace Mercury

#endif  // MERCURY_AUDIO_MINIAUDIO_BACKEND_H
