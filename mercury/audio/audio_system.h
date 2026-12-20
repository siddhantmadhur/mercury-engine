// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

/*
 * audio_system.h
 *
 * 3D spatial & dynamic mixing audio system behind Mercury's AudioSource and
 * AudioListener components. Delegates playback to a pluggable IAudioBackend
 * (miniaudio by default; null or optional FMOD via AudioBackendRegistry /
 * #523).
 *
 * Capabilities:
 *   - 3D directional audio: continuous spatial_blend (0..1), attenuation models
 *     (none, inverse, linear, exponential), rolloff, min/max gain, directional
 *     cones, and Doppler velocity.
 *   - Dynamic mixing: hierarchical mix buses (Master -> Music, SFX, Ambience,
 *     UI, Voice, plus custom buses), per-bus LPF/HPF DSP filters, smooth volume
 *     fades, audio snapshots, and named runtime RTPC parameters with curves.
 *   - .maudio mixer asset loading (TOML format 2).
 */
#ifndef MERCURY_AUDIO_AUDIO_SYSTEM_H
#define MERCURY_AUDIO_AUDIO_SYSTEM_H

#include <cstdint>
#include <functional>
#include <glm/glm.hpp>
#include <map>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include "audio/audio_backend.h"
#include "audio/audio_types.h"

namespace Mercury {

namespace mtext {
struct Document;
}  // namespace mtext

class AudioSystem {
 public:
  using SourceId = AudioSourceId;
  // res:// path -> file path for the VFS.
  using Resolver = IAudioBackend::Resolver;

  AudioSystem();
  explicit AudioSystem(std::unique_ptr<IAudioBackend> backend);
  ~AudioSystem();
  AudioSystem(const AudioSystem&) = delete;
  AudioSystem& operator=(const AudioSystem&) = delete;

  // Opens the default playback device (or, with `no_device`, mixes offline
  // without one, for headless tests). `backend_name` overrides the preferred
  // registered backend when non-empty.
  bool Initialize(Resolver resolver, bool no_device = false,
                  std::string_view backend_name = "");
  bool IsAvailable() const { return backend_ && backend_->IsAvailable(); }
  std::weak_ptr<const bool> GetAliveToken() const { return alive_; }
  const char* BackendName() const {
    return backend_ ? backend_->Name() : "none";
  }

  // --- Sources ---
  SourceId CreateSource();
  void DestroySource(SourceId id);

  void SetClip(SourceId id, std::string_view res_path);
  void SetStream(SourceId id, bool stream);
  void SetBus(SourceId id, std::string_view bus_name);

  void Play(SourceId id);
  void Stop(SourceId id);
  void Pause(SourceId id);
  void UnPause(SourceId id);
  void PlayOneShot(SourceId id, std::string_view res_path,
                   float volume_scale = 1.0f);
  bool IsPlaying(SourceId id) const;
  float GetTime(SourceId id) const;
  void SetTime(SourceId id, float seconds);

  void SetVolume(SourceId id, float volume);
  void FadeVolume(SourceId id, float target_volume, float duration_seconds);
  void Crossfade(SourceId from, SourceId to, float duration_seconds,
                 float target_volume = 1.0f);
  void SetPitch(SourceId id, float pitch);
  void SetLoop(SourceId id, bool loop);
  void SetMute(SourceId id, bool mute);

  // Backwards-compatible convenience setter; preserves other spatial fields.
  void SetSpatial(SourceId id, float spatial_blend, float min_distance,
                  float max_distance);
  void SetSpatialConfig(SourceId id, const AudioSpatialConfig& config);
  void SetPosition(SourceId id, glm::vec3 position);
  void SetDirection(SourceId id, glm::vec3 direction);
  void SetVelocity(SourceId id, glm::vec3 velocity);

  // --- Listener ---
  void SetListener(glm::vec3 position, glm::vec3 forward, glm::vec3 up,
                   glm::vec3 velocity = glm::vec3(0.0f));
  void SetListenerCone(float inner_deg, float outer_deg, float outer_gain);
  void SetPaused(bool paused);
  void SetMasterVolume(float volume);

