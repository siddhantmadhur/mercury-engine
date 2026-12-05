// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

//
// Created by smadhur on 4/22/2026.
//

#include "input_manager.h"

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <string>

#include "math/time.h"

namespace Mercury {
namespace {
std::function<std::string()>& ClipboardGetter() {
  static std::function<std::string()> fn;
  return fn;
}
std::function<void(const std::string&)>& ClipboardSetter() {
  static std::function<void(const std::string&)> fn;
  return fn;
}
}  // namespace

InputManager::InputManager() {}

void InputManager::Initialize(GLFWwindow* window) {
  window_ = window;
  // Apply a cursor mode requested before the window existed.
  if (cursor_locked_ || !cursor_visible_) SetCursorLocked(cursor_locked_);
}

Key InputManager::KeyFromName(std::string_view name) {
  std::string key(name);
  std::transform(key.begin(), key.end(), key.begin(),
                 [](unsigned char c) { return std::toupper(c); });
  if (key.size() == 1) {
    char c = key[0];
    if (c >= 'A' && c <= 'Z') return GLFW_KEY_A + (c - 'A');
    if (c >= '0' && c <= '9') return GLFW_KEY_0 + (c - '0');
  }
  if (key.size() >= 2 && key[0] == 'F') {
    int n = std::atoi(key.c_str() + 1);
    if (n >= 1 && n <= 25) return GLFW_KEY_F1 + (n - 1);
  }
  static const std::map<std::string, Key> kNamed = {
      {"SPACE", GLFW_KEY_SPACE},
      {"ESCAPE", GLFW_KEY_ESCAPE},
      {"ESC", GLFW_KEY_ESCAPE},
      {"ENTER", GLFW_KEY_ENTER},
      {"RETURN", GLFW_KEY_ENTER},
      {"TAB", GLFW_KEY_TAB},
      {"BACKSPACE", GLFW_KEY_BACKSPACE},
      {"UP", GLFW_KEY_UP},
      {"DOWN", GLFW_KEY_DOWN},
      {"LEFT", GLFW_KEY_LEFT},
      {"RIGHT", GLFW_KEY_RIGHT},
      {"SHIFT", GLFW_KEY_LEFT_SHIFT},
      {"LEFT_SHIFT", GLFW_KEY_LEFT_SHIFT},
      {"RIGHT_SHIFT", GLFW_KEY_RIGHT_SHIFT},
      {"CTRL", GLFW_KEY_LEFT_CONTROL},
      {"LEFT_CTRL", GLFW_KEY_LEFT_CONTROL},
      {"RIGHT_CTRL", GLFW_KEY_RIGHT_CONTROL},
      {"ALT", GLFW_KEY_LEFT_ALT},
  };
  auto it = kNamed.find(key);
  return it == kNamed.end() ? GLFW_KEY_UNKNOWN : it->second;
}
bool InputManager::IsPressed(Key k) {
  if (key_status_.contains(k)) {
    return key_status_[k];
  } else {
    return false;
  }
}
bool InputManager::IsJustPressed(Key k) {
  const auto& fresh = Time::InTick() ? fresh_presses_ : frame_fresh_presses_;
  if (fresh.contains(k)) {
    return fresh.at(k);
  }
  return false;
}

bool InputManager::IsPressed(MouseButton btn) {
  if (mouse_btn_status_.contains(btn)) {
    return mouse_btn_status_[btn] == kJustPressed ||
           mouse_btn_status_[btn] == kContinuous;
  }
  return false;
}
bool InputManager::IsJustPressed(MouseButton btn) {
  const auto& fresh =
      Time::InTick() ? mouse_btn_fresh_status_ : frame_mouse_btn_fresh_status_;
  if (fresh.contains(btn)) {
    return fresh.at(btn) == kJustPressed;
  }
  return false;
}

glm::vec2 InputManager::GetCursorDelta() {
  return this->mouse_position_ - this->last_mouse_position_;
}
glm::vec2 InputManager::GetCursorPos() { return this->mouse_position_; }
void InputManager::SetKeyDown(Key k) {
  key_status_[k] = true;
  fresh_presses_[k] = true;
  frame_fresh_presses_[k] = true;
}
void InputManager::SetKeyUp(Key k) {
  // A tap that was pressed and released within one frame still counts as a
  // press; each phase clears its own fresh state when it is done reading it.
  key_status_[k] = false;
  repeated_keys_[k] = false;
}
void InputManager::ResetFreshPresses() {
  fresh_presses_.clear();
  mouse_btn_fresh_status_.clear();
  this->scroll_offset_ = glm::vec2(0.0f);
  this->last_mouse_position_ = GetCursorPos();
}
void InputManager::HandleKeyCallback(GLFWwindow* window, int key, int scancode,
                                     int action, int mods) {
  InputEvent event;
  event.type = InputEvent::Type::kKey;
  event.key = key;
  event.action = action;
  event.mods = mods;
  frame_events_.push_back(event);
  if (action == GLFW_PRESS) {
    SetKeyDown(key);
  } else if (action == GLFW_RELEASE) {
    SetKeyUp(key);
  } else if (action == GLFW_REPEAT) {
    SetKeyRepeat(key);
  }
#if defined(__EMSCRIPTEN__)
  if (cursor_lock_requested_ && action == GLFW_PRESS && window_) {
    if (glfwGetInputMode(window_, GLFW_CURSOR) != GLFW_CURSOR_DISABLED) {
      glfwSetInputMode(window_, GLFW_CURSOR, GLFW_CURSOR_DISABLED);
    }
  }
#endif
}
void InputManager::HandleCursorCallback(GLFWwindow* window, double xpos,
                                        double ypos) {
  const glm::vec2 position(xpos, ypos);
  if (have_mouse_position_) frame_mouse_delta_ += position - mouse_position_;
  have_mouse_position_ = true;
  this->mouse_position_ = position;
}

void InputManager::SetCursorLocked(bool locked) {
  cursor_locked_ = locked;
  cursor_lock_requested_ = locked;
  if (cursor_lock_hook_) {
    cursor_lock_hook_(cursor_locked_, cursor_visible_);
    return;
  }
  if (!window_) window_ = glfwGetCurrentContext();
  if (!window_) return;
  if (locked) {
    glfwSetInputMode(window_, GLFW_CURSOR, GLFW_CURSOR_DISABLED);
#if !defined(__EMSCRIPTEN__)
    if (glfwRawMouseMotionSupported()) {
      glfwSetInputMode(window_, GLFW_RAW_MOUSE_MOTION, GLFW_TRUE);
    }
#endif
  } else {
    glfwSetInputMode(window_, GLFW_CURSOR,
                     cursor_visible_ ? GLFW_CURSOR_NORMAL : GLFW_CURSOR_HIDDEN);
  }
}

void InputManager::SyncPlatformCursorLock() {
#if defined(__EMSCRIPTEN__)
  if (!window_ || cursor_lock_hook_) return;
  const bool actual_locked =
      glfwGetInputMode(window_, GLFW_CURSOR) == GLFW_CURSOR_DISABLED;
  if (actual_locked != was_pointer_locked_) {
    // Discard any synthetic cursor jump emitted by contrib.glfw3 when
    // entering or exiting Pointer Lock (e.g. restoring pre-lock position).
    frame_mouse_delta_ = glm::vec2(0.0f);
    last_mouse_position_ = mouse_position_;
    if (was_pointer_locked_ && !actual_locked) {
      // Browser exited Pointer Lock (e.g. user pressed Escape).
      cursor_locked_ = false;
      cursor_lock_requested_ = false;
    } else if (actual_locked) {
      cursor_locked_ = true;
    }
    was_pointer_locked_ = actual_locked;
  }
#endif
}

void InputManager::SetCursorVisible(bool visible) {
  cursor_visible_ = visible;
  if (!cursor_locked_) SetCursorLocked(false);
}

void InputManager::SetCursorLockHook(
    std::function<void(bool locked, bool visible)> hook) {
  cursor_lock_hook_ = std::move(hook);
}

void InputManager::SetClipboardHooks(
    std::function<std::string()> get_fn,
    std::function<void(const std::string&)> set_fn) {
  ClipboardGetter() = std::move(get_fn);
  ClipboardSetter() = std::move(set_fn);
}

void InputManager::PollGamepads() {
  gamepad_ = GamepadState{};
  if (!window_) return;
  for (int jid = GLFW_JOYSTICK_1; jid <= GLFW_JOYSTICK_LAST; jid++) {
    if (!glfwJoystickIsGamepad(jid)) continue;
    GLFWgamepadstate state;
    if (!glfwGetGamepadState(jid, &state)) continue;
    gamepad_.connected = true;
    for (int i = 0; i < 15; i++)
      gamepad_.buttons[i] = state.buttons[i] == GLFW_PRESS;
    for (int i = 0; i < 6; i++) gamepad_.axes[i] = state.axes[i];
    // Triggers report -1..1; Unity reports 0..1.
    gamepad_.axes[GLFW_GAMEPAD_AXIS_LEFT_TRIGGER] =
        (gamepad_.axes[GLFW_GAMEPAD_AXIS_LEFT_TRIGGER] + 1.0f) * 0.5f;
    gamepad_.axes[GLFW_GAMEPAD_AXIS_RIGHT_TRIGGER] =
        (gamepad_.axes[GLFW_GAMEPAD_AXIS_RIGHT_TRIGGER] + 1.0f) * 0.5f;
    break;
  }
}
void InputManager::HandleScrollCallback(GLFWwindow* window, double xoffset,
                                        double yoffset) {
  this->scroll_offset_ = glm::vec2(xoffset, yoffset);
  frame_scroll_ += glm::vec2(xoffset, yoffset);
  InputEvent event;
  event.type = InputEvent::Type::kScroll;
  event.scroll = glm::vec2(xoffset, yoffset);
  frame_events_.push_back(event);
}

void InputManager::HandleCharCallback(GLFWwindow* window,
                                      unsigned int codepoint) {
  InputEvent event;
  event.type = InputEvent::Type::kChar;
  event.codepoint = static_cast<char32_t>(codepoint);
  frame_events_.push_back(event);
}

void InputManager::HandleCursorEnterCallback(GLFWwindow* window, int entered) {
  cursor_inside_ = entered != 0;
}

std::string InputManager::GetClipboard() {
  if (auto& fn = ClipboardGetter()) return fn();
  const char* text = glfwGetClipboardString(nullptr);
  return text ? text : "";
}

void InputManager::SetClipboard(const std::string& text) {
  if (auto& fn = ClipboardSetter()) {
    fn(text);
    return;
  }
  glfwSetClipboardString(nullptr, text.c_str());
}

void InputManager::InjectKeyEvent(int glfw_key, int action, int mods) {
  HandleKeyCallback(nullptr, glfw_key, 0, action, mods);
}

void InputManager::InjectCharEvent(char32_t codepoint) {
  HandleCharCallback(nullptr, static_cast<unsigned int>(codepoint));
}

void InputManager::InjectMouseButtonEvent(int button, int action, int mods) {
  HandleMouseButtonCallback(nullptr, button, action, mods);
}

void InputManager::InjectCursorPos(double xpos, double ypos) {
  HandleCursorCallback(nullptr, xpos, ypos);
}

void InputManager::InjectScroll(double xoffset, double yoffset) {
  HandleScrollCallback(nullptr, xoffset, yoffset);
}

void InputManager::InjectCursorEnter(bool entered) {
  HandleCursorEnterCallback(nullptr, entered ? 1 : 0);
}
#define GET_ACTION(a) \
  a == GLFW_PRESS ? kJustPressed : a == GLFW_REPEAT ? kContinuous : kReleased
void InputManager::HandleMouseButtonCallback(GLFWwindow* window, int button,
                                             int action, int mods) {
  if (button <= GLFW_MOUSE_BUTTON_MIDDLE) {
    InputEvent event;
    event.type = InputEvent::Type::kMouseButton;
    // GLFW numbers buttons left, right, middle.
    event.button = button;
    event.action = action;
    event.mods = mods;
    frame_events_.push_back(event);
  }
  MouseButton id;
  switch (button) {
    case GLFW_MOUSE_BUTTON_LEFT:
      id = MouseButton::kLeft;
      break;
    case GLFW_MOUSE_BUTTON_RIGHT:
      id = MouseButton::kRight;
      break;
    case GLFW_MOUSE_BUTTON_MIDDLE:
      id = MouseButton::kMiddle;
      break;
    default:
      return;
  }
  mouse_btn_status_[id] = GET_ACTION(action);
  // Only a new press starts a just-pressed state; releases and repeats leave
  // any pending press intact until each phase has had a chance to read it.
  if (action == GLFW_PRESS) {
    mouse_btn_fresh_status_[id] = kJustPressed;
    frame_mouse_btn_fresh_status_[id] = kJustPressed;
  }
#if defined(__EMSCRIPTEN__)
  if (cursor_lock_requested_ &&
      (action == GLFW_PRESS || action == GLFW_RELEASE) && window_) {
    if (glfwGetInputMode(window_, GLFW_CURSOR) != GLFW_CURSOR_DISABLED) {
      glfwSetInputMode(window_, GLFW_CURSOR, GLFW_CURSOR_DISABLED);
    }
  }
#endif
}

float InputManager::GetScroll() { return this->scroll_offset_.y; }
void InputManager::SetHoveringOverUI(bool new_value) {
  this->is_hovering_on_ui_ = new_value;
}
bool InputManager::IsHoveringOnUI() { return is_hovering_on_ui_; }
void InputManager::SetKeyRepeat(Key k) { repeated_keys_[k] = true; }

}  // namespace Mercury
