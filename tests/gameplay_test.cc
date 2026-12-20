// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

// Tests for the Unity-style gameplay systems: events, triggers, layered
// raycasts, CharacterController, prefab instances, models, the animator
// controller format, input scripts and ListView.itemsSource.

#include <GLFW/glfw3.h>
#include <gtest/gtest.h>

#include <cmath>
#include <filesystem>
#include <fstream>

#include "animation/animator_controller.h"
#include "components/components.h"
#include "input/input_manager.h"
#include "input/input_script.h"
#include "math/mathf.h"
#include "project/map.h"
#include "project/project.h"
#include "properties/model.h"
#include "scene/map_scene.h"
#include "scripting/behaviour.h"
#include "stb/stb_image_write.h"
#include "test_cook_helper.h"
#include "test_scripts.h"
#include "ui/controls.h"

using namespace Mercury;

namespace {

const std::filesystem::path kRollABall =
    std::filesystem::path(MERCURY_SOURCE_DIR) / "examples/roll_a_ball";

// Collects what other scripts and events do to it.
class TestCounter : public Behaviour {
 public:
  void ReflectMethods(MethodReflector& m) override {
    m.Method("Add", [this](float amount) { total += amount; });
    m.Method("Bump", [this] { bumps++; });
  }
  void OnTriggerEnter(GameObject) override { entered++; }
  void OnTriggerStay(GameObject) override { stayed++; }
  void OnTriggerExit(GameObject) override { exited++; }

  float total = 0.0f;
  int bumps = 0;
  int entered = 0;
  int stayed = 0;
  int exited = 0;
};
MERCURY_TEST_BEHAVIOUR(TestCounter);

class TestEmitter : public Behaviour {
 public:
  void Reflect(Reflector& r) override { r.Field("fired", fired); }
  Event fired;
};
MERCURY_TEST_BEHAVIOUR(TestEmitter);

// Walks its CharacterController along -Z every tick.
class TestWalker : public Behaviour {
 public:
  void OnStart() override { controller = GetComponent<CharacterController>(); }
  void OnTick(double) override {
    if (controller) controller->Move(glm::vec3(0.0f, -0.05f, -0.1f));
  }
  CharacterController* controller = nullptr;
};
MERCURY_TEST_BEHAVIOUR(TestWalker);

// Asks for another map from inside OnFrame, as a menu button would.
class TestMapSwitcher : public Behaviour {
 public:
  void Reflect(Reflector& r) override { r.Field("next", next); }
  void OnFrame(double) override { LoadMap(next); }
  std::string next;
};
MERCURY_TEST_BEHAVIOUR(TestMapSwitcher);

// Replaces the whole scene from inside OnFrame, which a native behaviour can
// do through GetScene(). The scene must not be torn down under the loop that
// is running this very callback.
class TestSceneReplacer : public Behaviour {
 public:
  static inline Map* replacement = nullptr;
  static inline int frames = 0;
  void OnFrame(double) override {
    frames++;
    if (frames == 1 && replacement) {
      GetScene().Instantiate(*replacement);
      GetScene().ClearMap();  // refused while callbacks are running
      still_here = GetGameObject().IsValid();
    }
  }
  bool still_here = false;
};
MERCURY_TEST_BEHAVIOUR(TestSceneReplacer);

// Replaces the scene from OnStart: a map instantiated while the scene is
// running starts its behaviours inside Instantiate itself.
class TestStartReplacer : public Behaviour {
 public:
  static inline Map* replacement = nullptr;
  void OnStart() override {
    if (replacement) GetScene().Instantiate(*replacement);
    alive_after = GetGameObject().IsValid();
  }
  bool alive_after = false;
};
MERCURY_TEST_BEHAVIOUR(TestStartReplacer);

// A C++ data asset, the ScriptableObject equivalent.
struct TestSettings {
  float amount = 1.0f;
  void Reflect(Reflector& r) { r.Field("amount", amount); }
};
MERCURY_DATA_ASSET(TestSettings);

std::shared_ptr<Project> LoadProject() {
  std::string error;
  static bool cooked = false;
  if (!cooked) {
    EXPECT_TRUE(Mercury::test::CookProject(kRollABall, &error)) << error;
    cooked = true;
  }
  auto project = Project::Load(kRollABall / "roll_a_ball.mproj", &error);
  EXPECT_TRUE(project) << error;
  return project;
}

void Tick(MapScene& scene, int ticks) {
  for (int i = 0; i < ticks; i++) {
    scene.OnTickBegin();
    scene.OnTick(1000.0 / 60.0);
    scene.SimulatePhysics(1);
  }
}

}  // namespace

