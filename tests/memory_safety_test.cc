// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#include <gtest/gtest.h>

#include <memory>
#include <string>
#include <vector>

#include "audio/audio_system.h"
#include "components/components.h"
#include "debugger/profiler.h"
#include "physics_engine/physics_engine.h"
#include "pobject/manager.h"
#include "properties/mesh.h"
#include "properties/vfs_io_system.h"
#include "scene/map_scene.h"
#include "scripting/behaviour.h"
#include "scripting/event.h"
#include "scripting/reflection.h"
#include "scripting/safe_refs.h"
#include "scripting/system.h"
#include "ui/data_source.h"
#include "ui/ui_system.h"

namespace {

using Mercury::AssetHandle;
using Mercury::Behaviour;
using Mercury::BehaviourRef;
using Mercury::ComponentRef;
using Mercury::GameObject;
using Mercury::HasControlBlock;
using Mercury::Map;
using Mercury::MapScene;
using Mercury::Mesh;
using Mercury::PObjectManager;
using Mercury::Reflector;
using Mercury::Transform;

class CountingBehaviour : public Behaviour {
 public:
  explicit CountingBehaviour(int* destroy_count = nullptr,
                             int* frame_count = nullptr)
      : destroy_count_(destroy_count), frame_count_(frame_count) {}

  void OnFrame(double) override {
    if (frame_count_) (*frame_count_)++;
    if (destroy_self_on_frame_) {
      destroy_self_on_frame_ = false;
      Destroy(GetGameObject());
    }
  }

  void OnDestroy() override {
    if (destroy_count_) (*destroy_count_)++;
  }

  int value = 42;
  bool destroy_self_on_frame_ = false;

 private:
  int* destroy_count_ = nullptr;
  int* frame_count_ = nullptr;
};

class DestroyOtherBehaviour : public Behaviour {
 public:
  explicit DestroyOtherBehaviour(GameObject target = {}) : target_(target) {}

  void SetTarget(GameObject target) { target_ = target; }
  void SetTargetRef(BehaviourRef<CountingBehaviour> ref) { ref_ = ref; }

  void OnTick(double) override {
    if (target_.IsValid()) {
      Destroy(target_);
    }
  }

  int seen_value = -1;
  void OnLateFrame(double) override {
    if (auto* b = ref_.Get()) {
      seen_value = b->value;
    } else {
      seen_value = -999;
    }
  }

