// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#include <gtest/gtest.h>

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <nlohmann/json.hpp>

#include "GLFW/glfw3.h"
#include "application/application.h"
#include "input/input_actions.h"
#include "input/input_manager.h"
#include "input/input_script.h"
#include "math/time.h"
#include "project/project.h"
#include "properties/model.h"
#include "scene/map_scene.h"
#include "test_cook_helper.h"

namespace Mercury {
namespace {

class InputManagerTest : public ::testing::Test {
 protected:
  void SetUp() override { Time::Reset(1.0f / 60.0f); }
  void TearDown() override {
    if (Time::InTick()) Time::EndTick();
  }
};

TEST_F(InputManagerTest, PressIsSeenOncePerFrameAndOncePerTick) {
  InputManager input;
  input.BeginFrameFreshPresses();
  input.InjectKeyEvent(GLFW_KEY_A, GLFW_PRESS);

  // Frames run twice as fast as ticks: this frame reads the press, the next
  // frame does not, and the tick that follows still sees it exactly once.
  EXPECT_TRUE(input.IsJustPressed(GLFW_KEY_A));
  input.BeginFrameFreshPresses();
  EXPECT_FALSE(input.IsJustPressed(GLFW_KEY_A));

  Time::BeginTick();
  EXPECT_TRUE(input.IsJustPressed(GLFW_KEY_A));
  input.ResetFreshPresses();
  Time::EndTick();
  Time::BeginTick();
  EXPECT_FALSE(input.IsJustPressed(GLFW_KEY_A));
  Time::EndTick();
}

TEST_F(InputManagerTest, TwoTicksInOneFrameOnlyTheFirstSeesThePress) {
  InputManager input;
  input.BeginFrameFreshPresses();
  input.InjectKeyEvent(GLFW_KEY_A, GLFW_PRESS);

  Time::BeginTick();
  EXPECT_TRUE(input.IsJustPressed(GLFW_KEY_A));
  input.ResetFreshPresses();
  Time::EndTick();

  Time::BeginTick();
  EXPECT_FALSE(input.IsJustPressed(GLFW_KEY_A));
  Time::EndTick();
}

TEST_F(InputManagerTest, TapWithinOneFrameIsSeenInBothPhases) {
  InputManager input;
  input.BeginFrameFreshPresses();
  input.InjectKeyEvent(GLFW_KEY_A, GLFW_PRESS);
  input.InjectKeyEvent(GLFW_KEY_A, GLFW_RELEASE);

  EXPECT_FALSE(input.IsPressed(GLFW_KEY_A));
  EXPECT_TRUE(input.IsJustPressed(GLFW_KEY_A));

  Time::BeginTick();
  EXPECT_TRUE(input.IsJustPressed(GLFW_KEY_A));
  input.ResetFreshPresses();
  Time::EndTick();

  input.BeginFrameFreshPresses();
  EXPECT_FALSE(input.IsJustPressed(GLFW_KEY_A));
  Time::BeginTick();
  EXPECT_FALSE(input.IsJustPressed(GLFW_KEY_A));
  Time::EndTick();
}

TEST_F(InputManagerTest, MousePressIsSeenOncePerFrameAndOncePerTick) {
  InputManager input;
  input.BeginFrameFreshPresses();
  input.InjectMouseButtonEvent(GLFW_MOUSE_BUTTON_LEFT, GLFW_PRESS);

  EXPECT_TRUE(input.IsJustPressed(MouseButton::kLeft));
  input.BeginFrameFreshPresses();
  EXPECT_FALSE(input.IsJustPressed(MouseButton::kLeft));

  Time::BeginTick();
  EXPECT_TRUE(input.IsJustPressed(MouseButton::kLeft));
  input.ResetFreshPresses();
  Time::EndTick();
  Time::BeginTick();
  EXPECT_FALSE(input.IsJustPressed(MouseButton::kLeft));
  Time::EndTick();
}

TEST_F(InputManagerTest, MouseTapAndRepeatDoNotClearThePendingPress) {
  InputManager input;
  input.BeginFrameFreshPresses();
  input.InjectMouseButtonEvent(GLFW_MOUSE_BUTTON_RIGHT, GLFW_PRESS);
  input.InjectMouseButtonEvent(GLFW_MOUSE_BUTTON_RIGHT, GLFW_RELEASE);
  EXPECT_FALSE(input.IsPressed(MouseButton::kRight));

  Time::BeginTick();
  EXPECT_TRUE(input.IsJustPressed(MouseButton::kRight));
  input.ResetFreshPresses();
  Time::EndTick();

  input.BeginFrameFreshPresses();
  input.InjectMouseButtonEvent(GLFW_MOUSE_BUTTON_RIGHT, GLFW_REPEAT);
  EXPECT_TRUE(input.IsPressed(MouseButton::kRight));
  EXPECT_FALSE(input.IsJustPressed(MouseButton::kRight));
  Time::BeginTick();
  EXPECT_FALSE(input.IsJustPressed(MouseButton::kRight));
  Time::EndTick();
}

TEST_F(InputManagerTest, HeldKeyDoesNotRetriggerOnRepeat) {
  InputManager input;
  input.BeginFrameFreshPresses();
  input.InjectKeyEvent(GLFW_KEY_A, GLFW_PRESS);
  input.InjectKeyEvent(GLFW_KEY_A, GLFW_REPEAT);
  EXPECT_TRUE(input.IsPressed(GLFW_KEY_A));
  EXPECT_TRUE(input.IsJustPressed(GLFW_KEY_A));

  input.BeginFrameFreshPresses();
  input.InjectKeyEvent(GLFW_KEY_A, GLFW_REPEAT);
  EXPECT_FALSE(input.IsJustPressed(GLFW_KEY_A));

  Time::BeginTick();
  EXPECT_TRUE(input.IsJustPressed(GLFW_KEY_A));
  input.ResetFreshPresses();
  Time::EndTick();

  input.BeginFrameFreshPresses();
  input.InjectKeyEvent(GLFW_KEY_A, GLFW_REPEAT);
  Time::BeginTick();
  EXPECT_FALSE(input.IsJustPressed(GLFW_KEY_A));
  Time::EndTick();

  input.InjectKeyEvent(GLFW_KEY_A, GLFW_RELEASE);
  EXPECT_FALSE(input.IsPressed(GLFW_KEY_A));
}

TEST(InputScriptTest, DumpAcceptsNoNodesAWildcardAndSemicolonPaths) {
  InputScript script;
  std::string error;
  ASSERT_TRUE(script.LoadFromString(R"(1 dump out.json
2 dump every.json *
3 dump some.json Root/Player; Ball
4 dump spaces.json Main Camera ;  Player/Camera
5 dump trailing.json Extra;
6 dump star.json Root; *; Other
)",
                                    &error))
      << error;

