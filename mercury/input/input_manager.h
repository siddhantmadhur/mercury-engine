// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

//
// Created by smadhur on 4/22/2026.
//

#ifndef MERCURYENGINE_INPUT_MANAGER_H
#define MERCURYENGINE_INPUT_MANAGER_H
#include <array>
#include <functional>
#include <map>
#include <string>
#include <string_view>
#include <vector>

#include "GLFW/glfw3.h"
#include "glm/vec2.hpp"

namespace Mercury {

struct ImageData;

using Key = int;

enum class MouseButton { kLeft, kRight, kMiddle };

/**
 * @brief Standard OS hardware cursor shapes.
 */
enum class StandardCursor {
  Arrow,
  IBeam,
  Crosshair,
  PointingHand,
  ResizeEW,
  ResizeNS,
  ResizeNWSE,
  ResizeNESW,
  ResizeAll,
  NotAllowed,
};

/**
 * @brief The state of the first connected gamepad (SDL/Xbox layout)
 */
struct GamepadState {
  bool connected = false;
  std::string name;
  bool buttons[15] = {};  // GLFW_GAMEPAD_BUTTON_*
  float axes[6] = {};     // GLFW_GAMEPAD_AXIS_*: sticks -1..1, triggers 0..1
};
enum KeyStatus { kJustPressed = 0, kContinuous = 1, kReleased = 2 };

/**
 * @brief One raw event from this frame, in the order it happened (used by
 * the UI, which needs typed text and every press, not just key states)
 */
struct InputEvent {
  enum class Type { kKey, kChar, kMouseButton, kScroll };
  Type type = Type::kKey;
  int key = 0;     // kKey: GLFW key code
  int action = 0;  // kKey / kMouseButton: GLFW_PRESS, GLFW_RELEASE, GLFW_REPEAT
  int button = 0;  // kMouseButton: 0 left, 1 right, 2 middle
  int mods = 0;    // GLFW_MOD_* bits
  char32_t codepoint = 0;  // kChar
  glm::vec2 scroll{0.0f};  // kScroll
};

/**
 * @brief Get inputs from application
 */
class InputManager {
 public:
  InputManager();
  ~InputManager();
  void Initialize(GLFWwindow* window);
  bool IsPressed(Key k);
  bool IsPressed(MouseButton btn);
  bool IsJustPressed(Key k);
  bool IsJustPressed(MouseButton btn);

  glm::vec2 GetCursorPos();
  // Movement since the last tick.
  glm::vec2 GetCursorDelta();
  // Movement since the last frame, in window pixels (Unity's Mouse.delta).
  glm::vec2 GetFrameCursorDelta() const { return frame_mouse_delta_; }
  glm::vec2 GetFrameScroll() const { return frame_scroll_; }

  // Unity's Cursor.lockState = Locked and Cursor.visible.
  void SetCursorLocked(bool locked);
  bool IsCursorLocked() const { return cursor_locked_; }
  void SyncPlatformCursorLock();
  void SetCursorVisible(bool visible);
  bool IsCursorVisible() const { return cursor_visible_; }

  // Native OS hardware cursor shapes & custom RGBA cursors.
  void SetStandardCursor(StandardCursor cursor);
  void SetCustomCursor(const ImageData& image, int hot_x, int hot_y);
  void ResetCursor();
  void DestroyCursors();
  StandardCursor GetCurrentStandardCursor() const {
    return current_standard_cursor_;
  }
  bool HasCustomCursor() const { return custom_cursor_active_; }
  static int StandardCursorToGlfwShape(StandardCursor cursor);
  static const char* StandardCursorCssName(StandardCursor cursor);
  void SetStandardCursorHook(std::function<void(StandardCursor)> hook);

  // Reads the first gamepad; the application calls this once per frame.
  void PollGamepads();
  const GamepadState& GetGamepad() const { return gamepad_; }

  // Virtual gamepad injection for live/scripted agent control. Once active,
  // virtual state takes precedence over physical polling until
  // ResetVirtualGamepad().
  void SetVirtualGamepadButton(int button, bool down);
  void SetVirtualGamepadAxis(int axis, float value);
  void ResetVirtualGamepad();
  bool HasVirtualGamepad() const { return virtual_gamepad_active_; }
  void SetIgnorePhysicalGamepad(bool ignore) {
    ignore_physical_gamepad_ = ignore;
    if (ignore && !virtual_gamepad_active_) gamepad_ = GamepadState{};
  }
  bool IsPhysicalGamepadIgnored() const { return ignore_physical_gamepad_; }
  static int GamepadButtonFromName(std::string_view name);
  static int GamepadAxisFromName(std::string_view name);
  static const char* GamepadButtonName(int button);
  static const char* GamepadAxisName(int axis);
  // Synthesizes a GLFW/SDL gamepad mapping line for known controllers whose
  // firmware version bytes outpace bundled GLFW mappings (e.g. Xbox Series
  // BLE fw 0x0509+ on macOS). Returns empty string if no mapping matches.
  static std::string BuildGamepadMappingForGuid(std::string_view guid,
                                                std::string_view platform);

  // Live input introspection & cleanup (for agent/LLM step telemetry).
  static std::string KeyName(Key k);
  std::vector<std::string> GetHeldKeyNames() const;
  std::vector<std::string> GetHeldMouseButtons() const;
  void ReleaseAllInputs(GLFWwindow* window);

  void HandleKeyCallback(GLFWwindow* window, int key, int scancode, int action,
                         int mods);

  void HandleCursorCallback(GLFWwindow* window, double xpos, double ypos);

  void HandleScrollCallback(GLFWwindow* window, double xoffset, double yoffset);

  void HandleMouseButtonCallback(GLFWwindow* window, int button, int action,
                                 int mods);