TEST(Gameplay, EventCallsSavedMethodWithArgument) {
  auto project = LoadProject();
  ASSERT_TRUE(project);
  Map map;
  std::string error;
  ASSERT_TRUE(Mercury::test::CookAndLoadMap(map, R"([mmap]
format = 2

[[node]]
name = "Root"

[[node]]
name = "Target"
parent = "."

[[component]]
node = "Target"
type = "TestCounter"

[[node]]
name = "Source"
parent = "."

[[component]]
node = "Source"
type = "TestEmitter"

[component.props]
fired = [[{ path = "Target" }, "TestCounter", "Add", 2.5],
         [{ path = "Target" }, "TestCounter", "Bump"]]
)",
                                            &error))
      << error;
  MapScene scene(project, MapScene::Mode::kPlay);
  scene.Instantiate(map);
  scene.OnStart();

  auto* emitter = scene.Find("Source").GetBehaviour<TestEmitter>();
  auto* counter = scene.Find("Target").GetBehaviour<TestCounter>();
  ASSERT_TRUE(emitter && counter);
  ASSERT_EQ(emitter->fired.calls.size(), 2u);

  int listened = 0;
  const auto id = emitter->fired.AddListener([&] { listened++; });
  emitter->fired.Invoke();
  emitter->fired.Invoke();
  EXPECT_FLOAT_EQ(counter->total, 5.0f);
  EXPECT_EQ(counter->bumps, 2);
  EXPECT_EQ(listened, 2);

  emitter->fired.RemoveListener(id);
  emitter->fired.Invoke();
  EXPECT_EQ(listened, 2);
}

TEST(Gameplay, CharacterWalksThroughTrigger) {
  auto project = LoadProject();
  ASSERT_TRUE(project);
  Map map;
  std::string error;
  ASSERT_TRUE(Mercury::test::CookAndLoadMap(map, R"([mmap]
format = 2

[[node]]
name = "Root"

[[node]]
name = "Floor"
parent = "."

[[component]]
node = "Floor"
type = "Transform"

[component.props]
position = { vec3 = [0.0, -0.5, 0.0] }

[[component]]
node = "Floor"
type = "BoxCollider"

[component.props]
size = { vec3 = [40.0, 1.0, 40.0] }

[[node]]
name = "Zone"
parent = "."

[[component]]
node = "Zone"
type = "Transform"

[component.props]
position = { vec3 = [0.0, 1.0, -5.0] }

[[component]]
node = "Zone"
type = "BoxCollider"

[component.props]
is_trigger = true
size = { vec3 = [4.0, 2.0, 2.0] }

[[component]]
node = "Zone"
type = "TestCounter"

[[node]]
name = "Player"
parent = "."

[[component]]
node = "Player"
type = "Transform"

[component.props]
position = { vec3 = [0.0, 1.0, 0.0] }

[[component]]
node = "Player"
type = "CharacterController"

[component.props]
height = 1.8
radius = 0.3

[[component]]
node = "Player"
type = "TestWalker"
)",
                                            &error))
      << error;
  MapScene scene(project, MapScene::Mode::kPlay);
  scene.Instantiate(map);
  scene.OnStart();
  Tick(scene, 120);  // 12 m: in front of, through and past the zone

  auto* counter = scene.Find("Zone").GetBehaviour<TestCounter>();
  ASSERT_TRUE(counter);
  EXPECT_EQ(counter->entered, 1);
  EXPECT_EQ(counter->exited, 1);
  EXPECT_GT(counter->stayed, 5);

  GameObject player = scene.Find("Player");
  auto* controller = player.GetComponent<CharacterController>();
  ASSERT_TRUE(controller);
  EXPECT_TRUE(controller->IsGrounded());
  const glm::vec3 position = player.GetTransform()->GetPosition();
  EXPECT_NEAR(position.y, 0.9f, 0.1f);  // standing on the floor
  EXPECT_LT(position.z, -10.0f);
}

