// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

// Deterministic headless PCM tests for Mercury's 3D spatial & dynamic mixing
// AudioSystem (using miniaudio's no_device offline mixer).

#include <gtest/gtest.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

#include "audio/audio_system.h"
#include "serialization/mtext.h"
#include "test_paths.h"

using namespace Mercury;
namespace fs = std::filesystem;

namespace {

constexpr double kPi = 3.14159265358979323846;

// Writes a mono 16-bit PCM WAV file containing a pure sine wave at `freq_hz`.
fs::path WriteSineWav(const fs::path& path, double freq_hz,
                      double duration_sec = 0.5, uint32_t sample_rate = 48000) {
  std::error_code ec;
  fs::create_directories(path.parent_path(), ec);
  const uint32_t num_samples =
      static_cast<uint32_t>(sample_rate * duration_sec);
  const uint32_t data_bytes = num_samples * 2;
  const uint32_t chunk_size = 36 + data_bytes;

  std::ofstream out(path, std::ios::binary);
  auto u32 = [&](uint32_t v) {
    out.write(reinterpret_cast<const char*>(&v), 4);
  };
  auto u16 = [&](uint16_t v) {
    out.write(reinterpret_cast<const char*>(&v), 2);
  };
  out.write("RIFF", 4);
  u32(chunk_size);
  out.write("WAVE", 4);
  out.write("fmt ", 4);
  u32(16);  // PCM header size
  u16(1);   // PCM
  u16(1);   // mono
  u32(sample_rate);
  u32(sample_rate * 2);
  u16(2);   // block align
  u16(16);  // bits per sample
  out.write("data", 4);
  u32(data_bytes);
  for (uint32_t i = 0; i < num_samples; ++i) {
    const double t = static_cast<double>(i) / sample_rate;
    const double s = std::sin(2.0 * kPi * freq_hz * t) * 0.8;
    const int16_t sample = static_cast<int16_t>(std::lround(s * 32767.0));
    out.write(reinterpret_cast<const char*>(&sample), 2);
  }
  return path;
}

float MeasureRms(AudioSystem& audio, uint64_t frames = 4096) {
  std::vector<float> buf(static_cast<size_t>(frames) * 2, 0.0f);
  const uint64_t got = audio.ReadPcmFrames(buf.data(), frames);
  if (got == 0) return 0.0f;
  double sum = 0.0;
  for (size_t i = 0; i < static_cast<size_t>(got) * 2; ++i) {
    sum += static_cast<double>(buf[i]) * buf[i];
  }
  return static_cast<float>(std::sqrt(sum / (static_cast<double>(got) * 2)));
}

}  // namespace

TEST(AudioSystemTest, DistanceAttenuationAndDirectionalConeReduceEnergy) {
  const fs::path dir = Mercury::test::CacheDir() / "audio_spatial_test";
  const fs::path wav = WriteSineWav(dir / "tone440.wav", 440.0, 2.0);

  AudioSystem audio;
  ASSERT_TRUE(audio.Initialize([&](std::string_view) { return wav.string(); },
                               /*no_device=*/true));
  EXPECT_STREQ(audio.BackendName(), "miniaudio");

  audio.SetListener({0, 0, 0}, {0, 0, -1}, {0, 1, 0});
  const auto src = audio.CreateSource();
  AudioSpatialConfig cfg;
  cfg.spatial_blend = 1.0f;
  cfg.attenuation = AudioAttenuationModel::kLinear;
  cfg.min_distance = 1.0f;
  cfg.max_distance = 20.0f;
  cfg.cone_inner_angle = 60.0f;
  cfg.cone_outer_angle = 120.0f;
  cfg.cone_outer_gain = 0.1f;
  audio.SetSpatialConfig(src, cfg);
  audio.SetClip(src, "res://tone440.wav");
  audio.SetLoop(src, true);

  // Near listener, pointing straight toward listener (+Z from (0,0,-2)).
  audio.SetPosition(src, {0, 0, -2.0f});
  audio.SetDirection(src, {0, 0, 1.0f});
  audio.Play(src);
  (void)MeasureRms(audio, 1024);  // settle
  const float rms_near_front = MeasureRms(audio, 4096);
  EXPECT_GT(rms_near_front, 0.2f);

  // Same distance, but pointing directly AWAY from listener (outside outer
  // cone).
  audio.SetDirection(src, {0, 0, -1.0f});
  (void)MeasureRms(audio, 1024);
  const float rms_near_back = MeasureRms(audio, 4096);
  EXPECT_LT(rms_near_back, rms_near_front * 0.4f);

  // Far away (near max_distance), pointing toward listener.
  audio.SetDirection(src, {0, 0, 1.0f});
  audio.SetPosition(src, {0, 0, -18.0f});
  (void)MeasureRms(audio, 1024);
  const float rms_far = MeasureRms(audio, 4096);
  EXPECT_LT(rms_far, rms_near_front * 0.3f);

  // Continuous spatial_blend = 0.5 raises the floor gain compared to 1.0 at
  // far.
  cfg.spatial_blend = 0.5f;
  audio.SetSpatialConfig(src, cfg);
  (void)MeasureRms(audio, 1024);
  const float rms_half_blend = MeasureRms(audio, 4096);
  EXPECT_GT(rms_half_blend, rms_far * 1.5f);

  audio.DestroySource(src);
}

