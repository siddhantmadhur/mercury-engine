// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

/*
 * editor_scene.h
 *
 * Framework-independent controller & edit-mode MapScene for the Mercury Editor.
 * Manages project/map loading, undo/redo history, scene/entity synchronization,
 * 3D/2D scene viewport camera & gizmo math, model preloading, script builds,
 * Play/Release sessions, UIBuilder, InputActionsWindow, and VcsManager.
 */
#ifndef MERCURY_EDITOR_EDITOR_SCENE_H
#define MERCURY_EDITOR_EDITOR_SCENE_H

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <glm/gtc/quaternion.hpp>
#include <glm/vec2.hpp>
#include <glm/vec3.hpp>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "animator_window.h"
#include "console.h"
#include "editor_settings.h"
#include "extension.h"
#include "os/dynamic_library.h"
#include "git_vcs.h"
#include "input_actions_window.h"
#include "lore_vcs.h"
#include "vcs_backend.h"
#include "rpc/activity_journal.h"
#include "rpc/consent_broker.h"
#include "rpc/rpc_host.h"
#include "overlay_canvas.h"
#include "play_session.h"
#include "project/asset_database.h"
#include "project/map.h"
#include "project/project.h"
#include "release_build.h"
#include "scene/map_scene.h"
#include "templates.h"
#include "ui_builder.h"

namespace Mercury {

/**
 * @brief Editing controller for a project and its current map
 *
 * An @ref EditorScene is a @ref Mercury::MapScene in edit mode plus everything
 * the editor needs: the open project, the current map, selection, undo/redo,
 * the scene-viewport camera and tools, asset creation, script builds and Play.
 * It never executes game code; it edits the map model and saves `.mmap`,
 * `.mproj` and asset files.
 *
 * The panels and frames are the views of this class.
 */
class EditorScene : public MapScene {
 public:
  enum class Preset {
    kEmpty,
    kCube,
    kSphere,
    kCapsule,
    kCylinder,
    kPlane,
    kQuad,
    kSprite,
    kDirectionalLight,
    kCamera,
    kPointLight,
    kAreaLight,
    kLightProbeVolume,
  };

  enum class Tool { kMove, kRotate, kScale };
  // Whether move and rotate handles follow the node's rotation or the world
  // axes. Scale handles are always local.
  enum class HandleSpace { kLocal, kGlobal };
  // What a left-drag in the Scene view is changing.
  enum class Drag {
    kNone,
    kAxis,
    kPlane,
    kRotate,
    kScale,
    kUniformScale,
    kOrbit,
  };

  enum WasdqeBits {
    kFlyW = 1 << 0,
    kFlyS = 1 << 1,
    kFlyD = 1 << 2,
    kFlyA = 1 << 3,
    kFlyE = 1 << 4,
    kFlyQ = 1 << 5,
    kNavUp = 1 << 6,
    kNavDown = 1 << 7,
    kNavLeft = 1 << 8,
    kNavRight = 1 << 9,
  };

  struct PackSizeOption {
    const char* label;
    int megabytes;  // 0 = single archive
  };
  static constexpr size_t kNumPackSizes = 6;
  static const PackSizeOption kPackSizes[kNumPackSizes];

  struct PackCompressionOption {
    const char* id;
    const char* label;
    mpack::CompressionLevel level;
  };
  static constexpr size_t kNumPackCompressions = 4;
  static const PackCompressionOption kPackCompressions[kNumPackCompressions];
  static mpack::CompressionLevel PackCompressionFromName(std::string_view name);

  struct CameraPreviewInfo {
    kEntityId entity = entt::null;
    int width = 0;
    int height = 0;
    std::string label;
  };

  /**
   * @brief The whole Scene-viewport camera state, as one value
   *
   * Tools that move the camera (the RPC `capture_viewport` tool) take a copy
   * with GetViewState(), change it with SetViewState(), and restore the copy
   * afterwards, so a capture never leaves the editor looking somewhere else.
   */
  struct ViewState {
    bool view_2d = true;
    bool orthographic = false;
    float ortho_size = 10.0f;
    glm::vec3 target = glm::vec3(0.0f);
    float distance = 120.0f;
    float yaw = 35.0f;
    float pitch = -25.0f;
    glm::vec2 viewport_size = {1.0f, 1.0f};
  };