TEST(Gameplay, RaycastHonoursLayerMask) {
  auto project = LoadProject();
  ASSERT_TRUE(project);
  Map map;
  std::string error;
  ASSERT_TRUE(Mercury::test::CookAndLoadMap(map, R"([mmap]
format = 2

[[node]]
name = "Root"

[[node]]
name = "Near"
parent = "."

[[component]]
node = "Near"
type = "Transform"

[component.props]
position = { vec3 = [0.0, 0.0, -3.0] }

[[component]]
node = "Near"
type = "BoxCollider"

[[node]]
layer = 8
name = "Far"
parent = "."

[[component]]
node = "Far"
type = "Transform"

[component.props]
position = { vec3 = [0.0, 0.0, -6.0] }

[[component]]
node = "Far"
type = "BoxCollider"

[[node]]
name = "Ghost"
parent = "."

[[component]]
node = "Ghost"
type = "Transform"

[component.props]
position = { vec3 = [0.0, 0.0, -1.5] }

[[component]]
node = "Ghost"
type = "BoxCollider"

[component.props]
is_trigger = true
size = { vec3 = [0.5, 0.5, 0.5] }
)",
                                            &error))
      << error;
  MapScene scene(project, MapScene::Mode::kPlay);
  scene.Instantiate(map);
  scene.OnStart();
  Tick(scene, 1);

  const glm::vec3 origin(0.0f);
  const glm::vec3 forward(0.0f, 0.0f, -1.0f);
  // Triggers count by default, as with Unity's queriesHitTriggers.
  auto hit = scene.Physics().Raycast(origin, forward, 20.0f);
  ASSERT_TRUE(hit);
  EXPECT_EQ(scene.GetGameObject(hit->entity).GetName(), "Ghost");

  hit = scene.Physics().Raycast(origin, forward, 20.0f, kDefaultRaycastLayers,
                                false);
  ASSERT_TRUE(hit);
  EXPECT_EQ(scene.GetGameObject(hit->entity).GetName(), "Near");
  EXPECT_NEAR(hit->distance, 2.5f, 1e-3f);

  hit = scene.Physics().Raycast(origin, forward, 20.0f, 1u << 8);
  ASSERT_TRUE(hit);
  EXPECT_EQ(scene.GetGameObject(hit->entity).GetName(), "Far");

  EXPECT_FALSE(scene.Physics().Raycast(origin, forward, 2.0f,
                                       kDefaultRaycastLayers, false));
}

TEST(Gameplay, PrefabInstanceKeepsChildrenAndOverrides) {
  auto project = LoadProject();
  ASSERT_TRUE(project);
  std::string error;
  const auto dir = Mercury::test::MakeCookTempDir("mercury_prefab_test");
  {
    std::ofstream mproj(dir / "test.mproj");
    mproj << "[project]\nformat = 2\n\n[project.props]\nname = \"Test\"\n";
  }
  {
    std::ofstream pf(dir / "gun.mprefab");
    pf << R"([mprefab]
format = 2

[[node]]
name = "Gun"

[[component]]
node = "."
type = "Transform"

[component.props]
position = { vec3 = [1.0, 2.0, 3.0] }
scale = { vec3 = [2.0, 2.0, 2.0] }

[[node]]
name = "Barrel"
parent = "."

[[component]]
node = "Barrel"
type = "Transform"

[component.props]
position = { vec3 = [0.0, 0.0, -1.0] }
)";
  }
  const auto map_path = dir / "main.mmap";
  {
    std::ofstream mf(map_path);
    mf << R"([mmap]
format = 2

[[node]]
name = "Root"

[[node]]
instance = "res://gun.mprefab"
name = "Pistol"
parent = "."

[[component]]
node = "Pistol"
type = "Transform"

[component.props]
position = { vec3 = [5.0, 0.0, 0.0] }
)";
  }
  ASSERT_TRUE(Mercury::test::CookProject(dir, &error, true)) << error;
  Map map;
  ASSERT_TRUE(map.Load(map_path, &error)) << error;

  MapScene scene(project, MapScene::Mode::kPlay);
  scene.Instantiate(map);
  GameObject pistol = scene.Find("Pistol");
  ASSERT_TRUE(pistol.IsValid());
  // The override replaces the position and keeps the prefab's scale.
  EXPECT_EQ(pistol.GetTransform()->GetPosition(), glm::vec3(5.0f, 0.0f, 0.0f));
  EXPECT_EQ(pistol.GetTransform()->GetScale(), glm::vec3(2.0f));
  GameObject barrel = scene.Find("Pistol/Barrel");
  ASSERT_TRUE(barrel.IsValid());
  EXPECT_NEAR(barrel.GetTransform()->GetPosition().z, -2.0f, 1e-4f);

  std::error_code ec;
  std::filesystem::remove_all(dir, ec);
}

