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
#include <cmath>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <map>
#include <mutex>
#include <set>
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

std::string TruncateUtf8(std::string_view text, size_t max_bytes) {
  if (text.size() <= max_bytes) return std::string(text);
  size_t len = max_bytes;
  while (len > 0 && (static_cast<unsigned char>(text[len]) & 0xC0) == 0x80) {
    --len;
  }
  return std::string(text.substr(0, len));
}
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

constexpr std::string_view kApiPrefix = "mercury://api/";
constexpr std::string_view kExamplePrefix = "mercury://examples/";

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
  if (out.size() > 600) out = TruncateUtf8(out, 597) + "...";
  return out;
}

void BuildApiIndex(ApiIndex& index) {
  const os::EngineSdkPaths sdk = os::EngineSdkDir();
  for (const fs::path& dir : sdk.include_dirs) {
    if (dir.filename() == "include-glfw") continue;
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
          signature = TruncateUtf8(signature, 397) + "...";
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

// ------------------------------------------------------------ Examples index

struct ExampleSnippet {
  std::string id;
  std::string example;
  std::string file;
  std::string kind;
  std::string title;
  std::vector<std::string> tags;
  int start_line = 1;
  int end_line = 1;
  std::string content;
};

struct ExampleIndex {
  std::vector<ExampleSnippet> snippets;
  std::string source_path;
};

std::vector<std::string> TokenizeQuery(std::string_view text) {
  std::vector<std::string> out;
  std::set<std::string> seen;
  auto push = [&](std::string_view tok) {
    std::string low = Lower(tok);
    if (low.size() < 2 || !seen.insert(low).second) return;
    out.push_back(std::move(low));
  };
  auto split_camel = [&](std::string_view word) {
    size_t seg = 0;
    for (size_t i = 1; i < word.size(); ++i) {
      const unsigned char prev = static_cast<unsigned char>(word[i - 1]);
      const unsigned char cur = static_cast<unsigned char>(word[i]);
      const unsigned char next =
          (i + 1 < word.size()) ? static_cast<unsigned char>(word[i + 1]) : 0;
      const bool boundary =
          (std::islower(prev) && std::isupper(cur)) ||
          (std::isupper(prev) && std::isupper(cur) && std::islower(next));
      if (boundary) {
        push(word.substr(seg, i - seg));
        seg = i;
      }
    }
    push(word.substr(seg));
  };

  size_t start = std::string_view::npos;
  for (size_t i = 0; i <= text.size(); ++i) {
    const bool alnum =
        i < text.size() && std::isalnum(static_cast<unsigned char>(text[i]));
    if (!alnum) {
      if (start != std::string_view::npos) {
        split_camel(text.substr(start, i - start));
        start = std::string_view::npos;
      }
      continue;
    }
    if (start == std::string_view::npos) start = i;
  }
  return out;
}

ExampleIndex BuildExampleIndex() {
  namespace fs = std::filesystem;
  std::vector<fs::path> candidates;
  if (const char* env = std::getenv("MERCURY_EXAMPLES_INDEX");
      env && *env != '\0') {
    candidates.emplace_back(env);
  }
  const fs::path exe_dir = os::ExecutableDir();
  if (!exe_dir.empty()) {
    candidates.push_back(exe_dir / ".." / "share" / "examples-index.json");
    candidates.push_back(exe_dir / ".." / "sdk" / "share" /
                         "examples-index.json");
    candidates.push_back(exe_dir / "share" / "examples-index.json");
  }
#ifdef MERCURY_EXAMPLES_INDEX_PATH
  candidates.emplace_back(MERCURY_EXAMPLES_INDEX_PATH);
#endif
#ifdef MERCURY_BUILD_DIR
  candidates.push_back(fs::path(MERCURY_BUILD_DIR) / "share" /
                       "examples-index.json");
#endif

  ExampleIndex idx;
  std::error_code ec;
  for (const fs::path& cand : candidates) {
    if (!fs::is_regular_file(cand, ec) || ec) continue;
    std::ifstream in(cand);
    if (!in) continue;
    const nlohmann::json doc = nlohmann::json::parse(in, nullptr, false);
    if (doc.is_discarded() || !doc.is_object() || !doc.contains("snippets") ||
        !doc["snippets"].is_array()) {
      continue;
    }
    idx.source_path = cand.string();
    for (const auto& item : doc["snippets"]) {
      if (!item.is_object()) continue;
      ExampleSnippet s;
      s.id = item.value("id", std::string());
      s.example = item.value("example", std::string());
      s.file = item.value("file", std::string());
      s.kind = item.value("kind", std::string());
      s.title = item.value("title", std::string());
      s.start_line = item.value("start_line", 1);
      s.end_line = item.value("end_line", 1);
      s.content = item.value("content", std::string());
      if (item.contains("tags") && item["tags"].is_array()) {
        for (const auto& t : item["tags"]) {
          if (t.is_string()) s.tags.push_back(t.get<std::string>());
        }
      }
      if (!s.id.empty()) idx.snippets.push_back(std::move(s));
    }
    break;
  }
  return idx;
}

const ExampleIndex& Examples() {
  static std::mutex mutex;
  static std::optional<ExampleIndex> index;
  std::lock_guard<std::mutex> lock(mutex);
  if (!index) index = BuildExampleIndex();
  return *index;
}

const ExampleSnippet* FindExampleById(std::string_view id) {
  const std::string want = Trim(id);
  const std::string want_lower = Lower(want);
  const auto& snippets = Examples().snippets;
  for (const auto& s : snippets) {
    if (s.id == want) return &s;
  }
  for (const auto& s : snippets) {
    if (Lower(s.id) == want_lower) return &s;
  }
  return nullptr;
}

struct RankedExample {
  const ExampleSnippet* snippet = nullptr;
  int score = 0;
};

std::vector<RankedExample> SearchExamplesIndex(const std::string& query,
                                               size_t limit) {
  const auto& snippets = Examples().snippets;
  const std::vector<std::string> q_tokens = TokenizeQuery(query);
  if (q_tokens.empty() || snippets.empty()) return {};
  const std::string q_lower = Lower(Trim(query));

  std::map<std::string, int> doc_freq;
  for (const auto& s : snippets) {
    std::string blob = Lower(s.title + " " + s.file + " " + s.example + " ");
    for (const auto& tg : s.tags) blob += Lower(tg) + " ";
    blob += Lower(s.content);
    for (const auto& tok : q_tokens) {
      if (blob.find(tok) != std::string::npos) doc_freq[tok]++;
    }
  }
  const double n_docs = static_cast<double>(snippets.size() + 1);
  std::map<std::string, double> idf;
  for (const auto& tok : q_tokens) {
    idf[tok] = 1.0 + std::log(n_docs / static_cast<double>(doc_freq[tok] + 1));
  }

  std::vector<RankedExample> hits;
  for (const auto& s : snippets) {
    const std::string title_lower = Lower(s.title);
    const std::string id_lower = Lower(s.id);
    const std::string ex_lower = Lower(s.example);
    const std::string file_lower = Lower(s.file);
    const std::string body_lower = Lower(s.content);
    std::set<std::string> tag_set;
    for (const auto& tg : s.tags) {
      tag_set.insert(Lower(tg));
      for (const auto& sub : TokenizeQuery(tg)) tag_set.insert(sub);
    }
    std::set<std::string> title_tokens;
    for (const auto& tok :
         TokenizeQuery(s.title + " " + s.example + " " + s.file)) {
      title_tokens.insert(tok);
    }

    double score = 0.0;
    if (!q_lower.empty()) {
      if (title_lower == q_lower || id_lower == q_lower)
        score += 120.0;
      else if (title_lower.find(q_lower) != std::string::npos)
        score += 50.0;
      if (body_lower.find(q_lower) != std::string::npos) score += 20.0;
    }

    int matched = 0;
    for (const auto& tok : q_tokens) {
      double tok_score = 0.0;
      if (title_tokens.contains(tok))
        tok_score += 30.0;
      else if (title_lower.find(tok) != std::string::npos ||
               id_lower.find(tok) != std::string::npos)
        tok_score += 18.0;
      if (tag_set.contains(tok)) tok_score += 25.0;
      if (ex_lower.find(tok) != std::string::npos ||
          file_lower.find(tok) != std::string::npos)
        tok_score += 12.0;
      int count = 0;
      size_t pos = 0;
      while (count < 5 &&
             (pos = body_lower.find(tok, pos)) != std::string::npos) {
        count++;
        pos += tok.size();
      }
      if (count > 0) tok_score += 10.0 + count * 3.0;
      if (tok_score > 0.0) {
        matched++;
        score += tok_score * idf[tok];
      }
    }
    if (matched == 0) continue;
    if (matched > 1) score += static_cast<double>(matched * 30);
    if (s.kind.starts_with("cpp_")) score += 5.0;
    hits.push_back({&s, static_cast<int>(std::lround(score))});
  }

  std::sort(hits.begin(), hits.end(),
            [](const RankedExample& a, const RankedExample& b) {
              if (a.score != b.score) return a.score > b.score;
              return a.snippet->id < b.snippet->id;
            });
  if (hits.size() > limit) hits.resize(limit);
  return hits;
}

ToolResult SearchExamplesTool(EditorScene&, const nlohmann::json& args) {
  if (!args.is_object() || !args.contains("query") ||
      !args["query"].is_string()) {
    return Error("query is required: keywords, class, or API to search for");
  }
  const std::string query = Trim(args["query"].get<std::string>());
  if (query.empty()) return Error("query must not be empty");
  size_t limit = 10;
  if (args.contains("limit")) {
    if (!args["limit"].is_number_integer() || args["limit"].get<int>() < 1) {
      return Error("limit must be a positive integer");
    }
    limit = static_cast<size_t>(std::min(args["limit"].get<int>(), 30));
  }
  const bool include_content = args.value("include_content", false);

  nlohmann::json results = nlohmann::json::array();
  for (const RankedExample& hit : SearchExamplesIndex(query, limit)) {
    const ExampleSnippet& s = *hit.snippet;
    nlohmann::json entry{
        {"id", s.id},
        {"uri", std::string(kExamplePrefix) + s.id},
        {"example", s.example},
        {"file", s.file},
        {"kind", s.kind},
        {"title", s.title},
        {"tags", s.tags},
        {"start_line", s.start_line},
        {"end_line", s.end_line},
        {"score", hit.score},
    };
    if (include_content) entry["content"] = s.content;
    results.push_back(std::move(entry));
  }
  return ToolResult{true,
                    nlohmann::json{{"query", query},
                                   {"results", std::move(results)},
                                   {"indexed", Examples().snippets.size()}},
                    {}};
}

std::vector<std::string> FixedUris() {
  std::vector<std::string> uris;
  for (const std::string& name : GuideNames()) {
    uris.push_back(std::string(kGuidePrefix) + name);
  }
  uris.emplace_back(kStructureUri);
  uris.emplace_back(kSchemaUri);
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

  nlohmann::json templates = nlohmann::json::array();
  templates.push_back({{"uriTemplate", std::string(kAssetPrefix) + "{+path}"},
                       {"name", "asset"},
                       {"mimeType", "application/json"}});
  templates.push_back({{"uriTemplate", std::string(kApiPrefix) + "{symbol}"},
                       {"name", "api"},
                       {"mimeType", "application/json"}});
  templates.push_back({{"uriTemplate", std::string(kExamplePrefix) + "{id}"},
                       {"name", "example-snippet"},
                       {"mimeType", "text/plain"}});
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
  } else if (uri.starts_with(kExamplePrefix)) {
    const auto decoded =
        PercentDecode(std::string_view(uri).substr(kExamplePrefix.size()));
    if (!decoded || decoded->empty()) {
      return Error("bad example URI " + uri +
                   ": expected mercury://examples/<id>");
    }
    const ExampleSnippet* sn = FindExampleById(*decoded);
    if (!sn) {
      std::vector<std::string> ids;
      for (const auto& s : Examples().snippets) ids.push_back(s.id);
      const auto sug = introspection::Suggest(*decoded, ids, 1);
      return Error("example snippet not found: " + *decoded,
                   sug.empty()
                       ? std::string("use search_examples to find snippet IDs")
                       : std::string(kExamplePrefix) + sug[0]);
    }
    const std::string body = "// " + sn->id + " (" + sn->file + ":" +
                             std::to_string(sn->start_line) + "-" +
                             std::to_string(sn->end_line) + ")\n" + sn->content;
    return ToolResult{true, Content(uri, "text/plain", body), {}};
  }

  const auto suggestions = introspection::Suggest(uri, FixedUris(), 1);
  return Error("resource not found: " + uri,
               suggestions.empty() ? std::string() : suggestions[0]);
}

}  // namespace

MERCURY_RPC_TOOL("__resources/list", kRead, &ListResourcesTool);
MERCURY_RPC_TOOL("__resources/read", kRead, &ReadResourceTool);
MERCURY_RPC_TOOL("search_api", kRead, &SearchApiTool);
MERCURY_RPC_TOOL("search_examples", kRead, &SearchExamplesTool);

}  // namespace Mercury::rpc