  struct Call {
    std::string file;
    std::vector<std::string> nodes;
  };
  std::vector<Call> calls;
  InputScript::Hooks hooks;
  hooks.dump = [&](const std::string& file,
                   const std::vector<std::string>& nodes) {
    calls.push_back({file, nodes});
  };
  InputManager input;
  script.Apply(6, input, nullptr, hooks);

  ASSERT_EQ(calls.size(), 6u);
  EXPECT_EQ(calls[0].file, "out.json");
  EXPECT_TRUE(calls[0].nodes.empty());
  EXPECT_EQ(calls[1].file, "every.json");
  EXPECT_TRUE(calls[1].nodes.empty());  // `*` was normalized to all nodes
  EXPECT_EQ(calls[2].file, "some.json");
  EXPECT_EQ(calls[2].nodes, (std::vector<std::string>{"Root/Player", "Ball"}));
  EXPECT_EQ(calls[3].file, "spaces.json");
  EXPECT_EQ(calls[3].nodes,
            (std::vector<std::string>{"Main Camera", "Player/Camera"}));
  EXPECT_EQ(calls[4].file, "trailing.json");
  EXPECT_EQ(calls[4].nodes, (std::vector<std::string>{"Extra"}));
  EXPECT_EQ(calls[5].file, "star.json");
  EXPECT_TRUE(calls[5].nodes.empty());  // a `*` entry means every node
}

TEST(InputScriptTest, DumpNeedsAFileArgument) {
  InputScript script;
  std::string error;
  EXPECT_FALSE(script.LoadFromString("1 dump\n", &error));
  EXPECT_NE(error.find("dump needs a file"), std::string::npos) << error;
}

TEST_F(InputManagerTest, SynthesizesMappingForNewerXboxSeriesBleFirmware) {
  // Xbox Series S|X BLE fw 0x0509 on macOS (VID 0x045e, PID 0x0b13).
  const std::string fw0509 = InputManager::BuildGamepadMappingForGuid(
      "030000005e040000130b000009050000", "Mac OS X");
  ASSERT_FALSE(fw0509.empty());
  EXPECT_EQ(fw0509.find("030000005e040000130b000009050000,"), 0u);
  EXPECT_NE(fw0509.find("x:b3,y:b4"), std::string::npos);
  EXPECT_NE(fw0509.find("leftshoulder:b6"), std::string::npos);
  EXPECT_NE(fw0509.find("rightshoulder:b7"), std::string::npos);
  EXPECT_NE(fw0509.find("lefttrigger:a5"), std::string::npos);
  EXPECT_NE(fw0509.find("righttrigger:a4"), std::string::npos);
  EXPECT_NE(fw0509.find("platform:Mac OS X,"), std::string::npos);

  // Future firmware revision (0x09ff) matches via (VID, PID) ignoring fw bytes.
  const std::string future_fw = InputManager::BuildGamepadMappingForGuid(
      "030000005e040000130b0000ff090000", "Mac OS X");
  ASSERT_FALSE(future_fw.empty());
  EXPECT_EQ(future_fw.find("030000005e040000130b0000ff090000,"), 0u);

  // Unknown and malformed GUIDs safely return empty.
  EXPECT_TRUE(InputManager::BuildGamepadMappingForGuid(
                  "03000000dead0000beef000001000000", "Mac OS X")
                  .empty());
  EXPECT_TRUE(InputManager::BuildGamepadMappingForGuid("not-a-guid", "Mac OS X")
                  .empty());
}

TEST(InputScriptTest, DumpInputParsesWritesJsonAndEnforcesProjectRoot) {
  InputScript script;
  std::string error;
  EXPECT_FALSE(script.LoadFromString("2 dump_input\n", &error));
  EXPECT_NE(error.find("dump_input needs a file"), std::string::npos) << error;
  EXPECT_FALSE(script.LoadFromString("2 dump_input a.json b.json\n", &error));
  ASSERT_TRUE(
      script.LoadFromString("2 dump_input .mercury/tmp/input.json\n", &error))
      << error;

  std::vector<std::string> dump_files;
  InputScript::Hooks hooks;
  hooks.dump_input = [&](const std::string& file) {
    dump_files.push_back(file);
  };
  InputManager input;
  script.Apply(2, input, nullptr, hooks);
  ASSERT_EQ(dump_files, std::vector<std::string>{".mercury/tmp/input.json"});

  // Populate virtual gamepad, keyboard, mouse, and active InputActions.
  input.BeginFrameFreshPresses();
  input.InjectKeyEvent(GLFW_KEY_W, GLFW_PRESS);
  input.InjectMouseButtonEvent(GLFW_MOUSE_BUTTON_LEFT, GLFW_PRESS);
  input.SetVirtualGamepadButton(GLFW_GAMEPAD_BUTTON_A, true);
  input.SetVirtualGamepadButton(GLFW_GAMEPAD_BUTTON_RIGHT_BUMPER, true);
  input.SetVirtualGamepadAxis(GLFW_GAMEPAD_AXIS_LEFT_X, 0.75f);
  input.SetVirtualGamepadAxis(GLFW_GAMEPAD_AXIS_RIGHT_TRIGGER, 0.5f);

  InputActionAsset actions;
  ASSERT_TRUE(Mercury::test::CookAndLoadInputActions(actions, R"([minput]
format = 2

[[map]]
name = "Player"

[[action]]
name = "Player/Jump"
type = "button"
[action.props]
bindings = ["<Gamepad>/buttonSouth"]

[[action]]
name = "Player/Idle"
type = "button"
[action.props]
bindings = ["<Gamepad>/buttonNorth"]
)",
                                                     &error))
      << error;
  actions.EnableMap();
  actions.Update(input);

