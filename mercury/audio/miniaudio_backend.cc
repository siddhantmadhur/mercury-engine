// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#include "miniaudio_backend.h"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstring>
#include <list>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include "debugger/debugger.h"
#include "miniaudio/miniaudio.h"
#include "miniaudio/extras/nodes/ma_reverb_node/ma_reverb_node.h"
#include "os/filesystem.h"

namespace Mercury {

namespace {

constexpr float kDegToRad = 3.14159265358979323846f / 180.0f;

// miniaudio's VFS over os::ReadBytes: works identically on loose files and
// mounted .mpack archives.
struct MemoryFile {
  std::vector<uint8_t> data;
  size_t cursor = 0;
};

struct Vfs {
  ma_vfs_callbacks callbacks;
};
static_assert(offsetof(Vfs, callbacks) == 0,
              "ma_vfs_callbacks must be the first member of Vfs");

ma_result VfsOpen(ma_vfs*, const char* path, ma_uint32 mode,
                  ma_vfs_file* file) {
  if (!path || !file) return MA_INVALID_ARGS;
  if (mode & MA_OPEN_MODE_WRITE) return MA_ACCESS_DENIED;
  auto bytes = os::ReadBytes(path);
  if (!bytes) return MA_DOES_NOT_EXIST;
  *file = new MemoryFile{std::move(*bytes), 0};
  return MA_SUCCESS;
}

ma_result VfsOpenW(ma_vfs*, const wchar_t*, ma_uint32, ma_vfs_file*) {
  return MA_NOT_IMPLEMENTED;
}

ma_result VfsClose(ma_vfs*, ma_vfs_file file) {
  delete static_cast<MemoryFile*>(file);
  return MA_SUCCESS;
}

ma_result VfsRead(ma_vfs*, ma_vfs_file file, void* dst, size_t bytes,
                  size_t* read) {
  if (!file || (bytes > 0 && !dst)) return MA_INVALID_ARGS;
  auto* memory = static_cast<MemoryFile*>(file);
  const size_t available = memory->cursor <= memory->data.size()
                               ? memory->data.size() - memory->cursor
                               : 0;
  const size_t count = std::min(bytes, available);
  if (count > 0) {
    std::memcpy(dst, memory->data.data() + memory->cursor, count);
  }
  memory->cursor += count;
  if (read) *read = count;
  return count == 0 && bytes > 0 ? MA_AT_END : MA_SUCCESS;
}

ma_result VfsWrite(ma_vfs*, ma_vfs_file, const void*, size_t, size_t*) {
  return MA_ACCESS_DENIED;
}

ma_result VfsSeek(ma_vfs*, ma_vfs_file file, ma_int64 offset,
                  ma_seek_origin origin) {
  if (!file) return MA_INVALID_ARGS;
  auto* memory = static_cast<MemoryFile*>(file);
  ma_int64 base = 0;
  if (origin == ma_seek_origin_current) {
    base = static_cast<ma_int64>(memory->cursor);
  } else if (origin == ma_seek_origin_end) {
    base = static_cast<ma_int64>(memory->data.size());
  }
  const ma_int64 size = static_cast<ma_int64>(memory->data.size());
  if (offset < -base || offset > size - base) {
    return MA_BAD_SEEK;
  }
  memory->cursor = static_cast<size_t>(base + offset);
  return MA_SUCCESS;
}

ma_result VfsTell(ma_vfs*, ma_vfs_file file, ma_int64* cursor) {
  if (!file || !cursor) return MA_INVALID_ARGS;
  *cursor = static_cast<ma_int64>(static_cast<MemoryFile*>(file)->cursor);
  return MA_SUCCESS;
}

ma_result VfsInfo(ma_vfs*, ma_vfs_file file, ma_file_info* info) {
  if (!file || !info) return MA_INVALID_ARGS;
  info->sizeInBytes = static_cast<MemoryFile*>(file)->data.size();
  return MA_SUCCESS;
}

ma_attenuation_model ToMaAttenuation(AudioAttenuationModel m) {
  switch (m) {
    case AudioAttenuationModel::kNone:
      return ma_attenuation_model_none;
    case AudioAttenuationModel::kInverse:
      return ma_attenuation_model_inverse;
    case AudioAttenuationModel::kLinear:
      return ma_attenuation_model_linear;
    case AudioAttenuationModel::kExponential:
      return ma_attenuation_model_exponential;
  }
  return ma_attenuation_model_inverse;
}

class MiniaudioBackend final : public IAudioBackend {
 public:
  MiniaudioBackend() = default;
  ~MiniaudioBackend() override { Shutdown(); }

  const char* Name() const override { return "miniaudio"; }

