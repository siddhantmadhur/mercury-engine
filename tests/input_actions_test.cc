// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#include "input/input_actions.h"

#include <gtest/gtest.h>

#include <filesystem>
#include <random>
#include <string>
#include <vector>

#include "GLFW/glfw3.h"
#include "test_cook_helper.h"

using namespace Mercury;

namespace {

InputActionsDesc SampleActions() {
  InputActionsDesc desc;
  desc.maps = {"Player", "UI", "Empty"};
  desc.class_name = "GameInput";
  desc.header = "res://src/generated/game_input.h";
  InputActionDesc jump;
  jump.map = "Player";
  jump.name = "Jump";
  jump.bindings = {"<Keyboard>/space", "<Gamepad>/buttonSouth"};
  InputActionDesc move;
  move.map = "Player";
  move.name = "Move";
  move.type = InputAction::Type::kValue;
  move.vector2 = true;
  move.bindings = {"<Gamepad>/leftStick"};
  move.composites.push_back({{"<Keyboard>/w", "<Keyboard>/upArrow"},
                             {"<Keyboard>/s"},
                             {"<Keyboard>/a"},
                             {"<Keyboard>/d"}});
  InputActionDesc submit;
  submit.map = "UI";
  submit.name = "Submit";
  submit.type = InputAction::Type::kPassThrough;
  desc.actions = {jump, move, submit};
  return desc;
}

}  // namespace

TEST(InputActions, AssetLoadsCookedActionsFromSerializedSource) {
  const auto dir =
      std::filesystem::temp_directory_path() /
      ("mercury_input_actions_test_" + std::to_string(std::random_device{}()));
  std::string error;
  const auto path = Mercury::test::WriteAndCookAsset(
      dir, "input/actions.minput", SerializeInputActions(SampleActions()),
      &error);
  ASSERT_FALSE(path.empty()) << error;

  InputActionAsset asset;
  ASSERT_TRUE(asset.Load(path, &error)) << error;
  ASSERT_NE(asset.Find("Player/Move"), nullptr);
  EXPECT_EQ(asset.Find("Player/Move")->GetType(), InputAction::Type::kValue);
  EXPECT_NE(asset.Find("Jump"), nullptr);
  EXPECT_EQ(asset.GetMap("Player").size(), 2u);
  ASSERT_NE(asset.Find("UI/Submit"), nullptr);
  EXPECT_EQ(asset.Find("UI/Submit")->GetType(),
            InputAction::Type::kPassThrough);

  std::error_code ec;
  std::filesystem::remove_all(dir, ec);
}

TEST(InputActions, AssetLoadsCookedActionsWithoutMapSections) {
  const auto dir =
      std::filesystem::temp_directory_path() /
      ("mercury_input_actions_nomap_" + std::to_string(std::random_device{}()));
  constexpr const char* kSource = R"([minput]
format = 2
editor_version = "1.0.0"

[[action]]
name = "Player/Jump"
type = "button"
[action.props]
bindings = ["<Keyboard>/space"]

[[action]]
control = "vector2"
name = "Look"
type = "passthrough"
[action.props]
bindings = "<Mouse>/delta"
)";
  std::string error;
  const auto path = Mercury::test::WriteAndCookAsset(
      dir, "input/actions.minput", kSource, &error);
  ASSERT_FALSE(path.empty()) << error;

  InputActionAsset asset;
  ASSERT_TRUE(asset.Load(path, &error)) << error;
  ASSERT_NE(asset.Find("Player/Jump"), nullptr);
  ASSERT_NE(asset.Find("Look"), nullptr);
  EXPECT_EQ(asset.Find("Look")->GetType(), InputAction::Type::kPassThrough);

  std::error_code ec;
  std::filesystem::remove_all(dir, ec);
}

TEST(InputActions, ControlNamesAndKeysAreInverse) {
  for (int key :
       {GLFW_KEY_A, GLFW_KEY_Z, GLFW_KEY_0, GLFW_KEY_F5, GLFW_KEY_KP_3,
        GLFW_KEY_SPACE, GLFW_KEY_LEFT_SHIFT, GLFW_KEY_UP, GLFW_KEY_PAGE_DOWN}) {
    const std::string control = ControlFromKey(key);
    ASSERT_FALSE(control.empty()) << key;
    EXPECT_EQ(KeyFromControl(control), key) << control;
  }
  EXPECT_EQ(ControlFromKey(GLFW_KEY_LEFT_SHIFT), "leftShift");
  EXPECT_EQ(KeyFromControl("LEFTSHIFT"), GLFW_KEY_LEFT_SHIFT);
  EXPECT_EQ(ControlFromGamepadButton(GLFW_GAMEPAD_BUTTON_A), "buttonSouth");
}

TEST(InputActions, KnownControlPathsAreReadable) {
  bool has_space = false;
  for (std::string_view path : KnownControlPaths()) {
    ASSERT_TRUE(path.starts_with("<")) << path;
    if (path.starts_with("<Keyboard>/") && path != "<Keyboard>/shift" &&
        path != "<Keyboard>/ctrl" && path != "<Keyboard>/anyKey") {
      EXPECT_NE(KeyFromControl(path.substr(11)), GLFW_KEY_UNKNOWN) << path;
    }
    has_space |= path == "<Keyboard>/space";
  }
  EXPECT_TRUE(has_space);
}
