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

bool ParseCoord(std::string_view text, float* out_val, bool* out_norm) {
  if (text.empty()) return false;
  bool norm = false;
  if (text.back() == 'n' || text.back() == 'N') {
    norm = true;
    text.remove_suffix(1);
  }
  float value = 0.0f;
  if (!ParseFiniteFloat(text, &value)) return false;
  if (out_val) *out_val = value;
  if (out_norm) *out_norm = norm;
  return true;
}

bool ParseMouseButtonName(std::string_view name, int* out_btn) {
  if (name == "left") {
    if (out_btn) *out_btn = GLFW_MOUSE_BUTTON_LEFT;
    return true;
  }
  if (name == "right") {
    if (out_btn) *out_btn = GLFW_MOUSE_BUTTON_RIGHT;
    return true;
  }
  if (name == "middle") {
    if (out_btn) *out_btn = GLFW_MOUSE_BUTTON_MIDDLE;
    return true;
  }
  return false;
}

std::vector<char32_t> DecodeUtf8(std::string_view text) {
  std::vector<char32_t> out;
  size_t i = 0;
  while (i < text.size()) {
    const unsigned char c = static_cast<unsigned char>(text[i]);
    if (c < 0x80) {
      out.push_back(c);
      i += 1;
    } else if ((c & 0xE0) == 0xC0 && i + 1 < text.size()) {
      char32_t cp = ((c & 0x1Fu) << 6) |
                    (static_cast<unsigned char>(text[i + 1]) & 0x3Fu);
      out.push_back(cp);
      i += 2;
    } else if ((c & 0xF0) == 0xE0 && i + 2 < text.size()) {
      char32_t cp = ((c & 0x0Fu) << 12) |
                    ((static_cast<unsigned char>(text[i + 1]) & 0x3Fu) << 6) |
                    (static_cast<unsigned char>(text[i + 2]) & 0x3Fu);
      out.push_back(cp);
      i += 3;
    } else if ((c & 0xF8) == 0xF0 && i + 3 < text.size()) {
      char32_t cp = ((c & 0x07u) << 18) |
                    ((static_cast<unsigned char>(text[i + 1]) & 0x3Fu) << 12) |
                    ((static_cast<unsigned char>(text[i + 2]) & 0x3Fu) << 6) |
                    (static_cast<unsigned char>(text[i + 3]) & 0x3Fu);
      out.push_back(cp);
      i += 4;
    } else {
      i += 1;
    }
  }
  return out;
}

