// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

// Tests of the editor's script pieces: Create Script, new projects and the
// Console's clickable script positions. Links the editor library, so it is a
// separate executable.
#include <gtest/gtest.h>

#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <thread>

#include "cmake_build.h"
#include "console.h"
#include "debugger/debugger.h"
#include "editor_scene.h"
#include "os/filesystem.h"
#include "os/process.h"
#include "project/project.h"
#include "project_scaffold.h"
#include "templates.h"
#include "test_paths.h"
#include "version.h"

using namespace Mercury;
namespace fs = std::filesystem;

namespace {
fs::path WorkDir(const char* name) {
  const fs::path dir = Mercury::test::CacheDir() / name;
  std::error_code ec;
  fs::remove_all(dir, ec);
  fs::create_directories(dir, ec);
  return dir;
}
std::string Read(const fs::path& path) {
  std::ifstream in(path, std::ios::binary);
  std::stringstream text;
  text << in.rdbuf();
  return text.str();
}

std::string Relative(const fs::path& root, const fs::path& file) {
  return fs::relative(file, root).generic_string();
}

// Points XDG_CONFIG_HOME at a test directory and restores the environment
// and the PDebug sink afterwards, even when an assertion fails early.
// setenv/unsetenv do not exist on Windows; the tests that use the guard
// skip there.
#if !defined(_WIN32)
struct ConfigHomeGuard {
  explicit ConfigHomeGuard(const fs::path& config_dir) : dir(config_dir) {
    const char* previous = std::getenv("XDG_CONFIG_HOME");
    previous_value = previous ? previous : "";
    had_previous = previous != nullptr;
    setenv("XDG_CONFIG_HOME", dir.c_str(), 1);
  }
  ~ConfigHomeGuard() {
    PDebug::SetSink(nullptr);
    if (had_previous) {
      setenv("XDG_CONFIG_HOME", previous_value.c_str(), 1);
    } else {
      unsetenv("XDG_CONFIG_HOME");
    }
  }
  const fs::path dir;
  std::string previous_value;
  bool had_previous = false;
};
#endif  // !_WIN32
}  // namespace

TEST(EditorTemplates, NewProjectHasSrcAndGeneratedBuildFiles) {
  const fs::path parent = WorkDir("editor_new_project");
  std::string error;
  const fs::path mproj =
      Templates::CreateProject(parent, "My Game", false, &error);
  ASSERT_FALSE(mproj.empty()) << error;
  const fs::path root = mproj.parent_path();
  EXPECT_FALSE(fs::exists(root / "scripts"));
  EXPECT_TRUE(fs::is_directory(root / "Source"));
  EXPECT_TRUE(fs::is_directory(root / "Extensions"));
  EXPECT_TRUE(fs::is_directory(root / "Content" / "Maps"));
  EXPECT_TRUE(fs::is_directory(root / "Content" / "Materials"));
  EXPECT_TRUE(fs::is_regular_file(root / "Content" / "Maps" / "main.mmap"));
  EXPECT_TRUE(
      fs::is_regular_file(root / "Content" / "Materials" / "default.masset"));

  // Every project gets an editor-managed CMakeLists under .mercury/cmake/ and
  // LSP files in the root, keeping the project root free of CMake files.
  EXPECT_FALSE(fs::exists(root / "CMakeLists.txt"));
  EXPECT_FALSE(fs::exists(root / "CMakePresets.json"));
  EXPECT_FALSE(fs::exists(root / "CMakeUserPresets.json"));
  const std::string cmake =
      Read(root / ".mercury" / "cmake" / "CMakeLists.txt");
  EXPECT_NE(cmake.find("mercury_add_game(my_game"), std::string::npos) << cmake;
  const std::string clangd = Read(root / ".clangd");
  EXPECT_NE(clangd.find("CompilationDatabase: .mercury/build/debug"),
            std::string::npos)
      << clangd;

  const std::string ignores = Read(root / ".gitignore");
  EXPECT_NE(ignores.find(".mercury/"), std::string::npos);
  EXPECT_NE(ignores.find(".clangd"), std::string::npos);
  EXPECT_NE(ignores.find("compile_commands.json"), std::string::npos);
  EXPECT_EQ(ignores.find(".mcp.json"), std::string::npos);
  EXPECT_EQ(ignores.find("CMakeUserPresets.json"), std::string::npos);
}

