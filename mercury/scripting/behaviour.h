// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

/*
 * behaviour.h
 *
 * Base class for C++ gameplay scripts. MapScene runs Behaviours: it calls
 * Awake, OnStart, OnFrame, OnTick and the collision callbacks, and a
 * Behaviour's Reflect() describes the fields the Inspector shows and the map
 * saves. Register each script class with `MERCURY_SCRIPT(Type)`.
 */
#ifndef MERCURY_SCRIPTING_BEHAVIOUR_H
#define MERCURY_SCRIPTING_BEHAVIOUR_H

#include <memory>
#include <string>
#include <type_traits>

#include "GLFW/glfw3.h"
#include "debugger/debugger.h"
#include "input/input_actions.h"
#include "input/input_manager.h"
#include "math/mathf.h"
#include "math/time.h"
#include "scene/map_scene.h"
#include "scripting/event.h"
#include "scripting/reflection.h"
#include "scripting/type_registry.h"
#include "storage/user_storage.h"
#include "ui/data_source.h"
#include "ui/ui_document.h"

namespace Mercury {

/**
 * @brief Base class for gameplay behaviour
 *
 * A Behaviour is a component that receives lifecycle callbacks from
 * @ref MapScene. Derive from this class in C++ and register it with
 * `MERCURY_SCRIPT(Type)` so maps and the Inspector can attach it.
 *
 * The callback order is:
 * 1. `Awake()` once, as soon as the object exists.
 * 2. `OnEnable()` when the script becomes enabled on an active object.
 * 3. `OnStart()` before the first tick/frame.
 * 4. `OnFrame(dt)` every rendered frame, then `OnLateFrame(dt)`.
 * 5. `OnTick(dt)` at the project's fixed rate, before physics.
 * 6. Collision and trigger callbacks at the start of a tick.
 * 7. `OnDisable()` / `OnDestroy()` when it stops or is removed.
 *
 * @par Example
 * @code{.cpp}
 * class Spinner : public Mercury::Behaviour {
 *  public:
 *   void OnFrame(double dt) override {
 *     GetTransform().ChangeRotate({0.0f, float(90.0 * dt), 0.0f});
 *   }
 * };
 * @endcode
 *
 * @see Mercury::GameObject, Mercury::MapScene, Mercury::Reflector
 */
class Behaviour {
 public:
  virtual ~Behaviour() {
    if (lifetime_) *lifetime_ = false;
    lifetime_.reset();
  }

  // List the fields the editor can change. Called before OnStart.
  virtual void Reflect(Reflector&) {}
  // Extra values UI bindings may read or write, without saving them or
  // showing them in the Inspector (Unity's [CreateProperty]):
  //   r.Field("score", score_);
  //   r.Property("time", [this] { return mtext::Variant(FormatTime()); });
  virtual void ReflectData(Reflector&) {}
  // Methods an Event saved in the map may call (see scripting/event.h).
  virtual void ReflectMethods(MethodReflector&) {}

  // As soon as the object exists (every object of a loaded map exists by
  // then), even if this script is disabled.
  virtual void Awake() {}
  // Whenever the script becomes enabled on an active object, and right after
  // Awake if it starts that way.
  virtual void OnEnable() {}
  virtual void OnDisable() {}
  // Before the first tick or frame the script is enabled for.
  virtual void OnStart() {}
  // Every rendered frame. dt in seconds. Player-facing UI belongs in a
  // UIDocument.
  virtual void OnFrame(double dt) {}
  // Every frame after every script's OnFrame (Unity's LateUpdate).
  virtual void OnLateFrame(double dt) {}
  // Every fixed tick (the project's tick rate, 60 per second by default),
  // before physics runs. dt in seconds.
  virtual void OnTick(double dt) {}
  // Collisions and triggers are reported at the start of the next tick.
  virtual void OnCollisionEnter(GameObject other) {}
  virtual void OnCollisionStay(GameObject other) {}
  virtual void OnCollisionLeave(GameObject other) {}
  virtual void OnTriggerEnter(GameObject other) {}
  virtual void OnTriggerStay(GameObject other) {}
  virtual void OnTriggerExit(GameObject other) {}
  virtual void OnDestroy() {}

