// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

// Tests of the project authoring tool group
// (editor/rpc/tools/authoring_project.cc): manage_input_actions and
// manage_maps_and_settings, on a copy of examples/roll_a_ball.

#include <gtest/gtest.h>

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>

#include <nlohmann/json.hpp>

#include "input/input_actions.h"
#include "rpc/tool_registry.h"
#include "rpc_tools_fixture.h"
#include "project/map.h"
#include "project/project.h"

using namespace Mercury;
using Mercury::rpc::ToolRegistry;
using Mercury::rpc::ToolResult;
using Mercury::rpc::testing::RpcToolFixture;
using nlohmann::json;

namespace fs = std::filesystem;

namespace {

std::string ReadFile(const fs::path& file) {
  std::ifstream in(file, std::ios::binary);
  std::stringstream buffer;
  buffer << in.rdbuf();
  return buffer.str();
}

fs::path ProjectFile(const fs::path& root) {
  for (const auto& entry : fs::directory_iterator(root)) {
    if (entry.path().extension() == ".mproj") return entry.path();
  }
  return {};
}

json FindAction(const json& actions, const std::string& map,
                const std::string& name) {
  for (const auto& action : actions) {
    if (action["map"] == map && action["name"] == name) return action;
  }
  return json::object();
}

}  // namespace

TEST(RpcToolsAuthoringProjectTest, InputOpsRoundTrip) {
  RpcToolFixture fixture;
  const ToolResult written =
      fixture.CallTool("manage_input_actions",
                       {{"ops", json::array({
                                    json{{"op", "add_map"}, {"map", "Enemies"}},
                                    json{{"op", "add_action"},
                                         {"map", "Enemies"},
                                         {"name", "Patrol"},
                                         {"type", "value"},
                                         {"vector2", true}},
                                    json{{"op", "add_binding"},
                                         {"map", "Enemies"},
                                         {"name", "Patrol"},
                                         {"path", "<Gamepad>/leftStick"}},
                                    json{{"op", "add_composite"},
                                         {"map", "Enemies"},
                                         {"name", "Patrol"},
                                         {"up", {"<Keyboard>/w"}},
                                         {"down", {"<Keyboard>/s"}},
                                         {"left", {"<Keyboard>/a"}},
                                         {"right", {"<Keyboard>/d"}}},
                                })}});
  ASSERT_TRUE(written.ok) << written.result.dump(2);
  EXPECT_EQ(written.result["path"], "res://Content/Input/actions.minput");
  EXPECT_TRUE(written.result["header_written"].get<bool>());

  const ToolResult read = fixture.CallTool("manage_input_actions");
  ASSERT_TRUE(read.ok) << read.result.dump(2);
  EXPECT_NE(std::find(read.result["maps"].begin(), read.result["maps"].end(),
                      "Enemies"),
            read.result["maps"].end());
  const json action = FindAction(read.result["actions"], "Enemies", "Patrol");
  ASSERT_FALSE(action.empty()) << read.result.dump(2);
  EXPECT_EQ(action["type"], "value");
  EXPECT_EQ(action["vector2"], true);
  EXPECT_EQ(action["bindings"], json({"<Gamepad>/leftStick"}));
  ASSERT_EQ(action["composites"].size(), 1u);
  EXPECT_EQ(action["composites"][0]["up"], json({"<Keyboard>/w"}));
  EXPECT_EQ(action["composites"][0]["right"], json({"<Keyboard>/d"}));

  // And the same data is on disk, not just in the response.
  InputActionsDesc desc;
  std::string error;
  ASSERT_TRUE(ParseInputActions(
      ReadFile(fixture.Root() / "Content" / "Input" / "actions.minput"), &desc,
      &error))
      << error;
  ASSERT_EQ(desc.actions.size(), 3u);  // the two original actions + Patrol
  EXPECT_EQ(desc.actions.back().FullName(), "Enemies/Patrol");
  EXPECT_EQ(desc.actions.back().type, InputAction::Type::kValue);
  EXPECT_TRUE(desc.actions.back().vector2);
}