TEST(Gameplay, ModelLoadsNodesAndMeshes) {
  const auto dir = Mercury::test::MakeCookTempDir("mercury_model_test");
  std::string error;
  const auto path = Mercury::test::WriteAndCookAsset(
      dir, "two_parts.obj",
      "o Left\nv 0 0 0\nv 1 0 0\nv 0 1 0\nf 1 2 3\n"
      "o Right\nv 2 0 0\nv 3 0 0\nv 2 1 0\nf 4 5 6\n",
      &error);
  ASSERT_FALSE(path.empty()) << error;
  auto model = Model::Load(path.string(), ModelImportSettings{}, &error);
  ASSERT_TRUE(model) << error;
  EXPECT_EQ(model->Meshes().size(), 2u);
  EXPECT_GE(model->FindNode("Left"), 0);
  EXPECT_GE(model->FindNode("Right"), 0);
  std::error_code ec;
  std::filesystem::remove_all(dir, ec);
}

TEST(Gameplay, ObjMaterialsImportTexturesEmissionAndGloss) {
  const auto dir = Mercury::test::MakeCookTempDir("mercury_obj_material_test");
  {
    std::ofstream mproj(dir / "test.mproj");
    mproj << "[project]\nformat = 2\n\n[project.props]\nname = \"Test\"\n";
  }
  auto write_png = [&](const char* name, int size, uint8_t (*pixel)(int, int)) {
    std::vector<uint8_t> pixels(size_t(size) * size * 4);
    for (int y = 0; y < size; y++) {
      for (int x = 0; x < size; x++) {
        uint8_t* p = &pixels[(size_t(y) * size + x) * 4];
        p[0] = p[1] = p[2] = pixel(x, y);
        p[3] = 255;
      }
    }
    stbi_write_png((dir / name).string().c_str(), size, size, 4, pixels.data(),
                   size * 4);
  };
  write_png("color.png", 64, [](int, int) -> uint8_t { return 200; });
  write_png("bumps.png", 16,
            [](int x, int) -> uint8_t { return x % 4 == 0 ? 255 : 0; });
  {
    std::ofstream mtl(dir / "scene.mtl");
    mtl << "newmtl Lamp\nKd 0.5 0.5 0.5\nKe 4 3 2\nKs 0 0 0\nNs 10\n"
           "newmtl Stone\nKd 0 0 0\nKs 0.5 0.5 0.5\nNs 200\n"
           "map_Kd COLOR.PNG\nbump Bumps.png\n";
  }
  {
    std::ofstream obj(dir / "scene.obj");
    obj << "mtllib scene.mtl\nv 0 0 0\nv 1 0 0\nv 0 1 0\nvt 0 0\nvt 1 0\nvt 0 "
           "1\n"
           "usemtl Lamp\nf 1/1 2/2 3/3\nusemtl Stone\nf 1/1 2/2 3/3\n";
  }
  {
    std::ofstream sidecar(dir / "scene.obj.mimport");
    sidecar << "[mimport]\nformat = 2\n\n[mimport.props]\n"
               "max_texture_size = 32\n\n[[material]]\nname = \"Lamp\"\n"
               "[material.props]\ndouble_sided = true\nsmoothness = 0.25\n";
  }
  std::string error;
  ASSERT_TRUE(Mercury::test::CookProject(dir, &error, true)) << error;
  auto model =
      Model::Load((dir / "scene.obj").string(), ModelImportSettings{}, &error);
  ASSERT_TRUE(model) << error;

  const ModelMaterial* lamp = nullptr;
  const ModelMaterial* stone = nullptr;
  for (const auto& material : model->Materials()) {
    if (material.name == "Lamp") lamp = &material;
    if (material.name == "Stone") stone = &material;
  }
  ASSERT_TRUE(lamp && stone);
  EXPECT_EQ(lamp->emission, glm::vec3(4.0f, 3.0f, 2.0f));
  // The .mimport's [material] section wins over the file.
  EXPECT_FLOAT_EQ(lamp->smoothness, 0.25f);
  // .obj/.mtl has no two-sided flag, so the override is how a model asks for
  // it; materials without one stay single-sided (back-face culled).
  EXPECT_TRUE(lamp->double_sided);
  EXPECT_FALSE(stone->double_sided);
  // Stone is illum 2 (the default), Ks 0.5, Ns 200: still glossy. Ns 200
  // gives GGX alpha sqrt(2 / 202), and the perceptual smoothness is
  // 1 - sqrt(alpha) = 1 - pow(2 / 202, 0.25) ~ 0.685.
  EXPECT_NEAR(stone->smoothness, 1.0f - std::pow(2.0f / 202.0f, 0.25f), 1e-4f);
  // Kd is linear; material colors are stored sRGB (0.5 linear ~ 0.735).
  EXPECT_NEAR(lamp->color.r, 0.7354f, 1e-3f);

  // Found despite the case, scaled down to the limit, and Kd 0 next to a
  // texture means the texture alone.
  ASSERT_TRUE(stone->texture);
  EXPECT_EQ(stone->texture->width, 32);
  EXPECT_EQ(stone->texture->height, 32);
  EXPECT_EQ(glm::vec3(stone->color), glm::vec3(1.0f));

  // The bump map becomes a linear normal map tilted along x, not y.
  ASSERT_TRUE(stone->normal_texture);
  EXPECT_FALSE(stone->normal_texture->srgb);
  const auto& normals = stone->normal_texture->pixels;
  int tilted_x = 0;
  for (size_t i = 0; i < normals.size(); i += 4) {
    if (std::abs(normals[i] - 128) > 20) tilted_x++;
    EXPECT_NEAR(normals[i + 1], 128, 2);
  }
  EXPECT_GT(tilted_x, 0);

  // Normal-mapped meshes get unit tangents along +u.
  for (const auto& mesh : model->Meshes()) {
    if (&model->Materials()[mesh.material] != stone) continue;
    for (const auto& v : mesh.geometry->vertices) {
      EXPECT_NEAR(v.tangent.x, 1.0f, 1e-4f);
      EXPECT_NEAR(std::abs(v.tangent.w), 1.0f, 1e-6f);
    }
  }
  std::filesystem::remove_all(dir);
}