TEST(EditorTemplates, CreateScriptWritesACppBehaviourClass) {
  const fs::path parent = WorkDir("editor_create_script");
  std::string error;
  const fs::path mproj = Templates::CreateProject(parent, "Demo", true, &error);
  ASSERT_FALSE(mproj.empty()) << error;
  const fs::path root = mproj.parent_path();

  const fs::path script = Templates::CreateScript(root, "PlayerMover", &error);
  ASSERT_FALSE(script.empty()) << error;
  EXPECT_EQ(script.filename(), "player_mover.cc");
  const std::string text = Read(script);
  EXPECT_NE(text.find("MERCURY_SCRIPT(PlayerMover);"), std::string::npos);

  // A second script with the same name is refused, and a bad name too.
  EXPECT_TRUE(Templates::CreateScript(root, "PlayerMover", &error).empty());
  EXPECT_TRUE(Templates::CreateScript(root, "not valid", &error).empty());
  EXPECT_NE(error.find("C++ class name"), std::string::npos);
}

TEST(EditorConsole, ScriptPositionsAreClickable) {
  EXPECT_EQ(Console::FindScriptFile("Source/ball.cc:42:5: error: boom"),
            std::optional<std::string>("Source/ball.cc"));
  EXPECT_EQ(Console::FindScriptFile("Extensions/sub/tool.h(12,3): error: bad"),
            std::optional<std::string>("Extensions/sub/tool.h"));
  EXPECT_EQ(Console::FindScriptFile("src/ball.cc:42:5: error: boom"),
            std::optional<std::string>("src/ball.cc"));
  EXPECT_EQ(Console::FindScriptFile("system/sub/tool.h(12,3): error: bad"),
            std::optional<std::string>("system/sub/tool.h"));
  EXPECT_EQ(Console::FindScriptFile("saved src/ folder"), std::nullopt);
  EXPECT_EQ(Console::FindScriptFile("src/ball.cc is fine"), std::nullopt);
}

TEST(EditorViewportNavigation, MovesIn2DAnd3DWithArrowsAndWasdqe) {
  EditorScene scene;
  scene.SetView2D(true);
  const glm::vec3 t0 = scene.GetCameraTarget();

  // 2D arrow-key panning works without holding mouse buttons.
  scene.UpdateViewportNavigation({0.0f, 0.0f}, false, false, false,
                                 EditorScene::kNavRight | EditorScene::kNavUp,
                                 false, 0.5f);
  const glm::vec3 t_arrow = scene.GetCameraTarget();
  EXPECT_GT(t_arrow.x, t0.x);
  EXPECT_GT(t_arrow.y, t0.y);
  EXPECT_FLOAT_EQ(t_arrow.z, t0.z);

  // Holding Shift increases 2D navigation speed.
  scene.UpdateViewportNavigation({0.0f, 0.0f}, false, false, false,
                                 EditorScene::kNavRight, false, 0.2f);
  const float dx_normal = scene.GetCameraTarget().x - t_arrow.x;
  const glm::vec3 t_mid = scene.GetCameraTarget();
  scene.UpdateViewportNavigation({0.0f, 0.0f}, false, false, false,
                                 EditorScene::kNavRight, true, 0.2f);
  const float dx_shift = scene.GetCameraTarget().x - t_mid.x;
  EXPECT_NEAR(dx_shift, dx_normal * 2.5f, 1e-3f);

  // 2D RMB + WASD pans in addition to arrow keys.
  const glm::vec3 t_rmb0 = scene.GetCameraTarget();
  scene.UpdateViewportNavigation({0.0f, 0.0f}, false, true, false,
                                 EditorScene::kFlyA | EditorScene::kFlyS, false,
                                 0.5f);
  EXPECT_LT(scene.GetCameraTarget().x, t_rmb0.x);
  EXPECT_LT(scene.GetCameraTarget().y, t_rmb0.y);

  // 3D arrow keys move forward/right along the view even without RMB.
  scene.SetView2D(false);
  const glm::vec3 t3_0 = scene.GetCameraTarget();
  scene.UpdateViewportNavigation({0.0f, 0.0f}, false, false, false,
                                 EditorScene::kNavUp, false, 0.5f);
  const glm::vec3 d_fwd = scene.GetCameraTarget() - t3_0;
  EXPECT_GT(glm::length(d_fwd), 1.0f);
  EXPECT_LT(d_fwd.z, 0.0f);  // Default 3D yaw looks toward -Z

  // 3D RMB + WASDQE vertical E/Q movement and Shift 3x multiplier.
  const glm::vec3 t3_e0 = scene.GetCameraTarget();
  scene.UpdateViewportNavigation({0.0f, 0.0f}, false, true, false,
                                 EditorScene::kFlyE, false, 0.25f);
  const float dy_normal = scene.GetCameraTarget().y - t3_e0.y;
  EXPECT_GT(dy_normal, 1.0f);

  const glm::vec3 t3_e1 = scene.GetCameraTarget();
  scene.UpdateViewportNavigation({0.0f, 0.0f}, false, true, false,
                                 EditorScene::kFlyE, true, 0.25f);
  const float dy_shift = scene.GetCameraTarget().y - t3_e1.y;
  EXPECT_NEAR(dy_shift, dy_normal * 3.0f, 1e-3f);
}