TEST(RpcToolsAuthoringProjectTest, FailedBatchLeavesFileByteIdentical) {
  RpcToolFixture fixture;
  const fs::path file = fixture.Root() / "Content" / "Input" / "actions.minput";
  const std::string before = ReadFile(file);
  const ToolResult result = fixture.CallTool(
      "manage_input_actions",
      {{"ops", json::array({json{{"op", "add_map"}, {"map", "RpcAtomic"}},
                            json{{"op", "add_action"},
                                 {"map", "Playr"},
                                 {"name", "Jump"},
                                 {"type", "button"}}})}});
  EXPECT_FALSE(result.ok);
  EXPECT_NE(result.result["error"].get<std::string>().find("unknown map"),
            std::string::npos)
      << result.result.dump(2);
  EXPECT_EQ(result.result["suggestion"], "Player");
  EXPECT_EQ(result.result["operation"], 1);
  EXPECT_EQ(ReadFile(file), before);
}

TEST(RpcToolsAuthoringProjectTest, HeaderRegeneratedWithClassName) {
  RpcToolFixture fixture;
  const ToolResult result =
      fixture.CallTool("manage_input_actions",
                       {{"ops", json::array({json{{"op", "add_action"},
                                                  {"map", "Player"},
                                                  {"name", "Rpc Header Test"},
                                                  {"type", "button"}}})}});
  ASSERT_TRUE(result.ok) << result.result.dump(2);
  EXPECT_TRUE(result.result["header_written"].get<bool>());
  EXPECT_TRUE(result.result["header_errors"].empty());

  const std::string header =
      ReadFile(fixture.Root() / "Source" / "Generated" / "game_input.h");
  EXPECT_NE(header.find("struct GameInput"), std::string::npos);
  EXPECT_NE(header.find("struct PlayerActions"), std::string::npos);
  EXPECT_NE(header.find("Mercury::InputAction* RpcHeaderTest;"),
            std::string::npos)
      << header;
  EXPECT_NE(
      header.find("static constexpr std::string_view kPlayerRpcHeaderTest = "
                  "\"Player/Rpc Header Test\";"),
      std::string::npos)
      << header;
}

TEST(RpcToolsAuthoringProjectTest, HeaderErrorsAreSurfacedAndHeaderUntouched) {
  RpcToolFixture fixture;
  const fs::path header =
      fixture.Root() / "Source" / "Generated" / "game_input.h";
  const std::string before = ReadFile(header);
  const ToolResult result =
      fixture.CallTool("manage_input_actions",
                       {{"ops", json::array({json{{"op", "add_action"},
                                                  {"map", "Player"},
                                                  {"name", "Fire 1"},
                                                  {"type", "button"}},
                                             json{{"op", "add_action"},
                                                  {"map", "Player"},
                                                  {"name", "fire-1"},
                                                  {"type", "button"}}})}});
  EXPECT_FALSE(result.ok);
  ASSERT_FALSE(result.result["header_errors"].empty()) << result.result.dump(2);
  EXPECT_NE(result.result["header_errors"][0].get<std::string>().find("Fire1"),
            std::string::npos);
  EXPECT_FALSE(result.result["header_written"].get<bool>());
  EXPECT_EQ(ReadFile(header), before);
}

TEST(RpcToolsAuthoringProjectTest, CreateFileFromTemplateWhenNoActionsPath) {
  RpcToolFixture fixture;
  auto project = fixture.Scene().GetProject();
  ASSERT_NE(project, nullptr);
  auto* input = project->GetDocument().Find("input");
  ASSERT_NE(input, nullptr);
  input->properties.Remove("actions");
  ASSERT_TRUE(project->Save());

  const ToolResult result =
      fixture.CallTool("manage_input_actions",
                       {{"ops", json::array({json{{"op", "create_file"}}})}});
  ASSERT_TRUE(result.ok) << result.result.dump(2);
  // The example already has input/actions.minput on disk (even though the
  // project no longer points at it), so create_file picks a free name.
  EXPECT_EQ(result.result["path"], "res://Content/Input/actions2.minput");
  EXPECT_TRUE(
      fs::exists(fixture.Root() / "Content" / "Input" / "actions2.minput"));
  EXPECT_EQ(project->GetInputActionsPath(),
            "res://Content/Input/actions2.minput");
  const ToolResult read = fixture.CallTool("manage_input_actions");
  ASSERT_TRUE(read.ok) << read.result.dump(2);
  EXPECT_NE(std::find(read.result["maps"].begin(), read.result["maps"].end(),
                      "Player"),
            read.result["maps"].end());
}