TEST(Gameplay, ReplacingTheSceneInACallbackWaitsForTheNextFrame) {
  auto project = LoadProject();
  ASSERT_TRUE(project);
  std::string error;
  Map first, second;
  ASSERT_TRUE(Mercury::test::CookAndLoadMap(first, R"([mmap]
format = 2

[[node]]
name = "Root"

[[node]]
name = "Replacer"
parent = "."

[[component]]
node = "Replacer"
type = "TestSceneReplacer"
)",
                                            &error))
      << error;
  ASSERT_TRUE(Mercury::test::CookAndLoadMap(second, R"([mmap]
format = 2

[[node]]
name = "Other"

[[node]]
name = "Survivor"
parent = "."
)",
                                            &error))
      << error;
  TestSceneReplacer::replacement = &second;
  TestSceneReplacer::frames = 0;

  MapScene scene(project, MapScene::Mode::kPlay);
  scene.Instantiate(first);
  scene.OnStart();
  ASSERT_TRUE(scene.Find("Replacer").IsValid());

  scene.OnFrame(1000.0 / 60.0);  // the behaviour asks for `second` here
  EXPECT_TRUE(scene.Find("Replacer").IsValid());  // not torn down mid-callback
  EXPECT_FALSE(scene.Find("Survivor").IsValid());
  scene.OnFrame(1000.0 / 60.0);  // applied at the start of the next frame
  EXPECT_TRUE(scene.Find("Survivor").IsValid());
  EXPECT_FALSE(scene.Find("Replacer").IsValid());
  TestSceneReplacer::replacement = nullptr;
}

TEST(Gameplay, ReplacingTheSceneFromOnStartWaitsForTheNextFrame) {
  auto project = LoadProject();
  ASSERT_TRUE(project);
  std::string error;
  Map first, second;
  ASSERT_TRUE(Mercury::test::CookAndLoadMap(first, R"([mmap]
format = 2

[[node]]
name = "Root"

[[node]]
name = "Starter"
parent = "."

[[component]]
node = "Starter"
type = "TestStartReplacer"
)",
                                            &error))
      << error;
  ASSERT_TRUE(Mercury::test::CookAndLoadMap(second, R"([mmap]
format = 2

[[node]]
name = "Other"

[[node]]
name = "Survivor"
parent = "."
)",
                                            &error))
      << error;
  TestStartReplacer::replacement = &second;

  MapScene scene(project, MapScene::Mode::kPlay);
  scene.OnStart();  // running, so Instantiate starts behaviours at once
  scene.Instantiate(first);  // Starter::OnStart asks for `second` in here
  EXPECT_TRUE(scene.Find("Starter").IsValid());  // still alive afterwards
  EXPECT_FALSE(scene.Find("Survivor").IsValid());
  scene.OnFrame(1000.0 / 60.0);  // the request is applied
  EXPECT_TRUE(scene.Find("Survivor").IsValid());
  EXPECT_FALSE(scene.Find("Starter").IsValid());
  TestStartReplacer::replacement = nullptr;
}

