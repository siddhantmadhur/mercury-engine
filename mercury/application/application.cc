// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

//
// Created by smadhur on 4/5/2026.
//

#include "application.h"

#include <GLFW/glfw3.h>
#if defined(__EMSCRIPTEN__)
#include <GLFW/emscripten_glfw3.h>
#include <emscripten.h>
#endif

#if defined(_WIN32)
#include <windows.h>
#else
#include <cerrno>
#include <fcntl.h>
#include <unistd.h>
#endif

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <format>
#include <nlohmann/json.hpp>
#include <thread>

#include "debugger/debugger.h"
#include "debugger/profiler.h"
#include "hot_reload/hot_reload_manager.h"
#include "introspection/runtime_dump.h"
#include "os/filesystem.h"
#include "storage/user_storage.h"
#include "properties/texture2d.h"
#include "scene/map_scene.h"

namespace Mercury {

constexpr int kFrametimeSlidingWindowSize = 50;

#if defined(_WIN32)
constexpr const char* kPlatformName = "Windows";
#elif defined(__EMSCRIPTEN__)
constexpr const char* kPlatformName = "Web";
#elif defined(__linux__)
constexpr const char* kPlatformName = "Linux";
#elif defined(__APPLE__)
constexpr const char* kPlatformName = "macOS";
#else
constexpr const char* kPlatformName = "Unknown";
#endif

Application::Application(const std::string& window_title, float initial_width,
                         float initial_height) {
  PDebug::info("==================[ Mercury | {} | {} ]==================",
               window_title, kPlatformName);
  title_ = window_title;
  width_ = initial_width;
  height_ = initial_height;
}

bool Application::IsMapLoading() const {
  const auto* scene = dynamic_cast<const MapScene*>(game_scene_.get());
  return scene && scene->IsMapBusy();
}

bool Application::Initialize() {
  start_time_ = std::chrono::steady_clock::now();
  time_elapsed_ = 0.0;

  if (game_scene_) {
    game_scene_->SetWidth(width_);
    game_scene_->SetHeight(height_);
    game_scene_->SetInputManager(&input_manager_);
    game_scene_->SetRenderHost(this);
  }

  if (headless_) {
    input_manager_.Initialize(nullptr);
    return true;
  }

  if (!glfwInit()) {
    PDebug::error("Could not initialize glfw");
    return false;
  }

  GLFWmonitor* primaryMonitor = glfwGetPrimaryMonitor();
  const GLFWvidmode* videoMode =
      primaryMonitor ? glfwGetVideoMode(primaryMonitor) : nullptr;
  if (videoMode == nullptr) {
    PDebug::warn("Could not query glfw video mode");
  }

  glfwWindowHint(GLFW_SCALE_TO_MONITOR, GLFW_FALSE);

#if defined(__EMSCRIPTEN__)
  glfwWindowHint(GLFW_CLIENT_API, GLFW_OPENGL_ES_API);
  glfwWindowHint(GLFW_CONTEXT_VERSION_MAJOR, 3);
  glfwWindowHint(GLFW_CONTEXT_VERSION_MINOR, 0);
#else
  glfwWindowHint(GLFW_CLIENT_API, GLFW_NO_API);
#endif
  // glfwWindowHint(GLFW_DOUBLEBUFFER, GLFW_FALSE);

  PDebug::info("Creating window: {}", title_);
  window_ = glfwCreateWindow(width_, height_, title_.c_str(), nullptr, nullptr);
  if (window_ == nullptr) {
    PDebug::error("GLFW: could not create window.");
    glfwTerminate();
    return false;
  }

#if defined(__EMSCRIPTEN__)
  glfwMakeContextCurrent(window_);
  emscripten::glfw3::MakeCanvasResizable(window_, "window");
  int fb_w = 0, fb_h = 0;
  glfwGetFramebufferSize(window_, &fb_w, &fb_h);
  if (fb_w > 0 && fb_h > 0) OnResize(fb_w, fb_h);
#else
  if (videoMode != nullptr && glfwGetPlatform() != GLFW_PLATFORM_WAYLAND) {
    const int32_t windowLeft = videoMode->width / 2 - width_ / 2;
    const int32_t windowTop = videoMode->height / 2 - height_ / 2;
    glfwSetWindowPos(window_, windowLeft, windowTop);
  }
  int fb_w = 0, fb_h = 0;
  glfwGetFramebufferSize(window_, &fb_w, &fb_h);
  if (fb_w > 0 && fb_h > 0) OnResize(fb_w, fb_h);
#endif

  glfwSetWindowUserPointer(window_, this);
  glfwSetFramebufferSizeCallback(window_, HandleResize);
  input_manager_.Initialize(window_);

  glfwSetKeyCallback(window_, HandleKeyCallback);
  // Each callback finds its own Application (and so its own input manager)
  // through the window's user pointer. Real user input is ignored while an
  // agent/LLM owns live control so human mouse/keyboard bumps never conflict.
  glfwSetCursorPosCallback(
      window_, [](GLFWwindow* win, double xpos, double ypos) {
        auto* app = static_cast<Application*>(glfwGetWindowUserPointer(win));
        if (app && !app->IsUserInputIgnored()) {
          app->input_manager_.HandleCursorCallback(win, xpos, ypos);
        }
      });

  glfwSetScrollCallback(
      window_, [](GLFWwindow* win, double xoffset, double yoffset) {
        auto* app = static_cast<Application*>(glfwGetWindowUserPointer(win));
        if (app && !app->IsUserInputIgnored()) {
          app->input_manager_.HandleScrollCallback(win, xoffset, yoffset);
        }
      });

  glfwSetMouseButtonCallback(window_, [](GLFWwindow* win, int button,
                                         int action, int mods) {
    auto* app = static_cast<Application*>(glfwGetWindowUserPointer(win));
    if (app && !app->IsUserInputIgnored()) {
      app->input_manager_.HandleMouseButtonCallback(win, button, action, mods);
    }
  });

  glfwSetCharCallback(window_, [](GLFWwindow* win, unsigned int codepoint) {
    auto* app = static_cast<Application*>(glfwGetWindowUserPointer(win));
    if (app && !app->IsUserInputIgnored()) {
      app->input_manager_.HandleCharCallback(win, codepoint);
    }
  });

  glfwSetCursorEnterCallback(window_, [](GLFWwindow* win, int entered) {
    auto* app = static_cast<Application*>(glfwGetWindowUserPointer(win));
    if (app && !app->IsUserInputIgnored()) {
      app->input_manager_.HandleCursorEnterCallback(win, entered);
    }
  });

  return true;
}

void Application::StepFrame() {
  if (!game_scene_) return;
  if (!IsDeviceReady()) {
    if (!headless_) glfwPollEvents();
    return;
  }

  Profiler::BeginFrame();
  const auto now = std::chrono::steady_clock::now();
  const double current_time =
      std::chrono::duration<double, std::milli>(now - start_time_).count();
  auto frametime = current_time - time_elapsed_;
  delta_time_ = frametime;
  // Scripted input and benchmarks replay the same way however fast frames
  // render.
  if (!input_script_.IsEmpty()) delta_time_ = 1000.0 / 60.0;
  if (Profiler::FixedDeltaMs() > 0.0) delta_time_ = Profiler::FixedDeltaMs();
  time_elapsed_ = current_time;

  {  // FPS logic
    fps_sliding_window_.push_front(frametime);

    if (fps_sliding_window_.size() > kFrametimeSlidingWindowSize) {
      fps_sliding_window_.pop_back();
    }

    double total = 0;
    for (int i = 0; i < fps_sliding_window_.size(); i++) {
      total += fps_sliding_window_[i];
    }
    double average = total / fps_sliding_window_.size();
    average_fps_ =
        average > 0.0 ? static_cast<int>(std::round(1000.0 / average)) : 0;
  }

  const double frametime_for_tick = frametime;
  (void)frametime_for_tick;

  // Each frame consumes its own just-pressed state, even in headless mode
  // where BeginFrame() (and glfwPollEvents()) is skipped.
  // On Emscripten, DOM input callbacks run asynchronously between
  // requestAnimationFrame calls, so preserve accumulated events/deltas until
  // the end of StepFrame().
#if !defined(__EMSCRIPTEN__)
  input_manager_.BeginFrameFreshPresses();
#endif
  if (!headless_) {
    MERCURY_PROFILE_SCOPE_CAT("poll_events", "input");
#if !defined(__EMSCRIPTEN__)
    input_manager_.BeginFrame();
#endif
    glfwPollEvents();
    input_manager_.SyncPlatformCursorLock();
    int window_w = 0, window_h = 0, fb_w = 0, fb_h = 0;
    glfwGetWindowSize(window_, &window_w, &window_h);
    glfwGetFramebufferSize(window_, &fb_w, &fb_h);
    if (window_w > 0 && window_h > 0) {
      input_manager_.SetFramebufferScale(
          glm::vec2(float(fb_w) / window_w, float(fb_h) / window_h));
    }
    float content_x = 1.0f, content_y = 1.0f;
    glfwGetWindowContentScale(window_, &content_x, &content_y);
    input_manager_.SetContentScale(content_x);
    input_manager_.PollGamepads();
  }
  InputScript::Hooks hooks;
  hooks.capture = [this](const std::string& file) { RequestCapture(file); };
  hooks.capture_sized = [this](const std::string& file, uint32_t w,
                               uint32_t h) { RequestCaptureSized(file, w, h); };
  hooks.record_start = [this](const std::string& file, uint64_t max_frames,
                              uint32_t width, uint32_t height, uint32_t fps) {
    StartRecording(file, max_frames, width, height, fps);
  };
  hooks.record_stop = [this] { StopRecording(); };
  hooks.dump = [this](const std::string& file,
                      const std::vector<std::string>& nodes) {
    pending_dumps_.push_back(PendingDump{file, nodes});
  };
  hooks.dump_input = [this](const std::string& file) {
    pending_input_dumps_.push_back(file);
  };
  hooks.assert_gamepad = [this](uint64_t frame,
                                const InputScript::GamepadAssertion&,
                                bool passed, const std::string& diagnostic) {
    if (!passed) {
      PDebug::error("Input script assert_gamepad failed at frame {}: {}", frame,
                    diagnostic);
      if (exit_code_ == 0) exit_code_ = 1;
      quit_after_frame_ = true;
    }
  };
  hooks.quit = [this] { quit_after_frame_ = true; };
  hooks.map_loading = [this] { return IsMapLoading(); };
  hooks.set_paused = [this](bool p) { SetPaused(p); };
  hooks.set_ignore_user_input = [this](bool ignored) {
    SetUserInputIgnored(ignored);
  };
  hooks.step_req = [this](const std::string& req_file) {
    StartStepRequest(req_file);
  };
  hooks.hot_reload_req = [this](const std::string& req_file) {
    HandleHotReloadRequest(req_file);
  };
  hooks.window_size = [this]() {
    return glm::vec2(static_cast<float>(std::max(1, width_)),
                     static_cast<float>(std::max(1, height_)));
  };

  const bool map_loading = IsMapLoading();
  const uint64_t live_frame =
      input_script_.IsEmpty() ? sim_frames_ : script_frame_;
  PollLiveInput();
  for (const std::string& line : stdin_lines_) {
    std::string error;
    if (!input_script_.ApplyLiveLine(line, live_frame, input_manager_, window_,
                                     hooks, &error)) {
      PDebug::warn("Live input: {}", error);
    }
  }
  stdin_lines_.clear();

  // Determine whether simulation advances this frame:
  //  - If an ActiveStep is running with remaining_frames > 0, advance with
  //    deterministic fixed_fps timestep (pausing step countdown during async
  //    map loads when wait_map is true).
  //  - If an ActiveStep has total_frames == 0, apply its inputs and observe
  //    without advancing simulation.
  //  - If paused_ is true (and no active step, and map finished loading),
  //    freeze simulation while keeping window events, captures, and dumps live!
  const bool step_zero_observe =
      active_step_.has_value() && active_step_->total_frames == 0;
  const bool step_waiting_map =
      active_step_.has_value() && active_step_->wait_map && map_loading;
  const bool sim_frozen =
      step_zero_observe ||
      (paused_ && !active_step_.has_value() && !map_loading && sim_frames_ > 0);

  if (active_step_.has_value() && !step_waiting_map) {
    if (!active_step_->inputs_applied) {
      for (const std::string& line : active_step_->initial_inputs) {
        std::string err;
        if (!input_script_.ApplyLiveLine(line, sim_frames_, input_manager_,
                                         window_, hooks, &err)) {
          active_step_->input_errors.push_back(err);
        }
      }
      active_step_->inputs_applied = true;
    }
    if (!step_zero_observe) {
      delta_time_ = 1000.0 / static_cast<double>(active_step_->fixed_fps);
      if (active_step_->has_spread_look) {
        input_manager_.AddFrameCursorDelta(glm::vec2(
            active_step_->per_frame_look_dx, active_step_->per_frame_look_dy));
      }
    }
  }

  std::string step_dump_json;
  std::string step_dump_error;
  bool finish_step_after_render = false;

  if (!sim_frozen) {
    const uint64_t current_script_frame = script_frame_;
    if (!input_script_.IsEmpty()) {
      // Script frames count from "map ready": a background model import must
      // not consume the --frames budget or the script's timeline.
      if (!map_loading) {
        input_script_.Apply(current_script_frame, input_manager_, window_,
                            hooks);
        script_frame_++;
      }
    }
    const uint64_t active_live_frame =
        input_script_.IsEmpty() ? sim_frames_ : current_script_frame;
    input_script_.ApplyLiveFrame(active_live_frame, input_manager_, window_,
                                 hooks);

    const int tick_rate = std::max(1, game_scene_->GetTicksPerSecond());
    const double kTickMs = 1000.0 / tick_rate;
    time_since_last_tick_ += delta_time_;

    {
      MERCURY_PROFILE_SCOPE("update");
      UserStorage::Tick();
      game_scene_->OnFrame(delta_time_);
    }
    // Run every tick that is due (Unity runs several FixedUpdates when a frame
    // takes long), but never more than a few so a stall cannot snowball.
    int ticks_run = 0;
    while (time_since_last_tick_ >= kTickMs && ticks_run < 5) {
      {
        MERCURY_PROFILE_SCOPE_CAT("on_tick", "script");
        game_scene_->OnTickBegin();
        game_scene_->OnTick(kTickMs);
      }
      {
        MERCURY_PROFILE_SCOPE_CAT("physics_step", "physics");
        game_scene_->SimulatePhysics(1);
      }
      input_manager_.ResetFreshPresses();
      time_since_last_tick_ -= kTickMs;
      ticks_run++;
    }
    Profiler::SetCounter(
        "entities", static_cast<double>(game_scene_->GetRegistry().alive()));
    if (time_since_last_tick_ > kTickMs)
      time_since_last_tick_ = std::fmod(time_since_last_tick_, kTickMs);

    float alpha = static_cast<float>(time_since_last_tick_ / kTickMs);
    alpha = std::clamp(alpha, 0.0f, 1.0f);
    {
      MERCURY_PROFILE_SCOPE("process_on_frame");
      game_scene_->ProcessOnFrame(alpha);
    }

    if (!map_loading) {
      sim_frames_++;
      sim_time_sec_ += delta_time_ / 1000.0;
    }

    if (active_step_.has_value() && !step_waiting_map) {
      if (active_step_->remaining_frames > 0) {
        active_step_->remaining_frames--;
      }
      if (active_step_->remaining_frames == 0) {
        finish_step_after_render = true;
      }
    }
  } else if (step_zero_observe) {
    finish_step_after_render = true;
  }

  if (finish_step_after_render && active_step_.has_value()) {
    if (active_step_->want_dump) {
      if (auto* map_scene = dynamic_cast<MapScene*>(game_scene_.get())) {
        step_dump_json = introspection::DumpSceneJson(
            *map_scene, active_step_->dump_nodes, &step_dump_error);
      } else {
        step_dump_error = "the active scene is not a map scene";
      }
    }
    if (!active_step_->capture_path.empty()) {
      RequestCaptureSized(active_step_->capture_path,
                          active_step_->capture_width,
                          active_step_->capture_height);
    }
    paused_ = active_step_->pause_after;
  }

  // After all scene work for this frame (including ticks and physics). A
  // `quit` on the same script frame only takes effect at the end of
  // StepFrame, so it cannot suppress the dump.
  WritePendingDumps();

  // A minimized window has a 0x0 framebuffer, which most backends cannot create
  // swapchains or targets for.
  if (!headless_ && window_) {
    int framebuffer_width = 0;
    int framebuffer_height = 0;
    glfwGetFramebufferSize(window_, &framebuffer_width, &framebuffer_height);
    if (framebuffer_width == 0 || framebuffer_height == 0) {
#if defined(__EMSCRIPTEN__)
      input_manager_.BeginFrameFreshPresses();
      input_manager_.BeginFrame();
#else
      glfwWaitEventsTimeout(0.05);
#endif
      Profiler::EndFrame();
      return;
    }
  }

  // The benchmark is done: a screenshot of this frame if asked for, then quit.
  if (Profiler::BenchFinished() && !quit_after_frame_) {
    if (!os::HasMounts()) {
      if (const char* capture = std::getenv("MERCURY_BENCH_CAPTURE"))
        RequestCapture(capture);
    }
    quit_after_frame_ = true;
  }
  {
    MERCURY_PROFILE_SCOPE("render");
    Render();
  }
  if (finish_step_after_render && active_step_.has_value()) {
    FinishActiveStep(step_dump_json, step_dump_error);
  }
  Profiler::EndFrame();
#if defined(__EMSCRIPTEN__)
  input_manager_.BeginFrameFreshPresses();
  input_manager_.BeginFrame();
#else
  if (headless_) {
    // Hosted UI (e.g. the editor) injects input between StepFrame() calls;
    // clear per-frame deltas only after this frame has finished consuming them.
    input_manager_.BeginFrame();
  }
#endif
  frame_index_++;
  if (!status_path_.empty()) {
    const auto status_now = std::chrono::steady_clock::now();
    if (finish_step_after_render ||
        last_status_write_.time_since_epoch().count() == 0 ||
        (status_now - last_status_write_) >= std::chrono::milliseconds(250)) {
      WriteStatusFile();
    }
  }
  if (sim_frozen && !finish_step_after_render && !HasPendingCapture() &&
      !quit_after_frame_) {
    // Avoid busy-spinning the GPU/CPU at thousands of FPS while paused.
    std::this_thread::sleep_for(std::chrono::milliseconds(8));
  }
  if (quit_after_frame_) {
    WriteStatusFile();
    // Give a pending capture a few frames to finish writing, then quit
    // anyway: a capture that can never be produced (no camera, an
    // unsupported backend) must not hold the process open forever.
    if (!HasPendingCapture() || quit_wait_frames_++ >= 3) {
      if (IsRecording()) StopRecording();
      Quit();
    }
  }
}

void Application::RequestCapture(const std::string& file) {
  PDebug::warn("This renderer cannot save captures ({})", file);
}

void Application::RequestCaptureSized(const std::string& file,
                                      uint32_t /*width*/, uint32_t /*height*/) {
  RequestCapture(file);
}

void Application::SetPaused(bool paused) {
  if (paused_ == paused) return;
  paused_ = paused;
  PDebug::info("Simulation {}", paused_ ? "paused" : "resumed");
  WriteStatusFile();
}

void Application::UpdateWindowTitleDisplay() {
  if (!window_) return;
  const std::string shown =
      user_input_ignored_ ? (title_ + " [LLM Control]") : title_;
  glfwSetWindowTitle(window_, shown.c_str());
}

void Application::SetUserInputIgnored(bool ignored) {
  if (user_input_ignored_ == ignored) return;
  user_input_ignored_ = ignored;
  if (ignored) {
    // Release any keys/buttons the user happened to hold before agent takeover.
    input_manager_.ReleaseAllInputs(window_);
  }
  input_manager_.SetIgnorePhysicalGamepad(ignored);
  UpdateWindowTitleDisplay();
  PDebug::info("User input {}",
               ignored ? "ignored (LLM control active)" : "restored");
  WriteStatusFile();
}

void Application::StartStepRequest(const std::string& req_file) {
  auto* map_scene = dynamic_cast<MapScene*>(game_scene_.get());
  const auto project = map_scene ? map_scene->GetProject() : nullptr;
  fs::path resolved(req_file);
  if (project) {
    resolved = project->Resolve(req_file);
    if (resolved.empty()) {
      PDebug::error("step_req skipped: path {} escapes the project root",
                    req_file);
      return;
    }
  }
  const auto text = os::ReadText(resolved);
  if (!text) {
    PDebug::error("step_req: could not read {}", resolved.string());
    return;
  }
  const nlohmann::json doc = nlohmann::json::parse(*text, nullptr, false);
  if (doc.is_discarded() || !doc.is_object()) {
    PDebug::error("step_req: invalid JSON in {}", resolved.string());
    return;
  }

  ActiveStep step;
  step.total_frames = std::min<uint32_t>(doc.value("frames", 1u), 1800u);
  step.remaining_frames = step.total_frames;
  step.fixed_fps = std::clamp<uint32_t>(doc.value("fixed_fps", 60u), 10u, 240u);
  step.spread_look = doc.value("spread_look", true);
  step.wait_map = doc.value("wait_map", true);
  step.pause_after = doc.value("pause_after", true);
  step.ignore_user_input = doc.value("ignore_user_input", true);
  SetUserInputIgnored(step.ignore_user_input);
  step.capture_path = doc.value("capture_path", std::string{});
  step.capture_width = doc.value("capture_width", 0u);
  step.capture_height = doc.value("capture_height", 0u);
  step.want_dump = doc.value("want_dump", false);
  step.response_path = doc.value("response_path", std::string{});

  if (doc.contains("dump_nodes") && doc.at("dump_nodes").is_array()) {
    for (const auto& item : doc.at("dump_nodes")) {
      if (item.is_string()) {
        const std::string path = item.get<std::string>();
        if (path == "*") {
          step.dump_nodes.clear();
          break;
        }
        step.dump_nodes.push_back(path);
      }
    }
  }

  float total_look_dx = 0.0f;
  float total_look_dy = 0.0f;
  if (doc.contains("inputs") && doc.at("inputs").is_array()) {
    for (const auto& item : doc.at("inputs")) {
      if (!item.is_string()) continue;
      const std::string line = item.get<std::string>();
      float dx = 0.0f, dy = 0.0f;
      if (step.spread_look && step.total_frames > 1 &&
          InputScript::ParseLookCommand(line, &dx, &dy)) {
        total_look_dx += dx;
        total_look_dy += dy;
        step.has_spread_look = true;
      } else {
        step.initial_inputs.push_back(line);
      }
    }
  }
  if (step.has_spread_look && step.total_frames > 0) {
    step.per_frame_look_dx =
        total_look_dx / static_cast<float>(step.total_frames);
    step.per_frame_look_dy =
        total_look_dy / static_cast<float>(step.total_frames);
  }
  active_step_ = std::move(step);
}

void Application::HandleHotReloadRequest(const std::string& req_file) {
  auto* map_scene = dynamic_cast<MapScene*>(game_scene_.get());
  if (!map_scene) {
    PDebug::error("hot_reload_req skipped: active scene is not a MapScene");
    return;
  }
  const auto project = map_scene->GetProject();
  fs::path resolved(req_file);
  if (project) {
    resolved = project->Resolve(req_file);
    if (resolved.empty()) {
      PDebug::error("hot_reload_req skipped: path {} escapes project root",
                    req_file);
      return;
    }
  }
  const auto text = os::ReadText(resolved);
  if (!text) {
    PDebug::error("hot_reload_req: could not read {}", resolved.string());
    return;
  }
  const nlohmann::json doc = nlohmann::json::parse(*text, nullptr, false);
  if (doc.is_discarded() || !doc.is_object()) {
    PDebug::error("hot_reload_req: invalid JSON in {}", resolved.string());
    return;
  }
  const std::string response_rel = doc.value("response_path", std::string{});
  const std::string response_json =
      map_scene->HotReload().HandleRequestJson(*text);
  if (!response_rel.empty()) {
    fs::path resp_path(response_rel);
    if (project) {
      resp_path = project->Resolve(response_rel);
      if (resp_path.empty()) {
        PDebug::error("hot_reload_req: response_path {} escapes project root",
                      response_rel);
        return;
      }
    }
    os::WriteFileAtomic(resp_path, response_json + "\n");
  }
  WriteStatusFile();
}

void Application::FinishActiveStep(const std::string& dump_json,
                                   const std::string& dump_error) {
  if (!active_step_.has_value()) return;
  const ActiveStep step = std::move(*active_step_);
  active_step_.reset();

  if (step.response_path.empty()) return;
  auto* map_scene = dynamic_cast<MapScene*>(game_scene_.get());
  const auto project = map_scene ? map_scene->GetProject() : nullptr;
  fs::path resp_path(step.response_path);
  if (project) {
    resp_path = project->Resolve(step.response_path);
    if (resp_path.empty()) {
      PDebug::error("step_req: response_path {} escapes project root",
                    step.response_path);
      return;
    }
  }

  const glm::vec2 cursor = input_manager_.GetCursorPos();
  nlohmann::json res = {
      {"ok", true},
      {"frames_stepped", step.total_frames},
      {"frame", frame_index_ + 1},
      {"sim_frames", sim_frames_},
      {"sim_time", sim_time_sec_},
      {"paused", paused_},
      {"user_input_ignored", user_input_ignored_},
      {"map_loading", IsMapLoading()},
      {"window_width", width_},
      {"window_height", height_},
      {"held_keys", input_manager_.GetHeldKeyNames()},
      {"held_mouse", input_manager_.GetHeldMouseButtons()},
      {"cursor", {cursor.x, cursor.y}},
  };
  if (input_manager_.HasVirtualGamepad()) {
    const GamepadState& gp = input_manager_.GetGamepad();
    res["gamepad"] = {
        {"connected", gp.connected},
        {"axes",
         {gp.axes[0], gp.axes[1], gp.axes[2], gp.axes[3], gp.axes[4],
          gp.axes[5]}},
    };
  }
  if (!step.input_errors.empty()) {
    res["input_errors"] = step.input_errors;
  }
  if (!step.capture_path.empty()) {
    fs::path cap_abs(step.capture_path);
    if (project) cap_abs = project->Resolve(step.capture_path);
    std::error_code ec;
    const uintmax_t bytes = (!cap_abs.empty() && fs::exists(cap_abs, ec) && !ec)
                                ? fs::file_size(cap_abs, ec)
                                : 0;
    const uint32_t out_w = step.capture_width > 0
                               ? step.capture_width
                               : static_cast<uint32_t>(std::max(0, width_));
    const uint32_t out_h = step.capture_height > 0
                               ? step.capture_height
                               : static_cast<uint32_t>(std::max(0, height_));
    res["capture"] = {
        {"path", step.capture_path},
        {"absolute_path", cap_abs.string()},
        {"bytes", bytes},
        {"width", out_w},
        {"height", out_h},
    };
  }
  if (step.want_dump) {
    if (!dump_error.empty()) {
      res["dump_error"] = dump_error;
    } else if (!dump_json.empty()) {
      const nlohmann::json doc =
          nlohmann::json::parse(dump_json, nullptr, false);
      if (!doc.is_discarded()) {
        res["nodes"] = doc.value("nodes", nlohmann::json::array());
        res["errors"] = doc.value("errors", nlohmann::json::array());
      }
    }
  }
  os::WriteFileAtomic(resp_path, res.dump() + "\n");
}

void Application::StartRecording(const std::string& file,
                                 uint64_t /*max_frames*/, uint32_t /*width*/,
                                 uint32_t /*height*/, uint32_t /*fps*/) {
  PDebug::warn("This renderer cannot record gameplay ({})", file);
}

void Application::StopRecording() {}

void Application::PollLiveInput() {
#if defined(__EMSCRIPTEN__)
  return;
#else
  if (!stdin_input_) return;
#if defined(_WIN32)
  HANDLE input = GetStdHandle(STD_INPUT_HANDLE);
  if (input == INVALID_HANDLE_VALUE || input == nullptr) return;
  DWORD available = 0;
  if (!PeekNamedPipe(input, nullptr, 0, nullptr, &available, nullptr) ||
      available == 0) {
    return;
  }
  char buffer[4096];
  DWORD read = 0;
  const DWORD want = std::min<DWORD>(available, sizeof(buffer));
  if (!ReadFile(input, buffer, want, &read, nullptr) || read == 0) return;
  stdin_buffer_.append(buffer, read);
#else
  char buffer[4096];
  while (true) {
    const ssize_t read = ::read(STDIN_FILENO, buffer, sizeof(buffer));
    if (read > 0) {
      stdin_buffer_.append(buffer, static_cast<size_t>(read));
      continue;
    }
    if (read < 0 && errno == EINTR) continue;
    break;  // EAGAIN: no more input this frame
  }
#endif
  size_t start = 0;
  while (true) {
    const size_t end = stdin_buffer_.find('\n', start);
    if (end == std::string::npos) break;
    std::string line = stdin_buffer_.substr(start, end - start);
    if (!line.empty() && line.back() == '\r') line.pop_back();
    stdin_lines_.push_back(std::move(line));
    start = end + 1;
  }
  stdin_buffer_.erase(0, start);
#endif
}

void Application::WritePendingDumps() {
  if (pending_dumps_.empty() && pending_input_dumps_.empty()) return;
  const std::vector<PendingDump> dumps = std::move(pending_dumps_);
  pending_dumps_.clear();
  const std::vector<std::string> input_dumps = std::move(pending_input_dumps_);
  pending_input_dumps_.clear();
  auto* scene = dynamic_cast<MapScene*>(game_scene_.get());
  const auto project = scene ? scene->GetProject() : nullptr;

  if (!dumps.empty()) {
    if (!scene) {
      PDebug::error("Dump skipped: the active scene is not a map scene");
    } else {
      for (const PendingDump& dump : dumps) {
        if (!project) {
          PDebug::error("Dump skipped: no project to resolve {} against",
                        dump.file);
          continue;
        }
        const fs::path file = project->Resolve(dump.file);
        if (file.empty()) {
          PDebug::error("Dump skipped: path {} escapes the project root",
                        dump.file);
          continue;
        }
        std::string error;
        const std::string json =
            introspection::DumpSceneJson(*scene, dump.nodes, &error);
        if (!error.empty()) {
          PDebug::error("Dump to {}: {}", file.string(), error);
          continue;
        }
        if (!os::WriteFileAtomic(file, json)) {
          PDebug::error("Could not write dump to {}", file.string());
          continue;
        }
        PDebug::info("Saved runtime dump to {}", file.string());
      }
    }
  }

  for (const std::string& dump_file : input_dumps) {
    if (!project) {
      PDebug::error("Input dump skipped: no project to resolve {} against",
                    dump_file);
      continue;
    }
    const fs::path file = project->Resolve(dump_file);
    if (file.empty()) {
      PDebug::error("Input dump skipped: path {} escapes the project root",
                    dump_file);
      continue;
    }
    const uint64_t dump_frame =
        script_frame_ > 0 ? (script_frame_ - 1) : frame_index_;
    const std::string json = InputScript::BuildInputDumpJson(
        input_manager_, scene ? scene->GetInputActions() : nullptr, dump_frame);
    if (!os::WriteFileAtomic(file, json)) {
      PDebug::error("Could not write input dump to {}", file.string());
      continue;
    }
    PDebug::info("Saved input dump to {}", file.string());
  }
}

void Application::WriteStatusFile() {
  if (status_path_.empty()) return;
  last_status_write_ = std::chrono::steady_clock::now();
  const glm::vec2 cursor = input_manager_.GetCursorPos();
  nlohmann::json status = {
      {"frames", frame_index_},
      {"sim_frames", sim_frames_},
      {"sim_time", sim_time_sec_},
      {"fps", average_fps_},
      {"map_loading", IsMapLoading()},
      {"paused", paused_},
      {"user_input_ignored", user_input_ignored_},
      {"script_frame", script_frame_},
      {"headless", IsHeadless()},
      {"window_width", width_},
      {"window_height", height_},
      {"held_keys", input_manager_.GetHeldKeyNames()},
      {"held_mouse", input_manager_.GetHeldMouseButtons()},
      {"cursor", {cursor.x, cursor.y}},
  };
  if (auto* map_scene = dynamic_cast<MapScene*>(game_scene_.get());
      map_scene && map_scene->HasHotReload()) {
    const auto stats = map_scene->HotReload().GetStats();
    status["hot_reload"] = {
        {"enabled", stats.enabled},
        {"watching", stats.watching},
        {"total_reloads", stats.total_reloads},
        {"total_failures", stats.total_failures},
        {"script_generation", stats.script_generation},
        {"active_overrides", stats.active_overrides},
    };
  }
  os::WriteFileAtomic(status_path_, status.dump() + "\n");
}

bool Application::StartHosted() {
  if (!Initialize()) {
    PDebug::error("Could not initialize application");
    return false;
  }

  if (!OnLoad()) {
    PDebug::error("Could not load application");
    return false;
  }
  if (game_scene_) {
    if (auto* map_scene = dynamic_cast<MapScene*>(game_scene_.get())) {
      if (const auto project = map_scene->GetProject()) {
        Profiler::SetProjectRoot(project->GetRoot());
      }
    }
    game_scene_->OnStart();
  }

  // Debug/capture environment variables are disabled in shipped packed games
  // so local env vars cannot redirect output to arbitrary paths.
  if (!os::HasMounts()) {
    if (const char* script = std::getenv("MERCURY_INPUT_SCRIPT");
        script && *script) {
      std::filesystem::path script_path(script);
      std::error_code ec;
      if (!script_path.is_absolute() &&
          !std::filesystem::exists(script_path, ec)) {
        if (auto* map_scene = dynamic_cast<MapScene*>(game_scene_.get())) {
          if (const auto project = map_scene->GetProject()) {
            const std::filesystem::path resolved = project->Resolve(script);
            if (!resolved.empty()) script_path = resolved;
          }
        }
      }
      std::string error;
      if (input_script_.Load(script_path.string(), &error)) {
        PDebug::info("Replaying input from {}", script_path.string());
      } else {
        PDebug::error("Input script: {}", error);
      }
    }
    if (const char* status = std::getenv("MERCURY_STATUS_FILE");
        status && *status) {
      std::filesystem::path resolved(status);
      if (auto* map_scene = dynamic_cast<MapScene*>(game_scene_.get())) {
        if (const auto project = map_scene->GetProject()) {
          resolved = project->Resolve(status);
        }
      }
      if (!resolved.empty()) {
        status_path_ = resolved;
      } else {
        PDebug::error(
            "MERCURY_STATUS_FILE skipped: path {} escapes the project root",
            status);
      }
    }
    if (const char* live = std::getenv("MERCURY_INPUT_STDIN")) {
      stdin_input_ = std::string_view(live) == "1";
    }
    if (const char* hr = std::getenv("MERCURY_HOT_RELOAD");
        hr && std::string_view(hr) == "1") {
      if (auto* map_scene = dynamic_cast<MapScene*>(game_scene_.get())) {
        if (map_scene->HotReload().Enable(true)) {
          PDebug::info("Live hot-reload file watcher enabled");
        }
      }
    }
    if (const char* start_paused = std::getenv("MERCURY_START_PAUSED")) {
      if (std::string_view(start_paused) == "1") {
        paused_ = true;
        PDebug::info("Starting Play session paused (MERCURY_START_PAUSED=1)");
      }
    }
    const char* ignore_user = std::getenv("MERCURY_IGNORE_USER_INPUT");
    const bool want_ignore_user =
        ignore_user ? (std::string_view(ignore_user) == "1") : paused_;
    if (want_ignore_user) {
      SetUserInputIgnored(true);
    }
  }
  if (stdin_input_) {
#if !defined(_WIN32) && !defined(__EMSCRIPTEN__)
    const int flags = fcntl(STDIN_FILENO, F_GETFL, 0);
    if (flags >= 0) fcntl(STDIN_FILENO, F_SETFL, flags | O_NONBLOCK);
#endif
    PDebug::info("Reading live input commands from stdin");
  }
  return true;
}

int Application::Run() {
  if (!StartHosted()) {
    return 1;
  }

  if (!headless_ && window_ && current_cursor) {
    cursor_ = glfwCreateCursor(current_cursor.get(), 10, 8);
    if (cursor_) {
      glfwSetCursor(window_, cursor_);
    } else {
      PDebug::error("Cursor could not be created");
    }
  }

#if defined(__EMSCRIPTEN__)
  // Pass simulate_infinite_loop = 0 so main() returns to the browser event loop
  // cleanly without triggering Wasm exception/unwind RAII destructors.
  emscripten_set_main_loop_arg(
      [](void* arg) {
        auto* app = static_cast<Application*>(arg);
        if (!app->game_scene_ || app->game_scene_->ShouldQuit()) {
          emscripten_cancel_main_loop();
          return;
        }
        if (!app->headless_ && app->window_ &&
            glfwWindowShouldClose(app->window_)) {
          if (app->game_scene_->OnCloseRequested()) {
            emscripten_cancel_main_loop();
            return;
          }
          glfwSetWindowShouldClose(app->window_, GLFW_FALSE);
        }
        app->StepFrame();
      },
      this, 0, 0);
  return 0;
#else
  in_run_loop_ = true;
  while (game_scene_ && !game_scene_->ShouldQuit()) {
    if (!headless_ && window_ && glfwWindowShouldClose(window_)) {
      if (game_scene_->OnCloseRequested()) break;
      glfwSetWindowShouldClose(window_, GLFW_FALSE);
    }
    StepFrame();
  }
  in_run_loop_ = false;
  return exit_code_;
#endif
}

void Application::CursorImageDeleter::operator()(
    GLFWimage* image) const noexcept {
  if (!image) return;
  if (image->pixels) std::free(image->pixels);
  delete image;
}

Application::~Application() {
  PDebug::info("Application shutting down...");
  // Destroy the scene first: script OnDestroy callbacks can still reach the
  // input manager, which is declared after game_scene_ and would otherwise
  // already be gone by the time ~GameScene runs.
  game_scene_.reset();
  if (!headless_) {
    input_manager_.DestroyCursors();
    if (cursor_) {
      glfwDestroyCursor(cursor_);
      cursor_ = nullptr;
    }
    if (window_) glfwDestroyWindow(window_);
    glfwTerminate();
  } else {
    input_manager_.DestroyCursors();
  }
  current_cursor.reset();
}

void Application::HandleResize(GLFWwindow* window, int32_t width,
                               int32_t height) {
  PDebug::info("Resizing window: {}-{}", width, height);
  auto application =
      static_cast<Application*>(glfwGetWindowUserPointer(window));
  if (application) application->OnResize(width, height);
}
void Application::HandleKeyCallback(GLFWwindow* window, int key, int scancode,
                                    int action, int mods) {
  auto application =
      static_cast<Application*>(glfwGetWindowUserPointer(window));
  if (application && !application->IsUserInputIgnored()) {
    application->input_manager_.HandleKeyCallback(window, key, scancode, action,
                                                  mods);
  }
}
void Application::SetPointer(std::string file_path) {
  PDebug::info("Setting cursor...");

  int x, y, channels;
  auto* res = LoadImageFile(file_path, &x, &y, &channels, 4);
  if (res) {
    std::unique_ptr<GLFWimage, CursorImageDeleter> image(new GLFWimage{});
    image->width = x;
    image->height = y;
    image->pixels = res;
    current_cursor = std::move(image);
  } else {
    PDebug::error("Could not read file: {}", file_path);
  }
}
void Application::Quit() const {
  if (window_)
    glfwSetWindowShouldClose(window_, true);
  else if (game_scene_)
    game_scene_->QuitScene();
}
void Application::SetWindowTitle(const std::string& title) {
  title_ = title;
  UpdateWindowTitleDisplay();
  if (title_callback_) title_callback_(title);
}
void Application::SetGameScene(std::unique_ptr<GameScene> game_scene) {
  this->game_scene_ = std::move(game_scene);
  if (game_scene_) {
    game_scene_->SetWidth(width_);
    game_scene_->SetHeight(height_);
    game_scene_->SetInputManager(&input_manager_);
    game_scene_->SetRenderHost(this);
  }
}

InputManager& Application::GetInputManager() { return input_manager_; }

int32_t Application::GetHeight() const { return height_; }

int32_t Application::GetWidth() const { return width_; }

GLFWwindow* Application::GetWindow() const { return window_; }

void Application::OnResize(int32_t width, int32_t height) {
  width_ = width;
  height_ = height;
  if (game_scene_) {
    game_scene_->SetWidth(width);
    game_scene_->SetHeight(height);
  }
}

}  // namespace Mercury