bool ValidatePadArgs(const std::vector<std::string>& args, std::string* error) {
  if (args.empty()) {
    if (error) *error = "pad needs button, axis or reset";
    return false;
  }
  if (args[0] == "reset") {
    if (args.size() != 1) {
      if (error) *error = "pad reset takes no extra arguments";
      return false;
    }
    return true;
  }
  if (args[0] == "button") {
    if (args.size() != 3 || InputManager::GamepadButtonFromName(args[1]) < 0 ||
        (args[2] != "down" && args[2] != "up" && args[2] != "tap")) {
      if (error) {
        *error =
            "pad button needs <a|b|x|y|lb|rb|back|start|guide|lstick|rstick|"
            "up|right|down|left> <down|up|tap>";
      }
      return false;
    }
    return true;
  }
  if (args[0] == "axis") {
    if (args.size() != 3 || InputManager::GamepadAxisFromName(args[1]) < 0 ||
        !ParseFiniteFloat(args[2], nullptr)) {
      if (error) {
        *error = "pad axis needs <lx|ly|rx|ry|lt|rt> <float>";
      }
      return false;
    }
    return true;
  }
  if (error) *error = "pad needs button, axis or reset";
  return false;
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
      "press",          "release", "tap",    "mouse",      "move",
      "click",          "look",    "scroll", "type",       "pad",
      "release_all",    "hold",    "wait",   "capture",    "record",
      "dump",           "pause",   "resume", "user_input", "step_req",
      "hot_reload_req", "log",     "quit"};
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
  if (command == "capture") {
    if (args.size() != 1 && args.size() != 3) {
      if (error) *error = "capture expects <file.png> [width height]";
      return false;
    }
    if (args.size() == 3 && (!ParsePositiveU64(args[1], nullptr) ||
                             !ParsePositiveU64(args[2], nullptr))) {
      if (error) *error = "capture width and height must be positive";
      return false;
    }
  }
  if (command == "step_req" && args.size() != 1) {
    if (error) *error = "step_req needs a request JSON file path";
    return false;
  }
  if (command == "hot_reload_req" && args.size() != 1) {
    if (error) *error = "hot_reload_req needs a request JSON file path";
    return false;
  }
  if (command == "user_input" &&
      (args.size() != 1 || (args[0] != "on" && args[0] != "off"))) {
    if (error) *error = "user_input needs \"on\" or \"off\"";
    return false;
  }
  if ((command == "pause" || command == "resume" || command == "release_all") &&
      !args.empty()) {
    if (error) *error = command + " takes no arguments";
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
      (args.size() != 2 || !ParseMouseButtonName(args[0], nullptr) ||
       (args[1] != "down" && args[1] != "up"))) {
    if (error) *error = "mouse needs <left|right|middle> <down|up>";
    return false;
  }
  if (command == "move" &&
      (args.size() != 2 || !ParseCoord(args[0], nullptr, nullptr) ||
       !ParseCoord(args[1], nullptr, nullptr))) {
    if (error) {
      *error = "move needs <x> <y> (pixels or 0..1 normalized with 'n' suffix)";
    }
    return false;
  }
  if (command == "click") {
    if (args.size() != 1 && args.size() != 3) {
      if (error) *error = "click needs <left|right|middle> [x y]";
      return false;
    }
    if (!ParseMouseButtonName(args[0], nullptr)) {
      if (error) *error = "click needs <left|right|middle> [x y]";
      return false;
    }
    if (args.size() == 3 && (!ParseCoord(args[1], nullptr, nullptr) ||
                             !ParseCoord(args[2], nullptr, nullptr))) {
      if (error) *error = "click coordinates must be finite numbers";
      return false;
    }
  }
  if (command == "look" &&
      (args.size() != 2 || !ParseFiniteFloat(args[0], nullptr) ||
       !ParseFiniteFloat(args[1], nullptr))) {
    if (error) *error = "look needs two finite numbers";
    return false;
  }
  if (command == "scroll" &&
      (args.size() != 2 || !ParseFiniteFloat(args[0], nullptr) ||
       !ParseFiniteFloat(args[1], nullptr))) {
    if (error) *error = "scroll needs two finite numbers";
    return false;
  }
  if (command == "type" && rest.empty()) {
    if (error) *error = "type needs non-empty text";
    return false;
  }
  if (command == "pad" && !ValidatePadArgs(args, error)) {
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
  for (auto it = timed_mouse_releases_.begin();
       it != timed_mouse_releases_.end();) {
    if (it->second > frame) {
      ++it;
      continue;
    }
    input.HandleMouseButtonCallback(window, it->first, GLFW_RELEASE, 0);
    it = timed_mouse_releases_.erase(it);
  }
  for (auto it = timed_pad_releases_.begin();
       it != timed_pad_releases_.end();) {
    if (it->second > frame) {
      ++it;
      continue;
    }
    input.SetVirtualGamepadButton(it->first, false);
    it = timed_pad_releases_.erase(it);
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
    if (ParseMouseButtonName(args[0], &button)) {
      input.HandleMouseButtonCallback(
          window, button, args[1] == "up" ? GLFW_RELEASE : GLFW_PRESS, 0);
    }
  } else if (command == "move" && args.size() == 2) {
    float x = 0.0f, y = 0.0f;
    bool nx = false, ny = false;
    if (ParseCoord(args[0], &x, &nx) && ParseCoord(args[1], &y, &ny)) {
      const glm::vec2 win =
          hooks.window_size ? hooks.window_size() : glm::vec2(1280.0f, 720.0f);
      if (nx) x *= win.x;
      if (ny) y *= win.y;
      input.HandleCursorEnterCallback(window, 1);
      input.HandleCursorCallback(window, x, y);
    }
  } else if (command == "click" && (args.size() == 1 || args.size() == 3)) {
    int button = GLFW_MOUSE_BUTTON_LEFT;
    if (ParseMouseButtonName(args[0], &button)) {
      if (args.size() == 3) {
        float x = 0.0f, y = 0.0f;
        bool nx = false, ny = false;
        if (ParseCoord(args[1], &x, &nx) && ParseCoord(args[2], &y, &ny)) {
          const glm::vec2 win = hooks.window_size ? hooks.window_size()
                                                  : glm::vec2(1280.0f, 720.0f);
          if (nx) x *= win.x;
          if (ny) y *= win.y;
          input.HandleCursorEnterCallback(window, 1);
          input.HandleCursorCallback(window, x, y);
        }
      }
      input.HandleMouseButtonCallback(window, button, GLFW_PRESS, 0);
      timed_mouse_releases_.push_back({button, frame + 1});
    }
  } else if (command == "look" && args.size() == 2) {
    float dx = 0.0f;
    float dy = 0.0f;
    if (ParseFiniteFloat(args[0], &dx) && ParseFiniteFloat(args[1], &dy)) {
      input.AddFrameCursorDelta(glm::vec2(dx, dy));
    }
  } else if (command == "scroll" && args.size() == 2) {
    float dx = 0.0f, dy = 0.0f;
    if (ParseFiniteFloat(args[0], &dx) && ParseFiniteFloat(args[1], &dy)) {
      input.HandleScrollCallback(window, dx, dy);
    }
  } else if (command == "type" && !rest.empty()) {
    for (char32_t cp : DecodeUtf8(rest)) {
      input.HandleCharCallback(window, static_cast<unsigned int>(cp));
    }
  } else if (command == "pad" && !args.empty()) {
    if (args[0] == "reset") {
      timed_pad_releases_.clear();
      input.ResetVirtualGamepad();
    } else if (args[0] == "button" && args.size() == 3) {
      const int btn = InputManager::GamepadButtonFromName(args[1]);
      if (btn >= 0) {
        if (args[2] == "down") {
          input.SetVirtualGamepadButton(btn, true);
        } else if (args[2] == "up") {
          input.SetVirtualGamepadButton(btn, false);
        } else if (args[2] == "tap") {
          input.SetVirtualGamepadButton(btn, true);
          timed_pad_releases_.push_back({btn, frame + 1});
        }
      }
    } else if (args[0] == "axis" && args.size() == 3) {
      const int axis = InputManager::GamepadAxisFromName(args[1]);
      float val = 0.0f;
      if (axis >= 0 && ParseFiniteFloat(args[2], &val)) {
        input.SetVirtualGamepadAxis(axis, val);
      }
    }
  } else if (command == "release_all") {
    timed_releases_.clear();
    timed_mouse_releases_.clear();
    timed_pad_releases_.clear();
    input.ReleaseAllInputs(window);
  } else if (command == "pause") {
    if (hooks.set_paused) hooks.set_paused(true);
  } else if (command == "resume") {
    if (hooks.set_paused) hooks.set_paused(false);
  } else if (command == "user_input" && args.size() == 1) {
    if (hooks.set_ignore_user_input) {
      hooks.set_ignore_user_input(args[0] == "off");
    }
  } else if (command == "step_req" && args.size() == 1) {
    if (hooks.step_req) hooks.step_req(args[0]);
  } else if (command == "hot_reload_req" && args.size() == 1) {
    if (hooks.hot_reload_req) hooks.hot_reload_req(args[0]);
  } else if (command == "capture" && !args.empty()) {
    uint64_t w = 0, h = 0;
    if (args.size() == 3) {
      ParsePositiveU64(args[1], &w);
      ParsePositiveU64(args[2], &h);
    }
    if (hooks.capture_sized) {
      hooks.capture_sized(args[0], static_cast<uint32_t>(w),
                          static_cast<uint32_t>(h));
    } else if (hooks.capture) {
      hooks.capture(args[0]);
    }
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

bool InputScript::ValidateLiveCommand(const std::string& line,
                                      bool allow_control, std::string* error) {
  if (line.find('\n') != std::string::npos ||
      line.find('\r') != std::string::npos ||
      line.find('\0') != std::string::npos) {
    if (error) *error = "input lines must be single-line commands";
    return false;
  }
  const auto first = line.find_first_not_of(" \t");
  if (first == std::string::npos) {
    if (error) *error = "input lines must not be empty";
    return false;
  }
  std::istringstream words(line);
  std::string command;
  words >> command;
  if (!allow_control) {
    static constexpr const char* kInputOnly[] = {
        "press", "release", "tap",  "hold", "mouse",       "move", "click",
        "look",  "scroll",  "type", "pad",  "release_all", "wait"};
    if (std::find(std::begin(kInputOnly), std::end(kInputOnly), command) ==
        std::end(kInputOnly)) {
      if (error) {
        *error = "input command \"" + command +
                 "\" is not allowed; use press, release, tap, hold, mouse, "
                 "move, click, look, scroll, type, pad, release_all or wait";
      }
      return false;
    }
  }
  std::string rest;
  std::vector<std::string> args;
  return ParseAndValidateCommand(words, true, command, args, rest, error);
}

bool InputScript::ParseLookCommand(const std::string& line, float* dx,
                                   float* dy) {
  std::istringstream words(line);
  std::string command;
  words >> command;
  if (command != "look") return false;
  std::string sx, sy, extra;
  if (!(words >> sx >> sy) || (words >> extra)) return false;
  float x = 0.0f, y = 0.0f;
  if (!ParseFiniteFloat(sx, &x) || !ParseFiniteFloat(sy, &y)) return false;
  if (dx) *dx = x;
  if (dy) *dy = y;
  return true;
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
