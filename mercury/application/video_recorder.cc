// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#include "video_recorder.h"

#include <algorithm>
#include <atomic>
#include <format>
#include <random>
#include <string_view>

#include "debugger/debugger.h"

namespace Mercury {

void VideoRecorderOptions::Sanitize() {
  if (width == 0) width = kDefaultWidth;
  if (height == 0) height = kDefaultHeight;
  if (fps == 0) fps = kDefaultFps;
  width = std::clamp(width, kMinDimension, kMaxWidth) & ~1u;
  height = std::clamp(height, kMinDimension, kMaxHeight) & ~1u;
  fps = std::clamp(fps, kMinFps, kMaxFps);
}

VideoRecorder::~VideoRecorder() {
  if (recording_) Stop();
}

void VideoRecorder::CleanupPartFile() {
  if (part_path_.empty()) return;
  std::error_code ec;
  std::filesystem::remove(part_path_, ec);
}

std::string VideoRecorder::CollectFfmpegOutput() {
  const auto lines = process_.TakeOutput();
  std::string joined;
  for (const auto& line : lines) {
    if (!joined.empty()) joined += "; ";
    joined += line;
  }
  return joined;
}

bool VideoRecorder::Start(const std::filesystem::path& output_path,
                          VideoRecorderOptions options, std::string* error) {
  if (recording_) Stop();

  if (output_path.empty()) {
    if (error) *error = "recording output path is empty";
    return false;
  }
  if (!os::IsOnPath("ffmpeg")) {
    const std::string msg =
        "ffmpeg was not found on PATH; install ffmpeg to record gameplay clips";
    PDebug::error("{}", msg);
    if (error) *error = msg;
    return false;
  }

  options.Sanitize();

  std::error_code ec;
  const std::filesystem::file_status dst_st =
      std::filesystem::symlink_status(output_path, ec);
  if (!ec && dst_st.type() != std::filesystem::file_type::not_found &&
      std::filesystem::is_symlink(dst_st)) {
    const std::string msg =
        "refusing to record over symlink " + output_path.string();
    PDebug::error("{}", msg);
    if (error) *error = msg;
    return false;
  }
  ec.clear();

  const std::filesystem::path parent = output_path.parent_path();
  if (!parent.empty()) {
    std::filesystem::create_directories(parent, ec);
    if (ec) {
      const std::string msg =
          "could not create output directory for " + output_path.string();
      PDebug::error("{}", msg);
      if (error) *error = msg;
      return false;
    }
  }

  static std::atomic<uint64_t> counter{0};
  std::random_device rng;
  const uint64_t nonce = (static_cast<uint64_t>(rng()) << 32) ^ rng();
  output_path_ = output_path;
  part_path_ = output_path;
  part_path_ += std::format(".{}.{}.part", nonce, counter.fetch_add(1));
  CleanupPartFile();

  const std::string size_arg =
      std::format("{}x{}", options.width, options.height);
  const std::string fps_arg = std::to_string(options.fps);
  const std::vector<std::string> args = {
      "ffmpeg",
      "-y",
      "-hide_banner",
      "-loglevel",
      "error",
      "-f",
      "rawvideo",
      "-pix_fmt",
      "rgba",
      "-s",
      size_arg,
      "-r",
      fps_arg,
      "-i",
      "pipe:0",
      "-an",
      "-c:v",
      "libx264",
      "-preset",
      "ultrafast",
      "-crf",
      "28",
      "-pix_fmt",
      "yuv420p",
      "-movflags",
      "+faststart",
      "-f",
      "mp4",
      part_path_.string(),
  };

  std::string start_error;
  if (!process_.Start(args, {}, &start_error)) {
    const std::string msg = "could not start ffmpeg: " + start_error;
    PDebug::error("{}", msg);
    if (error) *error = msg;
    output_path_.clear();
    part_path_.clear();
    return false;
  }

  options_ = options;
  recording_ = true;
  frames_written_ = 0;
  // Emit the very first frame immediately once recording starts.
  accumulator_ms_ = 1000.0 / static_cast<double>(options_.fps);
  PDebug::info("Recording gameplay ({}x{} @ {} fps{}) to {}", options_.width,
               options_.height, options_.fps,
               options_.max_frames > 0
                   ? std::format(", {} frames", options_.max_frames)
                   : "",
               output_path_.string());
  return true;
}

bool VideoRecorder::ShouldCaptureFrame(double delta_ms) {
  if (!recording_) return false;
  const double interval_ms = 1000.0 / static_cast<double>(options_.fps);
  if (delta_ms > 0.0) {
    accumulator_ms_ += delta_ms;
  }
  if (accumulator_ms_ < interval_ms) return false;
  accumulator_ms_ -= interval_ms;
  // Clamp backlog so a long stall cannot burst back-to-back captures.
  if (accumulator_ms_ > interval_ms) accumulator_ms_ = interval_ms;
  return true;
}

bool VideoRecorder::WriteFrame(const uint8_t* rgba, size_t bytes,
                               std::string* error) {
  if (!recording_) return false;
  const size_t expected =
      static_cast<size_t>(options_.width) * options_.height * 4;
  if (!rgba || bytes != expected) {
    const std::string msg = "recording frame buffer size mismatch";
    PDebug::error("{}", msg);
    if (error) *error = msg;
    return false;
  }

  const std::string_view view(reinterpret_cast<const char*>(rgba), bytes);
  if (!process_.WriteStdin(view)) {
    process_.CloseStdin();
    process_.Wait(2000);
    if (process_.IsRunning()) process_.Kill();
    const std::string detail = CollectFfmpegOutput();
    const std::string msg =
        detail.empty() ? "ffmpeg pipe closed while writing frame"
                       : "ffmpeg failed while writing frame: " + detail;
    PDebug::error("{}", msg);
    if (error) *error = msg;
    recording_ = false;
    CleanupPartFile();
    return false;
  }

  frames_written_++;
  if (options_.max_frames > 0 && frames_written_ >= options_.max_frames) {
    return Stop(error);
  }
  return true;
}

bool VideoRecorder::Stop(std::string* error) {
  if (!recording_) return true;
  recording_ = false;

  process_.CloseStdin();
  const bool exited = process_.Wait(15000);
  if (!exited) {
    process_.Kill();
  }
  const std::optional<int> code = process_.GetExitCode();
  const std::string detail = CollectFfmpegOutput();

  if (frames_written_ == 0) {
    CleanupPartFile();
    const std::string msg = "recording stopped with 0 frames";
    PDebug::warn("{}", msg);
    if (error) *error = msg;
    return false;
  }

  if (!exited || !code || *code != 0) {
    CleanupPartFile();
    const std::string msg =
        detail.empty() ? "ffmpeg exited with an error while finalizing clip"
                       : "ffmpeg failed: " + detail;
    PDebug::error("{}", msg);
    if (error) *error = msg;
    return false;
  }

  std::error_code ec;
  if (!std::filesystem::is_regular_file(part_path_, ec) || ec ||
      std::filesystem::file_size(part_path_, ec) == 0 || ec) {
    CleanupPartFile();
    const std::string msg = "ffmpeg produced no output file";
    PDebug::error("{}", msg);
    if (error) *error = msg;
    return false;
  }

#if defined(_WIN32)
  std::filesystem::remove(output_path_, ec);
  ec.clear();
#endif
  std::filesystem::rename(part_path_, output_path_, ec);
  if (ec) {
    CleanupPartFile();
    const std::string msg =
        "could not move recorded clip into place: " + ec.message();
    PDebug::error("{}", msg);
    if (error) *error = msg;
    return false;
  }

  PDebug::info("Saved recording ({} frames, {}x{} @ {} fps) to {}",
               frames_written_, options_.width, options_.height, options_.fps,
               output_path_.string());
  return true;
}

}  // namespace Mercury
