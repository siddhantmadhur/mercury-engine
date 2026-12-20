// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#include <gtest/gtest.h>

#include <cmath>
#include <filesystem>
#include <glm/glm.hpp>
#include <glm/gtc/epsilon.hpp>

#include "components/components.h"
#include "project/map.h"
#include "project/project.h"
#include "scene/map_scene.h"
#include "test_cook_helper.h"

using namespace Mercury;

namespace {

const std::filesystem::path kPong =
    std::filesystem::path(MERCURY_SOURCE_DIR) / "examples/pong";

std::shared_ptr<Project> LoadPong(std::string* error) {
  static bool cooked = false;
  if (!cooked) {
    if (!Mercury::test::CookProject(kPong, error)) return nullptr;
    cooked = true;
  }
  return Project::Load(kPong / "pong.mproj", error);
}

}  // namespace

TEST(Hierarchy, ChildFollowsParentTranslation) {
  std::string error;
  auto project = LoadPong(&error);
  ASSERT_TRUE(project) << error;

  Map map;
  ASSERT_TRUE(Mercury::test::CookAndLoadMap(map, R"([mmap]
format = 2

[[component]]
node = "Player"
type = "Transform"
[component.props]
position = { vec3 = [10.0, 0.0, 0.0] }

[[component]]
node = "Player/Weapon"
type = "Transform"
[component.props]
position = { vec3 = [2.0, 3.0, 4.0] }

[[node]]
name = "Root"

[[node]]
name = "Player"
parent = "."

[[node]]
name = "Weapon"
parent = "Player"
)",
                                            &error))
      << error;

  MapScene scene(project, MapScene::Mode::kPlay);
  scene.Instantiate(map);

  auto player = scene.Find("Player");
  auto weapon = scene.Find("Player/Weapon");
  ASSERT_TRUE(player.IsValid());
  ASSERT_TRUE(weapon.IsValid());

  // Initially: Player at (10, 0, 0), Weapon at (12, 3, 4)
  EXPECT_EQ(player.GetTransform()->GetPosition(), glm::vec3(10.0f, 0.0f, 0.0f));
  EXPECT_EQ(weapon.GetTransform()->GetPosition(), glm::vec3(12.0f, 3.0f, 4.0f));
  EXPECT_EQ(weapon.GetTransform()->GetLocalPosition(),
            glm::vec3(2.0f, 3.0f, 4.0f));

  // Move player by (5, 10, -2)
  player.GetTransform()->Move(glm::vec3(5.0f, 10.0f, -2.0f));

  EXPECT_EQ(player.GetTransform()->GetPosition(),
            glm::vec3(15.0f, 10.0f, -2.0f));
  // Weapon world position should have moved with player
  EXPECT_EQ(weapon.GetTransform()->GetPosition(),
            glm::vec3(17.0f, 13.0f, 2.0f));
  // Weapon local position should still be (2, 3, 4)
  EXPECT_EQ(weapon.GetTransform()->GetLocalPosition(),
            glm::vec3(2.0f, 3.0f, 4.0f));
}

TEST(Hierarchy, SubchildRecursion) {
  std::string error;
  auto project = LoadPong(&error);
  ASSERT_TRUE(project) << error;

  Map map;
  ASSERT_TRUE(Mercury::test::CookAndLoadMap(map, R"([mmap]
format = 2

[[component]]
node = "Parent"
type = "Transform"
[component.props]
position = { vec3 = [0.0, 0.0, 0.0] }

[[component]]
node = "Parent/Child"
type = "Transform"
[component.props]
position = { vec3 = [1.0, 0.0, 0.0] }

[[component]]
node = "Parent/Child/Grandchild"
type = "Transform"
[component.props]
position = { vec3 = [0.0, 5.0, 0.0] }

[[node]]
name = "Root"

[[node]]
name = "Parent"
parent = "."

[[node]]
name = "Child"
parent = "Parent"

[[node]]
name = "Grandchild"
parent = "Parent/Child"
)",
                                            &error))
      << error;

  MapScene scene(project, MapScene::Mode::kPlay);
  scene.Instantiate(map);

  auto parent = scene.Find("Parent");
  auto child = scene.Find("Parent/Child");
  auto grandchild = scene.Find("Parent/Child/Grandchild");

  ASSERT_TRUE(parent.IsValid());
  ASSERT_TRUE(child.IsValid());
  ASSERT_TRUE(grandchild.IsValid());

  EXPECT_EQ(parent.GetTransform()->GetPosition(), glm::vec3(0.0f, 0.0f, 0.0f));
  EXPECT_EQ(child.GetTransform()->GetPosition(), glm::vec3(1.0f, 0.0f, 0.0f));
  EXPECT_EQ(grandchild.GetTransform()->GetPosition(),
            glm::vec3(1.0f, 5.0f, 0.0f));

  // Move root-level Parent to (100, 200, 300)
  parent.GetTransform()->SetPosition(glm::vec3(100.0f, 200.0f, 300.0f));

  EXPECT_EQ(parent.GetTransform()->GetPosition(),
            glm::vec3(100.0f, 200.0f, 300.0f));
  EXPECT_EQ(child.GetTransform()->GetPosition(),
            glm::vec3(101.0f, 200.0f, 300.0f));
  EXPECT_EQ(grandchild.GetTransform()->GetPosition(),
            glm::vec3(101.0f, 205.0f, 300.0f));
}

