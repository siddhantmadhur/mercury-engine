// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

//
// Created by smadhur on 4/22/2026.
//

#include "input_manager.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdlib>
#include <cstring>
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

#if !defined(__EMSCRIPTEN__)
  static bool mappings_loaded = false;
  if (!mappings_loaded) {
    mappings_loaded = true;
    // Ensure wired/wireless Xbox 360 controllers on macOS, Windows, and Linux
    // resolve consistently to GLFW's standard SDL gamepad layout.
    static constexpr const char* kXbox360Mappings =
        "030000005e0400008e02000000000000,Xbox 360 Controller,"
        "a:b0,b:b1,x:b2,y:b3,back:b6,guide:b8,start:b7,"
        "leftstick:b9,rightstick:b10,leftshoulder:b4,rightshoulder:b5,"
        "dpup:h0.1,dpdown:h0.4,dpleft:h0.8,dpright:h0.2,"
        "leftx:a0,lefty:a1,rightx:a3,righty:a4,lefttrigger:a2,righttrigger:a5,"
        "platform:Mac OS X,\n"
        "030000005e0400008e02000014010000,Xbox 360 Controller,"
        "a:b0,b:b1,x:b2,y:b3,back:b6,guide:b8,start:b7,"
        "leftstick:b9,rightstick:b10,leftshoulder:b4,rightshoulder:b5,"
        "dpup:h0.1,dpdown:h0.4,dpleft:h0.8,dpright:h0.2,"
        "leftx:a0,lefty:a1,rightx:a3,righty:a4,lefttrigger:a2,righttrigger:a5,"
        "platform:Linux,\n"
        "030000005e0400008f02000000000000,Xbox 360 Wireless Controller,"
        "a:b0,b:b1,x:b2,y:b3,back:b6,guide:b8,start:b7,"
        "leftstick:b9,rightstick:b10,leftshoulder:b4,rightshoulder:b5,"
        "dpup:h0.1,dpdown:h0.4,dpleft:h0.8,dpright:h0.2,"
        "leftx:a0,lefty:a1,rightx:a3,righty:a4,lefttrigger:a2,righttrigger:a5,"
        "platform:Mac OS X,\n"
        "030000005e0400009102000000000000,Xbox 360 Wireless Receiver,"
        "a:b0,b:b1,x:b2,y:b3,back:b6,guide:b8,start:b7,"
        "leftstick:b9,rightstick:b10,leftshoulder:b4,rightshoulder:b5,"
        "dpup:h0.1,dpdown:h0.4,dpleft:h0.8,dpright:h0.2,"
        "leftx:a0,lefty:a1,rightx:a3,righty:a4,lefttrigger:a2,righttrigger:a5,"
        "platform:Mac OS X,\n"
        "030000005e0400001907000000000000,Xbox 360 Wireless Controller,"
        "a:b0,b:b1,x:b2,y:b3,back:b6,guide:b8,start:b7,"
        "leftstick:b9,rightstick:b10,leftshoulder:b4,rightshoulder:b5,"
        "dpup:h0.1,dpdown:h0.4,dpleft:h0.8,dpright:h0.2,"
        "leftx:a0,lefty:a1,rightx:a3,righty:a4,lefttrigger:a2,righttrigger:a5,"
        "platform:Mac OS X,\n";
    glfwUpdateGamepadMappings(kXbox360Mappings);
  }
