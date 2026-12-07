// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#include <gtest/gtest.h>

#include <filesystem>
#include <fstream>
#include <nlohmann/json.hpp>
#include <string>
#include <vector>

#include "animation/animator_controller.h"
#include "os/filesystem.h"
#include "project/map.h"
#include "rpc/tool_registry.h"
#include "rpc_tools_fixture.h"
#include "scene/scene.h"
#include "scripting/type_registry.h"

namespace Mercury::rpc::testing {
namespace {

namespace fs = std::filesystem;
using nlohmann::json;

class FakePreviewRenderHost : public RenderHost {
 public:
  bool RenderUIPreviewPixelsNow(const UI::UIDrawData& /*draw_data*/, int width,
                                int height, glm::vec4 /*background*/,
                                std::vector<uint8_t>* rgba,
                                std::string* /*why*/) override {
    ui_renders++;
    rgba->assign(static_cast<size_t>(width) * height * 4, 200);
    return true;
  }

  bool RenderPreviewSceneNow(GameScene& /*preview_scene*/,
                             const RenderCamera& /*camera*/, int width,
                             int height, std::vector<uint8_t>* rgba,
                             std::string* /*why*/) override {
    asset_renders++;
    rgba->assign(static_cast<size_t>(width) * height * 4, 180);
    return true;
  }

