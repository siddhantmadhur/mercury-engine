// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

// Checks every C++ example project as a whole: cooks its assets via
// mercury-cook, dumps its script schema cleanly, and verifies every cooked map
// only uses components, properties, and resources that exist.
#include <gtest/gtest.h>

#include <filesystem>
#include <fstream>
#include <iostream>
#include <set>
#include <sstream>
#include <string>
#include <vector>

#include "os/filesystem.h"
#include "os/process.h"
#include "project/map.h"
#include "project/project.h"
#include "scripting/type_registry.h"
#include "test_cook_helper.h"
#include "test_paths.h"

using namespace Mercury;
namespace fs = std::filesystem;

namespace {

const std::set<std::string> kLegacyProperties = {"Rigidbody.allowed_dofs"};

void CollectResources(const mtext::Variant& value,
                      std::vector<std::string>& out) {
  if (const auto* resource = value.Get<mtext::Resource>())
    out.push_back(resource->path);
  if (const auto* array = value.Get<mtext::Array>()) {
    for (const auto& element : *array) CollectResources(element, out);
  }
}

// Extracts script names (`[[script]]\nname = "..."`) from a dumped
// `scripts.mschema` file so we can verify every map's script components match
// the compiled example binary.
std::set<std::string> ExtractSchemaScripts(const fs::path& schema_path) {
  std::set<std::string> scripts;
  std::ifstream in(schema_path);
  std::string line;
  bool in_script = false;
  while (std::getline(in, line)) {
    if (line == "[[script]]") {
      in_script = true;
      continue;
    }
    if (!line.empty() && line[0] == '[') {
      in_script = false;
      continue;
    }
    if (in_script && line.starts_with("name = \"") && line.back() == '"') {
      scripts.insert(line.substr(8, line.size() - 9));
    }
  }
  return scripts;
}

fs::path ExampleExecutable(const std::string& name) {
#if defined(_WIN32)
  return os::ExecutableDir() / (name + ".exe");
#else
  return os::ExecutableDir() / name;
#endif
}

class ExampleProjectTest : public ::testing::TestWithParam<std::string> {
 protected:
  void TearDown() override { TypeRegistry::Instance().ClearSchemaScripts(); }
};

TEST_P(ExampleProjectTest, BuildsLoadsAndMapsMatchTheScripts) {
  const std::string name = GetParam();
  const fs::path source = fs::path(MERCURY_SOURCE_DIR) / "examples" / name;
  ASSERT_TRUE(fs::is_directory(source)) << source;

  const fs::path exe = ExampleExecutable(name);
  ASSERT_TRUE(fs::exists(exe)) << "missing example executable: " << exe;

  std::string error;
  ASSERT_TRUE(Mercury::test::CookProject(source, &error)) << error;

  const fs::path mproj = source / (name + ".mproj");
  auto project = Project::Load(mproj, &error);
  ASSERT_TRUE(project) << error;
  EXPECT_FALSE(project->GetMainMap().empty()) << "no main_map";

  const fs::path work = Mercury::test::CacheDir() / "example_projects" / name;
  std::error_code ec;
  fs::remove_all(work, ec);
  fs::create_directories(work, ec);
  const fs::path schema_path = work / "scripts.mschema";

  auto run_exe = [&](const std::vector<std::string>& args) {
    os::Process proc;
    std::string start_err;
    if (!proc.Start(args, source, &start_err)) {
      ADD_FAILURE() << start_err;
      return -1;
    }
    while (proc.IsRunning()) {
      std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    for (const auto& line : proc.TakeOutput()) {
      if (proc.GetExitCode().value_or(1) != 0) std::cerr << line << "\n";
    }
    return proc.GetExitCode().value_or(-1);
  };

  ASSERT_EQ(run_exe({exe.string(), mproj.string(), "--dump-schema",
                     schema_path.string()}),
            0);
  ASSERT_TRUE(fs::is_regular_file(schema_path));

  RegisterBuiltinTypes();
  const std::set<std::string> schema_scripts =
      ExtractSchemaScripts(schema_path);
  EXPECT_FALSE(schema_scripts.empty()) << name << " dumped no scripts";

  const auto& registry = TypeRegistry::Instance();
  int scripts_seen = 0;
  int maps_seen = 0;
  const fs::path maps_dir = source / std::string(project->GetLayout().maps_dir);
  for (const auto& entry : fs::recursive_directory_iterator(maps_dir)) {
    if (entry.path().extension() != ".mmap") continue;
    maps_seen++;
    const std::string map_name =
        fs::relative(entry.path(), source).generic_string();
    Map map;
    ASSERT_TRUE(map.Load(entry.path(), &error)) << map_name << ": " << error;
    map.Visit([&](const MapNode& node) {
      for (const auto& component : node.components) {
        const std::string where =
            map_name + ": " + node.GetPath() + "/" + component.type;
        const ComponentInfo* info = registry.FindComponent(component.type);
        if (info) {
          for (const auto& property : component.properties) {
            if (info->FindField(property.key)) continue;
            if (kLegacyProperties.count(component.type + "." + property.key))
              continue;
            ADD_FAILURE() << where << ": unknown property \"" << property.key
                          << "\"";
          }
        } else if (schema_scripts.count(component.type)) {
          scripts_seen++;
        } else {
          ADD_FAILURE() << where << ": unknown component";
        }
        for (const auto& property : component.properties) {
          std::vector<std::string> resources;
          CollectResources(property.value, resources);
          for (const auto& resource : resources) {
            if (!fs::exists(source /
                            resource.substr(std::string("res://").size()))) {
              ADD_FAILURE()
                  << where << "." << property.key << ": missing " << resource;
            }
          }
        }
      }
    });
  }
  EXPECT_GT(maps_seen, 0);
  EXPECT_GT(scripts_seen, 0) << name << " uses no script";
}

INSTANTIATE_TEST_SUITE_P(Examples, ExampleProjectTest,
                         ::testing::Values("cpp_hello", "pong", "roll_a_ball",
                                           "monkey_ball", "breakout",
                                           "space_invaders"));

#if defined(MERCURY_CLI_PATH)
TEST(ExampleProjectsCliTest, MercuryTestRunsPongMTestAndWritesJUnit) {
  const fs::path pong_dir = fs::path(MERCURY_SOURCE_DIR) / "examples" / "pong";
  const fs::path pong_exe = ExampleExecutable("pong");
  ASSERT_TRUE(fs::exists(pong_exe)) << "missing pong executable: " << pong_exe;
  ASSERT_TRUE(fs::exists(MERCURY_CLI_PATH))
      << "missing mercury CLI: " << MERCURY_CLI_PATH;

  const fs::path junit_path =
      Mercury::test::CacheDir() / "example_projects" / "pong_junit.xml";
  std::error_code ec;
  fs::remove(junit_path, ec);

  os::Process proc;
  std::string start_err;
  const std::vector<std::string> args = {
      MERCURY_CLI_PATH,  "test",    pong_dir.string(),   "--executable",
      pong_exe.string(), "--junit", junit_path.string(),
  };
  const std::vector<std::string> env = {"MERCURY_DISABLE_SENTRY=1"};
  ASSERT_TRUE(proc.Start(args, pong_dir, &start_err, env)) << start_err;
  while (proc.IsRunning()) {
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
  }
  std::string output;
  for (const auto& line : proc.TakeOutput()) output += line + "\n";
  EXPECT_EQ(proc.GetExitCode().value_or(-1), 0) << output;
  EXPECT_TRUE(fs::is_regular_file(junit_path)) << output;
}
#endif

}  // namespace