  /**
   * @brief Oriented bounds of a node plus its world-axis-aligned box
   *
   * `model` takes local coordinates into world space; `local_min` / `local_max`
   * are the box in that space (collider, physics mesh or model bounds).
   * `world_min` / `world_max` are the eight transformed corners wrapped in an
   * AABB. Unlike the private picking bounds, model nodes with a RenderMesh are
   * included here; editor picking and gizmos are unchanged.
   */
  struct NodeWorldBounds {
    glm::mat4 model = glm::mat4(1.0f);
    glm::vec3 local_min = glm::vec3(0.0f);
    glm::vec3 local_max = glm::vec3(0.0f);
    glm::vec3 world_min = glm::vec3(0.0f);
    glm::vec3 world_max = glm::vec3(0.0f);
  };

  explicit EditorScene(std::filesystem::path initial_project = {},
                       std::string initial_map = {});
  ~EditorScene() override;

  // MapScene lifecycle
  void OnStart() override;
  void OnFrame(double delta_t) override;
  // The two child-process pumps of OnFrame, split out so the editor can keep
  // draining their pipes while its window is hidden or iconized (and the
  // frame timer therefore does not call OnFrame).
  void UpdateBackgroundTasks();
  void OnTick(double delta_t) override;
  void SimulatePhysics(int /*steps*/) override {}
  RenderSettings GetRenderSettings() const override;
  void OnDestroy() override;
  bool OnCloseRequested() override;

  // Engine accessors
  RenderHost* GetRenderHost() const { return render_host_; }
  InputManager* GetInputManager() { return Input(); }

  // Project / Map management
  bool OpenProject(const std::filesystem::path& mproj);
  // Accepts either a .mproj file or a folder containing one.
  bool OpenProjectOrDirectory(const std::filesystem::path& path);
  void CloseProject();
  bool HasUnsavedChanges() const;
  void DiscardAllChanges();
  bool SaveAllDirty();
  bool OpenMap(const std::string& res_path);
  bool SaveMap();
  bool SaveNewMapAs(const std::string& res_path);
  void NewMap(const std::string& res_path);
  bool SetMainMap();
  void LoadScriptSchema();
  // Reloads .mercury/scripts.mschema when another process (the game binary
  // run by inspect_runtime_entity, or a terminal build) rewrote it. Without
  // this, get_component_schema/apply_scene_operations keep answering from
  // the registry the editor loaded at project open.
  void RefreshScriptSchemaIfChanged();
  std::string MapDisplayName() const;
  std::string WindowTitle() const;
  const std::string& GetMapPath() const { return map_path_; }
  bool IsDirty() const { return dirty_; }
  Map& GetMap() { return map_; }
  const Map& GetMap() const { return map_; }

  // Undo/redo & change coalescing
  struct UndoEntry {
    Map snapshot;
    std::string source = "human";  // "human" or RPC client identity
  };
  struct RevertResult {
    bool ok = false;
    size_t steps_reverted = 0;
    std::string client;
    std::string error;
  };
  class ScopedEditSource {
   public:
    ScopedEditSource(EditorScene& scene, std::string source)
        : scene_(scene), prev_(std::move(scene.active_edit_source_)) {
      scene_.active_edit_source_ =
          source.empty() ? std::string("unknown") : std::move(source);
    }
    ~ScopedEditSource() { scene_.active_edit_source_ = std::move(prev_); }
    ScopedEditSource(const ScopedEditSource&) = delete;
    ScopedEditSource& operator=(const ScopedEditSource&) = delete;

   private:
    EditorScene& scene_;
    std::string prev_;
  };

