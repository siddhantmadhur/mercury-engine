// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

/*
 * map_scene.h
 *
 * A GameScene built from a .mmap file instead of hand-written setup code.
 * In play mode it creates physics bodies and runs Behaviour scripts. In edit
 * mode (used by the editor) it only builds what is needed to draw the map.
 */
#ifndef MERCURY_SCENE_MAP_SCENE_H
#define MERCURY_SCENE_MAP_SCENE_H

#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "animation/animator_controller.h"
#include "audio/audio_system.h"
#include "components/components.h"
#include "input/input_actions.h"
#include "project/asset_database.h"
#include "project/map.h"
#include "project/prefab_cache.h"
#include "project/project.h"
#include "properties/model.h"
#include "properties/render_mesh.h"
#include "scene/model_preloader.h"
#include "scene/scene.h"
#include "scripting/safe_refs.h"
#include "ui/ui_system.h"

namespace Mercury {

namespace hot_reload {
class HotReloadManager;
struct BehaviourSnapshot;
}  // namespace hot_reload

class Behaviour;
class MapScene;
class System;
class TypeRegistry;

/**
 * @brief Lightweight handle to an entity created from a map node
 *
 * A GameObject does not own anything: it is a scene pointer plus an entity id.
 * Copying it is cheap, and it becomes `!IsValid()` when the object is
 * destroyed. Scripts see the same concept as the `GameObject` value type;
 * C++ code can use the typed helpers below to reach components and behaviours.
 *
 * @par Example
 * @code{.cpp}
 * Mercury::GameObject player = scene.Find("Player");
 * if (player.IsValid()) {
 *   player.GetTransform()->SetPosition({0.0f, 1.0f, 0.0f});
 * }
 * @endcode
 */
class GameObject {
 public:
  GameObject() = default;
  GameObject(MapScene* scene, kEntityId entity);

  bool IsValid() const;
  explicit operator bool() const { return IsValid(); }

  kEntityId GetEntity() const { return entity_; }
  MapScene* GetScene() const;
  std::string GetName() const;
  std::string GetPath() const;
  Transform* GetTransform() const;
  ComponentRef<Transform> GetTransformRef() const;

  // Engine data on the entity, e.g. GetComponent<Rigidbody>()
  template <typename T>
  T* GetComponent() const;

  // Safe handle to engine data on this entity (survives pool reallocation,
  // removal, destruction, and scene teardown).
  template <typename T>
  ComponentRef<T> GetComponentRef() const;

  // A script on this object, e.g. GetBehaviour<Ball>()
  template <typename B>
  B* GetBehaviour() const;

  // Safe weak handle to a script on this object (expires on destruction).
  template <typename B>
  BehaviourRef<B> GetBehaviourRef() const;

  // Removes the object and its children at the end of the current tick or
  // frame. Their scripts get OnDestroy.
  void Destroy() const;

  GameObject GetParent() const;
  std::vector<GameObject> GetChildren() const;
  // A direct child by name, or a descendant by "A/B" path (Transform.Find).
  GameObject FindChild(std::string_view path) const;
  void SetParent(GameObject new_parent, bool keep_world_transform = true);

  // Unity's tag, layer and SetActive.
  std::string GetTag() const;
  void SetTag(std::string tag) const;
  bool CompareTag(std::string_view tag) const { return GetTag() == tag; }
  int GetLayer() const;
  void SetLayer(int layer, bool include_children = false) const;
  bool IsActiveSelf() const;
  bool IsActiveInHierarchy() const;
  void SetActive(bool active) const;

  void AddForce(glm::vec3 force, ForceMode mode = ForceMode::kForce) const;
  void AddTorque(glm::vec3 torque, ForceMode mode = ForceMode::kForce) const;
  // Rigidbody.linearVelocity
  glm::vec3 GetVelocity() const;
  void SetVelocity(glm::vec3 velocity) const;