  bool Initialize(Resolver resolver, bool no_device) override {
    Shutdown();
    resolver_ = std::move(resolver);
    auto eng = std::make_unique<EngineState>();
    eng->vfs.callbacks = {VfsOpen,  VfsOpenW, VfsClose, VfsRead,
                          VfsWrite, VfsSeek,  VfsTell,  VfsInfo};

    ma_resource_manager_config rm_config = ma_resource_manager_config_init();
    rm_config.pVFS = &eng->vfs;
    rm_config.decodedFormat = ma_format_f32;
    rm_config.jobThreadCount = 0;
    rm_config.flags = MA_RESOURCE_MANAGER_FLAG_NO_THREADING;
    if (ma_resource_manager_init(&rm_config, &eng->resource_manager) !=
        MA_SUCCESS) {
      PDebug::warn(
          "Audio: could not create the resource manager; sound is off");
      return false;
    }
    eng->resource_manager_ready = true;

    ma_engine_config config = ma_engine_config_init();
    config.pResourceManager = &eng->resource_manager;
    // Always request an explicit stereo 48 kHz format: on headless Linux
    // systems with PipeWire/PulseAudio and no physical sink, leaving channels
    // or sampleRate at 0 lets miniaudio forward sinkInfo's 0 channels to
    // pa_channel_map_init_extend(), which aborts the process.
    config.channels = 2;
    config.sampleRate = 48000;
    if (no_device) {
      config.noDevice = MA_TRUE;
    }
    if (ma_engine_init(&config, &eng->engine) != MA_SUCCESS) {
      PDebug::warn("Audio: no playback device; sound is off");
      ma_resource_manager_uninit(&eng->resource_manager);
      return false;
    }
    ma_engine_listener_set_world_up(&eng->engine, 0, 0.0f, 1.0f, 0.0f);
    eng->sample_rate = ma_engine_get_sample_rate(&eng->engine);
    eng->channels = ma_engine_get_channels(&eng->engine);
    engine_ = std::move(eng);

    // Create default hierarchical mix buses.
    CreateBus("Master", "");
    for (const char* bus : {"Music", "SFX", "Ambience", "UI", "Voice"}) {
      CreateBus(bus, "Master");
    }
    return true;
  }

  bool IsAvailable() const override { return engine_ != nullptr; }

  AudioSourceId CreateSource() override {
    const AudioSourceId id = next_id_++;
    sources_[id] = std::make_unique<Source>();
    return id;
  }

  void DestroySource(AudioSourceId id) override {
    auto it = sources_.find(id);
    if (it == sources_.end()) return;
    sources_.erase(it);
  }

  void SetClip(AudioSourceId id, std::string_view res_path) override {
    auto it = sources_.find(id);
    if (it == sources_.end()) return;
    Source& source = *it->second;
    if (source.clip == res_path && source.main) return;
    source.main.reset();
    source.clip = std::string(res_path);
    if (auto sound = NewSound(res_path, source.stream, source.bus)) {
      Sound* raw = sound.get();
      source.main = std::move(sound);
      ma_sound_set_looping(&raw->sound, source.loop ? MA_TRUE : MA_FALSE);
      Apply(source, *raw);
      if (source.fading) {
        const float remaining =
            std::max(0.0f, source.fade_duration - source.fade_elapsed);
        const ma_uint64 ms = static_cast<ma_uint64>(remaining * 1000.0f);
        if (ms == 0) {
          source.fading = false;
          source.volume = source.fade_target;
          Apply(source, *raw);
        } else {
          ma_sound_set_fade_in_milliseconds(&raw->sound, CurrentVolume(source),
                                            source.fade_target, ms);
        }
      }
    }
  }

  void SetStream(AudioSourceId id, bool stream) override {
    auto it = sources_.find(id);
    if (it == sources_.end()) return;
    if (it->second->stream == stream) return;
    it->second->stream = stream;
    if (!it->second->clip.empty() && it->second->main) {
      const bool was_playing = ma_sound_is_playing(&it->second->main->sound);
      const std::string clip = it->second->clip;
      it->second->main.reset();
      SetClip(id, clip);
      if (was_playing) Play(id);
    }
  }

  void SetBus(AudioSourceId id, std::string_view bus_name) override {
    auto it = sources_.find(id);
    if (it == sources_.end()) return;
    const std::string target =
        bus_name.empty() ? "Master" : std::string(bus_name);
    if (it->second->bus == target) return;
    it->second->bus = target;
    BusNode* bus = FindBus(target);
    if (!bus) bus = FindBus("Master");
    if (bus) {
      if (it->second->main) {
        ma_node_attach_output_bus(&it->second->main->sound, 0, &bus->group, 0);
      }
      for (auto& shot : it->second->one_shots) {
        ma_node_attach_output_bus(&shot->sound, 0, &bus->group, 0);
      }
    }
  }

  void Play(AudioSourceId id) override {
    auto it = sources_.find(id);
    if (it == sources_.end() || !it->second->main) return;
    ma_sound& sound = it->second->main->sound;
    ma_sound_seek_to_pcm_frame(&sound, 0);
    ma_sound_start(&sound);
  }

  void Stop(AudioSourceId id) override {
    auto it = sources_.find(id);
    if (it == sources_.end()) return;
    if (it->second->main) {
      ma_sound_stop(&it->second->main->sound);
      ma_sound_seek_to_pcm_frame(&it->second->main->sound, 0);
    }
    for (auto& shot : it->second->one_shots) ma_sound_stop(&shot->sound);
  }

  void Pause(AudioSourceId id) override {
    auto it = sources_.find(id);
    if (it != sources_.end() && it->second->main) {
      ma_sound_stop(&it->second->main->sound);
    }
  }

  void UnPause(AudioSourceId id) override {
    auto it = sources_.find(id);
    if (it != sources_.end() && it->second->main) {
      ma_sound_start(&it->second->main->sound);
    }
  }

