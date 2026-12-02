// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

// Parsing tests for the input script: the commands the player and the MCP
// play tools accept, including `hold` and `wait map`.

#include <gtest/gtest.h>

#include <string>

#include <GLFW/glfw3.h>

#include "input/input_manager.h"
#include "input/input_script.h"

using namespace Mercury;

TEST(InputScript, ParsesHoldAndWaitMap) {
  InputScript script;
  std::string error;
  ASSERT_TRUE(script.LoadFromString(
      "10 press w\n20 hold space 12\n40 wait map\n60 release w\n", &error))
      << error;
  EXPECT_FALSE(script.IsEmpty());
  EXPECT_FALSE(script.IsWaitingForMap());
}

TEST(InputScript, RejectsHoldWithoutAFrameCount) {
  InputScript script;
  std::string error;
  EXPECT_FALSE(script.LoadFromString("10 hold space\n", &error));
  EXPECT_NE(error.find("hold needs"), std::string::npos) << error;
  EXPECT_FALSE(script.LoadFromString("10 hold nope 3\n", &error));
  EXPECT_FALSE(script.LoadFromString("10 hold space 0\n", &error));
}

TEST(InputScript, RejectsWaitWithoutMap) {
  InputScript script;
  std::string error;
  EXPECT_FALSE(script.LoadFromString("10 wait\n", &error));
  EXPECT_NE(error.find("\"map\""), std::string::npos) << error;
  EXPECT_FALSE(script.LoadFromString("10 wait player\n", &error));
}

TEST(InputScript, LiveLinesUseTheSameCommandsWithoutAFrame) {
  InputScript script;
  InputManager input;
  InputScript::Hooks hooks;
  std::string error;
  // An unknown command is refused rather than queued.
  EXPECT_FALSE(script.ApplyLiveLine("frobnicate", 0, input, nullptr, hooks,
                                    &error));
  EXPECT_NE(error.find("unknown input command"), std::string::npos) << error;
  // A valid line is accepted; with no window it still updates the input
  // manager's state.
  EXPECT_TRUE(script.ApplyLiveLine("press w", 0, input, nullptr, hooks,
                                   &error))
      << error;
  script.ApplyLiveFrame(0, input, nullptr, hooks);
  EXPECT_TRUE(input.IsPressed(GLFW_KEY_W));
}