TEST(RpcToolsAuthoringProjectTest, CreateMap2dAnd3dParseAndRefuseExisting) {
  RpcToolFixture fixture;
  for (const char* kind : {"2d", "3d"}) {
    const std::string path = std::string("res://maps/rpc_") + kind + ".mmap";
    const ToolResult result = fixture.CallTool(
        "manage_maps_and_settings",
        {{"action", "create_map"}, {"path", path}, {"template", kind}});
    ASSERT_TRUE(result.ok) << kind << ": " << result.result.dump(2);
    EXPECT_EQ(result.result["template"], kind);
    EXPECT_FALSE(result.result["opened"].get<bool>());

    const fs::path file =
        fixture.Root() / "maps" / (std::string("rpc_") + kind + ".mmap");
    ASSERT_TRUE(fs::exists(file)) << file;
    Map map;
    std::string error;
    ASSERT_TRUE(map.Load(file, &error)) << error;
    ASSERT_NE(map.GetRoot(), nullptr);
    EXPECT_EQ(map.GetRoot()->name, std::string("rpc_") + kind);
    if (std::string(kind) == "3d") {
      EXPECT_NE(map.FindNode("Sun"), nullptr);
      EXPECT_NE(map.FindNode("Ground"), nullptr);
    } else {
      EXPECT_NE(map.FindNode("Camera"), nullptr);
    }

    const ToolResult again = fixture.CallTool(
        "manage_maps_and_settings",
        {{"action", "create_map"}, {"path", path}, {"template", kind}});
    EXPECT_FALSE(again.ok);
    EXPECT_NE(again.result["error"].get<std::string>().find("already exists"),
              std::string::npos);
  }
}

TEST(RpcToolsAuthoringProjectTest, OpenMapRefusesDirtyMapWithoutDiscard) {
  RpcToolFixture fixture;
  fixture.Scene().MarkChanged();
  ASSERT_TRUE(fixture.Scene().IsDirty());
  const ToolResult refused = fixture.CallTool(
      "manage_maps_and_settings",
      {{"action", "open_map"}, {"path", "res://Content/Maps/main.mmap"}});
  EXPECT_FALSE(refused.ok);
  EXPECT_NE(refused.result["error"].get<std::string>().find(
                "unsaved changes; call save_map first"),
            std::string::npos)
      << refused.result.dump(2);
  EXPECT_EQ(refused.result["suggestion"],
            "call save_map first or pass \"discard\": true");
  EXPECT_TRUE(fixture.Scene().IsDirty());

  const ToolResult discarded = fixture.CallTool(
      "manage_maps_and_settings", {{"action", "open_map"},
                                   {"path", "res://Content/Maps/main.mmap"},
                                   {"discard", true}});
  ASSERT_TRUE(discarded.ok) << discarded.result.dump(2);
  EXPECT_TRUE(discarded.result["discarded"].get<bool>());
  EXPECT_FALSE(fixture.Scene().IsDirty());
}

TEST(RpcToolsAuthoringProjectTest, SetMainMapPersists) {
  RpcToolFixture fixture;
  const std::string path = "res://maps/rpc_main.mmap";
  ASSERT_TRUE(
      fixture
          .CallTool(
              "manage_maps_and_settings",
              {{"action", "create_map"}, {"path", path}, {"template", "2d"}})
          .ok);
  const ToolResult result = fixture.CallTool(
      "manage_maps_and_settings", {{"action", "set_main_map"}, {"path", path}});
  ASSERT_TRUE(result.ok) << result.result.dump(2);
  EXPECT_EQ(result.result["path"], path);
  EXPECT_EQ(fixture.Scene().GetProject()->GetMainMap(), path);

  auto reloaded = Project::Load(ProjectFile(fixture.Root()));
  ASSERT_NE(reloaded, nullptr);
  EXPECT_EQ(reloaded->GetMainMap(), path);
}