  void PlayOneShot(AudioSourceId id, std::string_view res_path,
                   float volume_scale) override {
    auto it = sources_.find(id);
    if (it == sources_.end()) return;
    Source& source = *it->second;
    auto owned = NewSound(res_path, false, source.bus);
    if (!owned) return;
    Sound* sound = owned.get();
    sound->volume_scale = std::max(0.0f, volume_scale);
    source.one_shots.push_back(std::move(owned));
    Apply(source, *sound);
    ma_sound_start(&sound->sound);
  }

  bool IsPlaying(AudioSourceId id) const override {
    auto it = sources_.find(id);
    if (it == sources_.end()) return false;
    const Source& source = *it->second;
    if (source.main && ma_sound_is_playing(&source.main->sound)) return true;
    for (const auto& shot : source.one_shots) {
      if (ma_sound_is_playing(&shot->sound) && !ma_sound_at_end(&shot->sound)) {
        return true;
      }
    }
    return false;
  }

  float GetTime(AudioSourceId id) const override {
    auto it = sources_.find(id);
    if (it == sources_.end() || !it->second->main) return 0.0f;
    float cursor = 0.0f;
    ma_sound_get_cursor_in_seconds(&it->second->main->sound, &cursor);
    return cursor;
  }

  void SetTime(AudioSourceId id, float seconds) override {
    auto it = sources_.find(id);
    if (it == sources_.end() || !it->second->main || !engine_) return;
    const float clamped = std::max(0.0f, seconds);
    const ma_uint64 frame =
        static_cast<ma_uint64>(clamped * engine_->sample_rate);
    ma_sound_seek_to_pcm_frame(&it->second->main->sound, frame);
  }

  void SetVolume(AudioSourceId id, float volume) override {
    auto it = sources_.find(id);
    if (it == sources_.end()) return;
    Source& source = *it->second;
    source.fading = false;
    source.volume = std::max(0.0f, volume);
    if (source.main) {
      ma_sound_set_fade_in_milliseconds(&source.main->sound, 1.0f, 1.0f, 0);
      Apply(source, *source.main);
    }
    for (auto& shot : source.one_shots) Apply(source, *shot);
  }

  void FadeVolume(AudioSourceId id, float target_volume,
                  float duration_seconds) override {
    auto it = sources_.find(id);
    if (it == sources_.end()) return;
    Source& source = *it->second;
    const float clamped = std::max(0.0f, target_volume);
    const float dur = std::max(0.0f, duration_seconds);
    const ma_uint64 ms = static_cast<ma_uint64>(dur * 1000.0f);
    const float start_vol = CurrentVolume(source);
    if (ms == 0) {
      source.fading = false;
      source.volume = clamped;
      if (source.main) {
        ma_sound_set_fade_in_milliseconds(&source.main->sound, 1.0f, 1.0f, 0);
        Apply(source, *source.main);
      }
      for (auto& shot : source.one_shots) Apply(source, *shot);
      return;
    }
    source.fading = true;
    source.fade_start = start_vol;
    source.fade_target = clamped;
    source.fade_duration = dur;
    source.fade_elapsed = 0.0f;
    if (source.main) {
      ma_sound_set_volume(&source.main->sound, source.mute ? 0.0f : 1.0f);
      ma_sound_set_fade_in_milliseconds(&source.main->sound, start_vol, clamped,
                                        ms);
    }
  }

  void SetPitch(AudioSourceId id, float pitch) override {
    auto it = sources_.find(id);
    if (it == sources_.end()) return;
    it->second->pitch = std::max(pitch, 0.01f);
    if (it->second->main) Apply(*it->second, *it->second->main);
    for (auto& shot : it->second->one_shots) {
      ma_sound_set_pitch(&shot->sound, it->second->pitch);
    }
  }

  void SetLoop(AudioSourceId id, bool loop) override {
    auto it = sources_.find(id);
    if (it == sources_.end()) return;
    it->second->loop = loop;
    if (it->second->main) {
      ma_sound_set_looping(&it->second->main->sound, loop ? MA_TRUE : MA_FALSE);
    }
  }

  void SetMute(AudioSourceId id, bool mute) override {
    auto it = sources_.find(id);
    if (it == sources_.end()) return;
    Source& source = *it->second;
    source.mute = mute;
    if (source.main) Apply(source, *source.main);
    for (auto& shot : source.one_shots) Apply(source, *shot);
  }

  void SetSpatialConfig(AudioSourceId id,
                        const AudioSpatialConfig& config) override {
    auto it = sources_.find(id);
    if (it == sources_.end()) return;
    Source& s = *it->second;
    s.spatial = config;
    s.spatial.spatial_blend = std::clamp(config.spatial_blend, 0.0f, 1.0f);
    s.spatial.min_distance = std::max(config.min_distance, 0.01f);
    s.spatial.max_distance =
        std::max(config.max_distance, s.spatial.min_distance);
    s.spatial.rolloff_factor = std::max(config.rolloff_factor, 0.0f);
    s.spatial.min_gain = std::clamp(config.min_gain, 0.0f, 1.0f);
    s.spatial.max_gain = std::clamp(config.max_gain, s.spatial.min_gain, 1.0f);
    s.spatial.pan = std::clamp(config.pan, -1.0f, 1.0f);
    s.spatial.cone_inner_angle =
        std::clamp(config.cone_inner_angle, 0.0f, 360.0f);
    s.spatial.cone_outer_angle =
        std::clamp(config.cone_outer_angle, s.spatial.cone_inner_angle, 360.0f);
    s.spatial.cone_outer_gain = std::clamp(config.cone_outer_gain, 0.0f, 1.0f);
    s.spatial.doppler_factor = std::max(config.doppler_factor, 0.0f);
    if (s.main) Apply(s, *s.main);
    for (auto& shot : s.one_shots) Apply(s, *shot);
  }