  void BeginEdit();
  void CommitEdit();
  // `rebuild_scene` false is for a change to one node's Transform, which
  // moves only that entity instead of rebuilding all entities.
  // `coalesced` keeps the current undo step open until CommitEdit().
  void MarkChanged(bool rebuild_scene = true, bool coalesced = false);
  void NotifyTransformEdited(uint64_t uid, bool coalesced = false);
  void Undo();
  void Redo();
  bool CanUndo() const { return !undo_.empty() || edit_open_; }
  bool CanRedo() const { return !redo_.empty(); }
  size_t UndoDepth() const { return undo_.size(); }
  std::string LastUndoSource() const {
    return undo_.empty() ? std::string() : undo_.back().source;
  }
  const std::vector<UndoEntry>& UndoHistory() const { return undo_; }
  // Undoes back to the first step of the most recent agent session (or of
  // `client` if non-empty). Refuses with a clear error if a human edit
  // occurred after or between the agent's edits.
  RevertResult RevertAgentSession(const std::string& client = {});

  // Monotonic revision counters for retained UI updates
  uint64_t MapRevision() const { return map_revision_; }
  uint64_t SelectionRevision() const { return selection_revision_; }
  uint64_t SchemaRevision() const { return schema_revision_; }
  // Changes only when nodes are added, removed, renamed or reparented. The
  // hierarchy panel uses this instead of MapRevision so moving a node's
  // transform (which bumps MapRevision every drag tick) does not rebuild the
  // whole tree.
  uint64_t HierarchyRevision() const { return hierarchy_revision_; }
  // For code that adds, removes, renames or reparents nodes in GetMap()
  // directly (the RPC scene tools) instead of through CreateNode and friends:
  // tells the hierarchy panel to rebuild.
  void NotifyHierarchyChanged() { ++hierarchy_revision_; }
  // Bumped whenever the rendered scene/overlay view changes (camera, tools,
  // selection, scene content) so the viewport repaints only when needed.
  uint64_t ViewRevision() const { return view_revision_; }
  // True while the scene may change without an edit (running scripts or an
  // in-flight model load), so the viewport must keep repainting.
  bool NeedsContinuousRedraw() const;
  void RequestViewRedraw();

  // Selection & Hierarchy editing
  MapNode* GetSelectedNode();
  const MapNode* GetSelectedNode() const;
  uint64_t GetSelectedUid() const { return selected_uid_; }
  void Select(const MapNode* node);
  void SelectAsset(const std::string& res_path);
  const std::string& GetSelectedAsset() const { return selected_asset_; }
  void RequestRename(uint64_t uid) { rename_uid_ = uid; }
  uint64_t ConsumeRenameRequest();

  MapNode* CreateNode(MapNode* parent, const std::string& name);
  MapNode* CreatePreset(MapNode* parent, Preset preset);
  bool RenameNode(MapNode* node, const std::string& name);
  bool ReparentNode(MapNode* node, MapNode* new_parent, int index = -1);
  void DeleteSelected();
  void DuplicateSelected();
  bool AddComponent(MapNode* node, const std::string& type);
  bool RemoveComponent(MapNode* node, size_t index);
  bool MoveComponent(MapNode* node, size_t from, size_t to);
  bool ResetComponentToDefaults(MapNode* node, size_t index);
  bool SaveAsset(Asset& asset);

  void ImportModel(const std::string& res_path);
  std::string PendingImportResPath() const { return pending_import_; }