TEST(Hierarchy, ChildOrbitsOnParentRotation) {
  std::string error;
  auto project = LoadPong(&error);
  ASSERT_TRUE(project) << error;

  Map map;
  ASSERT_TRUE(Mercury::test::CookAndLoadMap(map, R"([mmap]
format = 2

[[component]]
node = "Player"
type = "Transform"
[component.props]
position = { vec3 = [0.0, 0.0, 0.0] }

[[component]]
node = "Player/Eye"
type = "Transform"
[component.props]
position = { vec3 = [5.0, 0.0, 0.0] }

[[node]]
name = "Root"

[[node]]
name = "Player"
parent = "."

[[node]]
name = "Eye"
parent = "Player"
)",
                                            &error))
      << error;

  MapScene scene(project, MapScene::Mode::kPlay);
  scene.Instantiate(map);

  auto player = scene.Find("Player");
  auto eye = scene.Find("Player/Eye");

  ASSERT_TRUE(player.IsValid());
  ASSERT_TRUE(eye.IsValid());

  // Turn player 90 degrees around Y (yaw = 90)
  player.GetTransform()->SetRotate(glm::vec3(0.0f, 90.0f, 0.0f));

  // Eye was at local (5, 0, 0) (+X). With +90 deg around Y:
  // (5, 0, 0) rotated by 90 deg around Y points down -Z: (0, 0, -5).
  glm::vec3 eye_pos = eye.GetTransform()->GetPosition();
  EXPECT_NEAR(eye_pos.x, 0.0f, 1e-4f);
  EXPECT_NEAR(eye_pos.y, 0.0f, 1e-4f);
  EXPECT_NEAR(eye_pos.z, -5.0f, 1e-4f);

  // Eye's world rotation should also reflect player's 90 deg yaw
  glm::vec3 eye_rot = eye.GetTransform()->GetRotate();
  EXPECT_NEAR(eye_rot.y, 90.0f, 0.05f);
}

TEST(Hierarchy, LocalTransformIndependence) {
  std::string error;
  auto project = LoadPong(&error);
  ASSERT_TRUE(project) << error;

  Map map;
  ASSERT_TRUE(Mercury::test::CookAndLoadMap(map, R"([mmap]
format = 2

[[component]]
node = "Body"
type = "Transform"
[component.props]
position = { vec3 = [10.0, 10.0, 10.0] }

[[component]]
node = "Body/Arm"
type = "Transform"
[component.props]
position = { vec3 = [1.0, 0.0, 0.0] }

[[node]]
name = "Root"

[[node]]
name = "Body"
parent = "."

[[node]]
name = "Arm"
parent = "Body"
)",
                                            &error))
      << error;

  MapScene scene(project, MapScene::Mode::kPlay);
  scene.Instantiate(map);

  auto body = scene.Find("Body");
  auto arm = scene.Find("Body/Arm");

  // Change Arm's local position directly
  arm.GetTransform()->SetLocalPosition(glm::vec3(0.0f, 2.0f, 0.0f));

  // Arm's world position updates, Body's position unaffected
  EXPECT_EQ(body.GetTransform()->GetPosition(), glm::vec3(10.0f, 10.0f, 10.0f));
  EXPECT_EQ(arm.GetTransform()->GetPosition(), glm::vec3(10.0f, 12.0f, 10.0f));

  // Now move body
  body.GetTransform()->SetPosition(glm::vec3(0.0f, 0.0f, 0.0f));
  EXPECT_EQ(arm.GetTransform()->GetPosition(), glm::vec3(0.0f, 2.0f, 0.0f));
}

