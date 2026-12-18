// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#include "binding.h"

#include <charconv>
#include <cmath>
#include <format>

#include "scripting/reflection.h"
#include "scripting/safe_refs.h"
#include "ui/visual_element.h"

namespace Mercury::UI {

namespace {

std::string FormatNumber(double v) {
  if (std::abs(v - std::round(v)) < 1e-6 && std::abs(v) < 1e15) {
    return std::format("{}", static_cast<int64_t>(std::round(v)));
  }
  std::string s = std::format("{:.3f}", v);
  while (!s.empty() && s.back() == '0') s.pop_back();
  if (!s.empty() && s.back() == '.') s.pop_back();
  return s;
}

std::string_view TrimAsciiSpace(std::string_view text) {
  while (!text.empty() && (text.front() == ' ' || text.front() == '\t' ||
                           text.front() == '\r' || text.front() == '\n')) {
    text.remove_prefix(1);
  }
  while (!text.empty() && (text.back() == ' ' || text.back() == '\t' ||
                           text.back() == '\r' || text.back() == '\n')) {
    text.remove_suffix(1);
  }
  return text;
}

bool ParseFiniteDouble(std::string_view text, double& out) {
  text = TrimAsciiSpace(text);
  if (text.starts_with('+')) {
    text.remove_prefix(1);
    if (text.empty() || text.front() == '-') return false;
  }
  if (text.empty()) return false;
  auto [ptr, ec] = std::from_chars(text.data(), text.data() + text.size(), out);
  return ec == std::errc{} && ptr == text.data() + text.size() &&
         std::isfinite(out);
}

bool ParseStrictInt64(std::string_view text, int64_t& out) {
  text = TrimAsciiSpace(text);
  if (text.starts_with('+')) {
    text.remove_prefix(1);
    if (text.empty() || text.front() == '-') return false;
  }
  if (text.empty()) return false;
  auto [ptr, ec] =
      std::from_chars(text.data(), text.data() + text.size(), out, 10);
  return ec == std::errc{} && ptr == text.data() + text.size();
}

}  // namespace

const char* BindingModeName(BindingMode mode) {
  switch (mode) {
    case BindingMode::kTwoWay:
      return "TwoWay";
    case BindingMode::kToSource:
      return "ToSource";
    case BindingMode::kToTarget:
      return "ToTarget";
    case BindingMode::kToTargetOnce:
      return "ToTargetOnce";
  }
  return "ToTarget";
}

std::optional<BindingMode> BindingModeFromName(std::string_view name) {
  if (name == "TwoWay") return BindingMode::kTwoWay;
  if (name == "ToSource") return BindingMode::kToSource;
  if (name == "ToTarget") return BindingMode::kToTarget;
  if (name == "ToTargetOnce") return BindingMode::kToTargetOnce;
  return std::nullopt;
}

std::string VariantToString(const mtext::Variant& value) {
  using T = mtext::Variant::Type;
  switch (value.GetType()) {
    case T::kNil:
      return "";
    case T::kBool:
      return *value.Get<bool>() ? "true" : "false";
    case T::kInt:
      return std::to_string(*value.Get<int64_t>());
    case T::kFloat:
      return FormatNumber(*value.Get<double>());
    case T::kString:
      return *value.Get<std::string>();
    case T::kVector2: {
      auto v = *value.Get<glm::vec2>();
      return std::format("({}, {})", FormatNumber(v.x), FormatNumber(v.y));
    }
    case T::kVector3: {
      auto v = *value.Get<glm::vec3>();
      return std::format("({}, {}, {})", FormatNumber(v.x), FormatNumber(v.y),
                         FormatNumber(v.z));
    }
    case T::kNodePath:
      return value.Get<mtext::NodePath>()->path;
    case T::kResource:
      return value.Get<mtext::Resource>()->path;
    default:
      return "";
  }
}

std::optional<double> VariantToFloat(const mtext::Variant& value) {
  if (auto f = value.ToFloat(); f && std::isfinite(*f)) return f;
  if (auto b = value.Get<bool>()) return *b ? 1.0 : 0.0;
  if (auto s = value.Get<std::string>()) {
    double d = 0.0;
    if (ParseFiniteDouble(*s, d)) return d;
  }
  return std::nullopt;
}

std::optional<int64_t> VariantToInt(const mtext::Variant& value) {
  if (auto f = value.Get<double>(); f && std::isfinite(*f))
    return static_cast<int64_t>(std::llround(*f));
  if (auto i = value.ToInt()) return i;
  if (auto b = value.Get<bool>()) return *b ? 1 : 0;
  if (auto s = value.Get<std::string>()) {
    int64_t i = 0;
    if (ParseStrictInt64(*s, i)) return i;
  }
  return std::nullopt;
}

std::optional<bool> VariantToBool(const mtext::Variant& value) {
  if (auto b = value.Get<bool>()) return *b;
  if (auto i = value.Get<int64_t>()) return *i != 0;
  if (auto f = value.Get<double>()) return *f != 0.0;
  if (auto s = value.Get<std::string>()) {
    if (*s == "true" || *s == "True" || *s == "1") return true;
    if (*s == "false" || *s == "False" || *s == "0") return false;
  }
  return std::nullopt;
}

std::optional<Color> VariantToColor(const mtext::Variant& value) {
  if (auto c = value.Get<mtext::Color>()) return Color(c->rgba);
  if (auto s = value.Get<std::string>()) return ParseColor(*s);
  return std::nullopt;
}

// --------------------------------------------------------- Data sources ---

std::optional<mtext::Variant> UIDataSource::GetValue(
    std::string_view path) const {
  auto it = values_.find(path);
  if (it == values_.end()) return std::nullopt;
  return it->second;
}

bool UIDataSource::SetValue(std::string_view path,
                            const mtext::Variant& value) {
  values_[std::string(path)] = value;
  return true;
}

ReflectedDataSource::ReflectedDataSource(ReflectFn reflect,
                                         std::weak_ptr<void> lifetime)
    : reflect_(std::move(reflect)), lifetime_(std::move(lifetime)) {
  // Distinguish an omitted token (`{}`) from an already-expired token so a
  // source created from a dead object never treats itself as immortal.
  has_lifetime_ = HasControlBlock(lifetime_);
}

bool ReflectedDataSource::Alive() const {
  return !has_lifetime_ || !lifetime_.expired();
}

std::optional<mtext::Variant> ReflectedDataSource::GetValue(
    std::string_view path) const {
  if (!Alive() || !reflect_) return std::nullopt;
  mtext::Variant out;
  auto reflector = Reflector::Get(path, &out);
  reflect_(reflector);
  if (!reflector.Found()) return std::nullopt;
  return out;
}

bool ReflectedDataSource::SetValue(std::string_view path,
                                   const mtext::Variant& value) {
  if (!Alive() || !reflect_) return false;
  auto reflector = Reflector::Set(path, value);
  reflect_(reflector);
  return reflector.Applied();
}

// ---------------------------------------------------------------- Update ---

void VisualElement::UpdateBindings() {
  // SetProperty sends a bubbling ChangeEvent whose handlers may add, replace
  // or clear bindings, reallocating bindings_ mid-walk. Snapshot the property
  // names and look the binding up again at every step.
  std::vector<std::string> properties;
  properties.reserve(bindings_.size());
  for (const auto& [property, binding] : bindings_) {
    properties.push_back(property);
  }
  auto find = [this](std::string_view property) -> DataBinding* {
    for (auto& [name, binding] : bindings_) {
      if (name == property) return binding.get();
    }
    return nullptr;
  };

  for (const std::string& property : properties) {
    DataBinding* b = find(property);
    if (!b) continue;  // cleared by an earlier binding's handler
    std::shared_ptr<IDataSource> source =
        b->dataSource ? b->dataSource : ResolveDataSource();
    if (!source) continue;
    std::string path = ResolveDataSourcePath();
    if (!b->dataSourcePath.empty()) {
      path = path.empty() ? b->dataSourcePath : path + "." + b->dataSourcePath;
    }
    const bool to_ui =
        b->bindingMode == BindingMode::kToTarget ||
        b->bindingMode == BindingMode::kTwoWay ||
        (b->bindingMode == BindingMode::kToTargetOnce && !b->updated_once);
    const bool to_source = b->bindingMode == BindingMode::kTwoWay ||
                           b->bindingMode == BindingMode::kToSource;

    if (to_source && b->last_ui) {
      // Push UI edits first so they aren't overwritten by the old value.
      auto ui = GetProperty(property);
      if (ui && *ui != *b->last_ui) {
        b->last_ui = ui;
        source->SetValue(path, b->uiToSource ? b->uiToSource(*ui) : *ui);
        b = find(property);  // the source may have changed the bindings
        if (!b) continue;
        b->last_source = source->GetValue(path);
      }
    }
    if (to_ui) {
      auto value = source->GetValue(path);
      if (value && (!b->last_source || *b->last_source != *value)) {
        b->last_source = value;
        // Compute before SetProperty, which may destroy `b`.
        const mtext::Variant converted =
            b->sourceToUi ? b->sourceToUi(*value) : *value;
        SetProperty(property, converted);
      }
    }
    b = find(property);
    if (!b) continue;
    if (to_source && !b->last_ui && b->bindingMode == BindingMode::kToSource) {
      auto ui = GetProperty(property);
      if (ui) source->SetValue(path, b->uiToSource ? b->uiToSource(*ui) : *ui);
    }
    b = find(property);
    if (!b) continue;
    b->last_ui = GetProperty(property);
    b->updated_once = true;
  }
}

}  // namespace Mercury::UI