  void SetPosition(AudioSourceId id, glm::vec3 position) override {
    auto it = sources_.find(id);
    if (it == sources_.end()) return;
    Source& source = *it->second;
    source.position = position;
    if (source.spatial.spatial_blend <= 0.001f) return;
    if (source.main) {
      ma_sound_set_position(&source.main->sound, position.x, position.y,
                            position.z);
    }
    for (auto& shot : source.one_shots) {
      ma_sound_set_position(&shot->sound, position.x, position.y, position.z);
    }
  }

  void SetDirection(AudioSourceId id, glm::vec3 direction) override {
    auto it = sources_.find(id);
    if (it == sources_.end()) return;
    Source& source = *it->second;
    const float len = glm::length(direction);
    source.direction = len > 1e-5f ? (direction / len) : glm::vec3(0, 0, -1);
    if (source.spatial.spatial_blend <= 0.001f) return;
    if (source.main) {
      ma_sound_set_direction(&source.main->sound, source.direction.x,
                             source.direction.y, source.direction.z);
    }
    for (auto& shot : source.one_shots) {
      ma_sound_set_direction(&shot->sound, source.direction.x,
                             source.direction.y, source.direction.z);
    }
  }

  void SetVelocity(AudioSourceId id, glm::vec3 velocity) override {
    auto it = sources_.find(id);
    if (it == sources_.end()) return;
    Source& source = *it->second;
    source.velocity = velocity;
    if (source.spatial.spatial_blend <= 0.001f) return;
    if (source.main) {
      ma_sound_set_velocity(&source.main->sound, velocity.x, velocity.y,
                            velocity.z);
    }
    for (auto& shot : source.one_shots) {
      ma_sound_set_velocity(&shot->sound, velocity.x, velocity.y, velocity.z);
    }
  }

  void SetListener(glm::vec3 position, glm::vec3 forward, glm::vec3 up,
                   glm::vec3 velocity) override {
    if (!engine_) return;
    ma_engine_listener_set_position(&engine_->engine, 0, position.x, position.y,
                                    position.z);
    ma_engine_listener_set_direction(&engine_->engine, 0, forward.x, forward.y,
                                     forward.z);
    ma_engine_listener_set_world_up(&engine_->engine, 0, up.x, up.y, up.z);
    ma_engine_listener_set_velocity(&engine_->engine, 0, velocity.x, velocity.y,
                                    velocity.z);
  }

  void SetListenerCone(float inner_deg, float outer_deg,
                       float outer_gain) override {
    if (!engine_) return;
    const float inner = std::clamp(inner_deg, 0.0f, 360.0f);
    const float outer = std::clamp(outer_deg, inner, 360.0f);
    ma_engine_listener_set_cone(&engine_->engine, 0, inner * kDegToRad,
                                outer * kDegToRad,
                                std::clamp(outer_gain, 0.0f, 1.0f));
  }

  void SetPaused(bool paused) override {
    if (!engine_ || paused == paused_) return;
    paused_ = paused;
    if (paused) {
      ma_engine_stop(&engine_->engine);
    } else {
      ma_engine_start(&engine_->engine);
    }
  }

  void SetMasterVolume(float volume) override {
    if (engine_) ma_engine_set_volume(&engine_->engine, std::max(0.0f, volume));
  }

  bool CreateBus(std::string_view name, std::string_view parent) override {
    if (!engine_ || name.empty()) return false;
    const std::string key(name);
    if (buses_.contains(key)) return true;

    BusNode* parent_bus = nullptr;
    if (!parent.empty()) {
      parent_bus = FindBus(parent);
      if (!parent_bus) parent_bus = FindBus("Master");
    }
    auto bus = std::make_unique<BusNode>();
    bus->name = key;
    bus->parent = parent_bus ? parent_bus->name : std::string();

    ma_node_graph* graph = ma_engine_get_node_graph(&engine_->engine);
    ma_node* parent_node = parent_bus
                               ? static_cast<ma_node*>(&parent_bus->group)
                               : ma_node_graph_get_endpoint(graph);

    // Initialize LPF and HPF nodes in series between bus->group and
    // parent_node. Default cutoffs bypass cleanly (LPF at Nyquist, HPF at 0
    // Hz).
    const double nyquist =
        std::max(1000.0, static_cast<double>(engine_->sample_rate) * 0.49);
    ma_lpf_node_config lpf_cfg = ma_lpf_node_config_init(
        engine_->channels, engine_->sample_rate, nyquist, 2);
    if (ma_lpf_node_init(graph, &lpf_cfg, nullptr, &bus->lpf) != MA_SUCCESS) {
      return false;
    }
    bus->lpf_ready = true;

    ma_hpf_node_config hpf_cfg = ma_hpf_node_config_init(
        engine_->channels, engine_->sample_rate, 0.0, 2);
    if (ma_hpf_node_init(graph, &hpf_cfg, nullptr, &bus->hpf) != MA_SUCCESS) {
      ma_lpf_node_uninit(&bus->lpf, nullptr);
      return false;
    }
    bus->hpf_ready = true;

    // Group -> LPF -> HPF -> (optional lazy Reverb) -> parent
    if (ma_sound_group_init(&engine_->engine, MA_SOUND_FLAG_NO_SPATIALIZATION,
                            nullptr, &bus->group) != MA_SUCCESS) {
      ma_hpf_node_uninit(&bus->hpf, nullptr);
      ma_lpf_node_uninit(&bus->lpf, nullptr);
      return false;
    }
    bus->group_ready = true;
    bus->parent_node = parent_node;

    ma_node_attach_output_bus(&bus->group, 0, &bus->lpf, 0);
    ma_node_attach_output_bus(&bus->lpf, 0, &bus->hpf, 0);
    ma_node_attach_output_bus(&bus->hpf, 0, parent_node, 0);

    bus_order_.push_back(key);
    buses_[key] = std::move(bus);
    return true;
  }

