// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#include "editor_app.h"

#include "debugger/crash_reporter.h"
#include "debugger/profiler.h"
#include "debugger/sentry_reporting.h"
#include "version.h"

#include <wx/display.h>
#include <wx/image.h>
#include <wx/msgdlg.h>

#if defined(__APPLE__)
#include <objc/message.h>
#include <objc/objc.h>
#include <objc/runtime.h>
#endif

#include <algorithm>
#include <filesystem>
#include <string>

#include "cmake_build.h"
#include "dialogs.h"
#include "editor_icons.h"
#include "extension_loader.h"
#include "os/filesystem.h"
#include "project_trust.h"
#include "wx_theme.h"

namespace Mercury::EditorUI {

namespace {
constexpr int kDefaultDisplayFps = 60;
constexpr int kMinDisplayFps = 30;
constexpr int kMaxDisplayFps = 500;
constexpr int kRelaxedIntervalMs = 16;

int QueryMaxDisplayFps(wxWindow* window) {
#if defined(__APPLE__)
  // Query NSScreen.maximumFramesPerSecond via the Objective-C runtime so
  // ProMotion displays report their true peak refresh rate (e.g. 120 Hz).
  id screen = nil;
  if (window) {
    id handle = reinterpret_cast<id>(window->GetHandle());
    if (handle != nil) {
      SEL window_sel = sel_registerName("window");
      if (reinterpret_cast<BOOL (*)(id, SEL, SEL)>(objc_msgSend)(
              handle, sel_registerName("respondsToSelector:"), window_sel)) {
        id ns_win =
            reinterpret_cast<id (*)(id, SEL)>(objc_msgSend)(handle, window_sel);
        if (ns_win != nil) {
          screen = reinterpret_cast<id (*)(id, SEL)>(objc_msgSend)(
              ns_win, sel_registerName("screen"));
        }
      }
    }
  }
  if (screen == nil) {
    id ns_screen_cls = reinterpret_cast<id>(objc_getClass("NSScreen"));
    if (ns_screen_cls != nil) {
      screen = reinterpret_cast<id (*)(id, SEL)>(objc_msgSend)(
          ns_screen_cls, sel_registerName("mainScreen"));
    }
  }
  if (screen != nil) {
    SEL max_fps_sel = sel_registerName("maximumFramesPerSecond");
    if (reinterpret_cast<BOOL (*)(id, SEL, SEL)>(objc_msgSend)(
            screen, sel_registerName("respondsToSelector:"), max_fps_sel)) {
      const long max_fps = reinterpret_cast<long (*)(id, SEL)>(objc_msgSend)(
          screen, max_fps_sel);
      if (max_fps > 0) {
        return std::clamp(static_cast<int>(max_fps), kMinDisplayFps,
                          kMaxDisplayFps);
      }
    }
  }
#endif
  int display_idx = window ? wxDisplay::GetFromWindow(window) : wxNOT_FOUND;
  if (display_idx == wxNOT_FOUND) display_idx = 0;
  const unsigned count = wxDisplay::GetCount();
  if (count > 0 && static_cast<unsigned>(display_idx) < count) {
    wxDisplay display(static_cast<unsigned>(display_idx));
    const wxVideoMode current = display.GetCurrentMode();
    int best = current.GetRefresh();
    const wxArrayVideoModes modes = display.GetModes();
    for (size_t i = 0; i < modes.GetCount(); ++i) {
      const wxVideoMode& mode = modes[i];
      if (current.IsOk() && (mode.GetWidth() != current.GetWidth() ||
                             mode.GetHeight() != current.GetHeight())) {
        continue;
      }
      best = std::max(best, mode.GetRefresh());
    }
    if (best <= 0) {
      for (size_t i = 0; i < modes.GetCount(); ++i) {
        best = std::max(best, modes[i].GetRefresh());
      }
    }
    if (best > 0) {
      return std::clamp(best, kMinDisplayFps, kMaxDisplayFps);
    }
  }
  return kDefaultDisplayFps;
}
}  // namespace

MercuryEditorApp::MercuryEditorApp() = default;
MercuryEditorApp::~MercuryEditorApp() = default;

bool MercuryEditorApp::OnInit() {
  Mercury::CrashReporter::Install("mercury_editor", MERCURY_VERSION_STRING);
  Mercury::cmake_build::EnsureMacOSGuiToolPath();
  wxInitAllImageHandlers();
  SetAppName("Mercury Editor");
  SetAppDisplayName("Mercury Editor");
  Bind(
      wxEVT_MENU, [this](wxCommandEvent&) { ShowAboutDialog(GetTopWindow()); },
      wxID_ABOUT);

  std::filesystem::path initial_project;
  std::string initial_map;
  for (int i = 1; i < argc; ++i) {
    const std::string arg = wxString(argv[i]).ToStdString();
    if (arg == "--map" && i + 1 < argc) {
      initial_map = wxString(argv[++i]).ToStdString();
    } else if (!arg.starts_with("--")) {
      initial_project = Mercury::os::UserPath(arg);
    }
  }

  application_ =
      std::make_unique<DefaultApplication>("Mercury Editor", 1600, 900);
  application_->EnableHeadlessMode(true);

  auto scene = std::make_unique<EditorScene>(initial_project, initial_map);
  scene_ = scene.get();
  {
    Mercury::Sentry::Config sentry_cfg;
    sentry_cfg.dsn = std::string(Mercury::Sentry::kEditorDefaultDsn);
    sentry_cfg.release =
        std::string("mercury-editor@") + MERCURY_VERSION_STRING;
    sentry_cfg.environment =
        Mercury::Sentry::ResolveEnvironment({}, MERCURY_VERSION_STRING);
    sentry_cfg.app_name = "mercury_editor";
    sentry_cfg.component = "editor";
    sentry_cfg.database_path =
        Mercury::EditorSettings::ConfigDir() / "sentry" / "editor";
    sentry_cfg.preferences = scene_->Settings().EffectiveTelemetryPreferences();
    Mercury::Sentry::Init(sentry_cfg);
  }
  Mercury::Sentry::ScopedTransaction startup_tx("editor.startup",
                                                "app.startup");
  application_->SetGameScene(std::move(scene));

  application_->SetTitleCallback([this](const std::string& title) {
    if (editor_frame_ && !shutting_down_) {
      editor_frame_->SetTitle(wxString::FromUTF8(title));
    }
  });

  {
    auto host_span = startup_tx.StartChild("app.start_hosted", "StartHosted");
    if (!application_->StartHosted()) {
      host_span.SetStatus(Mercury::Sentry::SpanStatus::kError);
      startup_tx.SetStatus(Mercury::Sentry::SpanStatus::kError);
      return false;
    }
    host_span.SetStatus(Mercury::Sentry::SpanStatus::kOk);
  }

  extensions_ =
      std::make_unique<EditorExtensionLoader>(*scene_, scene_->ConsoleRef());

  const char* initial_view =
      (scene_->GetProject() != nullptr) ? "editor" : "launcher";
  startup_tx.SetTag("initial_view", initial_view);
  {
    auto frame_span = startup_tx.StartChild("editor.show_frame", initial_view);
    if (scene_->GetProject() != nullptr) {
      ShowEditorFrame();
    } else {
      ShowLauncherFrame();
    }
    frame_span.SetStatus(Mercury::Sentry::SpanStatus::kOk);
  }
  startup_tx.SetStatus(Mercury::Sentry::SpanStatus::kOk);
  startup_tx.Finish();
  Mercury::Sentry::RecordUsageCount("mercury.editor.session.started", 1,
                                    {{"initial_view", initial_view}});

  last_tick_ = std::chrono::steady_clock::now();
  next_tick_ = last_tick_;
  last_fps_query_ = last_tick_;
  wxWindow* active_win = editor_frame_
                             ? static_cast<wxWindow*>(editor_frame_)
                             : static_cast<wxWindow*>(launcher_frame_);
  target_fps_ = QueryMaxDisplayFps(active_win);
  frame_timer_.SetOwner(this);
  Bind(wxEVT_TIMER, &MercuryEditorApp::OnTimer, this, frame_timer_.GetId());
  ScheduleNextFrame();
  if (scene_->Settings().NeedsPrivacyPolicyAgreement() &&
      !Mercury::Sentry::IsDisabledByEnv()) {
    CallAfter([this]() {
      if (shutting_down_ || !scene_) return;
      wxWindow* win = editor_frame_ ? static_cast<wxWindow*>(editor_frame_)
                                    : static_cast<wxWindow*>(launcher_frame_);
      auto& settings = scene_->Settings();
      const bool policy_updated = settings.error_reporting_prompted ||
                                  settings.privacy_policy_version > 0;
      Mercury::Sentry::TelemetryPreferences initial{};
      if (policy_updated) {
        initial.crash_reports = settings.telemetry_crash_reports;
        initial.session_health = settings.telemetry_session_health;
        initial.performance_traces = settings.telemetry_performance_traces;
        initial.product_usage = settings.telemetry_product_usage;
      }
      const auto res =
          ShowErrorReportingConsentDialog(win, initial, policy_updated);
      settings.telemetry_crash_reports = res.preferences.crash_reports;
      settings.telemetry_session_health = res.preferences.session_health;
      settings.telemetry_performance_traces =
          res.preferences.performance_traces;
      settings.telemetry_product_usage = res.preferences.product_usage;
      settings.privacy_policy_version =
          Mercury::Sentry::kCurrentPrivacyPolicyVersion;
      settings.error_reporting_prompted = true;
      settings.error_reporting_enabled = settings.AnyTelemetryEnabled();
      settings.Save();
      Mercury::Sentry::SetPreferences(settings.EffectiveTelemetryPreferences());
    });
  }
  if (Mercury::CrashReporter::HasUnreadReports()) {
    CallAfter([this]() {
      if (shutting_down_) return;
      wxWindow* win = editor_frame_ ? static_cast<wxWindow*>(editor_frame_)
                                    : static_cast<wxWindow*>(launcher_frame_);
      ShowCrashReportsDialog(win, /*unread_banner=*/true);
    });
  }
  return true;
}

int MercuryEditorApp::OnExit() {
  shutting_down_ = true;
  frame_timer_.Stop();
  if (extensions_) {
    if (editor_frame_) extensions_->SetFrame(nullptr);
    extensions_.reset();
  }
  launcher_frame_ = nullptr;
  editor_frame_ = nullptr;
  if (scene_) {
    scene_->OnDestroy();
    scene_ = nullptr;
  }
  application_.reset();
  ClearEditorIconCache();
  ClearThemeCaches();
  Mercury::Sentry::Shutdown();
  return wxApp::OnExit();
}

int MercuryEditorApp::FilterEvent(wxEvent& evt) {
  if (evt.GetEventType() == wxEVT_KEY_UP && editor_frame_ && !shutting_down_) {
    editor_frame_->NotifyGlobalKeyUp(static_cast<wxKeyEvent&>(evt));
  }
  return Event_Skip;
}

void MercuryEditorApp::ShowLauncherFrame() {
  // The editor frame (and with it the extension panels) is about to go away.
  if (extensions_) extensions_->SetFrame(nullptr);
  auto* old_editor = editor_frame_;
  editor_frame_ = nullptr;

  launcher_frame_ = new LauncherFrame(*scene_, [this]() {
    if (scene_ && scene_->GetProject() != nullptr) {
      ShowEditorFrame();
    }
  });
  launcher_frame_->Bind(wxEVT_CLOSE_WINDOW, [this](wxCloseEvent& evt) {
    shutting_down_ = true;
    frame_timer_.Stop();
    if (launcher_frame_) launcher_frame_ = nullptr;
    evt.Skip();
  });
  launcher_frame_->Bind(wxEVT_DESTROY, [this](wxWindowDestroyEvent& evt) {
    if (evt.GetEventObject() == launcher_frame_) launcher_frame_ = nullptr;
    evt.Skip();
  });
  launcher_frame_->Show(true);
  SetTopWindow(launcher_frame_);

  if (old_editor) {
    old_editor->DestroyChildFrames();
    old_editor->Destroy();
  }
}

void MercuryEditorApp::ShowEditorFrame() {
  auto* old_launcher = launcher_frame_;
  launcher_frame_ = nullptr;

  editor_frame_ = new EditorFrame(
      *scene_,
      [this]() {
        if (!shutting_down_) ShowLauncherFrame();
      },
      [this]() {
        shutting_down_ = true;
        frame_timer_.Stop();
        if (extensions_) {
          extensions_->SetFrame(nullptr);
          extensions_.reset();
        }
      });
  editor_frame_->Bind(wxEVT_DESTROY, [this](wxWindowDestroyEvent& evt) {
    if (evt.GetEventObject() == editor_frame_) {
      if (extensions_) extensions_->DetachFrameIf(editor_frame_);
      editor_frame_ = nullptr;
    }
    evt.Skip();
  });
  editor_frame_->Show(true);
  SetTopWindow(editor_frame_);

  if (extensions_) {
    extensions_->SetFrame(editor_frame_);
    editor_frame_->SetOnReloadSystems([this]() {
      if (extensions_) extensions_->Reload();
    });
    editor_frame_->SetOnUnloadSystems([this]() {
      if (extensions_) extensions_->UnloadAll();
    });
    editor_frame_->SetOnTrustSystems([this]() {
      if (!extensions_ || !scene_ || !editor_frame_) return;
      auto project = scene_->GetProject();
      if (!project) return;
      const std::optional<bool> choice = ShowTrustSystemsDialog(
          editor_frame_, project->GetRoot(), project->GetBuildSystemsTarget(),
          project->GetRoot() / std::string(project->GetLayout().extensions_dir),
          extensions_->IsProjectTrusted(), false);
      if (!choice) return;
      std::string trust_error;
      if (!SetProjectTrust(scene_->Settings(), project->GetRoot(), *choice,
                           scene_->ConsoleRef(), &trust_error)) {
        wxMessageBox(wxString::FromUTF8(trust_error.empty()
                                            ? "Could not update project trust."
                                            : trust_error),
                     "Editor System Trust", wxOK | wxICON_ERROR, editor_frame_);
        return;
      }
      if (!trust_error.empty()) {
        wxMessageBox(wxString::FromUTF8(trust_error), "Editor System Trust",
                     wxOK | wxICON_WARNING, editor_frame_);
      }
      extensions_->Reload();
      if (*choice && !cmake_build::IsProjectBuildBusy()) {
        scene_->CancelScriptReconfigure();
        if (!project->GetBuildTarget().empty() && !scene_->PlayRef().IsBusy()) {
          scene_->PlayRef().Build(*project);
        } else {
          scene_->StartScriptReconfigure();
        }
      }
    });
    extensions_->SetTrustPrompt([this](const std::filesystem::path& root) {
      auto project = scene_ ? scene_->GetProject() : nullptr;
      const std::string_view ext_dir =
          project ? project->GetLayout().extensions_dir
                  : ProjectLayoutForVersion(kLatestProjectLayoutVersion)
                        .extensions_dir;
      return ShowTrustSystemsDialog(
          editor_frame_, root,
          project ? project->GetBuildSystemsTarget() : std::string(),
          root / std::string(ext_dir),
          extensions_ ? extensions_->IsProjectTrusted() : false, true);
    });
    // Prompt for layout migration (if this is an older layout project) before
    // building/loading editor systems, so migrated projects build from
    // Extensions/ on the first pass.
    CallAfter([this]() {
      if (editor_frame_) editor_frame_->PromptProjectMigrationIfNeeded();
      if (extensions_) extensions_->Update();
    });
  }

  if (old_launcher) {
    old_launcher->Destroy();
  }
}

void MercuryEditorApp::UpdateDisplayFps(wxWindow* active_win) {
  const auto now = std::chrono::steady_clock::now();
  if (now - last_fps_query_ < std::chrono::seconds(1)) return;
  last_fps_query_ = now;
  target_fps_ = QueryMaxDisplayFps(active_win);
}

void MercuryEditorApp::ScheduleNextFrame(bool relaxed) {
  if (shutting_down_) return;
  const auto now = std::chrono::steady_clock::now();
  if (relaxed) {
    next_tick_ = now;
    frame_timer_.StartOnce(kRelaxedIntervalMs);
    return;
  }
  const int fps = std::clamp(target_fps_, kMinDisplayFps, kMaxDisplayFps);
  const auto period =
      std::chrono::duration_cast<std::chrono::steady_clock::duration>(
          std::chrono::duration<double>(1.0 / fps));
  next_tick_ += period;
  if (next_tick_ <= now) {
    // If paused (modal dialog, hidden window, large hitch), reset phase;
    // otherwise keep phase and yield 1 ms so UI events still pump.
    if (now - next_tick_ > period * 4) {
      next_tick_ = now + period;
    } else {
      frame_timer_.StartOnce(1);
      return;
    }
  }
  const auto delay_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                            next_tick_ - now + std::chrono::microseconds(500))
                            .count();
  frame_timer_.StartOnce(static_cast<int>(std::max<long long>(1, delay_ms)));
}

