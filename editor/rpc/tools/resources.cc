// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

// The RPC resources, served through the transport's two reserved tool names.
// The Go gRPC transport (cli/internal/rpcserver/server.go) maps resources/list
// and resources/templates/list to __resources/list and resources/read to
// __resources/read; they are not in the tool catalogue, so a client cannot
// reach them through tools/call. This file is their only owner.
//
//   __resources/list   {} -> {"resources": [{uri, name, mimeType,
//                       description}], "templates": [{uriTemplate, name,
//                       mimeType}]}
//   __resources/read   {"uri": ...} -> {"contents": [{uri, mimeType, text}]},
//                       or ok = false with {"error": ..., "suggestion"?: ...}
//                       (the transport turns that into an RPC error).
//
// Resources:
//   mercury://guides/AGENTS.md | CLAUDE.md | GEMINI.md   text/markdown
//   mercury://project/structure                          application/json
//   mercury://project/schema                             application/json
//   mercury://asset/{+path}  (template)                  application/json

#include <algorithm>
#include <cctype>
#include <fstream>
#include <map>
#include <mutex>
#include <sstream>
#include <string>
#include <string_view>

#include "editor_scene.h"
#include "introspection/introspection.h"
#include "rpc/tool_registry.h"
#include "rpc/tools/guides.h"
#include "os/filesystem.h"
#include "project/project.h"

