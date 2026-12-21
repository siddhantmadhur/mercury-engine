// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

/*
 * application.h
 *
 * Platform layer of the engine: GLFW windowing, input and the frame/tick loop.
 * A graphics backend (currently Vulkan, on Windows and Linux) derives from
 * Application and implements the rendering hooks.
 *
 */

#ifndef MERCURYENGINE_APPLICATION_H
#define MERCURYENGINE_APPLICATION_H
#include <input/input_manager.h>

#include <chrono>
#include <functional>
#include <memory>
#include <optional>
#include <queue>
#include <string>
#include <string_view>

#include "GLFW/glfw3.h"
#include "input/input_script.h"
#include "scene/scene.h"

constexpr int kTicksPerSec = 60;

namespace Mercury {

/**
 * @brief Create a new cross-platform application using GLFW
 *
 * Abstraction to create cross-platform windowing and event handling. In order
 * to actually support every platform this class needs to be extended with the
 * renderer of choice (eg. vulkan)
 *
 * This is easier to do because of the engine relying on a simple Primitive
 * data structure that defines the types of objects needed to be rendered along
 * with the types of shaders required for each backend.
 *
 * @details
 * An Application owns the window and the frame loop, but not the game itself:
 * a @ref Mercury::GameScene holds the world and is stepped by the application.
 * The loop turns real time into two different deltas:
 *
 * - @ref Mercury::GameScene::OnFrame runs once per rendered frame, for camera
 *   movement, animation and UI;
 * - @ref Mercury::GameScene::OnTick runs at the scene's fixed rate
 *   (@ref kTicksPerSec by default), before physics, so simulation is stable
 *   regardless of the frame rate.
 *
 * The usual entry point for a game is @ref Mercury::RunPlayer, which loads a
 * project and creates a @ref Mercury::MapScene. Derive from this class only
 * when you are adding a graphics backend; use `Mercury::DefaultApplication`
 * directly (or derive from its backend) when hosting a custom scene.
 *
 * @par Example
 * @code{.cpp}
 * #include "application/default_application.h"
 *
 * int main() {
 *   Mercury::DefaultApplication app("My Game", 1280, 720);
 *   app.SetGameScene(std::make_unique<MyScene>());  // a GameScene subclass
 *   return app.Run();
 * }
 * @endcode
 *
 * @see Mercury::VulkanApplication, Mercury::GameScene, Mercury::RunPlayer
 */
class Application : public RenderHost {
 public:
  Application(const std::string& window_title, float initial_width = 1280,
              float initial_height = 720);
  virtual ~Application();
  /**
   * Initializes and runs the program only ending once Quit() is ran or window
   * is closed
   * @return status code
   */
  int Run();

  /**
   * @brief Advances simulation and renders a single frame
   */
  void StepFrame();

  /**
   * Runs without creating a GLFW window or swapchain; Vulkan renders solely to
   * offscreen targets that the host (e.g. the Mercury Editor) copies out.
   */
  void EnableHeadlessMode(bool headless = true) { headless_ = headless; }
  bool IsHeadless() const { return headless_; }

  /**
   * @brief True while the active MapScene is waiting for background models
   *
   * The player uses this to keep `--frames` and the input script's frame
   * counter on "map ready" time, so a slow import cannot consume the whole
   * frame budget before the map exists.
   */
  bool IsMapLoading() const;

  /**
   * Initializes the application, renderer, and active scene without entering
   * a blocking GLFW event loop (for external UI event loops).
   */
  bool StartHosted();

  InputManager& GetInputManager();
  const std::string& GetWindowTitle() const { return title_; }
  void SetTitleCallback(std::function<void(const std::string&)> cb) {
    title_callback_ = std::move(cb);
  }

  virtual bool IsDeviceReady() const { return true; }

  /**
   * @brief Quit application window
   */
  void Quit() const;
  bool ShouldQuit() const { return !game_scene_ || game_scene_->ShouldQuit(); }
  int GetExitCode() const { return exit_code_; }

  /**
   * Changes the scene context being displayed. NOT thread-safe!
   */
  void SetGameScene(std::unique_ptr<GameScene>);

  /**
   * Set the cursor
   * @param file_path Filepath to an image containing the cursor data
   */
  void SetPointer(std::string file_path);

 protected:
  /**
   * @brief Runs when the application context is created
   * @return status
   *
   * When implementing a backend this needs to be overloaded with the device
   * context setup. Things like creating shaders, creating resources need to be
   * done here. Make sure to first run the original Initialize function first
   */
  virtual bool Initialize();

  /**
   * @brief Runs after the Application is initialized
   * @return status
   */
  virtual bool OnLoad() = 0;

  /**
   * @brief Runs after the scene is processed and renders the primitives
   *
   * Once the scene is finished running it returns primitives that are then
   * rendered by the backend. Runs once every frame
   */
  virtual void Render() = 0;  // Renders objects

  /**
   * @brief Callback that runs when an application is resized
   * @param width Width after resizing
   * @param height Height after resizing
   *
   * This needs to be modified with per-renderer implementation
   */
  virtual void OnResize(int32_t width, int32_t height);

  // Saves the frame being rendered now to a PNG, for scripted input
  // (MERCURY_INPUT_SCRIPT) and live RPC captures. When width and height are
  // positive, renders directly into an offscreen target at that resolution.
  virtual void RequestCapture(const std::string& file);
  virtual void RequestCaptureSized(const std::string& file, uint32_t width,
                                   uint32_t height);

