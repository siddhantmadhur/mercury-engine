// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#include "map_scene.h"

#include <Jolt/Jolt.h>
#include <Jolt/Physics/Body/BodyCreationSettings.h>

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <unordered_set>

#include <glm/gtc/matrix_transform.hpp>
#include <glm/gtc/quaternion.hpp>

#include "animation/animator.h"
#include "debugger/debugger.h"
#include "debugger/profiler.h"
#include "hot_reload/hot_reload_manager.h"
#include "hot_reload/script_hot_reload.h"
#include "properties/camera.h"
#include "properties/primitives.h"
#include "scripting/behaviour.h"
#include "scripting/system.h"
#include "scripting/type_registry.h"
#include "ui/ui_document.h"

namespace Mercury {

namespace {

// The models a map's MeshRenderers and MeshColliders load, read straight from
// the properties so no field warnings are logged twice.
void CollectModelPaths(const MapNode& node, std::vector<std::string>& paths) {
  for (const ComponentData& component : node.components) {
    const bool renderer = component.type == "MeshRenderer";
    if (!renderer && component.type != "MeshCollider") continue;
    // A renderer draws a cube unless told otherwise; a collider uses its model.
    if (component.properties.GetString("mesh", renderer ? "cube" : "model") !=
        "model") {
      continue;
    }
    const mtext::Variant* model = component.properties.Get("model");
    const auto* resource = model ? model->Get<mtext::Resource>() : nullptr;
    if (resource && !resource->path.empty()) paths.push_back(resource->path);
  }
  for (const auto& child : node.children) CollectModelPaths(*child, paths);
}

// Marks the subtree being built as a clone of an existing node. Clones keep
// their source uids, which are not unique per instance, so they must not
// become entity GUIDs.
class CloningScope {
 public:
  explicit CloningScope(bool& flag) : flag_(flag) { flag_ = true; }
  ~CloningScope() { flag_ = false; }
  CloningScope(const CloningScope&) = delete;
  CloningScope& operator=(const CloningScope&) = delete;

