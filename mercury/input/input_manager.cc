// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

//
// Created by smadhur on 4/22/2026.
//

#include "input_manager.h"

#if defined(__EMSCRIPTEN__)
#include <emscripten.h>
#endif

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <string>
#include <unordered_set>

#include "debugger/debugger.h"
#include "math/time.h"
#include "properties/model.h"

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

bool ParseHexByte(std::string_view s, size_t offset, uint8_t& out) {
  if (offset + 2 > s.size()) return false;
  auto nibble = [](char c) -> int {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return 10 + (c - 'a');
    if (c >= 'A' && c <= 'F') return 10 + (c - 'A');
    return -1;
  };
  const int hi = nibble(s[offset]);
  const int lo = nibble(s[offset + 1]);
  if (hi < 0 || lo < 0) return false;
  out = static_cast<uint8_t>((hi << 4) | lo);
  return true;
}

bool ParseSdlGuidVidPid(std::string_view guid, uint16_t& vid, uint16_t& pid) {
  if (guid.size() != 32) return false;
  uint8_t bytes[16] = {};
  for (size_t i = 0; i < 16; ++i) {
    if (!ParseHexByte(guid, i * 2, bytes[i])) return false;
  }
  // Standard SDL_JoystickGUID layout: bytes 4..5 = vendor (LE),
  // bytes 8..9 = product (LE), bytes 12..13 = firmware version (ignored).
  vid =
      static_cast<uint16_t>(bytes[4] | (static_cast<uint16_t>(bytes[5]) << 8));
  pid =
      static_cast<uint16_t>(bytes[8] | (static_cast<uint16_t>(bytes[9]) << 8));
  return vid != 0 && pid != 0;
}

constexpr const char* CurrentGlfwPlatformName() {
#if defined(__APPLE__)
  return "Mac OS X";
#elif defined(_WIN32)
  return "Windows";
#else
  return "Linux";
#endif
}
}  // namespace

std::string InputManager::BuildGamepadMappingForGuid(
    std::string_view guid, std::string_view platform) {
  uint16_t vid = 0;
  uint16_t pid = 0;
  if (!ParseSdlGuidVidPid(guid, vid, pid)) return {};

  // Microsoft controllers (VID 0x045e) whose firmware revisions outpace
  // bundled GLFW mappings.h, keyed by (VID, PID) ignoring firmware bytes.
  if (vid == 0x045e) {
    // Xbox Series S|X Bluetooth LE (PID 0x0b13, e.g. fw 0x0509+).
    if (pid == 0x0b13 && (platform == "Mac OS X" || platform == "Linux")) {
      return std::string(guid) +
             ",Xbox Series Controller,"
             "a:b0,b:b1,back:b10,dpdown:h0.4,dpleft:h0.8,dpright:h0.2,"
             "dpup:h0.1,guide:b12,leftshoulder:b6,leftstick:b13,"
             "lefttrigger:a5,leftx:a0,lefty:a1,rightshoulder:b7,"
             "rightstick:b14,righttrigger:a4,rightx:a2,righty:a3,"
             "start:b11,x:b3,y:b4,platform:" +
             std::string(platform) + ",\n";
    }
    // Xbox One S|X Bluetooth LE (PID 0x02fd) on macOS.
    if (pid == 0x02fd && platform == "Mac OS X") {
      return std::string(guid) +
             ",Xbox Wireless Controller,"
             "a:b0,b:b1,back:b16,dpdown:h0.4,dpleft:h0.8,dpright:h0.2,"
             "dpup:h0.1,guide:b15,leftshoulder:b6,leftstick:b13,"
             "lefttrigger:a5,leftx:a0,lefty:a1,rightshoulder:b7,"
             "rightstick:b14,righttrigger:a4,rightx:a2,righty:a3,"
             "start:b11,x:b3,y:b4,platform:Mac OS X,\n";
    }
    // Xbox Series S|X USB (PID 0x0b12) on Linux.
    if (pid == 0x0b12 && platform == "Linux") {
      return std::string(guid) +
             ",Xbox Series Controller,"
             "a:b0,b:b1,back:b6,dpdown:h0.4,dpleft:h0.8,dpright:h0.2,"
             "dpup:h0.1,guide:b8,leftshoulder:b4,leftstick:b9,"
             "lefttrigger:a2,leftx:a0,lefty:a1,rightshoulder:b5,"
             "rightstick:b10,righttrigger:a5,rightx:a3,righty:a4,"
             "start:b7,x:b2,y:b3,platform:Linux,\n";
    }
  }
  return {};
}

