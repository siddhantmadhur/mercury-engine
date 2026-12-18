// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

/*
 * safe_refs.h
 *
 * Safe, lifetime-checked handles for C++ gameplay scripts (Behaviour / System).
 *
 * Raw pointers returned by GetComponent<T>(), GetBehaviour<B>(),
 * GetTransform(), and FindObjectsOfType<B>() become dangling when an entity is
 * destroyed, a component is removed, an EnTT storage pool reallocates, or a
 * map/scene is torn down. Store the handles below across frames instead:
 *
 *   Mercury::BehaviourRef<Ball> ball_;      // expires when Ball is destroyed
 *   Mercury::ComponentRef<Transform> tr_;   // re-resolves safely by entity id
 *   Mercury::AssetHandle<Model> model_;     // weak handle to a cached asset
 */
#ifndef MERCURY_SCRIPTING_SAFE_REFS_H
#define MERCURY_SCRIPTING_SAFE_REFS_H

#include <cassert>
#include <cstddef>
#include <memory>
#include <string>
#include <type_traits>
#include <utility>

#include "globals.h"

namespace Mercury {

class Behaviour;
class GameObject;
class MapScene;

// Returns true when `token` points to a live owner whose alive flag is true.
inline bool IsAliveToken(const std::weak_ptr<const bool>& token) noexcept {
  if (auto alive = token.lock()) {
    return *alive;
  }
  return false;
}

// Returns true when `weak` is associated with a control block (even if that
// control block has already expired). Distinguishes "no token provided" (`{}`)
// from "token provided, but its owner is already destroyed".
template <typename T>
inline bool HasControlBlock(const std::weak_ptr<T>& weak) noexcept {
  const std::weak_ptr<T> empty{};
  return weak.owner_before(empty) || empty.owner_before(weak);
}

/**
 * @brief Weak lifetime-checked handle to a Mercury::Behaviour
 *
 * Storing a BehaviourRef<B> across frames instead of a raw B* guarantees that
 * IsValid() / Get() become false / nullptr as soon as the behaviour begins
 * destruction or its owning entity/scene is torn down.
 */
template <typename B>
class BehaviourRef {
 public:
  BehaviourRef() = default;
  BehaviourRef(std::nullptr_t) noexcept {}

  // Converting constructor (e.g. BehaviourRef<Derived> -> BehaviourRef<Base>).
  template <typename D>
    requires std::is_convertible_v<D*, B*>
  BehaviourRef(const BehaviourRef<D>& other) noexcept
      : ptr_(other.ptr_), lifetime_(other.lifetime_) {}

  template <typename D>
    requires std::is_convertible_v<D*, B*>
  BehaviourRef(BehaviourRef<D>&& other) noexcept
      : ptr_(other.ptr_), lifetime_(std::move(other.lifetime_)) {
    other.ptr_ = nullptr;
  }

  // True while the referenced behaviour is still alive.
  bool IsValid() const noexcept {
    return ptr_ != nullptr && IsAliveToken(lifetime_);
  }
  explicit operator bool() const noexcept { return IsValid(); }

  // Returns the live pointer, or nullptr if the behaviour was destroyed.
  B* Get() const noexcept { return IsValid() ? ptr_ : nullptr; }
  B* TryGet() const noexcept { return Get(); }

  // Pointer-like access. Always returns nullptr when expired (check IsValid()
  // or `if (ref)` before dereferencing).
  B* operator->() const noexcept {
    assert(IsValid() && "Dereferencing an expired BehaviourRef");
    return Get();
  }
  B& operator*() const noexcept {
    assert(IsValid() && "Dereferencing an expired BehaviourRef");
    return *Get();
  }

  // Invokes `fn(*ptr)` only when the behaviour is still alive. Returns true if
  // invoked, false if expired.
  template <typename Fn>
  bool With(Fn&& fn) const {
    if (B* ptr = Get()) {
      std::forward<Fn>(fn)(*ptr);
      return true;
    }
    return false;
  }

  void Reset() noexcept {
    ptr_ = nullptr;
    lifetime_.reset();
  }

