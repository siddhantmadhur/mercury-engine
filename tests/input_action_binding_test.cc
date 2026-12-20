// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#include <GLFW/glfw3.h>
#include <gtest/gtest.h>

#include <filesystem>
#include <string>

#include "input/input_actions.h"
#include "input/input_manager.h"
#include "project/map.h"
#include "project/project.h"
#include "scene/map_scene.h"
#include "scripting/behaviour.h"
#include "scripting/type_registry.h"
#include "test_cook_helper.h"
#include "test_paths.h"
#include "test_scripts.h"

using namespace Mercury;
namespace fs = std::filesystem;

namespace {

class InputActionProbe : public Behaviour {
 public:
  void OnStart() override {
    if (auto* actions = GetInputActions()) {
      move_ = actions->Find("Player/Move");
      jump_ = actions->Find("Player/Jump");
    }
    if (move_ && jump_) {
      auto object = GetGameObject();
      object.SetTag(object.GetTag() + "s");
    }
  }

  void OnTick(double /*dt*/) override {
    if (!move_ || !jump_) return;
    const glm::vec2 value = move_->ReadValue<glm::vec2>();
    const float amount = jump_->ReadValue<float>();
    auto object = GetGameObject();
    if (value.y > 0.5f) object.SetTag(object.GetTag() + "v");
    if (amount > 0.5f) object.SetTag(object.GetTag() + "f");
  }

 private:
  InputAction* move_ = nullptr;
  InputAction* jump_ = nullptr;
};
MERCURY_TEST_BEHAVIOUR(InputActionProbe);

TEST(InputActionBindingTest, ScriptCanReadActionsInOnTick) {
  const fs::path source = fs::path(MERCURY_SOURCE_DIR) / "examples/roll_a_ball";
  const fs::path work = test::CacheDir() / "input_action_binding";
  std::error_code ec;
  fs::remove_all(work, ec);
  fs::create_directories(work, ec);
  for (const std::string& part : {"Content", "roll_a_ball.mproj"}) {
    fs::copy(source / part, work / part, fs::copy_options::recursive, ec);
    ASSERT_FALSE(ec) << part << ": " << ec.message();
  }

  RegisterBuiltinTypes();
  std::string error;
  ASSERT_TRUE(test::CookProject(work, &error)) << error;
  auto project = Project::Load(work / "roll_a_ball.mproj", &error);
  ASSERT_TRUE(project) << error;

  MapScene scene(project, MapScene::Mode::kPlay);
  Map map;
  ASSERT_TRUE(test::CookAndLoadMap(map, R"([mmap]
format = 2

[[component]]
node = "A"
type = "InputActionProbe"

[[node]]
name = "Root"

[[node]]
name = "A"
parent = "."
)",
                                   &error))
      << error;
  scene.Instantiate(map);
  scene.OnStart();

  InputManager input;
  scene.SetInputManager(&input);
  input.BeginFrameFreshPresses();
  input.InjectKeyEvent(GLFW_KEY_W, GLFW_PRESS);
  input.InjectKeyEvent(GLFW_KEY_SPACE, GLFW_PRESS);
  scene.OnFrame(1000.0 / 60.0);  // InputActionAsset::Update runs per frame.
  scene.OnTickBegin();
  scene.OnTick(1000.0 / 60.0);
  scene.SimulatePhysics(1);

  EXPECT_EQ(scene.Find("A").GetTag(), "svf");
}

}  // namespace