  // --- Dynamic mixing: buses & per-bus DSP ---
  bool CreateBus(std::string_view name, std::string_view parent = "Master");
  std::vector<std::string> BusNames() const;
  const AudioBusState* GetBus(std::string_view name) const;
  void SetBusVolume(std::string_view bus, float volume,
                    float fade_seconds = 0.0f);
  float GetBusVolume(std::string_view bus) const;
  void SetBusPitch(std::string_view bus, float pitch);
  void SetBusPan(std::string_view bus, float pan);
  void SetBusMute(std::string_view bus, bool mute);
  void SetBusPaused(std::string_view bus, bool paused);
  // Per-bus low-pass / high-pass filter cutoff in Hz (0 disables the filter).
  void SetBusLowPass(std::string_view bus, float cutoff_hz);
  void SetBusHighPass(std::string_view bus, float cutoff_hz);
  // Per-bus reverb (verblib via miniaudio ma_reverb_node); wet=0 bypasses.
  void SetBusReverb(std::string_view bus, float wet, float room_size = 0.5f,
                    float damping = 0.5f);

  // --- Snapshots ---
  void DefineSnapshot(AudioSnapshot snapshot);
  bool TransitionToSnapshot(std::string_view name,
                            float duration_seconds = 0.0f);
  const std::string& ActiveSnapshot() const { return active_snapshot_; }

  // --- Named runtime parameters (RTPC) ---
  void AddParameterMapping(AudioParameterMapping mapping);
  void SetParameter(std::string_view name, float value);
  float GetParameter(std::string_view name) const;

  // --- Mixer asset (in-memory Document or cooked) ---
  bool LoadMixerFromDocument(const mtext::Document& doc,
                             std::string* error = nullptr);
  bool LoadMixer(std::string_view res_path, std::string* error = nullptr);

  // Advances fades, snapshot transitions, and reaps finished one-shots.
  void Update(float dt = 0.0f);

  float GetClipLength(std::string_view res_path);

  // Headless offline PCM mix readback (when initialized with no_device=true).
  uint64_t ReadPcmFrames(float* out_interleaved_stereo, uint64_t frame_count);

  // Real-time procedural float32 PCM stream routed through a mix bus.
  using PcmReadCallback = IAudioBackend::PcmReadCallback;
  SourceId CreatePcmStream(uint32_t sample_rate, uint32_t channels,
                           PcmReadCallback callback,
                           std::string_view bus_name = "Music");
  void DestroyPcmStream(SourceId id);

 private:
  struct BusFade {
    float start_volume = 1.0f;
    float target_volume = 1.0f;
    float elapsed = 0.0f;
    float duration = 0.0f;
  };

  struct SnapshotBlend {
    std::string target_name;
    float elapsed = 0.0f;
    float duration = 0.0f;
    std::map<std::string, AudioBusState> start_states;
    AudioSnapshot target;
  };

  AudioBusState& EnsureBusRecord(std::string_view name,
                                 std::string_view parent = "Master");
  void PushBusToBackend(const AudioBusState& state);
  void ApplyParameterMappings(std::string_view parameter_name);

  std::unique_ptr<IAudioBackend> backend_;
  Resolver resolver_;
  std::map<SourceId, AudioSpatialConfig> source_spatial_;
  std::map<std::string, AudioBusState, std::less<>> buses_;
  std::map<std::string, BusFade, std::less<>> bus_fades_;
  std::map<std::string, AudioSnapshot, std::less<>> snapshots_;
  std::unique_ptr<SnapshotBlend> active_blend_;
  std::string active_snapshot_;
  std::map<std::string, float, std::less<>> parameters_;
  std::vector<AudioParameterMapping> mappings_;
  std::shared_ptr<bool> alive_ = std::make_shared<bool>(true);
};

}  // namespace Mercury

#endif  // MERCURY_AUDIO_AUDIO_SYSTEM_H