  bool operator==(const GameObject& other) const {
    return scene_ == other.scene_ && entity_ == other.entity_;
  }

 private:
  MapScene* scene_ = nullptr;
  std::weak_ptr<const bool> scene_alive_;
  kEntityId entity_ = entt::null;
};

enum class CollisionEvent {
  kEnter,
  kStay,
  kLeave,
  kTriggerEnter,
  kTriggerStay,
  kTriggerExit
};

/**
 * @brief Every collider on a node, unscaled; MapScene builds the node's
 * physics bodies from it
 */
struct ColliderSet {
  std::vector<ColliderShape> shapes;  // sizes before the Transform's scale
};

/**
 * @brief A scene built from a `.mmap` file
 *
 * MapScene is the production @ref GameScene. In play mode it creates the
 * entities for every map node and component, builds physics bodies, loads
 * assets, runs the `[script]` behaviours and steps the UI. In edit mode it
 * builds only what the editor needs to draw and edit the map.
 *
 * A map node becomes a @ref GameObject; its components are ordinary structs
 * in `mercury/components/components.h` (Transform, MeshRenderer, Camera,
 * Rigidbody, colliders, lights, ...). Script components are C++
 * @ref Behaviour subclasses registered with `MERCURY_SCRIPT`.
 *
 * @par Example
 * @code{.cpp}
 * auto project = Mercury::Project::Load("examples/pong/pong.mproj", &error);
 * auto scene = std::make_unique<Mercury::MapScene>(
 *     project, Mercury::MapScene::Mode::kPlay);
 * Mercury::Map map;
 * map.Load(project->Resolve(project->GetMainMap()), &error);
 * scene->Instantiate(map);
 * @endcode
 *
 * @see Mercury::GameObject, Mercury::Behaviour, Mercury::Map, Mercury::Project
 */
class MapScene : public GameScene {
 public:
  enum class Mode { kPlay, kEdit };

  // `project` may be null until SetProject is called (the editor starts
  // without one).
  MapScene(std::shared_ptr<Project> project, Mode mode);
  ~MapScene() override;

  // Switches project; clears the map and every cached asset.
  void SetProject(std::shared_ptr<Project> project);

  /**
   * @brief Replace everything in the scene with the contents of a map
   *
   * Behaviours get OnStart once the scene starts (or straight away if it is
   * already running).
   *
   * Called from a behaviour callback (OnFrame, OnTick, Awake, OnStart,
   * OnDestroy, collision or UI handlers) the scene is not replaced under the
   * running code: the map is kept and applied at the start of the next frame.
   */
  void Instantiate(const Map& map);

  /**
   * @brief Instantiate a map once its models are loaded on background threads
   *
   * Instantiates straight away if every model is already cached. Otherwise
   * the scene keeps what it has (nothing, at startup, so only the clear
   * color is drawn) until OnFrame sees the models are ready. `fresh_assets`
   * drops the cached models and images first, as LoadMap does. Like
   * Instantiate, it is deferred to the next frame when called from a
   * behaviour callback.
   */
  void BeginInstantiate(Map map, bool fresh_assets = false,
                        std::string source_path = {});
  // True while a map from BeginInstantiate is waiting for its models.
  bool IsLoadingMap() const { return loading_map_.has_value(); }
  // True from LoadMap() until the new map is instantiated: the pending load
  // plus the background model import. The player and input scripts use this
  // so a script frame never runs against a map that is about to be replaced.
  bool IsMapBusy() const { return !pending_map_.empty() || IsLoadingMap(); }

  // The res:// path of the map this scene loaded (empty when unknown).
  const std::string& GetMapPath() const { return map_path_; }

