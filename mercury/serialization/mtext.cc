// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#include "mtext.h"

#include <algorithm>
#include <charconv>
#include <cmath>
#include <format>
#include <optional>
#include <sstream>
#include <system_error>
#include <vector>

#include "os/filesystem.h"
#include "version.h"

namespace Mercury::mtext {

// ---------------------------------------------------------------- Variant ---

std::optional<bool> Variant::ToBool() const {
  if (auto v = Get<bool>()) return *v;
  if (auto v = Get<int64_t>()) return *v != 0;
  return std::nullopt;
}

std::optional<int64_t> Variant::ToInt() const {
  if (auto v = Get<int64_t>()) return *v;
  if (auto v = Get<double>()) return static_cast<int64_t>(std::llround(*v));
  if (auto v = Get<bool>()) return *v ? 1 : 0;
  return std::nullopt;
}

std::optional<double> Variant::ToFloat() const {
  if (auto v = Get<double>()) return *v;
  if (auto v = Get<int64_t>()) return static_cast<double>(*v);
  return std::nullopt;
}

std::optional<std::string> Variant::ToString() const {
  if (auto v = Get<std::string>()) return *v;
  return std::nullopt;
}

const char* TypeName(Variant::Type type) {
  switch (type) {
    case Variant::Type::kNil:
      return "null";
    case Variant::Type::kBool:
      return "bool";
    case Variant::Type::kInt:
      return "int";
    case Variant::Type::kFloat:
      return "float";
    case Variant::Type::kString:
      return "string";
    case Variant::Type::kVector2:
      return "Vector2";
    case Variant::Type::kVector3:
      return "Vector3";
    case Variant::Type::kColor:
      return "Color";
    case Variant::Type::kNodePath:
      return "NodePath";
    case Variant::Type::kExtResource:
      return "ExtResource";
    case Variant::Type::kResource:
      return "Resource";
    case Variant::Type::kArray:
      return "Array";
  }
  return "unknown";
}

// ----------------------------------------------------------- PropertyList ---

const Variant* PropertyList::Get(std::string_view key) const {
  for (const auto& item : items_) {
    if (item.key == key) return &item.value;
  }
  return nullptr;
}

Variant* PropertyList::Get(std::string_view key) {
  for (auto& item : items_) {
    if (item.key == key) return &item.value;
  }
  return nullptr;
}

void PropertyList::Set(std::string_view key, Variant value) {
  if (auto existing = Get(key)) {
    *existing = std::move(value);
    return;
  }
  items_.push_back(Property{std::string(key), std::move(value)});
}

bool PropertyList::Remove(std::string_view key) {
  for (auto it = items_.begin(); it != items_.end(); ++it) {
    if (it->key == key) {
      items_.erase(it);
      return true;
    }
  }
  return false;
}

std::string PropertyList::GetString(std::string_view key,
                                    std::string_view fallback) const {
  if (auto v = Get(key)) {
    if (auto s = v->Get<std::string>()) return *s;
  }
  return std::string(fallback);
}

int64_t PropertyList::GetInt(std::string_view key, int64_t fallback) const {
  if (auto v = Get(key)) return v->ToInt().value_or(fallback);
  return fallback;
}

double PropertyList::GetFloat(std::string_view key, double fallback) const {
  if (auto v = Get(key)) return v->ToFloat().value_or(fallback);
  return fallback;
}

bool PropertyList::GetBool(std::string_view key, bool fallback) const {
  if (auto v = Get(key)) return v->ToBool().value_or(fallback);
  return fallback;
}

// --------------------------------------------------------------- Document ---

Section& Document::Add(std::string tag) {
  sections.push_back(Section{std::move(tag)});
  return sections.back();
}

const Section* Document::Find(std::string_view tag) const {
  for (const auto& section : sections) {
    if (section.tag == tag) return &section;
  }
  return nullptr;
}

Section* Document::Find(std::string_view tag) {
  for (auto& section : sections) {
    if (section.tag == tag) return &section;
  }
  return nullptr;
}

std::vector<const Section*> Document::FindAll(std::string_view tag) const {
  std::vector<const Section*> found;
  for (const auto& section : sections) {
    if (section.tag == tag) found.push_back(&section);
  }
  return found;
}

std::string ParseError::ToString() const {
  return std::format("{}:{}: {}", line, column, message);
}

// --------------------------------------------------------------- Key specs --

namespace {

bool HasKey(const std::vector<std::string_view>& keys, std::string_view key) {
  return std::find(keys.begin(), keys.end(), key) != keys.end();
}

}  // namespace

std::string KeyIssue::Message() const {
  switch (kind) {
    case Kind::kUnknownAttribute:
      return std::format("unknown key \"{}\" on [[{}]] at line {}", key, tag,
                         line);
    case Kind::kUnknownProperty:
      return std::format("unknown key \"{}\" in [{}.props] at line {}", key,
                         tag, line);
    case Kind::kMisplacedProperty:
      return std::format(
          "key \"{}\" belongs on the [[{}]] section line, not "
          "in [{}.props] (line {})",
          key, tag, tag, line);
    case Kind::kMisplacedAttribute:
      return std::format(
          "key \"{}\" belongs in [{}.props], not on the "
          "[[{}]] section line (line {})",
          key, tag, tag, line);
  }
  return {};
}

std::vector<KeyIssue> CheckKeys(const Section& section, const KeySpec& spec) {
  std::vector<KeyIssue> issues;
  for (const auto& attribute : section.attributes) {
    if (HasKey(spec.attributes, attribute.key)) continue;
    if (HasKey(spec.properties, attribute.key)) {
      issues.push_back({KeyIssue::Kind::kMisplacedAttribute, section.line,
                        attribute.key, section.tag});
    } else {
      issues.push_back({KeyIssue::Kind::kUnknownAttribute, section.line,
                        attribute.key, section.tag});
    }
  }
  if (spec.open_properties) return issues;
  for (const auto& property : section.properties) {
    if (HasKey(spec.properties, property.key)) continue;
    if (HasKey(spec.attributes, property.key)) {
      issues.push_back({KeyIssue::Kind::kMisplacedProperty, section.line,
                        property.key, section.tag});
    } else {
      issues.push_back({KeyIssue::Kind::kUnknownProperty, section.line,
                        property.key, section.tag});
    }
  }
  return issues;
}

void AcceptMisplacedKeys(Section& section, const KeySpec& spec) {
  for (std::string_view key : spec.attributes) {
    if (section.attributes.Has(key)) continue;
    if (const Variant* value = section.properties.Get(key)) {
      section.attributes.Set(key, *value);
    }
  }
  if (spec.open_properties) return;
  for (std::string_view key : spec.properties) {
    if (section.properties.Has(key)) continue;
    if (const Variant* value = section.attributes.Get(key)) {
      section.properties.Set(key, *value);
    }
  }
}

const Variant* FindKey(const Section& section, std::string_view key,
                       bool* in_properties) {
  if (const Variant* value = section.attributes.Get(key)) {
    if (in_properties) *in_properties = false;
    return value;
  }
  if (const Variant* value = section.properties.Get(key)) {
    if (in_properties) *in_properties = true;
    return value;
  }
  return nullptr;
}

std::string GetStringKey(const Section& section, std::string_view key,
                         std::string_view fallback) {
  if (const Variant* value = FindKey(section, key)) {
    if (auto text = value->Get<std::string>()) return *text;
  }
  return std::string(fallback);
}

double GetFloatKey(const Section& section, std::string_view key,
                   double fallback) {
  if (const Variant* value = FindKey(section, key)) {
    return value->ToFloat().value_or(fallback);
  }
  return fallback;
}

int64_t GetIntKey(const Section& section, std::string_view key,
                  int64_t fallback) {
  if (const Variant* value = FindKey(section, key)) {
    return value->ToInt().value_or(fallback);
  }
  return fallback;
}

bool GetBoolKey(const Section& section, std::string_view key, bool fallback) {
  if (const Variant* value = FindKey(section, key)) {
    return value->ToBool().value_or(fallback);
  }
  return fallback;
}

namespace {

// Shortest text that reads back as the same float. Values that came from a
// float field are printed at float precision, so 0.45f stays "0.45".
std::string FormatNumber(double value) {
  if (std::isinf(value)) return value > 0 ? "inf" : "-inf";
  if (std::isnan(value)) return "0.0";
  if (value == 0.0) value = 0.0;  // "-0" would read back as the integer 0
  char buffer[64];
  std::to_chars_result result;
  const float as_float = static_cast<float>(value);
  if (static_cast<double>(as_float) == value) {
    result = std::to_chars(buffer, buffer + sizeof(buffer), as_float);
  } else {
    result = std::to_chars(buffer, buffer + sizeof(buffer), value);
  }
  return std::string(buffer, result.ptr);
}

std::string FormatFloat(double value) {
  std::string text = FormatNumber(value);
  // Keep a decimal point so the value reads back as a float, not an int.
  if (text.find_first_of(".einf") == std::string::npos) text += ".0";
  return text;
}

}  // namespace

namespace {

std::string TomlQuote(std::string_view s) {
  std::string out = "\"";
  for (char c : s) {
    switch (c) {
      case '"':
        out += "\\\"";
        break;
      case '\\':
        out += "\\\\";
        break;
      case '\b':
        out += "\\b";
        break;
      case '\t':
        out += "\\t";
        break;
      case '\n':
        out += "\\n";
        break;
      case '\f':
        out += "\\f";
        break;
      case '\r':
        out += "\\r";
        break;
      default:
        if (static_cast<unsigned char>(c) < 0x20 ||
            static_cast<unsigned char>(c) == 0x7f) {
          out +=
              std::format("\\u{:04x}",
                          static_cast<unsigned>(static_cast<unsigned char>(c)));
        } else {
          out.push_back(c);
        }
    }
  }
  out += "\"";
  return out;
}

bool TomlBareKey(std::string_view key) {
  if (key.empty()) return false;
  for (char c : key) {
    if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
          (c >= '0' && c <= '9') || c == '_' || c == '-')) {
      return false;
    }
  }
  return true;
}