  void ApplyBusState(const AudioBusState& state) override {
    if (!engine_) return;
    BusNode* bus = FindBus(state.name);
    if (!bus) {
      if (!CreateBus(state.name, state.parent)) return;
      bus = FindBus(state.name);
      if (!bus) return;
    }
    ma_sound_group_set_volume(&bus->group,
                              state.mute ? 0.0f : std::max(0.0f, state.volume));
    ma_sound_group_set_pitch(&bus->group, std::max(0.01f, state.pitch));
    ma_sound_group_set_pan(&bus->group, std::clamp(state.pan, -1.0f, 1.0f));
    if (state.paused) {
      ma_sound_group_stop(&bus->group);
    } else {
      ma_sound_group_start(&bus->group);
    }

    const double nyquist =
        std::max(1000.0, static_cast<double>(engine_->sample_rate) * 0.49);
    const double lpf_hz =
        state.lowpass_hz > 0.0f
            ? std::clamp(static_cast<double>(state.lowpass_hz), 20.0, nyquist)
            : nyquist;
    if (std::abs(lpf_hz - bus->last_lpf_hz) > 0.5) {
      ma_lpf_config cfg = ma_lpf_config_init(ma_format_f32, engine_->channels,
                                             engine_->sample_rate, lpf_hz, 2);
      ma_lpf_node_reinit(&cfg, &bus->lpf);
      bus->last_lpf_hz = lpf_hz;
    }
    const double hpf_hz =
        state.highpass_hz > 0.0f
            ? std::clamp(static_cast<double>(state.highpass_hz), 10.0, nyquist)
            : 0.0;
    if (std::abs(hpf_hz - bus->last_hpf_hz) > 0.5) {
      ma_hpf_config cfg = ma_hpf_config_init(ma_format_f32, engine_->channels,
                                             engine_->sample_rate, hpf_hz, 2);
      ma_hpf_node_reinit(&cfg, &bus->hpf);
      bus->last_hpf_hz = hpf_hz;
    }

    // Lazily attach miniaudio's verblib reverb node only when wet > 0 so
    // unused buses pay zero reverb memory/CPU overhead.
    if (state.reverb_wet > 1e-4f) {
      if (!bus->reverb_ready) {
        ma_node_graph* graph = ma_engine_get_node_graph(&engine_->engine);
        ma_reverb_node_config rcfg =
            ma_reverb_node_config_init(engine_->channels, engine_->sample_rate);
        if (ma_reverb_node_init(graph, &rcfg, nullptr, &bus->reverb) ==
            MA_SUCCESS) {
          bus->reverb_ready = true;
          ma_node_attach_output_bus(&bus->hpf, 0, &bus->reverb, 0);
          ma_node_attach_output_bus(&bus->reverb, 0, bus->parent_node, 0);
        }
      }
      if (bus->reverb_ready) {
        const float wet = std::clamp(state.reverb_wet, 0.0f, 1.0f);
        verblib_set_wet(&bus->reverb.reverb, wet);
        verblib_set_dry(&bus->reverb.reverb, 1.0f - wet * 0.5f);
        verblib_set_room_size(&bus->reverb.reverb,
                              std::clamp(state.reverb_room_size, 0.0f, 1.0f));
        verblib_set_damping(&bus->reverb.reverb,
                            std::clamp(state.reverb_damping, 0.0f, 1.0f));
      }
    } else if (bus->reverb_ready) {
      verblib_set_wet(&bus->reverb.reverb, 0.0f);
      verblib_set_dry(&bus->reverb.reverb, 1.0f);
    }
  }

