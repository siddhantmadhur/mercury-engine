// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#ifndef MERCURY_RUNTIME_HOST_HOST_AUDIO_H
#define MERCURY_RUNTIME_HOST_HOST_AUDIO_H

#include <memory>
#include <string>

#include "audio/audio_system.h"
#include "project/project.h"

namespace Mercury::runtime_host {

struct AudioPreviewStatus {
  bool playing = false;
  float duration = 0.0f;
  std::string backend;
};

// Audio clip preview player backed by Mercury::AudioSystem (miniaudio).
class HostAudio {
 public:
  HostAudio() = default;
  ~HostAudio();

  void SetProject(std::shared_ptr<Project> project);

  bool PreviewAudioClip(const std::string& res_path, float volume, bool loop,
                        AudioPreviewStatus& out_status, std::string& out_error);
  bool StopAudioPreview();

 private:
  bool EnsureInitialized(std::string& out_error);

  std::shared_ptr<Project> project_;
  std::unique_ptr<AudioSystem> audio_;
  AudioSystem::SourceId preview_source_ = 0;
  bool initialized_ = false;
};

}  // namespace Mercury::runtime_host

#endif  // MERCURY_RUNTIME_HOST_HOST_AUDIO_H