TEST(Hierarchy, GameObjectGetParentAndChildren) {
  std::string error;
  auto project = LoadPong(&error);
  ASSERT_TRUE(project) << error;

  Map map;
  ASSERT_TRUE(Mercury::test::CookAndLoadMap(map, R"([mmap]
format = 2

[[node]]
name = "Root"

[[node]]
name = "Car"
parent = "."

[[node]]
name = "WheelFront"
parent = "Car"

[[node]]
name = "WheelBack"
parent = "Car"
)",
                                            &error))
      << error;

  MapScene scene(project, MapScene::Mode::kPlay);
  scene.Instantiate(map);

  auto car = scene.Find("Car");
  auto front = scene.Find("Car/WheelFront");
  auto back = scene.Find("Car/WheelBack");

  ASSERT_TRUE(car.IsValid());
  ASSERT_TRUE(front.IsValid());
  ASSERT_TRUE(back.IsValid());

  EXPECT_EQ(front.GetParent(), car);
  EXPECT_EQ(back.GetParent(), car);

  auto children = car.GetChildren();
  EXPECT_EQ(children.size(), 2u);
  EXPECT_TRUE((children[0] == front && children[1] == back) ||
              (children[0] == back && children[1] == front));

  // Reparent back wheel under front wheel
  back.SetParent(front, true);
  EXPECT_EQ(back.GetParent(), front);
  EXPECT_EQ(car.GetChildren().size(), 1u);
  EXPECT_EQ(front.GetChildren().size(), 1u);
  EXPECT_EQ(front.GetChildren()[0], back);
}

// Parenting an object to itself or to something below it would make the
// hierarchy loop; it must be refused and leave everything as it was.
TEST(Hierarchy, RefusesParentingThatWouldLoop) {
  std::string error;
  auto project = LoadPong(&error);
  ASSERT_TRUE(project) << error;

  Map map;
  ASSERT_TRUE(Mercury::test::CookAndLoadMap(map, R"([mmap]
format = 2

[[node]]
name = "Root"

[[node]]
name = "A"
parent = "."

[[node]]
name = "B"
parent = "A"

[[node]]
name = "C"
parent = "A/B"
)",
                                            &error))
      << error;

  MapScene scene(project, MapScene::Mode::kPlay);
  scene.Instantiate(map);
  auto a = scene.Find("A");
  auto b = scene.Find("A/B");
  auto c = scene.Find("A/B/C");
  ASSERT_TRUE(a.IsValid() && b.IsValid() && c.IsValid());
  auto root = a.GetParent();

  a.SetParent(a, false);  // itself
  EXPECT_EQ(a.GetParent(), root);
  a.SetParent(c, true);  // a grandchild
  EXPECT_EQ(a.GetParent(), root);
  b.SetParent(c, false);  // a child
  EXPECT_EQ(b.GetParent(), a);
  EXPECT_EQ(c.GetParent(), b);
  EXPECT_EQ(a.GetChildren().size(), 1u);
  EXPECT_EQ(c.GetPath(), "A/B/C");  // still walks without recursing forever

  root.SetParent(c, true);  // the root under its own descendant
  EXPECT_NE(root.GetParent(), c);
  EXPECT_EQ(a.GetParent(), root);
  a.SetParent(a, true);  // itself, keeping the world transform
  EXPECT_EQ(a.GetParent(), root);

  // Moving to a non-descendant still works.
  c.SetParent(a, false);
  EXPECT_EQ(c.GetParent(), a);
}