  // Project files & external tools
  std::vector<std::string> ListProjectFiles(
      const std::vector<std::string>& extensions) const;
  void CreateAsset(const std::filesystem::path& dir, const std::string& type);
  bool CreateScript(const std::string& class_name);
  // Creates a C++ script of `kind`, writing src/ or system/. Sets a default
  // [build] target when the project has none. Opens the .cc only when
  // `open_after_create` is set.
  bool CreateScript(Templates::ScriptKind kind, const std::string& class_name,
                    bool open_after_create);
  // A background `cmake -S ... -B ...` after creating C++ files or granting
  // trust, so compile_commands.json (and clangd) sees them without waiting
  // for Play. Only trusted projects are configured; shares the build lock.
  void StartScriptReconfigure();
  // Stop any opportunistic CMake configure started by CreateScript so an
  // explicit Build or Play can acquire the project build lock immediately.
  void CancelScriptReconfigure();
  bool CreateFolder(const std::filesystem::path& dir, const std::string& name);
  bool DeleteProjectPath(const std::filesystem::path& target);
  void OpenInExternalEditor(const std::filesystem::path& file, int line = 0);
  void OpenScriptFile(const std::filesystem::path& file, int line = 0);
  // Refreshes CMake/.clangd/compile_commands.json and opens the project root
  // in the user's configured (or auto-detected) IDE with MERCURY_SDK, INCLUDE,
  // CPATH, and CPLUS_INCLUDE_PATH populated with the engine SDK headers.
  bool OpenProjectInIDE();
  // Returns the environment overrides (MERCURY_SDK, INCLUDE, CPATH,
  // CPLUS_INCLUDE_PATH) passed when launching an IDE.
  std::vector<std::string> BuildIdeEnvironment() const;
  static std::string DetectDefaultIdeCommand();
  void OpenInUIBuilder(const std::string& res_path);
  void OpenInInputActions(const std::string& res_path);
  void OpenInAnimator(const std::string& res_path);
  bool ConsumeUIBuilderFocusRequest();
  bool ConsumeInputActionsFocusRequest();
  bool ConsumeAnimatorFocusRequest();
  void CreateInputActionsFile(const std::filesystem::path& dir);
  void CreateAnimatorFile(const std::filesystem::path& dir);
  void CreateUIFile(const std::filesystem::path& dir, const std::string& kind);

  // Editor-side audio clip auditioning (lazily initializes a miniaudio device).
  void PreviewAudioClip(const std::string& res_path, float volume = 1.0f,
                        float pitch = 1.0f);
  void StopAudioPreview();
  bool IsAudioPreviewPlaying() const;
  float GetAudioClipLength(const std::string& res_path);
  bool BuildGame(const std::string& output_str);
  bool BuildGame(const std::string& output_str,
                 const ReleaseBuild::Options& options);

  // Editor extensions (Extensions/ C++ modules)
  void LoadEditorExtensions();
  void UnloadEditorExtensions();
  void ReloadEditorExtensions();
  const std::vector<EditorUI::EditorMenuItemInfo>& ExtensionMenuItems() const {
    return ext_menu_items_;
  }
  const std::vector<EditorUI::EditorProjectMenuItemInfo>&
  ExtensionProjectMenuItems() const {
    return ext_project_menu_items_;
  }

  // Subsystem accessors
  EditorSettings& Settings() { return settings_; }
  const EditorSettings& Settings() const { return settings_; }
  Console& ConsoleRef() { return console_; }
  PlaySession& PlayRef() { return play_; }
  ReleaseBuild& ReleaseRef() { return release_; }
  UIBuilder& UIBuilderRef() { return ui_builder_; }
  InputActionsWindow& InputActionsRef() { return input_actions_; }
  AnimatorWindow& AnimatorRef() { return animator_; }
  VcsManager& VcsRef() { return vcs_; }
  // The local gRPC server; see rpc/rpc_host.h.
  RpcHost& Rpc() { return rpc_; }
  rpc::ActivityJournal& Activity() { return activity_journal_; }
  const rpc::ActivityJournal& Activity() const { return activity_journal_; }
  rpc::ConsentBroker& Consent() { return consent_broker_; }
  const rpc::ConsentBroker& Consent() const { return consent_broker_; }
  // Expires when the editor starts shutting this scene down (the start of
  // OnDestroy, before the subsystems stop) or when the scene is destroyed.
  // Work that outlives one UI-thread callback (an async RPC tool, a timer)
  // holds the weak_ptr and checks lock() before it touches the scene.
  std::weak_ptr<const void> LifetimeToken() const { return lifetime_; }

