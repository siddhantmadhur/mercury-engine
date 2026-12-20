// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#include "host_audio.h"

#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <filesystem>

#include "os/filesystem.h"

namespace Mercury::runtime_host {

HostAudio::~HostAudio() { StopAudioPreview(); }

void HostAudio::SetProject(std::shared_ptr<Project> project) {
  StopAudioPreview();
  audio_.reset();
  preview_source_ = 0;
  initialized_ = false;
  project_ = std::move(project);
}

bool HostAudio::EnsureInitialized(std::string& out_error) {
  if (initialized_ && audio_ && audio_->IsAvailable()) return true;

  audio_ = std::make_unique<AudioSystem>();
  auto resolver = [project = project_](std::string_view path) {
    if (project) return project->Resolve(path);
    return std::filesystem::path(std::string(path));
  };

  // Allow forcing headless offline audio via env var (for CI / tests).
  const char* headless_env = std::getenv("MERCURY_AUDIO_NO_DEVICE");
  const bool force_no_device = headless_env != nullptr &&
                               headless_env[0] != '\0' &&
                               std::strcmp(headless_env, "0") != 0;

  bool ok = false;
  if (!force_no_device) {
    ok = audio_->Initialize(resolver, /*no_device=*/false);
  }
  if (!ok) {
    ok = audio_->Initialize(resolver, /*no_device=*/true);
  }
  if (!ok || !audio_->IsAvailable()) {
    audio_.reset();
    out_error = "failed to initialize miniaudio backend";
    return false;
  }

  initialized_ = true;
  return true;
}

bool HostAudio::PreviewAudioClip(const std::string& res_path, float volume,
                                 bool loop, AudioPreviewStatus& out_status,
                                 std::string& out_error) {
  out_status = AudioPreviewStatus{};
  if (res_path.empty()) {
    out_error = "res_path must not be empty";
    return false;
  }
  if (!project_) {
    out_error = "no project root configured (call SetProjectRoot first)";
    return false;
  }

  const std::filesystem::path resolved = project_->Resolve(res_path);
  std::error_code ec;
  if (resolved.empty() ||
      (!os::IsPacked(resolved) &&
       (!std::filesystem::is_regular_file(resolved, ec) || ec))) {
    out_error = "audio clip not found: " + res_path;
    return false;
  }

  if (!EnsureInitialized(out_error)) return false;

  StopAudioPreview();

  preview_source_ = audio_->CreateSource();
  if (preview_source_ == 0) {
    out_error = "AudioSystem::CreateSource failed";
    return false;
  }

  audio_->SetClip(preview_source_, res_path);
  audio_->SetVolume(preview_source_, std::clamp(volume, 0.0f, 4.0f));
  audio_->SetLoop(preview_source_, loop);
  audio_->SetSpatial(preview_source_, 0.0f, 1.0f, 500.0f);
  audio_->Play(preview_source_);

  out_status.playing = audio_->IsPlaying(preview_source_);
  out_status.duration = audio_->GetClipLength(res_path);
  out_status.backend = audio_->BackendName();
  return true;
}

bool HostAudio::StopAudioPreview() {
  if (!audio_ || preview_source_ == 0) return false;
  audio_->Stop(preview_source_);
  audio_->DestroySource(preview_source_);
  preview_source_ = 0;
  return true;
}

}  // namespace Mercury::runtime_host