  const auto root = Mercury::test::MakeCookTempDir("mercury_dump_input");
  ASSERT_TRUE(InputScript::WriteInputDumpFile(root, ".mercury/tmp/input.json",
                                              input, &actions, 42, &error))
      << error;

  const auto out_path = root / ".mercury/tmp/input.json";
  ASSERT_TRUE(std::filesystem::exists(out_path));
  std::ifstream in(out_path);
  const nlohmann::json doc = nlohmann::json::parse(in);
  EXPECT_EQ(doc.at("frame"), 42);
  ASSERT_TRUE(doc.at("gamepads").is_array());
  ASSERT_EQ(doc.at("gamepads").size(), 1u);
  EXPECT_TRUE(doc.at("gamepads")[0].at("connected").get<bool>());
  EXPECT_TRUE(doc.at("gamepads")[0].at("buttons").at("a").get<bool>());
  EXPECT_TRUE(doc.at("gamepads")[0].at("buttons").at("rb").get<bool>());
  EXPECT_FALSE(doc.at("gamepads")[0].at("buttons").at("b").get<bool>());
  EXPECT_FLOAT_EQ(doc.at("gamepads")[0].at("axes").at("lx").get<float>(),
                  0.75f);
  EXPECT_FLOAT_EQ(doc.at("gamepads")[0].at("axes").at("rt").get<float>(), 0.5f);
  EXPECT_EQ(doc.at("active_actions"), nlohmann::json::array({"Player/Jump"}));
  EXPECT_EQ(doc.at("held_keys"), nlohmann::json::array({"w"}));
  EXPECT_EQ(doc.at("held_mouse"), nlohmann::json::array({"left"}));

