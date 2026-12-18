// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#include "audio_system.h"

#include <algorithm>
#include <cmath>
#include <cstdlib>

#include "debugger/debugger.h"
#include "os/filesystem.h"
#include "serialization/mtext.h"

namespace Mercury {

// ------------------------------------------------ AudioParameterMapping ---

float AudioParameterMapping::Evaluate(float value) const {
  if (curve.empty()) return value;
  if (curve.size() == 1 || value <= curve.front().first) {
    return curve.front().second;
  }
  if (value >= curve.back().first) return curve.back().second;
  for (size_t i = 0; i + 1 < curve.size(); ++i) {
    const auto [x0, y0] = curve[i];
    const auto [x1, y1] = curve[i + 1];
    if (value >= x0 && value <= x1) {
      const float span = x1 - x0;
      const float t = span > 1e-6f ? (value - x0) / span : 0.0f;
      return y0 + (y1 - y0) * std::clamp(t, 0.0f, 1.0f);
    }
  }
  return curve.back().second;
}

// ------------------------------------------------- AudioBackendRegistry ---

AudioBackendRegistry::AudioBackendRegistry() {
  factories_["miniaudio"] = &CreateMiniaudioBackend;
  factories_["null"] = &CreateNullAudioBackend;
}

AudioBackendRegistry& AudioBackendRegistry::Instance() {
  static AudioBackendRegistry registry;
  return registry;
}

void AudioBackendRegistry::Register(std::string name, Factory factory) {
  if (name.empty() || !factory) return;
  factories_[std::move(name)] = std::move(factory);
}

void AudioBackendRegistry::SetPreferred(std::string name) {
  if (!name.empty()) preferred_ = std::move(name);
}

std::unique_ptr<IAudioBackend> AudioBackendRegistry::Create(
    std::string_view name) const {
  std::string chosen(name);
  if (chosen.empty()) {
    if (const char* env = std::getenv("MERCURY_AUDIO_BACKEND"); env && *env) {
      chosen = env;
    } else {
      chosen = preferred_;
    }
  }
  if (auto it = factories_.find(chosen); it != factories_.end()) {
    return it->second();
  }
  if (auto it = factories_.find("miniaudio"); it != factories_.end()) {
    return it->second();
  }
  return CreateNullAudioBackend();
}

std::vector<std::string> AudioBackendRegistry::AvailableBackends() const {
  std::vector<std::string> names;
  names.reserve(factories_.size());
  for (const auto& [k, _] : factories_) names.push_back(k);
  return names;
}

// ---------------------------------------------------------- AudioSystem ---

AudioSystem::AudioSystem() = default;

AudioSystem::AudioSystem(std::unique_ptr<IAudioBackend> backend)
    : backend_(std::move(backend)) {}

AudioSystem::~AudioSystem() {
  if (alive_) *alive_ = false;
}

bool AudioSystem::Initialize(Resolver resolver, bool no_device,
                             std::string_view backend_name) {
  resolver_ = std::move(resolver);
  if (!backend_) {
    backend_ = AudioBackendRegistry::Instance().Create(backend_name);
  }
  if (!backend_ || !backend_->Initialize(resolver_, no_device)) {
    backend_.reset();
    return false;
  }
  buses_.clear();
  EnsureBusRecord("Master", "");
  for (const char* b : {"Music", "SFX", "Ambience", "UI", "Voice"}) {
    EnsureBusRecord(b, "Master");
  }
  return true;
}

AudioSystem::SourceId AudioSystem::CreateSource() {
  if (!backend_) return 0;
  const SourceId id = backend_->CreateSource();
  source_spatial_[id] = AudioSpatialConfig{};
  return id;
}

void AudioSystem::DestroySource(SourceId id) {
  source_spatial_.erase(id);
  if (backend_) backend_->DestroySource(id);
}

void AudioSystem::SetClip(SourceId id, std::string_view res_path) {
  if (backend_) backend_->SetClip(id, res_path);
}

void AudioSystem::SetStream(SourceId id, bool stream) {
  if (backend_) backend_->SetStream(id, stream);
}

void AudioSystem::SetBus(SourceId id, std::string_view bus_name) {
  if (!backend_) return;
  const std::string target =
      bus_name.empty() ? "Master" : std::string(bus_name);
  if (!buses_.contains(target)) CreateBus(target, "Master");
  backend_->SetBus(id, target);
}

void AudioSystem::Play(SourceId id) {
  if (backend_) backend_->Play(id);
}

void AudioSystem::Stop(SourceId id) {
  if (backend_) backend_->Stop(id);
}

void AudioSystem::Pause(SourceId id) {
  if (backend_) backend_->Pause(id);
}

void AudioSystem::UnPause(SourceId id) {
  if (backend_) backend_->UnPause(id);
}

void AudioSystem::PlayOneShot(SourceId id, std::string_view res_path,
                              float volume_scale) {
  if (backend_) backend_->PlayOneShot(id, res_path, volume_scale);
}

bool AudioSystem::IsPlaying(SourceId id) const {
  return backend_ && backend_->IsPlaying(id);
}

float AudioSystem::GetTime(SourceId id) const {
  return backend_ ? backend_->GetTime(id) : 0.0f;
}

void AudioSystem::SetTime(SourceId id, float seconds) {
  if (backend_) backend_->SetTime(id, seconds);
}

void AudioSystem::SetVolume(SourceId id, float volume) {
  if (backend_) backend_->SetVolume(id, volume);
}

void AudioSystem::FadeVolume(SourceId id, float target_volume,
                             float duration_seconds) {
  if (backend_) backend_->FadeVolume(id, target_volume, duration_seconds);
}

void AudioSystem::Crossfade(SourceId from, SourceId to, float duration_seconds,
                            float target_volume) {
  if (!backend_) return;
  backend_->FadeVolume(from, 0.0f, duration_seconds);
  backend_->SetVolume(to, 0.0f);
  if (!backend_->IsPlaying(to)) backend_->Play(to);
  backend_->FadeVolume(to, target_volume, duration_seconds);
}

void AudioSystem::SetPitch(SourceId id, float pitch) {
  if (backend_) backend_->SetPitch(id, pitch);
}

void AudioSystem::SetLoop(SourceId id, bool loop) {
  if (backend_) backend_->SetLoop(id, loop);
}

void AudioSystem::SetMute(SourceId id, bool mute) {
  if (backend_) backend_->SetMute(id, mute);
}

void AudioSystem::SetSpatial(SourceId id, float spatial_blend,
                             float min_distance, float max_distance) {
  AudioSpatialConfig& cfg = source_spatial_[id];
  cfg.spatial_blend = spatial_blend;
  cfg.min_distance = min_distance;
  cfg.max_distance = max_distance;
  if (backend_) backend_->SetSpatialConfig(id, cfg);
}

void AudioSystem::SetSpatialConfig(SourceId id,
                                   const AudioSpatialConfig& config) {
  source_spatial_[id] = config;
  if (backend_) backend_->SetSpatialConfig(id, config);
}

void AudioSystem::SetPosition(SourceId id, glm::vec3 position) {
  if (backend_) backend_->SetPosition(id, position);
}

void AudioSystem::SetDirection(SourceId id, glm::vec3 direction) {
  if (backend_) backend_->SetDirection(id, direction);
}

void AudioSystem::SetVelocity(SourceId id, glm::vec3 velocity) {
  if (backend_) backend_->SetVelocity(id, velocity);
}

void AudioSystem::SetListener(glm::vec3 position, glm::vec3 forward,
                              glm::vec3 up, glm::vec3 velocity) {
  if (backend_) backend_->SetListener(position, forward, up, velocity);
}

void AudioSystem::SetListenerCone(float inner_deg, float outer_deg,
                                  float outer_gain) {
  if (backend_) backend_->SetListenerCone(inner_deg, outer_deg, outer_gain);
}

void AudioSystem::SetPaused(bool paused) {
  if (backend_) backend_->SetPaused(paused);
}

void AudioSystem::SetMasterVolume(float volume) {
  if (backend_) backend_->SetMasterVolume(volume);
}

// ----------------------------------------------------------------- Buses ---

AudioBusState& AudioSystem::EnsureBusRecord(std::string_view name,
                                            std::string_view parent) {
  const std::string key(name);
  auto it = buses_.find(key);
  if (it != buses_.end()) return it->second;
  AudioBusState state;
  state.name = key;
  state.parent = std::string(parent);
  auto [inserted, _] = buses_.emplace(key, std::move(state));
  return inserted->second;
}

void AudioSystem::PushBusToBackend(const AudioBusState& state) {
  if (backend_) backend_->ApplyBusState(state);
}

bool AudioSystem::CreateBus(std::string_view name, std::string_view parent) {
  if (name.empty()) return false;
  const std::string p = (name == "Master")
                            ? ""
                            : (parent.empty() ? "Master" : std::string(parent));
  if (!p.empty() && !buses_.contains(p)) CreateBus(p, "Master");
  auto& bus = EnsureBusRecord(name, p);
  if (backend_ && !backend_->CreateBus(bus.name, bus.parent)) return false;
  PushBusToBackend(bus);
  return true;
}

std::vector<std::string> AudioSystem::BusNames() const {
  std::vector<std::string> names;
  names.reserve(buses_.size());
  for (const auto& [k, _] : buses_) names.push_back(k);
  return names;
}

const AudioBusState* AudioSystem::GetBus(std::string_view name) const {
  auto it = buses_.find(name);
  return it != buses_.end() ? &it->second : nullptr;
}

void AudioSystem::SetBusVolume(std::string_view bus_name, float volume,
                               float fade_seconds) {
  if (bus_name.empty() || !std::isfinite(volume)) return;
  if (!buses_.contains(bus_name)) CreateBus(bus_name, "Master");
  AudioBusState& bus = EnsureBusRecord(bus_name);
  const float target = std::max(0.0f, volume);
  if (fade_seconds > 1e-4f) {
    bus_fades_[bus.name] = BusFade{bus.volume, target, 0.0f, fade_seconds};
  } else {
    bus_fades_.erase(bus.name);
    bus.volume = target;
    PushBusToBackend(bus);
  }
}

float AudioSystem::GetBusVolume(std::string_view bus_name) const {
  if (const auto* b = GetBus(bus_name)) return b->volume;
  return 1.0f;
}

void AudioSystem::SetBusPitch(std::string_view bus_name, float pitch) {
  if (bus_name.empty() || !std::isfinite(pitch)) return;
  if (!buses_.contains(bus_name)) CreateBus(bus_name, "Master");
  AudioBusState& bus = EnsureBusRecord(bus_name);
  bus.pitch = std::max(0.01f, pitch);
  PushBusToBackend(bus);
}

void AudioSystem::SetBusPan(std::string_view bus_name, float pan) {
  if (bus_name.empty() || !std::isfinite(pan)) return;
  if (!buses_.contains(bus_name)) CreateBus(bus_name, "Master");
  AudioBusState& bus = EnsureBusRecord(bus_name);
  bus.pan = std::clamp(pan, -1.0f, 1.0f);
  PushBusToBackend(bus);
}

void AudioSystem::SetBusMute(std::string_view bus_name, bool mute) {
  if (bus_name.empty()) return;
  if (!buses_.contains(bus_name)) CreateBus(bus_name, "Master");
  AudioBusState& bus = EnsureBusRecord(bus_name);
  bus.mute = mute;
  PushBusToBackend(bus);
}

void AudioSystem::SetBusPaused(std::string_view bus_name, bool paused) {
  if (bus_name.empty()) return;
  if (!buses_.contains(bus_name)) CreateBus(bus_name, "Master");
  AudioBusState& bus = EnsureBusRecord(bus_name);
  bus.paused = paused;
  PushBusToBackend(bus);
}

void AudioSystem::SetBusLowPass(std::string_view bus_name, float cutoff_hz) {
  if (bus_name.empty() || !std::isfinite(cutoff_hz)) return;
  if (!buses_.contains(bus_name)) CreateBus(bus_name, "Master");
  AudioBusState& bus = EnsureBusRecord(bus_name);
  bus.lowpass_hz = std::max(0.0f, cutoff_hz);
  PushBusToBackend(bus);
}

void AudioSystem::SetBusHighPass(std::string_view bus_name, float cutoff_hz) {
  if (bus_name.empty() || !std::isfinite(cutoff_hz)) return;
  if (!buses_.contains(bus_name)) CreateBus(bus_name, "Master");
  AudioBusState& bus = EnsureBusRecord(bus_name);
  bus.highpass_hz = std::max(0.0f, cutoff_hz);
  PushBusToBackend(bus);
}

void AudioSystem::SetBusReverb(std::string_view bus_name, float wet,
                               float room_size, float damping) {
  if (bus_name.empty() || !std::isfinite(wet)) return;
  if (!buses_.contains(bus_name)) CreateBus(bus_name, "Master");
  AudioBusState& bus = EnsureBusRecord(bus_name);
  bus.reverb_wet = std::clamp(wet, 0.0f, 1.0f);
  if (std::isfinite(room_size)) {
    bus.reverb_room_size = std::clamp(room_size, 0.0f, 1.0f);
  }
  if (std::isfinite(damping)) {
    bus.reverb_damping = std::clamp(damping, 0.0f, 1.0f);
  }
  PushBusToBackend(bus);
}

// ------------------------------------------------------------- Snapshots ---

void AudioSystem::DefineSnapshot(AudioSnapshot snapshot) {
  if (snapshot.name.empty()) return;
  snapshots_[snapshot.name] = std::move(snapshot);
}

bool AudioSystem::TransitionToSnapshot(std::string_view name,
                                       float duration_seconds) {
  auto it = snapshots_.find(name);
  if (it == snapshots_.end()) return false;
  active_snapshot_ = std::string(name);
  const AudioSnapshot& target = it->second;
  if (duration_seconds <= 1e-4f) {
    active_blend_.reset();
    for (const auto& [bus_name, bt] : target.buses) {
      if (bt.set_volume) bus_fades_.erase(bus_name);
      if (!buses_.contains(bus_name)) CreateBus(bus_name, "Master");
      AudioBusState& b = EnsureBusRecord(bus_name);
      if (bt.set_volume) b.volume = std::max(0.0f, bt.volume);
      if (bt.set_pitch) b.pitch = std::max(0.01f, bt.pitch);
      if (bt.set_lowpass_hz) b.lowpass_hz = std::max(0.0f, bt.lowpass_hz);
      if (bt.set_highpass_hz) b.highpass_hz = std::max(0.0f, bt.highpass_hz);
      if (bt.set_reverb_wet)
        b.reverb_wet = std::clamp(bt.reverb_wet, 0.0f, 1.0f);
      PushBusToBackend(b);
    }
    return true;
  }
  auto blend = std::make_unique<SnapshotBlend>();
  blend->target_name = active_snapshot_;
  blend->duration = duration_seconds;
  blend->target = target;
  for (const auto& [bus_name, bt] : target.buses) {
    if (bt.set_volume) bus_fades_.erase(bus_name);
    if (!buses_.contains(bus_name)) CreateBus(bus_name, "Master");
    blend->start_states[bus_name] = EnsureBusRecord(bus_name);
  }
  active_blend_ = std::move(blend);
  return true;
}

// ------------------------------------------------------------ Parameters ---

void AudioSystem::AddParameterMapping(AudioParameterMapping mapping) {
  if (mapping.parameter.empty() || mapping.bus.empty()) return;
  std::sort(mapping.curve.begin(), mapping.curve.end(),
            [](const auto& a, const auto& b) { return a.first < b.first; });
  mappings_.push_back(std::move(mapping));
}

void AudioSystem::SetParameter(std::string_view name, float value) {
  if (name.empty() || !std::isfinite(value)) return;
  parameters_[std::string(name)] = value;
  ApplyParameterMappings(name);
}

float AudioSystem::GetParameter(std::string_view name) const {
  auto it = parameters_.find(name);
  return it != parameters_.end() ? it->second : 0.0f;
}

void AudioSystem::ApplyParameterMappings(std::string_view parameter_name) {
  const float val = GetParameter(parameter_name);
  for (const auto& m : mappings_) {
    if (m.parameter != parameter_name) continue;
    const float out = m.Evaluate(val);
    switch (m.target) {
      case AudioParameterTarget::kBusVolume:
        SetBusVolume(m.bus, out);
        break;
      case AudioParameterTarget::kBusPitch:
        SetBusPitch(m.bus, out);
        break;
      case AudioParameterTarget::kBusLowPassHz:
        SetBusLowPass(m.bus, out);
        break;
      case AudioParameterTarget::kBusHighPassHz:
        SetBusHighPass(m.bus, out);
        break;
      case AudioParameterTarget::kBusReverbWet:
        SetBusReverb(m.bus, out);
        break;
    }
  }
}

// ----------------------------------------------------------- Mixer asset ---

bool AudioSystem::LoadMixerFromString(std::string_view text,
                                      std::string* error) {
  mtext::Document doc;
  mtext::ParseError perr;
  if (!mtext::Parse(text, doc, &perr)) {
    if (error) *error = perr.ToString();
    return false;
  }
  for (const auto& section : doc.sections) {
    if (section.tag == "bus") {
      const std::string name = mtext::GetStringKey(section, "name");
      if (name.empty()) continue;
      const std::string parent =
          mtext::GetStringKey(section, "parent", "Master");
      CreateBus(name, name == "Master" ? "" : parent);
      SetBusVolume(
          name, static_cast<float>(mtext::GetFloatKey(section, "volume", 1.0)));
      SetBusPitch(
          name, static_cast<float>(mtext::GetFloatKey(section, "pitch", 1.0)));
      SetBusPan(name,
                static_cast<float>(mtext::GetFloatKey(section, "pan", 0.0)));
      SetBusMute(name, mtext::GetBoolKey(section, "mute", false));
      SetBusLowPass(name, static_cast<float>(
                              mtext::GetFloatKey(section, "lowpass_hz", 0.0)));
      SetBusHighPass(name, static_cast<float>(mtext::GetFloatKey(
                               section, "highpass_hz", 0.0)));
      const float rwet =
          static_cast<float>(mtext::GetFloatKey(section, "reverb_wet", 0.0));
      if (rwet > 0.0f) {
        SetBusReverb(name, rwet,
                     static_cast<float>(
                         mtext::GetFloatKey(section, "reverb_room_size", 0.5)),
                     static_cast<float>(
                         mtext::GetFloatKey(section, "reverb_damping", 0.5)));
      }
    } else if (section.tag == "snapshot") {
      const std::string name = mtext::GetStringKey(section, "name");
      const std::string bus = mtext::GetStringKey(section, "bus");
      if (name.empty() || bus.empty()) continue;
      AudioSnapshot& snap = snapshots_[name];
      snap.name = name;
      AudioBusTarget& bt = snap.buses[bus];
      if (const auto* v = mtext::FindKey(section, "volume")) {
        if (auto f = v->ToFloat()) {
          bt.set_volume = true;
          bt.volume = static_cast<float>(*f);
        }
      }
      if (const auto* v = mtext::FindKey(section, "pitch")) {
        if (auto f = v->ToFloat()) {
          bt.set_pitch = true;
          bt.pitch = static_cast<float>(*f);
        }
      }
      if (const auto* v = mtext::FindKey(section, "lowpass_hz")) {
        if (auto f = v->ToFloat()) {
          bt.set_lowpass_hz = true;
          bt.lowpass_hz = static_cast<float>(*f);
        }
      }
      if (const auto* v = mtext::FindKey(section, "highpass_hz")) {
        if (auto f = v->ToFloat()) {
          bt.set_highpass_hz = true;
          bt.highpass_hz = static_cast<float>(*f);
        }
      }
      if (const auto* v = mtext::FindKey(section, "reverb_wet")) {
        if (auto f = v->ToFloat()) {
          bt.set_reverb_wet = true;
          bt.reverb_wet = static_cast<float>(*f);
        }
      }
    } else if (section.tag == "parameter") {
      AudioParameterMapping m;
      m.parameter = mtext::GetStringKey(section, "name");
      m.bus = mtext::GetStringKey(section, "bus", "Master");
      const std::string target =
          mtext::GetStringKey(section, "target", "volume");
      if (target == "pitch") {
        m.target = AudioParameterTarget::kBusPitch;
      } else if (target == "lowpass_hz") {
        m.target = AudioParameterTarget::kBusLowPassHz;
      } else if (target == "highpass_hz") {
        m.target = AudioParameterTarget::kBusHighPassHz;
      } else if (target == "reverb_wet") {
        m.target = AudioParameterTarget::kBusReverbWet;
      } else {
        m.target = AudioParameterTarget::kBusVolume;
      }
      if (const auto* pts = mtext::FindKey(section, "curve")) {
        if (const auto* arr = pts->Get<mtext::Array>()) {
          for (const auto& item : *arr) {
            if (const auto* pair = item.Get<mtext::Array>();
                pair && pair->size() >= 2) {
              const float x =
                  static_cast<float>((*pair)[0].ToFloat().value_or(0.0));
              const float y =
                  static_cast<float>((*pair)[1].ToFloat().value_or(0.0));
              m.curve.emplace_back(x, y);
            }
          }
        }
      }
      AddParameterMapping(std::move(m));
    }
  }
  return true;
}

bool AudioSystem::LoadMixer(std::string_view res_path, std::string* error) {
  if (res_path.empty()) return false;
  const std::string file =
      resolver_ ? resolver_(res_path) : std::string(res_path);
  auto text = os::ReadText(file);
  if (!text) {
    if (error) *error = "could not read audio mixer " + std::string(res_path);
    return false;
  }
  return LoadMixerFromString(*text, error);
}

// ---------------------------------------------------------------- Update ---

void AudioSystem::Update(float dt) {
  const float safe_dt = (std::isfinite(dt) && dt > 0.0f) ? dt : 0.0f;

  // Advance smooth per-bus volume fades.
  for (auto it = bus_fades_.begin(); it != bus_fades_.end();) {
    BusFade& f = it->second;
    f.elapsed += safe_dt;
    const float t = f.duration > 1e-6f
                        ? std::clamp(f.elapsed / f.duration, 0.0f, 1.0f)
                        : 1.0f;
    AudioBusState& b = EnsureBusRecord(it->first);
    b.volume = f.start_volume + (f.target_volume - f.start_volume) * t;
    PushBusToBackend(b);
    if (t >= 1.0f) {
      it = bus_fades_.erase(it);
    } else {
      ++it;
    }
  }

  // Advance active snapshot blend.
  if (active_blend_) {
    active_blend_->elapsed += safe_dt;
    const float t =
        active_blend_->duration > 1e-6f
            ? std::clamp(active_blend_->elapsed / active_blend_->duration, 0.0f,
                         1.0f)
            : 1.0f;
    for (const auto& [bus_name, bt] : active_blend_->target.buses) {
      AudioBusState& b = EnsureBusRecord(bus_name);
      const AudioBusState& s = active_blend_->start_states[bus_name];
      if (bt.set_volume) {
        b.volume = s.volume + (std::max(0.0f, bt.volume) - s.volume) * t;
      }
      if (bt.set_pitch) {
        b.pitch = s.pitch + (std::max(0.01f, bt.pitch) - s.pitch) * t;
      }
      if (bt.set_lowpass_hz) {
        const float start_lp = s.lowpass_hz > 0.0f ? s.lowpass_hz : 22000.0f;
        const float end_lp = bt.lowpass_hz > 0.0f ? bt.lowpass_hz : 22000.0f;
        const float val = start_lp + (end_lp - start_lp) * t;
        b.lowpass_hz = (t >= 1.0f && bt.lowpass_hz <= 0.0f) ? 0.0f : val;
      }
      if (bt.set_highpass_hz) {
        const float start_hp = s.highpass_hz;
        const float end_hp = bt.highpass_hz;
        b.highpass_hz = start_hp + (end_hp - start_hp) * t;
      }
      if (bt.set_reverb_wet) {
        b.reverb_wet =
            s.reverb_wet +
            (std::clamp(bt.reverb_wet, 0.0f, 1.0f) - s.reverb_wet) * t;
      }
      PushBusToBackend(b);
    }
    if (t >= 1.0f) active_blend_.reset();
  }

  if (backend_) backend_->Update(safe_dt);
}

float AudioSystem::GetClipLength(std::string_view res_path) {
  return backend_ ? backend_->GetClipLength(res_path) : 0.0f;
}

uint64_t AudioSystem::ReadPcmFrames(float* out_interleaved_stereo,
                                    uint64_t frame_count) {
  return backend_ ? backend_->ReadPcmFrames(out_interleaved_stereo, frame_count)
                  : 0;
}

AudioSystem::SourceId AudioSystem::CreatePcmStream(uint32_t sample_rate,
                                                   uint32_t channels,
                                                   PcmReadCallback callback,
                                                   std::string_view bus_name) {
  if (!backend_ || !callback) return 0;
  return backend_->CreatePcmStream(sample_rate, channels, std::move(callback),
                                   bus_name);
}

void AudioSystem::DestroyPcmStream(SourceId id) {
  if (backend_ && id != 0) backend_->DestroyPcmStream(id);
}

}  // namespace Mercury