  // Optional UI-frame panel capture hooks installed by EditorFrame (or tests)
  // so RPC tools can list/capture editor panels without coupling EditorScene
  // to wx headers.
  struct PanelInfo {
    std::string id;
    std::string caption;
    bool visible = false;
    int width = 0;
    int height = 0;
  };
  struct PanelCaptureResult {
    bool ok = false;
    int width = 0;
    int height = 0;
    std::vector<uint8_t> png_bytes;
    std::string error;
  };
  using PanelListFn = std::function<std::vector<PanelInfo>()>;
  using PanelCaptureFn =
      std::function<PanelCaptureResult(std::string_view panel_id)>;
  void SetPanelCaptureHooks(PanelListFn list_fn, PanelCaptureFn capture_fn) {
    panel_list_fn_ = std::move(list_fn);
    panel_capture_fn_ = std::move(capture_fn);
  }
  // Optional callbacks fired after EditorScene finishes SyncFromMap(map_) so
  // editor extensions (such as native ROM map loaders) can attach runtime
  // models, colliders, and environment lights to the live edit viewport.
  using SceneSyncedCallback = std::function<void(EditorScene&)>;
  uint64_t AddSceneSyncedCallback(SceneSyncedCallback cb) {
    const uint64_t id = next_scene_synced_id_++;
    scene_synced_callbacks_.push_back({id, std::move(cb)});
    return id;
  }
  void RemoveSceneSyncedCallback(uint64_t id) {
    std::erase_if(scene_synced_callbacks_,
                  [id](const auto& entry) { return entry.first == id; });
  }
  bool HasPanelCaptureHooks() const {
    return static_cast<bool>(panel_capture_fn_);
  }
  std::vector<PanelInfo> ListEditorPanels() const {
    return panel_list_fn_ ? panel_list_fn_() : std::vector<PanelInfo>{};
  }
  PanelCaptureResult CaptureEditorPanel(std::string_view panel_id) const {
    if (!panel_capture_fn_) {
      return PanelCaptureResult{
          false, 0, 0, {}, "editor UI window not attached"};
    }
    return panel_capture_fn_(panel_id);
  }

  // Scene Viewport & Camera API
  void SetSceneViewportSize(glm::vec2 size);
  glm::vec2 GetSceneViewportSize() const { return scene_size_; }
  Tool GetTool() const { return tool_; }
  void SetTool(Tool tool) {
    if (tool_ == tool) return;
    tool_ = tool;
    RequestViewRedraw();
  }
  HandleSpace GetHandleSpace() const { return handle_space_; }
  void SetHandleSpace(HandleSpace space) {
    if (handle_space_ == space) return;
    handle_space_ = space;
    RequestViewRedraw();
  }
  void ToggleHandleSpace();
  bool IsView2D() const { return view_2d_; }
  void SetView2D(bool view_2d);
  void ToggleView2D() { SetView2D(!view_2d_); }
  const glm::vec3& GetCameraTarget() const { return camera_target_; }
  // The 3D view's orbit camera, in degrees (pitch about X, yaw about Y, the
  // Transform rotation convention) and world units from target to camera.
  float GetCameraYaw() const { return camera_yaw_; }
  float GetCameraPitch() const { return camera_pitch_; }
  float GetCameraDistance() const { return camera_distance_; }
  glm::vec3 GetCameraPosition() const { return CameraPosition(); }
  // Snapshot / restore of the whole Scene-viewport camera in one call. Used by
  // tools that temporarily change the view; restoring replays it into the
  // default camera and bumps the view revision so the viewport repaints.
  ViewState GetViewState() const;
  void SetViewState(const ViewState& state);
  // World-space bounds of a node from its collider, physics mesh or model,
  // including the oriented box used by the spatial RPC queries. False when the
  // node has no usable bounds. Does not affect picking or gizmo drawing.
  bool GetNodeWorldBounds(kEntityId entity, NodeWorldBounds& out);
  bool GetNodeWorldBounds(const MapNode& node, NodeWorldBounds& out);
  // The Scene viewport's view-projection matrix, for software overlays drawn
  // onto a captured frame; the same math picking and gizmos use.
  glm::mat4 GetSceneViewProjection() const { return GetViewProjection(); }
  const char* GetHintText() const;
  void FrameSelected();
  void FrameMap();

  void RenderOverlays(OverlayCanvas& canvas, glm::vec2 local_mouse,
                      bool hovered, bool alt_down, bool right_down);
  CameraPreviewInfo UpdatePreviewCamera(int override_width = 0,
                                        int override_height = 0);