InputManager::InputManager() {}

InputManager::~InputManager() { DestroyCursors(); }

void InputManager::Initialize(GLFWwindow* window) {
  window_ = window;
  // Apply a cursor mode or shape requested before the window existed.
  if (cursor_locked_ || !cursor_visible_) SetCursorLocked(cursor_locked_);
  if (window_ && !custom_cursor_active_ &&
      current_standard_cursor_ != StandardCursor::Arrow) {
    cursor_applied_ = false;
    SetStandardCursor(current_standard_cursor_);
  }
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

void InputManager::SetStandardCursorHook(
    std::function<void(StandardCursor)> hook) {
  standard_cursor_hook_ = std::move(hook);
}

int InputManager::StandardCursorToGlfwShape(StandardCursor cursor) {
  switch (cursor) {
    case StandardCursor::Arrow:
      return GLFW_ARROW_CURSOR;
    case StandardCursor::IBeam:
      return GLFW_IBEAM_CURSOR;
    case StandardCursor::Crosshair:
      return GLFW_CROSSHAIR_CURSOR;
    case StandardCursor::PointingHand:
      return GLFW_POINTING_HAND_CURSOR;
    case StandardCursor::ResizeEW:
      return GLFW_RESIZE_EW_CURSOR;
    case StandardCursor::ResizeNS:
      return GLFW_RESIZE_NS_CURSOR;
    case StandardCursor::ResizeNWSE:
      return GLFW_RESIZE_NWSE_CURSOR;
    case StandardCursor::ResizeNESW:
      return GLFW_RESIZE_NESW_CURSOR;
    case StandardCursor::ResizeAll:
      return GLFW_RESIZE_ALL_CURSOR;
    case StandardCursor::NotAllowed:
      return GLFW_NOT_ALLOWED_CURSOR;
  }
  return GLFW_ARROW_CURSOR;
}

const char* InputManager::StandardCursorCssName(StandardCursor cursor) {
  switch (cursor) {
    case StandardCursor::Arrow:
      return "default";
    case StandardCursor::IBeam:
      return "text";
    case StandardCursor::Crosshair:
      return "crosshair";
    case StandardCursor::PointingHand:
      return "pointer";
    case StandardCursor::ResizeEW:
      return "ew-resize";
    case StandardCursor::ResizeNS:
      return "ns-resize";
    case StandardCursor::ResizeNWSE:
      return "nwse-resize";
    case StandardCursor::ResizeNESW:
      return "nesw-resize";
    case StandardCursor::ResizeAll:
      return "move";
    case StandardCursor::NotAllowed:
      return "not-allowed";
  }
  return "default";
}

void InputManager::SetStandardCursor(StandardCursor cursor) {
  if (!custom_cursor_active_ && cursor_applied_ &&
      current_standard_cursor_ == cursor) {
    return;
  }
  current_standard_cursor_ = cursor;
  custom_cursor_active_ = false;
  cursor_applied_ = true;
  if (standard_cursor_hook_) {
    standard_cursor_hook_(cursor);
  }
#if defined(__EMSCRIPTEN__)
  const char* css = StandardCursorCssName(cursor);
  EM_ASM(
      {
        if (typeof Module != = 'undefined' && Module.canvas &&
                               Module.canvas.style) {
          Module.canvas.style.cursor = UTF8ToString($0);
        }
      },
      css);
#else
  if (!window_) return;
  const size_t idx = static_cast<size_t>(cursor);
  GLFWcursor* handle = nullptr;
  if (idx < standard_cursors_.size()) {
    if (!standard_cursors_[idx]) {
      standard_cursors_[idx] =
          glfwCreateStandardCursor(StandardCursorToGlfwShape(cursor));
    }
    handle = standard_cursors_[idx];
  }
  glfwSetCursor(window_, handle);
  if (custom_cursor_) {
    glfwDestroyCursor(custom_cursor_);
    custom_cursor_ = nullptr;
  }
#endif
}

void InputManager::SetCustomCursor(const ImageData& image, int hot_x,
                                   int hot_y) {
  if (image.width <= 0 || image.height <= 0) {
    PDebug::warn("Input: SetCustomCursor requires positive image dimensions");
    return;
  }
  const size_t required_bytes =
      static_cast<size_t>(image.width) * static_cast<size_t>(image.height) * 4;
  if (image.pixels.size() < required_bytes) {
    PDebug::warn(
        "Input: SetCustomCursor image buffer too small ({} < {} bytes)",
        image.pixels.size(), required_bytes);
    return;
  }
  hot_x = std::clamp(hot_x, 0, image.width - 1);
  hot_y = std::clamp(hot_y, 0, image.height - 1);

#if defined(__EMSCRIPTEN__)
  custom_cursor_active_ = true;
  cursor_applied_ = true;
#else
  if (!window_) {
    custom_cursor_active_ = true;
    cursor_applied_ = true;
    return;
  }
  std::vector<unsigned char> rgba(image.pixels.begin(),
                                  image.pixels.begin() + required_bytes);
  GLFWimage glfw_image{};
  glfw_image.width = image.width;
  glfw_image.height = image.height;
  glfw_image.pixels = rgba.data();
  GLFWcursor* created = glfwCreateCursor(&glfw_image, hot_x, hot_y);
  if (!created) {
    PDebug::warn("Input: glfwCreateCursor failed ({}x{}, hot={}, {})",
                 image.width, image.height, hot_x, hot_y);
    return;
  }
  glfwSetCursor(window_, created);
  if (custom_cursor_) {
    glfwDestroyCursor(custom_cursor_);
  }
  custom_cursor_ = created;
  custom_cursor_active_ = true;
  cursor_applied_ = true;
#endif
}

void InputManager::ResetCursor() {
  current_standard_cursor_ = StandardCursor::Arrow;
  custom_cursor_active_ = false;
  cursor_applied_ = false;
  if (standard_cursor_hook_) {
    standard_cursor_hook_(StandardCursor::Arrow);
  }
#if defined(__EMSCRIPTEN__)
  EM_ASM({
    if (typeof Module != = 'undefined' && Module.canvas &&
                           Module.canvas.style) {
      Module.canvas.style.cursor = 'default';
    }
  });
#else
  if (window_) {
    glfwSetCursor(window_, nullptr);
  }
  if (custom_cursor_) {
    glfwDestroyCursor(custom_cursor_);
    custom_cursor_ = nullptr;
  }
#endif
}

void InputManager::DestroyCursors() {
#if !defined(__EMSCRIPTEN__)
  if (window_) {
    glfwSetCursor(window_, nullptr);
  }
  if (custom_cursor_) {
    glfwDestroyCursor(custom_cursor_);
    custom_cursor_ = nullptr;
  }
  for (GLFWcursor*& handle : standard_cursors_) {
    if (handle) {
      glfwDestroyCursor(handle);
      handle = nullptr;
    }
  }
#endif
  window_ = nullptr;
  custom_cursor_active_ = false;
  cursor_applied_ = false;
  current_standard_cursor_ = StandardCursor::Arrow;
}

void InputManager::SetClipboardHooks(
    std::function<std::string()> get_fn,
    std::function<void(const std::string&)> set_fn) {
  ClipboardGetter() = std::move(get_fn);
  ClipboardSetter() = std::move(set_fn);
}

void InputManager::PollGamepads() {
  if (virtual_gamepad_active_) {
    gamepad_ = virtual_gamepad_;
    gamepad_.connected = true;
    if (gamepad_.name.empty()) gamepad_.name = "Virtual Gamepad";
    return;
  }
  gamepad_ = GamepadState{};
  if (ignore_physical_gamepad_ || !window_) return;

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
#if !defined(__EMSCRIPTEN__)
    // If GLFW does not recognize this joystick as a gamepad (e.g. newer Xbox
    // Series BLE firmware revision on macOS), synthesize a mapping by (VID,
    // PID) ignoring firmware version bytes before falling back to raw HID.
    if (glfwJoystickPresent(jid) && !glfwJoystickIsGamepad(jid)) {
      if (const char* guid = glfwGetJoystickGUID(jid); guid && *guid) {
        static std::unordered_set<std::string> attempted_guids;
        if (attempted_guids.insert(guid).second) {
          const std::string mapping =
              BuildGamepadMappingForGuid(guid, CurrentGlfwPlatformName());
          if (!mapping.empty()) {
            glfwUpdateGamepadMappings(mapping.c_str());
          }
        }
      }
    }
#endif
    if (!glfwJoystickIsGamepad(jid)) continue;
    GLFWgamepadstate state;
    if (!glfwGetGamepadState(jid, &state)) continue;
    gamepad_.connected = true;
    const char* jname = glfwGetJoystickName(jid);
    gamepad_.name = jname ? jname : "Gamepad";
    const char* guid = glfwGetJoystickGUID(jid);
    const std::string guid_str = guid ? guid : "";
    if (logged_gamepad_guid_ != guid_str || logged_gamepad_raw_fallback_) {
      logged_gamepad_guid_ = guid_str;
      logged_gamepad_raw_fallback_ = false;
      PDebug::log("Input: gamepad '{}' (GUID {}) connected [mapped]",
                  gamepad_.name, guid_str.empty() ? "unknown" : guid_str);
    }
    for (int i = 0; i < 15; i++)
      gamepad_.buttons[i] = state.buttons[i] == GLFW_PRESS;
    for (int i = 0; i < 6; i++) gamepad_.axes[i] = state.axes[i];
    // Triggers report -1..1; normalize to 0..1 with rest calibration.
    gamepad_.axes[GLFW_GAMEPAD_AXIS_LEFT_TRIGGER] =
        normalize_trigger(jid, 0, state.axes[GLFW_GAMEPAD_AXIS_LEFT_TRIGGER]);
    gamepad_.axes[GLFW_GAMEPAD_AXIS_RIGHT_TRIGGER] =
        normalize_trigger(jid, 1, state.axes[GLFW_GAMEPAD_AXIS_RIGHT_TRIGGER]);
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
    if (jname &&
        (std::strstr(jname, "360") || std::strstr(jname, "Xbox") ||
         std::strstr(jname, "X-Box") || std::strstr(jname, "Controller") ||
         std::strstr(jname, "Gamepad"))) {
      chosen_jid = jid;
      break;
    }
    if (chosen_jid < 0) chosen_jid = jid;
  }
  if (chosen_jid < 0) {
    logged_gamepad_guid_.clear();
    logged_gamepad_raw_fallback_ = false;
    for (int j = 0; j < 16; ++j) {
      trigger_calibrated_[j][0] = false;
      trigger_calibrated_[j][1] = false;
    }
    return;
  }

  int axis_count = 0, btn_count = 0, hat_count = 0;
  const float* raw_axes = glfwGetJoystickAxes(chosen_jid, &axis_count);
  const unsigned char* raw_btns =
      glfwGetJoystickButtons(chosen_jid, &btn_count);
  const unsigned char* raw_hats = glfwGetJoystickHats(chosen_jid, &hat_count);
  const char* jname = glfwGetJoystickName(chosen_jid);
  const char* raw_guid = glfwGetJoystickGUID(chosen_jid);
  const std::string raw_guid_str = raw_guid ? raw_guid : "";
  gamepad_.connected = true;
  gamepad_.name = jname ? jname : "Xbox 360 Controller";
  if (logged_gamepad_guid_ != raw_guid_str || !logged_gamepad_raw_fallback_) {
    logged_gamepad_guid_ = raw_guid_str;
    logged_gamepad_raw_fallback_ = true;
    PDebug::warn(
        "Input: gamepad '{}' (GUID {}) has no SDL mapping; falling back to "
        "raw HID layout (buttons/axes may differ)",
        gamepad_.name, raw_guid_str.empty() ? "unknown" : raw_guid_str);
  }

  if (raw_axes) {
    if (axis_count > 0) gamepad_.axes[GLFW_GAMEPAD_AXIS_LEFT_X] = raw_axes[0];
    if (axis_count > 1) gamepad_.axes[GLFW_GAMEPAD_AXIS_LEFT_Y] = raw_axes[1];
    if (axis_count >= 6) {
      // macOS 360Controller / XInput standard: a2=LT, a3=RX, a4=RY, a5=RT
      // or a2=RX, a3=RY, a4=LT, a5=RT; detect Xbox 360 macOS layout if
      // raw_axes[4] stays near +/-1 or 0 while 2/3 look like centered right
      // stick, else map standard.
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
    if (btn_count > 0)
      gamepad_.buttons[GLFW_GAMEPAD_BUTTON_A] = raw_btns[0] == GLFW_PRESS;
    if (btn_count > 1)
      gamepad_.buttons[GLFW_GAMEPAD_BUTTON_B] = raw_btns[1] == GLFW_PRESS;
    if (btn_count > 2)
      gamepad_.buttons[GLFW_GAMEPAD_BUTTON_X] = raw_btns[2] == GLFW_PRESS;
    if (btn_count > 3)
      gamepad_.buttons[GLFW_GAMEPAD_BUTTON_Y] = raw_btns[3] == GLFW_PRESS;
    if (btn_count > 4)
      gamepad_.buttons[GLFW_GAMEPAD_BUTTON_LEFT_BUMPER] =
          raw_btns[4] == GLFW_PRESS;
    if (btn_count > 5)
      gamepad_.buttons[GLFW_GAMEPAD_BUTTON_RIGHT_BUMPER] =
          raw_btns[5] == GLFW_PRESS;
    if (btn_count > 6)
      gamepad_.buttons[GLFW_GAMEPAD_BUTTON_BACK] = raw_btns[6] == GLFW_PRESS;
    if (btn_count > 7)
      gamepad_.buttons[GLFW_GAMEPAD_BUTTON_START] = raw_btns[7] == GLFW_PRESS;
    if (btn_count > 8)
      gamepad_.buttons[GLFW_GAMEPAD_BUTTON_GUIDE] = raw_btns[8] == GLFW_PRESS;
    if (btn_count > 9)
      gamepad_.buttons[GLFW_GAMEPAD_BUTTON_LEFT_THUMB] =
          raw_btns[9] == GLFW_PRESS;
    if (btn_count > 10)
      gamepad_.buttons[GLFW_GAMEPAD_BUTTON_RIGHT_THUMB] =
          raw_btns[10] == GLFW_PRESS;
  }
  if (raw_hats && hat_count > 0) {
    const unsigned char hat = raw_hats[0];
    gamepad_.buttons[GLFW_GAMEPAD_BUTTON_DPAD_UP] = (hat & GLFW_HAT_UP) != 0;
    gamepad_.buttons[GLFW_GAMEPAD_BUTTON_DPAD_RIGHT] =
        (hat & GLFW_HAT_RIGHT) != 0;
    gamepad_.buttons[GLFW_GAMEPAD_BUTTON_DPAD_DOWN] =
        (hat & GLFW_HAT_DOWN) != 0;
    gamepad_.buttons[GLFW_GAMEPAD_BUTTON_DPAD_LEFT] =
        (hat & GLFW_HAT_LEFT) != 0;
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

void InputManager::SetVirtualGamepadButton(int button, bool down) {
  if (button < 0 || button >= 15) return;
  virtual_gamepad_active_ = true;
  virtual_gamepad_.connected = true;
  if (virtual_gamepad_.name.empty()) virtual_gamepad_.name = "Virtual Gamepad";
  virtual_gamepad_.buttons[button] = down;
  gamepad_ = virtual_gamepad_;
}

void InputManager::SetVirtualGamepadAxis(int axis, float value) {
  if (axis < 0 || axis >= 6) return;
  virtual_gamepad_active_ = true;
  virtual_gamepad_.connected = true;
  if (virtual_gamepad_.name.empty()) virtual_gamepad_.name = "Virtual Gamepad";
  if (axis == GLFW_GAMEPAD_AXIS_LEFT_TRIGGER ||
      axis == GLFW_GAMEPAD_AXIS_RIGHT_TRIGGER) {
    virtual_gamepad_.axes[axis] = std::clamp(value, 0.0f, 1.0f);
  } else {
    virtual_gamepad_.axes[axis] = std::clamp(value, -1.0f, 1.0f);
  }
  gamepad_ = virtual_gamepad_;
}

void InputManager::ResetVirtualGamepad() {
  virtual_gamepad_active_ = false;
  virtual_gamepad_ = GamepadState{};
  gamepad_ = GamepadState{};
}

int InputManager::GamepadButtonFromName(std::string_view name) {
  std::string lower(name);
  std::transform(lower.begin(), lower.end(), lower.begin(),
                 [](unsigned char c) { return std::tolower(c); });
  static const std::map<std::string, int> kButtons = {
      {"a", GLFW_GAMEPAD_BUTTON_A},
      {"south", GLFW_GAMEPAD_BUTTON_A},
      {"buttonsouth", GLFW_GAMEPAD_BUTTON_A},
      {"b", GLFW_GAMEPAD_BUTTON_B},
      {"east", GLFW_GAMEPAD_BUTTON_B},
      {"buttoneast", GLFW_GAMEPAD_BUTTON_B},
      {"x", GLFW_GAMEPAD_BUTTON_X},
      {"west", GLFW_GAMEPAD_BUTTON_X},
      {"buttonwest", GLFW_GAMEPAD_BUTTON_X},
      {"y", GLFW_GAMEPAD_BUTTON_Y},
      {"north", GLFW_GAMEPAD_BUTTON_Y},
      {"buttonnorth", GLFW_GAMEPAD_BUTTON_Y},
      {"lb", GLFW_GAMEPAD_BUTTON_LEFT_BUMPER},
      {"l1", GLFW_GAMEPAD_BUTTON_LEFT_BUMPER},
      {"leftshoulder", GLFW_GAMEPAD_BUTTON_LEFT_BUMPER},
      {"leftbumper", GLFW_GAMEPAD_BUTTON_LEFT_BUMPER},
      {"rb", GLFW_GAMEPAD_BUTTON_RIGHT_BUMPER},
      {"r1", GLFW_GAMEPAD_BUTTON_RIGHT_BUMPER},
      {"rightshoulder", GLFW_GAMEPAD_BUTTON_RIGHT_BUMPER},
      {"rightbumper", GLFW_GAMEPAD_BUTTON_RIGHT_BUMPER},
      {"back", GLFW_GAMEPAD_BUTTON_BACK},
      {"select", GLFW_GAMEPAD_BUTTON_BACK},
      {"start", GLFW_GAMEPAD_BUTTON_START},
      {"guide", GLFW_GAMEPAD_BUTTON_GUIDE},
      {"lstick", GLFW_GAMEPAD_BUTTON_LEFT_THUMB},
      {"l3", GLFW_GAMEPAD_BUTTON_LEFT_THUMB},
      {"leftstickpress", GLFW_GAMEPAD_BUTTON_LEFT_THUMB},
      {"rstick", GLFW_GAMEPAD_BUTTON_RIGHT_THUMB},
      {"r3", GLFW_GAMEPAD_BUTTON_RIGHT_THUMB},
      {"rightstickpress", GLFW_GAMEPAD_BUTTON_RIGHT_THUMB},
      {"up", GLFW_GAMEPAD_BUTTON_DPAD_UP},
      {"dpadup", GLFW_GAMEPAD_BUTTON_DPAD_UP},
      {"right", GLFW_GAMEPAD_BUTTON_DPAD_RIGHT},
      {"dpadright", GLFW_GAMEPAD_BUTTON_DPAD_RIGHT},
      {"down", GLFW_GAMEPAD_BUTTON_DPAD_DOWN},
      {"dpaddown", GLFW_GAMEPAD_BUTTON_DPAD_DOWN},
      {"left", GLFW_GAMEPAD_BUTTON_DPAD_LEFT},
      {"dpadleft", GLFW_GAMEPAD_BUTTON_DPAD_LEFT},
  };
  auto it = kButtons.find(lower);
  return it == kButtons.end() ? -1 : it->second;
}

int InputManager::GamepadAxisFromName(std::string_view name) {
  std::string lower(name);
  std::transform(lower.begin(), lower.end(), lower.begin(),
                 [](unsigned char c) { return std::tolower(c); });
  static const std::map<std::string, int> kAxes = {
      {"lx", GLFW_GAMEPAD_AXIS_LEFT_X},
      {"left_x", GLFW_GAMEPAD_AXIS_LEFT_X},
      {"leftx", GLFW_GAMEPAD_AXIS_LEFT_X},
      {"ly", GLFW_GAMEPAD_AXIS_LEFT_Y},
      {"left_y", GLFW_GAMEPAD_AXIS_LEFT_Y},
      {"lefty", GLFW_GAMEPAD_AXIS_LEFT_Y},
      {"rx", GLFW_GAMEPAD_AXIS_RIGHT_X},
      {"right_x", GLFW_GAMEPAD_AXIS_RIGHT_X},
      {"rightx", GLFW_GAMEPAD_AXIS_RIGHT_X},
      {"ry", GLFW_GAMEPAD_AXIS_RIGHT_Y},
      {"right_y", GLFW_GAMEPAD_AXIS_RIGHT_Y},
      {"righty", GLFW_GAMEPAD_AXIS_RIGHT_Y},
      {"lt", GLFW_GAMEPAD_AXIS_LEFT_TRIGGER},
      {"left_trigger", GLFW_GAMEPAD_AXIS_LEFT_TRIGGER},
      {"lefttrigger", GLFW_GAMEPAD_AXIS_LEFT_TRIGGER},
      {"l2", GLFW_GAMEPAD_AXIS_LEFT_TRIGGER},
      {"rt", GLFW_GAMEPAD_AXIS_RIGHT_TRIGGER},
      {"right_trigger", GLFW_GAMEPAD_AXIS_RIGHT_TRIGGER},
      {"righttrigger", GLFW_GAMEPAD_AXIS_RIGHT_TRIGGER},
      {"r2", GLFW_GAMEPAD_AXIS_RIGHT_TRIGGER},
  };
  auto it = kAxes.find(lower);
  return it == kAxes.end() ? -1 : it->second;
}

const char* InputManager::GamepadButtonName(int button) {
  switch (button) {
    case GLFW_GAMEPAD_BUTTON_A:
      return "a";
    case GLFW_GAMEPAD_BUTTON_B:
      return "b";
    case GLFW_GAMEPAD_BUTTON_X:
      return "x";
    case GLFW_GAMEPAD_BUTTON_Y:
      return "y";
    case GLFW_GAMEPAD_BUTTON_LEFT_BUMPER:
      return "lb";
    case GLFW_GAMEPAD_BUTTON_RIGHT_BUMPER:
      return "rb";
    case GLFW_GAMEPAD_BUTTON_BACK:
      return "back";
    case GLFW_GAMEPAD_BUTTON_START:
      return "start";
    case GLFW_GAMEPAD_BUTTON_GUIDE:
      return "guide";
    case GLFW_GAMEPAD_BUTTON_LEFT_THUMB:
      return "lstick";
    case GLFW_GAMEPAD_BUTTON_RIGHT_THUMB:
      return "rstick";
    case GLFW_GAMEPAD_BUTTON_DPAD_UP:
      return "up";
    case GLFW_GAMEPAD_BUTTON_DPAD_RIGHT:
      return "right";
    case GLFW_GAMEPAD_BUTTON_DPAD_DOWN:
      return "down";
    case GLFW_GAMEPAD_BUTTON_DPAD_LEFT:
      return "left";
    default:
      return "unknown";
  }
}

const char* InputManager::GamepadAxisName(int axis) {
  switch (axis) {
    case GLFW_GAMEPAD_AXIS_LEFT_X:
      return "lx";
    case GLFW_GAMEPAD_AXIS_LEFT_Y:
      return "ly";
    case GLFW_GAMEPAD_AXIS_RIGHT_X:
      return "rx";
    case GLFW_GAMEPAD_AXIS_RIGHT_Y:
      return "ry";
    case GLFW_GAMEPAD_AXIS_LEFT_TRIGGER:
      return "lt";
    case GLFW_GAMEPAD_AXIS_RIGHT_TRIGGER:
      return "rt";
    default:
      return "unknown";
  }
}

std::string InputManager::KeyName(Key k) {
  if (k >= GLFW_KEY_A && k <= GLFW_KEY_Z) {
    return std::string(1, static_cast<char>('a' + (k - GLFW_KEY_A)));
  }
  if (k >= GLFW_KEY_0 && k <= GLFW_KEY_9) {
    return std::string(1, static_cast<char>('0' + (k - GLFW_KEY_0)));
  }
  if (k >= GLFW_KEY_F1 && k <= GLFW_KEY_F25) {
    return "f" + std::to_string(1 + (k - GLFW_KEY_F1));
  }
  switch (k) {
    case GLFW_KEY_SPACE:
      return "space";
    case GLFW_KEY_ESCAPE:
      return "escape";
    case GLFW_KEY_ENTER:
      return "enter";
    case GLFW_KEY_TAB:
      return "tab";
    case GLFW_KEY_BACKSPACE:
      return "backspace";
    case GLFW_KEY_UP:
      return "upArrow";
    case GLFW_KEY_DOWN:
      return "downArrow";
    case GLFW_KEY_LEFT:
      return "leftArrow";
    case GLFW_KEY_RIGHT:
      return "rightArrow";
    case GLFW_KEY_LEFT_SHIFT:
      return "leftShift";
    case GLFW_KEY_RIGHT_SHIFT:
      return "rightShift";
    case GLFW_KEY_LEFT_CONTROL:
      return "leftCtrl";
    case GLFW_KEY_RIGHT_CONTROL:
      return "rightCtrl";
    case GLFW_KEY_LEFT_ALT:
      return "leftAlt";
    case GLFW_KEY_RIGHT_ALT:
      return "rightAlt";
    case GLFW_KEY_LEFT_BRACKET:
      return "leftBracket";
    case GLFW_KEY_RIGHT_BRACKET:
      return "rightBracket";
    case GLFW_KEY_MINUS:
      return "minus";
    case GLFW_KEY_EQUAL:
      return "equals";
    case GLFW_KEY_COMMA:
      return "comma";
    case GLFW_KEY_PERIOD:
      return "period";
    case GLFW_KEY_SLASH:
      return "slash";
    case GLFW_KEY_SEMICOLON:
      return "semicolon";
    case GLFW_KEY_APOSTROPHE:
      return "quote";
    case GLFW_KEY_GRAVE_ACCENT:
      return "backquote";
    case GLFW_KEY_BACKSLASH:
      return "backslash";
    default:
      return "key_" + std::to_string(k);
  }
}

std::vector<std::string> InputManager::GetHeldKeyNames() const {
  std::vector<std::string> out;
  for (const auto& [k, down] : key_status_) {
    if (down) out.push_back(KeyName(k));
  }
  return out;
}

std::vector<std::string> InputManager::GetHeldMouseButtons() const {
  std::vector<std::string> out;
  for (const auto& [btn, status] : mouse_btn_status_) {
    if (status == kJustPressed || status == kContinuous) {
      if (btn == MouseButton::kLeft)
        out.push_back("left");
      else if (btn == MouseButton::kRight)
        out.push_back("right");
      else if (btn == MouseButton::kMiddle)
        out.push_back("middle");
    }
  }
  return out;
}

void InputManager::ReleaseAllInputs(GLFWwindow* window) {
  std::vector<int> keys;
  for (const auto& [k, down] : key_status_) {
    if (down) keys.push_back(k);
  }
  for (int k : keys) {
    HandleKeyCallback(window, k, 0, GLFW_RELEASE, 0);
  }
  std::vector<int> buttons;
  for (const auto& [btn, status] : mouse_btn_status_) {
    if (status == kJustPressed || status == kContinuous) {
      if (btn == MouseButton::kLeft)
        buttons.push_back(GLFW_MOUSE_BUTTON_LEFT);
      else if (btn == MouseButton::kRight)
        buttons.push_back(GLFW_MOUSE_BUTTON_RIGHT);
      else if (btn == MouseButton::kMiddle)
        buttons.push_back(GLFW_MOUSE_BUTTON_MIDDLE);
    }
  }
  for (int b : buttons) {
    HandleMouseButtonCallback(window, b, GLFW_RELEASE, 0);
  }
  if (virtual_gamepad_active_) {
    ResetVirtualGamepad();
  }
}

float InputManager::GetScroll() { return this->scroll_offset_.y; }
void InputManager::SetHoveringOverUI(bool new_value) {
  this->is_hovering_on_ui_ = new_value;
}
bool InputManager::IsHoveringOnUI() { return is_hovering_on_ui_; }
void InputManager::SetKeyRepeat(Key k) { repeated_keys_[k] = true; }

}  // namespace Mercury
