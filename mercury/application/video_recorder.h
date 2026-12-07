// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#ifndef MERCURYENGINE_VIDEO_RECORDER_H
#define MERCURYENGINE_VIDEO_RECORDER_H

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <string>

#include "os/process.h"

namespace Mercury {

/**
 * @brief Low-resolution gameplay clip encoding options for LLM debugging.
 *
 * Defaults to 640x360 @ 30 fps H.264 MP4, keeping clip sizes small enough for
 * multimodal LLM inspection while remaining readable for gameplay, UI and
 * physics debugging.
 */
struct VideoRecorderOptions {
  static constexpr uint32_t kDefaultWidth = 640;
  static constexpr uint32_t kDefaultHeight = 360;
  static constexpr uint32_t kDefaultFps = 30;
  static constexpr uint32_t kMinDimension = 64;
  static constexpr uint32_t kMaxWidth = 1920;
  static constexpr uint32_t kMaxHeight = 1080;
  static constexpr uint32_t kMinFps = 1;
  static constexpr uint32_t kMaxFps = 60;

  uint32_t width = kDefaultWidth;
  uint32_t height = kDefaultHeight;
  uint32_t fps = kDefaultFps;
  // 0 = record until Stop() / shutdown.
  uint64_t max_frames = 0;

  // Normalizes dimensions to even bounds (required by yuv420p) and clamps fps.
  void Sanitize();
};

/**
 * @brief Streams raw RGBA frames into an ffmpeg child process to produce a
 *        compact MP4 clip, finalized atomically on Stop().
 */
class VideoRecorder {
 public:
  VideoRecorder() = default;
  ~VideoRecorder();
  VideoRecorder(const VideoRecorder&) = delete;
  VideoRecorder& operator=(const VideoRecorder&) = delete;

  bool Start(const std::filesystem::path& output_path,
             VideoRecorderOptions options = {}, std::string* error = nullptr);

  // Advances the frame-pacing accumulator by `delta_ms` and returns true when
  // the next frame should be rendered and piped to ffmpeg.
  bool ShouldCaptureFrame(double delta_ms);

  // Pipes one top-down RGBA8 frame (`width * height * 4` bytes) to ffmpeg.
  // Automatically calls Stop() once `max_frames` is reached.
  bool WriteFrame(const uint8_t* rgba, size_t bytes,
                  std::string* error = nullptr);

  // Closes ffmpeg's stdin, waits for it to flush the MP4 trailer, and
  // atomically renames the temporary output to the final path.
  bool Stop(std::string* error = nullptr);

  bool IsRecording() const { return recording_; }
  uint32_t Width() const { return options_.width; }
  uint32_t Height() const { return options_.height; }
  uint32_t Fps() const { return options_.fps; }
  uint64_t FramesWritten() const { return frames_written_; }
  uint64_t MaxFrames() const { return options_.max_frames; }
  const std::filesystem::path& OutputPath() const { return output_path_; }

 private:
  void CleanupPartFile();
  std::string CollectFfmpegOutput();

  os::Process process_;
  VideoRecorderOptions options_;
  std::filesystem::path output_path_;
  std::filesystem::path part_path_;
  bool recording_ = false;
  uint64_t frames_written_ = 0;
  double accumulator_ms_ = 0.0;
};

}  // namespace Mercury

#endif  // MERCURYENGINE_VIDEO_RECORDER_H
