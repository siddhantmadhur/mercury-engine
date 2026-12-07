// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

// The core tool group: the handshake tools every client sees first. The Go
// catalogue entry for this group is in cli/internal/catalogue/catalogue.go.
//
// Per-tool-group convention (every group follows it, so packages can add
// tools in parallel without touching each other's files):
//
//   - The Go catalogue spec (name, description, mode, args schema) lives in
//     cli/internal/catalogue/catalogue.go and is listed in All().
//   - The C++ handlers live in editor/rpc/tools/<group>.cc, registered with
//     MERCURY_RPC_TOOL. The CMake glob (CONFIGURE_DEPENDS) of that folder
//     links every file into the editor and into every editor-linked test
//     executable (the mercury_rpc_tools object library), so a new file needs
//     no CMake edit and no registration list. Shared scene helpers are in
//     rpc/tools/scene_json.h.
//   - Tests live in tests/rpc_tools_<group>_test.cc. CMake globs
//     tests/rpc_tools_*_test.cc into the one rpc_tools_test executable (no
//     CMake edit), and tests/rpc_tools_fixture.h opens a copy of a real
//     project in a headless editor and calls tools through the registry.
//   - A tool that must wait (a rendered frame, a child process) registers
//     with MERCURY_RPC_TOOL_ASYNC and calls `done` later on the UI thread
//     (contract in rpc/tool_registry.h); its Go catalogue spec raises the reply
//     timeout via `Timeout` (default 30s).
//   - Tool names are snake_case and identical on both sides. The args schema
//     comes from a ToolSpec in the Go catalogue whose fields match what
//     the C++ handler reads from `args`.
//   - Errors are returned as ok = false with {"error": "..."} and, when a
//     close alternative exists, {"suggestion": "..."} (introspection::Suggest).

#include "rpc/tool_registry.h"
#include "version.h"

namespace Mercury {

namespace {

rpc::ToolResult PingTool(EditorScene&, const nlohmann::json&) {
  return rpc::ToolResult{
      true,
      nlohmann::json{{"pong", true},
                     {"editor_version", MERCURY_VERSION_STRING}},
      {}};
}

}  // namespace

MERCURY_RPC_TOOL("ping", kRead, &PingTool);

}  // namespace Mercury
