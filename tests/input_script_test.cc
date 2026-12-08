// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

// Parsing tests for the input script: the commands the player and the RPC
// play tools accept, including `hold` and `wait map`.

#include <gtest/gtest.h>

#include <string>

#include <GLFW/glfw3.h>

#include "input/input_actions.h"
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
  EXPECT_FALSE(
      script.ApplyLiveLine("frobnicate", 0, input, nullptr, hooks, &error));
  EXPECT_NE(error.find("unknown input command"), std::string::npos) << error;
  // A valid line is accepted; with no window it still updates the input
  // manager's state.
  EXPECT_TRUE(script.ApplyLiveLine("press w", 0, input, nullptr, hooks, &error))
      << error;
  script.ApplyLiveFrame(0, input, nullptr, hooks);
  EXPECT_TRUE(input.IsPressed(GLFW_KEY_W));
}

TEST(InputScript, ParsesAndDispatchesRecordCommands) {
  InputScript script;
  std::string error;
  ASSERT_TRUE(
      script.LoadFromString("0 record start clip.mp4 640 360 30\n"
                            "5 record stop\n"
                            "10 record clip burst.mp4 15 320 180 30\n",
                            &error))
      << error;

  struct StartCall {
    std::string file;
    uint64_t frames;
    uint32_t width;
    uint32_t height;
    uint32_t fps;
  };
  std::vector<StartCall> starts;
  int stops = 0;
  InputScript::Hooks hooks;
  hooks.record_start = [&](const std::string& file, uint64_t frames, uint32_t w,
                           uint32_t h, uint32_t fps) {
    starts.push_back({file, frames, w, h, fps});
  };
  hooks.record_stop = [&] { stops++; };

  InputManager input;
  script.Apply(0, input, nullptr, hooks);
  script.Apply(5, input, nullptr, hooks);
  script.Apply(10, input, nullptr, hooks);

  ASSERT_EQ(starts.size(), 2u);
  EXPECT_EQ(starts[0].file, "clip.mp4");
  EXPECT_EQ(starts[0].frames, 0u);
  EXPECT_EQ(starts[0].width, 640u);
  EXPECT_EQ(starts[0].height, 360u);
  EXPECT_EQ(starts[0].fps, 30u);
  EXPECT_EQ(stops, 1);
  EXPECT_EQ(starts[1].file, "burst.mp4");
  EXPECT_EQ(starts[1].frames, 15u);
  EXPECT_EQ(starts[1].width, 320u);
  EXPECT_EQ(starts[1].height, 180u);
  EXPECT_EQ(starts[1].fps, 30u);
}

TEST(InputScript, RejectsMalformedRecordCommands) {
  InputScript script;
  std::string error;
  EXPECT_FALSE(script.LoadFromString("0 record\n", &error));
  EXPECT_FALSE(script.LoadFromString("0 record bogus foo.mp4\n", &error));
  EXPECT_FALSE(script.LoadFromString("0 record start\n", &error));
  EXPECT_FALSE(script.LoadFromString("0 record start out.mp4 640\n", &error));
  EXPECT_FALSE(script.LoadFromString("0 record clip out.mp4 0\n", &error));
  EXPECT_FALSE(script.LoadFromString("0 record stop extra\n", &error));
}

// Regression for #575: tap <key> (and hold <key> 1) must stay pressed during
// the frame it fires even after ApplyLiveFrame runs on that same frame, so
// InputAction::WasPressedThisFrame() triggers inside Behaviour::OnFrame.
TEST(InputScript, TapTriggersInputActionWasPressedThisFrame) {
  InputActionAsset asset;
  std::string error;
  ASSERT_TRUE(asset.LoadFromString(R"([minput]
format = 2

[[map]]
name = "Gameplay"

[[action]]
name = "Gameplay/Trigger"
type = "button"
[action.props]
bindings = ["<Keyboard>/t"]
)",
                                   &error))
      << error;

  InputScript script;
  ASSERT_TRUE(script.LoadFromString("2 tap t\n5 hold t 1\n", &error)) << error;

  InputManager input;
  InputScript::Hooks hooks;
  asset.EnableMap();
  const InputAction* trigger = asset.Find("Gameplay/Trigger");
  ASSERT_NE(trigger, nullptr);

  bool saw_tap = false;
  bool saw_hold_one = false;
  for (uint64_t frame = 0; frame < 8; ++frame) {
    input.BeginFrameFreshPresses();
    script.Apply(frame, input, nullptr, hooks);
    script.ApplyLiveFrame(frame, input, nullptr, hooks);
    asset.Update(input);
    if (frame == 2) {
      saw_tap = trigger->WasPressedThisFrame();
      EXPECT_TRUE(trigger->IsPressed());
    } else if (frame == 3) {
      EXPECT_FALSE(trigger->IsPressed());
    } else if (frame == 5) {
      saw_hold_one = trigger->WasPressedThisFrame();
      EXPECT_TRUE(trigger->IsPressed());
    } else if (frame == 6) {
      EXPECT_FALSE(trigger->IsPressed());
    }
  }
  EXPECT_TRUE(saw_tap);
  EXPECT_TRUE(saw_hold_one);
}