  void Update(float dt) override {
    const float safe_dt = (std::isfinite(dt) && dt > 0.0f) ? dt : 0.0f;
    for (auto& [id, source] : sources_) {
      if (source->fading && safe_dt > 0.0f) {
        source->fade_elapsed += safe_dt;
        if (source->fade_elapsed >= source->fade_duration) {
          source->fading = false;
          source->volume = source->fade_target;
          if (source->main) {
            ma_sound_set_fade_in_milliseconds(&source->main->sound, 1.0f, 1.0f,
                                              0);
            Apply(*source, *source->main);
          }
          for (auto& shot : source->one_shots) Apply(*source, *shot);
        }
      }
      for (auto it = source->one_shots.begin();
           it != source->one_shots.end();) {
        if (ma_sound_at_end(&(*it)->sound) ||
            !ma_sound_is_playing(&(*it)->sound)) {
          it = source->one_shots.erase(it);
        } else {
          ++it;
        }
      }
    }
  }

  float GetClipLength(std::string_view res_path) override {
    auto sound = NewSound(res_path, false, "Master");
    if (!sound) return 0.0f;
    float length = 0.0f;
    ma_sound_get_length_in_seconds(&sound->sound, &length);
    return length;
  }

  uint64_t ReadPcmFrames(float* out, uint64_t frame_count) override {
    if (!engine_ || !out || frame_count == 0) return 0;
    ma_uint64 read = 0;
    if (ma_engine_read_pcm_frames(&engine_->engine, out, frame_count, &read) !=
        MA_SUCCESS) {
      return 0;
    }
    return read;
  }

  AudioSourceId CreatePcmStream(uint32_t sample_rate, uint32_t channels,
                                PcmReadCallback callback,
                                std::string_view bus_name) override {
    if (!engine_ || !callback || sample_rate == 0 || channels == 0) return 0;
    auto stream = std::make_unique<PcmStream>();
    stream->sample_rate = sample_rate;
    stream->channels = channels;
    stream->callback = std::move(callback);

    static ma_data_source_vtable kVtable = {
        &PcmStreamRead,
        &PcmStreamSeek,
        &PcmStreamGetFormat,
        &PcmStreamGetCursor,
        &PcmStreamGetLength,
        nullptr,
        0,
    };
    ma_data_source_config ds_cfg = ma_data_source_config_init();
    ds_cfg.vtable = &kVtable;
    if (ma_data_source_init(&ds_cfg, &stream->ds) != MA_SUCCESS) {
      return 0;
    }
    stream->ds_ready = true;

    BusNode* bus = FindBus(bus_name);
    if (!bus) bus = FindBus("Master");
    ma_sound_group* group = bus ? &bus->group : nullptr;
    if (ma_sound_init_from_data_source(&engine_->engine, &stream->ds, 0, group,
                                       &stream->sound) != MA_SUCCESS) {
      ma_data_source_uninit(&stream->ds);
      return 0;
    }
    stream->sound_ready = true;
    ma_sound_set_spatialization_enabled(&stream->sound, MA_FALSE);
    ma_sound_start(&stream->sound);

    const AudioSourceId id = next_id_++;
    pcm_streams_[id] = std::move(stream);
    return id;
  }

  void DestroyPcmStream(AudioSourceId id) override {
    auto it = pcm_streams_.find(id);
    if (it == pcm_streams_.end()) return;
    auto& s = *it->second;
    if (s.sound_ready) {
      ma_sound_stop(&s.sound);
      ma_sound_uninit(&s.sound);
    }
    {
      std::lock_guard<std::mutex> lock(s.mutex);
      s.callback = nullptr;
    }
    if (s.ds_ready) ma_data_source_uninit(&s.ds);
    pcm_streams_.erase(it);
  }

 private:
  struct PcmStream {
    ma_data_source_base ds;
    ma_sound sound;
    uint32_t sample_rate = 48000;
    uint32_t channels = 2;
    std::mutex mutex;
    PcmReadCallback callback;
    bool ds_ready = false;
    bool sound_ready = false;
  };

  static ma_result PcmStreamRead(ma_data_source* base, void* frames_out,
                                 ma_uint64 frame_count,
                                 ma_uint64* frames_read) {
    auto* stream = reinterpret_cast<PcmStream*>(base);
    auto* out = static_cast<float*>(frames_out);
    const size_t total_samples =
        static_cast<size_t>(frame_count) * stream->channels;
    std::memset(out, 0, total_samples * sizeof(float));
    {
      std::lock_guard<std::mutex> lock(stream->mutex);
      if (stream->callback) {
        stream->callback(out, static_cast<uint32_t>(frame_count),
                         stream->channels);
      }
    }
    if (frames_read) *frames_read = frame_count;
    return MA_SUCCESS;
  }

  static ma_result PcmStreamSeek(ma_data_source*, ma_uint64) {
    return MA_SUCCESS;
  }

  static ma_result PcmStreamGetFormat(ma_data_source* base, ma_format* format,
                                      ma_uint32* channels,
                                      ma_uint32* sample_rate,
                                      ma_channel* channel_map,
                                      size_t channel_map_cap) {
    auto* stream = reinterpret_cast<PcmStream*>(base);
    if (format) *format = ma_format_f32;
    if (channels) *channels = stream->channels;
    if (sample_rate) *sample_rate = stream->sample_rate;
    if (channel_map) {
      ma_channel_map_init_standard(ma_standard_channel_map_default, channel_map,
                                   channel_map_cap, stream->channels);
    }
    return MA_SUCCESS;
  }

  static ma_result PcmStreamGetCursor(ma_data_source*, ma_uint64* cursor) {
    if (cursor) *cursor = 0;
    return MA_SUCCESS;
  }