void MercuryEditorApp::OnTimer(wxTimerEvent& /*evt*/) {
  if (shutting_down_ || !application_ || !scene_) return;
  if (in_tick_) {
    ScheduleNextFrame();
    return;
  }
  wxWindow* active_win = editor_frame_
                             ? static_cast<wxWindow*>(editor_frame_)
                             : static_cast<wxWindow*>(launcher_frame_);
  // No rendered frames while the window is hidden or minimized, but the
  // Play / release child processes still need their pipes drained: otherwise
  // a build can block on a full pipe until the window is restored. This is
  // the same pump OnFrame runs, without the frame-only work.
  if (!active_win || !active_win->IsShown()) {
    scene_->UpdateBackgroundTasks();
    ScheduleNextFrame(/*relaxed=*/true);
    return;
  }
  if (auto* top = dynamic_cast<wxTopLevelWindow*>(active_win);
      top && top->IsIconized()) {
    scene_->UpdateBackgroundTasks();
    ScheduleNextFrame(/*relaxed=*/true);
    return;
  }

  UpdateDisplayFps(active_win);

  const auto now = std::chrono::steady_clock::now();
  float dt = std::chrono::duration<float>(now - last_tick_).count();
  last_tick_ = now;
  const float max_dt = 0.25f;
  const float default_dt = 1.0f / std::max(1, target_fps_);
  if (dt < 0.0f || dt > max_dt) dt = default_dt;

  in_tick_ = true;
  Profiler::BeginFrame();
  {
    MERCURY_PROFILE_SCOPE_CAT("EditorTick", "editor");
    {
      MERCURY_PROFILE_SCOPE_CAT("StepFrame", "render");
      application_->StepFrame();
    }
    if (extensions_) {
      MERCURY_PROFILE_SCOPE_CAT("ExtensionsUpdate", "editor");
      extensions_->Update();
    }
    if (editor_frame_) {
      MERCURY_PROFILE_SCOPE_CAT("SyncFromController", "ui");
      editor_frame_->SyncFromController(dt);
    }
  }
  Profiler::EndFrame();
  in_tick_ = false;
  ScheduleNextFrame();
}

}  // namespace Mercury::EditorUI
