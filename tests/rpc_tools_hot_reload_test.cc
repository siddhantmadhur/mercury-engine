// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#include "rpc_tools_fixture.h"

namespace Mercury::rpc::testing {

TEST(RpcToolsHotReloadTest, ToolsRegisteredWithExpectedModes) {
  const auto& reg = ToolRegistry::Instance();

  const ToolEntry* status = reg.Find("hot_reload_status");
  ASSERT_NE(status, nullptr);
  EXPECT_EQ(status->mode, ToolMode::kRead);

  for (const char* name :
       {"hot_reload_asset", "hot_reload_script", "live_get_property",
        "live_set_property", "live_set_material", "live_overrides"}) {
    const ToolEntry* entry = reg.Find(name);
    ASSERT_NE(entry, nullptr) << "missing RPC tool " << name;
    EXPECT_EQ(entry->mode, ToolMode::kExec) << name;
  }
}

TEST(RpcToolsHotReloadTest, StatusWorksReadOnlyWhenIdle) {
  RpcToolFixture fixture;
  ToolResult r =
      fixture.CallTool("hot_reload_status", {}, /*allow_edits=*/false);
  ASSERT_TRUE(r.ok) << r.result.dump();
  EXPECT_FALSE(r.result.value("running", true));
}

TEST(RpcToolsHotReloadTest, ExecToolsRefuseReadOnlyAndNoPlaySession) {
  RpcToolFixture fixture;

  // Read-only mode blocks Exec tools.
  ToolResult ro = fixture.CallTool("hot_reload_asset", {{"path", "*"}},
                                   /*allow_edits=*/false);
  EXPECT_FALSE(ro.ok);

  // With edits allowed but no Play session running, tools return clear errors.
  ToolResult asset_err =
      fixture.CallTool("hot_reload_asset", {{"path", "*"}}, true);
  EXPECT_FALSE(asset_err.ok);

  ToolResult set_err = fixture.CallTool("live_set_property",
                                        {{"node", "Player"},
                                         {"component", "Transform"},
                                         {"field", "position"},
                                         {"value", {1, 2, 3}}},
                                        true);
  EXPECT_FALSE(set_err.ok);

  ToolResult script_err = fixture.CallTool("hot_reload_script", {}, true);
  EXPECT_FALSE(script_err.ok);

  ToolResult ov_err =
      fixture.CallTool("live_overrides", {{"action", "list"}}, true);
  EXPECT_FALSE(ov_err.ok);
}

TEST(RpcToolsHotReloadTest, RejectsInvalidArguments) {
  RpcToolFixture fixture;
  ToolResult bad_set =
      fixture.CallTool("live_set_property",
                       {{"node", "Player"}, {"component", "Transform"}}, true);
  EXPECT_FALSE(bad_set.ok);

  ToolResult bad_mat = fixture.CallTool("live_set_material",
                                        {{"path", "res://mat.masset"}}, true);
  EXPECT_FALSE(bad_mat.ok);

  ToolResult bad_ov =
      fixture.CallTool("live_overrides", {{"action", "bogus_op"}}, true);
  EXPECT_FALSE(bad_ov.ok);
}

TEST(RpcToolsHotReloadTest, ScriptReloadRequiresProjectTrust) {
  RpcToolFixture fixture;
  // Project is untrusted by default in the throwaway test config dir.
  ToolResult r = fixture.CallTool(
      "hot_reload_script",
      {{"dylib", "/tmp/evil.dylib"}, {"build_command", {"/bin/true"}}},
      /*allow_edits=*/true);
  EXPECT_FALSE(r.ok);
  const std::string err = r.result.value("error", std::string{});
  EXPECT_NE(err.find("not trusted"), std::string::npos) << r.result.dump();
  EXPECT_NE(err.find("Trust Project"), std::string::npos) << r.result.dump();
}

}  // namespace Mercury::rpc::testing