TEST(AudioSystemTest, HierarchicalBusesAndLowPassFilterWorkInRealTime) {
  const fs::path dir = Mercury::test::CacheDir() / "audio_bus_dsp_test";
  const fs::path high_wav = WriteSineWav(dir / "tone8000.wav", 8000.0, 2.0);

  AudioSystem audio;
  ASSERT_TRUE(audio.Initialize(
      [&](std::string_view) { return high_wav.string(); }, /*no_device=*/true));

  const auto src = audio.CreateSource();
  audio.SetBus(src, "Music");
  audio.SetClip(src, "res://tone8000.wav");
  audio.SetLoop(src, true);
  audio.Play(src);
  (void)MeasureRms(audio, 1024);
  const float rms_open = MeasureRms(audio, 4096);
  EXPECT_GT(rms_open, 0.3f);

  // Apply 400 Hz low-pass filter on Music bus -> 8000 Hz tone drops sharply.
  audio.SetBusLowPass("Music", 400.0f);
  (void)MeasureRms(audio, 2048);
  const float rms_lpf = MeasureRms(audio, 4096);
  EXPECT_LT(rms_lpf, rms_open * 0.15f);

  // Clear LPF, mute parent Master bus -> child Music bus goes silent.
  audio.SetBusLowPass("Music", 0.0f);
  audio.SetBusMute("Master", true);
  (void)MeasureRms(audio, 1024);
  const float rms_muted = MeasureRms(audio, 4096);
  EXPECT_LT(rms_muted, 1e-4f);

  audio.DestroySource(src);
}

TEST(AudioSystemTest, MixerSnapshotsAndRuntimeParametersInterpolateSmoothly) {
  AudioSystem audio;
  ASSERT_TRUE(audio.Initialize({}, /*no_device=*/true));

  mtext::Document doc;
  auto& hdr = doc.Add("maudio");
  hdr.attributes.Set("format", 2);

  auto& bus = doc.Add("bus");
  bus.attributes.Set("name", "CombatMusic");
  bus.attributes.Set("parent", "Music");
  bus.properties.Set("volume", 0.2);

  auto& snap = doc.Add("snapshot");
  snap.attributes.Set("name", "Underwater");
  snap.attributes.Set("bus", "SFX");
  snap.properties.Set("volume", 0.4);
  snap.properties.Set("lowpass_hz", 600.0);

  auto& param = doc.Add("parameter");
  param.attributes.Set("name", "CombatIntensity");
  param.attributes.Set("bus", "CombatMusic");
  param.attributes.Set("target", "volume");
  param.properties.Set(
      "curve", mtext::Array{mtext::Variant(mtext::Array{mtext::Variant(0.0),
                                                        mtext::Variant(0.1)}),
                            mtext::Variant(mtext::Array{mtext::Variant(1.0),
                                                        mtext::Variant(0.9)})});

  std::string error;
  ASSERT_TRUE(audio.LoadMixerFromDocument(doc, &error)) << error;

  // RTPC parameter mapping
  audio.SetParameter("CombatIntensity", 0.5f);
  EXPECT_NEAR(audio.GetBusVolume("CombatMusic"), 0.5f, 1e-3f);
  audio.SetParameter("CombatIntensity", 1.0f);
  EXPECT_NEAR(audio.GetBusVolume("CombatMusic"), 0.9f, 1e-3f);

  // Snapshot smooth transition over 1.0 s
  ASSERT_TRUE(audio.TransitionToSnapshot("Underwater", 1.0f));
  audio.Update(0.5f);
  EXPECT_NEAR(audio.GetBusVolume("SFX"), 0.7f, 1e-3f);
  audio.Update(0.5f);
  EXPECT_NEAR(audio.GetBusVolume("SFX"), 0.4f, 1e-3f);
  ASSERT_NE(audio.GetBus("SFX"), nullptr);
  EXPECT_NEAR(audio.GetBus("SFX")->lowpass_hz, 600.0f, 1.0f);
}

TEST(AudioSystemTest, BackendRegistrySupportsNullAndCustomBackends) {
  AudioSystem null_audio;
  ASSERT_TRUE(null_audio.Initialize({}, /*no_device=*/true, "null"));
  EXPECT_STREQ(null_audio.BackendName(), "null");
  EXPECT_TRUE(null_audio.IsAvailable());

  auto backends = AudioBackendRegistry::Instance().AvailableBackends();
  EXPECT_NE(std::find(backends.begin(), backends.end(), "miniaudio"),
            backends.end());
  EXPECT_NE(std::find(backends.begin(), backends.end(), "null"),
            backends.end());
}

TEST(AudioSystemTest, LoadsAndDecodesOggVorbisClips) {
  const fs::path ogg =
      fs::path(MERCURY_SOURCE_DIR) / "tests" / "fixtures" / "tone440.ogg";
  ASSERT_TRUE(fs::exists(ogg)) << "Missing Ogg Vorbis fixture: " << ogg;

  AudioSystem audio;
  ASSERT_TRUE(audio.Initialize([&](std::string_view) { return ogg.string(); },
                               /*no_device=*/true));
  EXPECT_STREQ(audio.BackendName(), "miniaudio");

  const float length = audio.GetClipLength("res://tone440.ogg");
  EXPECT_GT(length, 0.35f);
  EXPECT_LT(length, 0.65f);

  const auto src = audio.CreateSource();
  audio.SetClip(src, "res://tone440.ogg");
  audio.Play(src);
  const float rms = MeasureRms(audio, 4096);
  EXPECT_GT(rms, 0.05f);
}