TEST(EditorTemplates, ScriptKindsWriteTheRightFilesAndContent) {
  const fs::path parent = WorkDir("editor_script_kinds");
  std::string error;
  const fs::path mproj =
      Templates::CreateProject(parent, "Script Kinds", false, &error);
  ASSERT_FALSE(mproj.empty()) << error;
  const fs::path root = mproj.parent_path();

  auto check = [&](Templates::ScriptKind kind, const char* name,
                   const char* expected_header_text,
                   const char* expected_source_text) {
    const Templates::ScriptPaths paths =
        Templates::GetScriptPaths(root, kind, name);
    const fs::path source = Templates::CreateScript(root, name, kind, &error);
    if (source.empty()) {
      ADD_FAILURE() << error;
      return paths;
    }
    EXPECT_EQ(source, paths.source);
    EXPECT_TRUE(fs::is_regular_file(paths.source));
    EXPECT_FALSE(paths.header.empty());
    EXPECT_TRUE(fs::is_regular_file(paths.header));
    EXPECT_EQ(Relative(root, paths.header),
              std::string(kind == Templates::ScriptKind::kCppEditorSystem
                              ? "Extensions/"
                              : "Source/") +
                  Templates::ToSnakeCase(name) + ".h");
    EXPECT_NE(Read(paths.header).find(expected_header_text), std::string::npos)
        << Read(paths.header);
    EXPECT_NE(Read(paths.source).find(expected_source_text), std::string::npos)
        << Read(paths.source);
    return paths;
  };

  const Templates::ScriptPaths behaviour =
      check(Templates::ScriptKind::kCppBehaviour, "PlayerController",
            "class PlayerController : public Mercury::Behaviour",
            "MERCURY_SCRIPT(PlayerController);");
  EXPECT_NE(Read(behaviour.header).find("#pragma once"), std::string::npos);
  EXPECT_NE(Read(behaviour.header).find("<scripting/behaviour.h>"),
            std::string::npos);
  EXPECT_NE(Read(behaviour.header).find("void OnFrame(double dt) override;"),
            std::string::npos);
  EXPECT_NE(Read(behaviour.header).find("Reflect"), std::string::npos);
  EXPECT_NE(Read(behaviour.source).find("OnStart()"), std::string::npos);

  const Templates::ScriptPaths system =
      check(Templates::ScriptKind::kCppSystem, "NetworkSystem",
            "class NetworkSystem : public Mercury::System",
            "MERCURY_SYSTEM(NetworkSystem);");
  EXPECT_NE(Read(system.header).find("kPostPhysics"), std::string::npos);
  EXPECT_NE(Read(system.source).find("OnTick"), std::string::npos);

  const Templates::ScriptPaths editor =
      check(Templates::ScriptKind::kCppEditorSystem, "MyTool",
            "public Mercury::EditorUI::EditorExtension",
            "MERCURY_EDITOR_EXTENSION(MyTool);");
  EXPECT_NE(Read(editor.source).find("AddMenuItem"), std::string::npos);
}