namespace Mercury::rpc {

namespace {

constexpr std::string_view kGuidePrefix = "mercury://guides/";
constexpr std::string_view kStructureUri = "mercury://project/structure";
constexpr std::string_view kSchemaUri = "mercury://project/schema";
constexpr std::string_view kAssetPrefix = "mercury://asset/";

ToolResult Error(std::string message, const std::string& suggestion = {}) {
  nlohmann::json result{{"error", std::move(message)}};
  if (!suggestion.empty()) result["suggestion"] = suggestion;
  return ToolResult{false, std::move(result), {}};
}

// Decodes %XX escapes (a URI template path may be percent-encoded). nullopt
// for a malformed escape or one that decodes to a control character.
std::optional<std::string> PercentDecode(std::string_view text) {
  std::string out;
  for (size_t i = 0; i < text.size(); i++) {
    if (text[i] != '%') {
      out += text[i];
      continue;
    }
    if (i + 2 >= text.size()) return std::nullopt;
    const auto hex = [](char c) -> int {
      if (c >= '0' && c <= '9') return c - '0';
      if (c >= 'a' && c <= 'f') return c - 'a' + 10;
      if (c >= 'A' && c <= 'F') return c - 'A' + 10;
      return -1;
    };
    const int high = hex(text[i + 1]);
    const int low = hex(text[i + 2]);
    if (high < 0 || low < 0) return std::nullopt;
    const int value = high * 16 + low;
    if (value < 0x20 || value == 0x7f) return std::nullopt;
    out += static_cast<char>(value);
    i += 2;
  }
  return out;
}

nlohmann::json Content(std::string_view uri, std::string_view mime,
                       std::string text) {
  return nlohmann::json{
      {"contents", nlohmann::json::array({nlohmann::json{
                       {"uri", uri}, {"mimeType", mime}, {"text", text}}})}};
}

constexpr std::string_view kExamplesUri = "mercury://examples";
constexpr std::string_view kExamplesPrefix = "mercury://examples/";
constexpr std::string_view kApiPrefix = "mercury://api/";

std::string Lower(std::string_view text) {
  std::string out(text);
  std::transform(out.begin(), out.end(), out.begin(), [](unsigned char c) {
    return static_cast<char>(std::tolower(c));
  });
  return out;
}

std::string Trim(std::string_view text) {
  size_t begin = 0;
  size_t end = text.size();
  while (begin < end && std::isspace(static_cast<unsigned char>(text[begin]))) {
    begin++;
  }
  while (end > begin &&
         std::isspace(static_cast<unsigned char>(text[end - 1]))) {
    end--;
  }
  return std::string(text.substr(begin, end - begin));
}

fs::path ExamplesDir() {
  const os::EngineSdkPaths sdk = os::EngineSdkDir();
  std::vector<fs::path> candidates;
  if (!sdk.root.empty()) {
    candidates.push_back(sdk.root / "examples");
    candidates.push_back(sdk.root.parent_path() / "examples");
  }
  for (const fs::path& candidate : candidates) {
    std::error_code ec;
    if (fs::is_directory(candidate, ec) && !ec) return candidate;
  }
  return {};
}

bool IsValidUtf8Text(std::string_view text) {
  const auto* bytes = reinterpret_cast<const unsigned char*>(text.data());
  size_t i = 0;
  while (i < text.size()) {
    const unsigned char c = bytes[i];
    if (c == 0) return false;  // reject binary NUL bytes
    if (c < 0x80) {
      i++;
      continue;
    }
    size_t len = 0;
    uint32_t cp = 0;
    if ((c & 0xE0) == 0xC0) {
      len = 2;
      cp = c & 0x1F;
    } else if ((c & 0xF0) == 0xE0) {
      len = 3;
      cp = c & 0x0F;
    } else if ((c & 0xF8) == 0xF0) {
      len = 4;
      cp = c & 0x07;
    } else {
      return false;
    }
    if (i + len > text.size()) return false;
    for (size_t j = 1; j < len; ++j) {
      if ((bytes[i + j] & 0xC0) != 0x80) return false;
      cp = (cp << 6) | (bytes[i + j] & 0x3F);
    }
    if ((len == 2 && cp < 0x80) || (len == 3 && cp < 0x800) ||
        (len == 4 && cp < 0x10000) || (cp >= 0xD800 && cp <= 0xDFFF) ||
        cp > 0x10FFFF) {
      return false;
    }
    i += len;
  }
  return true;
}

// Reads a file below `root`, refusing traversal and symlink escapes.
bool ReadContained(const fs::path& root, std::string_view relative,
                   std::string* out) {
  if (root.empty() || relative.empty()) return false;
  std::error_code ec;
  const fs::path base = fs::weakly_canonical(root, ec);
  if (ec) return false;
  const fs::path file =
      fs::weakly_canonical(base / fs::path(std::string(relative)), ec);
  if (ec) return false;
  const fs::path rel = file.lexically_relative(base);
  if (rel.empty() || *rel.begin() == "..") return false;
  if (!fs::is_regular_file(file, ec) || ec) return false;
  const uintmax_t size = fs::file_size(file, ec);
  if (ec || size > 2 * 1024 * 1024) return false;
  std::ifstream in(file, std::ios::binary);
  if (!in) return false;
  std::ostringstream text;
  text << in.rdbuf();
  std::string content = text.str();
  if (!IsValidUtf8Text(content)) return false;
  *out = std::move(content);
  return true;
}

struct ExampleInfo {
  const char* name;
  const char* purpose;
};

constexpr ExampleInfo kExamples[] = {
    {"cpp_hello", "Minimal C++ project: a Behaviour and the build target"},
    {"roll_a_ball", "Roll a ball with input actions, physics and UI"},
    {"breakout", "Breakout: sprites, collisions, input and UI"},
    {"pong", "Pong: two paddles, a ball and a score"},
    {"space_invaders", "Space Invaders: waves, shooting and animation"},
    {"monkey_ball", "3D rolling, camera follow and a timer"},
};

nlohmann::json ExamplesIndex() {
  nlohmann::json list = nlohmann::json::array();
  const fs::path root = ExamplesDir();
  for (const ExampleInfo& example : kExamples) {
    std::error_code ec;
    const bool present =
        !root.empty() && fs::is_directory(root / example.name, ec) && !ec;
    list.push_back(
        {{"name", example.name},
         {"path", std::string("mercury://examples/") + example.name + "/"},
         {"description", example.purpose},
         {"available", present}});
  }
  return nlohmann::json{{"root", root.generic_string()},
                        {"examples", std::move(list)}};
}

// --------------------------------------------------------------- API index

struct ApiEntry {
  std::string name;
  std::string signature;
  std::string doc;
  std::string header;
};

struct ApiIndex {
  std::vector<ApiEntry> entries;
};

bool IsIdentifier(std::string_view text) {
  if (text.empty()) return false;
  for (char c : text) {
    if (!(std::isalnum(static_cast<unsigned char>(c)) || c == '_')) {
      return false;
    }
  }
  return !(std::isdigit(static_cast<unsigned char>(text.front())));
}

bool IsKeyword(std::string_view word) {
  static const char* kKeywords[] = {
      "if",       "for",           "while",    "switch",  "catch",   "return",
      "sizeof",   "alignof",       "decltype", "new",     "delete",  "throw",
      "noexcept", "static_assert", "requires", "concept", "template"};
  for (const char* keyword : kKeywords) {
    if (word == keyword) return true;
  }
  return false;
}

std::string DocBefore(const std::vector<std::string>& lines, size_t index) {
  if (index == 0) return {};
  size_t i = index - 1;
  // Allow one blank line between the comment and the declaration.
  if (Trim(lines[i]).empty()) {
    if (i == 0) return {};
    i--;
  }
  std::vector<std::string> doc;
  const std::string last = Trim(lines[i]);
  if (last.find("*/") != std::string::npos) {
    for (;; --i) {
      std::string text = Trim(lines[i]);
      const bool done = text.find("/*") != std::string::npos;
      // Strip comment decoration.
      for (std::string_view marker : {"/**", "/*", "*/", "*"}) {
        if (text.starts_with(marker)) text.erase(0, marker.size());
      }
      text = Trim(text);
      if (!text.empty()) doc.push_back(text);
      if (done || i == 0) break;
    }
  } else if (last.starts_with("//")) {
    for (;; --i) {
      std::string text = Trim(lines[i]);
      if (!text.starts_with("//")) break;
      text.erase(0, 2);
      if (!text.empty() && (text.front() == '/' || text.front() == '!')) {
        text.erase(0, 1);
      }
      text = Trim(text);
      if (!text.empty()) doc.push_back(text);
      if (i == 0) break;
    }
  } else {
    return {};
  }
  std::reverse(doc.begin(), doc.end());
  std::string out;
  for (const std::string& line : doc) {
    if (!out.empty()) out += " ";
    out += line;
  }
  if (out.size() > 600) out = out.substr(0, 597) + "...";
  return out;
}

void BuildApiIndex(ApiIndex& index) {
  const os::EngineSdkPaths sdk = os::EngineSdkDir();
  for (const fs::path& dir : sdk.include_dirs) {
    const std::string dir_text = dir.generic_string();
    if (dir_text.find("third_party") != std::string::npos) continue;
    std::error_code ec;
    if (!fs::is_directory(dir, ec) || ec) continue;
    for (fs::recursive_directory_iterator
             it(dir, fs::directory_options::skip_permission_denied, ec),
         end;
         it != end; it.increment(ec)) {
      if (ec) {
        ec.clear();
        continue;
      }
      if (it->is_directory(ec)) {
        const std::string name = it->path().filename().string();
        if (name == "third_party" || name == ".git") {
          it.disable_recursion_pending();
        }
        continue;
      }
      if (!it->is_regular_file(ec) || ec) continue;
      const std::string extension = it->path().extension().string();
      if (extension != ".h" && extension != ".hpp" && extension != ".hxx") {
        continue;
      }
      std::ifstream in(it->path(), std::ios::binary);
      if (!in) continue;
      std::vector<std::string> lines;
      std::string line;
      while (std::getline(in, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        lines.push_back(line);
      }
      std::string header = it->path().generic_string();
      const std::string root = sdk.root.generic_string();
      if (!root.empty() && header.starts_with(root)) {
        header = header.substr(root.size());
        while (!header.empty() && header.front() == '/') header.erase(0, 1);
      }
      if (header.starts_with("include/")) header.erase(0, 8);

      for (size_t i = 0; i < lines.size(); i++) {
        const std::string trimmed = Trim(lines[i]);
        if (trimmed.empty() || trimmed.front() == '#') continue;
        if (trimmed.starts_with("//") || trimmed.starts_with("/*") ||
            trimmed.starts_with("*")) {
          continue;
        }
        // A type declaration.
        for (std::string_view prefix :
             {"class ", "struct ", "enum class ", "enum "}) {
          if (!trimmed.starts_with(prefix)) continue;
          const std::string rest =
              Trim(std::string_view(trimmed).substr(prefix.size()));
          std::string name;
          for (char c : rest) {
            if (std::isalnum(static_cast<unsigned char>(c)) || c == '_') {
              name += c;
            } else {
              break;
            }
          }
          if (IsIdentifier(name)) {
            index.entries.push_back(
                {name, trimmed, DocBefore(lines, i), header});
          }
          break;
        }
        // A function/method declaration. Join up to three lines so a split
        // signature is searchable as one.
        if (trimmed.find('(') == std::string::npos) continue;
        std::string signature = trimmed;
        size_t end = i;
        while (signature.find(';') == std::string::npos &&
               signature.find('{') == std::string::npos &&
               end + 1 < lines.size() && end - i < 3) {
          end++;
          signature += " " + Trim(lines[end]);
        }
        const size_t paren = signature.find('(');
        if (paren == std::string::npos || paren == 0) continue;
        if (signature.find(')', paren) == std::string::npos) continue;
        size_t name_end = paren;
        while (name_end > 0 && std::isspace(static_cast<unsigned char>(
                                   signature[name_end - 1]))) {
          name_end--;
        }
        size_t name_begin = name_end;
        while (name_begin > 0) {
          const char c = signature[name_begin - 1];
          if (!(std::isalnum(static_cast<unsigned char>(c)) || c == '_')) break;
          name_begin--;
        }
        const std::string name =
            signature.substr(name_begin, name_end - name_begin);
        if (!IsIdentifier(name) || IsKeyword(name)) continue;
        if (signature.size() > 400)
          signature = signature.substr(0, 397) + "...";
        index.entries.push_back({name, signature, DocBefore(lines, i), header});
        i = end;
      }
    }
  }
}

const ApiIndex& Api() {
  static ApiIndex index;
  static std::once_flag once;
  std::call_once(once, [] { BuildApiIndex(index); });
  return index;
}

std::vector<const ApiEntry*> SearchApi(std::string_view query, size_t limit) {
  std::vector<const ApiEntry*> matches;
  const std::string wanted = Lower(query);
  if (wanted.empty()) return matches;
  struct Scored {
    const ApiEntry* entry;
    int score;
  };
  std::vector<Scored> scored;
  for (const ApiEntry& entry : Api().entries) {
    const std::string name = Lower(entry.name);
    int score = 0;
    if (name == wanted) {
      score = 100;
    } else if (name.starts_with(wanted)) {
      score = 60;
    } else if (name.find(wanted) != std::string::npos) {
      score = 30;
    } else if (Lower(entry.signature).find(wanted) != std::string::npos) {
      score = 10;
    } else {
      continue;
    }
    scored.push_back({&entry, score});
  }
  std::stable_sort(scored.begin(), scored.end(),
                   [](const Scored& a, const Scored& b) {
                     if (a.score != b.score) return a.score > b.score;
                     return a.entry->name < b.entry->name;
                   });
  for (const Scored& item : scored) {
    if (matches.size() >= limit) break;
    matches.push_back(item.entry);
  }
  return matches;
}

nlohmann::json ApiEntryJson(const ApiEntry& entry) {
  return nlohmann::json{{"name", entry.name},
                        {"signature", entry.signature},
                        {"doc", entry.doc},
                        {"header", entry.header}};
}

ToolResult SearchApiTool(EditorScene&, const nlohmann::json& args) {
  if (!args.is_object() || !args.contains("query") ||
      !args["query"].is_string()) {
    return Error("query is required: a C++ symbol name or part of one");
  }
  const std::string query = args["query"].get<std::string>();
  size_t limit = 10;
  if (args.contains("limit") && !args["limit"].is_null()) {
    if (!args["limit"].is_number_integer() ||
        args["limit"].get<int64_t>() < 1) {
      return Error("limit must be an integer from 1 to 100");
    }
    limit = static_cast<size_t>(
        std::min<int64_t>(args["limit"].get<int64_t>(), 100));
  }
  nlohmann::json results = nlohmann::json::array();
  for (const ApiEntry* entry : SearchApi(query, limit)) {
    results.push_back(ApiEntryJson(*entry));
  }
  return ToolResult{true,
                    nlohmann::json{{"query", query},
                                   {"results", std::move(results)},
                                   {"indexed", Api().entries.size()}},
                    {}};
}

std::vector<std::string> FixedUris() {
  std::vector<std::string> uris;
  for (const std::string& name : GuideNames()) {
    uris.push_back(std::string(kGuidePrefix) + name);
  }
  uris.emplace_back(kStructureUri);
  uris.emplace_back(kSchemaUri);
  uris.emplace_back(kExamplesUri);
  return uris;
}

ToolResult ListResourcesTool(EditorScene&, const nlohmann::json&) {
  nlohmann::json resources = nlohmann::json::array();
  for (const std::string& name : GuideNames()) {
    resources.push_back(
        {{"uri", std::string(kGuidePrefix) + name},
         {"name", name},
         {"mimeType", "text/markdown"},
         {"description",
          "The Mercury guide for AI agents (" + name +
              "), generated from the open project: engine conventions, "
              "workflow, tool catalogue and project facts."}});
  }
  resources.push_back(
      {{"uri", std::string(kStructureUri)},
       {"name", "project-structure"},
       {"mimeType", "application/json"},
       {"description",
        "The open project's files grouped by kind (project file, maps, "
        "prefabs, scripts, ui, input, animators, data_assets, models, "
        "textures, audio) as res:// paths, at most 2000 in all; `truncated` "
        "says when some were left out and `counts` has the true sizes."}});
  resources.push_back(
      {{"uri", std::string(kSchemaUri)},
       {"name", "project-schema"},
       {"mimeType", "application/json"},
       {"description",
        "Every component, script and asset type the engine knows, with their "
        "fields, types, defaults, methods and enum values."}});
  resources.push_back(
      {{"uri", std::string(kExamplesUri)},
       {"name", "examples"},
       {"mimeType", "application/json"},
       {"description",
        "The example projects bundled in the SDK, with a one-line purpose "
        "each. Read mercury://examples/{+path} for a file inside one."}});

  nlohmann::json templates = nlohmann::json::array();
  templates.push_back({{"uriTemplate", std::string(kAssetPrefix) + "{+path}"},
                       {"name", "asset"},
                       {"mimeType", "application/json"}});
  templates.push_back(
      {{"uriTemplate", std::string(kExamplesPrefix) + "{+path}"},
       {"name", "example"},
       {"mimeType", "text/plain"}});
  templates.push_back({{"uriTemplate", std::string(kApiPrefix) + "{symbol}"},
                       {"name", "api"},
                       {"mimeType", "application/json"}});
  return ToolResult{true,
                    nlohmann::json{{"resources", std::move(resources)},
                                   {"templates", std::move(templates)}},
                    {}};
}

ToolResult ReadAsset(EditorScene& scene, std::string_view encoded_path,
                     std::string_view uri) {
  const auto project = scene.GetProject();
  if (!project) return Error("no project is open in the editor");

  const std::optional<std::string> decoded = PercentDecode(encoded_path);
  if (!decoded || decoded->empty()) {
    return Error("bad asset URI " + std::string(uri) +
                 ": expected mercury://asset/<path inside the project>");
  }
  // mercury://asset/assets/player.masset names res://assets/player.masset; the
  // res:// form is accepted too.
  const std::string res_path =
      IsResPath(*decoded) ? *decoded : std::string(kResPrefix) + *decoded;

  std::string json;
  std::string error;
  if (!introspection::InspectAsset(*project, res_path, &json, &error)) {
    std::string suggestion;
    std::vector<std::string> candidates;
    for (const std::string& file : ListStructureFiles(scene)) {
      candidates.push_back(file.substr(kResPrefix.size()));
    }
    const std::string wanted = res_path.substr(kResPrefix.size());
    const auto suggestions = introspection::Suggest(wanted, candidates, 1);
    if (!suggestions.empty() && suggestions[0] != wanted) {
      suggestion = std::string(kAssetPrefix) + suggestions[0];
    }
    return Error(error, suggestion);
  }
  return ToolResult{
      true, Content(uri, "application/json", std::move(json)), {}};
}

ToolResult ReadResourceTool(EditorScene& scene, const nlohmann::json& args) {
  if (!args.is_object() || !args.contains("uri") || !args["uri"].is_string()) {
    return Error("uri is required: the resource URI to read");
  }
  const std::string uri = args["uri"].get<std::string>();

  if (uri.starts_with(kGuidePrefix)) {
    if (auto guide = BuildGuide(scene, uri.substr(kGuidePrefix.size()))) {
      return ToolResult{
          true, Content(uri, "text/markdown", std::move(*guide)), {}};
    }
  } else if (uri == kStructureUri) {
    if (!scene.GetProject()) return Error("no project is open in the editor");
    return ToolResult{
        true,
        Content(uri, "application/json", ProjectStructureJson(scene).dump()),
        {}};
  } else if (uri == kSchemaUri) {
    return ToolResult{
        true,
        Content(uri, "application/json", introspection::EngineSchemaJson()),
        {}};
  } else if (uri.starts_with(kAssetPrefix)) {
    return ReadAsset(scene, std::string_view(uri).substr(kAssetPrefix.size()),
                     uri);
  } else if (uri == kExamplesUri) {
    return ToolResult{
        true, Content(uri, "application/json", ExamplesIndex().dump()), {}};
  } else if (uri.starts_with(kExamplesPrefix)) {
    const auto decoded =
        PercentDecode(std::string_view(uri).substr(kExamplesPrefix.size()));
    std::string text;
    if (!decoded || !ReadContained(ExamplesDir(), *decoded, &text)) {
      return Error("example not found: " + uri +
                   " (read mercury://examples for the bundled projects)");
    }
    return ToolResult{true, Content(uri, "text/plain", std::move(text)), {}};
  } else if (uri.starts_with(kApiPrefix)) {
    const auto decoded =
        PercentDecode(std::string_view(uri).substr(kApiPrefix.size()));
    if (!decoded || decoded->empty()) {
      return Error("bad API URI " + uri + ": expected mercury://api/<symbol>");
    }
    const auto results = SearchApi(*decoded, 1);
    if (results.empty()) {
      return Error("no API symbol matches " + *decoded,
                   "use the search_api tool with part of a name");
    }
    return ToolResult{
        true,
        Content(uri, "application/json", ApiEntryJson(*results.front()).dump()),
        {}};
  }

  const auto suggestions = introspection::Suggest(uri, FixedUris(), 1);
  return Error("resource not found: " + uri,
               suggestions.empty() ? std::string() : suggestions[0]);
}

}  // namespace

MERCURY_RPC_TOOL("__resources/list", kRead, &ListResourcesTool);
MERCURY_RPC_TOOL("__resources/read", kRead, &ReadResourceTool);
MERCURY_RPC_TOOL("search_api", kRead, &SearchApiTool);

}  // namespace Mercury::rpc
