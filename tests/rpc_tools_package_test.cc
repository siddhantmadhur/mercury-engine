// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#include <gtest/gtest.h>

#include <nlohmann/json.hpp>

#include "rpc/tool_registry.h"
#include "rpc/tools/package.h"
#include "rpc_tools_fixture.h"

using namespace Mercury;
using Mercury::rpc::ToolMode;
using Mercury::rpc::ToolResult;
using Mercury::rpc::testing::RpcToolFixture;
using nlohmann::json;

namespace {

TEST(RpcToolsPackageTest, PackageProjectIsExecAsyncAndWriteGated) {
  const rpc::ToolEntry* entry =
      rpc::ToolRegistry::Instance().Find("package_project");
  ASSERT_NE(entry, nullptr);
  EXPECT_EQ(entry->mode, ToolMode::kExec);
  EXPECT_TRUE(entry->IsAsync());

  RpcToolFixture fixture;
  const ToolResult denied =
      fixture.CallTool("package_project", json::object(), false);
  EXPECT_FALSE(denied.ok);
}

TEST(RpcToolsPackageTest, RejectsUnknownTargetAndEscapingOutput) {
  RpcToolFixture fixture;

  const ToolResult bad_target =
      fixture.CallTool("package_project", {{"target", "amiga"}});
  EXPECT_FALSE(bad_target.ok) << bad_target.result.dump();
  EXPECT_NE(bad_target.result["error"].get<std::string>().find("target"),
            std::string::npos);

  const ToolResult bad_output =
      fixture.CallTool("package_project", {{"output", "../outside_dir"}});
  EXPECT_FALSE(bad_output.ok) << bad_output.result.dump();

  const ToolResult bad_compression =
      fixture.CallTool("package_project", {{"compression", "ultra"}});
  EXPECT_FALSE(bad_compression.ok) << bad_compression.result.dump();
  EXPECT_NE(
      bad_compression.result["error"].get<std::string>().find("compression"),
      std::string::npos);
}

}  // namespace