TEST(Hierarchy, AddForceModes) {
  std::string error;
  auto project = Project::Load(std::filesystem::path(MERCURY_SOURCE_DIR) /
                                   "examples/roll_a_ball/roll_a_ball.mproj",
                               &error);
  ASSERT_TRUE(project) << error;

  Map map;
  ASSERT_TRUE(Mercury::test::CookAndLoadMap(map, R"([mmap]
format = 2

[[component]]
node = "Ball"
type = "Transform"
[component.props]
position = { vec3 = [0.0, 5.0, 0.0] }

[[component]]
node = "Ball"
type = "SphereCollider"
[component.props]
radius = 0.5

[[component]]
node = "Ball"
type = "Rigidbody"
[component.props]
gravity_factor = 0.0
mass = 2.0
motion_type = "dynamic"

[[node]]
name = "Root"

[[node]]
name = "Ball"
parent = "."
)",
                                            &error))
      << error;

  MapScene scene(project, MapScene::Mode::kPlay);
  scene.Instantiate(map);

  auto ball = scene.Find("Ball");
  ASSERT_TRUE(ball.IsValid());

  // Apply impulse using Unity-like AddForce on GameObject
  ball.AddForce(glm::vec3(10.0f, 0.0f, 0.0f), ForceMode::kImpulse);

  // Step physics simulation
  scene.SimulatePhysics(1);

  // Ball velocity should be impulse / mass = 10 / 2 = 5 m/s
  glm::vec3 vel = ball.GetTransform()->GetVelocity();
  EXPECT_NEAR(vel.x, 5.0f, 0.2f);
}

TEST(Hierarchy, PhysicsMovementCascadesToChildren) {
  std::string error;
  auto project = Project::Load(std::filesystem::path(MERCURY_SOURCE_DIR) /
                                   "examples/roll_a_ball/roll_a_ball.mproj",
                               &error);
  ASSERT_TRUE(project) << error;

  Map map;
  ASSERT_TRUE(Mercury::test::CookAndLoadMap(map, R"([mmap]
format = 2

[[component]]
node = "Ball"
type = "Transform"
[component.props]
position = { vec3 = [0.0, 5.0, 0.0] }

[[component]]
node = "Ball"
type = "SphereCollider"
[component.props]
radius = 0.5

[[component]]
node = "Ball"
type = "Rigidbody"
[component.props]
gravity_factor = 0.0
mass = 1.0
motion_type = "dynamic"

[[component]]
node = "Ball/Antenna"
type = "Transform"
[component.props]
position = { vec3 = [0.0, 1.0, 0.0] }

[[node]]
name = "Root"

[[node]]
name = "Ball"
parent = "."

[[node]]
name = "Antenna"
parent = "Ball"
)",
                                            &error))
      << error;

  MapScene scene(project, MapScene::Mode::kPlay);
  scene.Instantiate(map);

  auto ball = scene.Find("Ball");
  auto antenna = scene.Find("Ball/Antenna");
  ASSERT_TRUE(ball.IsValid());
  ASSERT_TRUE(antenna.IsValid());

  EXPECT_EQ(ball.GetTransform()->GetPosition(), glm::vec3(0.0f, 5.0f, 0.0f));
  EXPECT_EQ(antenna.GetTransform()->GetPosition(), glm::vec3(0.0f, 6.0f, 0.0f));

  // Apply velocity to ball via AddForce VelocityChange
  ball.AddForce(glm::vec3(60.0f, 0.0f, 0.0f), ForceMode::kVelocityChange);

  // Simulate 1 tick (1/60 s, body moves ~1 unit along +X)
  scene.SimulatePhysics(1);

  const glm::vec3 ball_pos = ball.GetTransform()->GetPosition();
  const glm::vec3 antenna_pos = antenna.GetTransform()->GetPosition();

  EXPECT_GT(ball_pos.x, 0.5f);
  // Antenna must maintain exact relative offset (0, 1, 0) to Ball
  EXPECT_NEAR(antenna_pos.x, ball_pos.x, 1e-4f);
  EXPECT_NEAR(antenna_pos.y, ball_pos.y + 1.0f, 1e-4f);
  EXPECT_NEAR(antenna_pos.z, ball_pos.z, 1e-4f);
}

