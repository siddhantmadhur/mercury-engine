// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

/*
 * audio_backend.h
 *
 * Pluggable backend interface for Mercury's AudioSystem.
 *
 * Built-in backends:
 *   - "miniaudio" (default): zero-dependency cross-platform backend supporting
 *     native desktop, WebAssembly (WebAudio), and headless offline mixing
 *     (no_device = true) with 3D attenuation, directional cones, Doppler,
 *     hierarchical mix buses, and real-time DSP filters.
 *   - "null": silent no-op backend for dedicated servers or stripped builds.
 *
 * Optional third-party backends (via Modular Feature System, #523):
 *   - FMOD (Core / Studio): proprietary closed-source SDK that cannot be
 *     redistributed in this MPL-2.0 repository. Projects with an FMOD license
 *     supply a plugin registering an IAudioBackend under "fmod" via
 *     AudioBackendRegistry::Instance().Register("fmod", factory) inside a
 *     MERCURY_APP_HOOK or module registrar, and select it via
 *     AudioBackendRegistry::Instance().SetPreferred("fmod") or
 *     AudioSystem::Initialize(..., "fmod").
 */
#ifndef MERCURY_AUDIO_AUDIO_BACKEND_H
#define MERCURY_AUDIO_AUDIO_BACKEND_H

#include <cstdint>
#include <functional>
#include <glm/glm.hpp>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include "audio/audio_types.h"

namespace Mercury {

class IAudioBackend {
 public:
  using Resolver = std::function<std::string(std::string_view)>;
  using PcmReadCallback = std::function<void(
      float* out_interleaved, uint32_t frame_count, uint32_t channels)>;

  virtual ~IAudioBackend() = default;

  virtual const char* Name() const = 0;
  virtual bool Initialize(Resolver resolver, bool no_device = false) = 0;
  virtual bool IsAvailable() const = 0;

  // Sources
  virtual AudioSourceId CreateSource() = 0;
  virtual void DestroySource(AudioSourceId id) = 0;
  virtual void SetClip(AudioSourceId id, std::string_view res_path) = 0;
  virtual void SetStream(AudioSourceId id, bool stream) = 0;
  virtual void SetBus(AudioSourceId id, std::string_view bus_name) = 0;

  virtual void Play(AudioSourceId id) = 0;
  virtual void Stop(AudioSourceId id) = 0;
  virtual void Pause(AudioSourceId id) = 0;
  virtual void UnPause(AudioSourceId id) = 0;
  virtual void PlayOneShot(AudioSourceId id, std::string_view res_path,
                           float volume_scale = 1.0f) = 0;
  virtual bool IsPlaying(AudioSourceId id) const = 0;
  virtual float GetTime(AudioSourceId id) const = 0;
  virtual void SetTime(AudioSourceId id, float seconds) = 0;

  virtual void SetVolume(AudioSourceId id, float volume) = 0;
  virtual void FadeVolume(AudioSourceId id, float target_volume,
                          float duration_seconds) = 0;
  virtual void SetPitch(AudioSourceId id, float pitch) = 0;
  virtual void SetLoop(AudioSourceId id, bool loop) = 0;
  virtual void SetMute(AudioSourceId id, bool mute) = 0;
  virtual void SetSpatialConfig(AudioSourceId id,
                                const AudioSpatialConfig& config) = 0;
  virtual void SetPosition(AudioSourceId id, glm::vec3 position) = 0;
  virtual void SetDirection(AudioSourceId id, glm::vec3 direction) = 0;
  virtual void SetVelocity(AudioSourceId id, glm::vec3 velocity) = 0;

  // Listener
  virtual void SetListener(glm::vec3 position, glm::vec3 forward, glm::vec3 up,
                           glm::vec3 velocity) = 0;
  virtual void SetListenerCone(float inner_deg, float outer_deg,
                               float outer_gain) = 0;
  virtual void SetPaused(bool paused) = 0;
  virtual void SetMasterVolume(float volume) = 0;

  // Mix buses & per-bus DSP
  virtual bool CreateBus(std::string_view name,
                         std::string_view parent = "Master") = 0;
  virtual void ApplyBusState(const AudioBusState& state) = 0;

  // Frame tick & utilities
  virtual void Update(float dt) = 0;
  virtual float GetClipLength(std::string_view res_path) = 0;

  // Offline PCM readback when initialized with `no_device = true` (stereo f32).
  // Returns frames actually read, or 0 if unsupported.
  virtual uint64_t ReadPcmFrames(float* /*out_interleaved_stereo*/,
                                 uint64_t /*frame_count*/) {
    return 0;
  }

  // Procedural float32 PCM stream routed through `bus_name`.
  virtual AudioSourceId CreatePcmStream(
      uint32_t /*sample_rate*/, uint32_t /*channels*/,
      PcmReadCallback /*callback*/, std::string_view /*bus_name*/ = "Music") {
    return 0;
  }
  virtual void DestroyPcmStream(AudioSourceId /*id*/) {}
};

class AudioBackendRegistry {
 public:
  using Factory = std::function<std::unique_ptr<IAudioBackend>()>;

  static AudioBackendRegistry& Instance();

  void Register(std::string name, Factory factory);
  void SetPreferred(std::string name);
  const std::string& Preferred() const { return preferred_; }
  std::unique_ptr<IAudioBackend> Create(std::string_view name = "") const;
  std::vector<std::string> AvailableBackends() const;

 private:
  AudioBackendRegistry();
  std::map<std::string, Factory, std::less<>> factories_;
  std::string preferred_ = "miniaudio";
};

// Creates the default built-in miniaudio backend (or null backend).
std::unique_ptr<IAudioBackend> CreateMiniaudioBackend();
std::unique_ptr<IAudioBackend> CreateNullAudioBackend();

}  // namespace Mercury

#endif  // MERCURY_AUDIO_AUDIO_BACKEND_H