  /**
   * @brief Background loading of the models a map uses (editor)
   *
   * MissingModels lists the models of `map` that are not cached yet (every
   * model with `all`). StartModelPreload loads them; call PollModelPreload
   * each frame, which caches the models once they are done and returns true.
   */
  std::vector<ModelPreloader::Job> MissingModels(const Map& map,
                                                 bool all = false);
  // The job that loads one model; its res:// path is where it is cached.
  ModelPreloader::Job MakeModelJob(const std::string& res_path) const;
  bool HasModelAsset(const std::string& res_path) const {
    return model_assets_.contains(res_path);
  }
  void StartModelPreload(std::vector<ModelPreloader::Job> jobs);
  bool IsModelPreloading() const { return preloader_.IsBusy(); }
  bool PollModelPreload();
  const ModelPreloader& GetModelPreloader() const { return preloader_; }

  // Destroys every entity created from the map. Refused (with an error) from a
  // behaviour callback; SetProject likewise.
  void ClearMap();

  /**
   * @brief Replace the scene with another map (Unity's SceneManager.LoadScene)
   *
   * Safe to call from scripts and UI callbacks: the map is loaded at the
   * start of the next frame, before any script runs. Models and images the
   * old map loaded are released.
   */
  void LoadMap(std::string res_path) { pending_map_ = std::move(res_path); }

  /**
   * @brief Rebuild the entities for the given nodes after they were edited
   *
   * Used by the editor; only valid in edit mode. Entities for nodes that no
   * longer exist are removed.
   */
  void SyncFromMap(const Map& map);

  /**
   * @brief Apply an edited Transform of one node without rebuilding the scene
   *
   * Used by the editor while a handle is dragged: the node's entity (and,
   * through the hierarchy, its children) takes the node's Transform as it
   * is in `node`. Returns false when no entity exists for the node, in
   * which case the caller needs SyncFromMap.
   */
  bool SyncNodeTransform(const MapNode& node);

  void OnStart() override;
  void OnFrame(double delta_t) override;
  void OnTick(double delta_t) override;
  void OnDestroy() override;
  void ProcessOnFrame(float alpha) override;
  void SimulatePhysics(int steps) override;

  void UpdateEntityTransformHierarchy(kEntityId entity);
  void UpdateInterpolatedHierarchy();
  void OnWorldTransformChanged(kEntityId entity);
  void OnLocalTransformChanged(kEntityId entity);
  // Re-sync DirectionalLight and PointLights with the renderer at runtime.
  void RefreshEnvironment() { ApplyEnvironment(); }
  bool HasParent(kEntityId entity) const;
  void SetEntityParent(kEntityId entity, kEntityId new_parent,
                       bool keep_world_transform = true);

  Mode GetMode() const { return mode_; }
  bool IsEditMode() const { return mode_ == Mode::kEdit; }

  // By path from the map root ("Walls/Left"). A bare name that is not a
  // root child finds the first object with that name anywhere, like Unity's
  // GameObject.Find.
  GameObject Find(std::string_view path);
  GameObject FindWithTag(std::string_view tag);
  std::vector<GameObject> FindGameObjectsWithTag(std::string_view tag);
  // Every script of type B on active objects.
  template <typename B>
  std::vector<B*> FindObjectsOfType();
  // Safe weak handles to every script of type B on active objects.
  template <typename B>
  std::vector<BehaviourRef<B>> FindObjectRefsOfType();
  GameObject GetGameObject(kEntityId entity) { return {this, entity}; }
  // Weak lifetime token for safe handles (GameObject, ComponentRef, Event).
  std::weak_ptr<const bool> GetAliveToken() const { return alive_; }

  /**
   * @brief Create a copy of a .mprefab (Unity's Object.Instantiate)
   *
   * Scripts on it get Awake and OnEnable straight away and OnStart before
   * their next tick or frame.
   * @param parent Parent object, or none for the map root
   * @param world_space position/rotation are world space (else local)
   */
  GameObject InstantiatePrefab(std::string_view res_path, glm::vec3 position,
                               glm::quat rotation, GameObject parent = {},
                               bool world_space = true);
  // Copy the nodes of a map subtree (e.g. a loaded prefab's root).
  GameObject InstantiateNode(const MapNode& node, GameObject parent,
                             std::string_view name = "");
  // A new empty object (Unity's new GameObject(name)).
  GameObject CreateGameObject(std::string_view name, GameObject parent = {});