  // Strict project-root path containment: reject .. escapes and outside paths.
  EXPECT_FALSE(InputScript::WriteInputDumpFile(root, "../escape.json", input,
                                               &actions, 42, &error));
  EXPECT_NE(error.find("escapes the project root"), std::string::npos) << error;

  const auto outside =
      std::filesystem::temp_directory_path() / "mercury_outside_escape.json";
  std::error_code ec;
  std::filesystem::remove(outside, ec);
  EXPECT_FALSE(InputScript::WriteInputDumpFile(root, outside.string(), input,
                                               &actions, 42, &error));
  EXPECT_NE(error.find("escapes the project root"), std::string::npos) << error;
  EXPECT_FALSE(std::filesystem::exists(outside));

  // Also reject a symlink inside the project pointing outside the root.
  const auto link_path = root / ".mercury/tmp/out_link";
  std::filesystem::create_directory_symlink(
      std::filesystem::temp_directory_path(), link_path, ec);
  if (!ec) {
    EXPECT_FALSE(InputScript::WriteInputDumpFile(
        root, ".mercury/tmp/out_link/escape.json", input, &actions, 42,
        &error));
    EXPECT_NE(error.find("escapes the project root"), std::string::npos)
        << error;
  }

  std::filesystem::remove_all(root, ec);
}