std::string TomlKey(std::string_view key) {
  if (TomlBareKey(key)) return std::string(key);
  return TomlQuote(key);
}

std::string WriteTomlValue(const Variant& value) {
  switch (value.GetType()) {
    case Variant::Type::kNil:
      return "{ nil = true }";
    case Variant::Type::kBool:
      return *value.Get<bool>() ? "true" : "false";
    case Variant::Type::kInt:
      return std::to_string(*value.Get<int64_t>());
    case Variant::Type::kFloat:
      return FormatFloat(*value.Get<double>());
    case Variant::Type::kString:
      return TomlQuote(*value.Get<std::string>());
    case Variant::Type::kVector2: {
      auto v = *value.Get<glm::vec2>();
      return std::format("{{ vec2 = [{}, {}] }}", FormatFloat(v.x),
                         FormatFloat(v.y));
    }
    case Variant::Type::kVector3: {
      auto v = *value.Get<glm::vec3>();
      return std::format("{{ vec3 = [{}, {}, {}] }}", FormatFloat(v.x),
                         FormatFloat(v.y), FormatFloat(v.z));
    }
    case Variant::Type::kColor: {
      auto c = value.Get<Color>()->rgba;
      return std::format("{{ color = [{}, {}, {}, {}] }}", FormatFloat(c.r),
                         FormatFloat(c.g), FormatFloat(c.b), FormatFloat(c.a));
    }
    case Variant::Type::kNodePath:
      return std::format("{{ path = {} }}",
                         TomlQuote(value.Get<NodePath>()->path));
    case Variant::Type::kExtResource:
      return std::format("{{ ext = {} }}",
                         TomlQuote(value.Get<ExtResource>()->id));
    case Variant::Type::kResource:
      return std::format("{{ res = {} }}",
                         TomlQuote(value.Get<Resource>()->path));
    case Variant::Type::kArray: {
      std::string out = "[";
      const auto& items = *value.Get<Array>();
      for (size_t i = 0; i < items.size(); i++) {
        if (i > 0) out += ", ";
        out += WriteTomlValue(items[i]);
      }
      return out + "]";
    }
  }
  return "{ nil = true }";
}