  void OnViewportWheel(float wheel_steps, glm::vec2 local_mouse);
  void UpdateViewportNavigation(glm::vec2 mouse_delta, bool left_down,
                                bool right_down, bool middle_down,
                                int wasdqe_mask, bool shift_down, float dt);
  void OnViewportMouseDown(glm::vec2 local_mouse, int button, bool alt_down);
  void OnViewportMouseDrag(glm::vec2 local_mouse, bool ctrl_snap);
  void OnViewportMouseUp();
  void UpdateHoveredHandle(glm::vec2 local_mouse, bool hovered, bool alt_down,
                           bool right_down);
  bool IsDragging() const { return drag_ != Drag::kNone; }
  bool IsDraggingHandle() const {
    return drag_ != Drag::kNone && drag_ != Drag::kOrbit;
  }

 private:
  struct Ray {
    glm::vec3 origin;
    glm::vec3 direction;
  };

  void FinishModelImport();
  void PollScriptReconfigure();

  // Scene view math & overlay drawing
  void UpdateEditorCamera();
  glm::vec3 CameraForward() const;
  glm::vec3 CameraPosition() const;
  glm::mat4 GetViewProjection() const;
  Ray ScreenRay(glm::vec2 pixel) const;
  bool WorldToScreen(glm::vec3 world, glm::vec2& pixel) const;
  float WorldPerPixel(glm::vec3 point) const;
  void DrawLine3D(OverlayCanvas& draw, glm::vec3 a, glm::vec3 b,
                  OverlayColor color, float thickness = 1.0f) const;
  void DrawLine3D(OverlayCanvas& draw, const glm::mat4& view_projection,
                  glm::vec3 a, glm::vec3 b, OverlayColor color,
                  float thickness = 1.0f) const;
  void DrawCircle3D(OverlayCanvas& draw, glm::vec3 center, glm::vec3 axis,
                    float radius, OverlayColor color,
                    float thickness = 1.0f) const;
  void DrawBox3D(OverlayCanvas& draw, const glm::mat4& model, glm::vec3 min,
                 glm::vec3 max, OverlayColor color,
                 float thickness = 1.0f) const;
  void DrawGrid(OverlayCanvas& draw);
  void DrawNodeGizmos(OverlayCanvas& draw, kEntityId entity,
                      const NodeInfo& info);
  void DrawAllGizmos(OverlayCanvas& draw);
  void DrawToolHandles(OverlayCanvas& draw);
  void DrawAxisIndicator(OverlayCanvas& draw);
  bool BeginHandleDrag(glm::vec2 mouse);
  void UpdateDrag(glm::vec2 mouse, bool snap);
  glm::quat HandleRotation(const Transform& transform) const;
  glm::vec3 WorldDeltaToLocal(glm::vec3 delta) const;
  void SetSelectedTransform(const char* key, glm::vec3 value, bool coalesced);
  MapNode* PickNode(glm::vec2 pixel);
  bool GetNodeBounds(kEntityId entity, glm::mat4& model, glm::vec3& min,
                     glm::vec3& max);
  glm::mat4 GetNodeMatrix(kEntityId entity, bool with_scale = true);
  bool MapLooks3D() const;

  // Owned only for its lifetime; see LifetimeToken().
  std::shared_ptr<const void> lifetime_ = std::make_shared<const char>('\0');
  std::filesystem::path initial_project_;
  std::string initial_map_;
  EditorSettings settings_;
  Console console_;
  PlaySession play_;
  ReleaseBuild release_{console_, settings_};
  std::unique_ptr<os::Process> reconfigure_;
  std::filesystem::path reconfigure_root_;
  bool reconfigure_pending_ = false;
  UIBuilder ui_builder_{console_};
  InputActionsWindow input_actions_{console_};
  AnimatorWindow animator_{console_};
  VcsManager vcs_{console_, settings_};
  // Lazily initialized editor-side audio engine for clip auditioning.
  std::unique_ptr<AudioSystem> preview_audio_;
  AudioSystem::SourceId preview_audio_source_ = 0;
  // The local gRPC server host; declared after console_ so its reference is
  // valid.
  RpcHost rpc_{*this, console_};
  rpc::ActivityJournal activity_journal_;
  rpc::ConsentBroker consent_broker_;