TEST(Gameplay, LoadMapFromScriptReplacesTheScene) {
  const auto dir =
      std::filesystem::temp_directory_path() / "mercury_load_map_test";
  std::filesystem::remove_all(dir);
  std::filesystem::create_directories(dir / "maps");
  {
    std::ofstream(dir / "test.mproj")
        << "[project]\nformat = 2\n\n[project.props]\nname = \"Test\"\n"
           "main_map = \"res://maps/a.mmap\"\n";
    std::ofstream(dir / "maps/a.mmap")
        << "[mmap]\nformat = 2\n\n"
           "[[node]]\nname = \"A\"\n\n"
           "[[node]]\nname = \"Switch\"\nparent = \".\"\n\n"
           "[[component]]\nnode = \"Switch\"\ntype = \"TestMapSwitcher\"\n\n"
           "[component.props]\nnext = \"res://maps/b.mmap\"\n";
    std::ofstream(dir / "maps/b.mmap")
        << "[mmap]\nformat = 2\n\n"
           "[[node]]\nname = \"B\"\n\n"
           "[[node]]\nname = \"Lamp\"\nparent = \".\"\n\n"
           "[[component]]\nnode = \"Lamp\"\ntype = \"Transform\"\n\n"
           "[component.props]\nposition = { vec3 = [1.0, 2.0, 3.0] }\n\n"
           "[[component]]\nnode = \"Lamp\"\ntype = \"PointLight\"\n\n"
           "[component.props]\nintensity = 2\nrange = 5\n";
  }
  std::string error;
  ASSERT_TRUE(Mercury::test::CookProject(dir, &error, true)) << error;
  auto project = Project::Load(dir / "test.mproj", &error);
  ASSERT_TRUE(project) << error;
  Map map;
  ASSERT_TRUE(map.Load(dir / "maps/a.mmap", &error)) << error;
  MapScene scene(project, MapScene::Mode::kPlay);
  scene.Instantiate(map);
  scene.OnStart();
  ASSERT_TRUE(scene.Find("Switch").IsValid());

  // The request made during this frame takes effect at the next one.
  scene.OnFrame(1000.0 / 60.0);
  EXPECT_TRUE(scene.Find("Switch").IsValid());
  scene.OnFrame(1000.0 / 60.0);
  EXPECT_FALSE(scene.Find("Switch").IsValid());
  ASSERT_TRUE(scene.Find("Lamp").IsValid());

  ASSERT_EQ(scene.GetLighting().point_lights.size(), 1u);
  const PointLightData& light = scene.GetLighting().point_lights[0];
  EXPECT_EQ(light.position, glm::vec3(1.0f, 2.0f, 3.0f));
  EXPECT_EQ(light.color, glm::vec3(2.0f));
  EXPECT_FLOAT_EQ(light.range, 5.0f);
  std::filesystem::remove_all(dir);
}

TEST(Gameplay, AreaLightsAndProbeVolumeReachTheRenderer) {
  auto project = LoadProject();
  ASSERT_TRUE(project);
  Map map;
  std::string error;
  ASSERT_TRUE(Mercury::test::CookAndLoadMap(map, R"([mmap]
format = 2

[[node]]
name = "Root"

[[node]]
name = "Panel"
parent = "."

[[component]]
node = "Panel"
type = "Transform"

[component.props]
position = { vec3 = [0.0, 2.0, 0.0] }
rotation = { vec3 = [-90.0, 0.0, 0.0] }

[[component]]
node = "Panel"
type = "AreaLight"

[component.props]
intensity = 17
size = { vec2 = [0.4, 0.2] }

[[node]]
name = "Bulb"
parent = "."

[[component]]
node = "Bulb"
type = "Transform"

[component.props]
position = { vec3 = [1.0, 1.0, 1.0] }

[[component]]
node = "Bulb"
type = "PointLight"

[component.props]
radius = 0.3
shadows = "soft"

[[node]]
name = "Probes"
parent = "."

[[component]]
node = "Probes"
type = "Transform"

[component.props]
position = { vec3 = [0.0, 1.0, 0.0] }

[[component]]
node = "Probes"
type = "LightProbeVolume"

[component.props]
include_emission = false
resolution = { vec3 = [4.0, 40.0, 1.0] }
size = { vec3 = [2.0, 2.0, 4.0] }
)",
                                            &error))
      << error;
  MapScene scene(project, MapScene::Mode::kPlay);
  scene.Instantiate(map);
  const SceneLighting& lighting = scene.GetLighting();

  ASSERT_EQ(lighting.area_lights.size(), 1u);
  const AreaLightData& panel = lighting.area_lights[0];
  // Pitched down: the rectangle lies flat and shines toward -Y.
  const glm::vec3 normal = panel.Normal();
  EXPECT_NEAR(normal.y, -1.0f, 1e-4f);
  EXPECT_NEAR(glm::length(panel.right), 0.2f, 1e-4f);
  EXPECT_NEAR(glm::length(panel.up), 0.1f, 1e-4f);
  EXPECT_EQ(panel.color, glm::vec3(17.0f));
  EXPECT_EQ(panel.shadows, 2);  // soft by default

  ASSERT_EQ(lighting.point_lights.size(), 1u);
  EXPECT_EQ(lighting.point_lights[0].shadows, 2);
  EXPECT_FLOAT_EQ(lighting.point_lights[0].radius, 0.3f);

  // Centered on its node; counts are kept between 2 and 16.
  const ProbeVolumeData& probes = lighting.probes;
  ASSERT_TRUE(probes.enabled);
  EXPECT_EQ(probes.min, glm::vec3(-1.0f, 0.0f, -2.0f));
  EXPECT_EQ(probes.max, glm::vec3(1.0f, 2.0f, 2.0f));
  EXPECT_EQ(probes.counts, glm::ivec3(4, 16, 2));
  EXPECT_FALSE(probes.include_emission);
}