std::string WriteTomlDocument(const Document& document) {
  std::string out;
  if (document.sections.empty()) return out;
  // Canonical output, so write(parse(write(doc))) == write(doc): the header
  // first, then the remaining sections grouped by tag in alphabetical order
  // (matching the reader, which walks a sorted table), each tag's sections in
  // their original order, and keys sorted.
  auto sorted = [](const PropertyList& list) {
    std::vector<const Property*> items;
    for (const auto& item : list) items.push_back(&item);
    std::sort(
        items.begin(), items.end(),
        [](const Property* a, const Property* b) { return a->key < b->key; });
    return items;
  };
  auto write_section = [&](const Section& section, bool header) {
    out += header ? "[" + TomlKey(section.tag) + "]\n"
                  : "[[" + TomlKey(section.tag) + "]]\n";
    if (header) {
      // Every file records its format version and the editor that wrote it.
      out += "format = 2\n";
      out += "editor_version = " + TomlQuote(MERCURY_VERSION_STRING) + "\n";
    }
    for (const Property* attribute : sorted(section.attributes)) {
      if (header &&
          (attribute->key == "format" || attribute->key == "editor_version")) {
        continue;  // rewritten above with the current values
      }
      out += TomlKey(attribute->key) + " = " +
             WriteTomlValue(attribute->value) + "\n";
    }
    if (!section.properties.empty()) {
      out += "[" + TomlKey(section.tag) + ".props]\n";
      for (const Property* property : sorted(section.properties)) {
        out += TomlKey(property->key) + " = " +
               WriteTomlValue(property->value) + "\n";
      }
    }
  };
  // The first section is the header ([tag]); the rest become [[tag]] entries.
  write_section(document.sections.front(), true);
  std::vector<const Section*> remaining;
  for (size_t i = 1; i < document.sections.size(); i++) {
    remaining.push_back(&document.sections[i]);
  }
  std::stable_sort(
      remaining.begin(), remaining.end(),
      [](const Section* a, const Section* b) { return a->tag < b->tag; });
  for (const Section* section : remaining) {
    out += "\n";
    write_section(*section, false);
  }
  return out;
}

}  // namespace

// ----------------------------------------------------------------- Writer ---

std::string WriteValue(const Variant& value) { return WriteTomlValue(value); }

std::string Write(const Document& document) {
  return WriteTomlDocument(document);
}

bool SaveFile(const std::filesystem::path& path, const Document& document) {
  return os::WriteFileAtomic(path, WriteTomlDocument(document));
}

bool UpgradeDocument(Document& document) {
  const auto format =
      document.sections.empty()
          ? int64_t{0}
          : document.sections.front().attributes.GetInt("format", 0);
  switch (format) {
    // Migrations for future format versions go here.
    default:
      return true;
  }
}

}  // namespace Mercury::mtext