  /**
   * @brief Add a built-in component or script by type name, with fields read
   * from `properties`, and set up its rendering and physics right away
   * @return False if no such component type exists
   */
  bool AddComponent(GameObject object, std::string_view type,
                    const mtext::PropertyList& properties = {});
  // Typed form: `value`'s fields (via Reflect) become the properties.
  template <typename T>
  bool AddComponent(GameObject object, std::string_view type, T value) {
    mtext::PropertyList properties;
    auto writer = Reflector::Write(properties);
    value.Reflect(writer);
    return AddComponent(object, type, properties);
  }
  // Remove a built-in component (rendering/physics included).
  void RemoveComponent(GameObject object, std::string_view type);

  // Loads (once) a prefab; nullptr if it cannot be read.
  const Map* GetPrefab(std::string_view res_path) {
    return prefabs_.Get(res_path);
  }
  // Pass to Map::Load so the map's prefab instances are expanded.
  PrefabCache& GetPrefabCache() { return prefabs_; }

  void SetActive(kEntityId entity, bool active);
  void SetLayer(kEntityId entity, int layer);
  bool IsActiveInHierarchy(kEntityId entity) const;

  // Layer index for a name from the project's [layers], -1 if unknown.
  int LayerFromName(std::string_view name) const;
  std::string LayerToName(int layer) const;
  kEntityId GetEntityForNode(uint64_t uid) const;
  uint64_t GetNodeUid(kEntityId entity) const;

  PObjectManager& Objects() { return *object_manager_; }
  PhysicsEngine& Physics() { return *physics_engine_; }
  InputManager* Input() { return input_manager_; }
  AssetDatabase& Assets() { return *assets_; }
  std::shared_ptr<Project> GetProject() const { return project_; }

  void AddBehaviour(kEntityId entity, std::unique_ptr<Behaviour> behaviour,
                    std::string type_name = "");
  // Calls Awake and OnEnable on behaviours added since the last call.
  void AwakeBehaviours();
  // Called by Behaviour::SetEnabled.
  void OnBehaviourEnabledChanged(Behaviour& behaviour);
  const std::vector<Behaviour*>& GetBehaviours(kEntityId entity) const;
  // True while at least one script is running (started and enabled), so the
  // scene may change on its own every frame.
  bool HasActiveBehaviours() const;

  // The scene's registered systems (see scripting/system.h), in phase/order.
  // Empty in edit mode and before the scene starts.
  const std::vector<std::unique_ptr<System>>& GetSystems() const {
    return systems_;
  }