TEST(Gameplay, GlobalIlluminationIsOnByDefault) {
  auto project = LoadProject();
  ASSERT_TRUE(project);
  auto lighting_of = [&](const char* text) {
    Map map;
    std::string error;
    EXPECT_TRUE(Mercury::test::CookAndLoadMap(map, text, &error)) << error;
    MapScene scene(project, MapScene::Mode::kPlay);
    scene.Instantiate(map);
    return scene.GetLighting();
  };

  // No volume: the renderer fits one around the scene; point lights cast
  // soft shadows unless told otherwise.
  const SceneLighting plain = lighting_of(R"([mmap]
format = 2

[[node]]
name = "Root"

[[node]]
name = "Bulb"
parent = "."

[[component]]
node = "Bulb"
type = "Transform"

[[component]]
node = "Bulb"
type = "PointLight"
)");
  EXPECT_TRUE(plain.probes.enabled);
  EXPECT_TRUE(plain.probes.automatic);
  ASSERT_EQ(plain.point_lights.size(), 1u);
  EXPECT_EQ(plain.point_lights[0].shadows, 2);

  // A fitted volume keeps its own settings.
  const SceneLighting fitted = lighting_of(R"([mmap]
format = 2

[[node]]
name = "Root"

[[component]]
node = "."
type = "Transform"

[[component]]
node = "."
type = "LightProbeVolume"

[component.props]
bounces = 5
fit_to_scene = true
)");
  EXPECT_TRUE(fitted.probes.enabled);
  EXPECT_TRUE(fitted.probes.automatic);
  EXPECT_EQ(fitted.probes.bounces, 5);

  // Intensity 0 turns it off.
  const SceneLighting off = lighting_of(R"([mmap]
format = 2

[[node]]
name = "Root"

[[component]]
node = "."
type = "Transform"

[[component]]
node = "."
type = "LightProbeVolume"

[component.props]
intensity = 0
)");
  EXPECT_FALSE(off.probes.enabled);
}

TEST(Gameplay, AnimatorControllerParses) {
  std::string error;
  auto controller =
      Mercury::test::CookAndLoadAnimator<AnimatorController>(R"([manimator]
format = 2

[[model]]

[model.props]
loop_clips = ["Idle", "Run"]
model = { res = "res://hero.fbx" }

[[parameter]]
name = "Speed"
type = "float"

[[parameter]]
name = "Jump"
type = "trigger"

[[layer]]
name = "Base"

[[state]]
default = true
layer = "Base"
name = "Locomotion"

[state.props]
blend = "1d"
motions = [["Idle", 0.0], ["Run", 1.0]]
parameter = "Speed"

[[state]]
layer = "Base"
name = "Jump"

[state.props]
clip = "Jump"

[[transition]]
from = "Any State"
layer = "Base"
to = "Jump"

[transition.props]
conditions = [["Jump", "if"]]
duration = 0.1

[[transition]]
from = "Jump"
layer = "Base"
to = "Locomotion"

[transition.props]
exit_time = 0.9
has_exit_time = true
)",
                                                             &error);
  ASSERT_TRUE(controller) << error;
  EXPECT_EQ(controller->GetModel(), "res://hero.fbx");
  ASSERT_EQ(controller->Parameters().size(), 2u);
  EXPECT_EQ(controller->Parameters()[1].type,
            AnimatorParameter::Type::kTrigger);
  ASSERT_EQ(controller->Layers().size(), 1u);
  const auto& layer = controller->Layers()[0];
  ASSERT_EQ(layer.states.size(), 2u);
  EXPECT_EQ(layer.states[0].blend, AnimatorState::Blend::k1D);
  EXPECT_EQ(layer.states[0].motions.size(), 2u);
  ASSERT_EQ(layer.transitions.size(), 2u);
  EXPECT_EQ(layer.transitions[0].from, -1);
  EXPECT_TRUE(layer.transitions[1].has_exit_time);
  EXPECT_TRUE(controller->IsLooping("Run"));
  EXPECT_FALSE(controller->IsLooping("Jump"));

  EXPECT_FALSE(Mercury::test::CookAndLoadAnimator<AnimatorController>(
      "[[layer]]\nname = \"Base\"\n\n[[transition]]\nfrom = \"A\"\n"
      "to = \"B\"\nlayer = \"Base\"\n",
      &error));
}