TEST(EditorTemplates, CppScriptsNeverOverwrite) {
  const fs::path parent = WorkDir("editor_script_no_overwrite");
  std::string error;
  const fs::path mproj =
      Templates::CreateProject(parent, "No Overwrite", false, &error);
  ASSERT_FALSE(mproj.empty()) << error;
  const fs::path root = mproj.parent_path();

  const Templates::ScriptPaths paths = Templates::GetScriptPaths(
      root, Templates::ScriptKind::kCppBehaviour, "PlayerController");
  ASSERT_FALSE(Templates::CreateScript(root, "PlayerController",
                                       Templates::ScriptKind::kCppBehaviour,
                                       &error)
                   .empty())
      << error;
  const std::string header_before = Read(paths.header);

  EXPECT_TRUE(Templates::CreateScript(root, "PlayerController",
                                      Templates::ScriptKind::kCppBehaviour,
                                      &error)
                  .empty());
  EXPECT_NE(error.find("already exists"), std::string::npos) << error;
  EXPECT_EQ(Read(paths.header), header_before);

  // A file that exists on its own (header only) blocks creation and leaves no
  // .cc behind.
  const Templates::ScriptPaths taken = Templates::GetScriptPaths(
      root, Templates::ScriptKind::kCppSystem, "Taken");
  fs::create_directories(taken.header.parent_path());
  std::ofstream(taken.header) << "// mine\n";
  EXPECT_TRUE(Templates::CreateScript(root, "Taken",
                                      Templates::ScriptKind::kCppSystem, &error)
                  .empty());
  EXPECT_FALSE(fs::exists(taken.source));
  EXPECT_EQ(Read(taken.header), "// mine\n");
}

TEST(EditorTemplates, CppScriptNamesAreValidated) {
  const fs::path parent = WorkDir("editor_script_identifiers");
  std::string error;
  const fs::path mproj =
      Templates::CreateProject(parent, "Identifiers", false, &error);
  ASSERT_FALSE(mproj.empty()) << error;
  const fs::path root = mproj.parent_path();

  const std::string too_long(65, 'A');
  std::vector<std::string> names = {
      "1Bad", "bad name", "bad-name",  "",        "class",
      "and",  "System",   "Behaviour", "_hidden", "has__two"};
  names.push_back(too_long);
  for (const std::string& name : names) {
    error.clear();
    EXPECT_TRUE(Templates::CreateScript(
                    root, name, Templates::ScriptKind::kCppSystem, &error)
                    .empty())
        << name;
    EXPECT_NE(error.find("C++ class name"), std::string::npos) << error;
  }
  EXPECT_TRUE(fs::is_empty(root / "Source"));
}

TEST(EditorTemplates, RefusesSymlinkedContentFolders) {
#if defined(_WIN32)
  GTEST_SKIP() << "the test uses symlinks";
#else
  const fs::path parent = WorkDir("editor_script_symlink");
  std::string error;
  const fs::path mproj =
      Templates::CreateProject(parent, "Symlink", false, &error);
  ASSERT_FALSE(mproj.empty()) << error;
  const fs::path root = mproj.parent_path();
  const fs::path outside = WorkDir("editor_script_symlink_outside");

  fs::remove_all(root / "Source");
  fs::create_symlink(outside, root / "Source");
  error.clear();
  EXPECT_TRUE(Templates::CreateScript(root, "PlayerController",
                                      Templates::ScriptKind::kCppBehaviour,
                                      &error)
                  .empty());
  EXPECT_NE(error.find("symlink"), std::string::npos) << error;
  EXPECT_TRUE(fs::is_empty(outside));

  fs::remove_all(root / "Extensions");
  fs::create_symlink(outside, root / "Extensions");
  error.clear();
  EXPECT_TRUE(Templates::CreateScript(root, "MyTool",
                                      Templates::ScriptKind::kCppEditorSystem,
                                      &error)
                  .empty());
  EXPECT_NE(error.find("symlink"), std::string::npos) << error;
  EXPECT_TRUE(fs::is_empty(outside));
#endif
}

TEST(EditorSettings, OpenScriptAfterCreateRoundTrips) {
#if defined(_WIN32)
  GTEST_SKIP() << "the test changes XDG_CONFIG_HOME";
#else
  const fs::path dir = WorkDir("editor_settings_roundtrip");
  const char* previous = std::getenv("XDG_CONFIG_HOME");
  const std::string previous_value = previous ? previous : "";
  const bool had_previous = previous != nullptr;
  setenv("XDG_CONFIG_HOME", dir.c_str(), 1);

  {
    EditorSettings saved;
    saved.open_script_after_create = false;
    saved.new_script_kind = Templates::ScriptKind::kCppSystem;
    saved.Save();
    EditorSettings loaded;
    loaded.Load();
    EXPECT_FALSE(loaded.open_script_after_create);
    EXPECT_EQ(loaded.new_script_kind, Templates::ScriptKind::kCppSystem);
  }

  if (had_previous) {
    setenv("XDG_CONFIG_HOME", previous_value.c_str(), 1);
  } else {
    unsetenv("XDG_CONFIG_HOME");
  }
#endif
}