  static ma_result PcmStreamGetLength(ma_data_source*, ma_uint64* length) {
    if (length) *length = 0;
    return MA_NOT_IMPLEMENTED;
  }
  struct EngineState {
    Vfs vfs;
    ma_resource_manager resource_manager;
    ma_engine engine;
    bool resource_manager_ready = false;
    ma_uint32 sample_rate = 48000;
    ma_uint32 channels = 2;
  };

  struct BusNode {
    std::string name;
    std::string parent;
    ma_sound_group group;
    ma_lpf_node lpf;
    ma_hpf_node hpf;
    ma_reverb_node reverb;
    ma_node* parent_node = nullptr;
    bool group_ready = false;
    bool lpf_ready = false;
    bool hpf_ready = false;
    bool reverb_ready = false;
    double last_lpf_hz = -1.0;
    double last_hpf_hz = -1.0;
  };

  struct Sound {
    ma_sound sound{};
    float volume_scale = 1.0f;
    bool initialized = false;
    ~Sound() {
      if (initialized) {
        ma_sound_uninit(&sound);
        initialized = false;
      }
    }
  };

  struct Source {
    std::string clip;
    std::string bus = "Master";
    bool stream = false;
    std::unique_ptr<Sound> main;
    std::list<std::unique_ptr<Sound>> one_shots;
    float volume = 1.0f;
    bool fading = false;
    float fade_start = 1.0f;
    float fade_target = 1.0f;
    float fade_duration = 0.0f;
    float fade_elapsed = 0.0f;
    float pitch = 1.0f;
    bool loop = false;
    bool mute = false;
    AudioSpatialConfig spatial;
    glm::vec3 position{0.0f};
    glm::vec3 direction{0.0f, 0.0f, -1.0f};
    glm::vec3 velocity{0.0f};
  };

  static float CurrentVolume(const Source& source) {
    if (!source.fading) return source.volume;
    if (source.fade_duration <= 1e-6f) return source.fade_target;
    const float t =
        std::clamp(source.fade_elapsed / source.fade_duration, 0.0f, 1.0f);
    return source.fade_start + (source.fade_target - source.fade_start) * t;
  }

  void Shutdown() {
    for (auto& [id, stream] : pcm_streams_) {
      if (stream->sound_ready) {
        ma_sound_stop(&stream->sound);
        ma_sound_uninit(&stream->sound);
      }
      if (stream->ds_ready) ma_data_source_uninit(&stream->ds);
    }
    pcm_streams_.clear();
    sources_.clear();
    // Uninit child buses before parents.
    for (auto it = bus_order_.rbegin(); it != bus_order_.rend(); ++it) {
      auto bit = buses_.find(*it);
      if (bit == buses_.end()) continue;
      auto& b = *bit->second;
      if (b.group_ready) ma_sound_group_uninit(&b.group);
      if (b.lpf_ready) ma_lpf_node_uninit(&b.lpf, nullptr);
      if (b.hpf_ready) ma_hpf_node_uninit(&b.hpf, nullptr);
      if (b.reverb_ready) ma_reverb_node_uninit(&b.reverb, nullptr);
    }
    buses_.clear();
    bus_order_.clear();
    if (engine_) {
      ma_engine_uninit(&engine_->engine);
      if (engine_->resource_manager_ready) {
        ma_resource_manager_uninit(&engine_->resource_manager);
      }
      engine_.reset();
    }
  }

  BusNode* FindBus(std::string_view name) {
    auto it = buses_.find(name);
    return it != buses_.end() ? it->second.get() : nullptr;
  }

  std::unique_ptr<Sound> NewSound(std::string_view res_path, bool stream,
                                  std::string_view bus_name) {
    if (!engine_ || res_path.empty()) return nullptr;
    const std::string file =
        resolver_ ? resolver_(res_path) : std::string(res_path);
    // Guard against upstream miniaudio.h:70918-70926 heap-use-after-free when
    // ma_resource_manager_data_buffer_node_acquire fails to open a missing
    // file (it frees pDataBufferNode before reading
    // isDataOwnedByResourceManager).
    if (!os::Exists(file)) {
      PDebug::warn("Audio: could not load {} (file not found)", res_path);
      return nullptr;
    }
    auto sound = std::make_unique<Sound>();
    // The resource manager runs with MA_RESOURCE_MANAGER_FLAG_NO_THREADING
    // (jobThreadCount=0), so MA_SOUND_FLAG_STREAM ring buffers cannot be
    // refilled asynchronously and stall after ~2s. Always decode cleanly so
    // long tracks and looping BGM play to completion and loop reliably.
    (void)stream;
    const ma_uint32 flags = MA_SOUND_FLAG_DECODE;
    BusNode* bus = FindBus(bus_name);
    if (!bus) bus = FindBus("Master");
    ma_sound_group* group = bus ? &bus->group : nullptr;
    if (ma_sound_init_from_file(&engine_->engine, file.c_str(), flags, group,
                                nullptr, &sound->sound) != MA_SUCCESS) {
      PDebug::warn("Audio: could not load {}", res_path);
      return nullptr;
    }
    sound->initialized = true;
    return sound;
  }

