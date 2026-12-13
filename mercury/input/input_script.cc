// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#include "input_script.h"

#include <GLFW/glfw3.h>

#include <algorithm>
#include <charconv>
#include <cmath>
#include <format>
#include <sstream>

#include "debugger/debugger.h"
#include "input/input_actions.h"
#include "input/input_manager.h"
#include "os/filesystem.h"

namespace Mercury {

namespace {

bool ParsePositiveU64(std::string_view text, uint64_t* out) {
  if (text.empty()) return false;
  uint64_t value = 0;
  auto [ptr, ec] =
      std::from_chars(text.data(), text.data() + text.size(), value, 10);
  if (ec != std::errc{} || ptr != text.data() + text.size() || value == 0) {
    return false;
  }
  if (out) *out = value;
  return true;
}

bool ParseFiniteFloat(std::string_view text, float* out) {
  if (text.empty()) return false;
  if (text.front() == '+') {
    text.remove_prefix(1);
    if (text.empty() || text.front() == '-') return false;
  }
  float value = 0.0f;
  auto [ptr, ec] =
      std::from_chars(text.data(), text.data() + text.size(), value);
  if (ec != std::errc{} || ptr != text.data() + text.size() ||
      !std::isfinite(value)) {
    return false;
  }
  if (out) *out = value;
  return true;
}

bool ValidateRecordArgs(const std::vector<std::string>& args,
                        std::string* error) {
  if (args.empty()) {
    if (error) *error = "record needs start, clip or stop";
    return false;
  }
  if (args[0] == "stop") {
    if (args.size() != 1) {
      if (error) *error = "record stop takes no extra arguments";
      return false;
    }
    return true;
  }
  if (args[0] == "start") {
    if (args.size() != 2 && args.size() != 4 && args.size() != 5) {
      if (error)
        *error = "record start expects <file.mp4> [width height [fps]]";
      return false;
    }
    if (args.size() >= 4 && (!ParsePositiveU64(args[2], nullptr) ||
                             !ParsePositiveU64(args[3], nullptr))) {
      if (error) *error = "record start width and height must be positive";
      return false;
    }
    if (args.size() == 5 && !ParsePositiveU64(args[4], nullptr)) {
      if (error) *error = "record start fps must be positive";
      return false;
    }
    return true;
  }
  if (args[0] == "clip") {
    if (args.size() != 3 && args.size() != 5 && args.size() != 6) {
      if (error)
        *error = "record clip expects <file.mp4> <frames> [width height [fps]]";
      return false;
    }
    if (!ParsePositiveU64(args[2], nullptr)) {
      if (error) *error = "record clip frame count must be positive";
      return false;
    }
    if (args.size() >= 5 && (!ParsePositiveU64(args[3], nullptr) ||
                             !ParsePositiveU64(args[4], nullptr))) {
      if (error) *error = "record clip width and height must be positive";
      return false;
    }
    if (args.size() == 6 && !ParsePositiveU64(args[5], nullptr)) {
      if (error) *error = "record clip fps must be positive";
      return false;
    }
    return true;
  }
  if (error) *error = "record needs start, clip or stop";
  return false;
}

bool ParseAndValidateCommand(std::istringstream& words, bool live,
                             std::string& command,
                             std::vector<std::string>& args, std::string& rest,
                             std::string* error) {
  std::getline(words, rest);
  const auto first_non_ws = rest.find_first_not_of(" \t");
  if (first_non_ws == std::string::npos) {
    rest.clear();
  } else {
    rest.erase(0, first_non_ws);
  }
  while (!rest.empty() && (rest.back() == '\r' || rest.back() == ' ')) {
    rest.pop_back();
  }
  args.clear();
  std::istringstream arg_stream(rest);
  for (std::string arg; arg_stream >> arg;) args.push_back(std::move(arg));

  static constexpr const char* kCommands[] = {
      "press", "release", "tap",    "mouse", "look", "hold",
      "wait",  "capture", "record", "dump",  "log",  "quit"};
  if (std::find(std::begin(kCommands), std::end(kCommands), command) ==
      std::end(kCommands)) {
    if (error) {
      *error = (live ? "unknown input command " : "unknown command ") + command;
    }
    return false;
  }
  if (command == "dump" && args.empty()) {
    if (error) *error = "dump needs a file path";
    return false;
  }
  if ((command == "press" || command == "release" || command == "tap") &&
      (args.size() != 1 || KeyFromControl(args[0]) == GLFW_KEY_UNKNOWN)) {
    if (error) {
      *error = live ? ("unknown key in " + command + " " + rest)
                    : std::format("unknown key \"{}\"", rest);
    }
    return false;
  }
  if (command == "hold" &&
      (args.size() != 2 || KeyFromControl(args[0]) == GLFW_KEY_UNKNOWN ||
       !ParsePositiveU64(args[1], nullptr))) {
    if (error) *error = "hold needs a known key and a positive frame count";
    return false;
  }
  if (command == "mouse" &&
      (args.size() != 2 ||
       (args[0] != "left" && args[0] != "right" && args[0] != "middle") ||
       (args[1] != "down" && args[1] != "up"))) {
    if (error) *error = "mouse needs <left|right|middle> <down|up>";
    return false;
  }
  if (command == "look" &&
      (args.size() != 2 || !ParseFiniteFloat(args[0], nullptr) ||
       !ParseFiniteFloat(args[1], nullptr))) {
    if (error) *error = "look needs two finite numbers";
    return false;
  }
  if (command == "wait" && (args.size() != 1 || args[0] != "map")) {
    if (error) *error = "wait needs \"map\"";
    return false;
  }
  if (command == "record" && !ValidateRecordArgs(args, error)) {
    return false;
  }
  return true;
}

}  // namespace

bool InputScript::Load(const std::string& file, std::string* error) {
  auto text = os::ReadText(file);
  if (!text) {
    if (error) *error = "could not open " + file;
    return false;
  }
  if (!LoadFromString(*text, error)) {
    if (error) *error = file + ":" + *error;
    return false;
  }
  return true;
}

bool InputScript::LoadFromString(const std::string& text, std::string* error) {
  steps_.clear();
  next_ = 0;
  std::istringstream lines(text);
  std::string line;
  int number = 0;
  while (std::getline(lines, line)) {
    number++;
    const auto first = line.find_first_not_of(" \t\r");
    if (first == std::string::npos || line[first] == '#') continue;
    std::istringstream words(line);
    Step step;
    step.line = number;
    if (!(words >> step.frame >> step.command)) {
      if (error) *error = std::format("{}: expected <frame> <command>", number);
      return false;
    }
    std::string cmd_error;
    if (!ParseAndValidateCommand(words, false, step.command, step.args,
                                 step.rest, &cmd_error)) {
      if (error) *error = std::format("{}: {}", number, cmd_error);
      return false;
    }
    steps_.push_back(std::move(step));
  }
  std::stable_sort(
      steps_.begin(), steps_.end(),
      [](const Step& a, const Step& b) { return a.frame < b.frame; });
  return true;
}

void InputScript::ReleaseDue(uint64_t frame, InputManager& input,
                             GLFWwindow* window) {
  for (auto it = timed_releases_.begin(); it != timed_releases_.end();) {
    if (it->second > frame) {
      ++it;
      continue;
    }
    input.HandleKeyCallback(window, it->first, 0, GLFW_RELEASE, 0);
    it = timed_releases_.erase(it);
  }
}

void InputScript::ApplyCommand(const std::string& command,
                               const std::vector<std::string>& args,
                               const std::string& rest, uint64_t frame,
                               InputManager& input, GLFWwindow* window,
                               const Hooks& hooks) {
  if (command == "press" || command == "tap") {
    if (args.size() != 1) return;
    const int key = KeyFromControl(args[0]);
    input.HandleKeyCallback(window, key, 0, GLFW_PRESS, 0);
    // Schedule tap release for the next frame so ApplyLiveFrame on this same
    // frame does not release the key before Behaviour::OnFrame observes it.
    if (command == "tap") timed_releases_.push_back({key, frame + 1});
  } else if (command == "release") {
    if (args.size() != 1) return;
    input.HandleKeyCallback(window, KeyFromControl(args[0]), 0, GLFW_RELEASE,
                            0);
  } else if (command == "hold") {
    if (args.size() != 2) return;
    const int key = KeyFromControl(args[0]);
    uint64_t frames = 0;
    if (!ParsePositiveU64(args[1], &frames)) return;
    input.HandleKeyCallback(window, key, 0, GLFW_PRESS, 0);
    timed_releases_.push_back({key, frame + frames});
  } else if (command == "mouse" && args.size() == 2) {
    int button = GLFW_MOUSE_BUTTON_LEFT;
    if (args[0] == "right") button = GLFW_MOUSE_BUTTON_RIGHT;
    if (args[0] == "middle") button = GLFW_MOUSE_BUTTON_MIDDLE;
    input.HandleMouseButtonCallback(
        window, button, args[1] == "up" ? GLFW_RELEASE : GLFW_PRESS, 0);
  } else if (command == "look" && args.size() == 2) {
    float dx = 0.0f;
    float dy = 0.0f;
    if (ParseFiniteFloat(args[0], &dx) && ParseFiniteFloat(args[1], &dy)) {
      input.AddFrameCursorDelta(glm::vec2(dx, dy));
    }
  } else if (command == "capture") {
    if (hooks.capture) hooks.capture(rest);
  } else if (command == "record") {
    if (args.empty()) return;
    if (args[0] == "stop") {
      if (hooks.record_stop) hooks.record_stop();
    } else if (args[0] == "start" && args.size() >= 2) {
      uint64_t width = 0;
      uint64_t height = 0;
      uint64_t fps = 0;
      if (args.size() >= 4) {
        ParsePositiveU64(args[2], &width);
        ParsePositiveU64(args[3], &height);
      }
      if (args.size() == 5) {
        ParsePositiveU64(args[4], &fps);
      }
      if (hooks.record_start) {
        hooks.record_start(args[1], 0, static_cast<uint32_t>(width),
                           static_cast<uint32_t>(height),
                           static_cast<uint32_t>(fps));
      }
    } else if (args[0] == "clip" && args.size() >= 3) {
      uint64_t frames = 0;
      uint64_t width = 0;
      uint64_t height = 0;
      uint64_t fps = 0;
      ParsePositiveU64(args[2], &frames);
      if (args.size() >= 5) {
        ParsePositiveU64(args[3], &width);
        ParsePositiveU64(args[4], &height);
      }
      if (args.size() == 6) {
        ParsePositiveU64(args[5], &fps);
      }
      if (hooks.record_start) {
        hooks.record_start(args[1], frames, static_cast<uint32_t>(width),
                           static_cast<uint32_t>(height),
                           static_cast<uint32_t>(fps));
      }
    }
  } else if (command == "dump") {
    if (hooks.dump) {
      // <file.json> [path; path; ...]. The file is the first whitespace
      // token; everything after it is one argument per ';', so node paths
      // may contain spaces. No paths, or "*", means every node.
      const size_t file_end = rest.find_first_of(" \t");
      const std::string file = rest.substr(0, file_end);
      std::vector<std::string> dump_nodes;
      if (file_end != std::string::npos) {
        size_t start = file_end;
        while (start < rest.size()) {
          const size_t end = rest.find(';', start);
          std::string entry =
              rest.substr(start, end == std::string::npos ? std::string::npos
                                                          : end - start);
          const auto first = entry.find_first_not_of(" \t");
          const auto last = entry.find_last_not_of(" \t");
          entry = first == std::string::npos
                      ? std::string()
                      : entry.substr(first, last - first + 1);
          if (entry == "*") {
            dump_nodes.clear();  // wildcard: every node
            break;
          }
          if (!entry.empty()) dump_nodes.push_back(std::move(entry));
          if (end == std::string::npos) break;
          start = end + 1;
        }
      }
      hooks.dump(file, dump_nodes);
    }
  } else if (command == "log") {
    PDebug::info("[input script {}] {}", frame, rest);
  } else if (command == "quit") {
    if (hooks.quit) hooks.quit();
  }
}

void InputScript::Apply(uint64_t frame, InputManager& input, GLFWwindow* window,
                        const Hooks& hooks) {
  ReleaseDue(frame, input, window);
  if (wait_map_) {
    if (hooks.map_loading && hooks.map_loading()) return;
    wait_map_ = false;
  }
  // Only scripted movement moves the view; the real mouse may be anywhere.
  input.ClearFrameCursorDelta();
  for (; next_ < steps_.size() && steps_[next_].frame <= frame; next_++) {
    const Step& step = steps_[next_];
    if (step.command == "wait") {
      // IsMapBusy() covers both a LoadMap that has not started and the
      // background model import, so this cannot resume between the two.
      wait_map_ = true;
      next_++;
      return;
    }
    ApplyCommand(step.command, step.args, step.rest, frame, input, window,
                 hooks);
  }
}

bool InputScript::ApplyLiveLine(const std::string& line, uint64_t frame,
                                InputManager& input, GLFWwindow* window,
                                const Hooks& hooks, std::string* error) {
  const auto first = line.find_first_not_of(" \t\r");
  if (first == std::string::npos || line[first] == '#') return true;
  std::istringstream words(line);
  std::string command;
  words >> command;
  std::string rest;
  std::vector<std::string> argv;
  if (!ParseAndValidateCommand(words, true, command, argv, rest, error)) {
    return false;
  }
  if (live_wait_map_) {
    live_lines_.push_back(line);
    return true;
  }
  if (command == "wait") {
    live_wait_map_ = true;
    return true;
  }
  ApplyCommand(command, argv, rest, frame, input, window, hooks);
  return true;
}

void InputScript::ApplyLiveFrame(uint64_t frame, InputManager& input,
                                 GLFWwindow* window, const Hooks& hooks) {
  ReleaseDue(frame, input, window);
  if (live_wait_map_) {
    if (hooks.map_loading && hooks.map_loading()) return;
    live_wait_map_ = false;
  }
  while (!live_lines_.empty()) {
    const std::string line = live_lines_.front();
    live_lines_.erase(live_lines_.begin());
    std::string error;
    if (!ApplyLiveLine(line, frame, input, window, hooks, &error)) {
      PDebug::warn("Live input: {}", error);
      continue;
    }
    if (live_wait_map_) return;
  }
}

}  // namespace Mercury
