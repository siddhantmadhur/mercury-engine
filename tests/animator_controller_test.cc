// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

// Runtime tests for loading cooked AnimatorController (.manim.mbin) assets.

#include <gtest/gtest.h>

#include <cmath>
#include <filesystem>
#include <random>
#include <string>

#include "animation/animator_controller.h"
#include "test_cook_helper.h"

using namespace Mercury;

TEST(AnimatorController, LoadsCookedParametersLayersStatesAndTransitions) {
  const auto dir =
      std::filesystem::temp_directory_path() /
      ("mercury_anim_ctrl_test_" + std::to_string(std::random_device{}()));
  constexpr const char* kSource = R"([manimator]
format = 2

[[parameter]]
name = "attack"
type = "trigger"

[[parameter]]
name = "speed"
type = "float"
default = 0.25

[[layer]]
name = "Base"
[layer.props]
weight = 0.8

[[state]]
layer = "Base"
name = "Idle"
default = true
[state.props]
clip = "Armature|Idle"

[[state]]
layer = "Base"
name = "Run"
[state.props]
clip = "Armature|Run"

[[transition]]
layer = "Base"
from = "Idle"
to = "Run"
[transition.props]
duration = 0.25
conditions = [["speed", "greater", 0.5]]
)";
  std::string error;
  const auto path = Mercury::test::WriteAndCookAsset(dir, "anim/player.manim",
                                                     kSource, &error);
  ASSERT_FALSE(path.empty()) << error;

  auto controller = AnimatorController::Load(path, &error);
  ASSERT_NE(controller, nullptr) << error;
  ASSERT_EQ(controller->Parameters().size(), 2u);
  EXPECT_EQ(controller->Parameters()[0].name, "attack");
  EXPECT_EQ(controller->Parameters()[0].type,
            AnimatorParameter::Type::kTrigger);
  EXPECT_EQ(controller->Parameters()[1].name, "speed");
  EXPECT_EQ(controller->Parameters()[1].type, AnimatorParameter::Type::kFloat);
  EXPECT_FLOAT_EQ(controller->Parameters()[1].default_value, 0.25f);

  ASSERT_EQ(controller->Layers().size(), 1u);
  const auto& layer = controller->Layers()[0];
  EXPECT_EQ(layer.name, "Base");
  EXPECT_FLOAT_EQ(layer.weight, 0.8f);
  EXPECT_EQ(layer.default_state, 0);
  ASSERT_EQ(layer.states.size(), 2u);
  EXPECT_EQ(layer.states[0].clip, "Armature|Idle");
  EXPECT_EQ(layer.states[1].clip, "Armature|Run");
  ASSERT_EQ(layer.transitions.size(), 1u);
  EXPECT_FLOAT_EQ(layer.transitions[0].duration, 0.25f);
  EXPECT_TRUE(std::isfinite(layer.transitions[0].duration));

  std::error_code ec;
  std::filesystem::remove_all(dir, ec);
}

TEST(AnimatorController, MissingCookedFileReturnsNullWithError) {
  std::string error;
  auto controller =
      AnimatorController::Load("/nonexistent/path/missing.manim", &error);
  EXPECT_EQ(controller, nullptr);
  EXPECT_FALSE(error.empty());
}
