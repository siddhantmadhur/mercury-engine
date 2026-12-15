// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#include "editor_scene.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdlib>
#include <format>

#include "cmake_build.h"
#include "debugger/crash_reporter.h"
#include "debugger/debugger.h"
#include "debugger/profiler.h"
#include "debugger/sentry_reporting.h"
#include "os/process.h"
#include "project/asset_importer.h"
#include "project_scaffold.h"
#include "properties/camera.h"
#include "scripting/type_registry.h"
#include "templates.h"

namespace Mercury {

namespace fs = std::filesystem;

namespace {
constexpr size_t kMaxUndoSteps = 200;

fs::path NextUniqueFile(const fs::path& dir, std::string_view base,
                        std::string_view ext) {
  std::error_code ec;
  fs::path file = dir / (std::string(base) + std::string(ext));
  for (int i = 2; fs::exists(file, ec); i++) {
    file = dir / (std::string(base) + std::to_string(i) + std::string(ext));
  }
  return file;
}
}  // namespace

const EditorScene::PackSizeOption EditorScene::kPackSizes[kNumPackSizes] = {
    {"Single file", 0}, {"100 MB", 100}, {"256 MB", 256},
    {"512 MB", 512},    {"1 GB", 1024},  {"2 GB", 2048},
};

const EditorScene::PackCompressionOption
    EditorScene::kPackCompressions[kNumPackCompressions] = {
        {"none", "None (Fastest, Uncompressed)",
         mpack::CompressionLevel::kNone},
        {"fast", "Fast (zstd level 1)", mpack::CompressionLevel::kFast},
        {"balanced", "Balanced (zstd level 3)",
         mpack::CompressionLevel::kBalanced},
        {"max", "Smallest (zstd level 19, slow)",
         mpack::CompressionLevel::kMax},
};

mpack::CompressionLevel EditorScene::PackCompressionFromName(
    std::string_view name) {
  for (const auto& opt : kPackCompressions) {
    if (name == opt.id) return opt.level;
  }
  return mpack::CompressionLevel::kBalanced;
}

EditorScene::EditorScene(fs::path initial_project, std::string initial_map)
    : MapScene(nullptr, Mode::kEdit),
      initial_project_(std::move(initial_project)),
      initial_map_(std::move(initial_map)),
      play_(console_, settings_) {
  settings_.Load();
  vcs_.RegisterBackend(std::make_unique<GitVcs>(console_, settings_));
  vcs_.RegisterBackend(std::make_unique<LoreVcs>(console_, settings_));
  PDebug::SetSink([this](PDebug::Level level, const std::string& message) {
    Console::Level console_level = Console::Level::kInfo;
    if (level == PDebug::Level::kWarn) console_level = Console::Level::kWarning;
    if (level == PDebug::Level::kError) console_level = Console::Level::kError;
    console_.Add(console_level, Console::Source::kEditor, message);
    if (level == PDebug::Level::kWarn || level == PDebug::Level::kError) {
      CrashReporter::RecordBreadcrumb(message);
    }
  });
  ui_builder_.list_files = [this](const std::vector<std::string>& extensions) {
    return ListProjectFiles(extensions);
  };
}

EditorScene::~EditorScene() {
  UnloadEditorExtensions();
  lifetime_.reset();
  rpc_.Stop();
  release_.Cancel();
  CancelScriptReconfigure();
  play_.Stop();
  PDebug::SetSink(nullptr);
}

void EditorScene::OnStart() {
  MapScene::OnStart();
  if (render_host_) {
    render_host_->EnableSceneTexture(true);
    render_host_->SetShowRenderStats(false);
  }
  std::error_code ec;
  fs::create_directories(EditorSettings::ConfigDir(), ec);

  if (auto camera = Objects().GetProperty<Camera>(GetDefaultCamera())) {
    camera->SetFOV(60.0f);
  }
  UpdateEditorCamera();

  if (!initial_project_.empty() && OpenProjectOrDirectory(initial_project_) &&
      !initial_map_.empty()) {
    OpenMap(initial_map_);
  }
  rpc_.ApplySettings();
}

void EditorScene::OnDestroy() {
  // First: anything holding LifetimeToken() must stop using the scene before
  // the subsystems below go away.
  lifetime_.reset();
  consent_broker_.FailAll("editor shutting down");
  // Stop serving RPC tools before the scene underneath them goes away.
  rpc_.Stop();
  play_.Stop();
  release_.Cancel();
  CancelScriptReconfigure();
  MapScene::OnDestroy();
}

void EditorScene::OnTick(double delta_t) {}

RenderSettings EditorScene::GetRenderSettings() const {
  const Project* proj = GetProject().get();
  const auto now = std::chrono::steady_clock::now();
  if (cached_render_settings_project_ == proj &&
      cached_render_settings_map_rev_ == map_revision_ &&
      now - cached_render_settings_time_ < std::chrono::seconds(2)) {
    return cached_render_settings_;
  }
  cached_render_settings_ = MapScene::GetRenderSettings();
  cached_render_settings_project_ = proj;
  cached_render_settings_map_rev_ = map_revision_;
  cached_render_settings_time_ = now;
  return cached_render_settings_;
}

bool EditorScene::OnCloseRequested() { return !HasUnsavedChanges(); }

// ------------------------------------------------------------------ Frame ---

void EditorScene::UpdateBackgroundTasks() {
  play_.Update();
  release_.Update();
  consent_broker_.Tick();
}

void EditorScene::OnFrame(double delta_t) {
  {
    MERCURY_PROFILE_SCOPE_CAT("BackgroundTasks", "editor");
    UpdateBackgroundTasks();
    PollScriptReconfigure();
  }
  {
    MERCURY_PROFILE_SCOPE_CAT("VcsUpdate", "editor");
    vcs_.Update();
  }
  if (play_.TakeSchemaUpdated()) LoadScriptSchema();
  {
    // Avoid synchronous filesystem stat() polling while the user is actively
    // moving the camera; run external trust/schema checks when idle or at a
    // relaxed 2s cadence.
    const bool camera_moving = view_revision_ != last_external_sync_view_rev_;
    last_external_sync_view_rev_ = view_revision_;
    const auto now = std::chrono::steady_clock::now();
    if (!camera_moving &&
        now - last_external_sync_ >= std::chrono::seconds(2)) {
      last_external_sync_ = now;
      settings_.ReloadTrustIfChanged();
      RefreshScriptSchemaIfChanged();
    }
  }

  if (IsModelPreloading() && PollModelPreload() && !pending_import_.empty()) {
    FinishModelImport();
  }
  if (transform_uid_) {
    const MapNode* moved = map_.FindByUid(transform_uid_);
    if (!scene_dirty_ && (!moved || !SyncNodeTransform(*moved))) {
      scene_dirty_ = true;
    } else {
      RequestViewRedraw();
    }
    transform_uid_ = 0;
  }
  if (scene_dirty_ && GetProject() && !IsModelPreloading()) {
    MERCURY_PROFILE_SCOPE_CAT("SyncFromMap", "editor");
    if (auto jobs = MissingModels(map_); !jobs.empty()) {
      StartModelPreload(std::move(jobs));
      RequestViewRedraw();
    } else {
      SyncFromMap(map_);
      scene_dirty_ = false;
      editor_camera_dirty_ = true;
      if (!scene_synced_callbacks_.empty()) {
        // Snapshot in case a callback adds/removes hooks.
        auto callbacks = scene_synced_callbacks_;
        for (auto& [id, cb] : callbacks) {
          if (cb) cb(*this);
        }
      }
      for (auto& ext : loaded_extensions_) {
        if (ext.instance) ext.instance->OnMapLoaded(*this);
      }
      RequestViewRedraw();
    }
  }
  for (auto& ext : loaded_extensions_) {
    if (ext.instance) {
      ext.instance->OnFrame(*this, static_cast<float>(delta_t));
    }
  }
  UpdateEditorCamera();
  Profiler::SetLoading(!GetProject() || scene_dirty_ || IsModelPreloading());
}

std::string EditorScene::WindowTitle() const {
  std::string title = "Mercury Editor";
  if (auto project = GetProject()) {
    title += " - " + project->GetName() + " - " + MapDisplayName();
    if (dirty_) title += " *";
  }
  return title;
}

std::string EditorScene::MapDisplayName() const {
  if (map_path_.empty()) return "(unsaved map)";
  return fs::path(map_path_).filename().string();
}

// ---------------------------------------------------------------- Project ---

bool EditorScene::OpenProject(const fs::path& mproj) {
  Sentry::ScopedTransaction tx("editor.project.open", "project.open");
  std::string error;
  std::shared_ptr<Project> project;
  {
    auto span = tx.StartChild("project.load", "Project::Load");
    project = Project::Load(mproj, &error);
    if (!project) {
      span.SetStatus(Sentry::SpanStatus::kError);
      tx.SetStatus(Sentry::SpanStatus::kError);
      console_.Error("Could not open project: " + error);
      return false;
    }
    span.SetStatus(Sentry::SpanStatus::kOk);
  }
  play_.Stop();
  release_.Cancel();
  CancelScriptReconfigure();
  SetProject(project);
  // Refresh the generated build/LSP files on every open. This never runs the
  // project's code and is safe before the trust decision.
  {
    auto span = tx.StartChild("project.scaffold", "ScaffoldProject");
    EditorUI::ScaffoldProject(*project);
    span.SetStatus(Sentry::SpanStatus::kOk);
  }
  if (EditorUI::HasLegacyProjectCMakeLists(project->GetRoot())) {
    console_.Warn(
        "Ignoring legacy CMakeLists.txt in the project root: Mercury now "
        "manages CMake in .mercury/cmake/. You can delete the root "
        "CMakeLists.txt (move any custom defines, include_dirs, or libraries "
        "into [build] in your .mproj file).");
  }
  ui_builder_.SetProject(project);
  input_actions_.SetProject(project);
  animator_.SetProject(project);
  vcs_.SetProject(project);
  activity_journal_.SetProjectRoot(project->GetRoot());
  // Ensure the local gRPC server and its instance descriptor match the new
  // project root.
  rpc_.ApplySettings();
  settings_.AddRecentProject(project->GetFile());
  settings_.Save();
  game_aspect_ = static_cast<float>(project->GetWindowWidth()) /
                 static_cast<float>(std::max(1, project->GetWindowHeight()));
  {
    auto span = tx.StartChild("script_schema.load", "LoadScriptSchema");
    LoadScriptSchema();
    span.SetStatus(Sentry::SpanStatus::kOk);
  }
  LoadEditorExtensions();
  console_.Info("Opened project " + project->GetFile().string());

  selected_uid_ = 0;
  selected_asset_.clear();
  ++selection_revision_;
  const std::string main_map = project->GetMainMap();
  {
    auto span = tx.StartChild("map.open", "OpenMainMap");
    if (main_map.empty() || !OpenMap(main_map)) {
      NewMap("");
    }
    span.SetStatus(Sentry::SpanStatus::kOk);
  }
  CrashReporter::SetContext(project->GetName(), map_path_);
  ++map_revision_;

  const bool has_cpp = !project->GetBuildTarget().empty();
  const std::string layout_ver = std::to_string(project->GetLayoutVersion());
  tx.SetData("has_cpp_scripts", has_cpp);
  tx.SetData("layout_version",
             static_cast<int64_t>(project->GetLayoutVersion()));
  tx.SetTag("vcs_backend", settings_.vcs_backend);
  tx.SetStatus(Sentry::SpanStatus::kOk);
  tx.Finish();
  Sentry::RecordUsageCount("mercury.editor.project.opened", 1,
                           {{"has_cpp", has_cpp ? "true" : "false"},
                            {"vcs_backend", settings_.vcs_backend},
                            {"layout_version", layout_ver}});
  return true;
}

bool EditorScene::OpenProjectOrDirectory(const fs::path& input) {
  fs::path path = input;
  std::error_code ec;
  if (fs::is_directory(path, ec)) {
    for (const auto& entry : fs::directory_iterator(path, ec)) {
      if (entry.path().extension() == kProjectExtension) {
        path = entry.path();
        break;
      }
    }
  }
  return OpenProject(path);
}

void EditorScene::CloseProject() {
  UnloadEditorExtensions();
  play_.Stop();
  release_.Cancel();
  CancelScriptReconfigure();
  consent_broker_.FailAll("project closed");
  SetProject(nullptr);
  rpc_.ApplySettings();
  ui_builder_.SetProject(nullptr);
  input_actions_.SetProject(nullptr);
  animator_.SetProject(nullptr);
  vcs_.SetProject(nullptr);
  activity_journal_.SetProjectRoot({});
  StopAudioPreview();
  preview_audio_.reset();
  preview_audio_source_ = 0;
  map_ = Map();
  map_path_.clear();
  undo_.clear();
  redo_.clear();
  last_committed_ = map_;
  edit_open_ = false;
  coalesced_session_ = false;
  dirty_ = false;
  selected_uid_ = 0;
  selected_asset_.clear();
  TypeRegistry::Instance().ClearSchemaScripts();
  ++schema_revision_;
  ++selection_revision_;
  ++map_revision_;
  ++hierarchy_revision_;
}

bool EditorScene::HasUnsavedChanges() const {
  return dirty_ || ui_builder_.IsDirty() || input_actions_.IsDirty() ||
         animator_.IsDirty();
}

void EditorScene::RequestViewRedraw() { ++view_revision_; }

bool EditorScene::NeedsContinuousRedraw() const {
  // Scripts run in the editor scene too, so keep the viewport live while any
  // of them is active. Background model loads also change what is drawn.
  return IsModelPreloading() || HasActiveBehaviours();
}

void EditorScene::DiscardAllChanges() {
  dirty_ = false;
  ui_builder_.Close();
  input_actions_.Close();
  animator_.Close();
  ++map_revision_;
}

bool EditorScene::SaveAllDirty() {
  const bool map_ok = !dirty_ || SaveMap();
  const bool ui_ok = !ui_builder_.IsDirty() || ui_builder_.Save();
  const bool input_ok = !input_actions_.IsDirty() || input_actions_.Save();
  const bool anim_ok = !animator_.IsDirty() || animator_.Save();
  return map_ok && ui_ok && input_ok && anim_ok;
}

void EditorScene::LoadScriptSchema() {
  auto project = GetProject();
  if (!project) return;
  const fs::path schema = PlaySession::SchemaPath(*project);
  auto& registry = TypeRegistry::Instance();
  if (schema.empty()) {
    registry.ClearSchemaScripts();
    console_.Error(
        "The project cache folder (.mercury) is a symlink or not a real "
        "folder; scripts will not be listed.");
    ++schema_revision_;
    return;
  }
  std::error_code ec;
  if (fs::is_symlink(fs::symlink_status(schema, ec))) {
    fs::remove(schema, ec);
    registry.ClearSchemaScripts();
    console_.Error("Removed a symlinked script list at " + schema.string());
    ++schema_revision_;
    return;
  }
  if (!fs::exists(schema, ec) || ec) {
    registry.ClearSchemaScripts();
    console_.Info(
        "No script list yet; press Build or Play so the Inspector can show "
        "your scripts.");
    ++schema_revision_;
    return;
  }
  std::string error;
  if (!registry.LoadSchema(schema, &error)) {
    console_.Error("Could not read script list: " + error);
  } else {
    std::error_code mtime_ec;
    script_schema_mtime_ = fs::last_write_time(schema, mtime_ec);
    if (mtime_ec) script_schema_mtime_ = fs::file_time_type{};
  }
  ++schema_revision_;
  LoadEditorExtensions();
}

void EditorScene::UnloadEditorExtensions() {
  // Destroy extension-owned callbacks (std::function vtables/managers live in
  // the extension shared library) BEFORE unloading any dynamic library.
  ext_menu_items_.clear();
  ext_project_menu_items_.clear();
  for (auto it = loaded_extensions_.rbegin(); it != loaded_extensions_.rend();
       ++it) {
    if (!it->owner_id.empty()) {
      AssetImporterRegistry::Instance().UnregisterOwner(it->owner_id);
    }
    if (it->instance) {
      it->instance->OnUnload();
      if (it->entry && it->entry->destroy) {
        it->entry->destroy(it->instance);
      } else {
        delete it->instance;
      }
      it->instance = nullptr;
    }
    it->library.Unload();
  }
  loaded_extensions_.clear();
}

void EditorScene::LoadEditorExtensions() {
  UnloadEditorExtensions();
  auto project = GetProject();
  if (!project) return;
  if (!settings_.IsProjectTrusted(project->GetRoot())) return;

  const fs::path systems_dir = project->GetRoot() / ".mercury" / "systems";
  std::error_code ec;
  if (!fs::is_directory(systems_dir, ec) || ec) return;

  class ContextImpl final : public EditorUI::EditorContext {
   public:
    ContextImpl(EditorScene& scene, std::string owner)
        : scene_(scene), owner_(std::move(owner)) {}
    Console& GetConsole() override { return scene_.ConsoleRef(); }
    EditorScene& GetScene() override { return scene_; }
    EditorSettings& GetSettings() override { return scene_.Settings(); }
    void AddMenuItem(EditorUI::EditorMenuItemInfo item) override {
      scene_.ext_menu_items_.push_back(std::move(item));
    }
    void AddProjectMenuItem(EditorUI::EditorProjectMenuItemInfo item) override {
      scene_.ext_project_menu_items_.push_back(std::move(item));
    }
    void AddAssetImporter(AssetImporterInfo importer) override {
      AssetImporterRegistry::Instance().RegisterOwned(owner_,
                                                      std::move(importer));
    }

   private:
    EditorScene& scene_;
    std::string owner_;
  };

  for (const auto& entry : fs::directory_iterator(systems_dir, ec)) {
    if (ec || !entry.is_regular_file()) continue;
    const std::string ext = entry.path().extension().string();
    if (ext != ".so" && ext != ".dylib" && ext != ".dll") continue;

    LoadedExtension mod;
    mod.owner_id = entry.path().filename().string();
    std::string err;
    if (!mod.library.Load(entry.path(), &err)) {
      console_.Warn("Failed to load editor extension " + mod.owner_id + ": " +
                    err);
      continue;
    }
    using EntryFn = const EditorUI::EditorExtensionEntry* (*)();
    auto fn = reinterpret_cast<EntryFn>(
        mod.library.GetSymbol("mercury_editor_extension_v1", &err));
    if (!fn) {
      console_.Warn("Extension " + mod.owner_id +
                    " missing mercury_editor_extension_v1: " + err);
      continue;
    }
    const EditorUI::EditorExtensionEntry* desc = fn();
    if (!desc || desc->abi_version != EditorUI::kEditorExtensionAbiVersion ||
        !desc->create) {
      console_.Warn("Extension " + mod.owner_id +
                    " ABI mismatch or null factory");
      continue;
    }
    mod.entry = desc;
    mod.instance = desc->create();
    if (!mod.instance) continue;

    ContextImpl ctx(*this, mod.owner_id);
    mod.instance->OnLoad(ctx);
    console_.Info("Loaded editor extension: " + mod.owner_id);
    loaded_extensions_.push_back(std::move(mod));
  }
}

void EditorScene::ReloadEditorExtensions() {
  LoadEditorExtensions();
  if (!scene_dirty_) {
    for (auto& ext : loaded_extensions_) {
      if (ext.instance) ext.instance->OnMapLoaded(*this);
    }
  }
}

void EditorScene::RefreshScriptSchemaIfChanged() {
  auto project = GetProject();
  if (!project) return;
  const fs::path schema = PlaySession::SchemaPath(*project);
  if (schema.empty()) return;
  std::error_code ec;
  const auto written = fs::last_write_time(schema, ec);
  if (ec) return;  // missing or unreadable: LoadScriptSchema handles it
  if (written == script_schema_mtime_) return;
  script_schema_mtime_ = written;
  LoadScriptSchema();
}

bool EditorScene::OpenMap(const std::string& res_path) {
  auto project = GetProject();
  if (!project) return false;
  Sentry::ScopedTransaction tx("editor.map.open", "map.load");
  CrashReporter::SetContext(project->GetName(), res_path);
  Map loaded;
  std::string error;
  GetPrefabCache().Clear();
  if (!loaded.Load(project->Resolve(res_path), &error,
                   GetPrefabCache().Loader())) {
    if (error.find("could not load prefab") != std::string::npos) {
      console_.Warn("Opening map with missing prefab(s): " + error);
      loaded = Map{};
      std::string fallback_error;
      if (!loaded.Load(project->Resolve(res_path), &fallback_error)) {
        tx.SetStatus(Sentry::SpanStatus::kError);
        console_.Error("Could not open map: " + fallback_error);
        return false;
      }
    } else {
      tx.SetStatus(Sentry::SpanStatus::kError);
      console_.Error("Could not open map: " + error);
      return false;
    }
  }
  map_ = std::move(loaded);
  map_path_ = res_path;
  last_committed_ = map_;
  undo_.clear();
  redo_.clear();
  edit_open_ = false;
  coalesced_session_ = false;
  dirty_ = false;
  scene_dirty_ = true;
  selected_uid_ = 0;
  selected_asset_.clear();

  view_2d_ = !MapLooks3D();
  FrameMap();
  console_.Info("Opened " + res_path);
  ++selection_revision_;
  ++map_revision_;
  ++hierarchy_revision_;

  int64_t node_count = 0;
  map_.Visit([&](const MapNode&) { ++node_count; });
  tx.SetData("node_count", node_count);
  tx.SetData("view_2d", view_2d_);
  tx.SetStatus(Sentry::SpanStatus::kOk);
  return true;
}

void EditorScene::NewMap(const std::string& res_path) {
  auto project = GetProject();
  Map map;
  std::string error;
  map.LoadFromString(
      Templates::NewMapText(project ? project->GetName() : "Root", !view_2d_),
      &error);
  map_ = std::move(map);
  map_path_ = res_path;
  last_committed_ = map_;
  undo_.clear();
  redo_.clear();
  edit_open_ = false;
  coalesced_session_ = false;
  dirty_ = !res_path.empty();
  scene_dirty_ = true;
  selected_uid_ = 0;
  selected_asset_.clear();
  ++selection_revision_;
  if (!res_path.empty()) SaveMap();
  ++map_revision_;
  ++hierarchy_revision_;
}

bool EditorScene::SaveMap() {
  CommitEdit();
  auto project = GetProject();
  if (!project) return false;
  if (map_path_.empty()) return false;
  Sentry::ScopedTransaction tx("editor.map.save", "map.save");
  auto type_of = [this](const std::string& path) {
    return Assets().TypeOf(path);
  };
  if (!map_.Save(project->Resolve(map_path_), type_of)) {
    tx.SetStatus(Sentry::SpanStatus::kError);
    console_.Error("Could not save " + map_path_);
    return false;
  }
  if (project->GetMainMap().empty()) {
    project->SetMainMap(map_path_);
    project->Save();
  }
  dirty_ = false;
  console_.Info("Saved " + map_path_);
  ++map_revision_;
  int64_t node_count = 0;
  map_.Visit([&](const MapNode&) { ++node_count; });
  tx.SetData("node_count", node_count);
  tx.SetStatus(Sentry::SpanStatus::kOk);
  tx.Finish();
  Sentry::RecordUsageCount("mercury.editor.map.saved", 1);
  return true;
}

bool EditorScene::SaveNewMapAs(const std::string& res_path) {
  auto project = GetProject();
  if (!project || res_path.empty()) return false;
  const fs::path resolved = project->Resolve(res_path);
  std::error_code ec;
  if (resolved.empty() || fs::exists(resolved, ec)) {
    console_.Error(resolved.empty() ? "Invalid map path"
                                    : res_path + " already exists");
    return false;
  }
  const std::string previous_path = map_path_;
  map_path_ = res_path;
  if (!SaveMap()) {
    map_path_ = previous_path;
    return false;
  }
  return true;
}

bool EditorScene::SetMainMap() {
  auto project = GetProject();
  if (!project || map_path_.empty()) return false;
  project->SetMainMap(map_path_);
  if (!project->Save()) return false;
  console_.Info(map_path_ + " is now the map the game starts with");
  ++map_revision_;
  return true;
}

// ---------------------------------------------------------------- Editing ---

void EditorScene::BeginEdit() { coalesced_session_ = true; }

void EditorScene::CommitEdit() {
  if (edit_open_) {
    last_committed_ = map_;
    edit_open_ = false;
  }
  coalesced_session_ = false;
}

void EditorScene::MarkChanged(bool rebuild_scene, bool coalesced) {
  if (!coalesced && !coalesced_session_ && edit_open_) {
    last_committed_ = map_;
    edit_open_ = false;
  }
  if (!edit_open_) {
    const size_t depth_before = undo_.size();
    const std::string source = active_edit_source_.empty()
                                   ? std::string("human")
                                   : active_edit_source_;
    undo_.push_back(UndoEntry{last_committed_, source});
    if (undo_.size() > kMaxUndoSteps) undo_.erase(undo_.begin());
    redo_.clear();
    edit_open_ = true;
    if (source == "human") {
      rpc::ActivityEntry entry;
      entry.client = "human";
      entry.tool = "scene_edit";
      entry.args_summary = "Manual scene edit";
      entry.ok = true;
      entry.mutating = true;
      entry.undo_depth_before = depth_before;
      entry.undo_depth_after = undo_.size();
      activity_journal_.Record(std::move(entry));
    }
  }
  if (!coalesced && !coalesced_session_) {
    last_committed_ = map_;
    edit_open_ = false;
  }
  dirty_ = true;
  if (rebuild_scene) scene_dirty_ = true;
  ++map_revision_;
  RequestViewRedraw();
}

void EditorScene::NotifyTransformEdited(uint64_t uid, bool coalesced) {
  MarkChanged(false, coalesced);
  transform_uid_ = uid;
}

void EditorScene::Undo() {
  CommitEdit();
  if (undo_.empty()) return;
  UndoEntry entry = std::move(undo_.back());
  undo_.pop_back();
  redo_.push_back(UndoEntry{std::move(map_), std::move(entry.source)});
  map_ = std::move(entry.snapshot);
  last_committed_ = map_;
  dirty_ = true;
  scene_dirty_ = true;
  ++selection_revision_;
  ++map_revision_;
  ++hierarchy_revision_;
  RequestViewRedraw();
}

void EditorScene::Redo() {
  CommitEdit();
  if (redo_.empty()) return;
  UndoEntry entry = std::move(redo_.back());
  redo_.pop_back();
  undo_.push_back(UndoEntry{std::move(map_), std::move(entry.source)});
  map_ = std::move(entry.snapshot);
  last_committed_ = map_;
  dirty_ = true;
  scene_dirty_ = true;
  ++selection_revision_;
  ++map_revision_;
  ++hierarchy_revision_;
  RequestViewRedraw();
}

EditorScene::RevertResult EditorScene::RevertAgentSession(
    const std::string& client) {
  CommitEdit();
  RevertResult res;

  // Find the most recent non-human edit in undo history.
  size_t last_agent_idx = undo_.size();
  for (size_t i = undo_.size(); i > 0; --i) {
    const std::string& src = undo_[i - 1].source;
    if (src == "human") continue;
    if (!client.empty() && src != client) continue;
    last_agent_idx = i - 1;
    break;
  }
  if (last_agent_idx == undo_.size()) {
    res.error = client.empty()
                    ? "No agent edits in undo history to revert."
                    : "No undo steps from '" + client + "' to revert.";
    return res;
  }

  const std::string target =
      client.empty() ? undo_[last_agent_idx].source : client;
  res.client = target;

  // Refuse if a human edit (or another source's edit) happened after the
  // agent's last edit.
  if (last_agent_idx + 1 < undo_.size()) {
    for (size_t i = last_agent_idx + 1; i < undo_.size(); ++i) {
      if (undo_[i].source == "human") {
        res.error =
            "Cannot revert agent session: a human edit was made after the "
            "agent's changes.";
        return res;
      }
    }
    res.error = "Cannot revert session for '" + target + "': edits from '" +
                undo_.back().source + "' occurred afterwards.";
    return res;
  }

  // Count contiguous trailing edits belonging to `target`.
  size_t first_idx = last_agent_idx;
  while (first_idx > 0 && undo_[first_idx - 1].source == target) {
    --first_idx;
  }

  // Also refuse if an earlier edit by the same agent sits behind a human edit
  // in between.
  bool saw_human = false;
  for (size_t i = first_idx; i > 0; --i) {
    const std::string& src = undo_[i - 1].source;
    if (src == "human") {
      saw_human = true;
    } else if (src == target && saw_human) {
      res.error =
          "Cannot revert agent session: a human edit occurred between agent "
          "edits.";
      return res;
    }
  }

  const size_t depth_before = undo_.size();
  const size_t steps = undo_.size() - first_idx;
  for (size_t i = 0; i < steps; ++i) {
    Undo();
  }

  rpc::ActivityEntry entry;
  entry.client = "human";
  entry.tool = "revert_agent_session";
  entry.args_summary = "Reverted " + std::to_string(steps) +
                       (steps == 1 ? " step from " : " steps from ") + target;
  entry.ok = true;
  entry.mutating = false;
  entry.undo_depth_before = depth_before;
  entry.undo_depth_after = undo_.size();
  activity_journal_.Record(std::move(entry));

  res.ok = true;
  res.steps_reverted = steps;
  return res;
}

MapNode* EditorScene::GetSelectedNode() {
  return selected_uid_ ? map_.FindByUid(selected_uid_) : nullptr;
}

const MapNode* EditorScene::GetSelectedNode() const {
  return const_cast<EditorScene*>(this)->GetSelectedNode();
}

void EditorScene::Select(const MapNode* node) {
  const uint64_t next = node ? node->uid : 0;
  if (next == selected_uid_ && selected_asset_.empty()) return;
  selected_uid_ = next;
  if (node) selected_asset_.clear();
  ++selection_revision_;
  RequestViewRedraw();
}

void EditorScene::SelectAsset(const std::string& res_path) {
  if (selected_asset_ == res_path && selected_uid_ == 0) return;
  selected_asset_ = res_path;
  selected_uid_ = 0;
  ++selection_revision_;
  RequestViewRedraw();
}

uint64_t EditorScene::ConsumeRenameRequest() {
  const uint64_t uid = rename_uid_;
  rename_uid_ = 0;
  return uid;
}

MapNode* EditorScene::CreateNode(MapNode* parent, const std::string& name) {
  MapNode* node = map_.AddNode(parent ? parent : map_.GetRoot(), name);
  node->components.push_back({"Transform", {}});
  Select(node);
  MarkChanged();
  ++hierarchy_revision_;
  return node;
}

bool EditorScene::RenameNode(MapNode* node, const std::string& name) {
  if (!node || name.empty() || name == node->name) return false;
  map_.RenameNode(node, name);
  MarkChanged();
  ++hierarchy_revision_;
  return true;
}

bool EditorScene::ReparentNode(MapNode* node, MapNode* new_parent, int index) {
  if (!node) return false;
  if (!new_parent) new_parent = map_.GetRoot();
  if (!map_.ReparentNode(node, new_parent, index)) return false;
  MarkChanged();
  ++hierarchy_revision_;
  return true;
}

bool EditorScene::AddComponent(MapNode* node, const std::string& type) {
  if (!node || node->FindComponent(type)) return false;
  node->components.push_back({type, {}});
  MarkChanged();
  return true;
}

bool EditorScene::RemoveComponent(MapNode* node, size_t index) {
  if (!node || index >= node->components.size()) return false;
  node->components.erase(node->components.begin() +
                         static_cast<ptrdiff_t>(index));
  MarkChanged();
  return true;
}

bool EditorScene::MoveComponent(MapNode* node, size_t from, size_t to) {
  if (!node || from >= node->components.size() ||
      to >= node->components.size() || from == to) {
    return false;
  }
  std::swap(node->components[from], node->components[to]);
  MarkChanged();
  return true;
}

bool EditorScene::ResetComponentToDefaults(MapNode* node, size_t index) {
  if (!node || index >= node->components.size()) return false;
  node->components[index].properties.clear();
  MarkChanged();
  return true;
}

bool EditorScene::SaveAsset(Asset& asset) {
  if (!Assets().Save(asset)) return false;
  scene_dirty_ = true;
  ++map_revision_;
  return true;
}

void EditorScene::ImportModel(const std::string& res_path) {
  if (!GetProject() || IsModelPreloading()) return;
  pending_import_ = res_path;
  if (HasModelAsset(res_path)) {
    FinishModelImport();
  } else {
    StartModelPreload({MakeModelJob(res_path)});
  }
}

void EditorScene::FinishModelImport() {
  Sentry::ScopedTransaction tx("editor.model.import", "asset.import");
  const std::string res_path = std::move(pending_import_);
  pending_import_.clear();
  auto model = GetModelAsset(res_path);
  if (!model) {
    tx.SetStatus(Sentry::SpanStatus::kError);
    console_.Error("Could not import " + res_path);
    return;
  }

  const auto& nodes = model->Nodes();
  std::map<std::string, int> seen;
  std::vector<std::pair<std::string, std::string>> parts;
  for (size_t i = 1; i < nodes.size(); i++) {
    const int count = ++seen[nodes[i].name];
    if (nodes[i].meshes.empty()) continue;
    parts.emplace_back(nodes[i].name, count == 1 ? nodes[i].name
                                                 : nodes[i].name + "#" +
                                                       std::to_string(count));
  }
  if (parts.empty()) {
    tx.SetStatus(Sentry::SpanStatus::kOk);
    tx.SetData("part_count", static_cast<int64_t>(0));
    console_.Warn(res_path + " has nothing to import");
    return;
  }

  const std::string stem = fs::path(res_path).stem().string();
  MapNode* parent = CreateNode(nullptr, stem.empty() ? "Model" : stem);
  for (const auto& [name, model_node] : parts) {
    MapNode* node = map_.AddNode(parent, name);
    node->components.push_back({"Transform", {}});
    ComponentData renderer{"MeshRenderer", {}};
    renderer.properties.Set("mesh", std::string("model"));
    renderer.properties.Set("model", mtext::Resource{res_path});
    renderer.properties.Set("node", model_node);
    node->components.push_back(std::move(renderer));
  }
  Select(parent);
  MarkChanged();
  ++hierarchy_revision_;
  tx.SetData("part_count", static_cast<int64_t>(parts.size()));
  tx.SetStatus(Sentry::SpanStatus::kOk);
  tx.Finish();
  Sentry::RecordUsageCount("mercury.editor.model.imported", 1);
  console_.Info("Imported " + std::to_string(parts.size()) + " objects from " +
                res_path);
}

MapNode* EditorScene::CreatePreset(MapNode* parent, Preset preset) {
  static constexpr const char* kNames[] = {
      "Node",
      "Cube",
      "Sphere",
      "Capsule",
      "Cylinder",
      "Plane",
      "Quad",
      "Sprite",
      "DirectionalLight",
      "Camera",
      "PointLight",
      "AreaLight",
      "LightProbeVolume",
  };
  if (!parent) parent = map_.GetRoot();
  MapNode* node = map_.AddNode(parent, kNames[static_cast<int>(preset)]);

  // New objects always spawn at the local origin (world origin under root)
  // rather than the viewport's current camera target.
  glm::vec3 position(0.0f);
  glm::vec3 rotation(0.0f);
  float size = 1.0f;
  if (view_2d_) {
    size = std::pow(
        10.0f, std::round(std::log10(WorldPerPixel(glm::vec3(0.0f)) * 80.0f)));
  }
  glm::vec3 scale(size);

  auto mesh = [&](const char* shape) {
    ComponentData renderer{"MeshRenderer", {}};
    if (shape) renderer.properties.Set("mesh", std::string(shape));
    node->components.push_back(std::move(renderer));
  };
  switch (preset) {
    case Preset::kEmpty:
      break;
    case Preset::kCube:
      mesh(nullptr);
      node->components.push_back({"BoxCollider", {}});
      break;
    case Preset::kSphere:
      mesh("sphere");
      node->components.push_back({"SphereCollider", {}});
      break;
    case Preset::kCapsule:
      mesh("capsule");
      node->components.push_back({"CapsuleCollider", {}});
      break;
    case Preset::kCylinder:
      mesh("cylinder");
      node->components.push_back({"CylinderCollider", {}});
      break;
    case Preset::kPlane: {
      mesh("plane");
      ComponentData collider{"BoxCollider", {}};
      collider.properties.Set("size", glm::vec3(1.0f, 0.01f, 1.0f));
      node->components.push_back(std::move(collider));
      scale = glm::vec3(10.0f * size, 1.0f, 10.0f * size);
      break;
    }
    case Preset::kQuad:
      mesh("quad");
      break;
    case Preset::kSprite:
      node->components.push_back({"SpriteRenderer", {}});
      break;
    case Preset::kDirectionalLight:
      rotation = glm::vec3(-50.0f, -30.0f, 0.0f);
      scale = glm::vec3(1.0f);
      node->components.push_back({"DirectionalLight", {}});
      break;
    case Preset::kPointLight:
      scale = glm::vec3(1.0f);
      node->components.push_back({"PointLight", {}});
      break;
    case Preset::kAreaLight:
      rotation = glm::vec3(-90.0f, 0.0f, 0.0f);
      scale = glm::vec3(1.0f);
      node->components.push_back({"AreaLight", {}});
      break;
    case Preset::kLightProbeVolume:
      scale = glm::vec3(1.0f);
      node->components.push_back({"LightProbeVolume", {}});
      break;
    case Preset::kCamera: {
      ComponentData camera{"Camera", {}};
      scale = glm::vec3(1.0f);
      if (view_2d_) {
        const float fit = WorldPerPixel(glm::vec3(0.0f)) * scene_size_.y;
        camera.properties.Set("fit_height",
                              static_cast<double>(std::round(fit)));
      }
      bool has_camera = false;
      map_.Visit([&](const MapNode& other) {
        if (&other != node && other.FindComponent("Camera")) has_camera = true;
      });
      if (has_camera) camera.properties.Set("current", false);
      node->components.push_back(std::move(camera));
      break;
    }
  }

  ComponentData transform{"Transform", {}};
  if (position != glm::vec3(0.0f))
    transform.properties.Set("position", position);
  if (rotation != glm::vec3(0.0f))
    transform.properties.Set("rotation", rotation);
  if (scale != glm::vec3(1.0f)) transform.properties.Set("scale", scale);
  node->components.insert(node->components.begin(), std::move(transform));

  Select(node);
  MarkChanged();
  ++hierarchy_revision_;
  Sentry::RecordUsageCount("mercury.editor.preset.created", 1,
                           {{"preset", kNames[static_cast<int>(preset)]}});
  return node;
}

void EditorScene::DeleteSelected() {
  MapNode* node = GetSelectedNode();
  if (!node || node->IsRoot()) return;
  MapNode* parent = node->parent;
  map_.RemoveNode(node);
  Select(parent);
  MarkChanged();
  ++hierarchy_revision_;
}

void EditorScene::DuplicateSelected() {
  MapNode* node = GetSelectedNode();
  if (!node || node->IsRoot()) return;
  if (MapNode* copy = map_.DuplicateNode(node)) {
    Select(copy);
    MarkChanged();
    ++hierarchy_revision_;
  }
}

// ----------------------------------------------------------------- Assets ---

std::vector<std::string> EditorScene::ListProjectFiles(
    const std::vector<std::string>& extensions) const {
  std::vector<std::string> files;
  auto project = GetProject();
  if (!project) return files;
  std::error_code ec;
  for (auto it = fs::recursive_directory_iterator(project->GetRoot(), ec);
       it != fs::recursive_directory_iterator(); it.increment(ec)) {
    if (ec) break;
    const auto name = it->path().filename().string();
    std::error_code entry_ec;
    if (it->is_directory(entry_ec)) {
      if (name.starts_with(".") || name == "build" || name == "Builds" ||
          name == "target" || name.starts_with("cmake-build")) {
        it.disable_recursion_pending();
      }
      continue;
    }
    if (entry_ec || !it->is_regular_file(entry_ec) || entry_ec) continue;
    std::string extension = it->path().extension().string();
    std::transform(extension.begin(), extension.end(), extension.begin(),
                   [](unsigned char c) { return std::tolower(c); });
    if (std::find(extensions.begin(), extensions.end(), extension) !=
        extensions.end()) {
      files.push_back(project->ToResPath(it->path()));
    }
  }
  std::sort(files.begin(), files.end());
  return files;
}

void EditorScene::CreateAsset(const fs::path& dir, const std::string& type) {
  auto project = GetProject();
  if (!project) return;
  std::string base = type == "PhysicsMaterial" ? "physics_material"
                     : type == "PanelSettings" ? "panel_settings"
                                               : "material";
  fs::path file = NextUniqueFile(dir, base, kAssetExtension);
  std::error_code ec;
  fs::create_directories(dir, ec);
  if (Templates::CreateAsset(file, type)) {
    SelectAsset(project->ToResPath(file));
    Sentry::RecordUsageCount("mercury.editor.asset.created", 1,
                             {{"asset_type", type}});
  } else {
    console_.Error("Could not create " + file.string());
  }
}

bool EditorScene::CreateScript(const std::string& class_name) {
  return CreateScript(Templates::ScriptKind::kCppBehaviour, class_name,
                      settings_.open_script_after_create);
}

bool EditorScene::CreateScript(Templates::ScriptKind kind,
                               const std::string& class_name,
                               bool open_after_create) {
  auto project = GetProject();
  if (!project) return false;
  // The LSP/build files must exist before sources do, so clangd can resolve
  // the new files straight away.
  EditorUI::ScaffoldProject(*project);

  std::string error;
  auto file = Templates::CreateScript(project->GetRoot(), class_name, kind,
                                      &error, project->GetLayout());
  if (file.empty()) {
    console_.Error("Could not create script: " + error);
    return false;
  }

  settings_.new_script_kind = kind;
  settings_.open_script_after_create = open_after_create;
  settings_.Save();

  if (project->GetBuildTarget().empty()) {
    const std::string target = Templates::ToTargetName(project->GetName());
    if (!project->SetBuildTarget(target)) {
      console_.Warn(
          "Could not set a valid [build] target; set it in Project "
          "Settings.");
    } else if (project->Save()) {
      console_.Info("Set [build] target = " + target +
                    " so the project builds C++ scripts.");
    } else {
      console_.Warn(
          "Created the script files, but could not save [build] target; set "
          "it in Project Settings.");
    }
  }

  if (kind == Templates::ScriptKind::kCppSystem) {
    console_.Info("Created " + file.string() + ". Play to run the system.");
  } else if (kind == Templates::ScriptKind::kCppEditorSystem) {
    console_.Info("Created " + file.string() +
                  ". Project > Reload Systems builds and loads it.");
  } else {
    console_.Info("Created " + file.string() +
                  ". Build to add it to the Add Component menu.");
  }
  StartScriptReconfigure();
  Sentry::RecordUsageCount("mercury.editor.script.created", 1,
                           {{"script_kind", Templates::ScriptKindName(kind)}});

  if (open_after_create) OpenScriptFile(file);
  return true;
}

void EditorScene::StartScriptReconfigure() {
  if (reconfigure_) {
    reconfigure_pending_ = true;
    return;
  }
  reconfigure_pending_ = false;
  auto project = GetProject();
  if (!project) return;
  const fs::path root = project->GetRoot();
  // Native code from an untrusted project is never executed, and a configure
  // runs its CMake code.
  if (!settings_.IsProjectTrusted(root)) return;
  const fs::path sdk_cmake = cmake_build::SdkCmakeDir();
  if (sdk_cmake.empty() || project->GetBuildTarget().empty()) return;
  std::string build_error;
  const fs::path cmake_dir =
      EditorUI::EnsureProjectCmakeLists(*project, &build_error);
  if (cmake_dir.empty()) {
    console_.Warn("Could not refresh the C++ file list: " + build_error);
    return;
  }
  const fs::path build_dir =
      os::EnsureProjectBuildDir(root, "debug", &build_error);
  if (build_dir.empty()) {
    console_.Warn("Could not refresh the C++ file list: " + build_error);
    return;
  }
  if (!cmake_build::TryAcquireProjectBuild(root)) return;

  cmake_build::CleanStaleConfigure(cmake_dir, build_dir, sdk_cmake);
  auto process = std::make_unique<os::Process>();
  std::string error;
  if (!process->Start(
          cmake_build::ConfigureArguments(cmake_dir, build_dir, sdk_cmake),
          root, &error)) {
    cmake_build::ReleaseProjectBuild(root);
    console_.Warn("Could not refresh the C++ file list: " + error);
    return;
  }
  reconfigure_ = std::move(process);
  reconfigure_root_ = root;
}

void EditorScene::PollScriptReconfigure() {
  if (!reconfigure_) return;
  for (std::string& line : reconfigure_->TakeOutput()) {
    console_.AddProcessOutput(Console::Source::kBuild, std::move(line));
  }
  if (reconfigure_->IsRunning()) return;
  for (std::string& line : reconfigure_->TakeOutput()) {
    console_.AddProcessOutput(Console::Source::kBuild, std::move(line));
  }
  const int code = reconfigure_->GetExitCode().value_or(-1);
  reconfigure_.reset();
  cmake_build::ReleaseProjectBuild(reconfigure_root_);
  if (code == 0) {
    EditorUI::RefreshProjectCompileCommands(reconfigure_root_);
  } else {
    console_.Warn(
        "CMake could not refresh the project; clangd may not see the new "
        "files until the next build (see the output above).");
  }
  reconfigure_root_.clear();
  if (reconfigure_pending_) {
    reconfigure_pending_ = false;
    StartScriptReconfigure();
  }
}

void EditorScene::CancelScriptReconfigure() {
  reconfigure_pending_ = false;
  if (!reconfigure_) return;
  reconfigure_->Kill();
  for (std::string& line : reconfigure_->TakeOutput()) {
    console_.AddProcessOutput(Console::Source::kBuild, std::move(line));
  }
  reconfigure_.reset();
  cmake_build::ReleaseProjectBuild(reconfigure_root_);
  reconfigure_root_.clear();
}

bool EditorScene::CreateFolder(const fs::path& dir, const std::string& name) {
  auto project = GetProject();
  if (!project || name.empty() || name == "." || name == ".." ||
      name.find('/') != std::string::npos ||
      name.find('\\') != std::string::npos ||
      name.find('\0') != std::string::npos) {
    console_.Error("Could not create folder: invalid folder name");
    return false;
  }
  const fs::path target = project->Resolve((dir / name).string());
  if (target.empty()) {
    console_.Error("Could not create folder: path escapes project root");
    return false;
  }
  std::error_code ec;
  const bool ok = fs::create_directories(target, ec);
  if (ec) {
    console_.Error("Could not create folder: " + ec.message());
    return false;
  }
  return ok || fs::is_directory(target, ec);
}

bool EditorScene::DeleteProjectPath(const fs::path& target) {
  auto project = GetProject();
  if (!project) return false;
  // Judge the entry itself, not what it points at: a symlink is removed as a
  // link, but a path that goes *through* a symlinked folder is refused.
  std::error_code root_ec, parent_ec, ec;
  const fs::path real_root = fs::weakly_canonical(project->GetRoot(), root_ec);
  const fs::path real_parent = fs::weakly_canonical(
      fs::absolute(target, parent_ec).lexically_normal().parent_path(),
      parent_ec);
  const fs::path entry = real_parent / target.filename();
  const fs::path relative = entry.lexically_relative(real_root);
  if (root_ec || parent_ec || target.filename().empty() || relative.empty() ||
      relative == "." || *relative.begin() == "..") {
    console_.Error("Refusing to delete a path outside the project");
    return false;
  }
  fs::remove_all(entry, ec);
  if (ec) {
    console_.Error("Could not delete: " + ec.message());
    return false;
  }
  selected_asset_.clear();
  ++selection_revision_;
  return true;
}

bool EditorScene::BuildGame(const std::string& output_str) {
  ReleaseBuild::Options options;
  options.compression = PackCompressionFromName(settings_.pack_compression);
  options.pack_all_files = settings_.pack_all_files;
  if (auto project = GetProject()) {
    options.metadata = ReleaseBuild::ResolveMetadata(*project);
  }
  return BuildGame(output_str, options);
}

bool EditorScene::BuildGame(const std::string& output_str,
                            const ReleaseBuild::Options& options) {
  auto project = GetProject();
  if (!project) return false;
  // The output folder is cleaned of old packs and written to, so it has to be
  // inside the project; a project file must not aim the build elsewhere.
  const fs::path output = project->Resolve(output_str);
  std::error_code ec;
  if (output_str.empty() || output.empty()) {
    console_.Error("The build output folder must be inside the project");
    return false;
  }
  if (fs::equivalent(output, project->GetRoot(), ec)) {
    console_.Error("Invalid build output folder");
    return false;
  }
  if (output_str != project->GetBuildOutput()) {
    project->SetBuildOutput(output_str);
    if (!project->Save()) console_.Error("Could not save the project file");
  }
  if (!SaveMap()) return false;
  ReleaseBuild::Options resolved = options;
  resolved.max_archive_bytes =
      options.max_archive_bytes > 0
          ? options.max_archive_bytes
          : (static_cast<uint64_t>(settings_.pack_size_mb) << 20);
  release_.Start(*project, output, resolved);
  return true;
}

void EditorScene::OpenInUIBuilder(const std::string& res_path) {
  Sentry::RecordUsageCount("mercury.editor.tool.opened", 1,
                           {{"tool", "ui_builder"}});
  if (ui_builder_.IsOpen() && ui_builder_.path() == res_path) {
    if (!settings_.show_ui_builder) {
      settings_.show_ui_builder = true;
      settings_.Save();
    }
    focus_ui_builder_ = true;
    return;
  }
  if (ui_builder_.IsDirty()) ui_builder_.Save();
  if (ui_builder_.Open(res_path)) {
    if (!settings_.show_ui_builder) {
      settings_.show_ui_builder = true;
      settings_.Save();
    }
    focus_ui_builder_ = true;
  }
}

void EditorScene::OpenInInputActions(const std::string& res_path) {
  Sentry::RecordUsageCount("mercury.editor.tool.opened", 1,
                           {{"tool", "input_actions"}});
  if (input_actions_.path() != res_path) {
    if (input_actions_.IsDirty()) input_actions_.Save();
    if (!input_actions_.Open(res_path)) return;
  }
  if (!settings_.show_input_actions) {
    settings_.show_input_actions = true;
    settings_.Save();
  }
  focus_input_actions_ = true;
}

void EditorScene::OpenInAnimator(const std::string& res_path) {
  Sentry::RecordUsageCount("mercury.editor.tool.opened", 1,
                           {{"tool", "animator"}});
  if (animator_.path() != res_path) {
    if (animator_.IsDirty()) animator_.Save();
    if (!animator_.Open(res_path)) return;
  }
  if (!settings_.show_animator) {
    settings_.show_animator = true;
    settings_.Save();
  }
  focus_animator_ = true;
}

bool EditorScene::ConsumeUIBuilderFocusRequest() {
  const bool v = focus_ui_builder_;
  focus_ui_builder_ = false;
  return v;
}

bool EditorScene::ConsumeInputActionsFocusRequest() {
  const bool v = focus_input_actions_;
  focus_input_actions_ = false;
  return v;
}

bool EditorScene::ConsumeAnimatorFocusRequest() {
  const bool v = focus_animator_;
  focus_animator_ = false;
  return v;
}

void EditorScene::CreateAnimatorFile(const fs::path& dir) {
  auto project = GetProject();
  if (!project) return;
  std::error_code ec;
  fs::create_directories(dir, ec);
  fs::path file = NextUniqueFile(dir, "animator", kAnimatorExtension);
  if (!Templates::CreateAnimatorController(file)) {
    console_.Error("Could not create " + file.string());
    return;
  }
  const std::string res_path = project->ToResPath(file);
  console_.Info("Created " + res_path);
  OpenInAnimator(res_path);
}

void EditorScene::PreviewAudioClip(const std::string& res_path, float volume,
                                   float pitch) {
  auto project = GetProject();
  if (!project || res_path.empty()) return;
  if (!preview_audio_) {
    preview_audio_ = std::make_unique<AudioSystem>();
    const bool no_device =
        std::getenv("MERCURY_AUDIO") != nullptr &&
        std::string_view(std::getenv("MERCURY_AUDIO")) == "none";
    if (!preview_audio_->Initialize(
            [project](std::string_view p) {
              return project->Resolve(p).string();
            },
            no_device)) {
      preview_audio_.reset();
      return;
    }
    preview_audio_source_ = preview_audio_->CreateSource();
  }
  preview_audio_->Stop(preview_audio_source_);
  preview_audio_->SetVolume(preview_audio_source_, volume);
  preview_audio_->SetPitch(preview_audio_source_, pitch);
  preview_audio_->SetClip(preview_audio_source_, res_path);
  preview_audio_->Play(preview_audio_source_);
}

void EditorScene::StopAudioPreview() {
  if (preview_audio_ && preview_audio_source_ != 0) {
    preview_audio_->Stop(preview_audio_source_);
  }
}

bool EditorScene::IsAudioPreviewPlaying() const {
  return preview_audio_ && preview_audio_source_ != 0 &&
         preview_audio_->IsPlaying(preview_audio_source_);
}

float EditorScene::GetAudioClipLength(const std::string& res_path) {
  auto project = GetProject();
  if (!project || res_path.empty()) return 0.0f;
  if (!preview_audio_) {
    preview_audio_ = std::make_unique<AudioSystem>();
    const bool no_device =
        std::getenv("MERCURY_AUDIO") != nullptr &&
        std::string_view(std::getenv("MERCURY_AUDIO")) == "none";
    if (!preview_audio_->Initialize(
            [project](std::string_view p) {
              return project->Resolve(p).string();
            },
            no_device)) {
      preview_audio_.reset();
      return 0.0f;
    }
    preview_audio_source_ = preview_audio_->CreateSource();
  }
  return preview_audio_->GetClipLength(res_path);
}

void EditorScene::CreateInputActionsFile(const fs::path& dir) {
  auto project = GetProject();
  if (!project) return;
  std::error_code ec;
  fs::create_directories(dir, ec);
  fs::path file = NextUniqueFile(dir, "actions", kInputActionsExtension);
  if (!Templates::CreateInputActions(file, project->GetLayout())) {
    console_.Error("Could not create " + file.string());
    return;
  }
  const std::string res_path = project->ToResPath(file);
  console_.Info("Created " + res_path);
  if (project->GetInputActionsPath().empty()) {
    project->SetInputActionsPath(res_path);
    project->Save();
  }
  OpenInInputActions(res_path);
}

void EditorScene::CreateUIFile(const fs::path& dir, const std::string& kind) {
  auto project = GetProject();
  if (!project) return;
  std::error_code ec;
  fs::create_directories(dir, ec);
  const bool uxml = kind == "uxml";
  const std::string base = uxml ? "new_document" : "new_style";
  const std::string extension =
      uxml ? std::string(kUxmlExtension) : std::string(kUssExtension);
  fs::path file = NextUniqueFile(dir, base, extension);
  const bool ok =
      uxml ? Templates::CreateUxml(file) : Templates::CreateUss(file);
  if (!ok) {
    console_.Error("Could not create " + file.string());
    return;
  }
  const std::string res_path = project->ToResPath(file);
  console_.Info("Created " + res_path);
  if (uxml) OpenInUIBuilder(res_path);
}

std::vector<std::string> EditorScene::BuildIdeEnvironment() const {
  std::vector<std::string> env;
  const os::EngineSdkPaths sdk = os::EngineSdkDir();
  if (!sdk.root.empty()) {
    env.push_back("MERCURY_SDK=" + sdk.root.string());
  }
  if (!sdk.include_dirs.empty()) {
#if defined(_WIN32)
    constexpr char kSep = ';';
#else
    constexpr char kSep = ':';
#endif
    std::string joined;
    for (const auto& dir : sdk.include_dirs) {
      if (!joined.empty()) joined.push_back(kSep);
      joined += dir.string();
    }
    auto extend = [&](const char* var) {
      std::string val = joined;
      if (const char* existing = std::getenv(var);
          existing && existing[0] != '\0') {
        val.push_back(kSep);
        val += existing;
      }
      env.push_back(std::string(var) + "=" + val);
    };
    extend("INCLUDE");
    extend("CPATH");
    extend("CPLUS_INCLUDE_PATH");
  }
  return env;
}

std::string EditorScene::DetectDefaultIdeCommand() {
  static constexpr const char* kCandidates[] = {
      "code", "cursor", "zed", "clion", "subl", "nvim", "hx"};
  for (const char* candidate : kCandidates) {
    if (os::IsOnPath(candidate)) {
      if (std::string_view(candidate) == "code" ||
          std::string_view(candidate) == "cursor") {
        return std::string(candidate) + " \"{project}\" -g \"{file}:{line}\"";
      }
      if (std::string_view(candidate) == "zed") {
        return "zed \"{project}\" \"{file}:{line}\"";
      }
      if (std::string_view(candidate) == "subl") {
        return "subl \"{project}\" \"{file}:{line}\"";
      }
      return std::string(candidate) + " \"{project}\"";
    }
  }
  return {};
}

namespace {

std::vector<std::string> TokenizeCommand(const std::string& command) {
  std::vector<std::string> args;
  std::string current;
  bool quoted = false;
  for (char c : command) {
    if (c == '"') {
      quoted = !quoted;
    } else if (c == ' ' && !quoted) {
      if (!current.empty()) args.push_back(std::move(current));
      current.clear();
    } else {
      current.push_back(c);
    }
  }
  if (!current.empty()) args.push_back(std::move(current));
  return args;
}

void SubstitutePlaceholders(std::vector<std::string>& args,
                            const std::filesystem::path& project_root,
                            const std::filesystem::path& file, int line) {
  const std::string line_str = line > 0 ? std::to_string(line) : "1";
  for (auto& arg : args) {
    auto replace = [&](const std::string& key, const std::string& value) {
      for (size_t pos; (pos = arg.find(key)) != std::string::npos;) {
        arg.replace(pos, key.size(), value);
      }
    };
    replace("{file}", file.string());
    replace("{project}", project_root.string());
    replace("{line}", line_str);
  }
}

}  // namespace

bool EditorScene::OpenProjectInIDE() {
  auto project = GetProject();
  if (!project) {
    console_.Warn("Open in IDE: no project is open");
    return false;
  }

  // Ensure .clangd, CMakePresets.json, CMakeUserPresets.json, and
  // compile_commands.json are up to date before launching the IDE.
  EditorUI::ScaffoldProject(*project);
  EditorUI::RefreshProjectCompileCommands(project->GetRoot());

  const std::vector<std::string> ide_env = BuildIdeEnvironment();
  std::string cmd_template = settings_.external_editor;
  if (cmd_template.empty()) {
    cmd_template = DetectDefaultIdeCommand();
  }
  if (cmd_template.empty()) {
    if (!os::OpenWithDefaultApp(project->GetRoot())) {
      console_.Error("Open in IDE: could not open " +
                     project->GetRoot().string());
      return false;
    }
    return true;
  }

  auto args = TokenizeCommand(cmd_template);
  if (args.empty()) return false;
  // When opening the project (no specific file), strip file-only arguments
  // (like "-g {file}:{line}") and pass the project root cleanly.
  std::vector<std::string> filtered;
  bool has_project_placeholder = false;
  for (size_t i = 0; i < args.size(); ++i) {
    if (args[i].find("{project}") != std::string::npos) {
      has_project_placeholder = true;
    }
    if (args[i].find("{file}") != std::string::npos) {
      if (!filtered.empty() &&
          (filtered.back() == "-g" || filtered.back() == "--goto")) {
        filtered.pop_back();
      }
      continue;
    }
    filtered.push_back(args[i]);
  }
  if (!has_project_placeholder) {
    filtered.push_back("{project}");
  }
  SubstitutePlaceholders(filtered, project->GetRoot(), project->GetRoot(), 0);

  std::string error;
  if (!os::LaunchDetached(filtered, &error, ide_env)) {
    console_.Error("Open in IDE: " + error);
    return false;
  }
  console_.Info("Opened project in IDE (" + filtered[0] +
                ") with Mercury SDK include paths");
  return true;
}

void EditorScene::OpenScriptFile(const fs::path& file, int line) {
  OpenInExternalEditor(file, line);
}

void EditorScene::OpenInExternalEditor(const fs::path& file, int line) {
  auto project = GetProject();
  std::string cmd_template = settings_.external_editor;
  if (cmd_template.empty()) {
    cmd_template = DetectDefaultIdeCommand();
  }
  if (cmd_template.empty()) {
    if (!os::OpenWithDefaultApp(file)) {
      console_.Error("Could not open " + file.string());
    }
    return;
  }
  auto args = TokenizeCommand(cmd_template);
  SubstitutePlaceholders(args, project ? project->GetRoot() : fs::path(), file,
                         line);
  std::string error;
  if (!os::LaunchDetached(args, &error, BuildIdeEnvironment())) {
    console_.Error("External editor: " + error);
  }
}

}  // namespace Mercury