#endif

  auto normalize_trigger = [&](int jid, int trig_idx, float raw) {
    // Untouched macOS/Linux triggers sometimes report 0.0 before first pull
    // instead of -1.0; keep 0.0 until the axis leaves center rest.
    if (!trigger_calibrated_[jid][trig_idx]) {
      if (std::abs(raw) < 1e-4f) return 0.0f;
      if (std::abs(raw) > 0.05f) trigger_calibrated_[jid][trig_idx] = true;
    }
    return std::clamp((raw + 1.0f) * 0.5f, 0.0f, 1.0f);
  };

  for (int jid = GLFW_JOYSTICK_1; jid <= GLFW_JOYSTICK_LAST; jid++) {
    if (!glfwJoystickIsGamepad(jid)) continue;
    GLFWgamepadstate state;
    if (!glfwGetGamepadState(jid, &state)) continue;
    gamepad_.connected = true;
    const char* jname = glfwGetJoystickName(jid);
    gamepad_.name = jname ? jname : "Gamepad";
    for (int i = 0; i < 15; i++)
      gamepad_.buttons[i] = state.buttons[i] == GLFW_PRESS;
    for (int i = 0; i < 6; i++) gamepad_.axes[i] = state.axes[i];
    // Triggers report -1..1; normalize to 0..1 with rest calibration.
    gamepad_.axes[GLFW_GAMEPAD_AXIS_LEFT_TRIGGER] = normalize_trigger(
        jid, 0, state.axes[GLFW_GAMEPAD_AXIS_LEFT_TRIGGER]);
    gamepad_.axes[GLFW_GAMEPAD_AXIS_RIGHT_TRIGGER] = normalize_trigger(
        jid, 1, state.axes[GLFW_GAMEPAD_AXIS_RIGHT_TRIGGER]);
    return;
  }

  // Fallback for macOS / raw HID Xbox 360 drivers where GLFW exposes a raw
  // joystick but no SDL_GameControllerDB GUID match.
  int chosen_jid = -1;
  for (int jid = GLFW_JOYSTICK_1; jid <= GLFW_JOYSTICK_LAST; jid++) {
    if (!glfwJoystickPresent(jid)) continue;
    int axis_count = 0, btn_count = 0;
    glfwGetJoystickAxes(jid, &axis_count);
    glfwGetJoystickButtons(jid, &btn_count);
    if (axis_count < 4 || btn_count < 10) continue;
    const char* jname = glfwGetJoystickName(jid);
    if (jname && (std::strstr(jname, "360") || std::strstr(jname, "Xbox") ||
                  std::strstr(jname, "X-Box") || std::strstr(jname, "Controller") ||
                  std::strstr(jname, "Gamepad"))) {
      chosen_jid = jid;
      break;
    }
    if (chosen_jid < 0) chosen_jid = jid;
  }
  if (chosen_jid < 0) {
    for (int j = 0; j < 16; ++j) {
      trigger_calibrated_[j][0] = false;
      trigger_calibrated_[j][1] = false;
    }
    return;
  }

  int axis_count = 0, btn_count = 0, hat_count = 0;
  const float* raw_axes = glfwGetJoystickAxes(chosen_jid, &axis_count);
  const unsigned char* raw_btns = glfwGetJoystickButtons(chosen_jid, &btn_count);
  const unsigned char* raw_hats = glfwGetJoystickHats(chosen_jid, &hat_count);
  const char* jname = glfwGetJoystickName(chosen_jid);
  gamepad_.connected = true;
  gamepad_.name = jname ? jname : "Xbox 360 Controller";

  if (raw_axes) {
    if (axis_count > 0) gamepad_.axes[GLFW_GAMEPAD_AXIS_LEFT_X] = raw_axes[0];
    if (axis_count > 1) gamepad_.axes[GLFW_GAMEPAD_AXIS_LEFT_Y] = raw_axes[1];
    if (axis_count >= 6) {
      // macOS 360Controller / XInput standard: a2=LT, a3=RX, a4=RY, a5=RT
      // or a2=RX, a3=RY, a4=LT, a5=RT; detect Xbox 360 macOS layout if raw_axes[4]
      // stays near +/-1 or 0 while 2/3 look like centered right stick, else map standard.
      gamepad_.axes[GLFW_GAMEPAD_AXIS_RIGHT_X] = raw_axes[2];
      gamepad_.axes[GLFW_GAMEPAD_AXIS_RIGHT_Y] = raw_axes[3];
      gamepad_.axes[GLFW_GAMEPAD_AXIS_LEFT_TRIGGER] =
          normalize_trigger(chosen_jid, 0, raw_axes[4]);
      gamepad_.axes[GLFW_GAMEPAD_AXIS_RIGHT_TRIGGER] =
          normalize_trigger(chosen_jid, 1, raw_axes[5]);
    } else if (axis_count >= 4) {
      gamepad_.axes[GLFW_GAMEPAD_AXIS_RIGHT_X] = raw_axes[2];
      gamepad_.axes[GLFW_GAMEPAD_AXIS_RIGHT_Y] = raw_axes[3];
    }
  }
  if (raw_btns) {
    // Standard Xbox 360 raw button order: A,B,X,Y,LB,RB,Back,Start,Guide,LS,RS
    if (btn_count > 0) gamepad_.buttons[GLFW_GAMEPAD_BUTTON_A] = raw_btns[0] == GLFW_PRESS;
    if (btn_count > 1) gamepad_.buttons[GLFW_GAMEPAD_BUTTON_B] = raw_btns[1] == GLFW_PRESS;
    if (btn_count > 2) gamepad_.buttons[GLFW_GAMEPAD_BUTTON_X] = raw_btns[2] == GLFW_PRESS;
    if (btn_count > 3) gamepad_.buttons[GLFW_GAMEPAD_BUTTON_Y] = raw_btns[3] == GLFW_PRESS;
    if (btn_count > 4) gamepad_.buttons[GLFW_GAMEPAD_BUTTON_LEFT_BUMPER] = raw_btns[4] == GLFW_PRESS;
    if (btn_count > 5) gamepad_.buttons[GLFW_GAMEPAD_BUTTON_RIGHT_BUMPER] = raw_btns[5] == GLFW_PRESS;
    if (btn_count > 6) gamepad_.buttons[GLFW_GAMEPAD_BUTTON_BACK] = raw_btns[6] == GLFW_PRESS;
    if (btn_count > 7) gamepad_.buttons[GLFW_GAMEPAD_BUTTON_START] = raw_btns[7] == GLFW_PRESS;
    if (btn_count > 8) gamepad_.buttons[GLFW_GAMEPAD_BUTTON_GUIDE] = raw_btns[8] == GLFW_PRESS;
    if (btn_count > 9) gamepad_.buttons[GLFW_GAMEPAD_BUTTON_LEFT_THUMB] = raw_btns[9] == GLFW_PRESS;
    if (btn_count > 10) gamepad_.buttons[GLFW_GAMEPAD_BUTTON_RIGHT_THUMB] = raw_btns[10] == GLFW_PRESS;
  }
  if (raw_hats && hat_count > 0) {
    const unsigned char hat = raw_hats[0];
    gamepad_.buttons[GLFW_GAMEPAD_BUTTON_DPAD_UP] = (hat & GLFW_HAT_UP) != 0;
    gamepad_.buttons[GLFW_GAMEPAD_BUTTON_DPAD_RIGHT] = (hat & GLFW_HAT_RIGHT) != 0;
    gamepad_.buttons[GLFW_GAMEPAD_BUTTON_DPAD_DOWN] = (hat & GLFW_HAT_DOWN) != 0;
    gamepad_.buttons[GLFW_GAMEPAD_BUTTON_DPAD_LEFT] = (hat & GLFW_HAT_LEFT) != 0;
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