  GameObject GetGameObject() const { return {scene_, entity_}; }
  kEntityId GetEntity() const { return entity_; }
  Transform& GetTransform() const;
  Transform* TryGetTransform() const;
  ComponentRef<Transform> GetTransformRef() const;
  MapScene& GetScene() const { return *scene_; }
  // The name this script was registered under.
  const std::string& GetTypeName() const { return type_name_; }

  // Behaviour.enabled: disabled scripts get no OnStart/OnFrame/OnTick.
  bool IsEnabled() const { return enabled_; }
  void SetEnabled(bool enabled);
  bool IsActiveAndEnabled() const;

  template <typename T>
  T* GetComponent() const {
    return GetGameObject().GetComponent<T>();
  }
  template <typename T>
  ComponentRef<T> GetComponentRef() const {
    return GetGameObject().GetComponentRef<T>();
  }
  template <typename B>
  B* GetBehaviour() const {
    return GetGameObject().GetBehaviour<B>();
  }
  template <typename B>
  BehaviourRef<B> GetBehaviourRef() const {
    return GetGameObject().GetBehaviourRef<B>();
  }
  // Weak lifetime-checked handle to this script.
  BehaviourRef<Behaviour> GetSelfRef() const {
    return BehaviourRef<Behaviour>(const_cast<Behaviour*>(this), lifetime_);
  }

  // Find another object by its path from the map root, e.g. "Walls/Left".
  GameObject Find(std::string_view path) const {
    return scene_ ? scene_->Find(path) : GameObject{};
  }
  GameObject FindWithTag(std::string_view tag) const {
    return scene_ ? scene_->FindWithTag(tag) : GameObject{};
  }
  GameObject Get(const NodeRef& ref) const;
  // Removes an object (and its children) at the end of this tick or frame.
  void Destroy(GameObject object) const {
    if (scene_) scene_->Destroy(object);
  }
  // Copies a .mprefab into the scene (Unity's Object.Instantiate).
  GameObject Instantiate(const AssetRef& prefab, glm::vec3 position,
                         glm::quat rotation, GameObject parent = {}) const {
    return scene_ ? scene_->InstantiatePrefab(prefab.path, position, rotation,
                                              parent)
                  : GameObject{};
  }

  GameObject GetParent() const { return GetGameObject().GetParent(); }
  std::vector<GameObject> GetChildren() const {
    return GetGameObject().GetChildren();
  }

  void AddForce(glm::vec3 force, ForceMode mode = ForceMode::kForce) const {
    GetGameObject().AddForce(force, mode);
  }
  void AddTorque(glm::vec3 torque, ForceMode mode = ForceMode::kForce) const {
    GetGameObject().AddTorque(torque, mode);
  }

  bool IsKeyPressed(Key key) const;
  bool IsKeyJustPressed(Key key) const;
  // The project's input actions (Unity's Input System), e.g.
  // GetInputActions()->Find("Player/Jump").
  InputActionAsset* GetInputActions() const;

  // The UIDocument on this object, if it has one.
  UIDocument* GetDocument() const { return GetComponent<UIDocument>(); }
  // True while the pointer is over in-game UI (so clicks are meant for it).
  bool IsPointerOverUI() const {
    return scene_ && scene_->GetUI().IsPointerOverUI();
  }
  // This script as a data source for UI bindings: fields from Reflect()
  // and ReflectData() become binding paths.
  //   GetDocument()->rootVisualElement()->SetDataSource(AsDataSource());
  std::shared_ptr<UI::IDataSource> AsDataSource() {
    return std::make_shared<UI::ReflectedDataSource>(
        [this](Reflector& r) {
          Reflect(r);
          ReflectData(r);
        },
        lifetime_);
  }
  PhysicsEngine& Physics() const { return scene_->Physics(); }
  AssetDatabase& Assets() const { return scene_->Assets(); }
  AudioSystem* Audio() const { return scene_ ? scene_->GetAudio() : nullptr; }
  void Quit() const {
    if (scene_) scene_->QuitScene();
  }
  // Replaces the scene with another map at the start of the next frame,
  // e.g. LoadMap("res://maps/level2.mmap").
  void LoadMap(std::string res_path) const {
    if (scene_) scene_->LoadMap(std::move(res_path));
  }

  // Weak lifetime token exposed for BehaviourRef creation.
  std::weak_ptr<const bool> GetLifetimeToken() const { return lifetime_; }