  // Loads (once) a model with its hierarchy, materials and clips.
  std::shared_ptr<const Model> GetModelAsset(std::string_view res_path);
  // Returns the RenderMesh's loaded Model for `object`, or nullptr.
  const Model* GetRenderModel(GameObject object) const;
  // Applies custom local node transforms to `object`'s RenderMesh ModelPose
  // (computing model-space globals so skinned/hierarchical draws animate
  // directly from native/external animation runtimes).
  bool SetModelLocalPose(GameObject object,
                         const std::vector<glm::mat4>& locals);
  // Copies the current model-space bone globals for `object` (or bind pose).
  bool GetModelPoseGlobals(GameObject object,
                           std::vector<glm::mat4>& out_globals) const;
  // Toggles visibility of a single RenderDraw submesh on `object`.
  bool SetRenderDrawVisible(GameObject object, int draw_index, bool visible);
  // Attaches an in-memory Model directly to `object` as a RenderMesh (bypassing
  // .glb/.mmap file import so native ROM/format loaders work with zero loss).
  bool AttachRuntimeModel(GameObject object, std::shared_ptr<const Model> model,
                          bool cast_shadows = true, bool visible = true);
  // Attaches a static/trigger triangle mesh collider directly from raw vertices
  // and triangle indices (e.g. native ROM collision headers).
  bool AttachRuntimeMeshCollider(GameObject object,
                                 std::vector<glm::vec3> vertices,
                                 std::vector<uint32_t> indices,
                                 bool is_trigger = false);
  // Live material updates (bumping RenderMesh::revision) for CMAB/runtime anim.
  bool SetMaterialTexture(GameObject object, int material_index,
                          std::shared_ptr<ImageData> texture);
  bool SetMaterialUV(GameObject object, int material_index, glm::vec2 tiling,
                     glm::vec2 offset);
  bool SetMaterialColor(GameObject object, int material_index, glm::vec4 color);
  // Loads (once) an image for the model renderer; null if unreadable.
  std::shared_ptr<ImageData> GetImage(std::string_view res_path,
                                      bool srgb = true);
  // Shared geometry of a built-in shape, scaled by mesh_scale.
  std::shared_ptr<const MeshGeometry> GetPrimitive(
      MeshShape shape, glm::vec3 mesh_scale = glm::vec3(1.0f));
  // Triangles of a model (or one of its nodes, with children) for a
  // MeshCollider. False if the model cannot be loaded.
  bool GetModelTriangles(std::string_view res_path, std::string_view node,
                         std::vector<glm::vec3>& vertices,
                         std::vector<uint32_t>& indices);
  // (Re)builds the RenderMesh of a TextMesh.
  void BuildTextMesh(kEntityId entity);
  // A RenderMaterial from a Material asset, tinted by `color`.
  RenderMaterial MakeRenderMaterial(const MaterialAsset& material,
                                    glm::vec4 color);
  // Rebuilds the entity's physics bodies from its ColliderSet, Rigidbody and
  // CharacterController (after AddComponent, or a scale change).
  void CreatePhysicsBody(kEntityId entity);

  // See GameObject::Destroy.
  void Destroy(GameObject object);

  kEntityId GetActiveCamera() const { return player_camera_; }
  // Render the game from another camera (Camera.main changes).
  void SetCurrentCamera(GameObject camera);

  // Fixed ticks per second, from the project's [physics] tick_rate.
  int GetTicksPerSecond() const override;

  // The project's [render] settings with the first active
  // PostProcessVolume's profile.
  RenderSettings GetRenderSettings() const override;
  void SetRenderSettingsOverride(const RenderSettings& settings);
  void ClearRenderSettingsOverride();
  bool HasRenderSettingsOverride() const {
    return has_render_settings_override_;
  }
  // Picks the current camera (the enabled one with the highest depth) and
  // lists it with RenderTexture and overlay cameras.
  std::vector<RenderCamera> GetRenderCameras(float width,
                                             float height) override;
  // Size of a RenderTexture asset (1024x1024 when it cannot be read).
  void GetRenderTextureSize(std::string_view res_path, int& width, int& height);

  // The project's input actions, or null if it has none.
  InputActionAsset* GetInputActions() { return input_actions_.get(); }
  // Sound (play mode only, and when a device is available).
  AudioSystem* GetAudio() {
    return audio_ && audio_->IsAvailable() ? audio_.get() : nullptr;
  }

  // Every UIDocument's panels (play mode only).
  UI::UISystem& GetUI() { return ui_; }
  const UI::UIDrawData* GetUIDrawData() const override;

  // --- Hot-reload & live-tuning hooks -------------------------------------
  // Lazy-created hot-reload manager (zero overhead when unused).
  hot_reload::HotReloadManager& HotReload();
  bool HasHotReload() const { return hot_reload_ != nullptr; }

