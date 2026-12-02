// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

// Regression tests for the strict .manim loader: a key written in the wrong
// table is still read (so the file means what its author meant), and the
// loader reports the misplacement instead of silently dropping it.

#include <gtest/gtest.h>

#include <string>
#include <vector>

#include "animation/animator_controller.h"
#include "serialization/mtext.h"

using namespace Mercury;

namespace {

const char* const kMisplacedType = R"([manimator]
format = 2

[[parameter]]
name = "attack"
[parameter.props]
type = "trigger"
default = 0.0

[[layer]]
name = "Base"

[[state]]
layer = "Base"
name = "Idle"
default = true
[state.props]
clip = "Armature|Idle"

[[transition]]
layer = "Base"
from = "Idle"
to = "Idle"
[transition.props]
conditions = [["attack", "if", 0.0]]
)";

}  // namespace

TEST(AnimatorController, MisplacedParameterTypeStillMakesATrigger) {
  std::string error;
  std::vector<std::string> warnings;
  auto controller = AnimatorController::FromString(kMisplacedType, &error,
                                                   &warnings);
  ASSERT_NE(controller, nullptr) << error;
  ASSERT_EQ(controller->Parameters().size(), 1u);
  EXPECT_EQ(controller->Parameters()[0].name, "attack");
  EXPECT_EQ(controller->Parameters()[0].type,
            AnimatorParameter::Type::kTrigger);
  // The misplacement is loud, not silent.
  bool reported = false;
  for (const std::string& warning : warnings) {
    if (warning.find("type") != std::string::npos &&
        warning.find("[parameter.props]") != std::string::npos) {
      reported = true;
    }
  }
  EXPECT_TRUE(reported) << warnings.size() << " warnings";
}

TEST(AnimatorController, MisplacedStateDefaultAndClipAreFound) {
  std::string error;
  std::vector<std::string> warnings;
  auto controller = AnimatorController::FromString(R"([manimator]
format = 2

[[layer]]
name = "Base"

[[state]]
layer = "Base"
name = "Move"
[state.props]
default = true
clip = "Armature|Run"
)",
                                                   &error, &warnings);
  ASSERT_NE(controller, nullptr) << error;
  ASSERT_EQ(controller->Layers().size(), 1u);
  EXPECT_EQ(controller->Layers()[0].default_state, 0);
  EXPECT_EQ(controller->Layers()[0].states[0].clip, "Armature|Run");
  bool default_reported = false;
  for (const std::string& warning : warnings) {
    if (warning.find("\"default\"") != std::string::npos &&
        warning.find("section line") != std::string::npos) {
      default_reported = true;
    }
  }
  EXPECT_TRUE(default_reported);
}

TEST(AnimatorController, UnknownKeysAreReportedWithALine) {
  std::string error;
  std::vector<std::string> warnings;
  auto controller = AnimatorController::FromString(R"([manimator]
format = 2

[[parameter]]
name = "Speed"
speeed = 1.0
)",
                                                   &error, &warnings);
  ASSERT_NE(controller, nullptr) << error;
  ASSERT_EQ(warnings.size(), 1u);
  EXPECT_NE(warnings[0].find("unknown key \"speeed\""), std::string::npos);
  // The section's line, so the author can jump to the table.
  EXPECT_NE(warnings[0].find("line 4"), std::string::npos) << warnings[0];
}