TEST(InputScriptTest, AssertGamepadValidatesPassesAndReportsMismatch) {
  InputScript script;
  std::string error;

  // Syntax validation rejects malformed assertions.
  EXPECT_FALSE(script.LoadFromString("1 assert_gamepad\n", &error));
  EXPECT_FALSE(
      script.LoadFromString("1 assert_gamepad button bogus pressed\n", &error));
  EXPECT_FALSE(
      script.LoadFromString("1 assert_gamepad button a maybe\n", &error));
  EXPECT_FALSE(
      script.LoadFromString("1 assert_gamepad axis bogus 0.5\n", &error));
  EXPECT_FALSE(
      script.LoadFromString("1 assert_gamepad axis lx > 0.5 0.1\n", &error));
  EXPECT_FALSE(
      script.LoadFromString("1 assert_gamepad axis lx 0.5 -0.1\n", &error));

  ASSERT_TRUE(script.LoadFromString(R"(
1 pad button a down
1 pad axis lx 0.75
1 pad axis rt 0.9
1 assert_gamepad button a pressed
1 assert_gamepad button b released
1 assert_gamepad axis lx 0.75
1 assert_gamepad axis lx == 0.76 0.02
1 assert_gamepad axis rt > 0.5
1 assert_gamepad axis rt >= 0.9
1 assert_gamepad axis ly < 0.1
2 assert_gamepad button b pressed
2 assert_gamepad axis lx < 0.0
)",
                                    &error))
      << error;

  struct Result {
    uint64_t frame = 0;
    bool passed = false;
    std::string diagnostic;
  };
  std::vector<Result> results;
  InputScript::Hooks hooks;
  hooks.assert_gamepad = [&](uint64_t frame,
                             const InputScript::GamepadAssertion&, bool passed,
                             const std::string& diagnostic) {
    results.push_back({frame, passed, diagnostic});
  };

  InputManager input;
  script.Apply(1, input, nullptr, hooks);
  ASSERT_EQ(results.size(), 7u);
  for (const auto& r : results) {
    EXPECT_TRUE(r.passed) << r.diagnostic;
  }
  EXPECT_FALSE(script.HasFailedAssertion());

  script.Apply(2, input, nullptr, hooks);
  ASSERT_EQ(results.size(), 9u);
  EXPECT_FALSE(results[7].passed);
  EXPECT_NE(results[7].diagnostic.find("button 'b'"), std::string::npos)
      << results[7].diagnostic;
  EXPECT_FALSE(results[8].passed);
  EXPECT_NE(results[8].diagnostic.find("axis 'lx'"), std::string::npos)
      << results[8].diagnostic;
  EXPECT_TRUE(script.HasFailedAssertion());
  EXPECT_EQ(script.FailedAssertions().size(), 2u);
}

