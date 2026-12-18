// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

/*
 * input_script.h
 *
 * Replays scripted input into a running game, so it can be played without a
 * person at the keyboard (smoke tests, screenshots of gameplay). The player
 * reads the file named by MERCURY_INPUT_SCRIPT. Lines:
 *
 *   <frame> press <key>        (hold a key: w, space, leftShift, f5, 1, ...)
 *   <frame> release <key>
 *   <frame> tap <key>          (press now, release next frame)
 *   <frame> mouse <left|right|middle> <down|up>
 *   <frame> look <dx> <dy>     (mouse movement in window pixels)
 *   <frame> hold <key> <frames>
 *                             (press now, release after <frames> frames)
 *   <frame> wait map           (resume the script once the map has loaded)
 *   <frame> capture <file.png> (save this frame)
 *   <frame> record start <file.mp4> [width height [fps]]
 *                             (record low-res gameplay clip via ffmpeg;
 *                              defaults to 640x360 @ 30 fps)
 *   <frame> record clip <file.mp4> <frames> [width height [fps]]
 *                             (record a fixed number of video frames and stop)
 *   <frame> record stop       (finalize and save the active recording)
 *   <frame> dump <file.json> [path; path; ...]
 *                             (write a runtime state snapshot; paths may
 *                              contain spaces and are separated by ';';
 *                              no paths or "*" means every node; a relative
 *                              file path is relative to the project root)
 *   <frame> log <text...>
 *   <frame> quit
 *   # comments and blank lines are ignored
 *
 * Live commands (the RPC play_input tool, one per stdin line) use the same
 * command names without the leading frame number, plus "hold <key> <frames>"
 * and "wait map". They apply on the frame the line is read.
 *
 * Key names are the Unity control names the input actions use. While a
 * script runs, every frame advances time by exactly 1/60 s so replays are
 * repeatable, and the real mouse does not move the view.
 */
#ifndef MERCURY_INPUT_INPUT_SCRIPT_H
#define MERCURY_INPUT_INPUT_SCRIPT_H

#include <cstdint>
#include <functional>
#include <string>
#include <vector>

#include "glm/vec2.hpp"

struct GLFWwindow;

namespace Mercury {

class InputManager;

class InputScript {
 public:
  struct Step {
    uint64_t frame = 0;
    std::string command;
    std::vector<std::string> args;
    std::string rest;  // everything after the command
    int line = 0;
  };

  // False (with `error` set) if the file cannot be read or has a bad line.
  bool Load(const std::string& file, std::string* error);
  bool LoadFromString(const std::string& text, std::string* error);

  struct Hooks {
    std::function<void(const std::string& file)> capture;
    std::function<void(const std::string& file, uint32_t width,
                       uint32_t height)>
        capture_sized;
    std::function<void(const std::string& file, uint64_t max_frames,
                       uint32_t width, uint32_t height, uint32_t fps)>
        record_start;
    std::function<void()> record_stop;
    // The host decides when the snapshot is written so it sees the state
    // after this frame's simulation. Empty `nodes` means every node.
    std::function<void(const std::string& file,
                       const std::vector<std::string>& nodes)>
        dump;
    std::function<void()> quit;
    // True while a map is loading in the background. "wait map" blocks on
    // this; the host also freezes script frames while it is true.
    std::function<bool()> map_loading;
    // Live pause/resume, user-input lock, and atomic step requests.
    std::function<void(bool paused)> set_paused;
    std::function<void(bool ignored)> set_ignore_user_input;
    std::function<void(const std::string& req_file)> step_req;
    // Live hot-reload / property-tuning JSON request file.
    std::function<void(const std::string& req_file)> hot_reload_req;
    // Window dimensions in logical pixels (for normalized `move 0.5n 0.5n`).
    std::function<glm::vec2()> window_size;
  };

  // Runs every step due on `frame`. Call once per frame after polling
  // window events.
  void Apply(uint64_t frame, InputManager& input, GLFWwindow* window,
             const Hooks& hooks);

  // Live command channel (RPC play_input): parses one command line without
  // a frame number and queues it for the current frame. `hold` and `wait map`
  // keep state, so ApplyLiveFrame must be called every frame.
  bool ApplyLiveLine(const std::string& line, uint64_t frame,
                     InputManager& input, GLFWwindow* window,
                     const Hooks& hooks, std::string* error);
  void ApplyLiveFrame(uint64_t frame, InputManager& input, GLFWwindow* window,
                      const Hooks& hooks);

  // Validates one live input command line (without a frame number).
  // When `allow_control` is false, only input commands (press, release, tap,
  // hold, mouse, move, click, look, scroll, type, pad, release_all, wait) are
  // accepted; internal host commands (capture, record, dump, pause, resume,
  // step_req, quit) are rejected.
  static bool ValidateLiveCommand(const std::string& line, bool allow_control,
                                  std::string* error);

  // Extracts `look <dx> <dy>` deltas if `line` is a look command.
  static bool ParseLookCommand(const std::string& line, float* dx, float* dy);

  bool IsEmpty() const { return steps_.empty(); }
  // True while a script or live "wait map" has not seen the map load yet.
  bool IsWaitingForMap() const { return wait_map_ || live_wait_map_; }

 private:
  void ApplyCommand(const std::string& command,
                    const std::vector<std::string>& args,
                    const std::string& rest, uint64_t frame,
                    InputManager& input, GLFWwindow* window,
                    const Hooks& hooks);
  void ReleaseDue(uint64_t frame, InputManager& input, GLFWwindow* window);

  std::vector<Step> steps_;
  size_t next_ = 0;
  std::vector<std::pair<int, uint64_t>>
      timed_releases_;  // tap/hold: key, frame
  std::vector<std::pair<int, uint64_t>>
      timed_mouse_releases_;  // click: glfw button, frame
  std::vector<std::pair<int, uint64_t>>
      timed_pad_releases_;  // pad tap: glfw gamepad button, frame
  bool wait_map_ = false;
  bool live_wait_map_ = false;
  std::vector<std::string> live_lines_;  // queued behind a live "wait map"
};

}  // namespace Mercury

#endif  // MERCURY_INPUT_INPUT_SCRIPT_H
