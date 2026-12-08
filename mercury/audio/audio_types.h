// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

/*
 * audio_types.h
 *
 * Shared data types for Mercury's 3D spatial & dynamic mixing audio system:
 * attenuation models, directional cones, mix buses, snapshots, and RTPC-style
 * runtime parameter mappings.
 */
#ifndef MERCURY_AUDIO_AUDIO_TYPES_H
#define MERCURY_AUDIO_AUDIO_TYPES_H

#include <cstdint>
#include <glm/glm.hpp>
#include <map>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace Mercury {

using AudioSourceId = uint32_t;

enum class AudioAttenuationModel {
  kNone = 0,
  kInverse = 1,
  kLinear = 2,
  kExponential = 3,
};

inline const char* AudioAttenuationModelName(AudioAttenuationModel model) {
  switch (model) {
    case AudioAttenuationModel::kNone:
      return "none";
    case AudioAttenuationModel::kInverse:
      return "inverse";
    case AudioAttenuationModel::kLinear:
      return "linear";
    case AudioAttenuationModel::kExponential:
      return "exponential";
  }
  return "inverse";
}

inline AudioAttenuationModel ParseAudioAttenuationModel(std::string_view s) {
  if (s == "none") return AudioAttenuationModel::kNone;
  if (s == "linear") return AudioAttenuationModel::kLinear;
  if (s == "exponential") return AudioAttenuationModel::kExponential;
  return AudioAttenuationModel::kInverse;
}

struct AudioSpatialConfig {
  float spatial_blend = 0.0f;  // 0 = 2D, 1 = full 3D (continuous 0..1)
  float min_distance = 1.0f;
  float max_distance = 500.0f;
  float rolloff_factor = 1.0f;
  float min_gain = 0.0f;
  float max_gain = 1.0f;
  AudioAttenuationModel attenuation = AudioAttenuationModel::kInverse;
  float pan = 0.0f;                 // -1 left .. +1 right (2D panning)
  float cone_inner_angle = 360.0f;  // degrees (360 = omnidirectional)
  float cone_outer_angle = 360.0f;  // degrees
  float cone_outer_gain = 1.0f;     // gain outside outer cone (0..1)
  float doppler_factor = 1.0f;
};

struct AudioBusState {
  std::string name;
  std::string parent;  // empty for Master
  float volume = 1.0f;
  float pitch = 1.0f;
  float pan = 0.0f;
  bool mute = false;
  bool paused = false;
  // Per-bus DSP filter cutoffs in Hz; <= 0 disables the filter.
  float lowpass_hz = 0.0f;
  float highpass_hz = 0.0f;
  // Per-bus reverb (miniaudio ma_reverb_node / verblib); wet <= 0 bypasses.
  float reverb_wet = 0.0f;
  float reverb_room_size = 0.5f;
  float reverb_damping = 0.5f;
};

struct AudioBusTarget {
  bool set_volume = false;
  float volume = 1.0f;
  bool set_pitch = false;
  float pitch = 1.0f;
  bool set_lowpass_hz = false;
  float lowpass_hz = 0.0f;
  bool set_highpass_hz = false;
  float highpass_hz = 0.0f;
  bool set_reverb_wet = false;
  float reverb_wet = 0.0f;
};

struct AudioSnapshot {
  std::string name;
  std::map<std::string, AudioBusTarget> buses;
};

enum class AudioParameterTarget {
  kBusVolume,
  kBusPitch,
  kBusLowPassHz,
  kBusHighPassHz,
  kBusReverbWet,
};

struct AudioParameterMapping {
  std::string parameter;
  std::string bus = "Master";
  AudioParameterTarget target = AudioParameterTarget::kBusVolume;
  // Sorted (param_value, target_value) curve control points.
  std::vector<std::pair<float, float>> curve;

  float Evaluate(float value) const;
};

}  // namespace Mercury

#endif  // MERCURY_AUDIO_AUDIO_TYPES_H