TEST_F(InputManagerTest, HardwareCursorStandardCustomAndReset) {
  // All 10 standard cursor shapes map to distinct GLFW shapes and CSS names.
  EXPECT_EQ(InputManager::StandardCursorToGlfwShape(StandardCursor::Arrow),
            GLFW_ARROW_CURSOR);
  EXPECT_EQ(InputManager::StandardCursorToGlfwShape(StandardCursor::IBeam),
            GLFW_IBEAM_CURSOR);
  EXPECT_EQ(InputManager::StandardCursorToGlfwShape(StandardCursor::Crosshair),
            GLFW_CROSSHAIR_CURSOR);
  EXPECT_EQ(
      InputManager::StandardCursorToGlfwShape(StandardCursor::PointingHand),
      GLFW_POINTING_HAND_CURSOR);
  EXPECT_EQ(InputManager::StandardCursorToGlfwShape(StandardCursor::ResizeEW),
            GLFW_RESIZE_EW_CURSOR);
  EXPECT_EQ(InputManager::StandardCursorToGlfwShape(StandardCursor::ResizeNS),
            GLFW_RESIZE_NS_CURSOR);
  EXPECT_EQ(InputManager::StandardCursorToGlfwShape(StandardCursor::ResizeNWSE),
            GLFW_RESIZE_NWSE_CURSOR);
  EXPECT_EQ(InputManager::StandardCursorToGlfwShape(StandardCursor::ResizeNESW),
            GLFW_RESIZE_NESW_CURSOR);
  EXPECT_EQ(InputManager::StandardCursorToGlfwShape(StandardCursor::ResizeAll),
            GLFW_RESIZE_ALL_CURSOR);
  EXPECT_EQ(InputManager::StandardCursorToGlfwShape(StandardCursor::NotAllowed),
            GLFW_NOT_ALLOWED_CURSOR);

  EXPECT_STREQ(InputManager::StandardCursorCssName(StandardCursor::Arrow),
               "default");
  EXPECT_STREQ(InputManager::StandardCursorCssName(StandardCursor::IBeam),
               "text");
  EXPECT_STREQ(InputManager::StandardCursorCssName(StandardCursor::Crosshair),
               "crosshair");
  EXPECT_STREQ(
      InputManager::StandardCursorCssName(StandardCursor::PointingHand),
      "pointer");
  EXPECT_STREQ(InputManager::StandardCursorCssName(StandardCursor::ResizeEW),
               "ew-resize");
  EXPECT_STREQ(InputManager::StandardCursorCssName(StandardCursor::ResizeNS),
               "ns-resize");
  EXPECT_STREQ(InputManager::StandardCursorCssName(StandardCursor::ResizeNWSE),
               "nwse-resize");
  EXPECT_STREQ(InputManager::StandardCursorCssName(StandardCursor::ResizeNESW),
               "nesw-resize");
  EXPECT_STREQ(InputManager::StandardCursorCssName(StandardCursor::ResizeAll),
               "move");
  EXPECT_STREQ(InputManager::StandardCursorCssName(StandardCursor::NotAllowed),
               "not-allowed");

  InputManager input;
  std::vector<StandardCursor> observed;
  input.SetStandardCursorHook([&](StandardCursor c) { observed.push_back(c); });

  EXPECT_EQ(input.GetCurrentStandardCursor(), StandardCursor::Arrow);
  EXPECT_FALSE(input.HasCustomCursor());

  input.SetStandardCursor(StandardCursor::PointingHand);
  input.SetStandardCursor(StandardCursor::PointingHand);  // deduplicated
  EXPECT_EQ(input.GetCurrentStandardCursor(), StandardCursor::PointingHand);
  ASSERT_EQ(observed.size(), 1u);
  EXPECT_EQ(observed[0], StandardCursor::PointingHand);

  // Invalid custom cursor images are ignored safely.
  ImageData invalid_empty;
  input.SetCustomCursor(invalid_empty, 0, 0);
  EXPECT_FALSE(input.HasCustomCursor());

  ImageData invalid_small;
  invalid_small.width = 4;
  invalid_small.height = 4;
  invalid_small.pixels.resize(8, 255);
  input.SetCustomCursor(invalid_small, 0, 0);
  EXPECT_FALSE(input.HasCustomCursor());

  // Valid custom RGBA cursor marks custom active, and ResetCursor clears it.
  ImageData valid;
  valid.width = 2;
  valid.height = 2;
  valid.pixels.assign(2 * 2 * 4, 255);
  input.SetCustomCursor(valid, 1, 1);
  EXPECT_TRUE(input.HasCustomCursor());

  input.ResetCursor();
  EXPECT_FALSE(input.HasCustomCursor());
  EXPECT_EQ(input.GetCurrentStandardCursor(), StandardCursor::Arrow);
  ASSERT_EQ(observed.size(), 2u);
  EXPECT_EQ(observed[1], StandardCursor::Arrow);

  input.DestroyCursors();
}

namespace {

class HeadlessScriptApp : public Application {
 public:
  HeadlessScriptApp() : Application("TestScriptApp", 320, 240) {
    EnableHeadlessMode(true);
  }

