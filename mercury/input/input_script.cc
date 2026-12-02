// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#include "input_script.h"

#include <GLFW/glfw3.h>

#include <algorithm>
#include <format>
#include <sstream>

#include "debugger/debugger.h"
#include "input/input_actions.h"
#include "input/input_manager.h"
#include "os/filesystem.h"

namespace Mercury {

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
    std::getline(words, step.rest);
    step.rest.erase(0, step.rest.find_first_not_of(" \t"));
    while (!step.rest.empty() &&
           (step.rest.back() == '\r' || step.rest.back() == ' ')) {
      step.rest.pop_back();
    }
    std::istringstream args(step.rest);
    for (std::string arg; args >> arg;) step.args.push_back(arg);
    static const char* kCommands[] = {"press", "release", "tap",  "mouse",
                                      "look",  "hold",    "wait", "capture",
                                      "dump",  "log",     "quit"};
    if (std::find(std::begin(kCommands), std::end(kCommands), step.command) ==
        std::end(kCommands)) {
      if (error)
        *error = std::format("{}: unknown command {}", number, step.command);
      return false;
    }
    if (step.command == "dump" && step.args.empty()) {
      if (error) *error = std::format("{}: dump needs a file path", number);
      return false;
    }
    if ((step.command == "press" || step.command == "release" ||
         step.command == "tap") &&
        (step.args.size() != 1 ||
         KeyFromControl(step.args[0]) == GLFW_KEY_UNKNOWN)) {
      if (error)
        *error = std::format("{}: unknown key \"{}\"", number, step.rest);
      return false;
    }
    if (step.command == "hold" &&
        (step.args.size() != 2 ||
         KeyFromControl(step.args[0]) == GLFW_KEY_UNKNOWN ||
         std::strtoull(step.args[1].c_str(), nullptr, 10) == 0)) {
      if (error)
        *error = std::format(
            "{}: hold needs a known key and a positive frame count", number);
      return false;
    }
    if (step.command == "wait" &&
        (step.args.size() != 1 || step.args[0] != "map")) {
      if (error) *error = std::format("{}: wait needs \"map\"", number);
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
  for (int key : release_next_)
    input.HandleKeyCallback(window, key, 0, GLFW_RELEASE, 0);
  release_next_.clear();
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
    if (command == "tap") release_next_.push_back(key);
  } else if (command == "release") {
    if (args.size() != 1) return;
    input.HandleKeyCallback(window, KeyFromControl(args[0]), 0, GLFW_RELEASE,
                            0);
  } else if (command == "hold") {
    if (args.size() != 2) return;
    const int key = KeyFromControl(args[0]);
    const uint64_t frames = std::strtoull(args[1].c_str(), nullptr, 10);
    input.HandleKeyCallback(window, key, 0, GLFW_PRESS, 0);
    timed_releases_.push_back({key, frame + std::max<uint64_t>(1, frames)});
  } else if (command == "mouse" && args.size() == 2) {
    int button = GLFW_MOUSE_BUTTON_LEFT;
    if (args[0] == "right") button = GLFW_MOUSE_BUTTON_RIGHT;
    if (args[0] == "middle") button = GLFW_MOUSE_BUTTON_MIDDLE;
    input.HandleMouseButtonCallback(
        window, button, args[1] == "up" ? GLFW_RELEASE : GLFW_PRESS, 0);
  } else if (command == "look" && args.size() == 2) {
    input.AddFrameCursorDelta(glm::vec2(std::strtof(args[0].c_str(), nullptr),
                                        std::strtof(args[1].c_str(), nullptr)));
  } else if (command == "capture") {
    if (hooks.capture) hooks.capture(rest);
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
  std::getline(words, rest);
  rest.erase(0, rest.find_first_not_of(" \t"));
  while (!rest.empty() && (rest.back() == '\r' || rest.back() == ' ')) {
    rest.pop_back();
  }
  std::istringstream args(rest);
  std::vector<std::string> argv;
  for (std::string arg; args >> arg;) argv.push_back(arg);

  static const char* kCommands[] = {"press", "release", "tap",  "mouse",
                                    "look",  "hold",    "wait", "capture",
                                    "dump",  "log",     "quit"};
  if (std::find(std::begin(kCommands), std::end(kCommands), command) ==
      std::end(kCommands)) {
    if (error) *error = "unknown input command " + command;
    return false;
  }
  if ((command == "press" || command == "release" || command == "tap") &&
      (argv.size() != 1 || KeyFromControl(argv[0]) == GLFW_KEY_UNKNOWN)) {
    if (error) *error = "unknown key in " + line;
    return false;
  }
  if (command == "hold" &&
      (argv.size() != 2 || KeyFromControl(argv[0]) == GLFW_KEY_UNKNOWN ||
       std::strtoull(argv[1].c_str(), nullptr, 10) == 0)) {
    if (error) *error = "hold needs a known key and a positive frame count";
    return false;
  }
  if (command == "wait" && (argv.size() != 1 || argv[0] != "map")) {
    if (error) *error = "wait needs \"map\"";
    return false;
  }
  if (command == "dump" && argv.empty()) {
    if (error) *error = "dump needs a file path";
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
