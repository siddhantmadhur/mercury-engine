// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#include "uxml.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdlib>
#include <set>
#include <sstream>

#include "debugger/debugger.h"
#include "ui/controls.h"
#include "ui/resources.h"

namespace Mercury::UI {

namespace {

std::string UnwrapUrl(std::string_view raw) {
  std::string_view s = raw;
  while (!s.empty() && std::isspace(static_cast<unsigned char>(s.front()))) {
    s.remove_prefix(1);
  }
  while (!s.empty() && std::isspace(static_cast<unsigned char>(s.back()))) {
    s.remove_suffix(1);
  }
  if (s.size() >= 5 && s.starts_with("url(") && s.back() == ')') {
    s = s.substr(4, s.size() - 5);
    while (!s.empty() && std::isspace(static_cast<unsigned char>(s.front()))) {
      s.remove_prefix(1);
    }
    while (!s.empty() && std::isspace(static_cast<unsigned char>(s.back()))) {
      s.remove_suffix(1);
    }
    if (s.size() >= 2 && ((s.front() == '"' && s.back() == '"') ||
                          (s.front() == '\'' && s.back() == '\''))) {
      s = s.substr(1, s.size() - 2);
    }
  }
  return std::string(s);
}

mtext::Variant ConvertAttribute(const UxmlAttributeDescription* desc,
                                std::string_view value, std::string_view base) {
  if (!desc) return std::string(value);
  switch (desc->type) {
    case FieldType::kBool: {
      std::string v(value);
      std::transform(v.begin(), v.end(), v.begin(),
                     [](unsigned char c) { return std::tolower(c); });
      return v == "true" || v == "1";
    }
    case FieldType::kInt:
      return static_cast<int64_t>(
          std::strtoll(std::string(value).c_str(), nullptr, 10));
    case FieldType::kFloat: {
      // strtod accepts "nan" and "inf"; letting either into the layout would
      // later become an undefined float-to-int conversion.
      const double parsed = std::strtod(std::string(value).c_str(), nullptr);
      return std::isfinite(parsed) ? parsed : 0.0;
    }
    case FieldType::kColor:
      if (auto c = ParseColor(value)) return mtext::Color{c->rgba};
      return std::string(value);
    case FieldType::kAsset: {
      std::string v = UnwrapUrl(value);
      return mtext::Resource{ResolveRelativePath(base, v)};
    }
    default:
      return std::string(value);
  }
}

constexpr int kMaxCloneDepth = 128;
constexpr size_t kMaxCloneElements = 100000;

// Shared by one CloneTree call and every template it instantiates, so a
// malicious document cannot multiply depth or element count through
// <ui:Instance> chains.
struct CloneContext {
  std::set<std::string> instantiating;  // asset paths on the stack
  size_t elements = 0;
  bool limit_reported = false;
};

void CloneNode(const UxmlNode& node, VisualElement* parent,
               UIResources& resources, const VisualTreeAsset& asset,
               CloneContext& context, int depth);

void CloneTreeImpl(const VisualTreeAsset& asset, VisualElement* target,
                   UIResources& resources, CloneContext& context, int depth) {
  if (depth > kMaxCloneDepth) {
    if (!context.limit_reported) {
      PDebug::warn("UI: {}: templates are nested too deeply", asset.path);
      context.limit_reported = true;
    }
    return;
  }
  const bool tracked = !asset.path.empty();
  if (tracked && !context.instantiating.insert(asset.path).second) {
    PDebug::warn("UI: {}: template instantiates itself", asset.path);
    return;
  }
  for (const auto& sheet : asset.root.style_sheets) {
    target->AddStyleSheet(
        resources.LoadStyleSheet(ResolveRelativePath(asset.path, sheet)));
  }
  for (const auto& child : asset.root.children) {
    CloneNode(child, target, resources, asset, context, depth);
  }
  if (tracked) context.instantiating.erase(asset.path);
}

void CloneNode(const UxmlNode& node, VisualElement* parent,
               UIResources& resources, const VisualTreeAsset& asset,
               CloneContext& context, int depth) {
  if (depth > kMaxCloneDepth || context.elements >= kMaxCloneElements) {
    if (!context.limit_reported) {
      PDebug::warn("UI: {}: template is too large to instantiate", asset.path);
      context.limit_reported = true;
    }
    return;
  }
  context.elements++;
  auto& registry = UxmlFactoryRegistry::Instance();
  if (node.type == "Instance") {
    const std::string* name = node.FindAttribute("template");
    const UxmlTemplateRef* ref = name ? asset.FindTemplate(*name) : nullptr;
    auto container = std::make_unique<TemplateContainer>();
    container->uxmlSource = &node;
    if (ref) {
      container->templateId = ref->name;
      if (auto tree =
              resources.LoadUxml(ResolveRelativePath(asset.path, ref->src))) {
        CloneTreeImpl(*tree, container.get(), resources, context, depth + 1);
      }
    } else {
      PDebug::warn("UI: {}:{}: no <Template> named \"{}\"", asset.path,
                   node.line, name ? *name : "");
    }
    const UxmlTypeInfo* info = registry.Find("TemplateContainer");
    const bool has_cooked_inline = !node.inline_style.empty();
    for (const auto& a : node.attributes) {
      if (a.name == "template") continue;
      if (has_cooked_inline && a.name == "style") continue;
      ApplyUxmlAttribute(container.get(), info, a.name, a.value, asset.path);
    }
    for (const auto& td : node.inline_style) {
      if (td.kind == TypedStyleDeclaration::Kind::kValue) {
        container->style().Set(td.id, td.value);
      } else if (td.kind == TypedStyleDeclaration::Kind::kInitial) {
        container->style().Set(td.id, DefaultStyleValue(td.id));
      }
    }
    for (const auto& o : node.overrides) {
      if (o.element_name.empty()) continue;
      container->Query<VisualElement>(o.element_name)
          .ForEach([&](VisualElement* e) {
            const UxmlTypeInfo* type = registry.Find(e->typeName());
            for (const auto& a : o.attributes) {
              ApplyUxmlAttribute(e, type, a.name, a.value, asset.path);
            }
          });
    }
    for (const auto& sheet : node.style_sheets) {
      container->AddStyleSheet(
          resources.LoadStyleSheet(ResolveRelativePath(asset.path, sheet)));
    }
    parent->Add(std::move(container));
    return;
  }

  const UxmlTypeInfo* info = registry.Find(node.type);
  std::unique_ptr<VisualElement> element;
  if (info) {
    element = info->create();
  } else {
    PDebug::warn("UI: {}:{}: unknown element type \"{}\"", asset.path,
                 node.line, node.type);
    element = std::make_unique<VisualElement>();
  }
  element->uxmlSource = &node;
  const bool has_cooked_inline = !node.inline_style.empty();
  for (const auto& a : node.attributes) {
    if (has_cooked_inline && a.name == "style") continue;
    ApplyUxmlAttribute(element.get(), info, a.name, a.value, asset.path);
  }
  for (const auto& td : node.inline_style) {
    if (td.kind == TypedStyleDeclaration::Kind::kValue) {
      element->style().Set(td.id, td.value);
    } else if (td.kind == TypedStyleDeclaration::Kind::kInitial) {
      element->style().Set(td.id, DefaultStyleValue(td.id));
    }
  }
  for (const auto& sheet : node.style_sheets) {
    element->AddStyleSheet(
        resources.LoadStyleSheet(ResolveRelativePath(asset.path, sheet)));
  }
  for (const auto& b : node.bindings) {
    element->SetBinding(b.property, DataBinding{b.data_source_path, b.mode});
  }
  VisualElement* raw = parent->Add(std::move(element));
  // The insert is refused when it would nest too deeply; the element is gone
  // then, so there is nothing to put the children into.
  if (!raw) return;
  for (const auto& child : node.children)
    CloneNode(child, raw, resources, asset, context, depth + 1);
}

}  // namespace

const std::string* UxmlNode::FindAttribute(std::string_view name) const {
  for (const auto& a : attributes) {
    if (a.name == name) return &a.value;
  }
  return nullptr;
}

void UxmlNode::SetAttribute(std::string_view name, std::string value) {
  for (auto& a : attributes) {
    if (a.name == name) {
      a.value = std::move(value);
      return;
    }
  }
  attributes.push_back({std::string(name), std::move(value)});
}

void UxmlNode::RemoveAttribute(std::string_view name) {
  std::erase_if(attributes,
                [&](const UxmlAttribute& a) { return a.name == name; });
}

void VisualTreeAsset::CloneTree(VisualElement* target,
                                UIResources& resources) const {
  CloneContext context;
  CloneTreeImpl(*this, target, resources, context, 0);
}

std::unique_ptr<VisualElement> VisualTreeAsset::Instantiate(
    UIResources& resources) const {
  auto container = std::make_unique<TemplateContainer>();
  container->templateId = path;
  CloneTree(container.get(), resources);
  return container;
}

const UxmlTemplateRef* VisualTreeAsset::FindTemplate(
    std::string_view name) const {
  for (const auto& t : templates) {
    if (t.name == name) return &t;
  }
  return nullptr;
}

UxmlFactoryRegistry& UxmlFactoryRegistry::Instance() {
  static UxmlFactoryRegistry registry;
  return registry;
}

UxmlFactoryRegistry::UxmlFactoryRegistry() { RegisterBuiltinControls(*this); }

void UxmlFactoryRegistry::Register(UxmlTypeInfo info) {
  for (auto& existing : types_) {
    if (existing.name == info.name) {
      existing = std::move(info);
      return;
    }
  }
  types_.push_back(std::move(info));
}

const UxmlTypeInfo* UxmlFactoryRegistry::Find(std::string_view name) const {
  for (const auto& t : types_) {
    if (t.name == name) return &t;
  }
  return nullptr;
}

std::vector<const UxmlTypeInfo*> UxmlFactoryRegistry::Types() const {
  std::vector<const UxmlTypeInfo*> out;
  for (const auto& t : types_) out.push_back(&t);
  return out;
}

std::vector<UxmlAttributeDescription> VisualElementAttributes() {
  using F = FieldType;
  return {
      {"name", F::kString, "", {}, "", "Used by #name selectors and Q()"},
      {"class", F::kString, "", {}, "", "Space-separated USS classes"},
      {"style", F::kString, "", {}, "", "Inline USS declarations"},
      {"picking-mode",
       F::kEnum,
       "Position",
       {"Position", "Ignore"},
       "",
       "Ignore lets pointer events pass through"},
      {"tooltip", F::kString, ""},
      {"focusable", F::kBool, "false"},
      {"tabindex", F::kInt, "0"},
      {"enabled", F::kBool, "true"},
      {"data-source-path", F::kString, "", {}, "", "Prefix for bindings below"},
  };
}

bool ApplyUxmlAttribute(VisualElement* element, const UxmlTypeInfo* type,
                        std::string_view name, std::string_view value,
                        std::string_view base_path) {
  if (name.starts_with("xmlns") || name == "editor-extension-mode" ||
      name == "view-data-key" || name == "content-container") {
    return true;
  }
  if (name == "class") {
    std::istringstream in{std::string(value)};
    std::string cls;
    while (in >> cls) element->AddToClassList(cls);
    return true;
  }
  if (name == "style") {
    // Inline styles are pre-parsed into UxmlNode::inline_style at cook time
    // and applied directly by CloneNode().
    return true;
  }
  if (name == "binding-path") {
    // Unity's editor-only binding; here it becomes a runtime binding of the
    // element's value (or text).
    const char* property = element->GetProperty("value") ? "value" : "text";
    element->SetBinding(property, DataBinding{std::string(value)});
    return true;
  }
  const UxmlAttributeDescription* desc = nullptr;
  if (type) {
    for (const auto& a : type->attributes) {
      if (a.name == name) desc = &a;
    }
  }
  const std::string property =
      desc && !desc->property.empty() ? desc->property : std::string(name);
  return element->SetProperty(property,
                              ConvertAttribute(desc, value, base_path));
}

}  // namespace Mercury::UI