TEST(Gameplay, InputScriptPressesAndReleasesKeys) {
  InputScript script;
  std::string error;
  EXPECT_FALSE(script.LoadFromString("10 press nokey\n", &error));
  EXPECT_FALSE(script.LoadFromString("10 dance\n", &error));
  ASSERT_TRUE(script.LoadFromString(
      "# walk\n2 press w\n3 tap space\n5 release w\n6 quit\n", &error))
      << error;

  InputManager input;
  bool quit = false;
  InputScript::Hooks hooks;
  hooks.quit = [&] { quit = true; };
  auto frame = [&](uint64_t n) {
    input.BeginFrame();
    script.Apply(n, input, nullptr, hooks);
  };
  frame(0);
  EXPECT_FALSE(input.IsPressed(GLFW_KEY_W));
  frame(2);
  EXPECT_TRUE(input.IsPressed(GLFW_KEY_W));
  frame(3);
  EXPECT_TRUE(input.IsPressed(GLFW_KEY_SPACE));
  frame(4);
  EXPECT_FALSE(input.IsPressed(GLFW_KEY_SPACE));
  EXPECT_TRUE(input.IsPressed(GLFW_KEY_W));
  frame(5);
  EXPECT_FALSE(input.IsPressed(GLFW_KEY_W));
  EXPECT_FALSE(quit);
  frame(6);
  EXPECT_TRUE(quit);
}

TEST(Gameplay, ListViewFollowsItemsSource) {
  UI::ListView list;
  std::vector<int> items = {1, 2, 3};
  list.SetItemsSource(&items);
  EXPECT_EQ(list.itemCount(), 3);
  items.push_back(4);
  EXPECT_EQ(list.itemCount(), 3);  // until refreshed, as in Unity
  list.RefreshItems();
  EXPECT_EQ(list.itemCount(), 4);
  list.SetItemsSource<int>(nullptr);
  EXPECT_EQ(list.itemsSource(), nullptr);
}

TEST(Gameplay, NativeScriptsSurviveScriptRuntimeCleanup) {
  const ComponentInfo* script =
      TypeRegistry::Instance().FindComponent("TestCounter");
  ASSERT_TRUE(script);
  EXPECT_TRUE(script->is_script);
  EXPECT_TRUE(script->native_script);
  const AssetTypeInfo* asset =
      TypeRegistry::Instance().FindAssetType("TestSettings");
  ASSERT_TRUE(asset);
  EXPECT_TRUE(asset->native_asset);
  ASSERT_TRUE(asset->FindField("amount"));

  // ClearGameTypes removes dynamically registered types, not C++ code linked
  // into the executable.
  TypeRegistry::Instance().ClearGameTypes();
  EXPECT_TRUE(TypeRegistry::Instance().FindComponent("TestCounter"));
  EXPECT_TRUE(TypeRegistry::Instance().FindAssetType("TestSettings"));
}

TEST(Gameplay, NativeScriptFieldsAreReflected) {
  const ComponentInfo* script =
      TypeRegistry::Instance().FindComponent("TestEmitter");
  ASSERT_TRUE(script);
  const FieldInfo* fired = script->FindField("fired");
  ASSERT_TRUE(fired);
  EXPECT_EQ(fired->type, FieldType::kEvent);
}

TEST(Gameplay, MathfMatchesUnity) {
  float velocity = 0.0f;
  float value = 0.0f;
  for (int i = 0; i < 200; i++)
    value = Mathf::SmoothDamp(value, 10.0f, velocity, 0.2f, 0.02f);
  EXPECT_NEAR(value, 10.0f, 1e-2f);

  Random::InitState(7);
  for (int i = 0; i < 1000; i++) {
    const int n = Random::Range(0, 3);
    EXPECT_GE(n, 0);
    EXPECT_LT(n, 3);
    const float f = Random::Range(0.9f, 1.1f);
    EXPECT_GE(f, 0.9f);
    EXPECT_LE(f, 1.1f);
  }
}