// A config that does not parse (a corrupted file, or one written by an old
// editor) is not fatal: exactly one warning is logged and the defaults
// apply. There is no migration; the next Save rewrites the file.
TEST(EditorSettings, UnparsableConfigIsNotFatal) {
#if defined(_WIN32)
  GTEST_SKIP() << "the test changes XDG_CONFIG_HOME";
#else
  const ConfigHomeGuard config(WorkDir("editor_settings_unparsable"));

  int warnings = 0;
  PDebug::SetSink([&warnings](PDebug::Level level, const std::string&) {
    if (level == PDebug::Level::kWarn) warnings++;
  });

  fs::create_directories(EditorSettings::ConfigDir());
  std::ofstream(EditorSettings::ConfigDir() / "editor.cfg")
      << "[editor\nexternal_editor = \"oops\n";
  EditorSettings loaded;
  loaded.Load();
  // The defaults survived the broken file.
  EXPECT_TRUE(loaded.open_script_after_create);
  EXPECT_EQ(loaded.new_script_kind, Templates::ScriptKind::kCppBehaviour);
  EXPECT_EQ(loaded.pack_size_mb, 256);
  // One warning, not a flood and not a crash.
  EXPECT_EQ(warnings, 1);

  // No migration: the next Save rewrites the file so it reads back.
  warnings = 0;
  loaded.Save();
  EditorSettings reloaded;
  reloaded.Load();
  EXPECT_EQ(warnings, 0);
  EXPECT_EQ(reloaded.new_script_kind, Templates::ScriptKind::kCppBehaviour);
  EXPECT_EQ(reloaded.pack_size_mb, 256);
#endif
}

// The saved config records the schema and the editor that wrote it: the
// document's first section becomes the header, which carries format = 2 and
// editor_version.
TEST(EditorSettings, SaveWritesFormat2) {
#if defined(_WIN32)
  GTEST_SKIP() << "the test changes XDG_CONFIG_HOME";
#else
  const ConfigHomeGuard config(WorkDir("editor_settings_format"));

  EditorSettings saved;
  saved.pack_size_mb = 512;
  saved.console_text_scale = 150;
  saved.SetProjectTrusted(fs::path("/games/pong"), true);
  saved.AddRecentProject(fs::path("/games/pong/pong.mproj"));
  saved.Save();

  const std::string text = Read(EditorSettings::ConfigDir() / "editor.cfg");
  EXPECT_NE(text.find("format = 2\n"), std::string::npos) << text;
  EXPECT_NE(text.find("editor_version = \"" MERCURY_VERSION_STRING "\"\n"),
            std::string::npos)
      << text;

  // Everything reads back, and saving the same settings again is stable.
  EditorSettings loaded;
  loaded.Load();
  EXPECT_EQ(loaded.pack_size_mb, 512);
  EXPECT_EQ(loaded.console_text_scale, 150);
  EXPECT_TRUE(loaded.IsProjectTrusted(fs::path("/games/pong")));
  ASSERT_EQ(loaded.recent_projects.size(), 1u);
  EXPECT_EQ(loaded.recent_projects.front(), "/games/pong/pong.mproj");
  loaded.Save();
  EXPECT_EQ(Read(EditorSettings::ConfigDir() / "editor.cfg"), text);
#endif
}

TEST(EditorSettings, ConsoleTextScaleClampsOutOfRangeValues) {
#if defined(_WIN32)
  GTEST_SKIP() << "the test changes XDG_CONFIG_HOME";
#else
  const ConfigHomeGuard config(WorkDir("editor_settings_console_scale_clamp"));

  fs::create_directories(EditorSettings::ConfigDir());
  {
    std::ofstream(EditorSettings::ConfigDir() / "editor.cfg")
        << "[editor]\nformat = 2\n[editor.props]\nconsole_text_scale = 10\n";
    EditorSettings loaded;
    loaded.Load();
    EXPECT_EQ(loaded.console_text_scale, EditorSettings::kMinConsoleTextScale);
  }
  {
    std::ofstream(EditorSettings::ConfigDir() / "editor.cfg")
        << "[editor]\nformat = 2\n[editor.props]\nconsole_text_scale = 999\n";
    EditorSettings loaded;
    loaded.Load();
    EXPECT_EQ(loaded.console_text_scale, EditorSettings::kMaxConsoleTextScale);
  }
#endif
}

