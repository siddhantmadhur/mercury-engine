// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#include "input/input_actions_codegen.h"

#include <cstddef>
#include <format>
#include <iterator>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace Mercury {

namespace {

constexpr bool IsAsciiDigit(unsigned char c) { return c >= '0' && c <= '9'; }

constexpr bool IsAsciiAlpha(unsigned char c) {
  return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z');
}

constexpr bool IsAsciiAlphanumeric(unsigned char c) {
  return IsAsciiAlpha(c) || IsAsciiDigit(c);
}

constexpr char ToAsciiUpper(unsigned char c) {
  if (c >= 'a' && c <= 'z') return static_cast<char>(c - 'a' + 'A');
  return static_cast<char>(c);
}

constexpr bool IsAsciiControl(unsigned char c) {
  return c <= 0x1F || c == 0x7F;
}

// Keeps an arbitrary path from terminating a generated '//' comment and
// injecting C++ declarations after it.
std::string SanitizeComment(std::string_view text) {
  std::string out;
  out.reserve(text.size());
  for (std::size_t i = 0; i < text.size(); ++i) {
    const auto b = static_cast<unsigned char>(text[i]);
    if (IsAsciiControl(b)) {
      out.push_back(' ');
    } else if (b == 0xC2 && i + 1 < text.size()) {
      const auto next = static_cast<unsigned char>(text[i + 1]);
      if (next >= 0x80 && next <= 0x9F) {
        out.push_back(' ');
        ++i;
      } else {
        out.push_back(static_cast<char>(b));
      }
    } else {
      out.push_back(static_cast<char>(b));
    }
  }
  return out;
}

std::string Quote(std::string_view text) {
  std::string out;
  out.reserve(text.size() + 2);
  out.push_back('"');
  for (std::size_t i = 0; i < text.size(); ++i) {
    const auto b = static_cast<unsigned char>(text[i]);
    switch (b) {
      case '"':
        out.append("\\\"");
        break;
      case '\\':
        out.append("\\\\");
        break;
      case '\n':
        out.append("\\n");
        break;
      case '\r':
        out.append("\\r");
        break;
      case '\t':
        out.append("\\t");
        break;
      default:
        if (IsAsciiControl(b)) {
          std::format_to(std::back_inserter(out), "\\{:03o}", b);
        } else if (b == 0xC2 && i + 1 < text.size()) {
          const auto next = static_cast<unsigned char>(text[i + 1]);
          if (next >= 0x80 && next <= 0x9F) {
            std::format_to(std::back_inserter(out), "\\{:03o}\\{:03o}", b,
                           next);
            ++i;
          } else {
            out.push_back(static_cast<char>(b));
          }
        } else {
          out.push_back(static_cast<char>(b));
        }
        break;
    }
  }
  out.push_back('"');
  return out;
}

}  // namespace

std::string InputActionIdentifier(std::string_view name) {
  std::string out;
  out.reserve(name.size());
  bool upper = true;
  for (char raw : name) {
    const auto b = static_cast<unsigned char>(raw);
    if (!IsAsciiAlphanumeric(b) && b != '_') {
      upper = true;
      continue;
    }
    const char ch = upper ? ToAsciiUpper(b) : static_cast<char>(b);
    out.push_back(ch);
    upper = false;
  }
  if (out.empty()) {
    return "Default";
  }
  if (IsAsciiDigit(static_cast<unsigned char>(out[0]))) {
    out.insert(out.begin(), '_');
  }
  return out;
}

