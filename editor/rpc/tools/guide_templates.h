// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

/*
 * guide_templates.h
 *
 * The RPC guide templates (the .md files in editor/rpc/guides), embedded at
 * build time: cmake/EmbedRpcGuides.cmake turns them into a generated source
 * that defines these constants, so the editor needs no file lookup at run time.
 * The templates carry {{placeholders}} that tools/guides.cc fills from the open
 * project.
 *
 * INTERNAL header, not installed in the SDK (the whole rpc/tools folder is
 * excluded).
 */
#ifndef MERCURY_EDITOR_RPC_TOOLS_GUIDE_TEMPLATES_H
#define MERCURY_EDITOR_RPC_TOOLS_GUIDE_TEMPLATES_H

#include <string_view>

namespace Mercury::rpc::guides {

// The body every guide shares (common.md).
extern const std::string_view kCommon;
// The per-agent headers (agents.md, claude.md, gemini.md).
extern const std::string_view kAgents;
extern const std::string_view kClaude;
extern const std::string_view kGemini;
// The C++ gameplay and file-format reference (cpp.md).
extern const std::string_view kCpp;

}  // namespace Mercury::rpc::guides

#endif  // MERCURY_EDITOR_RPC_TOOLS_GUIDE_TEMPLATES_H