  Map map_;
  std::string map_path_;
  bool dirty_ = false;
  bool scene_dirty_ = true;
  uint64_t transform_uid_ = 0;

  std::vector<UndoEntry> undo_;
  std::vector<UndoEntry> redo_;
  std::string active_edit_source_ = "human";
  Map last_committed_;
  bool edit_open_ = false;
  bool coalesced_session_ = false;

  uint64_t map_revision_ = 1;
  uint64_t selection_revision_ = 1;
  uint64_t schema_revision_ = 1;
  std::filesystem::file_time_type script_schema_mtime_{};
  std::chrono::steady_clock::time_point last_external_sync_{};
  uint64_t last_external_sync_view_rev_ = 0;
  mutable RenderSettings cached_render_settings_{};
  mutable uint64_t cached_render_settings_map_rev_ = UINT64_MAX;
  mutable const Project* cached_render_settings_project_ = nullptr;
  mutable std::chrono::steady_clock::time_point cached_render_settings_time_{};
  uint64_t hierarchy_revision_ = 1;
  uint64_t view_revision_ = 1;
  // The editor camera transform only needs syncing into the scene after the
  // view state or the scene itself changed.
  bool editor_camera_dirty_ = true;

  uint64_t selected_uid_ = 0;
  std::string selected_asset_;
  uint64_t rename_uid_ = 0;
  std::string pending_import_;

  bool focus_ui_builder_ = false;
  bool focus_input_actions_ = false;
  bool focus_animator_ = false;

  // Scene view state
  bool view_2d_ = true;
  Tool tool_ = Tool::kMove;
  HandleSpace handle_space_ = HandleSpace::kLocal;
  glm::vec3 camera_target_ = glm::vec3(0.0f);
  float camera_distance_ = 120.0f;
  float camera_yaw_ = 35.0f;
  float camera_pitch_ = -25.0f;
  bool camera_orthographic_ = false;
  float camera_ortho_size_ = 10.0f;
  glm::vec2 scene_size_ = {1.0f, 1.0f};
  Drag drag_ = Drag::kNone;
  int drag_axis_ = 0;
  glm::vec3 drag_axis_dir_ = glm::vec3(1, 0, 0);
  glm::vec3 drag_origin_ = glm::vec3(0.0f);
  glm::vec3 drag_plane_normal_ = glm::vec3(0, 0, 1);
  glm::vec3 drag_start_world_ = glm::vec3(0.0f);
  glm::vec3 drag_start_local_ = glm::vec3(0.0f);
  glm::vec3 drag_start_rotation_ = glm::vec3(0.0f);
  glm::vec3 drag_start_scale_ = glm::vec3(1.0f);
  glm::quat drag_parent_rotation_ = glm::quat(1.0f, 0.0f, 0.0f, 0.0f);
  glm::vec3 drag_parent_scale_ = glm::vec3(1.0f);
  glm::quat drag_handle_rotation_ = glm::quat(1.0f, 0.0f, 0.0f, 0.0f);
  float drag_start_param_ = 0.0f;
  float drag_length_ = 1.0f;
  float drag_accum_ = 0.0f;
  glm::vec2 drag_start_mouse_ = {0.0f, 0.0f};
  int hovered_handle_ = -1;
  float game_aspect_ = 16.0f / 9.0f;
  struct LoadedExtension {
    std::string owner_id;
    os::DynamicLibrary library;
    const EditorUI::EditorExtensionEntry* entry = nullptr;
    EditorUI::EditorExtension* instance = nullptr;
  };
  std::vector<LoadedExtension> loaded_extensions_;
  std::vector<EditorUI::EditorMenuItemInfo> ext_menu_items_;
  std::vector<EditorUI::EditorProjectMenuItemInfo> ext_project_menu_items_;

  PanelListFn panel_list_fn_;
  PanelCaptureFn panel_capture_fn_;
  uint64_t next_scene_synced_id_ = 1;
  std::vector<std::pair<uint64_t, SceneSyncedCallback>> scene_synced_callbacks_;
};

}  // namespace Mercury

#endif  // MERCURY_EDITOR_EDITOR_SCENE_H