  int ui_renders = 0;
  int asset_renders = 0;
};

TEST(RpcToolsM5Test, WireEventCallbackAddReplaceClearAndValidate) {
  RpcToolFixture fx;
  {
    ComponentInfo trigger_info;
    trigger_info.name = "M5TestTrigger";
    trigger_info.category = "Scripts";
    trigger_info.is_script = true;
    FieldInfo ev;
    ev.name = "entered";
    ev.type = FieldType::kEvent;
    ev.default_value = mtext::Array{};
    trigger_info.fields.push_back(std::move(ev));
    TypeRegistry::Instance().RegisterComponent(std::move(trigger_info));

    ComponentInfo health_info;
    health_info.name = "M5TestHealth";
    health_info.category = "Scripts";
    health_info.is_script = true;
    health_info.methods.push_back(MethodDesc{"TakeDamage", "float"});
    TypeRegistry::Instance().RegisterComponent(std::move(health_info));
  }

  auto create_res =
      fx.CallTool("apply_scene_operations",
                  {{"operations",
                    {{{"op", "create"},
                      {"name", "GoalZone"},
                      {"components", {{{"type", "M5TestTrigger"}}}}},
                     {{"op", "create"},
                      {"name", "Door"},
                      {"components", {{{"type", "M5TestHealth"}}}}}}}});
  ASSERT_TRUE(create_res.ok) << create_res.result.dump();

  // Wire GoalZone.M5TestTrigger.entered -> Door.GameObject.SetActive(false).
  auto wired = fx.CallTool("wire_event_callback",
                           {{"source_node", {{"path", "GoalZone"}}},
                            {"source_component", "M5TestTrigger"},
                            {"event_field", "entered"},
                            {"target_node", {{"path", "Door"}}},
                            {"target_component", "GameObject"},
                            {"method", "SetActive"},
                            {"argument", false}});
  ASSERT_TRUE(wired.ok) << wired.result.dump();
  ASSERT_EQ(wired.result["callbacks"].size(), 1u);
  EXPECT_EQ(wired.result["callbacks"][0]["component"], "GameObject");
  EXPECT_EQ(wired.result["callbacks"][0]["method"], "SetActive");
  EXPECT_EQ(wired.result["callbacks"][0]["argument"], false);

  // Add second callback targeting M5TestHealth.TakeDamage(15.5).
  auto wired2 = fx.CallTool("wire_event_callback",
                            {{"source_node", {{"path", "GoalZone"}}},
                             {"source_component", "M5TestTrigger"},
                             {"event_field", "entered"},
                             {"target_node", {{"path", "Door"}}},
                             {"target_component", "M5TestHealth"},
                             {"method", "TakeDamage"},
                             {"argument", 15.5}});
  ASSERT_TRUE(wired2.ok) << wired2.result.dump();
  ASSERT_EQ(wired2.result["callbacks"].size(), 2u);

  // Wrong argument type must be rejected.
  auto bad_arg = fx.CallTool("wire_event_callback",
                             {{"source_node", {{"path", "GoalZone"}}},
                              {"source_component", "M5TestTrigger"},
                              {"event_field", "entered"},
                              {"target_node", {{"path", "Door"}}},
                              {"target_component", "GameObject"},
                              {"method", "SetActive"},
                              {"argument", "not-a-bool"}});
  EXPECT_FALSE(bad_arg.ok);

  // Unknown method must be rejected with suggestion.
  auto bad_method = fx.CallTool("wire_event_callback",
                                {{"source_node", {{"path", "GoalZone"}}},
                                 {"source_component", "M5TestTrigger"},
                                 {"event_field", "entered"},
                                 {"target_node", {{"path", "Door"}}},
                                 {"target_component", "GameObject"},
                                 {"method", "SetActiv"},
                                 {"argument", true}});
  EXPECT_FALSE(bad_method.ok);
  EXPECT_EQ(bad_method.result["suggestion"], "SetActive");

  // Clear removes all callbacks.
  auto cleared = fx.CallTool("wire_event_callback",
                             {{"source_node", {{"path", "GoalZone"}}},
                              {"source_component", "M5TestTrigger"},
                              {"event_field", "entered"},
                              {"action", "clear"}});
  ASSERT_TRUE(cleared.ok) << cleared.result.dump();
  EXPECT_TRUE(cleared.result["callbacks"].empty());
}

TEST(RpcToolsM5Test, CreatePrefabFromNodeAndFromSpec) {
  RpcToolFixture fx;
  // 1. Create a node subtree and extract it to a .mprefab replacing it in
  // scene.
  auto created = fx.CallTool(
      "apply_scene_operations",
      {{"operations",
        {{{"op", "create"},
          {"id", "crate"},
          {"name", "Crate"},
          {"components",
           {{{"type", "MeshRenderer"}, {"props", {{"mesh", "cube"}}}}}}},
         {{"op", "create"},
          {"parent", {{"alias", "crate"}}},
          {"name", "Lid"}}}}});
  ASSERT_TRUE(created.ok) << created.result.dump();

  auto res = fx.CallTool("create_prefab_from_node",
                         {{"path", "res://prefabs/crate.mprefab"},
                          {"node", {{"path", "Crate"}}},
                          {"replace_with_instance", true}});
  ASSERT_TRUE(res.ok) << res.result.dump();
  EXPECT_EQ(res.result["node_count"], 2);
  EXPECT_TRUE(res.result["replaced_in_scene"].get<bool>());

  // Saved file must start with [mprefab] and reload cleanly.
  const fs::path abs_prefab =
      fx.Scene().GetProject()->Resolve("res://prefabs/crate.mprefab");
  auto text = os::ReadText(abs_prefab);
  ASSERT_TRUE(text.has_value());
  EXPECT_NE(text->find("[mprefab]"), std::string::npos);

  Map reloaded;
  std::string err;
  ASSERT_TRUE(reloaded.Load(abs_prefab, &err)) << err;
  EXPECT_EQ(reloaded.NodeCount(), 2u);

  // 2. Create a prefab directly from a declarative spec (no scene node needed).
  auto spec_res = fx.CallTool(
      "create_prefab_from_node",
      {{"path", "res://prefabs/block.mprefab"},
       {"spec",
        {{"name", "Block"},
         {"tag", "Block"},
         {"components",
          {{{"type", "MeshRenderer"}, {"props", {{"mesh", "cube"}}}}}},
         {"children", {{{"name", "Highlight"}}}}}}});
  ASSERT_TRUE(spec_res.ok) << spec_res.result.dump();
  EXPECT_EQ(spec_res.result["node_count"], 2);
  EXPECT_FALSE(spec_res.result["replaced_in_scene"].get<bool>());

  Map reloaded_spec;
  ASSERT_TRUE(reloaded_spec.Load(
      fx.Scene().GetProject()->Resolve("res://prefabs/block.mprefab"), &err))
      << err;
  EXPECT_EQ(reloaded_spec.GetRoot()->name, "Block");
  EXPECT_EQ(reloaded_spec.GetRoot()->tag, "Block");
  EXPECT_EQ(reloaded_spec.NodeCount(), 2u);
}

TEST(RpcToolsM5Test, PreviewUiDocumentComputesYogaBoundsAndRendersPng) {
  RpcToolFixture fx;
  FakePreviewRenderHost host;
  fx.Scene().SetRenderHost(&host);

  const fs::path ui_path =
      fx.Scene().GetProject()->Resolve("res://ui/hud.uxml");
  fs::create_directories(ui_path.parent_path());
  ASSERT_TRUE(os::WriteFileAtomic(ui_path,
                                  R"(<UXML xmlns="Mercury.UI">
  <VisualElement name="root-panel" style="width: 400px; height: 200px; flex-direction: column;">
    <Label name="title" text="Score: 100" style="width: 200px; height: 40px;" />
  </VisualElement>
</UXML>)"));

  auto res = fx.CallTool(
      "preview_ui_document",
      {{"path", "res://ui/hud.uxml"}, {"width", 640}, {"height", 360}});
  ASSERT_TRUE(res.ok) << res.result.dump();
  EXPECT_TRUE(res.result["rendered"].get<bool>());
  EXPECT_EQ(host.ui_renders, 1);
  ASSERT_EQ(res.images.size(), 1u);
  EXPECT_GT(res.images[0].data.size(), 8u);
  ASSERT_TRUE(res.result["named_elements"].contains("root-panel"));
  ASSERT_TRUE(res.result["named_elements"].contains("title"));
  EXPECT_NEAR(res.result["named_elements"]["root-panel"]["width"].get<double>(),
              400.0, 1.0);
  EXPECT_NEAR(res.result["named_elements"]["title"]["height"].get<double>(),
              40.0, 1.0);
}

TEST(RpcToolsM5Test, InspectOrEditAnimatorRoundTripsAndValidates) {
  RpcToolFixture fx;
  auto res =
      fx.CallTool("inspect_or_edit_animator",
                  {{"path", "res://anims/hero.manim"},
                   {"create", true},
                   {"ops",
                    {{{"op", "set_model"},
                      {"model", "res://models/hero.glb"},
                      {"loop_clips", {"Idle", "Run"}}},
                     {{"op", "set_parameter"},
                      {"name", "Speed"},
                      {"type", "float"},
                      {"default", 0.0}},
                     {{"op", "set_state"},
                      {"name", "Idle"},
                      {"clip", "Idle"},
                      {"default", true}},
                     {{"op", "set_state"}, {"name", "Run"}, {"clip", "Run"}},
                     {{"op", "add_transition"},
                      {"from", "Idle"},
                      {"to", "Run"},
                      {"duration", 0.2},
                      {"conditions", {{"Speed", "greater", 0.1}}}}}}});
  ASSERT_TRUE(res.ok) << res.result.dump();
  EXPECT_TRUE(res.result["saved"].get<bool>());
  EXPECT_EQ(res.result["model"], "res://models/hero.glb");
  EXPECT_FALSE(res.result["loop_all"].get<bool>());
  EXPECT_EQ(res.result["parameters"].size(), 1u);
  EXPECT_EQ(res.result["layers"][0]["states"].size(), 2u);
  EXPECT_EQ(res.result["layers"][0]["transitions"].size(), 1u);
  EXPECT_TRUE(res.result["warnings"].empty()) << res.result["warnings"].dump();

  // Re-inspect without ops reads back cleanly.
  auto inspected = fx.CallTool("inspect_or_edit_animator",
                               {{"path", "res://anims/hero.manim"}});
  ASSERT_TRUE(inspected.ok) << inspected.result.dump();
  EXPECT_EQ(
      inspected.result["layers"][0]["transitions"][0]["conditions"][0]["mode"],
      "greater");

  // Invalid condition operator in raw .manim triggers warning (#572).
  std::string err;
  std::vector<std::string> warnings;
  auto parsed = AnimatorController::FromString(
      R"([manimator]
format = 2
[[parameter]]
name = "Speed"
type = "float"
[[layer]]
name = "Base"
[[state]]
layer = "Base"
name = "Idle"
[state.props]
clip = "Idle"
[[state]]
layer = "Base"
name = "Run"
[state.props]
clip = "Run"
[[transition]]
layer = "Base"
from = "Idle"
to = "Run"
[transition.props]
conditions = [["Speed", ">", 0.5], ["Speed"]]
)",
      &err, &warnings);
  ASSERT_NE(parsed, nullptr) << err;
  EXPECT_GE(warnings.size(), 2u);
}

TEST(RpcToolsM5Test, RenderAssetPreviewRendersMaterialAndPrefab) {
  RpcToolFixture fx;
  FakePreviewRenderHost host;
  fx.Scene().SetRenderHost(&host);

  auto mat_res = fx.CallTool(
      "create_or_update_asset",
      {{"path", "res://assets/gold.masset"},
       {"type", "Material"},
       {"fields", {{"color", {1.0, 0.85, 0.2, 1.0}}, {"metallic", 0.9}}}});
  ASSERT_TRUE(mat_res.ok) << mat_res.result.dump();

  auto preview = fx.CallTool("render_asset_preview",
                             {{"res_path", "res://assets/gold.masset"},
                              {"width", 256},
                              {"height", 256},
                              {"shape", "sphere"}});
  ASSERT_TRUE(preview.ok) << preview.result.dump();
  EXPECT_EQ(preview.result["kind"], "Material");
  EXPECT_TRUE(preview.result["rendered"].get<bool>());
  EXPECT_EQ(host.asset_renders, 1);
  ASSERT_EQ(preview.images.size(), 1u);
}

}  // namespace
}  // namespace Mercury::rpc::testing