 private:
  friend class MapScene;
  MapScene* scene_ = nullptr;
  kEntityId entity_ = entt::null;
  std::string type_name_;
  bool enabled_ = true;
  bool awoken_ = false;
  bool started_ = false;
  // OnEnable has run without a matching OnDisable.
  bool enable_called_ = false;
  // Guarantees OnDestroy runs at most once even under re-entrant teardown.
  bool destroy_called_ = false;
  // Expires with the script so BehaviourRef and AsDataSource() stop
  // dereferencing it immediately upon destruction.
  std::shared_ptr<bool> lifetime_ = std::make_shared<bool>(true);
};

/**
 * @brief Give a registered script type the same field access built-ins have
 *
 * Script components live in MapScene's behaviour list, not as reflected
 * structs on the entity. Without these callbacks TypeRegistry can describe a
 * script and attach it to a node, but the script API's Component.GetField /
 * HasComponent and runtime snapshots cannot read or write its fields.
 *
 * The name is captured by value: the ComponentInfo these closures belong to
 * is moved into the registry after this call.
 */
inline void AttachBehaviourAccessors(ComponentInfo& info) {
  const std::string name = info.name;
  info.has = [name](MapScene& scene, kEntityId entity) {
    for (Behaviour* behaviour : scene.GetBehaviours(entity)) {
      if (behaviour->GetTypeName() == name) return true;
    }
    return false;
  };
  info.get_field = [name](MapScene& scene, kEntityId entity,
                          std::string_view field, mtext::Variant* out) {
    for (Behaviour* behaviour : scene.GetBehaviours(entity)) {
      if (behaviour->GetTypeName() != name) continue;
      auto reflector = Reflector::Get(field, out);
      behaviour->Reflect(reflector);
      return reflector.Found();
    }
    return false;
  };
  info.set_field = [name](MapScene& scene, kEntityId entity,
                          std::string_view field, const mtext::Variant& in) {
    for (Behaviour* behaviour : scene.GetBehaviours(entity)) {
      if (behaviour->GetTypeName() != name) continue;
      auto reflector = Reflector::Set(field, in);
      behaviour->Reflect(reflector);
      return reflector.Applied();
    }
    return false;
  };
}

template <typename B>
B* GameObject::GetBehaviour() const {
  if (!IsValid()) return nullptr;
  for (Behaviour* behaviour : scene_->GetBehaviours(entity_)) {
    if (auto typed = dynamic_cast<B*>(behaviour)) return typed;
  }
  return nullptr;
}

template <typename B>
BehaviourRef<B> GameObject::GetBehaviourRef() const {
  if (!IsValid()) return {};
  for (Behaviour* behaviour : scene_->GetBehaviours(entity_)) {
    if (auto typed = dynamic_cast<B*>(behaviour)) {
      return BehaviourRef<B>(typed, behaviour->GetLifetimeToken());
    }
  }
  return {};
}

template <typename B>
std::vector<B*> MapScene::FindObjectsOfType() {
  std::vector<B*> result;
  for (kEntityId entity : entities_) {
    if (!IsActiveInHierarchy(entity)) continue;
    for (Behaviour* behaviour : GetBehaviours(entity)) {
      if (auto typed = dynamic_cast<B*>(behaviour)) result.push_back(typed);
    }
  }
  return result;
}

template <typename B>
std::vector<BehaviourRef<B>> MapScene::FindObjectRefsOfType() {
  std::vector<BehaviourRef<B>> result;
  for (kEntityId entity : entities_) {
    if (!IsActiveInHierarchy(entity)) continue;
    for (Behaviour* behaviour : GetBehaviours(entity)) {
      if (auto typed = dynamic_cast<B*>(behaviour)) {
        result.emplace_back(typed, behaviour->GetLifetimeToken());
      }
    }
  }
  return result;
}

template <typename B>
inline BehaviourRef<B> MakeBehaviourRef(B* behaviour) {
  static_assert(std::is_base_of_v<Behaviour, B>,
                "MakeBehaviourRef requires a Mercury::Behaviour subclass");
  if (!behaviour) return {};
  return BehaviourRef<B>(behaviour, behaviour->GetLifetimeToken());
}

/**
 * @brief Register a C++ Behaviour subclass so maps can use it by name
 *
 * Use through MERCURY_SCRIPT(Type) in the script's .cc file. The type must
 * derive from @ref Behaviour and be default-constructible. Fields listed in
 * `Reflect` become Inspector fields and are saved in the map; methods listed
 * in `ReflectMethods` can be called by Events.
 *
 * Registration is normally a static initializer, so it happens before `main`
 * and before any map is loaded. Native scripts live as long as the executable.
 *
 * @par Example
 * @code{.cpp}
 * class Spinner : public Mercury::Behaviour {
 *  public:
 *   void Reflect(Mercury::Reflector& r) override {
 *     r.Field("speed", speed).Tooltip("Degrees per second");
 *   }
 *   void OnFrame(double dt) override {
 *     GetTransform().ChangeRotate({0.0f, float(speed * dt), 0.0f});
 *   }
 *   float speed = 90.0f;
 * };
 *
 * MERCURY_SCRIPT(Spinner);
 * @endcode
 *
 * The map uses the registered name:
 * @code{.toml}
 * [[component]]
 * node = "Cube"
 * type = "Spinner"
 * [component.props]
 * speed = 45.0
 * @endcode
 *
 * @return true, so the macro can initialize a variable with it.
 * @see RegisterDataAsset, Mercury::TypeRegistry
 */
template <typename T>
bool RegisterScriptInto(TypeRegistry& registry, const char* name,
                        bool native_script = true) {
  static_assert(std::is_base_of_v<Behaviour, T>,
                "MERCURY_SCRIPT types must derive from Mercury::Behaviour");
  ComponentInfo info;
  info.name = name;
  info.category = "Scripts";
  info.is_script = true;
  info.native_script = native_script;
  info.from_game = true;
  {
    T instance{};
    auto reflector = Reflector::Describe();
    instance.Reflect(reflector);
    info.fields = reflector.GetFields();
    MethodReflector methods;
    instance.ReflectMethods(methods);
    for (const auto& method : methods.GetMethods()) {
      info.methods.push_back({method.name, ArgTypeName(method.arg)});
    }
  }
  info.attach = [name = std::string(name)](
                    MapScene& scene, kEntityId entity,
                    const mtext::PropertyList& properties) {
    auto behaviour = std::make_unique<T>();
    auto reflector = Reflector::Read(properties);
    behaviour->Reflect(reflector);
    LogReflectionWarnings(reflector,
                          scene.GetGameObject(entity).GetPath() + "." + name);
    scene.AddBehaviour(entity, std::move(behaviour), name);
  };
  AttachBehaviourAccessors(info);
  registry.RegisterComponent(std::move(info));
  return true;
}

template <typename T>
bool RegisterScript(const char* name) {
  return RegisterScriptInto<T>(TypeRegistry::Instance(), name, true);
}

/**
 * @brief Register a reflected C++ struct as a `.masset` type
 *
 * Load it with `Assets().LoadAs<T>(path)` (similar to Unity's
 * ScriptableObject).
 *
 * @par Example
 * @code{.cpp}
 * struct WaveSettings {
 *   float amplitude = 1.0f;
 *   float frequency = 0.5f;
 *   void Reflect(Mercury::Reflector& r) {
 *     r.Field("amplitude", amplitude);
 *     r.Field("frequency", frequency);
 *   }
 * };
 *
 * MERCURY_DATA_ASSET(WaveSettings);
 * @endcode
 *
 * @see RegisterScript, Mercury::AssetDatabase
 */
template <typename T>
bool RegisterDataAsset(const char* name, const char* description = "") {
  AssetTypeInfo info;
  info.name = name;
  info.description = description;
  info.fields = DescribeFields<T>();
  info.from_game = true;
  info.native_asset = true;
  TypeRegistry::Instance().RegisterAssetType(std::move(info));
  return true;
}

}  // namespace Mercury

/**
 * @brief Register a C++ Behaviour so maps can use it by name
 * @param Type A class deriving from Mercury::Behaviour
 *
 * Put this in the script's .cc file. It runs at static initialization time.
 */
#define MERCURY_SCRIPT(Type)                                    \
  [[maybe_unused]] static const bool mercury_script_##Type##_ = \
      ::Mercury::RegisterScript<Type>(#Type)

/**
 * @brief Register a C++ reflected struct as a `.masset` asset type
 * @param Type A struct with a `void Reflect(Mercury::Reflector&)` method
 */
#define MERCURY_DATA_ASSET(Type)                                    \
  [[maybe_unused]] static const bool mercury_data_asset_##Type##_ = \
      ::Mercury::RegisterDataAsset<Type>(#Type)

#endif  // MERCURY_SCRIPTING_BEHAVIOUR_H
