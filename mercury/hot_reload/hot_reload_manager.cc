// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#include "hot_reload/hot_reload_manager.h"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <format>
#include <set>
#include <system_error>

#include <nlohmann/json.hpp>

#include "animation/animator_controller.h"
#include "audio/audio_system.h"
#include "debugger/debugger.h"
#include "input/input_actions.h"
#include "introspection/variant_json.h"
#include "os/filesystem.h"
#include "project/asset_database.h"
#include "project/map.h"
#include "project/prefab_cache.h"
#include "properties/model.h"
#include "scene/map_scene.h"
#include "ui/resources.h"
#include "ui/style_sheet.h"
#include "ui/ui_texture.h"
#include "ui/uxml.h"

namespace Mercury::hot_reload {

namespace fs = std::filesystem;
using json = nlohmann::json;

namespace {

std::string ToLower(std::string_view sv) {
  std::string out(sv);
  std::transform(out.begin(), out.end(), out.begin(), [](unsigned char c) {
    return static_cast<char>(std::tolower(c));
  });
  return out;
}

int64_t NowEpochMs() {
  return std::chrono::duration_cast<std::chrono::milliseconds>(
             std::chrono::system_clock::now().time_since_epoch())
      .count();
}

double ElapsedMs(std::chrono::steady_clock::time_point start) {
  return std::chrono::duration<double, std::milli>(
             std::chrono::steady_clock::now() - start)
      .count();
}

std::string ShaderBaseName(std::string_view filename) {
  std::string name = fs::path(filename).filename().string();
  if (name.ends_with(".shbin")) name.resize(name.size() - 6);
  // Strip backend suffix (e.g. .mtl, .spv, .essl).
  for (std::string_view suffix : {".mtl", ".spv", ".essl", ".dx11"}) {
    if (name.ends_with(suffix)) {
      name.resize(name.size() - suffix.size());
      break;
    }
  }
  return name;
}

mtext::Variant JsonToVariant(const json& val) {
  if (val.is_null()) return mtext::Variant();
  if (val.is_boolean()) return mtext::Variant(val.get<bool>());
  if (val.is_number_integer()) return mtext::Variant(val.get<int64_t>());
  if (val.is_number_float()) return mtext::Variant(val.get<double>());
  if (val.is_string()) return mtext::Variant(val.get<std::string>());
  if (val.is_object()) {
    if (val.contains("vec2") && val["vec2"].is_array() &&
        val["vec2"].size() == 2) {
      return mtext::Variant(glm::vec2(val["vec2"][0].get<float>(),
                                      val["vec2"][1].get<float>()));
    }
    if (val.contains("vec3") && val["vec3"].is_array() &&
        val["vec3"].size() == 3) {
      return mtext::Variant(glm::vec3(val["vec3"][0].get<float>(),
                                      val["vec3"][1].get<float>(),
                                      val["vec3"][2].get<float>()));
    }
    if (val.contains("color") && val["color"].is_array() &&
        val["color"].size() == 4) {
      return mtext::Variant(mtext::Color{glm::vec4(
          val["color"][0].get<float>(), val["color"][1].get<float>(),
          val["color"][2].get<float>(), val["color"][3].get<float>())});
    }
    if (val.contains("res") && val["res"].is_string()) {
      return mtext::Variant(mtext::Resource{val["res"].get<std::string>()});
    }
    if (val.contains("path") && val["path"].is_string()) {
      return mtext::Variant(mtext::NodePath{val["path"].get<std::string>()});
    }
  }
  if (val.is_array()) {
    mtext::Array arr;
    arr.reserve(val.size());
    for (const auto& item : val) arr.push_back(JsonToVariant(item));
    return mtext::Variant(std::move(arr));
  }
  return mtext::Variant();
}

json EventToJson(const HotReloadEvent& ev) {
  return json{
      {"seq", ev.seq},
      {"timestamp_ms", ev.timestamp_ms},
      {"kind", HotReloadAssetKindName(ev.kind)},
      {"path", ev.path},
      {"success", ev.success},
      {"duration_ms", ev.duration_ms},
      {"message", ev.message},
  };
}

}  // namespace

const char* HotReloadAssetKindName(HotReloadAssetKind kind) {
  switch (kind) {
    case HotReloadAssetKind::kMaterial:
      return "material";
    case HotReloadAssetKind::kTexture:
      return "texture";
    case HotReloadAssetKind::kModel:
      return "model";
    case HotReloadAssetKind::kShader:
      return "shader";
    case HotReloadAssetKind::kAudio:
      return "audio";
    case HotReloadAssetKind::kUxml:
      return "uxml";
    case HotReloadAssetKind::kUss:
      return "uss";
    case HotReloadAssetKind::kInputActions:
      return "input_actions";
    case HotReloadAssetKind::kPrefab:
      return "prefab";
    case HotReloadAssetKind::kAnimation:
      return "animation";
    case HotReloadAssetKind::kScriptModule:
      return "script_module";
    case HotReloadAssetKind::kUnknown:
      return "unknown";
  }
  return "unknown";
}

HotReloadAssetKind ClassifyAssetPath(std::string_view path) {
  const std::string ext = ToLower(fs::path(path).extension().string());
  if (ext == ".masset") return HotReloadAssetKind::kMaterial;
  if (ext == ".png" || ext == ".jpg" || ext == ".jpeg" || ext == ".tga" ||
      ext == ".bmp" || ext == ".hdr" || ext == ".exr") {
    return HotReloadAssetKind::kTexture;
  }
  if (ext == ".obj" || ext == ".gltf" || ext == ".glb" || ext == ".fbx") {
    return HotReloadAssetKind::kModel;
  }
  if (ext == ".shbin") return HotReloadAssetKind::kShader;
  if (ext == ".wav" || ext == ".ogg" || ext == ".mp3" || ext == ".flac" ||
      ext == ".maudio") {
    return HotReloadAssetKind::kAudio;
  }
  if (ext == ".uxml") return HotReloadAssetKind::kUxml;
  if (ext == ".uss") return HotReloadAssetKind::kUss;
  if (ext == ".minput") return HotReloadAssetKind::kInputActions;
  if (ext == ".mprefab") return HotReloadAssetKind::kPrefab;
  if (ext == ".manim") return HotReloadAssetKind::kAnimation;
  if (ext == ".dylib" || ext == ".so" || ext == ".dll") {
    return HotReloadAssetKind::kScriptModule;
  }
  return HotReloadAssetKind::kUnknown;
}

HotReloadManager::HotReloadManager(MapScene& scene)
    : scene_(scene), live_tuning_(scene), scripts_(scene) {}

HotReloadManager::~HotReloadManager() { Disable(); }

bool HotReloadManager::Enable(bool start_watcher, FileWatcherOptions options) {
  if (!watcher_) {
    watcher_ = std::make_unique<FileWatcher>(std::move(options));
    watcher_->SetCallback([this](const std::vector<FileChangeEvent>& events) {
      for (const FileChangeEvent& ev : events) {
        EnqueueChange(ev);
      }
    });
  }
  if (auto project = scene_.GetProject()) {
    const fs::path root = project->GetRoot();
    std::error_code ec;
    if (!root.empty() && fs::exists(root, ec) && !ec) {
      watcher_->AddRoot(root, "res://", true);
    }
  }
  enabled_.store(true);
  if (start_watcher) {
    watcher_->SnapshotBaseline();
    return watcher_->Start();
  }
  watcher_->SnapshotBaseline();
  return true;
}

void HotReloadManager::Disable() {
  enabled_.store(false);
  if (watcher_) {
    watcher_->Stop();
    watcher_->ClearRoots();
  }
  std::lock_guard lock(queue_mutex_);
  pending_.clear();
}

void HotReloadManager::WatchPath(const fs::path& path, std::string tag,
                                 bool recursive) {
  if (!watcher_) {
    watcher_ = std::make_unique<FileWatcher>();
    watcher_->SetCallback([this](const std::vector<FileChangeEvent>& events) {
      for (const FileChangeEvent& ev : events) {
        EnqueueChange(ev);
      }
    });
  }
  watcher_->AddRoot(path, std::move(tag), recursive);
  if (watcher_->IsRunning()) {
    // Next scan picks it up cleanly.
  }
}

void HotReloadManager::SetShaderReloadCallback(ShaderReloadFn fn) {
  shader_reload_fn_ = std::move(fn);
}

void HotReloadManager::AddDataAssetReloadListener(DataAssetReloadFn fn) {
  if (fn) data_asset_listeners_.push_back(std::move(fn));
}

void HotReloadManager::AddReloadListener(ReloadListenerFn fn) {
  if (fn) reload_listeners_.push_back(std::move(fn));
}

void HotReloadManager::EnqueueChange(const FileChangeEvent& event) {
  if (event.kind == FileChangeKind::kRemoved) {
    // Keep live asset intact on deletion (avoids transient crash during
    // external tool writes or editor deletes).
    return;
  }
  if (ClassifyAssetPath(event.path.string()) == HotReloadAssetKind::kUnknown) {
    return;
  }
  std::lock_guard lock(queue_mutex_);
  // Deduplicate queued changes for the same absolute path.
  for (auto& existing : pending_) {
    if (existing.path == event.path) {
      existing = event;
      return;
    }
  }
  pending_.push_back(event);
}

size_t HotReloadManager::PollAndFlush(bool ignore_debounce) {
  if (watcher_) {
    watcher_->PollNow(ignore_debounce);
  }
  return FlushPending();
}

size_t HotReloadManager::FlushPending() {
  std::deque<FileChangeEvent> batch;
  {
    std::lock_guard lock(queue_mutex_);
    if (pending_.empty()) return 0;
    batch.swap(pending_);
  }

  size_t processed = 0;
  for (const FileChangeEvent& ev : batch) {
    const HotReloadAssetKind kind = ClassifyAssetPath(ev.path.string());
    if (kind == HotReloadAssetKind::kUnknown) continue;
    std::string display_path;
    if (ev.tag == "res://" && !ev.relative_path.empty()) {
      display_path = "res://" + ev.relative_path;
    } else if (ev.tag == "shader://" && !ev.relative_path.empty()) {
      display_path = ev.relative_path;
    } else {
      display_path = ToResPath(ev.path);
    }
    HotReloadEvent result = ReloadOne(display_path, ev.path, kind);
    RecordEvent(std::move(result));
    processed++;
  }
  return processed;
}

std::string HotReloadManager::ToResPath(const fs::path& abs_path) const {
  if (auto project = scene_.GetProject()) {
    std::error_code ec;
    const fs::path rel = abs_path.lexically_relative(project->GetRoot());
    if (!rel.empty() && !rel.native().empty() &&
        rel.generic_string().find("..") != 0) {
      return "res://" + rel.generic_string();
    }
  }
  return abs_path.string();
}

HotReloadEvent HotReloadManager::ReloadAsset(std::string_view path) {
  fs::path abs_path;
  std::string display_path(path);
  if (path.starts_with("res://")) {
    if (auto project = scene_.GetProject()) {
      abs_path = project->Resolve(path);
    }
  } else {
    abs_path = fs::path(path);
    display_path = ToResPath(abs_path);
  }
  const HotReloadAssetKind kind = ClassifyAssetPath(path);
  HotReloadEvent ev = ReloadOne(display_path, abs_path, kind);
  RecordEvent(ev);
  return ev;
}

std::vector<HotReloadEvent> HotReloadManager::ReloadAllAssets() {
  std::vector<HotReloadEvent> results;
  for (const std::string& path : scene_.ListCachedAssetPaths()) {
    results.push_back(ReloadAsset(path));
  }
  return results;
}

HotReloadEvent HotReloadManager::ReloadOne(const std::string& path,
                                           const fs::path& abs_path,
                                           HotReloadAssetKind kind) {
  switch (kind) {
    case HotReloadAssetKind::kMaterial:
      return ReloadMaterialOrDataAsset(path, abs_path);
    case HotReloadAssetKind::kTexture:
      return ReloadTexture(path, abs_path);
    case HotReloadAssetKind::kModel:
      return ReloadModel(path, abs_path);
    case HotReloadAssetKind::kShader:
      return ReloadShader(ShaderBaseName(path), abs_path);
    case HotReloadAssetKind::kAudio:
      return ReloadAudio(path, abs_path);
    case HotReloadAssetKind::kUxml:
      return ReloadUxml(path, abs_path);
    case HotReloadAssetKind::kUss:
      return ReloadUss(path, abs_path);
    case HotReloadAssetKind::kInputActions:
      return ReloadInputActions(path, abs_path);
    case HotReloadAssetKind::kPrefab:
      return ReloadPrefab(path, abs_path);
    case HotReloadAssetKind::kAnimation:
      return ReloadAnimation(path, abs_path);
    case HotReloadAssetKind::kScriptModule:
      return ReloadScriptModule(abs_path);
    case HotReloadAssetKind::kUnknown:
      break;
  }
  HotReloadEvent ev;
  ev.timestamp_ms = NowEpochMs();
  ev.kind = kind;
  ev.path = path;
  ev.success = false;
  ev.message = std::format("unsupported hot-reload asset type: {}", path);
  return ev;
}

HotReloadEvent HotReloadManager::ReloadMaterialOrDataAsset(
    std::string_view res_path, const fs::path& abs) {
  const auto start = std::chrono::steady_clock::now();
  HotReloadEvent ev;
  ev.timestamp_ms = NowEpochMs();
  ev.kind = HotReloadAssetKind::kMaterial;
  ev.path = std::string(res_path);

  if (abs.empty()) {
    ev.message = std::format("could not resolve {}", res_path);
    ev.duration_ms = ElapsedMs(start);
    return ev;
  }

  // Atomic parse-before-swap: if the edited .masset is invalid/malformed, keep
  // the previous cached Asset untouched!
  Asset fresh;
  std::string error;
  if (!LoadAssetFile(abs, fresh, &error)) {
    ev.message = std::format("kept previous asset (parse error: {})", error);
    ev.duration_ms = ElapsedMs(start);
    PDebug::warn("Hot-reload failed for {}: {}", res_path, error);
    return ev;
  }
  fresh.path = std::string(res_path);

  scene_.Assets().ForgetOverride(res_path);
  scene_.Assets().ReplaceCached(res_path, std::make_shared<Asset>(fresh), abs);

  size_t updated_entities = 0;
  if (fresh.type == "Material") {
    updated_entities = scene_.ReloadMaterialReferences(res_path);
  } else if (fresh.type == "PanelSettings") {
    updated_entities = scene_.ReloadPanelSettings(res_path);
  }

  for (const auto& listener : data_asset_listeners_) {
    listener(res_path, fresh.type);
  }

  ev.success = true;
  ev.duration_ms = ElapsedMs(start);
  ev.message = std::format("reloaded {} ({} entities updated)", fresh.type,
                           updated_entities);
  PDebug::info("Hot-reloaded {} ({} entities, {:.1f} ms)", res_path,
               updated_entities, ev.duration_ms);
  return ev;
}

HotReloadEvent HotReloadManager::ReloadTexture(std::string_view res_path,
                                               const fs::path& abs) {
  const auto start = std::chrono::steady_clock::now();
  HotReloadEvent ev;
  ev.timestamp_ms = NowEpochMs();
  ev.kind = HotReloadAssetKind::kTexture;
  ev.path = std::string(res_path);

  if (abs.empty()) {
    ev.message = std::format("could not resolve {}", res_path);
    ev.duration_ms = ElapsedMs(start);
    return ev;
  }

  auto decoded = ImageData::Load(abs.string());
  if (!decoded) {
    ev.message = "kept previous texture (failed to decode image)";
    ev.duration_ms = ElapsedMs(start);
    PDebug::warn("Hot-reload failed for texture {}: decode failed", res_path);
    return ev;
  }

  size_t updated = scene_.ReloadImageAsset(res_path, decoded);
  // Also invalidate UI texture cache so images inside UXML/USS update live.
  scene_.GetUI().resources().InvalidateTexture(res_path);
  UI::UITextureRegistry::Instance().InvalidatePath(abs.string());

  ev.success = true;
  ev.duration_ms = ElapsedMs(start);
  ev.message =
      std::format("reloaded texture ({}x{}, {} materials updated)",
                  decoded->width, decoded->height, updated);
  PDebug::info("Hot-reloaded texture {} ({}x{}, {:.1f} ms)", res_path,
               decoded->width, decoded->height, ev.duration_ms);
  return ev;
}

HotReloadEvent HotReloadManager::ReloadModel(std::string_view res_path,
                                             const fs::path& abs) {
  const auto start = std::chrono::steady_clock::now();
  HotReloadEvent ev;
  ev.timestamp_ms = NowEpochMs();
  ev.kind = HotReloadAssetKind::kModel;
  ev.path = std::string(res_path);

  if (abs.empty()) {
    ev.message = std::format("could not resolve {}", res_path);
    ev.duration_ms = ElapsedMs(start);
    return ev;
  }

  std::string error;
  auto fresh_model = scene_.LoadFreshModel(res_path, abs, &error);
  if (!fresh_model) {
    ev.message = std::format("kept previous model ({})", error);
    ev.duration_ms = ElapsedMs(start);
    PDebug::warn("Hot-reload failed for model {}: {}", res_path, error);
    return ev;
  }

  const size_t updated = scene_.ReloadModelReferences(res_path, fresh_model);
  ev.success = true;
  ev.duration_ms = ElapsedMs(start);
  ev.message = std::format("reloaded model ({} meshes, {} entities updated)",
                           fresh_model->Meshes().size(), updated);
  PDebug::info("Hot-reloaded model {} ({} entities, {:.1f} ms)", res_path,
               updated, ev.duration_ms);
  return ev;
}

HotReloadEvent HotReloadManager::ReloadShader(std::string_view name,
                                              const fs::path& abs) {
  const auto start = std::chrono::steady_clock::now();
  HotReloadEvent ev;
  ev.timestamp_ms = NowEpochMs();
  ev.kind = HotReloadAssetKind::kShader;
  ev.path = abs.empty() ? std::string(name) : abs.string();

  if (!shader_reload_fn_) {
    ev.message = "no shader reload backend attached";
    ev.duration_ms = ElapsedMs(start);
    return ev;
  }
  const bool ok = shader_reload_fn_(name);
  ev.success = ok;
  ev.duration_ms = ElapsedMs(start);
  ev.message = ok ? std::format("reloaded shader '{}'", name)
                  : std::format("kept previous shader '{}' (reload failed)",
                                name);
  if (ok) {
    PDebug::info("Hot-reloaded shader '{}' ({:.1f} ms)", name, ev.duration_ms);
  } else {
    PDebug::warn("Hot-reload failed for shader '{}'", name);
  }
  return ev;
}

HotReloadEvent HotReloadManager::ReloadAudio(std::string_view res_path,
                                             const fs::path& abs) {
  const auto start = std::chrono::steady_clock::now();
  HotReloadEvent ev;
  ev.timestamp_ms = NowEpochMs();
  ev.kind = HotReloadAssetKind::kAudio;
  ev.path = std::string(res_path);

  if (abs.empty()) {
    ev.message = std::format("could not resolve {}", res_path);
    ev.duration_ms = ElapsedMs(start);
    return ev;
  }

  const std::string ext = ToLower(abs.extension().string());
  if (ext == ".maudio") {
    auto text = os::ReadText(abs);
    if (!text) {
      ev.message = "could not read audio mixer file";
      ev.duration_ms = ElapsedMs(start);
      return ev;
    }
    AudioSystem* audio = scene_.GetAudio();
    if (!audio) {
      ev.message = "audio system is not active";
      ev.duration_ms = ElapsedMs(start);
      return ev;
    }
    std::string error;
    if (!audio->LoadMixerFromString(*text, &error)) {
      ev.message = std::format("kept previous mixer ({})", error);
      ev.duration_ms = ElapsedMs(start);
      PDebug::warn("Hot-reload failed for audio mixer {}: {}", res_path, error);
      return ev;
    }
    ev.success = true;
    ev.duration_ms = ElapsedMs(start);
    ev.message = "reloaded audio mixer";
    PDebug::info("Hot-reloaded audio mixer {} ({:.1f} ms)", res_path,
                 ev.duration_ms);
    return ev;
  }

  // Audio clip (.wav/.ogg/.mp3/.flac): rebind active AudioSources referencing
  // this res:// path while preserving volume/pitch/loop/spatial settings.
  const size_t updated = scene_.ReloadAudioClipReferences(res_path);
  ev.success = true;
  ev.duration_ms = ElapsedMs(start);
  ev.message = std::format("refreshed audio clip ({} sources updated)",
                           updated);
  PDebug::info("Hot-reloaded audio clip {} ({} sources, {:.1f} ms)", res_path,
               updated, ev.duration_ms);
  return ev;
}

HotReloadEvent HotReloadManager::ReloadUxml(std::string_view res_path,
                                            const fs::path& abs) {
  const auto start = std::chrono::steady_clock::now();
  HotReloadEvent ev;
  ev.timestamp_ms = NowEpochMs();
  ev.kind = HotReloadAssetKind::kUxml;
  ev.path = std::string(res_path);

  if (abs.empty()) {
    ev.message = std::format("could not resolve {}", res_path);
    ev.duration_ms = ElapsedMs(start);
    return ev;
  }

  auto text = os::ReadText(abs);
  if (!text) {
    ev.message = "kept previous UXML (could not read file)";
    ev.duration_ms = ElapsedMs(start);
    return ev;
  }
  std::vector<UI::UxmlError> errors;
  auto tree = UI::VisualTreeAsset::Parse(*text, std::string(res_path), &errors);
  if (!tree || !errors.empty()) {
    std::string detail = errors.empty()
                             ? "invalid UXML"
                             : std::format("line {}: {}", errors[0].line,
                                           errors[0].message);
    ev.message = std::format("kept previous UXML ({})", detail);
    ev.duration_ms = ElapsedMs(start);
    PDebug::warn("Hot-reload failed for UXML {}: {}", res_path, detail);
    return ev;
  }

  scene_.GetUI().resources().UpdateUxml(res_path, tree);
  const size_t updated = scene_.ReloadUIDocuments(res_path);
  ev.success = true;
  ev.duration_ms = ElapsedMs(start);
  ev.message = std::format("reloaded UXML ({} documents updated)", updated);
  PDebug::info("Hot-reloaded UXML {} ({} documents, {:.1f} ms)", res_path,
               updated, ev.duration_ms);
  return ev;
}

HotReloadEvent HotReloadManager::ReloadUss(std::string_view res_path,
                                           const fs::path& abs) {
  const auto start = std::chrono::steady_clock::now();
  HotReloadEvent ev;
  ev.timestamp_ms = NowEpochMs();
  ev.kind = HotReloadAssetKind::kUss;
  ev.path = std::string(res_path);

  if (abs.empty()) {
    ev.message = std::format("could not resolve {}", res_path);
    ev.duration_ms = ElapsedMs(start);
    return ev;
  }

  auto text = os::ReadText(abs);
  if (!text) {
    ev.message = "kept previous USS (could not read file)";
    ev.duration_ms = ElapsedMs(start);
    return ev;
  }
  std::vector<UI::StyleParseError> errors;
  auto sheet = UI::StyleSheet::Parse(*text, std::string(res_path), &errors);
  if (!sheet || !errors.empty()) {
    std::string detail = errors.empty()
                             ? "invalid USS"
                             : std::format("line {}: {}", errors[0].line,
                                           errors[0].message);
    ev.message = std::format("kept previous USS ({})", detail);
    ev.duration_ms = ElapsedMs(start);
    PDebug::warn("Hot-reload failed for USS {}: {}", res_path, detail);
    return ev;
  }

  // UpdateUss bumps UIResources::version_, so all panels re-resolve styles
  // automatically on the next frame!
  scene_.GetUI().resources().UpdateStyleSheet(res_path, sheet);
  ev.success = true;
  ev.duration_ms = ElapsedMs(start);
  ev.message = std::format("reloaded USS (ui version {})",
                           scene_.GetUI().resources().version());
  PDebug::info("Hot-reloaded USS {} ({:.1f} ms)", res_path, ev.duration_ms);
  return ev;
}

HotReloadEvent HotReloadManager::ReloadInputActions(std::string_view res_path,
                                                    const fs::path& abs) {
  const auto start = std::chrono::steady_clock::now();
  HotReloadEvent ev;
  ev.timestamp_ms = NowEpochMs();
  ev.kind = HotReloadAssetKind::kInputActions;
  ev.path = std::string(res_path);

  if (abs.empty()) {
    ev.message = std::format("could not resolve {}", res_path);
    ev.duration_ms = ElapsedMs(start);
    return ev;
  }

  auto fresh = std::make_unique<InputActionAsset>();
  std::string error;
  if (!fresh->Load(abs, &error)) {
    ev.message = std::format("kept previous input actions ({})", error);
    ev.duration_ms = ElapsedMs(start);
    PDebug::warn("Hot-reload failed for input actions {}: {}", res_path, error);
    return ev;
  }

  scene_.SetInputActions(std::move(fresh));
  ev.success = true;
  ev.duration_ms = ElapsedMs(start);
  ev.message = "reloaded input actions";
  PDebug::info("Hot-reloaded input actions {} ({:.1f} ms)", res_path,
               ev.duration_ms);
  return ev;
}

HotReloadEvent HotReloadManager::ReloadPrefab(std::string_view res_path,
                                              const fs::path& abs) {
  const auto start = std::chrono::steady_clock::now();
  HotReloadEvent ev;
  ev.timestamp_ms = NowEpochMs();
  ev.kind = HotReloadAssetKind::kPrefab;
  ev.path = std::string(res_path);

  if (abs.empty()) {
    ev.message = std::format("could not resolve {}", res_path);
    ev.duration_ms = ElapsedMs(start);
    return ev;
  }

  std::string error;
  if (!scene_.GetPrefabCache().Reload(res_path, &error)) {
    ev.message = std::format("kept previous prefab ({})", error);
    ev.duration_ms = ElapsedMs(start);
    PDebug::warn("Hot-reload failed for prefab {}: {}", res_path, error);
    return ev;
  }

  ev.success = true;
  ev.duration_ms = ElapsedMs(start);
  ev.message = "reloaded prefab cache";
  PDebug::info("Hot-reloaded prefab {} ({:.1f} ms)", res_path, ev.duration_ms);
  return ev;
}

HotReloadEvent HotReloadManager::ReloadAnimation(std::string_view res_path,
                                                 const fs::path& abs) {
  const auto start = std::chrono::steady_clock::now();
  HotReloadEvent ev;
  ev.timestamp_ms = NowEpochMs();
  ev.kind = HotReloadAssetKind::kAnimation;
  ev.path = std::string(res_path);

  if (abs.empty()) {
    ev.message = std::format("could not resolve {}", res_path);
    ev.duration_ms = ElapsedMs(start);
    return ev;
  }

  std::string error;
  auto fresh = AnimatorController::Load(abs.string(), &error);
  if (!fresh) {
    ev.message = std::format("kept previous animator controller ({})", error);
    ev.duration_ms = ElapsedMs(start);
    PDebug::warn("Hot-reload failed for animator {}: {}", res_path, error);
    return ev;
  }

  const size_t updated = scene_.ReloadAnimatorController(res_path, fresh);
  ev.success = true;
  ev.duration_ms = ElapsedMs(start);
  ev.message =
      std::format("reloaded animator controller ({} entities updated)",
                  updated);
  PDebug::info("Hot-reloaded animator {} ({} entities, {:.1f} ms)", res_path,
               updated, ev.duration_ms);
  return ev;
}

HotReloadEvent HotReloadManager::ReloadScriptModule(const fs::path& abs) {
  HotReloadEvent ev;
  ev.timestamp_ms = NowEpochMs();
  ev.kind = HotReloadAssetKind::kScriptModule;
  ev.path = abs.string();

  ScriptReloadResult res = scripts_.LoadOrReload(abs);
  ev.success = res.ok;
  ev.duration_ms = res.duration_ms;
  if (res.ok) {
    ev.message = std::format("v{}: {} types, {} behaviours restored",
                             res.generation, res.registered_types.size(),
                             res.behaviours_restored);
  } else {
    ev.message = res.error;
  }
  return ev;
}

void HotReloadManager::RecordEvent(HotReloadEvent ev) {
  {
    std::lock_guard lock(events_mutex_);
    ev.seq = next_seq_++;
    if (ev.success) {
      total_reloads_++;
    } else {
      total_failures_++;
    }
    events_.push_back(ev);
    while (events_.size() > kMaxEventHistory) events_.pop_front();
  }
  for (const auto& listener : reload_listeners_) {
    listener(ev);
  }
}

std::vector<HotReloadEvent> HotReloadManager::GetEvents(uint64_t since_seq,
                                                        size_t limit) const {
  std::lock_guard lock(events_mutex_);
  std::vector<HotReloadEvent> out;
  for (const HotReloadEvent& ev : events_) {
    if (ev.seq > since_seq) out.push_back(ev);
  }
  if (limit > 0 && out.size() > limit) {
    out.erase(out.begin(),
              out.begin() + static_cast<std::ptrdiff_t>(out.size() - limit));
  }
  return out;
}

HotReloadStats HotReloadManager::GetStats() const {
  HotReloadStats stats;
  stats.enabled = enabled_.load();
  stats.watching = watcher_ && watcher_->IsRunning();
  {
    std::lock_guard lock(events_mutex_);
    stats.total_reloads = total_reloads_;
    stats.total_failures = total_failures_;
  }
  {
    std::lock_guard lock(queue_mutex_);
    stats.pending_count = pending_.size();
  }
  stats.script_generation = scripts_.Generation();
  stats.active_overrides = live_tuning_.OverrideCount();
  if (watcher_) {
    for (const fs::path& root : watcher_->GetRoots()) {
      stats.watched_roots.push_back(root.string());
    }
  }
  return stats;
}

std::string HotReloadManager::StatusJson(uint64_t since_seq,
                                         size_t max_events) const {
  const HotReloadStats stats = GetStats();
  json roots = json::array();
  for (const auto& r : stats.watched_roots) roots.push_back(r);
  json evs = json::array();
  for (const auto& ev : GetEvents(since_seq, max_events)) {
    evs.push_back(EventToJson(ev));
  }
  json doc = {
      {"ok", true},
      {"enabled", stats.enabled},
      {"watching", stats.watching},
      {"total_reloads", stats.total_reloads},
      {"total_failures", stats.total_failures},
      {"pending_count", stats.pending_count},
      {"script_generation", stats.script_generation},
      {"script_module", scripts_.SourcePath().string()},
      {"script_types", scripts_.RegisteredTypes()},
      {"script_last_error", scripts_.LastError()},
      {"active_overrides", stats.active_overrides},
      {"watched_roots", roots},
      {"events", evs},
  };
  return doc.dump();
}

std::string HotReloadManager::HandleRequestJson(std::string_view request_json) {
  const json req = json::parse(request_json, nullptr, false);
  if (req.is_discarded() || !req.is_object()) {
    return json{{"ok", false}, {"error", "invalid JSON request"}}.dump();
  }
  const std::string action = req.value("action", std::string{});

  if (action == "status") {
    const uint64_t since = req.value("since_seq", uint64_t{0});
    const size_t limit = req.value("limit", size_t{32});
    return StatusJson(since, limit);
  }

  if (action == "set_enabled") {
    const bool enable = req.value("enabled", true);
    if (enable) {
      Enable(true);
    } else {
      Disable();
    }
    return StatusJson();
  }

  if (action == "reload_asset") {
    const std::string path = req.value("path", std::string{});
    if (path.empty() || path == "*") {
      // Also flush any pending file-watcher changes first.
      PollAndFlush(true);
      const auto events = ReloadAllAssets();
      json arr = json::array();
      size_t ok_count = 0;
      size_t fail_count = 0;
      for (const auto& ev : events) {
        arr.push_back(EventToJson(ev));
        if (ev.success)
          ok_count++;
        else
          fail_count++;
      }
      return json{{"ok", fail_count == 0},
                  {"reloaded", ok_count},
                  {"failed", fail_count},
                  {"events", arr}}
          .dump();
    }
    if (!path.starts_with("res://")) {
      if (auto project = scene_.GetProject();
          project && !os::IsPathContainedIn(fs::path(path),
                                            project->GetRoot())) {
        return json{{"ok", false},
                    {"error", "asset path escapes project root"}}
            .dump();
      }
    }
    const HotReloadEvent ev = ReloadAsset(path);
    return json{{"ok", ev.success}, {"event", EventToJson(ev)}}.dump();
  }

  if (action == "reload_script") {
    const std::string dylib_str = req.value("dylib", std::string{});
    fs::path dylib = dylib_str.empty() ? scripts_.SourcePath() : fs::path(dylib_str);
    if (dylib.empty()) {
      return json{{"ok", false},
                  {"error",
                   "no script module path specified and none previously loaded"}}
          .dump();
    }
    if (req.contains("build_command") && req["build_command"].is_array() &&
        !req["build_command"].empty()) {
      std::vector<std::string> cmd;
      for (const auto& arg : req["build_command"]) {
        if (arg.is_string()) cmd.push_back(arg.get<std::string>());
      }
      fs::path wd = req.value("working_dir", std::string{});
      if (wd.empty()) {
        if (auto p = scene_.GetProject()) wd = p->GetRoot();
      }
      const ScriptReloadResult res = scripts_.RebuildAndReload(cmd, wd, dylib);
      HotReloadEvent ev;
      ev.timestamp_ms = NowEpochMs();
      ev.kind = HotReloadAssetKind::kScriptModule;
      ev.path = dylib.string();
      ev.success = res.ok;
      ev.duration_ms = res.duration_ms;
      ev.message = res.ok
                       ? std::format("v{}: {} types, {} behaviours restored",
                                     res.generation,
                                     res.registered_types.size(),
                                     res.behaviours_restored)
                       : res.error;
      RecordEvent(ev);
      return json{{"ok", res.ok},
                  {"generation", res.generation},
                  {"behaviours_restored", res.behaviours_restored},
                  {"behaviours_skipped", res.behaviours_skipped},
                  {"registered_types", res.registered_types},
                  {"loaded_path", res.loaded_path},
                  {"duration_ms", res.duration_ms},
                  {"warnings", res.warnings},
                  {"error", res.error}}
          .dump();
    }
    const ScriptReloadResult res = scripts_.LoadOrReload(dylib);
    HotReloadEvent ev;
    ev.timestamp_ms = NowEpochMs();
    ev.kind = HotReloadAssetKind::kScriptModule;
    ev.path = dylib.string();
    ev.success = res.ok;
    ev.duration_ms = res.duration_ms;
    ev.message = res.ok ? std::format("v{}: {} types, {} behaviours restored",
                                      res.generation,
                                      res.registered_types.size(),
                                      res.behaviours_restored)
                        : res.error;
    RecordEvent(ev);
    return json{{"ok", res.ok},
                {"generation", res.generation},
                {"behaviours_restored", res.behaviours_restored},
                {"behaviours_skipped", res.behaviours_skipped},
                {"registered_types", res.registered_types},
                {"loaded_path", res.loaded_path},
                {"duration_ms", res.duration_ms},
                {"warnings", res.warnings},
                {"error", res.error}}
        .dump();
  }

  if (action == "get_property") {
    const std::string node = req.value("node", std::string{});
    const std::string comp = req.value("component", std::string{});
    const std::string field = req.value("field", std::string{});
    mtext::Variant value;
    std::string error;
    if (!live_tuning_.GetProperty(node, comp, field, &value, &error)) {
      return json{{"ok", false}, {"error", error}}.dump();
    }
    return json{{"ok", true},
                {"node", node},
                {"component", comp},
                {"field", field},
                {"value", introspection::VariantToJson(value)}}
        .dump();
  }

  if (action == "set_property") {
    const std::string node = req.value("node", std::string{});
    const std::string comp = req.value("component", std::string{});
    const std::string field = req.value("field", std::string{});
    if (!req.contains("value")) {
      return json{{"ok", false}, {"error", "missing 'value'"}}.dump();
    }
    const LiveEditResult res = live_tuning_.SetProperty(
        node, comp, field, JsonToVariant(req.at("value")));
    return json{{"ok", res.ok},
                {"node", node},
                {"component", comp},
                {"field", field},
                {"previous", introspection::VariantToJson(res.previous)},
                {"value", introspection::VariantToJson(res.applied)},
                {"error", res.error}}
        .dump();
  }

  if (action == "set_material_property") {
    const std::string path = req.value("path", std::string{});
    const std::string field = req.value("field", std::string{});
    const bool persist = req.value("persist", false);
    if (!req.contains("value")) {
      return json{{"ok", false}, {"error", "missing 'value'"}}.dump();
    }
    const LiveEditResult res = live_tuning_.SetMaterialProperty(
        path, field, JsonToVariant(req.at("value")), persist);
    return json{{"ok", res.ok},
                {"path", path},
                {"field", field},
                {"persisted", persist && res.ok},
                {"previous", introspection::VariantToJson(res.previous)},
                {"value", introspection::VariantToJson(res.applied)},
                {"error", res.error}}
        .dump();
  }

  if (action == "list_overrides") {
    json arr = json::array();
    for (const auto& entry : live_tuning_.ListOverrides()) {
      arr.push_back({
          {"target", entry.target},
          {"component", entry.component},
          {"field", entry.field},
          {"is_material", entry.is_material},
          {"original", introspection::VariantToJson(entry.original)},
          {"current", introspection::VariantToJson(entry.current)},
      });
    }
    return json{{"ok", true}, {"overrides", arr}}.dump();
  }

  if (action == "revert_override") {
    const bool is_mat = req.value("is_material", false);
    std::string error;
    bool ok = false;
    if (is_mat) {
      ok = live_tuning_.RevertMaterialOverride(
          req.value("path", req.value("target", std::string{})),
          req.value("field", std::string{}), &error);
    } else {
      ok = live_tuning_.RevertOverride(
          req.value("node", req.value("target", std::string{})),
          req.value("component", std::string{}),
          req.value("field", std::string{}), &error);
    }
    return json{{"ok", ok}, {"error", error}}.dump();
  }

  if (action == "revert_all") {
    const size_t count = live_tuning_.RevertAll();
    return json{{"ok", true}, {"reverted", count}}.dump();
  }

  if (action == "commit_overrides") {
    auto project = scene_.GetProject();
    if (!project) {
      return json{{"ok", false}, {"error", "no project open"}}.dump();
    }
    const std::string map_path = scene_.GetMapPath();
    if (map_path.empty()) {
      return json{{"ok", false}, {"error", "current map path is unknown"}}
          .dump();
    }
    const fs::path abs_map = project->Resolve(map_path);
    Map map;
    std::string load_err;
    if (!map.Load(abs_map, &load_err, scene_.GetPrefabCache().Loader())) {
      return json{{"ok", false}, {"error", load_err}}.dump();
    }
    const bool persist_materials = req.value("persist_materials", true);
    const size_t applied =
        live_tuning_.ApplyOverridesToMap(map, persist_materials);
    if (applied > 0) {
      const bool saved = map.Save(abs_map, [&](const std::string& p) {
        return scene_.Assets().TypeOf(p);
      });
      if (!saved) {
        return json{{"ok", false}, {"error", "failed to save map file"}}.dump();
      }
      live_tuning_.ClearOverrides();
    }
    return json{{"ok", true}, {"applied", applied}, {"map", map_path}}.dump();
  }

  return json{{"ok", false},
              {"error", std::format("unknown hot-reload action '{}'", action)}}
      .dump();
}

}  // namespace Mercury::hot_reload