TEST(Hierarchy, InterpolatedHierarchy) {
  std::string error;
  auto project = LoadPong(&error);
  ASSERT_TRUE(project) << error;

  Map map;
  ASSERT_TRUE(Mercury::test::CookAndLoadMap(map, R"([mmap]
format = 2

[[component]]
node = "Parent"
type = "Transform"
[component.props]
position = { vec3 = [0.0, 0.0, 0.0] }

[[component]]
node = "Parent/Child"
type = "Transform"
[component.props]
position = { vec3 = [0.0, 10.0, 0.0] }

[[node]]
name = "Root"

[[node]]
name = "Parent"
parent = "."

[[node]]
name = "Child"
parent = "Parent"
)",
                                            &error))
      << error;

  MapScene scene(project, MapScene::Mode::kPlay);
  scene.Instantiate(map);

  auto parent = scene.Find("Parent");
  auto child = scene.Find("Parent/Child");

  // Tick begins: snapshot captured at (0, 0, 0) for parent and (0, 10, 0) for
  // child
  scene.OnTickBegin();

  // During tick, parent moves to (10, 0, 0)
  parent.GetTransform()->SetPosition(glm::vec3(10.0f, 0.0f, 0.0f));

  // Child world position should be (10, 10, 0)
  EXPECT_EQ(child.GetTransform()->GetPosition(), glm::vec3(10.0f, 10.0f, 0.0f));

  // Interpolate at alpha = 0.5
  scene.ProcessOnFrame(0.5f);

  // Parent interpolated position: (5, 0, 0)
  EXPECT_EQ(parent.GetTransform()->GetInterpolatedPosition(),
            glm::vec3(5.0f, 0.0f, 0.0f));
  // Child interpolated position must be (5, 10, 0)
  EXPECT_EQ(child.GetTransform()->GetInterpolatedPosition(),
            glm::vec3(5.0f, 10.0f, 0.0f));
}

// Regression test for #577: when a parent's Euler rotation wraps across ±180°
// between ticks, children must follow the parent's slerped orientation rather
// than flipping ~180° backwards during fractional-tick render frames.
TEST(Hierarchy, InterpolatedChildDoesNotFlipAcrossParentEulerWrap) {
  std::string error;
  auto project = LoadPong(&error);
  ASSERT_TRUE(project) << error;

  Map map;
  ASSERT_TRUE(Mercury::test::CookAndLoadMap(map, R"([mmap]
format = 2

[[component]]
node = "Player"
type = "Transform"
[component.props]
position = { vec3 = [0.0, 0.0, 0.0] }

[[component]]
node = "Player/Visual"
type = "Transform"
[component.props]
position = { vec3 = [0.0, 0.0, -2.0] }
rotation = { vec3 = [0.0, 180.0, 0.0] }

[[component]]
node = "Player/Visual/Hat"
type = "Transform"
[component.props]
position = { vec3 = [0.0, 1.0, 0.0] }
rotation = { vec3 = [0.0, 15.0, 0.0] }

[[node]]
name = "Root"

[[node]]
name = "Player"
parent = "."

[[node]]
name = "Visual"
parent = "Player"

[[node]]
name = "Hat"
parent = "Player/Visual"
)",
                                            &error))
      << error;

  MapScene scene(project, MapScene::Mode::kPlay);
  scene.Instantiate(map);

  auto player = scene.Find("Player");
  auto visual = scene.Find("Player/Visual");
  auto hat = scene.Find("Player/Visual/Hat");
  ASSERT_TRUE(player.IsValid());
  ASSERT_TRUE(visual.IsValid());
  ASSERT_TRUE(hat.IsValid());

  auto check_wrap = [&](float from_yaw, float to_yaw, float expected_mid_yaw) {
    player.GetTransform()->SetRotate(glm::vec3(0.0f, from_yaw, 0.0f));
    player.GetTransform()->SnapInterpolation();
    visual.GetTransform()->SnapInterpolation();
    hat.GetTransform()->SnapInterpolation();
    scene.ProcessOnFrame(1.0f);

    scene.OnTickBegin();
    player.GetTransform()->SetRotate(glm::vec3(0.0f, to_yaw, 0.0f));

    for (float alpha : {0.25f, 0.5f, 0.75f}) {
      scene.ProcessOnFrame(alpha);

      const glm::quat expected_parent = glm::slerp(
          Transform::EulerToQuat(glm::vec3(0.0f, from_yaw, 0.0f)),
          Transform::EulerToQuat(glm::vec3(0.0f, to_yaw, 0.0f)), alpha);
      const glm::quat expected_visual =
          expected_parent *
          Transform::EulerToQuat(glm::vec3(0.0f, 180.0f, 0.0f));
      const glm::quat expected_hat =
          expected_visual *
          Transform::EulerToQuat(glm::vec3(0.0f, 15.0f, 0.0f));

      const glm::vec3 expected_visual_fwd =
          expected_visual * glm::vec3(0.0f, 0.0f, -1.0f);
      const glm::vec3 actual_visual_fwd =
          glm::mat3(visual.GetTransform()->GetRotationMatrix()) *
          glm::vec3(0.0f, 0.0f, -1.0f);
      EXPECT_GT(glm::dot(actual_visual_fwd, expected_visual_fwd), 0.9999f)
          << "from=" << from_yaw << " to=" << to_yaw << " alpha=" << alpha;

      const glm::vec3 expected_visual_pos =
          expected_parent * glm::vec3(0.0f, 0.0f, -2.0f);
      const glm::vec3 actual_visual_pos =
          visual.GetTransform()->GetInterpolatedPosition();
      EXPECT_NEAR(actual_visual_pos.x, expected_visual_pos.x, 1e-3f);
      EXPECT_NEAR(actual_visual_pos.y, expected_visual_pos.y, 1e-3f);
      EXPECT_NEAR(actual_visual_pos.z, expected_visual_pos.z, 1e-3f);

      EXPECT_NEAR(
          std::abs(glm::dot(hat.GetTransform()->GetInterpolatedRotationQuat(),
                            expected_hat)),
          1.0f, 1e-4f);
    }

    // Spot-check midpoint orientation explicitly at alpha = 0.5.
    scene.ProcessOnFrame(0.5f);
    const glm::quat expected_mid_visual =
        Transform::EulerToQuat(glm::vec3(0.0f, expected_mid_yaw, 0.0f)) *
        Transform::EulerToQuat(glm::vec3(0.0f, 180.0f, 0.0f));
    EXPECT_NEAR(
        std::abs(glm::dot(visual.GetTransform()->GetInterpolatedRotationQuat(),
                          expected_mid_visual)),
        1.0f, 1e-4f);
  };

  check_wrap(179.0f, -179.0f, 180.0f);
  check_wrap(215.0f, -135.0f, -140.0f);
}