  // Flushes/replaces cached assets & references without restarting Play.
  size_t ReloadMaterialReferences(std::string_view res_path);
  size_t ReloadPanelSettings(std::string_view res_path);
  size_t ReloadImageAsset(std::string_view res_path,
                          std::shared_ptr<ImageData> srgb_image);
  std::shared_ptr<const Model> LoadFreshModel(
      std::string_view res_path, const std::filesystem::path& abs_path,
      std::string* error = nullptr);
  size_t ReloadModelReferences(std::string_view res_path,
                               std::shared_ptr<const Model> model);
  size_t ReloadUIDocuments(std::string_view res_path);
  size_t ReloadAnimatorController(
      std::string_view res_path,
      std::shared_ptr<const AnimatorController> controller);
  size_t ReloadAudioClipReferences(std::string_view res_path);
  void SetInputActions(std::unique_ptr<InputActionAsset> asset);
  std::vector<std::string> ListCachedAssetPaths() const;

  // Snapshots and removes Behaviours whose type name is in `type_names`
  // (used by ScriptHotReloader prior to dlclose).
  std::vector<hot_reload::BehaviourSnapshot> CaptureAndRemoveBehaviours(
      const std::set<std::string>& type_names);
  // Re-instantiates Behaviours from snapshots and restores their reflected
  // field values + lifecycle flags. Returns count restored.
  size_t RestoreBehaviours(
      const std::vector<hot_reload::BehaviourSnapshot>& snapshots,
      TypeRegistry& registry, std::vector<std::string>* warnings = nullptr);

 protected:
  void SetActiveCamera(kEntityId camera) { player_camera_ = camera; }
  // Entity of the default camera GameScene creates; the editor drives it.
  kEntityId GetDefaultCamera() const { return default_camera_; }

 private:
  struct PendingCollision {
    CollisionEvent event;
    kEntityId self;
    kEntityId other;
  };

  kEntityId CreateNodeEntity(const MapNode& node, kEntityId parent,
                             const std::string& path);
  void ApplyProjectSettings();
  // Per-frame engine systems (animation, audio) after the scripts ran.
  void UpdateFrameSystems(float dt);
  // Builds `node`'s subtree under `parent` at `path` (entities only; no
  // physics or Awake).
  kEntityId BuildSubtree(const MapNode& node, kEntityId parent,
                         const std::string& path,
                         std::vector<kEntityId>& created);
  void FinishCreated(const std::vector<kEntityId>& created);
  std::string UniqueChildPath(kEntityId parent, std::string_view name) const;
  void UpdatePaths(kEntityId entity);
  void RefreshActive(kEntityId entity, bool parent_active);
  void ApplyEnvironmentFrom(kEntityId entity);
  void StartPendingBehaviours();
  void DestroyNodeEntity(kEntityId entity);
  void CreatePhysicsBodies();
  void ApplyEnvironment();
  // Copies the active PointLights into lighting_.
  void GatherPointLights();
  void DispatchCollisions();
  void StartBehaviours();
  void DestroyPending();
  void OnUIDocumentDestroyed(entt::registry& registry, kEntityId entity);

  std::shared_ptr<Project> project_;
  std::unique_ptr<AssetDatabase> assets_;
  Mode mode_;
  kEntityId default_camera_ = entt::null;
  kEntityId root_entity_ = entt::null;

  std::vector<kEntityId> entities_;  // in map (pre-)order
  std::unordered_map<std::string, kEntityId> by_path_;
  std::unordered_map<uint64_t, kEntityId> by_uid_;