namespace {

bool RunProcess(const std::vector<std::string>& args, const fs::path& cwd,
                std::string* output) {
  os::Process process;
  std::string error;
  if (!process.Start(args, cwd, &error)) {
    *output += error;
    return false;
  }
  const auto deadline =
      std::chrono::steady_clock::now() + std::chrono::minutes(5);
  while (process.IsRunning()) {
    for (std::string& line : process.TakeOutput()) {
      *output += line + "\n";
    }
    if (std::chrono::steady_clock::now() > deadline) {
      process.Kill();
      *output += "timed out\n";
      return false;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  }
  for (std::string& line : process.TakeOutput()) {
    *output += line + "\n";
  }
  return process.GetExitCode().value_or(-1) == 0;
}

}  // namespace

// The generated C++ templates must compile with the same SDK the editor uses:
// include paths, macros and the editor-system module boundary.
TEST(EditorTemplates, GeneratedCppTemplatesCompileAgainstTheDevSdk) {
  const os::EngineSdkPaths sdk = os::EngineSdkDir();
  if (!sdk.development || !fs::exists(sdk.cmake_dir / "MercuryConfig.cmake")) {
    GTEST_SKIP()
        << "no development SDK package; run the engine configure first";
  }
  const fs::path root = WorkDir("editor_template_compile");
  auto project =
      Project::Create(root / "template_compile.mproj", "Template Compile");
  ASSERT_TRUE(project);
  project->SetBuildTarget("template_compile");
  ASSERT_TRUE(project->Save());
  EditorUI::ScaffoldProject(*project);

  std::string error;
  for (const auto& [kind, name] :
       {std::pair{Templates::ScriptKind::kCppBehaviour, "PlayerController"},
        std::pair{Templates::ScriptKind::kCppSystem, "NetworkSystem"},
        std::pair{Templates::ScriptKind::kCppEditorSystem, "MyTool"}}) {
    ASSERT_FALSE(Templates::CreateScript(root, name, kind, &error).empty())
        << error;
  }

  std::string build_error;
  const fs::path cmake_dir =
      EditorUI::EnsureProjectCmakeLists(*project, &build_error);
  ASSERT_FALSE(cmake_dir.empty()) << build_error;
  const fs::path build_dir =
      os::EnsureProjectBuildDir(root, "debug", &build_error);
  ASSERT_FALSE(build_dir.empty()) << build_error;
  std::string log;
  ASSERT_TRUE(RunProcess(
      cmake_build::ConfigureArguments(cmake_dir, build_dir, sdk.cmake_dir),
      root, &log))
      << log;
  ASSERT_TRUE(RunProcess(
      cmake_build::BuildArguments(build_dir, "template_compile"), root, &log))
      << log;
  ASSERT_TRUE(RunProcess(
      cmake_build::BuildArguments(build_dir, project->GetBuildSystemsTarget()),
      root, &log))
      << log;
  EXPECT_TRUE(fs::is_regular_file(
      cmake_build::ProjectExecutable(build_dir, "template_compile")));
  EXPECT_TRUE(fs::is_regular_file(root / ".mercury" / "systems" /
                                  "template_compile_systems.dylib") ||
              fs::is_regular_file(root / ".mercury" / "systems" /
                                  "template_compile_systems.so"));
}

TEST(EditorSceneScripts, CppCreationSetsTargetAndRemembersSettings) {
#if defined(_WIN32)
  GTEST_SKIP() << "the test changes XDG_CONFIG_HOME";
#else
  const fs::path config = WorkDir("editor_scene_script_settings");
  const char* previous = std::getenv("XDG_CONFIG_HOME");
  const std::string previous_value = previous ? previous : "";
  const bool had_previous = previous != nullptr;
  setenv("XDG_CONFIG_HOME", config.c_str(), 1);

  {
    EditorScene scene;
    const fs::path parent = WorkDir("editor_scene_scripts");
    std::string error;
    const fs::path mproj =
        Templates::CreateProject(parent, "Scene Scripts", false, &error);
    ASSERT_FALSE(mproj.empty()) << error;
    ASSERT_TRUE(scene.OpenProject(mproj));
    auto project = scene.GetProject();
    ASSERT_TRUE(project);
    EXPECT_TRUE(project->GetBuildTarget().empty());

    // open_after_create = false: nothing is handed to the external editor.
    ASSERT_TRUE(scene.CreateScript(Templates::ScriptKind::kCppSystem,
                                   "NetworkSystem", false));
    EXPECT_EQ(project->GetBuildTarget(), "scene_scripts");
    EXPECT_TRUE(fs::is_regular_file(project->GetRoot() / "Source" /
                                    "network_system.h"));
    EXPECT_TRUE(fs::is_regular_file(project->GetRoot() / "Source" /
                                    "network_system.cc"));
    EXPECT_EQ(scene.Settings().new_script_kind,
              Templates::ScriptKind::kCppSystem);
    EXPECT_FALSE(scene.Settings().open_script_after_create);
    // The project is not trusted, so creating C++ files must not run CMake.
    EXPECT_FALSE(fs::exists(project->GetRoot() / ".mercury" / "build" /
                            "debug" / "CMakeCache.txt"));

    EditorSettings reloaded;
    reloaded.Load();
    EXPECT_EQ(reloaded.new_script_kind, Templates::ScriptKind::kCppSystem);
    EXPECT_FALSE(reloaded.open_script_after_create);

    scene.CloseProject();
  }

  if (had_previous) {
    setenv("XDG_CONFIG_HOME", previous_value.c_str(), 1);
  } else {
    unsetenv("XDG_CONFIG_HOME");
  }
#endif
}

TEST(EditorSceneScripts, TrustedProjectReconfiguresInTheBackground) {
#if defined(_WIN32)
  GTEST_SKIP() << "the test changes XDG_CONFIG_HOME";
#else
  const os::EngineSdkPaths sdk = os::EngineSdkDir();
  if (!sdk.development || !fs::exists(sdk.cmake_dir / "MercuryConfig.cmake")) {
    GTEST_SKIP() << "no development SDK package";
  }
  const fs::path config = WorkDir("editor_scene_reconfigure_settings");
  const char* previous = std::getenv("XDG_CONFIG_HOME");
  const std::string previous_value = previous ? previous : "";
  const bool had_previous = previous != nullptr;
  setenv("XDG_CONFIG_HOME", config.c_str(), 1);

  {
    const fs::path parent = WorkDir("editor_scene_reconfigure");
    std::string error;
    const fs::path mproj =
        Templates::CreateProject(parent, "Reconfigure", false, &error);
    ASSERT_FALSE(mproj.empty()) << error;
    const fs::path root = mproj.parent_path();
    {
      EditorSettings settings;
      settings.SetProjectTrusted(root, true);
      settings.Save();
    }

    EditorScene scene;
    ASSERT_TRUE(scene.OpenProject(mproj));
    ASSERT_TRUE(scene.CreateScript(Templates::ScriptKind::kCppBehaviour,
                                   "PlayerController", false));

    const fs::path cache =
        root / ".mercury" / "build" / "debug" / "CMakeCache.txt";
    const auto deadline =
        std::chrono::steady_clock::now() + std::chrono::seconds(60);
    while (!fs::exists(cache) && std::chrono::steady_clock::now() < deadline) {
      scene.OnFrame(0.0);
      std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    ASSERT_TRUE(fs::exists(cache))
        << "the trusted project was not configured in the background";
    // The LSP link appears only after the configure this editor ran finishes.
    const fs::path link = root / "compile_commands.json";
    while (!fs::exists(link) && std::chrono::steady_clock::now() < deadline) {
      scene.OnFrame(0.0);
      std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    EXPECT_TRUE(fs::exists(link))
        << "the compile database was not linked after the configure";
    scene.CloseProject();
  }

  if (had_previous) {
    setenv("XDG_CONFIG_HOME", previous_value.c_str(), 1);
  } else {
    unsetenv("XDG_CONFIG_HOME");
  }
#endif
}

// Regression for #509: CreatePreset places new objects at the origin (0, 0, 0)
// regardless of where the editor camera is looking.
TEST(EditorSceneFixes, CreatePresetSpawnsAtOrigin) {
  const fs::path parent = WorkDir("editor_preset_origin");
  std::string error;
  const fs::path mproj =
      Templates::CreateProject(parent, "OriginTest", true, &error);
  ASSERT_FALSE(mproj.empty()) << error;

  EditorScene scene;
  ASSERT_TRUE(scene.OpenProject(mproj));
  EditorScene::ViewState vs = scene.GetViewState();
  vs.target = glm::vec3(12.34f, 56.78f, -9.12f);
  vs.yaw = 45.0f;
  vs.pitch = 30.0f;
  scene.SetViewState(vs);
  MapNode* cube = scene.CreatePreset(nullptr, EditorScene::Preset::kCube);
  ASSERT_NE(cube, nullptr);
  const ComponentData* tr = cube->FindComponent("Transform");
  ASSERT_NE(tr, nullptr);
  const mtext::Variant* pos = tr->properties.Get("position");
  if (pos) {
    const glm::vec3* v = pos->Get<glm::vec3>();
    ASSERT_NE(v, nullptr);
    EXPECT_EQ(*v, glm::vec3(0.0f));
  }
  scene.CloseProject();
}

// Regression for #543: EditorScene::OpenMap expands prefab instances using
// PrefabCache instead of leaving them as empty nodes.
TEST(EditorSceneFixes, OpenMapExpandsPrefabInstances) {
  const fs::path parent = WorkDir("editor_open_map_prefab");
  std::string error;
  const fs::path mproj =
      Templates::CreateProject(parent, "PrefabOpenTest", true, &error);
  ASSERT_FALSE(mproj.empty()) << error;
  const fs::path root = mproj.parent_path();

  fs::create_directories(root / "Content" / "Prefabs");
  std::ofstream(root / "Content" / "Prefabs" / "box.mprefab") << R"([mmap]
format = 2

[[node]]
name = "BoxRoot"

[[component]]
node = "."
type = "MeshRenderer"
)";
  std::ofstream(root / "Content" / "Maps" / "with_prefab.mmap") << R"([mmap]
format = 2

[[node]]
name = "Root"

[[node]]
name = "BoxInstance"
parent = "."
instance = "res://Content/Prefabs/box.mprefab"
)";

  EditorScene scene;
  ASSERT_TRUE(scene.OpenProject(mproj));
  ASSERT_TRUE(scene.OpenMap("res://Content/Maps/with_prefab.mmap"));
  const MapNode* inst = scene.GetMap().FindNode("BoxInstance");
  ASSERT_NE(inst, nullptr);
  EXPECT_NE(inst->FindComponent("MeshRenderer"), nullptr);
  scene.CloseProject();
}

// Regression for #589: ListProjectFiles must skip Builds/target/cmake-build*
// and never throw on dangling symlinks.
TEST(EditorSceneFixes, ListProjectFilesSkipsBuildDirsAndDanglingSymlinks) {
  const fs::path parent = WorkDir("editor_list_files_safety");
  std::string error;
  const fs::path mproj =
      Templates::CreateProject(parent, "ListSafety", false, &error);
  ASSERT_FALSE(mproj.empty()) << error;
  const fs::path root = mproj.parent_path();

  fs::create_directories(root / "Builds" / "mac");
  std::ofstream(root / "Builds" / "mac" / "packed.mmap") << "[mmap]\n";
  fs::create_directories(root / "target");
  std::ofstream(root / "target" / "ignored.mmap") << "[mmap]\n";
  fs::create_directories(root / "cmake-build-debug");
  std::ofstream(root / "cmake-build-debug" / "ignored.mmap") << "[mmap]\n";
#if !defined(_WIN32)
  std::error_code ec;
  fs::create_symlink(root / "does_not_exist.mmap",
                     root / "Content" / "Maps" / "dangling.mmap", ec);
#endif

  EditorScene scene;
  ASSERT_TRUE(scene.OpenProject(mproj));
  const std::vector<std::string> maps = scene.ListProjectFiles({".mmap"});
  EXPECT_NE(std::find(maps.begin(), maps.end(), "res://Content/Maps/main.mmap"),
            maps.end());
  for (const std::string& path : maps) {
    EXPECT_EQ(path.find("Builds/"), std::string::npos) << path;
    EXPECT_EQ(path.find("target/"), std::string::npos) << path;
    EXPECT_EQ(path.find("cmake-build-debug/"), std::string::npos) << path;
    EXPECT_EQ(path.find("dangling.mmap"), std::string::npos) << path;
  }
  scene.CloseProject();
}