// The editor moves one node this way while a handle is dragged, instead of
// rebuilding the scene every frame: the result must match a rebuild.
TEST(Hierarchy, SyncNodeTransformMatchesRebuild) {
  std::string error;
  auto project = LoadPong(&error);
  ASSERT_TRUE(project) << error;

  Map map;
  ASSERT_TRUE(Mercury::test::CookAndLoadMap(map, R"([mmap]
format = 2

[[component]]
node = "Player"
type = "Transform"
[component.props]
position = { vec3 = [10.0, 0.0, 0.0] }

[[component]]
node = "Player/Weapon"
type = "Transform"
[component.props]
position = { vec3 = [2.0, 3.0, 4.0] }

[[node]]
name = "Root"

[[node]]
name = "Player"
parent = "."

[[node]]
name = "Weapon"
parent = "Player"
)",
                                            &error))
      << error;

  MapScene scene(project, MapScene::Mode::kEdit);
  scene.Instantiate(map);

  MapNode* player = map.GetRoot()->children[0].get();
  ASSERT_TRUE(player);
  ComponentData* transform = player->FindComponent("Transform");
  ASSERT_TRUE(transform);
  transform->properties.Set("position", glm::vec3(1.0f, 2.0f, 3.0f));
  transform->properties.Set("rotation", glm::vec3(0.0f, 90.0f, 0.0f));
  ASSERT_TRUE(scene.SyncNodeTransform(*player));

  const glm::vec3 synced =
      scene.Find("Player/Weapon").GetTransform()->GetPosition();
  EXPECT_EQ(scene.Find("Player").GetTransform()->GetPosition(),
            glm::vec3(1, 2, 3));

  MapScene rebuilt(project, MapScene::Mode::kEdit);
  rebuilt.Instantiate(map);
  const glm::vec3 expected =
      rebuilt.Find("Player/Weapon").GetTransform()->GetPosition();
  EXPECT_TRUE(glm::all(glm::epsilonEqual(synced, expected, 1e-2f)));
}