InputActionsSource GenerateInputActionsCpp(const InputActionsDesc& desc,
                                           std::string_view class_name,
                                           std::string_view source_path) {
  std::vector<std::string> errors;
  const std::string type_name = InputActionIdentifier(class_name);
  const std::string clean_source_path = SanitizeComment(source_path);

  // Map identifier -> its actions in map order.
  std::vector<std::pair<std::string, std::vector<const InputActionDesc*>>> maps;
  std::unordered_map<std::string, std::string> map_names;
  for (const std::string& map : desc.maps) {
    std::string id = InputActionIdentifier(map);
    if (id == type_name) {
      errors.push_back(std::format("map \"{}\" collides with class name {}",
                                   map, type_name));
      continue;
    }
    if (const auto it = map_names.find(id); it != map_names.end()) {
      errors.push_back(std::format("maps \"{}\" and \"{}\" are both {}",
                                   it->second, map, id));
      continue;
    }
    map_names.emplace(id, map);
    maps.push_back({std::move(id), {}});
  }

  for (const InputActionDesc& action : desc.actions) {
    const std::string id = InputActionIdentifier(action.map);
    for (auto& [map_id, actions] : maps) {
      if (map_id == id && map_names[map_id] == action.map) {
        actions.push_back(&action);
      }
    }
  }

  using ActionEntries = std::vector<std::pair<std::string, std::string>>;
  std::vector<std::pair<std::string_view, ActionEntries>> unique_actions;
  unique_actions.reserve(maps.size());
  for (const auto& [map_id, actions] : maps) {
    std::unordered_set<std::string> action_ids;
    ActionEntries entries;
    for (const InputActionDesc* action : actions) {
      std::string id = InputActionIdentifier(action->name);
      if (id == "Enable" || id == "Disable") {
        errors.push_back(std::format(
            "action \"{}\" in \"{}\" collides with generated {}() method",
            action->name, action->map, id));
        continue;
      }
      if (!action_ids.insert(id).second) {
        errors.push_back(
            std::format("two actions in \"{}\" are both {}", action->map, id));
        continue;
      }
      std::string full_name =
          action->map.empty() ? action->name
                              : std::format("{}/{}", action->map, action->name);
      entries.emplace_back(std::move(id), std::move(full_name));
    }
    unique_actions.emplace_back(map_id, std::move(entries));
  }

  std::string s;
  auto out = std::back_inserter(s);
  s.append(
      "// This Source Code Form is subject to the terms of the Mozilla Public\n"
      "// License, v. 2.0. If a copy of the MPL was not distributed with this\n"
      "// file, You can obtain one at https://mozilla.org/MPL/2.0/.\n\n");
  std::format_to(out, "// Generated by Mercury from {}. Do not edit.\n",
                 clean_source_path);
  s.append("#pragma once\n\n");
  s.append("#include <string_view>\n\n");
  s.append("#include \"input/input_actions.h\"\n\n");
  std::format_to(out, "struct {} {{\n", type_name);

  for (const auto& [map_id, entries] : unique_actions) {
    std::format_to(out, "  struct {}Actions {{\n", map_id);
    for (const auto& [action_id, _] : entries) {
      std::format_to(out, "    Mercury::InputAction* {};\n", action_id);
    }
    const std::string quoted_map = Quote(map_names[std::string(map_id)]);
    s.push_back('\n');
    std::format_to(
        out,
        "    void Enable(Mercury::InputActionAsset& asset) const {{\n"
        "      asset.EnableMap({});\n"
        "    }}\n",
        quoted_map);
    std::format_to(
        out,
        "    void Disable(Mercury::InputActionAsset& asset) const {{\n"
        "      asset.DisableMap({});\n"
        "    }}\n",
        quoted_map);
    std::format_to(out, "  }} {};\n\n", map_id);
  }

  bool wrote_constexpr = false;
  for (const auto& [map_id, entries] : unique_actions) {
    for (const auto& [action_id, full_name] : entries) {
      const std::string quoted_full = Quote(full_name);
      std::format_to(out, "  static constexpr std::string_view k{}{} = {};\n",
                     map_id, action_id, quoted_full);
      wrote_constexpr = true;
    }
  }
  if (wrote_constexpr) {
    s.push_back('\n');
  }

  if (unique_actions.empty()) {
    std::format_to(out, "  explicit {}(Mercury::InputActionAsset&) {{}}\n",
                   type_name);
  } else {
    std::format_to(out, "  explicit {}(Mercury::InputActionAsset& asset)",
                   type_name);
    for (std::size_t idx = 0; idx < unique_actions.size(); ++idx) {
      const auto& [map_id, entries] = unique_actions[idx];
      s.append(idx == 0 ? "\n      : " : ",\n        ");
      std::format_to(out, "{}{{", map_id);
      for (std::size_t action_idx = 0; action_idx < entries.size();
           ++action_idx) {
        if (action_idx > 0) {
          s.append(", ");
        }
        const std::string quoted_full = Quote(entries[action_idx].second);
        std::format_to(out, "asset.Find({})", quoted_full);
      }
      s.push_back('}');
    }
    s.append(" {}\n");
  }
  s.append("};\n");

  return InputActionsSource{std::move(s), std::move(errors)};
}

}  // namespace Mercury