TEST(RpcToolsAuthoringProjectTest, UpdateSettingsPersistsWithValidation) {
  RpcToolFixture fixture;
  const ToolResult result =
      fixture.CallTool("manage_maps_and_settings",
                       {{"action", "update_settings"},
                        {"settings",
                         {{"name", "RPC Renamed"},
                          {"render",
                           {{"anti_aliasing", "fxaa"},
                            {"fsr", true},
                            {"fsr_quality", "high"},
                            {"scale", 0.8},
                            {"fsr_sharpness", 0.4}}},
                          {"input_actions", "res://input/actions.minput"}}}});
  ASSERT_TRUE(result.ok) << result.result.dump(2);
  EXPECT_EQ(result.result["settings_written"].size(), 7u);
  // Read back from the saved .mproj.
  const json& stored = result.result["stored"];
  EXPECT_EQ(stored["name"], "RPC Renamed");
  EXPECT_EQ(stored["render.anti_aliasing"], "fxaa");
  EXPECT_EQ(stored["render.fsr"], true);
  EXPECT_NEAR(stored["render.scale"].get<double>(), 0.8, 1e-6);
  EXPECT_EQ(stored["input_actions"], "res://input/actions.minput");

  auto reloaded = Project::Load(ProjectFile(fixture.Root()));
  ASSERT_NE(reloaded, nullptr);
  EXPECT_EQ(reloaded->GetName(), "RPC Renamed");
  EXPECT_EQ(reloaded->GetRenderAntiAliasing(), "fxaa");
  EXPECT_TRUE(reloaded->GetRenderFsr());
  EXPECT_EQ(reloaded->GetRenderFsrQuality(), "high");
  EXPECT_FLOAT_EQ(reloaded->GetRenderScale(), 0.8f);
  EXPECT_FLOAT_EQ(reloaded->GetRenderFsrSharpness(), 0.4f);
  EXPECT_EQ(reloaded->GetInputActionsPath(), "res://input/actions.minput");

  const ToolResult unknown =
      fixture.CallTool("manage_maps_and_settings",
                       {{"action", "update_settings"},
                        {"settings", {{"render.antialias", "fxaa"}}}});
  EXPECT_FALSE(unknown.ok);
  EXPECT_EQ(unknown.result["suggestion"], "render.anti_aliasing");
  EXPECT_NE(unknown.result["error"].get<std::string>().find("unknown setting"),
            std::string::npos);

  const ToolResult physics = fixture.CallTool(
      "manage_maps_and_settings", {{"action", "update_settings"},
                                   {"settings",
                                    {{"physics.gravity", {0.0, -3.0, 0.0}},
                                     {"physics.tick_rate", 30},
                                     {"physics.queries_hit_triggers", false},
                                     {"layers.names", {"Default", "Water"}},
                                     {"tags.names", {"Enemy"}},
                                     {"build.target", "custom_roll_a_ball"}}}});
  ASSERT_TRUE(physics.ok) << physics.result.dump(2);

  auto physics_reloaded = Project::Load(ProjectFile(fixture.Root()));
  ASSERT_NE(physics_reloaded, nullptr);
  EXPECT_EQ(physics_reloaded->GetGravity(), glm::vec3(0.0f, -3.0f, 0.0f));
  EXPECT_EQ(physics_reloaded->GetTickRate(), 30);
  EXPECT_FALSE(physics_reloaded->GetQueriesHitTriggers());
  EXPECT_EQ(physics_reloaded->LayerName(1), "Water");
  EXPECT_NE(std::find(physics_reloaded->GetTags().begin(),
                      physics_reloaded->GetTags().end(), "Enemy"),
            physics_reloaded->GetTags().end());
  EXPECT_EQ(physics_reloaded->GetBuildTarget(), "custom_roll_a_ball");

  const ToolResult bad = fixture.CallTool(
      "manage_maps_and_settings",
      {{"action", "update_settings"},
       {"settings", {{"layers.names", std::vector<std::string>(33, "x")}}}});
  EXPECT_FALSE(bad.ok);
  EXPECT_NE(bad.result["error"].get<std::string>().find("at most 32"),
            std::string::npos);
}

TEST(RpcToolsAuthoringProjectTest, ToolsAreWriteGatedAndRegistered) {
  for (const char* name :
       {"manage_input_actions", "manage_maps_and_settings"}) {
    const rpc::ToolEntry* entry = ToolRegistry::Instance().Find(name);
    ASSERT_NE(entry, nullptr) << name;
    EXPECT_EQ(entry->mode, rpc::ToolMode::kWrite) << name;
    EXPECT_FALSE(entry->IsAsync()) << name;
  }
  RpcToolFixture fixture;
  const ToolResult denied =
      fixture.CallTool("manage_input_actions", json::object(), false);
  EXPECT_FALSE(denied.ok);

  const ToolResult overflow_rate =
      fixture.CallTool("manage_maps_and_settings",
                       {{"action", "update_settings"},
                        {"settings", {{"physics.tick_rate", 4294967297ULL}}}});
  EXPECT_FALSE(overflow_rate.ok) << overflow_rate.result.dump();
}
