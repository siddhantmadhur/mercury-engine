// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#include "pack_dependencies.h"

#include <tinyxml2.h>

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <deque>
#include <fstream>
#include <sstream>
#include <string_view>
#include <unordered_set>

#include <nlohmann/json.hpp>

#include "project/project.h"
#include "serialization/mtext.h"
#include "ui/style_sheet.h"
#include "ui/uxml.h"

namespace Mercury {

namespace fs = std::filesystem;

namespace {

std::string ToLower(std::string_view text) {
  std::string out(text);
  for (char& c : out) {
    c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
  }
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

bool IsSourceExtension(std::string_view ext) {
  for (std::string_view skip :
       {".cc", ".cpp", ".cxx", ".c", ".h", ".hh", ".hpp", ".tmp", ".bzl"}) {
    if (ext == skip) return true;
  }
  return false;
}

bool IsSkippedAtRoot(std::string_view name) {
  return name == "CMakeLists.txt" || name == "CMakePresets.json" ||
         name == "CMakeUserPresets.json" || name == "CMakeCache.txt" ||
         name == "CMakeFiles" || name == "Cargo.toml" || name == "Cargo.lock" ||
         name == "build" || name == "target" ||
         name == "compile_commands.json" || name == "imgui.ini" ||
         name == "tests" || name == "system" || name == "Tests" ||
         name == "Extensions" || name.starts_with("cmake-build") ||
         name == "Builds";
}

bool IsTextMtextExtension(std::string_view ext) {
  return ext == ".mproj" || ext == ".mmap" || ext == ".mprefab" ||
         ext == ".masset" || ext == ".manim" || ext == ".minput" ||
         ext == ".mimport";
}

bool ReadFileToString(const fs::path& path, std::string* out) {
  std::ifstream in(path, std::ios::binary);
  if (!in) return false;
  std::ostringstream ss;
  ss << in.rdbuf();
  *out = ss.str();
  return true;
}

std::optional<std::string> PercentDecode(std::string_view text) {
  std::string out;
  out.reserve(text.size());
  auto hex_val = [](char c) -> int {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
  };
  for (size_t i = 0; i < text.size(); i++) {
    if (text[i] != '%') {
      out += text[i];
      continue;
    }
    if (i + 2 >= text.size()) return std::nullopt;
    const int hi = hex_val(text[i + 1]);
    const int lo = hex_val(text[i + 2]);
    if (hi < 0 || lo < 0) return std::nullopt;
    const unsigned char val = static_cast<unsigned char>((hi << 4) | lo);
    if (val == 0) return std::nullopt;
    out += static_cast<char>(val);
    i += 2;
  }
  return out;
}

class DependencyWalker {
 public:
  DependencyWalker(const fs::path& real_root, const std::atomic<bool>* cancel)
      : real_root_(real_root), cancel_(cancel) {}

  void SeedPath(const fs::path& abs_or_rel, std::string_view origin) {
    if (abs_or_rel.empty()) return;
    std::error_code ec;
    const fs::path candidate =
        abs_or_rel.is_absolute() ? abs_or_rel : (real_root_ / abs_or_rel);
    EnqueueFilesystemPath(candidate, std::string(origin), true);
  }

  void SeedRes(std::string_view ref, std::string_view origin,
               bool warn_if_missing) {
    const std::string normalized = NormalizeRef(ref);
    if (!normalized.starts_with(kResPrefix)) return;
    const std::string rel = normalized.substr(kResPrefix.size());
    if (rel.empty() || rel.back() == '/') return;
    EnqueueFilesystemPath(real_root_ / fs::path(rel),
                          std::string(origin) + " -> " + normalized,
                          warn_if_missing);
  }

  void SeedSourceDirectoryLiterals(std::string_view source_dir_name) {
    std::error_code ec;
    const fs::path src_dir = real_root_ / std::string(source_dir_name);
    const fs::file_status st = fs::symlink_status(src_dir, ec);
    if (ec || fs::is_symlink(st) || !fs::is_directory(st)) return;

    auto it = fs::recursive_directory_iterator(
        src_dir, fs::directory_options::skip_permission_denied, ec);
    for (; !ec && it != fs::recursive_directory_iterator(); it.increment(ec)) {
      if (Cancelled()) return;
      const fs::path& path = it->path();
      if (it->is_symlink(ec)) {
        if (it->is_directory(ec)) it.disable_recursion_pending();
        continue;
      }
      if (it->is_directory(ec)) {
        if (path.filename().string().starts_with('.')) {
          it.disable_recursion_pending();
        }
        continue;
      }
      if (!it->is_regular_file(ec)) continue;
      const std::string ext = ToLower(path.extension().string());
      if (!IsSourceExtension(ext)) continue;

      std::string text;
      if (!ReadFileToString(path, &text)) continue;
      ScanSourceLiterals(text,
                         path.lexically_relative(real_root_).generic_string());
    }
  }

  PackDependencyResult Run() {
    while (!queue_.empty()) {
      if (Cancelled()) {
        PackDependencyResult aborted;
        aborted.cancelled = true;
        return aborted;
      }
      const fs::path rel = std::move(queue_.front());
      queue_.pop_front();
      InspectFile(rel);
    }
    if (Cancelled()) {
      PackDependencyResult aborted;
      aborted.cancelled = true;
      return aborted;
    }
    std::sort(files_.begin(), files_.end());
    return PackDependencyResult{std::move(files_), std::move(warnings_), false};
  }

 private:
  bool Cancelled() const {
    return cancel_ && cancel_->load(std::memory_order_relaxed);
  }

  static std::string NormalizeRef(std::string_view raw) {
    std::string out = Trim(raw);
    std::replace(out.begin(), out.end(), '\\', '/');
    return out;
  }

  void WarnOnce(const std::string& message) {
    if (warned_.insert(message).second) {
      warnings_.push_back(message);
    }
  }

  bool IsAllowedRelativePath(const fs::path& rel) const {
    if (rel.empty() || rel == ".") return false;
    bool first = true;
    for (const fs::path& part : rel) {
      const std::string s = part.generic_string();
      if (s.empty() || s == "." || s == "..") return false;
      if (s.starts_with('.')) return false;
      if (first && IsSkippedAtRoot(s)) return false;
      first = false;
    }
    const std::string ext = ToLower(rel.extension().string());
    return !IsSourceExtension(ext);
  }

  // Case-insensitive directory lookup matching model.cc::FindInDirectory.
  static fs::path FindInDirectory(const fs::path& dir,
                                  const fs::path& filename) {
    std::error_code ec;
    const fs::path exact = dir / filename;
    if (fs::exists(exact, ec)) return exact;
    if (!fs::is_directory(dir, ec)) return {};
    const std::string wanted = ToLower(filename.string());
    for (const auto& entry : fs::directory_iterator(dir, ec)) {
      if (ToLower(entry.path().filename().string()) == wanted) {
        return entry.path();
      }
    }
    return {};
  }

  // Matches model.cc::FindTexture search bounded inside real_root_.
  fs::path FindModelDependency(const fs::path& model_dir,
                               std::string_view raw_ref,
                               bool search_texture_dirs) const {
    std::string ref = NormalizeRef(raw_ref);
    if (ref.empty() || ref.starts_with("data:")) return {};
    if (ref.starts_with(kResPrefix)) {
      return real_root_ / fs::path(ref.substr(kResPrefix.size()));
    }
    const fs::path rel_ref(ref);
    if (rel_ref.is_absolute()) return {};

    const fs::path file = rel_ref.filename();
    if (file.empty()) return {};

    const fs::path direct_parent = (model_dir / rel_ref).parent_path();
    if (const fs::path found = FindInDirectory(direct_parent, file);
        !found.empty()) {
      return found;
    }
    if (!search_texture_dirs) return model_dir / rel_ref;

    fs::path dir = model_dir;
    for (int depth = 0; depth < 6 && !dir.empty(); depth++) {
      for (const char* sub :
           {"", "Textures", "textures", "Texture", "texture"}) {
        if (const fs::path found = FindInDirectory(dir / sub, file);
            !found.empty()) {
          return found;
        }
      }
      if (dir == real_root_ || dir == dir.parent_path()) break;
      dir = dir.parent_path();
    }
    return model_dir / rel_ref;
  }

  void EnqueueFilesystemPath(const fs::path& candidate, const std::string& desc,
                             bool warn_if_missing) {
    std::error_code ec;
    const fs::file_status st = fs::symlink_status(candidate, ec);
    if (ec || st.type() == fs::file_type::not_found) {
      if (warn_if_missing) {
        WarnOnce("Referenced asset not found: " + desc);
      }
      return;
    }
    if (fs::is_symlink(st)) {
      WarnOnce("Skipped symlink referenced asset: " + desc);
      return;
    }
    if (!fs::is_regular_file(st)) return;

    const fs::path real_file = fs::weakly_canonical(candidate, ec);
    if (ec) return;
    const fs::path rel = real_file.lexically_relative(real_root_);
    if (!IsAllowedRelativePath(rel)) return;

    const std::string key = rel.generic_string();
    if (visited_.insert(key).second) {
      files_.push_back(rel);
      queue_.push_back(rel);
      if (ToLower(rel.extension().string()) != ".mimport") {
        fs::path sidecar = real_file;
        sidecar += ".mimport";
        EnqueueFilesystemPath(sidecar, key + ".mimport", false);
      }
    }
  }

  void EnqueueResolvedRef(std::string_view base_res, std::string_view raw_ref,
                          const std::string& origin) {
    const std::string clean = NormalizeRef(raw_ref);
    if (clean.empty() || clean.starts_with("mercury://") ||
        clean.starts_with("data:") || clean.starts_with("http://") ||
        clean.starts_with("https://")) {
      return;
    }
    const std::string resolved = UI::ResolveRelativePath(base_res, clean);
    if (resolved.starts_with(kResPrefix)) {
      SeedRes(resolved, origin, true);
    }
  }

  void ScanSourceLiterals(std::string_view text, std::string_view origin) {
    size_t pos = 0;
    while (pos < text.size()) {
      const size_t hit = text.find(kResPrefix, pos);
      if (hit == std::string_view::npos) break;
      size_t end = hit + kResPrefix.size();
      while (end < text.size()) {
        const char c = text[end];
        if (c == '"' || c == '\'' || c == '\n' || c == '\r' || c == '\\' ||
            c == '<' || c == '>' || c == '*' || c == '?') {
          break;
        }
        end++;
      }
      // Only treat it as a literal when closed cleanly by a quote.
      if (end < text.size() && text[end] == '"' &&
          end > hit + kResPrefix.size()) {
        SeedRes(text.substr(hit, end - hit), origin, false);
      }
      pos = end + 1;
    }
  }

  void InspectFile(const fs::path& rel) {
    const fs::path abs_path = real_root_ / rel;
    const std::string rel_generic = rel.generic_string();
    const std::string res_path = std::string(kResPrefix) + rel_generic;
    const std::string ext = ToLower(rel.extension().string());

    if (IsTextMtextExtension(ext)) {
      InspectMtext(abs_path, res_path);
    } else if (ext == ".uxml") {
      InspectUxml(abs_path, res_path);
    } else if (ext == ".uss") {
      InspectUss(abs_path, res_path);
    } else if (ext == ".obj") {
      InspectObj(abs_path, res_path);
    } else if (ext == ".mtl") {
      InspectMtl(abs_path, res_path);
    } else if (ext == ".gltf") {
      InspectGltf(abs_path, res_path);
    } else if (ext == ".dae") {
      InspectDae(abs_path, res_path);
    }
  }

  void CollectMtextVariant(const mtext::Variant& v, const std::string& origin) {
    if (const auto* res = v.Get<mtext::Resource>()) {
      SeedRes(res->path, origin, true);
      return;
    }
    if (const auto* s = v.Get<std::string>()) {
      if (s->starts_with(kResPrefix)) {
        SeedRes(*s, origin, true);
      }
      return;
    }
    if (const auto* arr = v.Get<mtext::Array>()) {
      for (const mtext::Variant& item : *arr) {
        CollectMtextVariant(item, origin);
      }
    }
  }

  void InspectMtext(const fs::path& abs_path, const std::string& origin) {
    mtext::Document doc;
    mtext::ParseError err;
    if (!mtext::LoadFile(abs_path, doc, &err)) return;
    for (const mtext::Section& sec : doc.sections) {
      for (const mtext::Property& p : sec.attributes) {
        CollectMtextVariant(p.value, origin);
      }
      for (const mtext::Property& p : sec.properties) {
        CollectMtextVariant(p.value, origin);
      }
    }
  }

  void CollectStyleTokens(const UI::TokenList& tokens,
                          const std::string& base_res,
                          const std::string& origin) {
    for (const UI::StyleToken& tok : tokens) {
      if (tok.type == UI::StyleToken::Type::kFunction) {
        if (ToLower(tok.text) == "url" && !tok.args.empty()) {
          const UI::StyleToken& arg = tok.args.front();
          if ((arg.type == UI::StyleToken::Type::kString ||
               arg.type == UI::StyleToken::Type::kIdent) &&
              !arg.text.empty()) {
            EnqueueResolvedRef(base_res, arg.text, origin);
          }
        }
        CollectStyleTokens(tok.args, base_res, origin);
      } else if (tok.type == UI::StyleToken::Type::kString &&
                 tok.text.starts_with(kResPrefix)) {
        EnqueueResolvedRef(base_res, tok.text, origin);
      }
    }
  }

  void InspectUxmlNode(const UI::UxmlNode& node, const std::string& base_res,
                       const std::string& origin) {
    for (const std::string& sheet : node.style_sheets) {
      EnqueueResolvedRef(base_res, sheet, origin);
    }
    for (const UI::UxmlAttribute& attr : node.attributes) {
      if (attr.name == "style") {
        for (const UI::StyleDeclaration& decl :
             UI::ParseInlineStyle(attr.value)) {
          CollectStyleTokens(decl.tokens, base_res, origin);
        }
      } else if (attr.name == "src" || attr.value.starts_with(kResPrefix)) {
        EnqueueResolvedRef(base_res, attr.value, origin);
      }
    }
    for (const UI::UxmlNode& child : node.children) {
      InspectUxmlNode(child, base_res, origin);
    }
  }

  void InspectUxml(const fs::path& abs_path, const std::string& base_res) {
    std::string text;
    if (!ReadFileToString(abs_path, &text)) return;
    std::vector<UI::UxmlError> errors;
    auto asset = UI::VisualTreeAsset::Parse(text, base_res, &errors);
    if (!asset) return;
    for (const UI::UxmlTemplateRef& tmpl : asset->templates) {
      EnqueueResolvedRef(base_res, tmpl.src, base_res);
    }
    InspectUxmlNode(asset->root, base_res, base_res);
  }

  void InspectUss(const fs::path& abs_path, const std::string& base_res) {
    std::string text;
    if (!ReadFileToString(abs_path, &text)) return;
    std::vector<UI::StyleParseError> errors;
    auto sheet = UI::StyleSheet::Parse(text, base_res, &errors);
    if (!sheet) return;
    for (const std::string& imp : sheet->imports) {
      EnqueueResolvedRef(base_res, imp, base_res);
    }
    for (const UI::StyleRule& rule : sheet->rules) {
      for (const UI::StyleDeclaration& decl : rule.declarations) {
        CollectStyleTokens(decl.tokens, base_res, base_res);
      }
    }
  }

  void InspectObj(const fs::path& abs_path, const std::string& origin) {
    std::ifstream in(abs_path, std::ios::binary);
    if (!in) return;
    const fs::path model_dir = abs_path.parent_path();
    std::string line;
    while (std::getline(in, line)) {
      if (!line.empty() && line.back() == '\r') line.pop_back();
      const std::string trimmed = Trim(line);
      if (trimmed.size() < 7) continue;
      if (!ToLower(trimmed.substr(0, 6)).starts_with("mtllib") ||
          !std::isspace(static_cast<unsigned char>(trimmed[6]))) {
        continue;
      }
      std::string mtl_ref = Trim(std::string_view(trimmed).substr(6));
      if (mtl_ref.size() >= 2 && mtl_ref.front() == '"' &&
          mtl_ref.back() == '"') {
        mtl_ref = mtl_ref.substr(1, mtl_ref.size() - 2);
      }
      if (mtl_ref.empty()) continue;
      const fs::path target = FindModelDependency(model_dir, mtl_ref, false);
      EnqueueFilesystemPath(target, origin + " -> " + mtl_ref, true);
    }
  }

  static bool IsMtlTextureDirective(std::string_view lower_kw) {
    for (std::string_view kw :
         {"map_ka", "map_kd",        "map_ks",       "map_ke",     "map_ns",
          "map_d",  "map_bump",      "bump",         "disp",       "decal",
          "refl",   "norm",          "map_pr",       "map_pm",     "map_ps",
          "map_ao", "map_roughness", "map_metallic", "map_normal", "map_tr"}) {
      if (lower_kw == kw) return true;
    }
    return false;
  }

  static int MtlOptionArgCount(std::string_view lower_opt) {
    if (lower_opt == "-mm") return 2;
    if (lower_opt == "-o" || lower_opt == "-s" || lower_opt == "-t") return -3;
    for (std::string_view one_arg :
         {"-bm", "-boost", "-blendu", "-blendv", "-cc", "-clamp", "-imfchan",
          "-texres", "-type"}) {
      if (lower_opt == one_arg) return 1;
    }
    return 0;
  }

  static std::string ExtractMtlTextureRef(std::string_view args) {
    size_t i = 0;
    auto skip_ws = [&]() {
      while (i < args.size() &&
             std::isspace(static_cast<unsigned char>(args[i]))) {
        i++;
      }
    };
    auto next_token = [&]() -> std::string_view {
      skip_ws();
      const size_t start = i;
      while (i < args.size() &&
             !std::isspace(static_cast<unsigned char>(args[i]))) {
        i++;
      }
      return args.substr(start, i - start);
    };
    auto looks_number = [](std::string_view tok) {
      if (tok.empty()) return false;
      char* end = nullptr;
      std::string copy(tok);
      std::strtod(copy.c_str(), &end);
      return end == copy.c_str() + copy.size();
    };

    while (i < args.size()) {
      skip_ws();
      if (i >= args.size() || args[i] != '-') break;
      const size_t saved = i;
      const std::string opt = ToLower(next_token());
      const int arg_count = MtlOptionArgCount(opt);
      if (arg_count == 0) {
        i = saved;
        break;
      }
      if (arg_count > 0) {
        for (int k = 0; k < arg_count; k++) (void)next_token();
      } else {
        // Up to 3 numeric arguments for -o / -s / -t.
        for (int k = 0; k < -arg_count; k++) {
          const size_t before = i;
          const std::string_view tok = next_token();
          if (!looks_number(tok)) {
            i = before;
            break;
          }
        }
      }
    }
    std::string rest = Trim(args.substr(i));
    if (rest.size() >= 2 && rest.front() == '"' && rest.back() == '"') {
      rest = rest.substr(1, rest.size() - 2);
    }
    return rest;
  }

  void InspectMtl(const fs::path& abs_path, const std::string& origin) {
    std::ifstream in(abs_path, std::ios::binary);
    if (!in) return;
    const fs::path model_dir = abs_path.parent_path();
    std::string line;
    while (std::getline(in, line)) {
      if (!line.empty() && line.back() == '\r') line.pop_back();
      const std::string trimmed = Trim(line);
      if (trimmed.empty() || trimmed.front() == '#') continue;
      size_t split = 0;
      while (split < trimmed.size() &&
             !std::isspace(static_cast<unsigned char>(trimmed[split]))) {
        split++;
      }
      const std::string directive =
          ToLower(std::string_view(trimmed).substr(0, split));
      if (!IsMtlTextureDirective(directive)) continue;
      const std::string tex_ref =
          ExtractMtlTextureRef(std::string_view(trimmed).substr(split));
      if (tex_ref.empty()) continue;
      const fs::path target = FindModelDependency(model_dir, tex_ref, true);
      EnqueueFilesystemPath(target, origin + " -> " + tex_ref, true);
    }
  }

  void InspectGltf(const fs::path& abs_path, const std::string& origin) {
    std::string text;
    if (!ReadFileToString(abs_path, &text)) return;
    nlohmann::json doc;
    try {
      doc = nlohmann::json::parse(text);
    } catch (const nlohmann::json::exception&) {
      return;
    }
    if (!doc.is_object()) return;
    const fs::path model_dir = abs_path.parent_path();
    auto handle_list = [&](const char* key, bool search_textures) {
      if (!doc.contains(key) || !doc[key].is_array()) return;
      for (const auto& item : doc[key]) {
        if (!item.is_object() || !item.contains("uri") ||
            !item["uri"].is_string()) {
          continue;
        }
        const std::string raw = item["uri"].get<std::string>();
        if (raw.empty() || raw.starts_with("data:")) continue;
        const std::string decoded = PercentDecode(raw).value_or(raw);
        const fs::path target =
            FindModelDependency(model_dir, decoded, search_textures);
        EnqueueFilesystemPath(target, origin + " -> " + decoded, true);
      }
    };
    handle_list("buffers", false);
    handle_list("images", true);
  }

  void InspectDaeNode(tinyxml2::XMLElement* elem, const fs::path& model_dir,
                      const std::string& origin) {
    if (!elem) return;
    if (ToLower(elem->Name()) == "init_from") {
      if (const char* txt = elem->GetText(); txt && *txt) {
        const std::string clean = Trim(txt);
        const std::string decoded = PercentDecode(clean).value_or(clean);
        const fs::path target = FindModelDependency(model_dir, decoded, true);
        EnqueueFilesystemPath(target, origin + " -> " + decoded, true);
      }
    }
    for (tinyxml2::XMLElement* child = elem->FirstChildElement(); child;
         child = child->NextSiblingElement()) {
      InspectDaeNode(child, model_dir, origin);
    }
  }

  void InspectDae(const fs::path& abs_path, const std::string& origin) {
    std::string text;
    if (!ReadFileToString(abs_path, &text)) return;
    tinyxml2::XMLDocument doc;
    if (doc.Parse(text.data(), text.size()) != tinyxml2::XML_SUCCESS) return;
    InspectDaeNode(doc.RootElement(), abs_path.parent_path(), origin);
  }

  fs::path real_root_;
  const std::atomic<bool>* cancel_ = nullptr;
  std::unordered_set<std::string> visited_;
  std::unordered_set<std::string> warned_;
  std::deque<fs::path> queue_;
  std::vector<fs::path> files_;
  std::vector<std::string> warnings_;
};

}  // namespace

PackDependencyResult CollectReferencedProjectFiles(
    const fs::path& project_root, const fs::path& project_file,
    const fs::path& extra_icon, const std::atomic<bool>* cancel) {
  std::error_code ec;
  const fs::path real_root = fs::weakly_canonical(project_root, ec);
  if (ec || real_root.empty() || !fs::is_directory(real_root, ec)) {
    return {};
  }
  DependencyWalker walker(real_root, cancel);
  walker.SeedPath(project_file, "project file");
  if (!extra_icon.empty()) {
    const std::string icon_str = extra_icon.generic_string();
    if (icon_str.starts_with(kResPrefix)) {
      walker.SeedRes(icon_str, "package icon", true);
    } else {
      walker.SeedPath(extra_icon, "package icon");
    }
  }
  std::string source_dir = "src";
  if (auto project = Project::Load(project_file)) {
    source_dir = project->GetLayout().source_dir;
  } else if (fs::is_directory(real_root / "Source", ec)) {
    source_dir = "Source";
  }
  walker.SeedSourceDirectoryLiterals(source_dir);
  return walker.Run();
}

}  // namespace Mercury