  std::vector<std::unique_ptr<Behaviour>> behaviours_;
  std::unordered_map<kEntityId, std::vector<Behaviour*>> behaviours_by_entity_;
  size_t awoken_behaviours_ = 0;
  bool running_ = false;
  // Instances of every registered System, created when the scene starts and
  // driven from OnFrame/OnTick. Shut down by OnDestroy.
  std::vector<std::unique_ptr<System>> systems_;
  bool systems_started_ = false;
  // True while BuildSubtree creates entities for a prefab or a cloned node.
  // Those copies keep their source node uids, so they must not become entity
  // GUIDs (the same prefab may be instantiated more than once).
  bool cloning_runtime_node_ = false;
  void StartSystems();
  void StopSystems();
  void NotifyMapLoaded();
  void NotifyMapUnloading();
  // Nonzero while behaviour callbacks are being run (OnFrame, OnTick, OnStart,
  // the OnDestroy pass). The scene cannot be replaced under them: a native
  // behaviour that calls Instantiate/BeginInstantiate then has the new map
  // applied at the start of the next frame, and ClearMap/SetProject are
  // refused.
  int running_callbacks_ = 0;
  struct CallbackScope {
    explicit CallbackScope(MapScene* scene) : scene_(scene) {
      scene_->running_callbacks_++;
    }
    ~CallbackScope() { scene_->running_callbacks_--; }
    MapScene* scene_;
  };
  std::optional<Map> deferred_map_;  // asked for during a callback
  bool deferred_fresh_ = false;
  bool deferred_async_ = false;  // asked via BeginInstantiate
  PrefabCache prefabs_;

  std::string pending_map_;  // LoadMap
  std::string map_path_;     // res:// path of the current/loading map
  void LoadPendingMap();
  ModelPreloader preloader_;
  std::optional<Map> loading_map_;  // BeginInstantiate, waiting for preloader_
  bool loading_fresh_ = false;
  void FinishLoadingMap();
  void PlayAudioOnAwake();
  ModelImportSettings ModelSettings(const std::string& file) const;
  std::map<std::string, std::shared_ptr<const Model>, std::less<>>
      model_assets_;
  std::map<std::string, std::shared_ptr<ImageData>, std::less<>> images_;
  std::map<std::string, std::shared_ptr<const MeshGeometry>> primitives_;
  // Font atlas snapshots for TextMesh, by atlas id and version.
  std::map<std::pair<uint32_t, uint64_t>, std::shared_ptr<ImageData>>
      text_atlases_;
  std::vector<kEntityId> pending_destroy_;

  std::mutex collision_mutex_;
  std::vector<PendingCollision> collisions_;

  bool in_hierarchy_update_ = false;

  UI::UISystem ui_;
  std::unique_ptr<InputActionAsset> input_actions_;
  std::unique_ptr<AudioSystem> audio_;
  glm::vec3 last_listener_pos_{0.0f};
  bool has_last_listener_pos_ = false;
  void OnAudioSourceDestroyed(entt::registry& registry, kEntityId entity);
  // Connects an Animator to the model it animates.
  void SetupAnimator(kEntityId entity);
  std::map<std::string, std::shared_ptr<const AnimatorController>, std::less<>>
      controllers_;
  bool has_render_settings_override_ = false;
  RenderSettings render_settings_override_;
  std::shared_ptr<bool> alive_ = std::make_shared<bool>(true);
  std::unique_ptr<hot_reload::HotReloadManager> hot_reload_;
};

inline GameObject::GameObject(MapScene* scene, kEntityId entity)
    : scene_(scene),
      scene_alive_(scene ? scene->GetAliveToken()
                         : std::weak_ptr<const bool>{}),
      entity_(entity) {}

inline MapScene* GameObject::GetScene() const {
  return (scene_ && IsAliveToken(scene_alive_)) ? scene_ : nullptr;
}

template <typename T>
T* ComponentRef<T>::Get() const noexcept {
  if (!scene_ || !IsAliveToken(scene_alive_) || entity_ == entt::null) {
    return nullptr;
  }
  return scene_->Objects().GetProperty<T>(entity_);
}

template <typename T>
T* GameObject::GetComponent() const {
  if (!IsValid()) return nullptr;
  return scene_->Objects().GetProperty<T>(entity_);
}

template <typename T>
ComponentRef<T> GameObject::GetComponentRef() const {
  if (!IsValid()) return {};
  return ComponentRef<T>(scene_, scene_alive_, entity_);
}

inline ComponentRef<Transform> GameObject::GetTransformRef() const {
  return GetComponentRef<Transform>();
}

}  // namespace Mercury

#endif  // MERCURY_SCENE_MAP_SCENE_H
