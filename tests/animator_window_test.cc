// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#include <gtest/gtest.h>

#include <filesystem>
#include <string>
#include <vector>

#include "animator_window.h"
#include "console.h"
#include "introspection/introspection.h"
#include "project/project.h"
#include "templates.h"
#include "test_paths.h"

using namespace Mercury;
namespace fs = std::filesystem;

namespace {

fs::path FreshDir(const char* name) {
  const fs::path dir = Mercury::test::CacheDir() / name;
  std::error_code ec;
  fs::remove_all(dir, ec);
  fs::create_directories(dir, ec);
  return dir;
}

}  // namespace

TEST(AnimatorWindowTest, CreateEditSaveRoundTripsPositionsAndValidatesCleanly) {
  const fs::path parent = FreshDir("animator_window_roundtrip");
  std::string error;
  const fs::path mproj =
      Templates::CreateProject(parent, "AnimTest", true, &error);
  ASSERT_FALSE(mproj.empty()) << error;
  auto project = Project::Load(mproj, &error);
  ASSERT_NE(project, nullptr) << error;

  const fs::path manim = project->GetRoot() / "animations" / "hero.manim";
  ASSERT_TRUE(Templates::CreateAnimatorController(manim));

  Console console;
  AnimatorWindow win(console);
  win.SetProject(project);
  ASSERT_TRUE(win.Open("res://animations/hero.manim"));
  ASSERT_EQ(win.Controller().Layers().size(), 1u);
  ASSERT_EQ(win.Controller().Layers()[0].states.size(), 1u);

  const int p_speed =
      win.AddParameter(AnimatorParameter::Type::kFloat, "Speed");
  const int p_jump =
      win.AddParameter(AnimatorParameter::Type::kTrigger, "Jump");
  ASSERT_EQ(p_speed, 0);
  ASSERT_EQ(p_jump, 1);

  const int run_idx = win.AddState(0, "Run", glm::vec2(540.0f, 120.0f),
                                   AnimatorState::Blend::k1D);
  ASSERT_EQ(run_idx, 1);
  win.SetStateParameter(0, run_idx, "Speed");
  const int m0 = win.AddBlendMotion(0, run_idx, "Walk");
  const int m1 = win.AddBlendMotion(0, run_idx, "Sprint");
  win.SetBlendMotionThreshold(0, run_idx, m0, 0.2f);
  win.SetBlendMotionThreshold(0, run_idx, m1, 1.0f);

  const int tr_idx = win.AddTransition(0, 0, run_idx);
  ASSERT_EQ(tr_idx, 0);
  const int cond_idx = win.AddCondition(0, tr_idx);
  win.SetConditionParameter(0, tr_idx, cond_idx, "Speed");
  win.SetConditionMode(0, tr_idx, cond_idx, AnimatorCondition::Mode::kGreater);
  win.SetConditionThreshold(0, tr_idx, cond_idx, 0.1f);

  // Renaming parameter propagates into blend tree parameter and transition
  // condition.
  ASSERT_TRUE(win.RenameParameter(p_speed, "MoveSpeed"));
  EXPECT_EQ(win.Controller().Layers()[0].states[run_idx].parameter,
            "MoveSpeed");
  EXPECT_EQ(
      win.Controller().Layers()[0].transitions[tr_idx].conditions[0].parameter,
      "MoveSpeed");

  win.SetStatePos(0, 0, glm::vec2(310.0f, 140.0f));
  ASSERT_TRUE(win.IsDirty());
  ASSERT_TRUE(win.Save());
  EXPECT_FALSE(win.IsDirty());

  // Reload and verify positions + zero unknown-key warnings.
  std::vector<std::string> warnings;
  auto reloaded = AnimatorController::Load(manim.string(), &error, &warnings);
  ASSERT_NE(reloaded, nullptr) << error;
  ASSERT_EQ(reloaded->Layers()[0].states.size(), 2u);
  ASSERT_TRUE(reloaded->Layers()[0].states[0].editor_pos.has_value());
  EXPECT_FLOAT_EQ(reloaded->Layers()[0].states[0].editor_pos->x, 310.0f);
  EXPECT_FLOAT_EQ(reloaded->Layers()[0].states[0].editor_pos->y, 140.0f);
  ASSERT_TRUE(reloaded->Layers()[0].states[1].editor_pos.has_value());
  EXPECT_FLOAT_EQ(reloaded->Layers()[0].states[1].editor_pos->x, 540.0f);

  const auto report = introspection::ValidateProject(*project);
  for (const auto& d : report.diagnostics) {
    EXPECT_NE(d.severity, "error")
        << d.file << ":" << d.line << " " << d.message;
    EXPECT_EQ(d.message.find("unknown key"), std::string::npos) << d.message;
  }
}

TEST(AnimatorWindowTest, RemovingStateRemapsTransitionIndicesAndUndoRestores) {
  const fs::path parent = FreshDir("animator_window_remap");
  std::string error;
  const fs::path mproj =
      Templates::CreateProject(parent, "AnimRemap", true, &error);
  ASSERT_FALSE(mproj.empty()) << error;
  auto project = Project::Load(mproj, &error);
  ASSERT_NE(project, nullptr) << error;

  const fs::path manim = project->GetRoot() / "animations" / "remap.manim";
  ASSERT_TRUE(Templates::CreateAnimatorController(manim));

  Console console;
  AnimatorWindow win(console);
  win.SetProject(project);
  ASSERT_TRUE(win.Open("res://animations/remap.manim"));

  const int b = win.AddState(0, "B", glm::vec2(400.0f, 100.0f));
  const int c = win.AddState(0, "C", glm::vec2(600.0f, 100.0f));
  win.SetDefaultState(0, c);
  win.AddTransition(0, 0, c);   // Idle -> C (should remap to 0 -> 1)
  win.AddTransition(0, b, c);   // B -> C (should be removed)
  win.AddTransition(0, -1, c);  // Any State -> C (should remap to -1 -> 1)

  win.RemoveState(0, b);
  const auto& layer = win.Controller().Layers()[0];
  ASSERT_EQ(layer.states.size(), 2u);
  EXPECT_EQ(layer.states[1].name, "C");
  EXPECT_EQ(layer.default_state, 1);
  ASSERT_EQ(layer.transitions.size(), 2u);
  EXPECT_EQ(layer.transitions[0].from, 0);
  EXPECT_EQ(layer.transitions[0].to, 1);
  EXPECT_EQ(layer.transitions[1].from, -1);
  EXPECT_EQ(layer.transitions[1].to, 1);

  ASSERT_TRUE(win.CanUndo());
  win.Undo();
  EXPECT_EQ(win.Controller().Layers()[0].states.size(), 3u);
  EXPECT_EQ(win.Controller().Layers()[0].transitions.size(), 3u);
  ASSERT_TRUE(win.CanRedo());
  win.Redo();
  EXPECT_EQ(win.Controller().Layers()[0].states.size(), 2u);
}