  void HandleCharCallback(GLFWwindow* window, unsigned int codepoint);
  void HandleCursorEnterCallback(GLFWwindow* window, int entered);

  // Events since the last BeginFrame(); the application clears them before
  // polling each frame.
  const std::vector<InputEvent>& GetFrameEvents() const {
    return frame_events_;
  }
  void BeginFrame() {
    frame_events_.clear();
    frame_mouse_delta_ = glm::vec2(0.0f);
    frame_scroll_ = glm::vec2(0.0f);
  }
  // Clears the frame-scoped just-pressed state. The application calls this
  // once per frame, even in headless mode, before polling for new input.
  void BeginFrameFreshPresses() {
    frame_fresh_presses_.clear();
    frame_mouse_btn_fresh_status_.clear();
  }
  // Adds mouse movement as if the cursor moved (scripted input).
  void AddFrameCursorDelta(glm::vec2 delta) { frame_mouse_delta_ += delta; }
  void ClearFrameCursorDelta() { frame_mouse_delta_ = glm::vec2(0.0f); }

  bool IsCursorInWindow() const { return cursor_inside_; }
  // Framebuffer pixels per window coordinate (2 on most HiDPI displays).
  glm::vec2 GetFramebufferScale() const { return framebuffer_scale_; }
  void SetFramebufferScale(glm::vec2 scale) { framebuffer_scale_ = scale; }
  // The monitor's content scale (1 = 96 DPI).
  float GetContentScale() const { return content_scale_; }
  void SetContentScale(float scale) { content_scale_ = scale; }

  // Whether an external editor UI owns the mouse or keyboard this frame; the
  // in-game UI and gameplay input ignore events while it does.
  void SetExternalUICapture(bool mouse, bool keyboard) {
    external_ui_wants_mouse_ = mouse;
    external_ui_wants_keyboard_ = keyboard;
  }
  bool ExternalUIWantsMouse() const { return external_ui_wants_mouse_; }
  bool ExternalUIWantsKeyboard() const { return external_ui_wants_keyboard_; }

  // Direct host event injection (for non-GLFW hosts such as the GPUI editor).
  void InjectKeyEvent(int glfw_key, int action, int mods = 0);
  void InjectCharEvent(char32_t codepoint);
  void InjectMouseButtonEvent(int button, int action, int mods = 0);
  void InjectCursorPos(double xpos, double ypos);
  void InjectScroll(double xoffset, double yoffset);
  void InjectCursorEnter(bool entered);

  static void SetClipboardHooks(std::function<std::string()> get_fn,
                                std::function<void(const std::string&)> set_fn);
  void SetCursorLockHook(std::function<void(bool locked, bool visible)> hook);

  static std::string GetClipboard();
  static void SetClipboard(const std::string& text);

  void ResetFreshPresses();

  float GetScroll();

  bool IsHoveringOnUI();
  void SetHoveringOverUI(bool new_value);

  /**
   * @brief Key code for a name such as "W", "Space", "Up" or "Escape"
   *
   * Case-insensitive. Returns GLFW_KEY_UNKNOWN for names it does not know.
   */
  static Key KeyFromName(std::string_view name);

 private:
  void SetKeyRepeat(Key k);
  void SetKeyDown(Key k);
  void SetKeyUp(Key k);
  std::map<int, bool> key_status_ = {};
  std::map<MouseButton, KeyStatus> mouse_btn_status_ = {};
  // Just-pressed state is split by phase: a press set during a frame is read
  // by frame code, while a press set since the last tick is read by tick code.
  // Only the owner phase clears its own set.
  std::map<MouseButton, KeyStatus> mouse_btn_fresh_status_ = {};
  std::map<MouseButton, KeyStatus> frame_mouse_btn_fresh_status_ = {};
  std::map<int, bool> repeated_keys_ = {};
  std::map<int, bool> fresh_presses_ = {};
  std::map<int, bool> frame_fresh_presses_ = {};
  glm::vec2 mouse_position_ = glm::vec2(0.0);
  glm::vec2 scroll_offset_ = glm::vec2(0.0);
  bool is_hovering_on_ui_ = false;
  glm::vec2 last_mouse_position_;
  std::vector<InputEvent> frame_events_;
  bool cursor_inside_ = true;
  glm::vec2 framebuffer_scale_ = glm::vec2(1.0f);
  float content_scale_ = 1.0f;
  bool external_ui_wants_mouse_ = false;
  bool external_ui_wants_keyboard_ = false;
  GLFWwindow* window_ = nullptr;
  std::function<void(bool locked, bool visible)> cursor_lock_hook_;
  std::function<void(StandardCursor)> standard_cursor_hook_;
  std::array<GLFWcursor*, 10> standard_cursors_ = {};
  GLFWcursor* custom_cursor_ = nullptr;
  StandardCursor current_standard_cursor_ = StandardCursor::Arrow;
  bool custom_cursor_active_ = false;
  bool cursor_applied_ = false;
  glm::vec2 frame_mouse_delta_ = glm::vec2(0.0f);
  glm::vec2 frame_scroll_ = glm::vec2(0.0f);
  bool have_mouse_position_ = false;
  bool cursor_locked_ = false;
  bool cursor_lock_requested_ = false;
  bool was_pointer_locked_ = false;
  bool cursor_visible_ = true;
  GamepadState gamepad_;
  bool virtual_gamepad_active_ = false;
  bool ignore_physical_gamepad_ = false;
  GamepadState virtual_gamepad_;
  bool trigger_calibrated_[16][2] = {};
  std::string logged_gamepad_guid_;
  bool logged_gamepad_raw_fallback_ = false;
};

}  // namespace Mercury

#endif  // MERCURYENGINE_INPUT_MANAGER_H