  void Apply(Source& source, Sound& sound) const {
    const bool is_main = (&sound == source.main.get());
    if (is_main && source.fading) {
      ma_sound_set_volume(&sound.sound, source.mute ? 0.0f : 1.0f);
    } else {
      ma_sound_set_volume(
          &sound.sound,
          source.mute ? 0.0f : CurrentVolume(source) * sound.volume_scale);
    }
    ma_sound_set_pitch(&sound.sound, std::max(source.pitch, 0.01f));
    const float blend = std::clamp(source.spatial.spatial_blend, 0.0f, 1.0f);
    const bool spatial = blend > 0.001f;
    ma_sound_set_spatialization_enabled(&sound.sound,
                                        spatial ? MA_TRUE : MA_FALSE);
    if (spatial) {
      ma_sound_set_attenuation_model(
          &sound.sound, ToMaAttenuation(source.spatial.attenuation));
      ma_sound_set_min_distance(&sound.sound, source.spatial.min_distance);
      ma_sound_set_max_distance(&sound.sound, source.spatial.max_distance);
      // Scale rolloff, directional attenuation, and floor gain continuously
      // with spatial_blend so values between 0 and 1 smoothly mix 2D and 3D.
      ma_sound_set_rolloff(&sound.sound, source.spatial.rolloff_factor * blend);
      ma_sound_set_directional_attenuation_factor(&sound.sound, blend);
      const float effective_min_gain =
          std::max(source.spatial.min_gain, 1.0f - blend);
      ma_sound_set_min_gain(&sound.sound, effective_min_gain);
      ma_sound_set_max_gain(
          &sound.sound, std::max(effective_min_gain, source.spatial.max_gain));
      ma_sound_set_cone(&sound.sound,
                        source.spatial.cone_inner_angle * kDegToRad,
                        source.spatial.cone_outer_angle * kDegToRad,
                        source.spatial.cone_outer_gain);
      ma_sound_set_doppler_factor(&sound.sound,
                                  source.spatial.doppler_factor * blend);
      ma_sound_set_position(&sound.sound, source.position.x, source.position.y,
                            source.position.z);
      ma_sound_set_direction(&sound.sound, source.direction.x,
                             source.direction.y, source.direction.z);
      ma_sound_set_velocity(&sound.sound, source.velocity.x, source.velocity.y,
                            source.velocity.z);
    } else {
      ma_sound_set_pan(&sound.sound, source.spatial.pan);
    }
  }

  std::unique_ptr<EngineState> engine_;
  Resolver resolver_;
  std::map<std::string, std::unique_ptr<BusNode>, std::less<>> buses_;
  std::vector<std::string> bus_order_;
  std::map<AudioSourceId, std::unique_ptr<Source>> sources_;
  std::map<AudioSourceId, std::unique_ptr<PcmStream>> pcm_streams_;
  AudioSourceId next_id_ = 1;
  bool paused_ = false;
};

class NullAudioBackend final : public IAudioBackend {
 public:
  const char* Name() const override { return "null"; }
  bool Initialize(Resolver, bool) override {
    available_ = true;
    return true;
  }
  bool IsAvailable() const override { return available_; }
  AudioSourceId CreateSource() override { return next_id_++; }
  void DestroySource(AudioSourceId) override {}
  void SetClip(AudioSourceId, std::string_view) override {}
  void SetStream(AudioSourceId, bool) override {}
  void SetBus(AudioSourceId, std::string_view) override {}
  void Play(AudioSourceId) override {}
  void Stop(AudioSourceId) override {}
  void Pause(AudioSourceId) override {}
  void UnPause(AudioSourceId) override {}
  void PlayOneShot(AudioSourceId, std::string_view, float) override {}
  bool IsPlaying(AudioSourceId) const override { return false; }
  float GetTime(AudioSourceId) const override { return 0.0f; }
  void SetTime(AudioSourceId, float) override {}
  void SetVolume(AudioSourceId, float) override {}
  void FadeVolume(AudioSourceId, float, float) override {}
  void SetPitch(AudioSourceId, float) override {}
  void SetLoop(AudioSourceId, bool) override {}
  void SetMute(AudioSourceId, bool) override {}
  void SetSpatialConfig(AudioSourceId, const AudioSpatialConfig&) override {}
  void SetPosition(AudioSourceId, glm::vec3) override {}
  void SetDirection(AudioSourceId, glm::vec3) override {}
  void SetVelocity(AudioSourceId, glm::vec3) override {}
  void SetListener(glm::vec3, glm::vec3, glm::vec3, glm::vec3) override {}
  void SetListenerCone(float, float, float) override {}
  void SetPaused(bool) override {}
  void SetMasterVolume(float) override {}
  bool CreateBus(std::string_view, std::string_view) override { return true; }
  void ApplyBusState(const AudioBusState&) override {}
  void Update(float) override {}
  float GetClipLength(std::string_view) override { return 0.0f; }

 private:
  bool available_ = false;
  AudioSourceId next_id_ = 1;
};

}  // namespace

std::unique_ptr<IAudioBackend> CreateMiniaudioBackend() {
  return std::make_unique<MiniaudioBackend>();
}

std::unique_ptr<IAudioBackend> CreateNullAudioBackend() {
  return std::make_unique<NullAudioBackend>();
}

}  // namespace Mercury