  bool operator==(const BehaviourRef& other) const noexcept {
    const B* a = Get();
    const B* b = other.Get();
    return a == b;
  }
  bool operator==(std::nullptr_t) const noexcept { return !IsValid(); }

  // Internal/factory constructor used by Behaviour/GameObject/MakeBehaviourRef.
  BehaviourRef(B* ptr, std::weak_ptr<const bool> lifetime) noexcept
      : ptr_(ptr), lifetime_(std::move(lifetime)) {}

 private:
  template <typename>
  friend class BehaviourRef;

  B* ptr_ = nullptr;
  std::weak_ptr<const bool> lifetime_;
};

/**
 * @brief Generational, scene-lifetime-checked handle to a component on a node
 *
 * Unlike a raw T*, a ComponentRef<T> re-resolves from the scene's registry on
 * every Get(), so it stays safe across:
 *   - EnTT component storage reallocation / swap-and-pop
 *   - Component removal (RemoveComponent)
 *   - Entity destruction (and slot reuse, via generational entt::entity)
 *   - MapScene teardown
 */
template <typename T>
class ComponentRef {
 public:
  ComponentRef() = default;
  ComponentRef(std::nullptr_t) noexcept {}
  ComponentRef(MapScene* scene, std::weak_ptr<const bool> scene_alive,
               kEntityId entity) noexcept
      : scene_(scene), scene_alive_(std::move(scene_alive)), entity_(entity) {}

  bool IsValid() const noexcept { return Get() != nullptr; }
  explicit operator bool() const noexcept { return IsValid(); }

  // Defined in map_scene.h once MapScene is complete.
  T* Get() const noexcept;
  T* TryGet() const noexcept { return Get(); }

  kEntityId GetEntity() const noexcept { return entity_; }
  MapScene* GetScene() const noexcept {
    return IsAliveToken(scene_alive_) ? scene_ : nullptr;
  }

  // Invokes `fn(*component)` only when the entity and component still exist.
  template <typename Fn>
  bool With(Fn&& fn) const {
    if (T* ptr = Get()) {
      std::forward<Fn>(fn)(*ptr);
      return true;
    }
    return false;
  }

  void Reset() noexcept {
    scene_ = nullptr;
    scene_alive_.reset();
    entity_ = entt::null;
  }

  bool operator==(const ComponentRef& other) const noexcept {
    return GetScene() == other.GetScene() && entity_ == other.entity_;
  }
  bool operator==(std::nullptr_t) const noexcept { return !IsValid(); }

 private:
  MapScene* scene_ = nullptr;
  std::weak_ptr<const bool> scene_alive_;
  kEntityId entity_ = entt::null;
};

/**
 * @brief Weak handle to a cached/shared asset with its originating res:// path
 *
 * Prevents dangling raw pointers when an asset cache evicts or reloads an
 * asset while a script holds onto it. Call Lock() to obtain a temporary
 * std::shared_ptr<const T> that keeps the asset alive for the duration of use.
 */
template <typename T>
class AssetHandle {
 public:
  AssetHandle() = default;
  template <typename U>
    requires std::is_convertible_v<U*, const T*>
  AssetHandle(std::string res_path, const std::shared_ptr<U>& asset)
      : path_(std::move(res_path)), asset_(asset) {}
  template <typename U>
    requires std::is_convertible_v<U*, const T*>
  AssetHandle(std::string res_path, const std::weak_ptr<U>& asset)
      : path_(std::move(res_path)), asset_(asset) {}

  bool IsValid() const noexcept { return !asset_.expired(); }
  explicit operator bool() const noexcept { return IsValid(); }
  std::shared_ptr<const T> Lock() const noexcept { return asset_.lock(); }
  const std::string& GetPath() const noexcept { return path_; }

  void Reset() noexcept {
    path_.clear();
    asset_.reset();
  }

 private:
  std::string path_;
  std::weak_ptr<const T> asset_;
};

}  // namespace Mercury

#endif  // MERCURY_SCRIPTING_SAFE_REFS_H