 protected:
  bool OnLoad() override { return true; }
  void Render() override {}
};

struct ScopedEnvVar {
  std::string name;
  bool had_prev = false;
  std::string prev;
  ScopedEnvVar(std::string n, const std::string& val) : name(std::move(n)) {
    if (const char* p = std::getenv(name.c_str())) {
      had_prev = true;
      prev = p;
    }
#if defined(_WIN32)
    _putenv_s(name.c_str(), val.c_str());
#else
    setenv(name.c_str(), val.c_str(), 1);
#endif
  }
  ~ScopedEnvVar() {
#if defined(_WIN32)
    _putenv_s(name.c_str(), had_prev ? prev.c_str() : "");
#else
    if (had_prev) {
      setenv(name.c_str(), prev.c_str(), 1);
    } else {
      unsetenv(name.c_str());
    }
#endif
  }
};

}  // namespace

TEST(InputScriptTest, ApplicationHooksDumpInputAndReturnNonZeroOnAssertFail) {
  const auto root = Mercury::test::MakeCookTempDir("mercury_app_script");
  std::string error;
  const auto mproj_path = Mercury::test::WriteAndCookAsset(
      root, "Content/Maps/empty.mmap",
      "[mmap]\nformat = 2\n\n[[node]]\nname = \"Root\"\n", &error);
  ASSERT_FALSE(mproj_path.empty()) << error;
  auto project = Project::Load(root / "test.mproj", &error);
  ASSERT_TRUE(project) << error;

  // 1. Passing script: writes dump_input inside .mercury/tmp/, rejects escape,
  //    passes assert_gamepad, and returns exit code 0.
  const auto pass_script = root / ".mercury/tmp/pass.script";
  std::filesystem::create_directories(pass_script.parent_path());
  {
    std::ofstream out(pass_script);
    out << "0 pad button a down\n"
        << "0 pad axis lx 0.8\n"
        << "0 dump_input .mercury/tmp/app_input.json\n"
        << "0 dump_input ../app_escape.json\n"
        << "0 assert_gamepad button a pressed\n"
        << "0 assert_gamepad axis lx >= 0.75\n"
        << "1 quit\n";
  }
  {
    ScopedEnvVar env("MERCURY_INPUT_SCRIPT", pass_script.string());
    HeadlessScriptApp app;
    app.SetGameScene(
        std::make_unique<MapScene>(project, MapScene::Mode::kPlay));
    EXPECT_EQ(app.Run(), 0);
    EXPECT_EQ(app.GetExitCode(), 0);
  }
  const auto dump_path = root / ".mercury/tmp/app_input.json";
  ASSERT_TRUE(std::filesystem::exists(dump_path));
  EXPECT_FALSE(std::filesystem::exists(root.parent_path() / "app_escape.json"));
  {
    std::ifstream in(dump_path);
    const nlohmann::json doc = nlohmann::json::parse(in);
    EXPECT_TRUE(doc.at("gamepad").at("connected").get<bool>());
    EXPECT_TRUE(doc.at("gamepad").at("buttons").at("a").get<bool>());
    EXPECT_FLOAT_EQ(doc.at("gamepad").at("axes").at("lx").get<float>(), 0.8f);
  }

  // 2. Failing script: assert_gamepad mismatch causes non-zero exit code.
  const auto fail_script = root / ".mercury/tmp/fail.script";
  {
    std::ofstream out(fail_script);
    out << "0 pad button a down\n"
        << "0 assert_gamepad button b pressed\n"
        << "5 quit\n";
  }
  {
    ScopedEnvVar env("MERCURY_INPUT_SCRIPT", fail_script.string());
    HeadlessScriptApp app;
    app.SetGameScene(
        std::make_unique<MapScene>(project, MapScene::Mode::kPlay));
    EXPECT_NE(app.Run(), 0);
    EXPECT_NE(app.GetExitCode(), 0);
  }

  std::error_code ec;
  std::filesystem::remove_all(root, ec);
}

}  // namespace
}  // namespace Mercury