  // Records a low-res gameplay clip via ffmpeg (MERCURY_INPUT_SCRIPT /
  // MERCURY_RECORD / RPC play_record). `max_frames == 0` records until
  // StopRecording() or shutdown.
  virtual void StartRecording(const std::string& file, uint64_t max_frames,
                              uint32_t width, uint32_t height, uint32_t fps);
  virtual void StopRecording();
  virtual bool IsRecording() const { return false; }

  // True while a requested capture has not been written yet. `quit` waits
  // for this so a script's last-frame capture is not lost.
  virtual bool HasPendingCapture() const { return false; }

  // Dumps requested by the input script are written after this frame's
  // simulation, so they see the results of OnFrame, ticks and physics.
  void WritePendingDumps();

  static void HandleResize(GLFWwindow* window, int32_t width, int32_t height);
  static void HandleKeyCallback(GLFWwindow* window, int key, int scancode,
                                int action, int mods);

  int32_t GetWidth() const;
  int32_t GetHeight() const;
  GLFWwindow* GetWindow() const;
  double GetLastDeltaMs() const { return delta_time_; }
  bool HasInputScript() const { return !input_script_.IsEmpty(); }
  bool IsInRunLoop() const { return in_run_loop_; }
  bool IsPaused() const { return paused_; }
  void SetPaused(bool paused);
  bool IsUserInputIgnored() const { return user_input_ignored_; }
  void SetUserInputIgnored(bool ignored);
  uint64_t GetSimFrames() const { return sim_frames_; }
  double GetSimTimeSeconds() const { return sim_time_sec_; }

 public:
  int GetAverageFps() const override { return average_fps_; }
  void SetWindowTitle(const std::string& title) override;

 protected:
 protected:
  std::unique_ptr<GameScene> game_scene_ = nullptr;
  int average_fps_ = 0;

 private:
  GLFWwindow* window_ = nullptr;
  // Per instance: an editor's scene view and game view each own their input
  // state, and their GLFW callbacks write to their own manager.
  InputManager input_manager_;
  int32_t width_ = 0;
  int32_t height_ = 0;
  std::string title_ = "Mercury";
  bool is_loaded_ = false;
  InputScript input_script_;
  uint64_t script_frame_ = 0;
  bool quit_after_frame_ = false;
  int quit_wait_frames_ = 0;
  int exit_code_ = 0;
  struct PendingDump {
    std::string file;
    std::vector<std::string> nodes;
  };
  std::vector<PendingDump> pending_dumps_;
  std::vector<std::string> pending_input_dumps_;

  // Live input from the RPC play_input tool. PlaySession launches the game
  // with MERCURY_INPUT_STDIN=1 and writes one command per line to its stdin.
  bool stdin_input_ = false;
  std::string stdin_buffer_;
  std::vector<std::string> stdin_lines_;
  void PollLiveInput();

  // MERCURY_STATUS_FILE (set by PlaySession): a small JSON snapshot every
  // few frames, so the editor's play_status can tell a healthy idle game
  // from a hung one.
  std::string status_path_;
  std::chrono::steady_clock::time_point last_status_write_{};
  uint64_t frame_index_ = 0;
  uint64_t sim_frames_ = 0;
  double sim_time_sec_ = 0.0;
  bool paused_ = false;
  bool user_input_ignored_ = false;
  void UpdateWindowTitleDisplay();
  void WriteStatusFile();

  // Active atomic live-control step (RPC play_step -> stdin `step_req`).
  struct ActiveStep {
    std::vector<std::string> initial_inputs;
    std::vector<std::string> input_errors;
    uint32_t total_frames = 0;
    uint32_t remaining_frames = 0;
    uint32_t fixed_fps = 60;
    bool spread_look = true;
    bool has_spread_look = false;
    float per_frame_look_dx = 0.0f;
    float per_frame_look_dy = 0.0f;
    bool wait_map = true;
    bool pause_after = true;
    bool ignore_user_input = true;
    bool inputs_applied = false;
    std::string capture_path;
    uint32_t capture_width = 0;
    uint32_t capture_height = 0;
    bool want_dump = false;
    std::vector<std::string> dump_nodes;
    std::string response_path;
  };
  std::optional<ActiveStep> active_step_;
  void StartStepRequest(const std::string& req_file);
  void HandleHotReloadRequest(const std::string& req_file);
  void FinishActiveStep(const std::string& dump_json,
                        const std::string& dump_error);

  struct CursorImageDeleter {
    void operator()(GLFWimage* image) const noexcept;
  };
  std::unique_ptr<GLFWimage, CursorImageDeleter> current_cursor;
  GLFWcursor* cursor_ = nullptr;

  std::deque<double> fps_sliding_window_;

  double delta_time_ = 0.0f;
  double time_elapsed_ = 0.0f;
  int64_t last_tick_ = 0;
  double time_since_last_tick_ = 0.0f;
  bool headless_ = false;
  bool in_run_loop_ = false;
  std::chrono::steady_clock::time_point start_time_;
  std::function<void(const std::string&)> title_callback_;
};
}  // namespace Mercury

#endif  // MERCURYENGINE_APPLICATION_H
