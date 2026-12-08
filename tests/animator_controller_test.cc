// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

// Regression tests for the strict .manim loader: a key written in the wrong
// table is still read (so the file means what its author meant), and the
// loader reports the misplacement instead of silently dropping it.

#include <gtest/gtest.h>

#include <cmath>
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
  auto controller =
      AnimatorController::FromString(kMisplacedType, &error, &warnings);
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

// Regression for #512 & #572: non-finite values are sanitized and malformed
// transition condition operators / lengths emit clear warnings.
TEST(AnimatorController, SanitizesNonFiniteValuesAndWarnsOnBadConditions) {
  std::string error;
  std::vector<std::string> warnings;
  auto controller = AnimatorController::FromString(R"([manimator]
format = 2

[[parameter]]
name = "Speed"
type = "float"
default = 0.0

[[layer]]
name = "Base"
[layer.props]
weight = 1e40

[[state]]
layer = "Base"
name = "Idle"
default = true
speed = 1e40
[state.props]
clip = "Idle"

[[transition]]
layer = "Base"
from = "Idle"
to = "Idle"
[transition.props]
duration = 1e40
conditions = [["Speed", ">", 0.5], ["Speed"], ["Speed", "greater"]]
)",
                                                   &error, &warnings);
  ASSERT_NE(controller, nullptr) << error;
  ASSERT_EQ(controller->Layers().size(), 1u);
  EXPECT_TRUE(std::isfinite(controller->Layers()[0].weight));
  EXPECT_TRUE(std::isfinite(controller->Layers()[0].states[0].speed));
  EXPECT_TRUE(std::isfinite(controller->Layers()[0].transitions[0].duration));
  bool saw_unknown_op = false;
  bool saw_short = false;
  bool saw_missing_threshold = false;
  for (const auto& w : warnings) {
    if (w.find("unknown operator") != std::string::npos) saw_unknown_op = true;
    if (w.find("fewer than 2") != std::string::npos) saw_short = true;
    if (w.find("missing a threshold") != std::string::npos)
      saw_missing_threshold = true;
  }
  EXPECT_TRUE(saw_unknown_op);
  EXPECT_TRUE(saw_short);
  EXPECT_TRUE(saw_missing_threshold);
}