 private:
  GameObject target_;
  BehaviourRef<CountingBehaviour> ref_;
};

Map MakeEmptyMap() {
  Map map;
  return map;
}

TEST(MemorySafetyTest, BehaviourRefExpiresOnEntityDestroyAndClearMap) {
  auto scene = std::make_unique<MapScene>(nullptr, MapScene::Mode::kPlay);
  scene->Instantiate(MakeEmptyMap());
  scene->OnStart();

  int destroy_count = 0;
  GameObject obj = scene->CreateGameObject("Actor");
  auto script = std::make_unique<CountingBehaviour>(&destroy_count);
  script->value = 77;
  scene->AddBehaviour(obj.GetEntity(), std::move(script), "CountingBehaviour");
  scene->AwakeBehaviours();

  BehaviourRef<CountingBehaviour> ref =
      obj.GetBehaviourRef<CountingBehaviour>();
  ASSERT_TRUE(ref.IsValid());
  ASSERT_TRUE(static_cast<bool>(ref));
  EXPECT_EQ(ref.Get()->value, 77);

  // Converting constructor to base class works.
  BehaviourRef<Behaviour> base_ref = ref;
  EXPECT_TRUE(base_ref.IsValid());
  EXPECT_EQ(base_ref.Get(), static_cast<Behaviour*>(ref.Get()));

  int visited = 0;
  EXPECT_TRUE(ref.With([&](CountingBehaviour& b) { visited = b.value; }));
  EXPECT_EQ(visited, 77);

  // Destroy entity and flush pending destroys.
  scene->Destroy(obj);
  scene->OnFrame(16.0);

  EXPECT_EQ(destroy_count, 1);
  EXPECT_FALSE(ref.IsValid());
  EXPECT_EQ(ref.Get(), nullptr);
  EXPECT_EQ(ref, nullptr);
  EXPECT_FALSE(base_ref.IsValid());
  EXPECT_FALSE(ref.With([&](CountingBehaviour&) { visited = -1; }));
  EXPECT_EQ(visited, 77);

  // Also test expiration on ClearMap.
  GameObject obj2 = scene->CreateGameObject("Actor2");
  scene->AddBehaviour(obj2.GetEntity(),
                      std::make_unique<CountingBehaviour>(&destroy_count),
                      "CountingBehaviour");
  scene->AwakeBehaviours();
  auto ref2 = obj2.GetBehaviourRef<CountingBehaviour>();
  ASSERT_TRUE(ref2.IsValid());
  scene->ClearMap();
  EXPECT_FALSE(ref2.IsValid());
  EXPECT_EQ(ref2.Get(), nullptr);
  EXPECT_EQ(destroy_count, 2);

  // Null factory helper.
  EXPECT_FALSE(Mercury::MakeBehaviourRef<CountingBehaviour>(nullptr).IsValid());
}

TEST(MemorySafetyTest, BehaviourAndGameObjectHandlesOutliveScene) {
  GameObject saved_obj;
  BehaviourRef<CountingBehaviour> saved_beh;
  ComponentRef<Transform> saved_tr;
  Mercury::Event saved_event;
  Mercury::MeshRenderer copied_mesh;
  Mercury::SpriteRenderer copied_sprite;
  Mercury::TextMesh copied_text;

  {
    auto scene = std::make_unique<MapScene>(nullptr, MapScene::Mode::kPlay);
    scene->Instantiate(MakeEmptyMap());
    scene->OnStart();

    saved_obj = scene->CreateGameObject("Survivor");
    saved_tr = saved_obj.GetTransformRef();
    scene->AddBehaviour(saved_obj.GetEntity(),
                        std::make_unique<CountingBehaviour>(),
                        "CountingBehaviour");
    scene->AwakeBehaviours();
    saved_beh = saved_obj.GetBehaviourRef<CountingBehaviour>();
    saved_event.Bind(scene.get());
    saved_event.calls.push_back(
        {{"Survivor"}, "CountingBehaviour", "Noop", {}});

    scene->AddComponent(saved_obj, "MeshRenderer");
    scene->AddComponent(saved_obj, "SpriteRenderer");
    scene->AddComponent(saved_obj, "TextMesh");
    copied_mesh = *saved_obj.GetComponent<Mercury::MeshRenderer>();
    copied_sprite = *saved_obj.GetComponent<Mercury::SpriteRenderer>();
    copied_text = *saved_obj.GetComponent<Mercury::TextMesh>();

    ASSERT_TRUE(saved_obj.IsValid());
    ASSERT_TRUE(saved_beh.IsValid());
    ASSERT_TRUE(saved_tr.IsValid());
  }

  // Scene is completely destroyed — none of these may dereference freed memory.
  EXPECT_FALSE(saved_obj.IsValid());
  EXPECT_EQ(saved_obj.GetScene(), nullptr);
  EXPECT_EQ(saved_obj.GetTransform(), nullptr);
  EXPECT_EQ(saved_obj.GetComponent<Transform>(), nullptr);
  EXPECT_EQ(saved_obj.GetBehaviour<CountingBehaviour>(), nullptr);
  EXPECT_EQ(saved_obj.GetName(), "");
  EXPECT_EQ(saved_obj.GetPath(), "");
  saved_obj.SetActive(false);
  saved_obj.Destroy();

  EXPECT_FALSE(saved_beh.IsValid());
  EXPECT_EQ(saved_beh.Get(), nullptr);

  EXPECT_FALSE(saved_tr.IsValid());
  EXPECT_EQ(saved_tr.Get(), nullptr);
  EXPECT_EQ(saved_tr.GetScene(), nullptr);

  int listener_called = 0;
  saved_event.AddListener([&] { listener_called++; });
  saved_event.Invoke();
  EXPECT_EQ(listener_called, 1);

  copied_mesh.SetVisible(false);
  copied_mesh.SetColor({0.2f, 0.3f, 0.4f, 1.0f});
  copied_mesh.SetModel("res://missing.glb");
  copied_sprite.SetVisible(false);
  copied_sprite.SetColor({0.5f, 0.5f, 0.5f, 1.0f});
  copied_sprite.SetSortingOrder(3);
  copied_text.SetText("after scene teardown");
  copied_text.SetColor({1.0f, 0.0f, 0.0f, 1.0f});
}

TEST(MemorySafetyTest, ComponentRefSurvivesPoolGrowthRemovalAndSlotReuse) {
  auto scene = std::make_unique<MapScene>(nullptr, MapScene::Mode::kPlay);
  scene->Instantiate(MakeEmptyMap());
  scene->OnStart();

  GameObject target = scene->CreateGameObject("Target");
  scene->AddComponent(target, "PointLight");
  ComponentRef<Mercury::PointLight> light_ref =
      target.GetComponentRef<Mercury::PointLight>();
  ASSERT_TRUE(light_ref.IsValid());
  light_ref.Get()->intensity = 9.5f;

  // Force EnTT storage reallocation by adding many entities with PointLight.
  std::vector<GameObject> others;
  for (int i = 0; i < 256; ++i) {
    GameObject g = scene->CreateGameObject("L" + std::to_string(i));
    scene->AddComponent(g, "PointLight");
    others.push_back(g);
  }
  ASSERT_TRUE(light_ref.IsValid());
  EXPECT_FLOAT_EQ(light_ref.Get()->intensity, 9.5f);

  // Removing the component invalidates ComponentRef immediately.
  scene->RemoveComponent(target, "PointLight");
  EXPECT_FALSE(light_ref.IsValid());
  EXPECT_EQ(light_ref.Get(), nullptr);

  // Generational check on entity destruction + slot reuse.
  ComponentRef<Transform> tr_ref = target.GetTransformRef();
  ASSERT_TRUE(tr_ref.IsValid());
  scene->Destroy(target);
  scene->OnFrame(16.0);
  EXPECT_FALSE(tr_ref.IsValid());

  // Spawn new objects to encourage EnTT entity slot reuse.
  for (int i = 0; i < 16; ++i) {
    scene->CreateGameObject("Reuse" + std::to_string(i));
  }
  EXPECT_FALSE(tr_ref.IsValid());
  EXPECT_EQ(tr_ref.Get(), nullptr);
}

TEST(MemorySafetyTest, AssetHandleTracksWeakLifetime) {
  struct DummyAsset {
    int id = 0;
  };
  auto asset = std::make_shared<DummyAsset>();
  asset->id = 123;
  AssetHandle<DummyAsset> handle("res://dummy.asset", asset);
  EXPECT_TRUE(handle.IsValid());
  EXPECT_EQ(handle.GetPath(), "res://dummy.asset");
  {
    auto locked = handle.Lock();
    ASSERT_NE(locked, nullptr);
    EXPECT_EQ(locked->id, 123);
  }
  asset.reset();
  EXPECT_FALSE(handle.IsValid());
  EXPECT_EQ(handle.Lock(), nullptr);
  handle.Reset();
  EXPECT_TRUE(handle.GetPath().empty());
}

TEST(MemorySafetyTest, ReflectedDataSourceRejectsAlreadyExpiredWeakToken) {
  std::weak_ptr<void> expired;
  {
    auto owner = std::make_shared<int>(1);
    expired = owner;
  }
  ASSERT_TRUE(expired.expired());
  EXPECT_TRUE(HasControlBlock(expired));

  int calls = 0;
  Mercury::UI::ReflectedDataSource src(
      [&](Reflector& r) {
        calls++;
        int x = 5;
        r.Field("x", x);
      },
      expired);

  EXPECT_FALSE(src.GetValue("x").has_value());
  EXPECT_FALSE(src.SetValue("x", 99));
  EXPECT_EQ(calls, 0);

  // Empty weak_ptr still means "untracked lifetime".
  int live_x = 5;
  Mercury::UI::ReflectedDataSource untracked(
      [&](Reflector& r) { r.Field("x", live_x); });
  auto val = untracked.GetValue("x");
  ASSERT_TRUE(val.has_value());
  EXPECT_EQ(val->ToInt().value_or(0), 5);
}

TEST(MemorySafetyTest, AudioAndPhysicsComponentBackPointersExpireSafely) {
  Mercury::AudioSource copied_audio;
  {
    Mercury::AudioSystem audio;
    ASSERT_TRUE(audio.Initialize(
        [](std::string_view p) { return std::string(p); }, /*no_device=*/true));
    copied_audio.audio_ = &audio;
    copied_audio.audio_alive_ = audio.GetAliveToken();
    copied_audio.source_ = audio.CreateSource();
    copied_audio.SetVolume(0.5f);
  }
  // AudioSystem is destroyed; calling AudioSource methods must be a safe no-op.
  copied_audio.Play();
  copied_audio.Stop();
  copied_audio.SetVolume(0.2f);
  EXPECT_FALSE(copied_audio.IsPlaying());
  EXPECT_FLOAT_EQ(copied_audio.GetTime(), 0.0f);

  Mercury::CharacterController copied_cc;
  {
    PObjectManager objects;
    Mercury::PhysicsEngine physics(objects);
    physics.Initialize();
    copied_cc.physics_ = &physics;
    copied_cc.physics_alive_ = physics.GetAliveToken();
    copied_cc.entity_ = objects.NewObject();
  }
  // PhysicsEngine is destroyed; calling CharacterController methods is safe.
  EXPECT_EQ(copied_cc.Move({1.0f, 0.0f, 0.0f}), 0u);
  EXPECT_FALSE(copied_cc.IsGrounded());
  copied_cc.SetHeight(3.0f);
  copied_cc.SetRadius(0.75f);
}

TEST(MemorySafetyTest, UnattachedBehaviourMethodsDoNotCrash) {
  CountingBehaviour detached;
  EXPECT_FALSE(detached.GetGameObject().IsValid());
  EXPECT_EQ(detached.TryGetTransform(), nullptr);
  EXPECT_FALSE(detached.GetTransformRef().IsValid());
  EXPECT_FALSE(detached.GetComponentRef<Transform>().IsValid());
  EXPECT_FALSE(detached.GetBehaviourRef<CountingBehaviour>().IsValid());
  EXPECT_TRUE(detached.GetSelfRef().IsValid());
  EXPECT_FALSE(detached.Find("Anything").IsValid());
  EXPECT_FALSE(detached.FindWithTag("Player").IsValid());
  EXPECT_FALSE(detached.Get({"Other"}).IsValid());
  EXPECT_FALSE(
      detached.Instantiate({"res://missing.mprefab"}, {}, {}).IsValid());
  EXPECT_FALSE(detached.IsKeyPressed(GLFW_KEY_SPACE));
  EXPECT_FALSE(detached.IsKeyJustPressed(GLFW_KEY_SPACE));
  EXPECT_FALSE(detached.IsPointerOverUI());
  EXPECT_EQ(detached.Audio(), nullptr);
  detached.Destroy({});
  detached.Quit();
  detached.LoadMap("res://next.mmap");
}

TEST(MemorySafetyTest, DestroyMidFrameAndDoubleDestroyCallOnDestroyOnce) {
  auto scene = std::make_unique<MapScene>(nullptr, MapScene::Mode::kPlay);
  scene->Instantiate(MakeEmptyMap());
  scene->OnStart();

  int destroy_count = 0;
  int frame_count = 0;
  GameObject self_obj = scene->CreateGameObject("SelfDestroyer");
  auto self_beh =
      std::make_unique<CountingBehaviour>(&destroy_count, &frame_count);
  self_beh->destroy_self_on_frame_ = true;
  scene->AddBehaviour(self_obj.GetEntity(), std::move(self_beh),
                      "CountingBehaviour");
  GameObject watcher_obj = scene->CreateGameObject("Watcher");
  auto watcher_beh = std::make_unique<DestroyOtherBehaviour>(self_obj);
  scene->AddBehaviour(watcher_obj.GetEntity(), std::move(watcher_beh),
                      "DestroyOtherBehaviour");
  scene->AwakeBehaviours();

  auto self_ref = self_obj.GetBehaviourRef<CountingBehaviour>();
  watcher_obj.GetBehaviour<DestroyOtherBehaviour>()->SetTargetRef(self_ref);

  scene->OnFrame(16.0);
  EXPECT_EQ(frame_count, 1);
  EXPECT_EQ(destroy_count, 1);
  EXPECT_FALSE(self_ref.IsValid());
  EXPECT_FALSE(self_obj.IsValid());

  scene->OnDestroy();
  EXPECT_EQ(destroy_count, 1);
}

TEST(MemorySafetyTest, CyclicHierarchyDoesNotOverflowDestroyPending) {
  auto scene = std::make_unique<MapScene>(nullptr, MapScene::Mode::kPlay);
  scene->Instantiate(MakeEmptyMap());
  scene->OnStart();

  GameObject a = scene->CreateGameObject("A");
  GameObject b = scene->CreateGameObject("B");
  // Manually corrupt child links into a cycle to verify defensive cycle guard.
  auto* info_a = a.GetComponent<Mercury::NodeInfo>();
  auto* info_b = b.GetComponent<Mercury::NodeInfo>();
  ASSERT_NE(info_a, nullptr);
  ASSERT_NE(info_b, nullptr);
  info_a->children.push_back(b.GetEntity());
  info_b->children.push_back(a.GetEntity());

  scene->Destroy(a);
  scene->OnFrame(16.0);
  EXPECT_FALSE(a.IsValid());
  EXPECT_FALSE(b.IsValid());
}

TEST(MemorySafetyTest, PObjectManagerGuardsInvalidEntities) {
  PObjectManager objects;
  objects.AddProperty<Transform>(entt::null, glm::vec3(1.0f));
  EXPECT_EQ(objects.GetProperty<Transform>(entt::null), nullptr);
  objects.DeleteProperty<Transform>(entt::null);

  const kEntityId id = objects.NewObject();
  objects.DestroyObject(id);
  objects.AddProperty<Transform>(id, glm::vec3(2.0f));
  EXPECT_EQ(objects.GetProperty<Transform>(id), nullptr);
  objects.DeleteProperty<Transform>(id);
}

TEST(MemorySafetyTest, DefaultMeshHasZeroInitializedAABB) {
  Mesh mesh;
  const Mercury::mAABB box = mesh.GetAABB();
  EXPECT_EQ(box.min, glm::vec3(0.0f));
  EXPECT_EQ(box.max, glm::vec3(0.0f));
  EXPECT_FLOAT_EQ(mesh.GetHeight(), 0.0f);
}

TEST(MemorySafetyTest, VfsIOStreamRejectsNullBufferAndZeroSize) {
  Mercury::VfsIOStream stream({1, 2, 3, 4});
  EXPECT_EQ(stream.Read(nullptr, 1, 4), 0u);
  uint8_t buf[4] = {};
  EXPECT_EQ(stream.Read(buf, 0, 4), 0u);
  EXPECT_EQ(stream.Read(buf, 1, 0), 0u);
  EXPECT_EQ(stream.Read(buf, 1, 2), 2u);
  EXPECT_EQ(buf[0], 1);
  EXPECT_EQ(buf[1], 2);
}

TEST(MemorySafetyTest, ReflectorGuardsNullPointers) {
  auto get_null = Reflector::Get("speed", nullptr);
  float speed = 3.0f;
  get_null.Field("speed", speed);
  EXPECT_FALSE(get_null.Found());
  get_null.Property("p", [] { return Mercury::mtext::Variant(1); });
  EXPECT_FALSE(get_null.Found());
}

TEST(MemorySafetyTest, ProfilerBreadcrumbCopiesTemporaryStringView) {
  Mercury::Profiler::BeginFrame();
  {
    int handle = -1;
    {
      std::string temp_name = "ephemeral_scope_name";
      handle = Mercury::Profiler::PushSpan(temp_name, "test");
    }
    EXPECT_STREQ(Mercury::Profiler::CurrentBreadcrumb(),
                 "ephemeral_scope_name");
    Mercury::Profiler::PopSpan(handle, "ephemeral_scope_name", 0.5);
  }
  Mercury::Profiler::EndFrame();
}

TEST(MemorySafetyTest, UISystemAddDocumentNullPanelSafe) {
  Mercury::UI::UISystem ui;
  EXPECT_EQ(ui.AddDocument(nullptr, nullptr, 0.0f), nullptr);
}

TEST(MemorySafetyTest, MiniaudioMissingClipLengthDoesNotLeak) {
  Mercury::AudioSystem audio;
  ASSERT_TRUE(audio.Initialize(
      [](std::string_view p) { return std::string(p); }, /*no_device=*/true));
  EXPECT_FLOAT_EQ(audio.GetClipLength("res://does_not_exist.wav"), 0.0f);
}

}  // namespace