 private:
  bool& flag_;
};

}  // namespace

// ------------------------------------------------------------- GameObject ---

bool GameObject::IsValid() const {
  return scene_ && IsAliveToken(scene_alive_) && entity_ != entt::null &&
         scene_->GetRegistry().valid(entity_);
}

std::string GameObject::GetName() const {
  if (auto info = GetComponent<NodeInfo>()) return info->name;
  return "";
}

std::string GameObject::GetPath() const {
  if (auto info = GetComponent<NodeInfo>()) return info->path;
  return "";
}

Transform* GameObject::GetTransform() const {
  return GetComponent<Transform>();
}

void GameObject::Destroy() const {
  if (IsValid()) scene_->Destroy(*this);
}

GameObject GameObject::GetParent() const {
  if (!IsValid()) return {};
  if (scene_->HasParent(entity_)) {
    if (auto info = GetComponent<NodeInfo>()) {
      return {scene_, info->parent};
    }
  }
  return {};
}

std::vector<GameObject> GameObject::GetChildren() const {
  if (!IsValid()) return {};
  std::vector<GameObject> result;
  if (auto info = GetComponent<NodeInfo>()) {
    result.reserve(info->children.size());
    for (kEntityId child_id : info->children) {
      if (scene_->GetRegistry().valid(child_id)) {
        result.emplace_back(scene_, child_id);
      }
    }
  }
  return result;
}

GameObject GameObject::FindChild(std::string_view path) const {
  if (!IsValid()) return {};
  GameObject current = *this;
  while (!path.empty()) {
    auto slash = path.find('/');
    std::string_view part = path.substr(0, slash);
    path = slash == std::string_view::npos ? std::string_view()
                                           : path.substr(slash + 1);
    GameObject next;
    for (const GameObject& child : current.GetChildren()) {
      if (child.GetName() == part) {
        next = child;
        break;
      }
    }
    if (!next) return {};
    current = next;
  }
  return current;
}

void GameObject::SetParent(GameObject new_parent, bool keep_world_transform) {
  if (!IsValid()) return;
  scene_->SetEntityParent(entity_, new_parent.GetEntity(),
                          keep_world_transform);
}

std::string GameObject::GetTag() const {
  if (auto info = GetComponent<NodeInfo>()) return info->tag;
  return "";
}

void GameObject::SetTag(std::string tag) const {
  if (auto info = GetComponent<NodeInfo>()) info->tag = std::move(tag);
}

int GameObject::GetLayer() const {
  if (auto info = GetComponent<NodeInfo>()) return info->layer;
  return 0;
}

void GameObject::SetLayer(int layer, bool include_children) const {
  if (!IsValid()) return;
  scene_->SetLayer(entity_, layer);
  if (!include_children) return;
  for (const GameObject& child : GetChildren()) child.SetLayer(layer, true);
}

bool GameObject::IsActiveSelf() const {
  if (auto info = GetComponent<NodeInfo>()) return info->active;
  return false;
}

bool GameObject::IsActiveInHierarchy() const {
  return IsValid() && scene_->IsActiveInHierarchy(entity_);
}

void GameObject::SetActive(bool active) const {
  if (IsValid()) scene_->SetActive(entity_, active);
}

glm::vec3 GameObject::GetVelocity() const {
  if (!IsValid()) return glm::vec3(0.0f);
  return scene_->Physics().GetLinearVelocity(entity_);
}

void GameObject::SetVelocity(glm::vec3 velocity) const {
  if (IsValid()) scene_->Physics().SetLinearVelocity(entity_, velocity);
}

void GameObject::AddForce(glm::vec3 force, ForceMode mode) const {
  if (!IsValid()) return;
  scene_->Physics().AddForce(entity_, force, mode);
}

void GameObject::AddTorque(glm::vec3 torque, ForceMode mode) const {
  if (!IsValid()) return;
  scene_->Physics().AddTorque(entity_, torque, mode);
}

// -------------------------------------------------------------- Behaviour ---

Transform& Behaviour::GetTransform() const {
  // Every map entity gets a Transform when it is created.
  return *scene_->Objects().GetProperty<Transform>(entity_);
}

Transform* Behaviour::TryGetTransform() const {
  return GetGameObject().GetTransform();
}

ComponentRef<Transform> Behaviour::GetTransformRef() const {
  return GetGameObject().GetTransformRef();
}

GameObject Behaviour::Get(const NodeRef& ref) const {
  if (!ref.IsSet() || !scene_) return {};
  auto object = scene_->Find(ref.path);
  if (!object) {
    PDebug::warn("{}: no node at path \"{}\"", GetGameObject().GetPath(),
                 ref.path);
  }
  return object;
}

void Behaviour::SetEnabled(bool enabled) {
  if (enabled_ == enabled) return;
  enabled_ = enabled;
  if (scene_) scene_->OnBehaviourEnabledChanged(*this);
}

bool Behaviour::IsActiveAndEnabled() const {
  return enabled_ && scene_ && scene_->IsActiveInHierarchy(entity_);
}

InputActionAsset* Behaviour::GetInputActions() const {
  return scene_ ? scene_->GetInputActions() : nullptr;
}

bool Behaviour::IsKeyPressed(Key key) const {
  auto input = scene_ ? scene_->Input() : nullptr;
  return input && input->IsPressed(key);
}

bool Behaviour::IsKeyJustPressed(Key key) const {
  auto input = scene_ ? scene_->Input() : nullptr;
  return input && input->IsJustPressed(key);
}

// --------------------------------------------------------------- MapScene ---

MapScene::MapScene(std::shared_ptr<Project> project, Mode mode)
    : project_(std::move(project)), mode_(mode), prefabs_(project_) {
  RegisterBuiltinTypes();
  assets_ = std::make_unique<AssetDatabase>(project_);
  default_camera_ = player_camera_;
  ui_.resources().SetResolver([this](std::string_view path) {
    return project_ ? project_->Resolve(path) : fs::path(std::string(path));
  });
  GetRegistry()
      .on_destroy<UIDocument>()
      .connect<&MapScene::OnUIDocumentDestroyed>(this);
  GetRegistry()
      .on_destroy<AudioSource>()
      .connect<&MapScene::OnAudioSourceDestroyed>(this);
  ApplyProjectSettings();
  if (mode == Mode::kPlay) {
    audio_ = std::make_unique<AudioSystem>();
    // MERCURY_AUDIO=none: mix without a device (headless runs).
    const char* audio_mode = std::getenv("MERCURY_AUDIO");
    const bool no_device = audio_mode && std::string_view(audio_mode) == "none";
    audio_->Initialize(
        [this](std::string_view path) {
          return project_ ? project_->Resolve(path).string()
                          : std::string(path);
        },
        no_device);
  }

  // Physics reports these after each step, on the main thread; they reach
  // the scripts at the start of the next tick.
  physics_engine_->SetTriggerCallback(
      [this](TriggerEvent event, kEntityId trigger, kEntityId other) {
        static constexpr CollisionEvent kMap[] = {CollisionEvent::kTriggerEnter,
                                                  CollisionEvent::kTriggerStay,
                                                  CollisionEvent::kTriggerExit};
        std::lock_guard lock(collision_mutex_);
        collisions_.push_back({kMap[static_cast<int>(event)], trigger, other});
        collisions_.push_back({kMap[static_cast<int>(event)], other, trigger});
      });
  physics_engine_->SetContactCallback([this](ContactEvent event, kEntityId a,
                                             kEntityId b) {
    static constexpr CollisionEvent kMap[] = {
        CollisionEvent::kEnter, CollisionEvent::kStay, CollisionEvent::kLeave};
    std::lock_guard lock(collision_mutex_);
    collisions_.push_back({kMap[static_cast<int>(event)], a, b});
    collisions_.push_back({kMap[static_cast<int>(event)], b, a});
  });
}

void MapScene::ApplyProjectSettings() {
  if (!project_) return;
  physics_engine_->SetTickRate(project_->GetTickRate());
  physics_engine_->SetQueriesHitTriggers(project_->GetQueriesHitTriggers());
  Time::Reset(1.0f / static_cast<float>(project_->GetTickRate()));
  input_actions_.reset();
  const std::string actions = project_->GetInputActionsPath();
  if (!actions.empty()) {
    auto asset = std::make_unique<InputActionAsset>();
    std::string error;
    if (asset->Load(project_->Resolve(actions), &error)) {
      input_actions_ = std::move(asset);
    } else {
      PDebug::error("Could not load input actions: {}", error);
    }
  }
}

int MapScene::GetTicksPerSecond() const {
  return physics_engine_->GetTickRate();
}

void MapScene::SetProject(std::shared_ptr<Project> project) {
  if (running_callbacks_ > 0) {
    PDebug::error("SetProject was called from a behaviour callback; ignored");
    return;
  }
  // Models loading for the old project must not reach the new one's cache.
  preloader_.Cancel();
  loading_map_.reset();
  deferred_map_.reset();  // a map of the old project
  ClearMap();
  model_assets_.clear();
  images_.clear();
  text_atlases_.clear();
  controllers_.clear();
  project_ = std::move(project);
  assets_ = std::make_unique<AssetDatabase>(project_);
  prefabs_.SetProject(project_);
  ui_.resources().Reload();
  ApplyProjectSettings();
}

void MapScene::OnAudioSourceDestroyed(entt::registry& registry,
                                      kEntityId entity) {
  if (auto* source = registry.try_get<AudioSource>(entity)) {
    if (source->audio_) source->audio_->DestroySource(source->source_);
    source->audio_ = nullptr;
  }
}

MapScene::~MapScene() {
  // Stop file watching before tearing down scene state.
  if (hot_reload_) hot_reload_->Disable();
  // The registry outlives ui_, so stop hearing about its UIDocuments.
  GetRegistry().on_destroy<UIDocument>().disconnect(this);
  GetRegistry().on_destroy<AudioSource>().disconnect(this);
  physics_engine_->SetTriggerCallback({});
  physics_engine_->SetContactCallback({});
  // Behaviours may touch the scene from OnDestroy, so tear them down first
  // (while any hot-reloaded script dylib is still mapped in memory).
  CallbackScope callback_scope(this);
  StopSystems();
  std::vector<Behaviour*> behaviours;
  behaviours.reserve(behaviours_.size());
  for (const auto& behaviour : behaviours_)
    behaviours.push_back(behaviour.get());
  for (Behaviour* behaviour : behaviours) {
    if (behaviour->awoken_ && !behaviour->destroy_called_) {
      behaviour->destroy_called_ = true;
      behaviour->OnDestroy();
    }
  }
  behaviours_.clear();
  behaviours_by_entity_.clear();
  // Now that zero Behaviour instances remain, release any reloaded script DLL.
  hot_reload_.reset();
  if (alive_) *alive_ = false;
}

void MapScene::OnUIDocumentDestroyed(entt::registry& registry,
                                     kEntityId entity) {
  if (auto* document = registry.try_get<UIDocument>(entity)) {
    if (document->root) ui_.RemoveDocument(document->root);
    document->root = nullptr;
    document->panel = nullptr;
  }
}

const UI::UIDrawData* MapScene::GetUIDrawData() const {
  const auto& data = ui_.GetDrawData();
  return data.empty() ? nullptr : &data;
}

void MapScene::Instantiate(const Map& map) {
  if (running_callbacks_ > 0) {
    // Not while behaviours are running: it is applied at the next frame.
    deferred_map_ = map;
    deferred_fresh_ = false;
    deferred_async_ = false;
    return;
  }
  deferred_map_.reset();  // this replaces whatever was waiting
  ClearMap();

  std::vector<kEntityId> created;
  root_entity_ = BuildSubtree(*map.GetRoot(), entt::null, ".", created);
  FinishCreated(created);

  if (mode_ == Mode::kPlay) {
    for (kEntityId entity : entities_) {
      auto camera = object_manager_->GetProperty<CameraComponent>(entity);
      if (camera && camera->current && camera->enabled &&
          IsActiveInHierarchy(entity)) {
        SetActiveCamera(entity);
        break;
      }
    }
    if (player_camera_ == default_camera_) {
      PDebug::warn("Map has no Camera with current = true; using a default");
    }
  }
  ApplyEnvironment();
  if (running_) {
    StartPendingBehaviours();
    StartSystems();
    NotifyMapLoaded();
  }
}

void MapScene::BeginInstantiate(Map map, bool fresh_assets,
                                std::string source_path) {
  if (!source_path.empty()) map_path_ = std::move(source_path);
  if (running_callbacks_ > 0) {
    deferred_map_ = std::move(map);
    deferred_fresh_ = fresh_assets;
    deferred_async_ = true;
    return;
  }
  deferred_map_.reset();
  preloader_.Cancel();
  loading_map_.reset();
  auto jobs = MissingModels(map, fresh_assets);
  if (jobs.empty()) {
    if (fresh_assets) {
      ClearMap();
      model_assets_.clear();
      images_.clear();
    }
    Instantiate(map);
    if (running_) PlayAudioOnAwake();
    return;
  }
  loading_map_ = std::move(map);
  loading_fresh_ = fresh_assets;
  // At startup nothing is drawn until the models are ready: show black.
  if (entities_.empty()) SetClearColor(glm::vec4(0.0f, 0.0f, 0.0f, 1.0f));
  preloader_.Start(std::move(jobs));
}

void MapScene::FinishLoadingMap() {
  if (!loading_map_ || !preloader_.IsFinished()) return;
  auto results = preloader_.TakeResults();
  if (loading_fresh_) {
    // The old map's models and images (often hundreds of MB) go with it.
    ClearMap();
    model_assets_.clear();
    images_.clear();
  }
  for (auto& result : results) {
    model_assets_.emplace(std::move(result.res_path), std::move(result.model));
  }
  Instantiate(*loading_map_);
  loading_map_.reset();
  // OnStart has already run, so the new map's sources start here.
  if (running_) PlayAudioOnAwake();
}

std::vector<ModelPreloader::Job> MapScene::MissingModels(const Map& map,
                                                         bool all) {
  std::vector<ModelPreloader::Job> jobs;
  if (!project_ || !map.GetRoot()) return jobs;
  std::vector<std::string> paths;
  CollectModelPaths(*map.GetRoot(), paths);
  std::sort(paths.begin(), paths.end());
  paths.erase(std::unique(paths.begin(), paths.end()), paths.end());
  for (const std::string& path : paths) {
    if (!all) {
      auto it = model_assets_.find(path);
      if (it != model_assets_.end() && it->second != nullptr) continue;
    }
    jobs.push_back(MakeModelJob(path));
  }
  return jobs;
}

ModelPreloader::Job MapScene::MakeModelJob(const std::string& res_path) const {
  ModelPreloader::Job job;
  job.res_path = res_path;
  job.file = project_->Resolve(res_path).string();
  job.settings = ModelSettings(job.file);
  return job;
}

void MapScene::StartModelPreload(std::vector<ModelPreloader::Job> jobs) {
  preloader_.Start(std::move(jobs));
}

bool MapScene::PollModelPreload() {
  if (!preloader_.IsFinished()) return false;
  for (auto& result : preloader_.TakeResults()) {
    if (result.model) {
      model_assets_.insert_or_assign(std::move(result.res_path),
                                     std::move(result.model));
    }
  }
  return true;
}

void MapScene::SyncFromMap(const Map& map) {
  // Maps edited in the editor are small, so rebuilding everything keeps the
  // scene exactly in step with the data without per-field bookkeeping.
  Instantiate(map);
}

bool MapScene::SyncNodeTransform(const MapNode& node) {
  auto found = by_uid_.find(node.uid);
  if (found == by_uid_.end() || !GetRegistry().valid(found->second))
    return false;
  const kEntityId entity = found->second;
  auto transform = object_manager_->GetProperty<Transform>(entity);
  if (!transform) return false;

  TransformComponent data;
  if (auto component = node.FindComponent("Transform")) {
    data = ReadFields<TransformComponent>(component->properties, "Transform");
  }
  // Each setter carries the change down to the children.
  transform->SetLocalPosition(data.position);
  transform->SetLocalRotate(data.rotation);
  transform->SetLocalScale(data.scale);

  // Show the new place at once, as a rebuild would.
  std::vector<kEntityId> pending{entity};
  while (!pending.empty()) {
    const kEntityId current = pending.back();
    pending.pop_back();
    if (auto t = object_manager_->GetProperty<Transform>(current)) {
      t->SnapInterpolation();
      t->ClearTransformations();
    }
    if (auto info = object_manager_->GetProperty<NodeInfo>(current)) {
      for (kEntityId child : info->children) {
        if (GetRegistry().valid(child)) pending.push_back(child);
      }
    }
  }
  ApplyEnvironment();  // a moved light or camera
  return true;
}

void MapScene::ApplyEnvironment() {
  lighting_ = SceneLighting{};
  for (kEntityId entity : entities_) {
    auto light = object_manager_->GetProperty<DirectionalLight>(entity);
    if (!light || !IsActiveInHierarchy(entity)) continue;
    auto transform = object_manager_->GetProperty<Transform>(entity);
    if (!transform) continue;
    lighting_.direction =
        glm::normalize(transform->GetRotationQuat() * glm::vec3(0, 0, -1));
    lighting_.color = glm::vec3(light->color) * light->intensity;
    lighting_.ambient = glm::vec3(light->ambient);
    lighting_.ambient_ground = light->ground_ambient.a > 0.0f
                                   ? glm::vec3(light->ground_ambient)
                                   : lighting_.ambient * 0.35f;
    lighting_.cast_shadows = light->cast_shadows;
    lighting_.shadow_bias = light->shadow_bias;
    lighting_.shadow_normal_bias = light->shadow_normal_bias;
    lighting_.shadow_distance = light->shadow_distance;
    lighting_.sun_angular_radius =
        std::clamp(light->angular_radius, 0.0f, 10.0f);
    break;
  }
  GatherPointLights();
  ApplyEnvironmentFrom(player_camera_);
  if (project_) physics_engine_->SetGravity(project_->GetGravity());
}

void MapScene::GatherPointLights() {
  auto& registry = GetRegistry();
  lighting_.point_lights.clear();
  for (auto [entity, light, transform] :
       registry.view<PointLight, Transform>().each()) {
    if (light.range <= 0.0f || !IsActiveInHierarchy(entity)) continue;
    PointLightData data;
    data.position = transform.GetInterpolatedPosition();
    data.color = glm::vec3(light.color) * light.intensity;
    data.range = light.range;
    data.shadows = static_cast<int>(light.shadows);
    data.radius = light.radius;
    data.shadow_bias = light.shadow_bias;
    data.flicker_intensity = std::clamp(light.flicker_intensity, 0.0f, 1.0f);
    data.flicker_speed = std::max(light.flicker_speed, 0.0f);
    data.flicker_phase =
        static_cast<float>(static_cast<uint32_t>(entity) % 1024u) * 1.6180339f;
    lighting_.point_lights.push_back(data);
  }
  lighting_.flames.clear();
  for (auto [entity, flame, transform] :
       registry.view<FlameEffect, Transform>().each()) {
    if (flame.intensity <= 0.0f || !IsActiveInHierarchy(entity)) continue;
    FlameData data;
    data.position = transform.GetInterpolatedPosition();
    data.size =
        glm::max(glm::abs(flame.size * transform.GetScale()), glm::vec3(0.05f));
    data.intensity = flame.intensity;
    data.color_core = glm::vec3(flame.color_core);
    data.color_edge = glm::vec3(flame.color_edge);
    data.speed = std::max(flame.speed, 0.0f);
    data.ember_density = std::clamp(flame.ember_density, 0.0f, 1.0f);
    data.seed =
        static_cast<float>(static_cast<uint32_t>(entity) % 64u) * 2.7182818f;
    data.billboard = flame.billboard;
    lighting_.flames.push_back(data);
  }
  lighting_.area_lights.clear();
  for (auto [entity, light, transform] :
       registry.view<AreaLight, Transform>().each()) {
    if (light.range <= 0.0f || !IsActiveInHierarchy(entity)) continue;
    const glm::quat rotation = transform.GetRotationQuat();
    const glm::vec3 scale = transform.GetScale();
    AreaLightData data;
    data.position = transform.GetInterpolatedPosition();
    // right x up = -Z: the light shines along the node's -Z.
    data.right =
        rotation * glm::vec3(0.5f * light.size.x * scale.x, 0.0f, 0.0f);
    data.up = rotation * glm::vec3(0.0f, -0.5f * light.size.y * scale.y, 0.0f);
    data.color = glm::vec3(light.color) * light.intensity;
    data.range = light.range;
    data.two_sided = light.two_sided;
    data.shadows = static_cast<int>(light.shadows);
    data.shadow_bias = light.shadow_bias;
    lighting_.area_lights.push_back(data);
  }
  // Without a volume, one fitted to the scene with the default settings.
  lighting_.probes = ProbeVolumeData{};
  lighting_.probes.enabled = true;
  lighting_.probes.automatic = true;
  for (auto [entity, volume, transform] :
       registry.view<LightProbeVolume, Transform>().each()) {
    if (!IsActiveInHierarchy(entity)) continue;
    ProbeVolumeData& data = lighting_.probes;
    const glm::vec3 half = glm::abs(volume.size * transform.GetScale()) * 0.5f;
    data.enabled = volume.intensity > 0.0f;
    data.placed = true;
    data.automatic = volume.fit_to_scene;
    // World position (Transform's position already folds in the parents),
    // like the lights around it.
    const glm::vec3 center = transform.GetInterpolatedPosition();
    data.min = center - half;
    data.max = center + half;
    data.counts = glm::clamp(glm::ivec3(glm::round(volume.resolution)),
                             glm::ivec3(2), glm::ivec3(16));
    data.intensity = volume.intensity;
    data.bounces = std::max(volume.bounces, 1);
    data.capture_size = volume.capture_size;
    data.include_emission = volume.include_emission;
    data.probes_per_frame = volume.probes_per_frame;
    break;
  }
}

void MapScene::ApplyEnvironmentFrom(kEntityId camera_entity) {
  clear_color_ = glm::vec4(0.1f, 0.1f, 0.1f, 1.0f);
  skybox_path_.clear();
  auto camera = object_manager_->GetProperty<CameraComponent>(camera_entity);
  if (!camera) {
    // Edit mode, or no camera: the first camera's settings.
    for (kEntityId entity : entities_) {
      camera = object_manager_->GetProperty<CameraComponent>(entity);
      if (camera && camera->current) break;
      camera = nullptr;
    }
  }
  if (!camera) return;
  clear_color_ = camera->background;
  lighting_.environment_intensity = camera->skybox_intensity;
  // Loaded by the renderer into its own texture: a panorama is far too
  // big for the sprite atlas that GetTexture() packs into.
  if (camera->skybox.IsSet() && project_) {
    skybox_path_ = project_->Resolve(camera->skybox.path).string();
  }
}

void MapScene::SetCurrentCamera(GameObject camera) {
  if (!camera.IsValid() || !camera.GetComponent<CameraComponent>()) return;
  SetActiveCamera(camera.GetEntity());
  ApplyEnvironmentFrom(camera.GetEntity());
}

void MapScene::ClearMap() {
  if (running_callbacks_ > 0) {
    PDebug::error(
        "ClearMap was called from a behaviour callback; the scene cannot be "
        "cleared while it is running");
    return;
  }
  if (systems_started_ && root_entity_ != entt::null) NotifyMapUnloading();
  pending_destroy_.clear();
  // OnDestroy may instantiate a prefab, which appends to behaviours_ and can
  // reallocate it; iterate over a snapshot instead.
  std::vector<Behaviour*> behaviours;
  behaviours.reserve(behaviours_.size());
  for (const auto& behaviour : behaviours_)
    behaviours.push_back(behaviour.get());
  {
    CallbackScope scope(this);
    for (Behaviour* behaviour : behaviours) {
      if (behaviour->awoken_ && !behaviour->destroy_called_) {
        behaviour->destroy_called_ = true;
        behaviour->OnDestroy();
      }
    }
  }
  behaviours_.clear();
  behaviours_by_entity_.clear();

  // Children first, the reverse of creation order.
  for (auto it = entities_.rbegin(); it != entities_.rend(); ++it) {
    DestroyNodeEntity(*it);
  }
  entities_.clear();
  by_path_.clear();
  by_uid_.clear();
  root_entity_ = entt::null;
  has_render_settings_override_ = false;
  SetActiveCamera(default_camera_);
  ui_.Clear();

  std::lock_guard lock(collision_mutex_);
  collisions_.clear();
}

kEntityId MapScene::BuildSubtree(const MapNode& node, kEntityId parent,
                                 const std::string& path,
                                 std::vector<kEntityId>& created) {
  kEntityId entity = CreateNodeEntity(node, parent, path);
  created.push_back(entity);
  for (const auto& child : node.children) {
    const std::string child_path =
        path == "." ? child->name : path + "/" + child->name;
    BuildSubtree(*child, entity, child_path, created);
  }
  return entity;
}

void MapScene::FinishCreated(const std::vector<kEntityId>& created) {
  // Active flags first: inactive objects get no physics bodies in the world
  // and no Awake until they are activated.
  for (kEntityId entity : created) {
    auto info = object_manager_->GetProperty<NodeInfo>(entity);
    if (!info) continue;
    const bool parent_active =
        info->parent == entt::null || IsActiveInHierarchy(info->parent);
    info->active_in_hierarchy = parent_active && info->active;
    if (!info->active_in_hierarchy)
      object_manager_->AddProperty(entity, InactiveTag{});
  }
  if (mode_ != Mode::kPlay) return;
  for (kEntityId entity : created) CreatePhysicsBody(entity);
  for (kEntityId entity : created) {
    if (object_manager_->GetProperty<Animator>(entity)) SetupAnimator(entity);
  }
  AwakeBehaviours();
}

kEntityId MapScene::CreateNodeEntity(const MapNode& node, kEntityId parent,
                                     const std::string& path) {
  auto& registry = TypeRegistry::Instance();
  kEntityId entity = object_manager_->NewObject();
  // The map node's uid is the entity's stable id, so it survives reloading the
  // map and can be used for replication or save games. A cloned prefab node
  // keeps the uid of its source, which is not unique across instances, so
  // those entities keep the counter id NewObject assigned.
  if (!cloning_runtime_node_ && node.uid != 0) {
    if (!object_manager_->SetGuid(entity, node.uid)) {
      PDebug::warn(
          "entity {}: map uid {} is already used by another live entity; "
          "keeping its temporary guid",
          path, node.uid);
    }
  }
  {
    NodeInfo info;
    info.name = path == "." ? node.name : path.substr(path.rfind('/') + 1);
    info.path = path;
    info.parent = parent;
    info.uid = node.uid;
    info.tag = node.tag;
    info.layer = node.layer;
    info.active = node.active;
    object_manager_->AddProperty(entity, std::move(info));
  }

  if (parent != entt::null && GetRegistry().valid(parent)) {
    if (auto p_info = object_manager_->GetProperty<NodeInfo>(parent)) {
      p_info->children.push_back(entity);
    }
  }

  // Transform comes first so every other component can rely on it.
  TransformComponent transform_data;
  if (auto data = node.FindComponent("Transform")) {
    transform_data =
        ReadFields<TransformComponent>(data->properties, path + ".Transform");
  }

  glm::vec3 world_pos = transform_data.position;
  glm::quat world_rot = Transform::EulerToQuat(transform_data.rotation);
  glm::vec3 world_scale = transform_data.scale;

  if (parent != entt::null && GetRegistry().valid(parent)) {
    if (auto p_trans = object_manager_->GetProperty<Transform>(parent)) {
      const glm::vec3 p_pos = p_trans->GetPosition();
      const glm::quat p_rot = p_trans->GetRotationQuat();
      const glm::vec3 p_scale = p_trans->GetScale();
      world_pos = p_pos + p_rot * (p_scale * transform_data.position);
      world_rot = p_rot * world_rot;
      world_scale = p_scale * world_scale;
    }
  }

  Transform transform(world_pos);
  transform.SetRotate(Transform::QuatToEuler(world_rot));
  transform.SetScale(world_scale);
  transform.SetLocalPosition(transform_data.position);
  transform.SetLocalRotate(transform_data.rotation);
  transform.SetLocalScale(transform_data.scale);
  transform.SnapInterpolation();
  transform.ClearTransformations();

  transform.SetOnWorldChanged(
      [this, entity] { OnWorldTransformChanged(entity); });
  transform.SetOnLocalChanged(
      [this, entity] { OnLocalTransformChanged(entity); });
  object_manager_->AddProperty(entity, transform);

  entities_.push_back(entity);
  by_path_[path] = entity;
  by_uid_[node.uid] = entity;

  for (const auto& component : node.components) {
    if (component.type == "Transform") continue;
    const ComponentInfo* info = registry.FindComponent(component.type);
    if (!info) {
      if (mode_ == Mode::kPlay) {
        PDebug::warn("{}: unknown component \"{}\"", path, component.type);
      }
      continue;
    }
    // Scripts only run in the game, never inside the editor.
    if (info->is_script && mode_ == Mode::kEdit) continue;
    if (!info->attach) {
      PDebug::warn("{}: script \"{}\" is not compiled into this executable",
                   path, component.type);
      continue;
    }
    const size_t before = behaviours_.size();
    info->attach(*this, entity, component.properties);
    // Unity's MonoBehaviour.enabled checkbox.
    if (info->is_script && behaviours_.size() > before &&
        !component.properties.GetBool("enabled", true)) {
      behaviours_.back()->enabled_ = false;
    }
  }
  return entity;
}

void MapScene::DestroyNodeEntity(kEntityId entity) {
  physics_engine_->RemoveBodyNow(entity);
  object_manager_->DestroyObject(entity);
}

namespace {

// Scales an unscaled collider shape by a node's world scale.
ColliderShape ScaleShape(const ColliderShape& shape, glm::vec3 scale) {
  ColliderShape scaled = shape;
  scale = glm::abs(scale);
  const float radial = std::max(scale.x, scale.z);
  scaled.center = shape.center * scale;
  switch (shape.kind) {
    case ColliderShape::Kind::kBox:
      scaled.size = shape.size * scale;
      break;
    case ColliderShape::Kind::kSphere:
      scaled.radius = shape.radius * std::max({scale.x, scale.y, scale.z});
      break;
    case ColliderShape::Kind::kCapsule:
    case ColliderShape::Kind::kCylinder:
      scaled.radius = shape.radius * radial;
      scaled.height = shape.height * scale.y;
      break;
    case ColliderShape::Kind::kMesh:
    case ColliderShape::Kind::kConvexHull:
      for (auto& v : scaled.vertices) v *= scale;
      break;
  }
  return scaled;
}

}  // namespace

void MapScene::CreatePhysicsBody(kEntityId entity) {
  if (mode_ != Mode::kPlay) return;
  physics_engine_->RemoveBodyNow(entity);
  auto info = object_manager_->GetProperty<NodeInfo>(entity);
  auto transform = object_manager_->GetProperty<Transform>(entity);
  if (!info || !transform) return;
  const int layer = info->layer;

  if (auto controller =
          object_manager_->GetProperty<CharacterController>(entity)) {
    CharacterDesc desc;
    const glm::vec3 scale = glm::abs(transform->GetScale());
    desc.height = controller->height * scale.y;
    desc.radius = controller->radius * std::max(scale.x, scale.z);
    desc.center = controller->center * scale;
    desc.slope_limit = controller->slope_limit;
    desc.step_offset = controller->step_offset;
    desc.skin_width = controller->skin_width;
    desc.min_move_distance = controller->min_move_distance;
    desc.collide_with_characters = controller->collide_with_characters;
    physics_engine_->CreateCharacter(entity, desc, layer);
    controller->physics_ = physics_engine_.get();
    controller->physics_alive_ = physics_engine_->GetAliveToken();
    controller->entity_ = entity;
  }

  auto colliders = object_manager_->GetProperty<ColliderSet>(entity);
  if (colliders && !colliders->shapes.empty()) {
    auto rigidbody = object_manager_->GetProperty<Rigidbody>(entity);
    // Colliders under a moving Rigidbody belong to it in Unity; here they
    // ride along through the hierarchy without a body of their own.
    if (!rigidbody) {
      for (kEntityId p = info->parent;
           p != entt::null && GetRegistry().valid(p);) {
        auto parent_body = object_manager_->GetProperty<Rigidbody>(p);
        if (parent_body && parent_body->motion_type != MotionType::kStatic)
          return;
        auto parent_info = object_manager_->GetProperty<NodeInfo>(p);
        p = parent_info ? parent_info->parent : entt::null;
      }
    }
    BodyDesc desc;
    if (rigidbody) {
      switch (rigidbody->motion_type) {
        case MotionType::kStatic:
          desc.motion = BodyDesc::Motion::kStatic;
          break;
        case MotionType::kKinematic:
          desc.motion = BodyDesc::Motion::kKinematic;
          break;
        case MotionType::kDynamic:
          desc.motion = BodyDesc::Motion::kDynamic;
          break;
      }
      desc.allowed_dofs = rigidbody->ComputeAllowedDOFs();
      if (desc.allowed_dofs == 0) desc.motion = BodyDesc::Motion::kStatic;
      desc.mass = rigidbody->mass;
      desc.linear_cast =
          rigidbody->motion_quality == MotionQuality::kLinearCast;
      desc.gravity_factor =
          rigidbody->use_gravity ? rigidbody->gravity_factor : 0.0f;
      desc.linear_damping = rigidbody->linear_damping;
      desc.angular_damping = rigidbody->angular_damping;
      desc.allow_sleeping = rigidbody->allow_sleeping;
    }
    std::vector<ColliderShape> shapes;
    shapes.reserve(colliders->shapes.size());
    for (const auto& shape : colliders->shapes) {
      shapes.push_back(ScaleShape(shape, transform->GetScale()));
    }
    physics_engine_->CreateBody(entity, shapes, desc, layer);
  } else if (auto plane = object_manager_->GetProperty<PlaneCollider>(entity)) {
    // Infinite planes have no Jolt shape that can be compounded.
    const auto material =
        assets_->LoadAs<PhysicsMaterialAsset>(plane->material.path);
    const bool is_trigger = plane->is_trigger;
    glm::vec3 normal = plane->normal;
    if (glm::length(normal) < 1e-6f) normal = glm::vec3(0, 1, 0);
    physics_engine_->CreatePlane(
        entity, glm::normalize(normal),
        [material, is_trigger](JPH::BodyCreationSettings& settings) {
          settings.mFriction = material.friction;
          settings.mRestitution = material.restitution;
          settings.mIsSensor = is_trigger;
        });
    physics_engine_->SetLayer(entity, layer);
  }
  if (!info->active_in_hierarchy)
    physics_engine_->SetBodyEnabled(entity, false);
}

void MapScene::DispatchCollisions() {
  std::vector<PendingCollision> pending;
  {
    std::lock_guard lock(collision_mutex_);
    pending.swap(collisions_);
  }
  auto& registry = GetRegistry();
  for (const auto& collision : pending) {
    if (!registry.valid(collision.self) || !registry.valid(collision.other))
      continue;
    auto it = behaviours_by_entity_.find(collision.self);
    if (it == behaviours_by_entity_.end()) continue;
    GameObject other(this, collision.other);
    // Copy: a handler may add behaviours, which can reallocate the list.
    auto behaviours = it->second;
    for (Behaviour* behaviour : behaviours) {
      if (!behaviour->awoken_ || !behaviour->IsActiveAndEnabled()) continue;
      switch (collision.event) {
        case CollisionEvent::kEnter:
          behaviour->OnCollisionEnter(other);
          break;
        case CollisionEvent::kStay:
          behaviour->OnCollisionStay(other);
          break;
        case CollisionEvent::kLeave:
          behaviour->OnCollisionLeave(other);
          break;
        case CollisionEvent::kTriggerEnter:
          behaviour->OnTriggerEnter(other);
          break;
        case CollisionEvent::kTriggerStay:
          behaviour->OnTriggerStay(other);
          break;
        case CollisionEvent::kTriggerExit:
          behaviour->OnTriggerExit(other);
          break;
      }
      // A handler may have destroyed the other object already; it stays
      // valid until DestroyPending, as in Unity.
    }
  }
}

void MapScene::AwakeBehaviours() {
  // A map instantiated before the scene starts is awoken by OnStart, once the
  // application has a window and input (Unity's Awake runs on scene load).
  if (mode_ != Mode::kPlay || !running_) return;
  CallbackScope callback_scope(this);
  // Awake/OnEnable may add more behaviours; index so the loop sees them.
  for (size_t i = 0; i < behaviours_.size(); i++) {
    Behaviour* behaviour = behaviours_[i].get();
    if (behaviour->awoken_ || !IsActiveInHierarchy(behaviour->entity_))
      continue;
    behaviour->awoken_ = true;
    auto binder = Reflector::Events([this](Event& event) { event.Bind(this); });
    behaviour->Reflect(binder);
    behaviour->ReflectData(binder);
    behaviour->Awake();
    if (behaviour->enabled_ && !behaviour->enable_called_ &&
        IsActiveInHierarchy(behaviour->entity_)) {
      behaviour->enable_called_ = true;
      behaviour->OnEnable();
    }
  }
}

void MapScene::OnBehaviourEnabledChanged(Behaviour& behaviour) {
  if (!behaviour.awoken_) return;
  const bool should_be_enabled =
      behaviour.enabled_ && IsActiveInHierarchy(behaviour.entity_);
  if (should_be_enabled && !behaviour.enable_called_) {
    behaviour.enable_called_ = true;
    behaviour.OnEnable();
  } else if (!should_be_enabled && behaviour.enable_called_) {
    behaviour.enable_called_ = false;
    behaviour.OnDisable();
  }
}

void MapScene::StartPendingBehaviours() {
  CallbackScope callback_scope(this);
  // OnStart may create more behaviours; index so the loop picks them up.
  for (size_t i = 0; i < behaviours_.size(); i++) {
    Behaviour* behaviour = behaviours_[i].get();
    if (behaviour->started_ || !behaviour->awoken_) continue;
    if (!behaviour->IsActiveAndEnabled()) continue;
    behaviour->started_ = true;
    behaviour->OnStart();
  }
}

void MapScene::PlayAudioOnAwake() {
  // Sources set to play on awake start with the scene.
  auto sources = GetRegistry().view<AudioSource>();
  for (auto [entity, source] : sources.each()) {
    if (source.play_on_awake && source.enabled && IsActiveInHierarchy(entity))
      source.Play();
  }
}

void MapScene::OnStart() {
  CallbackScope callback_scope(this);
  running_ = true;
  PlayAudioOnAwake();
  AwakeBehaviours();
  StartPendingBehaviours();
  StartSystems();
  SyncRendererComponents(*this);
  // A map may already be loaded when the application starts the scene.
  if (root_entity_ != entt::null) NotifyMapLoaded();
}

void MapScene::LoadPendingMap() {
  const std::string path = std::move(pending_map_);
  pending_map_.clear();
  if (!project_) return;
  Map map;
  std::string error;
  if (!map.Load(project_->Resolve(path), &error, prefabs_.Loader())) {
    PDebug::warn("Could not load map {}: {}", path, error);
    return;
  }
  BeginInstantiate(std::move(map), true, path);
}

void MapScene::OnFrame(double delta_t) {
  const double seconds = delta_t / 1000.0;
  if (mode_ == Mode::kPlay && deferred_map_) {
    // A behaviour asked for a new map during the last frame's callbacks.
    Map map = std::move(*deferred_map_);
    deferred_map_.reset();
    if (deferred_async_) {
      BeginInstantiate(std::move(map), deferred_fresh_);
    } else {
      // A plain Instantiate stays synchronous, so a behaviour that asks for
      // the same map every frame cannot keep restarting a model preload.
      Instantiate(map);
    }
  }
  if (mode_ == Mode::kPlay) FinishLoadingMap();
  if (mode_ == Mode::kPlay && !pending_map_.empty()) LoadPendingMap();
  // Flush queued hot-reload events at a safe frame boundary before callbacks.
  if (hot_reload_) hot_reload_->FlushPending();
  CallbackScope callback_scope(this);
  Profiler::SetLoading(!pending_map_.empty() || loading_map_.has_value());
  if (mode_ == Mode::kPlay) {
    Time::BeginFrame(seconds);
    if (input_actions_ && input_manager_)
      input_actions_->Update(*input_manager_);
    StartPendingBehaviours();
  }
  const bool ui = mode_ == Mode::kPlay && !ui_.empty();
  // UI callbacks (clicked, value changes) run before the scripts' OnFrame...
  if (ui && input_manager_) ui_.ProcessInput(*input_manager_);
  const float dt =
      mode_ == Mode::kPlay ? Time::GetDeltaTime() : static_cast<float>(seconds);
  const bool systems = mode_ == Mode::kPlay && systems_started_;
  if (systems) {
    for (size_t i = 0; systems_started_ && i < systems_.size(); ++i)
      systems_[i]->OnPreFrame(*this, dt);
  }
  for (size_t i = 0; i < behaviours_.size(); i++) {
    Behaviour* behaviour = behaviours_[i].get();
    if (behaviour->started_ && behaviour->IsActiveAndEnabled())
      behaviour->OnFrame(dt);
  }
  if (systems) {
    for (size_t i = 0; systems_started_ && i < systems_.size(); ++i)
      systems_[i]->OnFrame(*this, dt);
  }
  for (size_t i = 0; i < behaviours_.size(); i++) {
    Behaviour* behaviour = behaviours_[i].get();
    if (behaviour->started_ && behaviour->IsActiveAndEnabled()) {
      behaviour->OnLateFrame(dt);
    }
  }
  DestroyPending();
  if (mode_ == Mode::kPlay) {
    UpdateFrameSystems(dt);
    // Systems' late frame runs after the engine's own frame systems (animation,
    // audio), so a renderer system sees the final pose for this frame.
    for (size_t i = 0; systems_started_ && i < systems_.size(); ++i)
      systems_[i]->OnLateFrame(*this, dt);
  }
  SyncRendererComponents(*this);
  // Lights may have moved.
  GatherPointLights();
  // ...and bindings pick up what the scripts changed before drawing.
  if (ui) {
    const float dpi = input_manager_ ? input_manager_->GetContentScale() : 1.0f;
    ui_.Update(seconds, glm::vec2(GetWidth(), GetHeight()), dpi);
  }
}

void MapScene::OnTick(double delta_t) {
  if (mode_ != Mode::kPlay) return;
  CallbackScope callback_scope(this);
  Time::BeginTick();
  StartPendingBehaviours();
  // Pre-tick systems run before collision callbacks, which may change the
  // time scale, so they read the tick delta at their own point in the tick.
  const float pre_tick_dt = Time::GetDeltaTime();
  if (systems_started_) {
    for (size_t i = 0; systems_started_ && i < systems_.size(); ++i) {
      if (systems_[i]->GetPhase() == System::Phase::kPreTick) {
        systems_[i]->OnTick(*this, pre_tick_dt);
      }
    }
  }
  DispatchCollisions();
  const float dt = Time::GetDeltaTime();
  for (size_t i = 0; i < behaviours_.size(); i++) {
    Behaviour* behaviour = behaviours_[i].get();
    if (behaviour->started_ && behaviour->IsActiveAndEnabled())
      behaviour->OnTick(dt);
  }
  if (systems_started_) {
    for (size_t i = 0; systems_started_ && i < systems_.size(); ++i) {
      if (systems_[i]->GetPhase() == System::Phase::kTick) {
        systems_[i]->OnTick(*this, dt);
      }
    }
  }
  if (systems_started_) {
    for (size_t i = 0; systems_started_ && i < systems_.size(); ++i) {
      if (systems_[i]->GetPhase() == System::Phase::kPostTick) {
        systems_[i]->OnTick(*this, dt);
      }
    }
  }
  DestroyPending();
  Time::EndTick();
}

void MapScene::OnDestroy() {
  if (running_callbacks_ > 0) {
    // A system or behaviour callback asked to destroy the scene it is running
    // in. Tearing systems down under that loop would free the object whose
    // callback is executing.
    PDebug::error("MapScene::OnDestroy was called from a callback; ignored");
    return;
  }
  CallbackScope callback_scope(this);
  // OnDestroy may instantiate a prefab, which appends to behaviours_.
  std::vector<Behaviour*> behaviours;
  behaviours.reserve(behaviours_.size());
  for (const auto& behaviour : behaviours_)
    behaviours.push_back(behaviour.get());
  for (Behaviour* behaviour : behaviours) {
    if (behaviour->awoken_ && !behaviour->destroy_called_) {
      behaviour->destroy_called_ = true;
      behaviour->OnDestroy();
    }
  }
  behaviours_.clear();
  behaviours_by_entity_.clear();
  StopSystems();
  running_ = false;
}

void MapScene::StartSystems() {
  if (systems_started_ || mode_ != Mode::kPlay) return;
  systems_started_ = true;
  for (const SystemInfo& info : SystemRegistry::Instance().Systems()) {
    if (!info.create) continue;
    std::unique_ptr<System> system = info.create();
    if (!system) continue;
    system->OnRegister(*this);
    // OnRegister may have triggered a teardown; do not add to a dead list.
    if (!systems_started_) return;
    systems_.push_back(std::move(system));
  }
}

void MapScene::StopSystems() {
  if (!systems_started_) return;
  // Clear the flag first so a nested StopSystems is a no-op, and move the list
  // out so a callback cannot invalidate the loop (or the caller's snapshot).
  systems_started_ = false;
  std::vector<std::unique_ptr<System>> systems = std::move(systems_);
  // Reverse registration order, so a system that depends on another is torn
  // down first.
  for (auto it = systems.rbegin(); it != systems.rend(); ++it) {
    (*it)->OnShutdown(*this);
  }
}

void MapScene::NotifyMapLoaded() {
  if (!systems_started_) return;
  CallbackScope callback_scope(this);
  for (size_t i = 0; systems_started_ && i < systems_.size(); ++i)
    systems_[i]->OnMapLoaded(*this);
}

void MapScene::NotifyMapUnloading() {
  if (!systems_started_) return;
  CallbackScope callback_scope(this);
  for (size_t i = 0; systems_started_ && i < systems_.size(); ++i)
    systems_[i]->OnMapUnloading(*this);
}

void MapScene::SimulatePhysics(int steps) {
  GameScene::SimulatePhysics(steps);
  if (mode_ != Mode::kPlay || !systems_started_) return;
  // Post-physics runs outside OnTick, so it needs its own callback scope:
  // ClearMap/SetProject/Instantiate must defer here too.
  CallbackScope callback_scope(this);
  // The tick has ended, so GetDeltaTime is the frame delta again; a
  // post-physics system wants the fixed tick delta the behaviours saw.
  const float dt = Time::GetFixedDeltaTime() * Time::GetTimeScale();
  for (size_t i = 0; systems_started_ && i < systems_.size(); ++i) {
    if (systems_[i]->GetPhase() == System::Phase::kPostPhysics) {
      systems_[i]->OnTick(*this, dt);
    }
  }
  DestroyPending();
}

void MapScene::SetupAnimator(kEntityId entity) {
  auto animator = object_manager_->GetProperty<Animator>(entity);
  if (!animator || !animator->controller.IsSet() || !project_) return;

  // The controller (loaded once per file).
  std::shared_ptr<const AnimatorController> controller;
  if (auto it = controllers_.find(animator->controller.path);
      it != controllers_.end()) {
    controller = it->second;
  } else {
    std::string error;
    controller = AnimatorController::Load(
        project_->Resolve(animator->controller.path).string(), &error);
    if (!controller)
      PDebug::error("Could not load animator controller: {}", error);
    controllers_.emplace(animator->controller.path, controller);
  }
  if (!controller) return;

  // The model it animates: the target, or the nearest model below.
  kEntityId target = entt::null;
  if (animator->target.IsSet()) {
    target = Find(animator->target.path).GetEntity();
  } else {
    std::vector<kEntityId> queue = {entity};
    std::unordered_set<kEntityId> visited;
    visited.insert(entity);
    for (size_t i = 0; i < queue.size() && target == entt::null; i++) {
      auto mesh = object_manager_->GetProperty<RenderMesh>(queue[i]);
      if (mesh && mesh->model && !mesh->model->Clips().empty()) {
        target = queue[i];
        break;
      }
      if (auto info = object_manager_->GetProperty<NodeInfo>(queue[i])) {
        for (kEntityId child : info->children) {
          if (GetRegistry().valid(child) && visited.insert(child).second) {
            queue.push_back(child);
          }
        }
      }
    }
  }
  auto mesh = target != entt::null
                  ? object_manager_->GetProperty<RenderMesh>(target)
                  : nullptr;
  if (!mesh || !mesh->model) {
    PDebug::warn("{}: Animator has no model to animate",
                 GetGameObject(entity).GetPath());
    return;
  }
  animator->runtime_ =
      std::make_shared<AnimatorRuntime>(controller, mesh->model);
  mesh->pose_entity = entity;
  ModelPose pose;
  object_manager_->AddProperty(entity, std::move(pose));
}

void MapScene::UpdateFrameSystems(float dt) {
  auto animators = GetRegistry().view<Animator, ModelPose>();
  for (auto [entity, animator, pose] : animators.each()) {
    if (!animator.runtime_ || !animator.enabled || !IsActiveInHierarchy(entity))
      continue;
    animator.runtime_->SetHoldRoot(!animator.apply_root_motion);
    animator.runtime_->Update(dt * animator.speed, pose.locals);
    animator.runtime_->GetModel().ComputeGlobals(pose.locals, pose.globals);
    pose.valid = true;
  }

  // Bone attachments follow the posed skeleton after the animators ran.
  auto attachments = GetRegistry().view<BoneAttachment, Transform>();
  for (auto [entity, attachment, transform] : attachments.each()) {
    if (!IsActiveInHierarchy(entity)) continue;
    kEntityId animator_entity = entt::null;
    if (attachment.animator.IsSet()) {
      animator_entity = Find(attachment.animator.path).GetEntity();
    } else if (auto info = GetRegistry().try_get<NodeInfo>(entity)) {
      size_t steps = 0;
      const size_t max_steps = GetRegistry().size();
      for (kEntityId p = info->parent;
           p != entt::null && GetRegistry().valid(p) && ++steps <= max_steps;) {
        if (GetRegistry().try_get<ModelPose>(p)) {
          animator_entity = p;
          break;
        }
        const auto* p_info = GetRegistry().try_get<NodeInfo>(p);
        p = p_info ? p_info->parent : entt::null;
      }
    }
    if (animator_entity == entt::null) continue;
    const auto* pose = GetRegistry().try_get<ModelPose>(animator_entity);
    const Model* model_ptr = nullptr;
    if (const auto* animator = GetRegistry().try_get<Animator>(animator_entity);
        animator && animator->runtime_) {
      model_ptr = &animator->runtime_->GetModel();
    } else if (const auto* mesh =
                   GetRegistry().try_get<RenderMesh>(animator_entity);
               mesh && mesh->model) {
      model_ptr = mesh->model.get();
    }
    if (!pose || !pose->valid || !model_ptr) continue;
    const Model& model = *model_ptr;
    const int bone = model.FindNode(attachment.bone);
    if (bone < 0 || static_cast<size_t>(bone) >= pose->globals.size()) {
      continue;
    }
    const auto* target_transform =
        GetRegistry().try_get<Transform>(animator_entity);
    if (!target_transform) continue;

    const glm::mat4 target_world =
        glm::translate(glm::mat4(1.0f), target_transform->GetPosition()) *
        glm::mat4_cast(target_transform->GetRotationQuat()) *
        glm::scale(glm::mat4(1.0f), target_transform->GetScale());
    const glm::mat4 offset =
        glm::translate(glm::mat4(1.0f), attachment.position) *
        glm::mat4_cast(Transform::EulerToQuat(attachment.rotation)) *
        glm::scale(glm::mat4(1.0f), attachment.scale);
    const glm::mat4 world = target_world * pose->globals[bone] * offset;

    const glm::vec3 world_scale(glm::length(glm::vec3(world[0])),
                                glm::length(glm::vec3(world[1])),
                                glm::length(glm::vec3(world[2])));
    glm::mat3 rotation_matrix(world);
    if (world_scale.x > 1e-6f) rotation_matrix[0] /= world_scale.x;
    if (world_scale.y > 1e-6f) rotation_matrix[1] /= world_scale.y;
    if (world_scale.z > 1e-6f) rotation_matrix[2] /= world_scale.z;
    transform.SetPosition(glm::vec3(world[3]));
    transform.SetRotate(
        Transform::QuatToEuler(glm::quat_cast(rotation_matrix)));
    transform.SetScale(world_scale);
  }

  if (AudioSystem* audio = GetAudio()) {
    const float inv_dt = dt > 1e-5f ? (1.0f / dt) : 0.0f;
    float doppler_scale = 1.0f;
    // The listener follows the first enabled AudioListener.
    for (kEntityId entity : entities_) {
      auto listener = object_manager_->GetProperty<AudioListener>(entity);
      if (!listener || !listener->enabled || !IsActiveInHierarchy(entity))
        continue;
      auto transform = object_manager_->GetProperty<Transform>(entity);
      if (!transform) continue;
      const glm::vec3 pos = transform->GetPosition();
      const glm::quat rotation = transform->GetRotationQuat();
      const glm::vec3 vel =
          has_last_listener_pos_
              ? (pos - last_listener_pos_) * inv_dt * listener->doppler_scale
              : glm::vec3(0.0f);
      last_listener_pos_ = pos;
      has_last_listener_pos_ = true;
      doppler_scale = listener->doppler_scale;
      audio->SetMasterVolume(listener->volume);
      audio->SetPaused(listener->paused);
      audio->SetListener(pos, rotation * glm::vec3(0, 0, -1),
                         rotation * glm::vec3(0, 1, 0), vel);
      break;
    }
    auto view = GetRegistry().view<AudioSource, Transform>();
    for (auto [entity, source, transform] : view.each()) {
      if (source.spatial_blend > 0.001f) {
        const glm::vec3 pos = transform.GetPosition();
        const glm::quat rot = transform.GetRotationQuat();
        const glm::vec3 vel =
            source.has_last_pos_
                ? (pos - source.last_world_pos_) * inv_dt * doppler_scale
                : glm::vec3(0.0f);
        source.last_world_pos_ = pos;
        source.has_last_pos_ = true;
        audio->SetPosition(source.source_, pos);
        audio->SetDirection(source.source_, rot * glm::vec3(0, 0, -1));
        audio->SetVelocity(source.source_, vel);
      }
    }
    audio->Update(dt);
  }
}

RenderSettings MapScene::GetRenderSettings() const {
  RenderSettings settings;
  if (!project_) return settings;
  const mtext::Section* render = project_->GetDocument().Find("render");
  std::string profile_path;
  if (render) {
    const auto& p = render->properties;
    settings.post_processing = p.GetBool("post_processing", false);
    settings.ssao_intensity = static_cast<float>(
        p.GetFloat("ssao_intensity", settings.ssao_intensity));
    settings.ssao_radius =
        static_cast<float>(p.GetFloat("ssao_radius", settings.ssao_radius));
    settings.ssao_samples =
        static_cast<int>(p.GetInt("ssao_samples", settings.ssao_samples));
    settings.ao_bent_normals = project_->GetRenderAoBentNormals();
    settings.contact_shadows = project_->GetRenderContactShadows();
    settings.ssct_enabled = project_->GetRenderSsct();
    settings.ssct_intensity = static_cast<float>(
        p.GetFloat("ssct_intensity", settings.ssct_intensity));
    settings.high_quality_ao = project_->GetRenderHighQualityAo();
    settings.gi_enabled = project_->GetRenderGiEnabled();
    settings.gi_auto_bake = p.GetBool("gi_auto_bake", settings.gi_auto_bake);
    settings.gi_follow_lights =
        p.GetBool("gi_follow_lights", settings.gi_follow_lights);
    settings.gi_intensity =
        static_cast<float>(p.GetFloat("gi_intensity", settings.gi_intensity));
    settings.gi_sky_occlusion = static_cast<float>(
        p.GetFloat("gi_sky_occlusion", settings.gi_sky_occlusion));
    settings.procedural_sky = project_->GetRenderProceduralSky();
    settings.skybox_rotation = static_cast<float>(
        p.GetFloat("skybox_rotation", settings.skybox_rotation));
    settings.fog_enabled = p.GetBool("fog_enabled", settings.fog_enabled);
    settings.fog_distance =
        static_cast<float>(p.GetFloat("fog_distance", settings.fog_distance));
    settings.fog_density =
        static_cast<float>(p.GetFloat("fog_density", settings.fog_density));
    settings.fog_height =
        static_cast<float>(p.GetFloat("fog_height", settings.fog_height));
    settings.fog_height_falloff = static_cast<float>(
        p.GetFloat("fog_height_falloff", settings.fog_height_falloff));
    settings.fog_color_from_ibl =
        p.GetBool("fog_color_from_ibl", settings.fog_color_from_ibl);
    settings.fog_in_scattering_start = static_cast<float>(p.GetFloat(
        "fog_in_scattering_start", settings.fog_in_scattering_start));
    settings.fog_in_scattering_size = static_cast<float>(
        p.GetFloat("fog_in_scattering_size", settings.fog_in_scattering_size));
    if (auto color = p.Get("fog_color")) {
      if (auto c = color->Get<mtext::Color>()) settings.fog_color = c->rgba;
    }
    // Rendering options the project owns (the editor's Project Settings).
    settings.pipeline = project_->GetRenderPipeline() == "forward_plus"
                            ? RenderPipelineType::kForwardPlus
                            : RenderPipelineType::kDeferred;
    settings.volumetric_fog =
        p.GetBool("volumetric_fog", settings.volumetric_fog);
    settings.gpu_occlusion_culling =
        p.GetBool("gpu_occlusion_culling", settings.gpu_occlusion_culling);
    const std::string aa = project_->GetRenderAntiAliasing();
    settings.anti_aliasing = aa == "none" ? RenderSettings::AntiAliasing::kNone
                             : aa == "fxaa"
                                 ? RenderSettings::AntiAliasing::kFxaa
                                 : RenderSettings::AntiAliasing::kTaa;
    settings.fsr = project_->GetRenderFsr();
    settings.fsr_quality = project_->GetRenderFsrQuality() == "high"
                               ? RenderSettings::FsrQuality::kHigh
                               : RenderSettings::FsrQuality::kUltra;
    settings.render_scale = project_->GetRenderScale();
    settings.fsr_sharpness = project_->GetRenderFsrSharpness();
    settings.screen_space_reflections = p.GetBool(
        "screen_space_reflections", settings.screen_space_reflections);
    settings.reflection_distance = static_cast<float>(
        p.GetFloat("reflection_distance", settings.reflection_distance));
    settings.reflection_thickness = static_cast<float>(
        p.GetFloat("reflection_thickness", settings.reflection_thickness));
    settings.soft_shadows = p.GetBool("soft_shadows", settings.soft_shadows);
    settings.outline_layers =
        static_cast<uint32_t>(p.GetInt("outline_layers", 0));
    settings.outline_width =
        static_cast<float>(p.GetFloat("outline_width", 3.0));
    if (auto color = p.Get("outline_color")) {
      if (auto c = color->Get<mtext::Color>()) settings.outline_color = c->rgba;
    }
    if (auto profile = p.Get("profile")) {
      if (auto res = profile->Get<mtext::Resource>()) profile_path = res->path;
      if (auto text = profile->ToString()) profile_path = *text;
    }
  }
  // A global volume in the map overrides the project's default profile.
  for (kEntityId entity : entities_) {
    auto volume = object_manager_->GetProperty<PostProcessVolume>(entity);
    if (!volume || volume->weight < 0.5f || !IsActiveInHierarchy(entity))
      continue;
    if (volume->profile.IsSet()) profile_path = volume->profile.path;
    settings.post_processing = true;
    break;
  }
  if (!profile_path.empty()) {
    settings.post_processing = true;
    const auto profile = assets_->LoadAs<PostProcessProfile>(profile_path);
    settings.tonemap = static_cast<int>(profile.tonemap);
    settings.exposure = profile.exposure;
    settings.color_contrast = profile.color_contrast;
    settings.color_saturation = profile.color_saturation;
    settings.color_temperature = profile.color_temperature;
    settings.bloom_intensity = profile.bloom_intensity;
    settings.bloom_threshold = profile.bloom_threshold;
    settings.bloom_highlight = profile.bloom_highlight;
    settings.bloom_scatter = profile.bloom_scatter;
    settings.auto_exposure = profile.auto_exposure;
    settings.auto_exposure_strength = profile.auto_exposure_strength;
    settings.auto_exposure_min_ev = profile.auto_exposure_min_ev;
    settings.auto_exposure_max_ev = profile.auto_exposure_max_ev;
    settings.auto_exposure_speed_up = profile.auto_exposure_speed_up;
    settings.auto_exposure_speed_down = profile.auto_exposure_speed_down;
    settings.vignette_intensity = profile.vignette_intensity;
    settings.vignette_smoothness = profile.vignette_smoothness;
    settings.vignette_center = profile.vignette_center;
    settings.color_shadows = profile.color_shadows;
    settings.color_midtones = profile.color_midtones;
    settings.color_highlights = profile.color_highlights;
    settings.color_lut_path =
        profile.color_lut.IsSet()
            ? project_->Resolve(profile.color_lut.path).string()
            : std::string{};
    settings.color_lut_strength = profile.color_lut_strength;
    settings.chromatic_aberration = profile.chromatic_aberration;
    settings.film_grain = profile.film_grain;
    settings.lens_flare = profile.lens_flare;
    settings.motion_blur = profile.motion_blur;
    settings.depth_of_field = profile.depth_of_field;
    settings.focus_distance = profile.focus_distance;
    settings.aperture = profile.aperture;
    settings.ssao_intensity = profile.ambient_occlusion;
    settings.ssao_radius = profile.ao_radius;
    // Project-level opt-in switches enable features even when an older
    // PostProcessProfile leaves them at their false defaults; GI acts as an
    // opt-out master gate.
    settings.ao_bent_normals =
        settings.ao_bent_normals || profile.ao_bent_normals;
    settings.contact_shadows =
        settings.contact_shadows || profile.contact_shadows;
    settings.ssct_enabled = settings.ssct_enabled || profile.ssct_enabled;
    settings.ssct_intensity = profile.ssct_intensity;
    settings.high_quality_ao =
        settings.high_quality_ao || profile.high_quality_ao;
    settings.gi_enabled = settings.gi_enabled && profile.gi_enabled;
    settings.fog_max_opacity = profile.fog_max_opacity;
    settings.gi_intensity = profile.gi_intensity;
    settings.screen_space_gi = profile.screen_space_gi;
    settings.screen_space_gi_intensity =
        std::max(profile.screen_space_gi_intensity, 0.0f);
    settings.gi_sky_occlusion = profile.gi_sky_occlusion;
    settings.procedural_sky = settings.procedural_sky || profile.procedural_sky;
    settings.skybox_rotation = profile.skybox_rotation;
    settings.fog_enabled = profile.fog_enabled;
    settings.fog_distance = profile.fog_distance;
    settings.fog_density = profile.fog_density;
    settings.fog_height = profile.fog_height;
    settings.fog_height_falloff = profile.fog_height_falloff;
    settings.fog_color = profile.fog_color;
    settings.fog_color_from_ibl = profile.fog_color_from_ibl;
    settings.fog_in_scattering_start = profile.fog_in_scattering_start;
    settings.fog_in_scattering_size = profile.fog_in_scattering_size;
    settings.screen_space_reflections = profile.screen_space_reflections;
    settings.reflection_distance = profile.reflection_distance;
    settings.reflection_thickness = profile.reflection_thickness;
    settings.soft_shadows = profile.soft_shadows;
  }
  if (has_render_settings_override_) {
    RenderSettings out = render_settings_override_;
    out.anti_aliasing = settings.anti_aliasing;
    out.fsr = settings.fsr;
    out.fsr_quality = settings.fsr_quality;
    out.render_scale = settings.render_scale;
    out.fsr_sharpness = settings.fsr_sharpness;
    return out;
  }
  return settings;
}

void MapScene::SetRenderSettingsOverride(const RenderSettings& settings) {
  render_settings_override_ = settings;
  has_render_settings_override_ = true;
}

void MapScene::ClearRenderSettingsOverride() {
  has_render_settings_override_ = false;
}

void MapScene::GetRenderTextureSize(std::string_view res_path, int& width,
                                    int& height) {
  width = height = 1024;
  if (res_path.empty()) return;
  const auto asset = assets_->LoadAs<RenderTextureAsset>(res_path);
  width = asset.width;
  height = asset.height;
}

std::vector<RenderCamera> MapScene::GetRenderCameras(float width,
                                                     float height) {
  std::vector<RenderCamera> result;
  if (mode_ != Mode::kPlay) return result;

  struct Candidate {
    kEntityId entity;
    CameraComponent* settings;
  };
  std::vector<Candidate> bases, overlays, textures;
  for (kEntityId entity : entities_) {
    auto settings = object_manager_->GetProperty<CameraComponent>(entity);
    if (!settings || !settings->enabled || !IsActiveInHierarchy(entity))
      continue;
    if (!object_manager_->GetProperty<Camera>(entity) ||
        !object_manager_->GetProperty<Transform>(entity)) {
      continue;
    }
    if (settings->target_texture.IsSet()) {
      textures.push_back({entity, settings});
    } else if (settings->overlay) {
      overlays.push_back({entity, settings});
    } else {
      bases.push_back({entity, settings});
    }
  }
  auto by_depth = [](const Candidate& a, const Candidate& b) {
    return a.settings->depth < b.settings->depth;
  };
  std::stable_sort(bases.begin(), bases.end(), by_depth);
  std::stable_sort(overlays.begin(), overlays.end(), by_depth);
  std::stable_sort(textures.begin(), textures.end(), by_depth);

  // Unity draws every base camera in depth order; the last one covers the
  // screen. Cameras marked current win over others at the same depth.
  const Candidate* main = nullptr;
  for (const auto& candidate : bases) {
    if (!candidate.settings->current) continue;
    if (!main || candidate.settings->depth >= main->settings->depth)
      main = &candidate;
  }
  for (const auto& candidate : bases) {
    if (!main || candidate.settings->depth > main->settings->depth)
      main = &candidate;
  }

  auto make = [&](const Candidate& candidate, float w, float h) {
    RenderCamera camera;
    camera.entity = candidate.entity;
    auto cam = object_manager_->GetProperty<Camera>(candidate.entity);
    auto transform = object_manager_->GetProperty<Transform>(candidate.entity);
    cam->SetFOV(candidate.settings->fov);
    cam->SetClipPlanes(candidate.settings->near_clip,
                       candidate.settings->far_clip);
    camera.view = cam->GetView(*transform);
    camera.projection = cam->GetProjection(w, h);
    camera.position = transform->GetInterpolatedPosition();
    camera.near_clip = candidate.settings->near_clip;
    camera.far_clip = candidate.settings->far_clip;
    camera.culling_mask =
        static_cast<uint32_t>(candidate.settings->culling_mask);
    camera.clear = static_cast<int>(candidate.settings->clear);
    camera.background = candidate.settings->background;
    camera.overlay = candidate.settings->overlay;
    camera.post_processing = candidate.settings->post_processing;
    return camera;
  };

  for (const auto& candidate : textures) {
    int w = 1024, h = 1024;
    GetRenderTextureSize(candidate.settings->target_texture.path, w, h);
    RenderCamera camera =
        make(candidate, static_cast<float>(w), static_cast<float>(h));
    camera.target_texture = candidate.settings->target_texture.path;
    camera.target_width = w;
    camera.target_height = h;
    result.push_back(camera);
  }
  if (main) {
    if (player_camera_ != main->entity) {
      SetActiveCamera(main->entity);
      ApplyEnvironmentFrom(main->entity);
    }
    result.push_back(make(*main, width, height));
    for (const auto& candidate : overlays) {
      if (candidate.settings->base_camera.IsSet()) {
        GameObject base = Find(candidate.settings->base_camera.path);
        if (!base || base.GetEntity() != main->entity) continue;
      }
      result.push_back(make(candidate, width, height));
    }
  }
  return result;
}

// ---------------------------------------------------- Runtime objects ---

std::string MapScene::UniqueChildPath(kEntityId parent,
                                      std::string_view name) const {
  std::string prefix;
  if (parent != entt::null && parent != root_entity_) {
    if (auto info = object_manager_->GetProperty<NodeInfo>(parent)) {
      prefix = info->path + "/";
    }
  }
  const std::string clean = SanitizeNodeName(name);
  std::string candidate = prefix + clean;
  for (int i = 1; by_path_.contains(candidate); i++) {
    candidate = prefix + clean + " (" + std::to_string(i) + ")";
  }
  return candidate;
}

GameObject MapScene::InstantiateNode(const MapNode& node, GameObject parent,
                                     std::string_view name) {
  kEntityId parent_entity =
      parent.IsValid() ? parent.GetEntity() : root_entity_;
  const std::string path =
      UniqueChildPath(parent_entity, name.empty() ? node.name : name);
  // NodePaths inside the copy are relative to its root, as in a prefab.
  auto copy = Map::CloneTree(node);
  Map::RebaseNodePaths(*copy, path);
  std::vector<kEntityId> created;
  kEntityId entity = entt::null;
  {
    CloningScope cloning(cloning_runtime_node_);
    entity = BuildSubtree(*copy, parent_entity, path, created);
  }
  FinishCreated(created);
  return {this, entity};
}

GameObject MapScene::InstantiatePrefab(std::string_view res_path,
                                       glm::vec3 position, glm::quat rotation,
                                       GameObject parent, bool world_space) {
  const Map* prefab = GetPrefab(res_path);
  if (!prefab) return {};
  const MapNode& root = *prefab->GetRoot();
  kEntityId parent_entity =
      parent.IsValid() ? parent.GetEntity() : root_entity_;
  const std::string path =
      UniqueChildPath(parent_entity, root.name + "(Clone)");
  auto copy = Map::CloneTree(root);
  Map::RebaseNodePaths(*copy, path);
  // Place the root before bodies and scripts see it.
  if (auto* transform = copy->FindComponent("Transform")) {
    if (!world_space) {
      transform->properties.Set("position", position);
      transform->properties.Set("rotation", Transform::QuatToEuler(rotation));
    }
  }
  std::vector<kEntityId> created;
  kEntityId entity = entt::null;
  {
    CloningScope cloning(cloning_runtime_node_);
    entity = BuildSubtree(*copy, parent_entity, path, created);
  }
  if (world_space) {
    if (auto transform = object_manager_->GetProperty<Transform>(entity)) {
      transform->SetPosition(position);
      transform->SetRotate(Transform::QuatToEuler(rotation));
      transform->SnapInterpolation();
      transform->ClearTransformations();
      UpdateEntityTransformHierarchy(entity);
      // Children were placed relative to the old pose; snap them too.
      std::function<void(kEntityId)> snap = [&](kEntityId e) {
        auto info = object_manager_->GetProperty<NodeInfo>(e);
        if (!info) return;
        for (kEntityId child : info->children) {
          if (auto t = object_manager_->GetProperty<Transform>(child)) {
            t->SnapInterpolation();
            t->ClearTransformations();
          }
          snap(child);
        }
      };
      snap(entity);
    }
  }
  FinishCreated(created);
  return {this, entity};
}

GameObject MapScene::CreateGameObject(std::string_view name,
                                      GameObject parent) {
  MapNode node;
  node.name = std::string(name);
  return InstantiateNode(node, parent, name);
}

bool MapScene::AddComponent(GameObject object, std::string_view type,
                            const mtext::PropertyList& properties) {
  if (!object.IsValid() || object.GetScene() != this) return false;
  const ComponentInfo* info = TypeRegistry::Instance().FindComponent(type);
  if (!info || !info->attach) {
    PDebug::warn("{}: cannot add unknown component \"{}\"", object.GetPath(),
                 type);
    return false;
  }
  if (info->is_script && mode_ == Mode::kEdit) return false;
  const kEntityId entity = object.GetEntity();
  info->attach(*this, entity, properties);
  static const std::set<std::string, std::less<>> kPhysicsTypes = {
      "Rigidbody",       "BoxCollider",        "SphereCollider",
      "CapsuleCollider", "CylinderCollider",   "PlaneCollider",
      "MeshCollider",    "CharacterController"};
  if (kPhysicsTypes.contains(type)) CreatePhysicsBody(entity);
  if (type == "Animator" && mode_ == Mode::kPlay) SetupAnimator(entity);
  if (info->is_script) AwakeBehaviours();
  return true;
}

const Model* MapScene::GetRenderModel(GameObject object) const {
  if (!object.IsValid() || object.GetScene() != this) return nullptr;
  const auto* mesh =
      object_manager_->GetProperty<RenderMesh>(object.GetEntity());
  return (mesh && mesh->model) ? mesh->model.get() : nullptr;
}

bool MapScene::SetModelLocalPose(GameObject object,
                                 const std::vector<glm::mat4>& locals) {
  if (!object.IsValid() || object.GetScene() != this) return false;
  const kEntityId entity = object.GetEntity();
  auto* mesh = object_manager_->GetProperty<RenderMesh>(entity);
  if (!mesh || !mesh->model) return false;
  if (locals.size() != mesh->model->Nodes().size()) return false;
  auto* pose = object_manager_->GetProperty<ModelPose>(entity);
  if (!pose) {
    ModelPose created;
    object_manager_->AddProperty(entity, std::move(created));
    pose = object_manager_->GetProperty<ModelPose>(entity);
  }
  if (!pose) return false;
  mesh->pose_entity = entity;
  pose->locals = locals;
  mesh->model->ComputeGlobals(pose->locals, pose->globals);
  pose->valid = true;
  return true;
}

bool MapScene::GetModelPoseGlobals(GameObject object,
                                   std::vector<glm::mat4>& out_globals) const {
  if (!object.IsValid() || object.GetScene() != this) return false;
  const kEntityId entity = object.GetEntity();
  const auto* mesh = object_manager_->GetProperty<RenderMesh>(entity);
  if (!mesh || !mesh->model) return false;
  const ModelPose* pose = nullptr;
  if (mesh->pose_entity != entt::null &&
      GetRegistry().valid(mesh->pose_entity)) {
    pose = GetRegistry().try_get<ModelPose>(mesh->pose_entity);
  }
  if (pose && pose->valid &&
      pose->globals.size() == mesh->model->Nodes().size()) {
    out_globals = pose->globals;
  } else {
    out_globals = mesh->model->BindGlobals();
  }
  return true;
}

bool MapScene::SetRenderDrawVisible(GameObject object, int draw_index,
                                    bool visible) {
  if (!object.IsValid() || object.GetScene() != this) return false;
  auto* mesh = object_manager_->GetProperty<RenderMesh>(object.GetEntity());
  if (!mesh || draw_index < 0 ||
      static_cast<size_t>(draw_index) >= mesh->draws.size()) {
    return false;
  }
  if (mesh->draws[draw_index].visible != visible) {
    mesh->draws[draw_index].visible = visible;
    mesh->revision++;
  }
  return true;
}

bool MapScene::AttachRuntimeModel(GameObject object,
                                  std::shared_ptr<const Model> model,
                                  bool cast_shadows, bool visible) {
  if (!object.IsValid() || object.GetScene() != this || !model) return false;
  const kEntityId entity = object.GetEntity();

  RenderMesh mesh;
  if (auto* existing = object_manager_->GetProperty<RenderMesh>(entity)) {
    mesh.revision = existing->revision + 1;
    mesh.structure_revision = existing->structure_revision + 1;
  }
  mesh.model = model;
  mesh.visible = visible;
  mesh.cast_shadows = cast_shadows;
  mesh.base_node = -1;

  mesh.materials.reserve(model->Materials().size());
  for (const ModelMaterial& src : model->Materials()) {
    RenderMaterial dst;
    dst.color = src.color;
    dst.texture = src.texture;
    dst.metallic = src.metallic;
    dst.smoothness = src.smoothness;
    dst.emission = src.emission;
    dst.emission_texture = src.emission_texture;
    dst.normal_texture = src.normal_texture;
    dst.normal_scale = src.normal_scale;
    dst.orm_texture = src.orm_texture;
    dst.ao_strength = src.ao_strength;
    dst.transparent = src.transparent;
    dst.alpha_masked = src.alpha_masked;
    dst.transmission = src.transmission;
    dst.ior = src.ior;
    dst.transmission_color = src.transmission_color;
    dst.thickness = src.thickness;
    dst.reflectance = src.reflectance;
    dst.layers = src.layers;
    dst.double_sided = src.double_sided;
    dst.unlit = src.unlit;
    dst.additive = src.additive;
    dst.wrap_s = src.wrap_s;
    dst.wrap_t = src.wrap_t;
    dst.texture_filter = src.texture_filter;
    mesh.materials.push_back(std::move(dst));
  }
  if (mesh.materials.empty()) mesh.materials.emplace_back();

  mesh.draws.reserve(model->Meshes().size());
  for (const ModelMesh& src : model->Meshes()) {
    RenderDraw draw;
    draw.geometry = src.geometry;
    draw.node = src.node;
    draw.material = std::clamp(src.material, 0,
                               static_cast<int>(mesh.materials.size()) - 1);
    if (!src.bones.empty()) {
      draw.skin = static_cast<int>(mesh.skins.size());
      mesh.skins.push_back(RenderSkin{src.bones});
    }
    mesh.draws.push_back(std::move(draw));
  }
  mesh.ComputeBounds();
  object_manager_->AddProperty(entity, std::move(mesh));
  return true;
}

bool MapScene::AttachRuntimeMeshCollider(GameObject object,
                                         std::vector<glm::vec3> vertices,
                                         std::vector<uint32_t> indices,
                                         bool is_trigger) {
  if (!object.IsValid() || object.GetScene() != this) return false;
  if (vertices.size() < 3 || indices.size() < 3) return false;
  const kEntityId entity = object.GetEntity();

  ColliderShape shape;
  shape.kind = ColliderShape::Kind::kMesh;
  shape.is_trigger = is_trigger;
  shape.vertices = std::move(vertices);
  shape.indices = std::move(indices);

  auto* set = object_manager_->GetProperty<ColliderSet>(entity);
  if (!set) {
    ColliderSet created;
    created.shapes.push_back(std::move(shape));
    object_manager_->AddProperty(entity, std::move(created));
  } else {
    set->shapes.push_back(std::move(shape));
  }
  CreatePhysicsBody(entity);
  return true;
}

bool MapScene::SetMaterialTexture(GameObject object, int material_index,
                                  std::shared_ptr<ImageData> texture) {
  if (!object.IsValid() || object.GetScene() != this) return false;
  auto* mesh = object_manager_->GetProperty<RenderMesh>(object.GetEntity());
  if (!mesh || material_index < 0 ||
      static_cast<size_t>(material_index) >= mesh->materials.size()) {
    return false;
  }
  if (mesh->materials[material_index].texture != texture) {
    mesh->materials[material_index].texture = std::move(texture);
    mesh->revision++;
  }
  return true;
}

bool MapScene::SetMaterialUV(GameObject object, int material_index,
                             glm::vec2 tiling, glm::vec2 offset) {
  if (!object.IsValid() || object.GetScene() != this) return false;
  auto* mesh = object_manager_->GetProperty<RenderMesh>(object.GetEntity());
  if (!mesh || material_index < 0 ||
      static_cast<size_t>(material_index) >= mesh->materials.size()) {
    return false;
  }
  auto& mat = mesh->materials[material_index];
  if (mat.tiling != tiling || mat.offset != offset) {
    mat.tiling = tiling;
    mat.offset = offset;
    mesh->revision++;
  }
  return true;
}

bool MapScene::SetMaterialColor(GameObject object, int material_index,
                                glm::vec4 color) {
  if (!object.IsValid() || object.GetScene() != this) return false;
  auto* mesh = object_manager_->GetProperty<RenderMesh>(object.GetEntity());
  if (!mesh || material_index < 0 ||
      static_cast<size_t>(material_index) >= mesh->materials.size()) {
    return false;
  }
  if (mesh->materials[material_index].color != color) {
    mesh->materials[material_index].color = color;
    mesh->revision++;
  }
  return true;
}

void MapScene::RemoveComponent(GameObject object, std::string_view type) {
  if (!object.IsValid()) return;
  const kEntityId entity = object.GetEntity();
  auto& registry = object_manager_->GetRegistry();
  auto remove_collider_kind = [&](auto... kinds) {
    if (auto* set = object_manager_->GetProperty<ColliderSet>(entity)) {
      std::erase_if(set->shapes, [&](const ColliderShape& shape) {
        return ((shape.kind == kinds) || ...);
      });
      if (set->shapes.empty()) registry.remove<ColliderSet>(entity);
    }
    CreatePhysicsBody(entity);
  };

  if (type == "MeshRenderer") {
    registry.remove<MeshRenderer, Mesh, TextureRef>(entity);
    if (!registry.any_of<SpriteRenderer, TextMesh>(entity)) {
      registry.remove<RenderMesh>(entity);
    }
  } else if (type == "SpriteRenderer") {
    registry.remove<SpriteRenderer>(entity);
    if (!registry.any_of<MeshRenderer, TextMesh>(entity)) {
      registry.remove<RenderMesh>(entity);
    }
  } else if (type == "TextMesh") {
    registry.remove<TextMesh>(entity);
    if (!registry.any_of<MeshRenderer, SpriteRenderer>(entity)) {
      registry.remove<RenderMesh>(entity);
    }
  } else if (type == "Camera") {
    registry.remove<CameraComponent, Camera>(entity);
    if (player_camera_ == entity) SetActiveCamera(default_camera_);
  } else if (type == "DirectionalLight") {
    registry.remove<DirectionalLight>(entity);
  } else if (type == "PointLight") {
    registry.remove<PointLight>(entity);
  } else if (type == "AreaLight") {
    registry.remove<AreaLight>(entity);
  } else if (type == "LightProbeVolume") {
    registry.remove<LightProbeVolume>(entity);
  } else if (type == "Rigidbody") {
    registry.remove<Rigidbody>(entity);
    CreatePhysicsBody(entity);
  } else if (type == "BoxCollider") {
    registry.remove<BoxCollider>(entity);
    remove_collider_kind(ColliderShape::Kind::kBox);
  } else if (type == "SphereCollider") {
    registry.remove<SphereCollider>(entity);
    remove_collider_kind(ColliderShape::Kind::kSphere);
  } else if (type == "CapsuleCollider") {
    registry.remove<CapsuleCollider>(entity);
    remove_collider_kind(ColliderShape::Kind::kCapsule);
  } else if (type == "CylinderCollider") {
    registry.remove<CylinderCollider>(entity);
    remove_collider_kind(ColliderShape::Kind::kCylinder);
  } else if (type == "MeshCollider") {
    registry.remove<MeshCollider>(entity);
    remove_collider_kind(ColliderShape::Kind::kMesh,
                         ColliderShape::Kind::kConvexHull);
  } else if (type == "PlaneCollider") {
    registry.remove<PlaneCollider>(entity);
    CreatePhysicsBody(entity);
  } else if (type == "CharacterController") {
    registry.remove<CharacterController>(entity);
    physics_engine_->RemoveCharacter(entity);
  } else if (type == "UIDocument") {
    registry.remove<UIDocument>(entity);
  } else if (type == "AudioSource") {
    registry.remove<AudioSource>(entity);
  } else if (type == "AudioListener") {
    registry.remove<AudioListener>(entity);
  } else if (type == "Animator") {
    registry.remove<Animator, ModelPose>(entity);
    if (auto* mesh = registry.try_get<RenderMesh>(entity)) {
      mesh->pose_entity = entt::null;
    }
  } else if (type == "BoneAttachment") {
    registry.remove<BoneAttachment>(entity);
  } else if (type == "PostProcessVolume") {
    registry.remove<PostProcessVolume>(entity);
  }
}

bool MapScene::IsActiveInHierarchy(kEntityId entity) const {
  if (!GetRegistry().valid(entity)) return false;
  if (auto info = object_manager_->GetProperty<NodeInfo>(entity)) {
    return info->active_in_hierarchy;
  }
  return true;
}

void MapScene::SetActive(kEntityId entity, bool active) {
  auto info = object_manager_->GetProperty<NodeInfo>(entity);
  if (!info || info->active == active) return;
  info->active = active;
  const bool parent_active =
      info->parent == entt::null || IsActiveInHierarchy(info->parent);
  RefreshActive(entity, parent_active);
  if (mode_ == Mode::kPlay) AwakeBehaviours();
}

void MapScene::RefreshActive(kEntityId entity, bool parent_active) {
  auto info = object_manager_->GetProperty<NodeInfo>(entity);
  if (!info) return;
  const bool now = parent_active && info->active;
  if (now != info->active_in_hierarchy) {
    info->active_in_hierarchy = now;
    if (now) {
      GetRegistry().remove<InactiveTag>(entity);
    } else {
      object_manager_->AddProperty(entity, InactiveTag{});
    }
    if (auto transform = object_manager_->GetProperty<Transform>(entity)) {
      transform->MarkDirty();
    }
    if (mode_ == Mode::kPlay) {
      physics_engine_->SetBodyEnabled(entity, now);
      const std::vector<Behaviour*> behaviours = GetBehaviours(entity);
      for (Behaviour* behaviour : behaviours) {
        if (!GetRegistry().valid(entity)) break;
        const auto current = GetBehaviours(entity);
        if (std::find(current.begin(), current.end(), behaviour) !=
            current.end()) {
          OnBehaviourEnabledChanged(*behaviour);
        }
      }
    }
  }
  info = object_manager_->GetProperty<NodeInfo>(entity);
  if (!info) return;
  // Copy: OnEnable/OnDisable may change the hierarchy.
  const std::vector<kEntityId> children = info->children;
  for (kEntityId child : children) RefreshActive(child, now);
}

void MapScene::SetLayer(kEntityId entity, int layer) {
  auto info = object_manager_->GetProperty<NodeInfo>(entity);
  if (!info) return;
  info->layer = layer;
  // Tells registry listeners (the renderer) the node changed.
  GetRegistry().patch<NodeInfo>(entity);
  physics_engine_->SetLayer(entity, layer);
}

int MapScene::LayerFromName(std::string_view name) const {
  return project_ ? project_->LayerFromName(name) : -1;
}

std::string MapScene::LayerToName(int layer) const {
  return project_ ? project_->LayerName(layer) : "";
}

GameObject MapScene::FindWithTag(std::string_view tag) {
  for (kEntityId entity : entities_) {
    auto info = object_manager_->GetProperty<NodeInfo>(entity);
    if (info && info->tag == tag && info->active_in_hierarchy)
      return {this, entity};
  }
  return {};
}

std::vector<GameObject> MapScene::FindGameObjectsWithTag(std::string_view tag) {
  std::vector<GameObject> result;
  for (kEntityId entity : entities_) {
    auto info = object_manager_->GetProperty<NodeInfo>(entity);
    if (info && info->tag == tag && info->active_in_hierarchy) {
      result.emplace_back(this, entity);
    }
  }
  return result;
}

bool MapScene::HasParent(kEntityId entity) const {
  if (!GetRegistry().valid(entity)) return false;
  if (auto node_info = object_manager_->GetProperty<NodeInfo>(entity)) {
    return node_info->parent != entt::null &&
           node_info->parent != root_entity_ &&
           GetRegistry().valid(node_info->parent);
  }
  return false;
}

void MapScene::OnWorldTransformChanged(kEntityId entity) {
  if (in_hierarchy_update_) return;
  in_hierarchy_update_ = true;

  auto transform = object_manager_->GetProperty<Transform>(entity);
  auto node_info = object_manager_->GetProperty<NodeInfo>(entity);

  if (transform && node_info) {
    if (HasParent(entity)) {
      if (auto parent_transform =
              object_manager_->GetProperty<Transform>(node_info->parent)) {
        const glm::vec3 p_pos = parent_transform->GetPosition();
        const glm::quat p_rot = parent_transform->GetRotationQuat();
        const glm::vec3 p_scale = parent_transform->GetScale();
        const glm::quat p_rot_inv = glm::inverse(p_rot);

        const glm::vec3 safe_scale =
            glm::vec3(std::abs(p_scale.x) < 1e-6f ? 1.0f : p_scale.x,
                      std::abs(p_scale.y) < 1e-6f ? 1.0f : p_scale.y,
                      std::abs(p_scale.z) < 1e-6f ? 1.0f : p_scale.z);

        const glm::vec3 local_pos =
            (p_rot_inv * (transform->GetPosition() - p_pos)) / safe_scale;
        const glm::quat local_rot_q = p_rot_inv * transform->GetRotationQuat();
        const glm::vec3 local_scale = transform->GetScale() / safe_scale;

        transform->SetLocalPosition(local_pos);
        transform->SetLocalRotate(Transform::QuatToEuler(local_rot_q));
        transform->SetLocalScale(local_scale);
      }
    } else {
      transform->SetLocalPosition(transform->GetPosition());
      transform->SetLocalRotate(transform->GetRotate());
      transform->SetLocalScale(transform->GetScale());
    }

    UpdateEntityTransformHierarchy(entity);
  }

  in_hierarchy_update_ = false;
}

void MapScene::OnLocalTransformChanged(kEntityId entity) {
  if (in_hierarchy_update_) return;
  in_hierarchy_update_ = true;

  auto transform = object_manager_->GetProperty<Transform>(entity);
  auto node_info = object_manager_->GetProperty<NodeInfo>(entity);

  if (transform && node_info) {
    if (HasParent(entity)) {
      if (auto parent_transform =
              object_manager_->GetProperty<Transform>(node_info->parent)) {
        const glm::vec3 p_pos = parent_transform->GetPosition();
        const glm::quat p_rot = parent_transform->GetRotationQuat();
        const glm::vec3 p_scale = parent_transform->GetScale();

        const glm::vec3 world_pos =
            p_pos + p_rot * (p_scale * transform->GetLocalPosition());
        const glm::quat world_rot = p_rot * transform->GetLocalRotationQuat();
        const glm::vec3 world_scale = p_scale * transform->GetLocalScale();

        transform->SetWorldTransformInternal(
            world_pos, Transform::QuatToEuler(world_rot), world_scale);
      }
    } else {
      transform->SetWorldTransformInternal(transform->GetLocalPosition(),
                                           transform->GetLocalRotate(),
                                           transform->GetLocalScale());
    }

    UpdateEntityTransformHierarchy(entity);
  }

  in_hierarchy_update_ = false;
}

void MapScene::UpdateEntityTransformHierarchy(kEntityId entity) {
  auto transform = object_manager_->GetProperty<Transform>(entity);
  auto node_info = object_manager_->GetProperty<NodeInfo>(entity);
  if (!transform || !node_info) return;

  const glm::vec3 parent_pos = transform->GetPosition();
  const glm::quat parent_rot = transform->GetRotationQuat();
  const glm::vec3 parent_scale = transform->GetScale();

  for (kEntityId child_id : node_info->children) {
    if (!GetRegistry().valid(child_id)) continue;
    auto child_transform = object_manager_->GetProperty<Transform>(child_id);
    if (!child_transform) continue;

    const glm::vec3 child_local_pos = child_transform->GetLocalPosition();
    const glm::quat child_local_rot = child_transform->GetLocalRotationQuat();
    const glm::vec3 child_local_scale = child_transform->GetLocalScale();

    const glm::vec3 world_pos =
        parent_pos + parent_rot * (parent_scale * child_local_pos);
    const glm::quat world_rot = parent_rot * child_local_rot;
    const glm::vec3 world_scale = parent_scale * child_local_scale;

    child_transform->SetWorldTransformInternal(
        world_pos, Transform::QuatToEuler(world_rot), world_scale);

    UpdateEntityTransformHierarchy(child_id);
  }
}

void MapScene::UpdateInterpolatedHierarchy() {
  auto& registry = GetRegistry();
  // Siblings follow each other in entities_, so the parent's lookup is
  // shared until it changes.
  kEntityId parent = entt::null;
  Transform* parent_transform = nullptr;
  for (kEntityId entity : entities_) {
    if (!registry.valid(entity)) continue;
    auto* node_info = registry.try_get<NodeInfo>(entity);
    if (!node_info || node_info->parent == entt::null ||
        node_info->parent == root_entity_) {
      continue;
    }
    if (node_info->parent != parent) {
      parent = node_info->parent;
      parent_transform = registry.valid(parent)
                             ? registry.try_get<Transform>(parent)
                             : nullptr;
    }
    auto* child_transform = registry.try_get<Transform>(entity);
    if (!parent_transform || !child_transform) continue;

    const glm::vec3 p_pos = parent_transform->GetInterpolatedPosition();
    const glm::quat p_rot = parent_transform->GetInterpolatedRotationQuat();
    const glm::vec3 p_scale = parent_transform->GetInterpolatedScale();
    // Nothing it depends on changed (most of a level stands still).
    if (child_transform->MatchesParentInputs(p_pos, p_rot, p_scale)) continue;
    child_transform->SetParentInputs(p_pos, p_rot, p_scale);

    const glm::vec3 child_local_pos = child_transform->GetLocalPosition();
    const glm::quat child_local_rot = child_transform->GetLocalRotationQuat();
    const glm::vec3 child_local_scale = child_transform->GetLocalScale();

    const glm::vec3 interp_pos = p_pos + p_rot * (p_scale * child_local_pos);
    const glm::quat interp_rot = glm::normalize(p_rot * child_local_rot);
    const glm::vec3 interp_scale = p_scale * child_local_scale;

    child_transform->SetInterpolatedTransformInternal(interp_pos, interp_rot,
                                                      interp_scale);
  }
}

void MapScene::ProcessOnFrame(float alpha) {
  {
    MERCURY_PROFILE_SCOPE("interpolate");
    GameScene::ProcessOnFrame(alpha);
  }
  MERCURY_PROFILE_SCOPE("interpolated_hierarchy");
  UpdateInterpolatedHierarchy();
}

void MapScene::SetEntityParent(kEntityId entity, kEntityId new_parent,
                               bool keep_world_transform) {
  if (!GetRegistry().valid(entity)) return;
  auto node_info = object_manager_->GetProperty<NodeInfo>(entity);
  auto transform = object_manager_->GetProperty<Transform>(entity);
  if (!node_info || !transform) return;

  // A parent that no longer exists means "no parent".
  if (new_parent != entt::null && !GetRegistry().valid(new_parent)) {
    new_parent = entt::null;
  }
  if (node_info->parent == new_parent) return;

  // An object cannot become its own parent or a child of its own descendant:
  // the hierarchy would loop, and every walk over it (paths, transforms)
  // would recurse until the stack ran out. Walk up from the new parent; it
  // is a loop if that reaches `entity`. The step limit stops at a loop that
  // is already there.
  size_t steps = 0;
  for (kEntityId up = new_parent;
       up != entt::null && GetRegistry().valid(up);) {
    if (up == entity) {
      PDebug::warn(
          "Cannot make \"{}\" a child of \"{}\": that would put it inside "
          "itself",
          GameObject(this, entity).GetPath(),
          GameObject(this, new_parent).GetPath());
      return;
    }
    if (++steps > GetRegistry().size()) {
      PDebug::warn("The hierarchy above \"{}\" loops; not reparenting",
                   GameObject(this, new_parent).GetPath());
      return;
    }
    auto up_info = object_manager_->GetProperty<NodeInfo>(up);
    if (!up_info) break;
    up = up_info->parent;
  }

  // Remove from old parent's children
  if (node_info->parent != entt::null &&
      GetRegistry().valid(node_info->parent)) {
    if (auto old_p_info =
            object_manager_->GetProperty<NodeInfo>(node_info->parent)) {
      std::erase(old_p_info->children, entity);
    }
  }

  node_info->parent = new_parent;

  // Add to new parent's children
  if (new_parent != entt::null && GetRegistry().valid(new_parent)) {
    if (auto new_p_info = object_manager_->GetProperty<NodeInfo>(new_parent)) {
      if (std::find(new_p_info->children.begin(), new_p_info->children.end(),
                    entity) == new_p_info->children.end()) {
        new_p_info->children.push_back(entity);
      }
    }
  }

  if (keep_world_transform) {
    if (new_parent != entt::null && GetRegistry().valid(new_parent)) {
      if (auto p_trans = object_manager_->GetProperty<Transform>(new_parent)) {
        const glm::vec3 p_pos = p_trans->GetPosition();
        const glm::quat p_rot_inv = glm::inverse(p_trans->GetRotationQuat());
        const glm::vec3 p_scale = p_trans->GetScale();
        const glm::vec3 safe_scale =
            glm::vec3(std::abs(p_scale.x) < 1e-6f ? 1.0f : p_scale.x,
                      std::abs(p_scale.y) < 1e-6f ? 1.0f : p_scale.y,
                      std::abs(p_scale.z) < 1e-6f ? 1.0f : p_scale.z);
        transform->SetLocalPosition(
            (p_rot_inv * (transform->GetPosition() - p_pos)) / safe_scale);
        transform->SetLocalRotate(
            Transform::QuatToEuler(p_rot_inv * transform->GetRotationQuat()));
        transform->SetLocalScale(transform->GetScale() / safe_scale);
      }
    } else {
      transform->SetLocalPosition(transform->GetPosition());
      transform->SetLocalRotate(transform->GetRotate());
      transform->SetLocalScale(transform->GetScale());
    }
  } else {
    if (new_parent != entt::null && GetRegistry().valid(new_parent)) {
      if (auto p_trans = object_manager_->GetProperty<Transform>(new_parent)) {
        const glm::vec3 world_pos =
            p_trans->GetPosition() +
            p_trans->GetRotationQuat() *
                (p_trans->GetScale() * transform->GetLocalPosition());
        const glm::quat world_rot =
            p_trans->GetRotationQuat() * transform->GetLocalRotationQuat();
        const glm::vec3 world_scale =
            p_trans->GetScale() * transform->GetLocalScale();
        transform->SetWorldTransformInternal(
            world_pos, Transform::QuatToEuler(world_rot), world_scale);
      }
    } else {
      transform->SetWorldTransformInternal(transform->GetLocalPosition(),
                                           transform->GetLocalRotate(),
                                           transform->GetLocalScale());
    }
  }

  UpdatePaths(entity);
  UpdateEntityTransformHierarchy(entity);
  // A moved object takes the active state of its new parent.
  const bool parent_active =
      new_parent == entt::null || IsActiveInHierarchy(new_parent);
  RefreshActive(entity, parent_active);
}

void MapScene::UpdatePaths(kEntityId entity) {
  auto info = object_manager_->GetProperty<NodeInfo>(entity);
  if (!info || entity == root_entity_) return;
  std::string parent_path;
  if (HasParent(entity)) {
    if (auto parent = object_manager_->GetProperty<NodeInfo>(info->parent)) {
      parent_path = parent->path;
    }
  }
  std::string path =
      parent_path.empty() ? info->name : parent_path + "/" + info->name;
  if (path != info->path) {
    // Keep paths unique, as the map does.
    if (by_path_.contains(path) && by_path_[path] != entity) {
      for (int i = 1;; i++) {
        std::string candidate = path + " (" + std::to_string(i) + ")";
        if (!by_path_.contains(candidate)) {
          path = candidate;
          info->name = info->name + " (" + std::to_string(i) + ")";
          break;
        }
      }
    }
    if (auto it = by_path_.find(info->path);
        it != by_path_.end() && it->second == entity) {
      by_path_.erase(it);
    }
    info->path = path;
    by_path_[path] = entity;
  }
  const std::vector<kEntityId> children = info->children;
  for (kEntityId child : children) UpdatePaths(child);
}

GameObject MapScene::Find(std::string_view path) {
  if (path.empty()) path = ".";
  auto it = by_path_.find(std::string(path));
  if (it != by_path_.end()) return {this, it->second};
  // Unity's GameObject.Find("Name") searches every active object.
  if (path.find('/') == std::string_view::npos) {
    for (kEntityId entity : entities_) {
      auto info = object_manager_->GetProperty<NodeInfo>(entity);
      if (info && info->name == path && info->active_in_hierarchy) {
        return {this, entity};
      }
    }
  }
  return {};
}

kEntityId MapScene::GetEntityForNode(uint64_t uid) const {
  auto it = by_uid_.find(uid);
  if (it == by_uid_.end() || !GetRegistry().valid(it->second)) {
    return entt::null;
  }
  return it->second;
}

uint64_t MapScene::GetNodeUid(kEntityId entity) const {
  if (auto info = object_manager_->GetProperty<NodeInfo>(entity)) {
    return info->uid;
  }
  return 0;
}

void MapScene::AddBehaviour(kEntityId entity,
                            std::unique_ptr<Behaviour> behaviour,
                            std::string type_name) {
  if (!behaviour || !GetRegistry().valid(entity)) return;
  behaviour->scene_ = this;
  behaviour->entity_ = entity;
  behaviour->type_name_ = std::move(type_name);
  behaviours_by_entity_[entity].push_back(behaviour.get());
  behaviours_.push_back(std::move(behaviour));
}

const std::vector<Behaviour*>& MapScene::GetBehaviours(kEntityId entity) const {
  static const std::vector<Behaviour*> kNone;
  auto it = behaviours_by_entity_.find(entity);
  return it == behaviours_by_entity_.end() ? kNone : it->second;
}

bool MapScene::HasActiveBehaviours() const {
  for (const auto& behaviour : behaviours_) {
    if (behaviour->started_ && behaviour->IsActiveAndEnabled()) return true;
  }
  return false;
}

void MapScene::Destroy(GameObject object) {
  if (object.GetScene() != this || !object.IsValid()) return;
  if (std::find(pending_destroy_.begin(), pending_destroy_.end(),
                object.GetEntity()) == pending_destroy_.end()) {
    pending_destroy_.push_back(object.GetEntity());
  }
}

void MapScene::DestroyPending() {
  while (!pending_destroy_.empty()) {
    const kEntityId root = pending_destroy_.back();
    pending_destroy_.pop_back();
    if (!GetRegistry().valid(root)) continue;
    if (!object_manager_->GetProperty<NodeInfo>(root)) continue;

    // The object and everything below it, deepest first.
    std::vector<kEntityId> doomed;
    std::unordered_set<kEntityId> visited;
    std::function<void(kEntityId)> collect = [&](kEntityId entity) {
      if (!visited.insert(entity).second) return;
      doomed.push_back(entity);
      if (auto node = object_manager_->GetProperty<NodeInfo>(entity)) {
        for (kEntityId child : node->children) {
          if (GetRegistry().valid(child)) collect(child);
        }
      }
    };
    collect(root);
    std::reverse(doomed.begin(), doomed.end());

    std::unordered_set<Behaviour*> destroyed_behaviours;
    std::unordered_set<kEntityId> destroyed_entities;
    for (kEntityId entity : doomed) {
      auto it = behaviours_by_entity_.find(entity);
      if (it != behaviours_by_entity_.end()) {
        const auto behaviours = it->second;
        for (Behaviour* behaviour : behaviours) {
          if (behaviour->enable_called_) {
            behaviour->enable_called_ = false;
            behaviour->OnDisable();
          }
          if (behaviour->awoken_ && !behaviour->destroy_called_) {
            behaviour->destroy_called_ = true;
            behaviour->OnDestroy();
          }
        }
      }
    }
    for (kEntityId entity : doomed) {
      if (!GetRegistry().valid(entity)) continue;
      auto it = behaviours_by_entity_.find(entity);
      if (it != behaviours_by_entity_.end()) {
        for (Behaviour* behaviour : it->second) {
          destroyed_behaviours.insert(behaviour);
        }
        behaviours_by_entity_.erase(it);
      }
      if (auto node = object_manager_->GetProperty<NodeInfo>(entity)) {
        if (node->parent != entt::null && GetRegistry().valid(node->parent)) {
          if (auto p_info =
                  object_manager_->GetProperty<NodeInfo>(node->parent)) {
            std::erase(p_info->children, entity);
          }
        }
        if (auto path = by_path_.find(node->path);
            path != by_path_.end() && path->second == entity) {
          by_path_.erase(path);
        }
        by_uid_.erase(node->uid);
      }
      if (player_camera_ == entity) SetActiveCamera(default_camera_);
      DestroyNodeEntity(entity);
      destroyed_entities.insert(entity);
    }
    if (!destroyed_behaviours.empty()) {
      std::erase_if(behaviours_, [&](const auto& b) {
        return destroyed_behaviours.contains(b.get());
      });
    }
    if (!destroyed_entities.empty()) {
      std::erase_if(entities_, [&](kEntityId entity) {
        return destroyed_entities.contains(entity);
      });
    }
  }
}

ModelImportSettings MapScene::ModelSettings(const std::string& file) const {
  ModelImportSettings defaults;
  defaults.convention = project_->GetModelConvention() == "unity"
                            ? ModelConvention::kUnity
                            : ModelConvention::kNative;
  defaults.allowed_root = project_->GetRoot();
  return ModelImportSettings::ForFile(file, defaults);
}

std::shared_ptr<const Model> MapScene::GetModelAsset(
    std::string_view res_path) {
  if (res_path.empty() || !project_) return nullptr;
  if (auto it = model_assets_.find(res_path);
      it != model_assets_.end() && it->second != nullptr) {
    return it->second;
  }
  const std::string file = project_->Resolve(res_path).string();
  std::string error;
  std::shared_ptr<const Model> model =
      Model::Load(file, ModelSettings(file), &error);
  if (!model) {
    PDebug::warn("Could not load model {}: {}", res_path, error);
    return nullptr;
  }
  model_assets_.insert_or_assign(std::string(res_path), model);
  return model;
}

std::shared_ptr<ImageData> MapScene::GetImage(std::string_view res_path,
                                              bool srgb) {
  if (res_path.empty() || !project_) return nullptr;
  // Data textures (normal maps) are decoded separately from color ones.
  const std::string key =
      srgb ? std::string(res_path) : "linear:" + std::string(res_path);
  if (auto it = images_.find(key);
      it != images_.end() && it->second != nullptr) {
    return it->second;
  }
  auto image = ImageData::Load(project_->Resolve(res_path).string(),
                               project_->GetRoot());
  if (!image) {
    PDebug::warn("Could not load image {}", res_path);
    return nullptr;
  }
  image->srgb = srgb;
  images_.insert_or_assign(key, image);
  return image;
}

std::shared_ptr<const MeshGeometry> MapScene::GetPrimitive(
    MeshShape shape, glm::vec3 mesh_scale) {
  const std::string key = std::to_string(static_cast<int>(shape)) + ":" +
                          std::to_string(mesh_scale.x) + "," +
                          std::to_string(mesh_scale.y) + "," +
                          std::to_string(mesh_scale.z);
  if (auto it = primitives_.find(key); it != primitives_.end())
    return it->second;
  std::optional<Mesh> mesh;
  switch (shape) {
    case MeshShape::kCube:
      mesh = Primitives::Cube(glm::vec4(1.0f));
      break;
    case MeshShape::kSphere:
      mesh = Primitives::Sphere(glm::vec4(1.0f));
      break;
    case MeshShape::kCapsule:
      mesh = Primitives::Capsule(glm::vec4(1.0f));
      break;
    case MeshShape::kCylinder:
      mesh = Primitives::Cylinder(glm::vec4(1.0f));
      break;
    case MeshShape::kPlane:
      mesh = Primitives::Plane(glm::vec4(1.0f));
      break;
    case MeshShape::kQuad:
      mesh = Primitives::Quad(glm::vec4(1.0f));
      break;
    case MeshShape::kModel:
      return nullptr;
  }
  // A MeshShape read from a file can hold a value no case above knows.
  if (!mesh) return nullptr;
  std::vector<ModelVertex> vertices;
  vertices.reserve(mesh->vertices_.size());
  for (const auto& v : mesh->vertices_) {
    ModelVertex vertex;
    vertex.position = v.position * mesh_scale;
    vertex.normal = v.normal;
    vertex.uv = v.uv;
    vertices.push_back(vertex);
  }
  auto geometry = MeshGeometry::Create(std::move(vertices), mesh->indices_);
  geometry->ComputeTangents();
  primitives_.emplace(key, geometry);
  return geometry;
}

bool MapScene::GetModelTriangles(std::string_view res_path,
                                 std::string_view node,
                                 std::vector<glm::vec3>& vertices,
                                 std::vector<uint32_t>& indices) {
  auto model = GetModelAsset(res_path);
  if (!model) return false;
  int index = node.empty() ? 0 : model->FindNode(node);
  if (index < 0) {
    PDebug::warn("{} has no node \"{}\"", res_path, node);
    return false;
  }
  // The whole model (node "") includes the root's transform only when the
  // root is not the object's own (native convention).
  model->CollectTriangles(index, node.empty(), vertices, indices);
  if (node.empty() && !model->RootOnObject() && !model->BindGlobals().empty()) {
    const glm::mat4 root = model->BindGlobals()[0];
    for (auto& v : vertices) v = glm::vec3(root * glm::vec4(v, 1.0f));
  }
  return true;
}

void MapScene::BuildTextMesh(kEntityId entity) {
  auto text = object_manager_->GetProperty<TextMesh>(entity);
  if (!text) return;
  const std::string font_path =
      text->font.IsSet() ? text->font.path
                         : "mercury://fonts/LiberationSans-Regular.ttf";
  std::shared_ptr<UI::Font> font = ui_.resources().LoadFont(font_path);
  if (!font) font = ui_.resources().DefaultFont();
  RenderMesh mesh;
  if (auto* existing = object_manager_->GetProperty<RenderMesh>(entity)) {
    mesh.revision = existing->revision + 1;
    mesh.structure_revision = existing->structure_revision + 1;
  }
  mesh.visible = text->visible;
  mesh.cast_shadows = false;
  if (!font || text->text.empty()) {
    object_manager_->AddProperty(entity, std::move(mesh));
    return;
  }

  // Lay out in local units: one em is font_size / 10.
  UI::TextSettings settings;
  settings.font = font.get();
  settings.size = text->font_size * 0.1f;
  settings.color = UI::Color(1.0f, 1.0f, 1.0f, 1.0f);
  settings.rich_text = text->rich_text;
  settings.white_space =
      text->word_wrap ? UI::WhiteSpace::kNormal : UI::WhiteSpace::kNoWrap;
  const int align = std::clamp(static_cast<int>(text->alignment), 0, 8);
  const int column = align % 3;  // 0 left, 1 center, 2 right
  const int row = align / 3;     // 0 top, 1 middle, 2 bottom
  static constexpr UI::TextAnchor kAnchors[3] = {UI::TextAnchor::kUpperLeft,
                                                 UI::TextAnchor::kUpperCenter,
                                                 UI::TextAnchor::kUpperRight};
  settings.align = kAnchors[column];
  const float width = std::max(text->size.x, 1e-3f);
  const UI::TextLayout layout = UI::LayoutText(text->text, settings, width);

  // The box is centered on the node; +Y up, text faces +Z.
  const float half_w = width * 0.5f;
  const float half_h = text->size.y * 0.5f;
  float top = half_h;
  if (row == 1) top = layout.size.y * 0.5f;
  if (row == 2) top = -half_h + layout.size.y;
  const auto& atlas = font->atlas();
  std::vector<ModelVertex> vertices;
  std::vector<uint32_t> indices;
  for (const auto& glyph : layout.glyphs) {
    if (glyph.size.x <= 0.0f || glyph.size.y <= 0.0f) continue;
    const float x0 = -half_w + glyph.position.x;
    const float x1 = x0 + glyph.size.x;
    const float y0 = top - glyph.position.y;
    const float y1 = y0 - glyph.size.y;
    const glm::vec4 c = glyph.color.rgba;
    const uint32_t base = static_cast<uint32_t>(vertices.size());
    const glm::vec3 n(0.0f, 0.0f, 1.0f);
    auto add = [&](float x, float y, float u, float v) {
      ModelVertex vertex;
      vertex.position = glm::vec3(x, y, 0.0f);
      vertex.normal = n;
      vertex.uv = glm::vec2(u, v);
      vertex.color = c;
      vertices.push_back(vertex);
    };
    add(x0, y0, glyph.uv.x, glyph.uv.y);
    add(x1, y0, glyph.uv.z, glyph.uv.y);
    add(x1, y1, glyph.uv.z, glyph.uv.w);
    add(x0, y1, glyph.uv.x, glyph.uv.w);
    for (uint32_t i : {0u, 2u, 1u, 0u, 3u, 2u}) indices.push_back(base + i);
  }

  // The atlas as it is now (glyphs were just added to it).
  const auto key = std::make_pair(atlas.id, atlas.version);
  std::shared_ptr<ImageData> image;
  if (auto it = text_atlases_.find(key); it != text_atlases_.end()) {
    image = it->second;
  } else {
    // Evict older atlas versions for this same font atlas id so text growth
    // does not leak prior snapshots indefinitely.
    std::erase_if(text_atlases_, [&](const auto& entry) {
      return entry.first.first == atlas.id &&
             entry.first.second != atlas.version;
    });
    image =
        ImageData::FromPixels(atlas.width, atlas.height, atlas.rgba, font_path);
    image->srgb = false;
    text_atlases_[key] = image;
  }

  RenderDraw draw;
  draw.geometry = MeshGeometry::Create(std::move(vertices), std::move(indices));
  mesh.draws.push_back(draw);
  RenderMaterial material;
  material.color = text->color;
  material.texture = image;
  material.transparent = true;
  material.double_sided = true;
  material.unlit = true;
  material.sdf_text = true;
  mesh.materials.push_back(material);
  mesh.ComputeBounds();
  object_manager_->AddProperty(entity, std::move(mesh));
}

RenderMaterial MapScene::MakeRenderMaterial(const MaterialAsset& material,
                                            glm::vec4 color) {
  RenderMaterial result;
  result.color = material.color * color;
  if (material.texture.IsSet())
    result.texture = GetImage(material.texture.path);
  result.render_texture = material.render_texture.path;
  result.tiling = material.tiling;
  result.offset = material.offset;
  result.metallic = material.metallic;
  result.smoothness = 1.0f - material.roughness;
  result.emission = glm::vec3(material.emission);
  if (material.emission_map.IsSet())
    result.emission_texture = GetImage(material.emission_map.path);
  if (material.normal_map.IsSet())
    result.normal_texture = GetImage(material.normal_map.path, false);
  result.normal_scale = material.normal_scale;
  if (material.orm_map.IsSet())
    result.orm_texture = GetImage(material.orm_map.path, false);
  result.ao_strength = material.ao_strength;
  result.transparent = material.surface == SurfaceType::kTransparent;
  if (material.surface == SurfaceType::kTransmissive) {
    result.transmission = std::clamp(material.transmission, 0.0f, 1.0f);
    result.ior = std::max(material.ior, 1.0f);
    result.transmission_color = glm::vec3(material.transmission_color);
    result.thickness = std::max(material.thickness, 0.0f);
  }
  result.layers.clear_coat = material.clear_coat;
  result.layers.clear_coat_roughness = material.clear_coat_roughness;
  result.layers.anisotropy = material.anisotropy;
  result.layers.anisotropy_rotation = material.anisotropy_rotation;
  result.layers.sheen = glm::vec3(material.sheen);
  result.layers.translucency = material.translucency;
  result.double_sided = material.cull == CullMode::kOff;
  result.unlit = material.unlit;
  result.texture_filter = material.texture_filter;
  return result;
}

// ------------------------------------------------ Hot-reload & live hooks ---

hot_reload::HotReloadManager& MapScene::HotReload() {
  if (!hot_reload_) {
    hot_reload_ = std::make_unique<hot_reload::HotReloadManager>(*this);
  }
  return *hot_reload_;
}

size_t MapScene::ReloadMaterialReferences(std::string_view res_path) {
  size_t updated = 0;
  for (kEntityId entity : entities_) {
    if (!GetRegistry().valid(entity)) continue;
    if (auto* mr = object_manager_->GetProperty<MeshRenderer>(entity)) {
      bool matches = (mr->material.path == res_path);
      if (!matches) {
        for (const auto& mat_ref : mr->materials) {
          if (mat_ref.path == res_path) {
            matches = true;
            break;
          }
        }
      }
      if (matches) {
        RebuildMeshRenderer(*this, entity, *mr);
        updated++;
      }
      continue;
    }
    if (auto* sprite = object_manager_->GetProperty<SpriteRenderer>(entity)) {
      if (sprite->material.path != res_path) continue;
      if (auto* mesh = object_manager_->GetProperty<RenderMesh>(entity);
          mesh && !mesh->materials.empty()) {
        const auto mat = assets_->LoadAs<MaterialAsset>(res_path);
        RenderMaterial& surface = mesh->materials[0];
        surface.color = sprite->color * mat.color;
        surface.tiling = mat.tiling;
        surface.offset = mat.offset;
        surface.texture =
            mat.texture.IsSet() ? GetImage(mat.texture.path) : nullptr;
        surface.texture_filter =
            sprite->ResolveTextureFilter(mat.texture_filter);
        mesh->revision++;
        updated++;
      }
    }
  }
  return updated;
}

size_t MapScene::ReloadPanelSettings(std::string_view res_path) {
  if (mode_ == Mode::kEdit) return 0;
  size_t updated = 0;
  const auto settings =
      assets_->LoadAs<PanelSettingsAsset>(res_path).ToSettings();
  for (kEntityId entity : entities_) {
    if (!GetRegistry().valid(entity)) continue;
    auto* doc = object_manager_->GetProperty<UIDocument>(entity);
    if (!doc || doc->panel_settings.path != res_path || !doc->panel) continue;
    doc->panel->SetSettings(settings);
    updated++;
  }
  return updated;
}

size_t MapScene::ReloadImageAsset(std::string_view res_path,
                                  std::shared_ptr<ImageData> srgb_image) {
  if (res_path.empty() || !srgb_image) return 0;
  srgb_image->srgb = true;

  const std::string srgb_key(res_path);
  const std::string linear_key = "linear:" + srgb_key;

  std::shared_ptr<ImageData> old_srgb;
  if (auto it = images_.find(srgb_key); it != images_.end()) {
    old_srgb = it->second;
    it->second = srgb_image;
  } else {
    images_.emplace(srgb_key, srgb_image);
  }

  std::shared_ptr<ImageData> old_linear;
  std::shared_ptr<ImageData> linear_image;
  if (auto it = images_.find(linear_key); it != images_.end()) {
    old_linear = it->second;
    linear_image = std::make_shared<ImageData>(*srgb_image);
    linear_image->srgb = false;
    it->second = linear_image;
  }

  size_t updated = 0;
  std::unordered_set<kEntityId> updated_entities;
  for (kEntityId entity : entities_) {
    if (!GetRegistry().valid(entity)) continue;
    auto* mesh = object_manager_->GetProperty<RenderMesh>(entity);
    if (!mesh) continue;
    bool changed = false;
    for (RenderMaterial& mat : mesh->materials) {
      if (old_srgb) {
        if (mat.texture == old_srgb) {
          mat.texture = srgb_image;
          changed = true;
        }
        if (mat.emission_texture == old_srgb) {
          mat.emission_texture = srgb_image;
          changed = true;
        }
      }
      if (old_linear && linear_image) {
        if (mat.normal_texture == old_linear) {
          mat.normal_texture = linear_image;
          changed = true;
        }
        if (mat.orm_texture == old_linear) {
          mat.orm_texture = linear_image;
          changed = true;
        }
      }
    }
    if (changed) {
      mesh->revision++;
      updated++;
      updated_entities.insert(entity);
    }
  }

  // If the texture was previously missing (uncooked when the scene loaded),
  // RenderMaterial pointers were null so the pointer-swap pass above could not
  // match them. Rebuild any MeshRenderer / SpriteRenderer whose MaterialAsset
  // references `res_path`.
  auto material_uses_image = [&](const std::string& mat_path) -> bool {
    if (mat_path.empty()) return false;
    const auto mat = assets_->LoadAs<MaterialAsset>(mat_path);
    return mat.texture.path == res_path || mat.emission_map.path == res_path ||
           mat.normal_map.path == res_path || mat.orm_map.path == res_path;
  };
  for (kEntityId entity : entities_) {
    if (!GetRegistry().valid(entity) || updated_entities.contains(entity)) {
      continue;
    }
    if (auto* mr = object_manager_->GetProperty<MeshRenderer>(entity)) {
      bool matches = material_uses_image(mr->material.path);
      if (!matches) {
        for (const auto& mat_ref : mr->materials) {
          if (material_uses_image(mat_ref.path)) {
            matches = true;
            break;
          }
        }
      }
      if (matches) {
        RebuildMeshRenderer(*this, entity, *mr);
        updated++;
      }
      continue;
    }
    if (auto* sprite = object_manager_->GetProperty<SpriteRenderer>(entity)) {
      if (!material_uses_image(sprite->material.path)) continue;
      if (auto* mesh = object_manager_->GetProperty<RenderMesh>(entity);
          mesh && !mesh->materials.empty()) {
        const auto mat = assets_->LoadAs<MaterialAsset>(sprite->material.path);
        RenderMaterial& surface = mesh->materials[0];
        surface.texture =
            mat.texture.IsSet() ? GetImage(mat.texture.path) : nullptr;
        surface.texture_filter =
            sprite->ResolveTextureFilter(mat.texture_filter);
        mesh->revision++;
        updated++;
      }
    }
  }
  return updated;
}

std::shared_ptr<const Model> MapScene::LoadFreshModel(
    std::string_view /*res_path*/, const std::filesystem::path& abs_path,
    std::string* error) {
  if (!project_) {
    if (error) *error = "no project open";
    return nullptr;
  }
  const std::string file = abs_path.string();
  return Model::Load(file, ModelSettings(file), error);
}

size_t MapScene::ReloadModelReferences(std::string_view res_path,
                                       std::shared_ptr<const Model> model) {
  if (res_path.empty() || !model) return 0;
  model_assets_.insert_or_assign(std::string(res_path), model);
  size_t updated = 0;
  for (kEntityId entity : entities_) {
    if (!GetRegistry().valid(entity)) continue;
    auto* mr = object_manager_->GetProperty<MeshRenderer>(entity);
    if (!mr || mr->mesh != MeshShape::kModel || mr->model.path != res_path) {
      continue;
    }
    RebuildMeshRenderer(*this, entity, *mr);
    if (auto* mesh = object_manager_->GetProperty<RenderMesh>(entity)) {
      mesh->structure_revision++;
    }
    if (object_manager_->GetProperty<Animator>(entity)) {
      SetupAnimator(entity);
    }
    updated++;
  }
  return updated;
}

size_t MapScene::ReloadUIDocuments(std::string_view res_path) {
  if (mode_ == Mode::kEdit) return 0;
  size_t updated = 0;
  auto tree = ui_.resources().LoadUxml(res_path);
  if (!tree) return 0;
  for (kEntityId entity : entities_) {
    if (!GetRegistry().valid(entity)) continue;
    auto* doc = object_manager_->GetProperty<UIDocument>(entity);
    if (!doc || doc->source_asset.path != res_path || !doc->panel) continue;
    if (doc->root) {
      ui_.RemoveDocument(doc->root);
      doc->root = nullptr;
    }
    doc->root = ui_.AddDocument(doc->panel, tree, doc->sort_order);
    updated++;
  }
  return updated;
}

size_t MapScene::ReloadAnimatorController(
    std::string_view res_path,
    std::shared_ptr<const AnimatorController> controller) {
  if (res_path.empty() || !controller) return 0;
  controllers_.insert_or_assign(std::string(res_path), controller);
  size_t updated = 0;
  for (kEntityId entity : entities_) {
    if (!GetRegistry().valid(entity)) continue;
    auto* anim = object_manager_->GetProperty<Animator>(entity);
    if (!anim || anim->controller.path != res_path) continue;
    // Capture current parameter values so live animation state survives.
    std::vector<std::pair<std::string, float>> float_params;
    std::vector<std::pair<std::string, int>> int_params;
    std::vector<std::pair<std::string, bool>> bool_params;
    if (anim->runtime_) {
      for (const auto& param : controller->Parameters()) {
        if (!anim->runtime_->HasParameter(param.name)) continue;
        switch (param.type) {
          case AnimatorParameter::Type::kFloat:
            float_params.emplace_back(param.name,
                                      anim->runtime_->GetFloat(param.name));
            break;
          case AnimatorParameter::Type::kInt:
            int_params.emplace_back(param.name,
                                    anim->runtime_->GetInteger(param.name));
            break;
          case AnimatorParameter::Type::kBool:
            bool_params.emplace_back(param.name,
                                     anim->runtime_->GetBool(param.name));
            break;
          case AnimatorParameter::Type::kTrigger:
            break;
        }
      }
    }
    SetupAnimator(entity);
    if (anim->runtime_) {
      for (const auto& [k, v] : float_params) anim->runtime_->SetFloat(k, v);
      for (const auto& [k, v] : int_params) anim->runtime_->SetInteger(k, v);
      for (const auto& [k, v] : bool_params) anim->runtime_->SetBool(k, v);
    }
    updated++;
  }
  return updated;
}

size_t MapScene::ReloadAudioClipReferences(std::string_view res_path) {
  if (!audio_ || !audio_->IsAvailable()) return 0;
  size_t updated = 0;
  for (kEntityId entity : entities_) {
    if (!GetRegistry().valid(entity)) continue;
    auto* src = object_manager_->GetProperty<AudioSource>(entity);
    if (!src || src->clip.path != res_path || !src->audio_) continue;
    const bool was_playing = src->audio_->IsPlaying(src->source_);
    const float prev_time = src->audio_->GetTime(src->source_);
    src->audio_->SetClip(src->source_, res_path);
    if (was_playing) {
      src->audio_->SetTime(src->source_, prev_time);
      src->audio_->Play(src->source_);
    }
    updated++;
  }
  return updated;
}

void MapScene::SetInputActions(std::unique_ptr<InputActionAsset> asset) {
  input_actions_ = std::move(asset);
}

std::vector<std::string> MapScene::ListCachedAssetPaths() const {
  std::set<std::string> unique;
  if (assets_) {
    for (const auto& p : assets_->CachedPaths()) unique.insert(p);
  }
  for (const auto& [k, v] : images_) {
    (void)v;
    if (k.starts_with("linear:")) {
      unique.insert(k.substr(7));
    } else {
      unique.insert(k);
    }
  }
  for (const auto& [k, v] : model_assets_) {
    (void)v;
    unique.insert(k);
  }
  for (const auto& [k, v] : controllers_) {
    (void)v;
    unique.insert(k);
  }
  for (const auto& p : prefabs_.CachedPaths()) unique.insert(p);
  for (const auto& p : ui_.resources().CachedUxmlPaths()) unique.insert(p);
  for (const auto& p : ui_.resources().CachedStyleSheetPaths()) {
    unique.insert(p);
  }
  if (project_) {
    const std::string actions = project_->GetInputActionsPath();
    if (!actions.empty()) unique.insert(actions);
  }
  return std::vector<std::string>(unique.begin(), unique.end());
}

std::vector<hot_reload::BehaviourSnapshot> MapScene::CaptureAndRemoveBehaviours(
    const std::set<std::string>& type_names) {
  std::vector<hot_reload::BehaviourSnapshot> snapshots;
  if (type_names.empty()) return snapshots;

  CallbackScope callback_scope(this);
  std::vector<std::unique_ptr<Behaviour>> doomed;
  std::vector<std::unique_ptr<Behaviour>> kept;
  kept.reserve(behaviours_.size());

  for (auto& b : behaviours_) {
    if (b && type_names.contains(b->type_name_)) {
      hot_reload::BehaviourSnapshot snap;
      snap.entity = b->entity_;
      snap.type_name = b->type_name_;
      snap.enabled = b->enabled_;
      snap.awoken = b->awoken_;
      snap.started = b->started_;
      snap.enable_called = b->enable_called_;
      auto writer = Reflector::Write(snap.state);
      b->Reflect(writer);
      snapshots.push_back(std::move(snap));
      doomed.push_back(std::move(b));
    } else {
      kept.push_back(std::move(b));
    }
  }

  // Call OnDisable / OnDestroy cleanly before freeing old Behaviour objects
  // (which also expires their lifetime_ tokens for any UI bindings).
  for (auto& b : doomed) {
    if (b->enable_called_) {
      b->enable_called_ = false;
      b->OnDisable();
    }
    if (b->awoken_) {
      b->OnDestroy();
    }
  }

  behaviours_ = std::move(kept);
  behaviours_by_entity_.clear();
  for (const auto& b : behaviours_) {
    if (b) behaviours_by_entity_[b->entity_].push_back(b.get());
  }
  awoken_behaviours_ = behaviours_.size();
  // Destroy old instances now (while old dylib is still mapped).
  doomed.clear();
  return snapshots;
}

size_t MapScene::RestoreBehaviours(
    const std::vector<hot_reload::BehaviourSnapshot>& snapshots,
    TypeRegistry& registry, std::vector<std::string>* warnings) {
  size_t restored = 0;
  for (const auto& snap : snapshots) {
    if (!GetRegistry().valid(snap.entity)) continue;
    const ComponentInfo* info = registry.FindComponent(snap.type_name);
    if (!info || !info->attach) {
      if (warnings) {
        warnings->push_back("skipped '" + snap.type_name +
                            "': type no longer registered in reloaded module");
      }
      continue;
    }
    const size_t prev_count = behaviours_.size();
    info->attach(*this, snap.entity, snap.state);
    if (behaviours_.size() == prev_count) continue;
    Behaviour* fresh = behaviours_.back().get();
    fresh->enabled_ = snap.enabled;
    fresh->awoken_ = snap.awoken;
    fresh->started_ = snap.started;
    fresh->enable_called_ = false;
    awoken_behaviours_ = behaviours_.size();
    if (snap.enable_called && fresh->IsActiveAndEnabled()) {
      fresh->enable_called_ = true;
      fresh->OnEnable();
    }
    restored++;
  }
  return restored;
}

}  // namespace Mercury
