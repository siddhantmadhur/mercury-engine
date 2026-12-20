// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#include <cmath>
#include <cstdint>
#include <functional>
#include <memory>
#include <span>
#include <string>
#include <vector>

#include "project/cooked_asset.h"
#include "ui/style_sheet.h"
#include "ui/uxml.h"
#include "ui_generated.h"
#include "ui_stylesheet_generated.h"

namespace Mercury::UI {

namespace {

float FiniteOrZero(float v) { return std::isfinite(v) ? v : 0.0f; }

Length ConvertLength(const Mercury::Fbs::StyleLength* len) {
  if (!len) return Length{};
  Length::Unit unit = Length::Unit::kPixel;
  switch (len->unit()) {
    case Mercury::Fbs::LengthUnit::Pixel:
      unit = Length::Unit::kPixel;
      break;
    case Mercury::Fbs::LengthUnit::Percent:
      unit = Length::Unit::kPercent;
      break;
    case Mercury::Fbs::LengthUnit::Auto:
      unit = Length::Unit::kAuto;
      break;
    case Mercury::Fbs::LengthUnit::None:
      unit = Length::Unit::kNone;
      break;
  }
  return Length(FiniteOrZero(len->value()), unit);
}

Color ConvertColor(const Mercury::Fbs::Color* c) {
  if (!c) return Color::Clear();
  return Color(FiniteOrZero(c->r()), FiniteOrZero(c->g()), FiniteOrZero(c->b()),
               FiniteOrZero(c->a()));
}

EasingMode ConvertEasing(Mercury::Fbs::EasingMode m) {
  switch (m) {
    case Mercury::Fbs::EasingMode::Ease:
      return EasingMode::kEase;
    case Mercury::Fbs::EasingMode::EaseIn:
      return EasingMode::kEaseIn;
    case Mercury::Fbs::EasingMode::EaseOut:
      return EasingMode::kEaseOut;
    case Mercury::Fbs::EasingMode::EaseInOut:
      return EasingMode::kEaseInOut;
    case Mercury::Fbs::EasingMode::Linear:
      return EasingMode::kLinear;
    case Mercury::Fbs::EasingMode::EaseInSine:
      return EasingMode::kEaseInSine;
    case Mercury::Fbs::EasingMode::EaseOutSine:
      return EasingMode::kEaseOutSine;
    case Mercury::Fbs::EasingMode::EaseInOutSine:
      return EasingMode::kEaseInOutSine;
    case Mercury::Fbs::EasingMode::EaseInCubic:
      return EasingMode::kEaseInCubic;
    case Mercury::Fbs::EasingMode::EaseOutCubic:
      return EasingMode::kEaseOutCubic;
    case Mercury::Fbs::EasingMode::EaseInOutCubic:
      return EasingMode::kEaseInOutCubic;
    case Mercury::Fbs::EasingMode::EaseInBack:
      return EasingMode::kEaseInBack;
    case Mercury::Fbs::EasingMode::EaseOutBack:
      return EasingMode::kEaseOutBack;
    case Mercury::Fbs::EasingMode::EaseInOutBack:
      return EasingMode::kEaseInOutBack;
    case Mercury::Fbs::EasingMode::EaseInBounce:
      return EasingMode::kEaseInBounce;
    case Mercury::Fbs::EasingMode::EaseOutBounce:
      return EasingMode::kEaseOutBounce;
    case Mercury::Fbs::EasingMode::EaseInOutBounce:
      return EasingMode::kEaseInOutBounce;
  }
  return EasingMode::kEase;
}

StyleToken ConvertStyleToken(const Mercury::Fbs::CookedStyleToken* t) {
  StyleToken tok;
  if (!t) return tok;
  switch (t->kind()) {
    case Mercury::Fbs::StyleTokenKind::Ident:
      tok.type = StyleToken::Type::kIdent;
      break;
    case Mercury::Fbs::StyleTokenKind::Number:
      tok.type = StyleToken::Type::kNumber;
      break;
    case Mercury::Fbs::StyleTokenKind::Dimension:
      tok.type = StyleToken::Type::kDimension;
      break;
    case Mercury::Fbs::StyleTokenKind::Percentage:
      tok.type = StyleToken::Type::kPercentage;
      break;
    case Mercury::Fbs::StyleTokenKind::Hash:
      tok.type = StyleToken::Type::kHash;
      break;
    case Mercury::Fbs::StyleTokenKind::String:
      tok.type = StyleToken::Type::kString;
      break;
    case Mercury::Fbs::StyleTokenKind::Function:
      tok.type = StyleToken::Type::kFunction;
      break;
    case Mercury::Fbs::StyleTokenKind::Comma:
      tok.type = StyleToken::Type::kComma;
      break;
  }
  if (t->text()) tok.text = t->text()->str();
  tok.number = FiniteOrZero(t->number());
  if (t->unit()) tok.unit = t->unit()->str();
  return tok;
}

// Reconstructs nested StyleToken::args from flat DFS pre-order CookedStyleToken
// entries (matching ConvertTokens in uss_parser.cc).
TokenList ReconstructTokens(
    const flatbuffers::Vector<
        flatbuffers::Offset<Mercury::Fbs::CookedStyleToken>>* flat) {
  if (!flat || flat->empty()) return {};
  constexpr size_t kMaxTokenDepth = 64;
  std::vector<TokenList> stack;
  for (const auto* raw : *flat) {
    if (!raw) continue;
    const size_t depth =
        std::min<size_t>(static_cast<size_t>(raw->depth()), kMaxTokenDepth);
    while (stack.size() > depth + 1) {
      TokenList args = std::move(stack.back());
      stack.pop_back();
      if (!stack.empty() && !stack.back().empty()) {
        stack.back().back().args = std::move(args);
      }
    }
    while (stack.size() <= depth) {
      stack.emplace_back();
    }
    stack.back().push_back(ConvertStyleToken(raw));
  }
  while (stack.size() > 1) {
    TokenList args = std::move(stack.back());
    stack.pop_back();
    if (!stack.empty() && !stack.back().empty()) {
      stack.back().back().args = std::move(args);
    }
  }
  return stack.empty() ? TokenList{} : std::move(stack.front());
}

bool ConvertTypedDeclaration(const Mercury::Fbs::CookedTypedDeclaration* decl,
                             TypedStyleDeclaration& out) {
  if (!decl) return false;
  const auto raw_id = static_cast<uint8_t>(decl->property_id());
  if (raw_id >= kStylePropertyCount) return false;
  out.id = static_cast<StylePropertyId>(raw_id);
  out.kind = TypedStyleDeclaration::Kind::kValue;

  using SV = Mercury::Fbs::StyleValue;
  switch (decl->value_type()) {
    case SV::NONE:
      return false;
    case SV::StyleLengthValue: {
      const auto* v = decl->value_as_StyleLengthValue();
      if (!v) return false;
      out.value = ConvertLength(v->v());
      return true;
    }
    case SV::StyleFloatValue: {
      const auto* v = decl->value_as_StyleFloatValue();
      if (!v) return false;
      out.value = FiniteOrZero(v->v());
      return true;
    }
    case SV::StyleColorValue: {
      const auto* v = decl->value_as_StyleColorValue();
      if (!v) return false;
      out.value = ConvertColor(v->v());
      return true;
    }
    case SV::StyleEnumValue: {
      const auto* v = decl->value_as_StyleEnumValue();
      if (!v) return false;
      out.value = static_cast<int>(v->v());
      return true;
    }
    case SV::StyleBackgroundValue: {
      const auto* v = decl->value_as_StyleBackgroundValue();
      if (!v) return false;
      Background bg;
      bg.path = cooked::FbsResourcePath(v->path());
      bg.texture_id = v->texture_id();
      out.value = std::move(bg);
      return true;
    }
    case SV::StyleFontValue: {
      const auto* v = decl->value_as_StyleFontValue();
      if (!v) return false;
      out.value = FontDefinition{cooked::FbsResourcePath(v->path())};
      return true;
    }
    case SV::StyleTranslateValue: {
      const auto* v = decl->value_as_StyleTranslateValue();
      if (!v) return false;
      out.value = Translate{ConvertLength(v->x()), ConvertLength(v->y())};
      return true;
    }
    case SV::StyleScaleValue: {
      const auto* v = decl->value_as_StyleScaleValue();
      if (!v || !v->v()) return false;
      out.value = Scale{
          glm::vec2(FiniteOrZero(v->v()->x()), FiniteOrZero(v->v()->y()))};
      return true;
    }
    case SV::StyleRotateValue: {
      const auto* v = decl->value_as_StyleRotateValue();
      if (!v) return false;
      out.value = Rotate{FiniteOrZero(v->degrees())};
      return true;
    }
    case SV::StyleTransformOriginValue: {
      const auto* v = decl->value_as_StyleTransformOriginValue();
      if (!v) return false;
      out.value = TransformOrigin{ConvertLength(v->x()), ConvertLength(v->y())};
      return true;
    }
    case SV::StyleTextShadowValue: {
      const auto* v = decl->value_as_StyleTextShadowValue();
      if (!v) return false;
      TextShadow ts;
      if (v->offset()) {
        ts.offset = glm::vec2(FiniteOrZero(v->offset()->x()),
                              FiniteOrZero(v->offset()->y()));
      }
      ts.blur_radius = FiniteOrZero(v->blur_radius());
      ts.color = ConvertColor(v->color());
      out.value = ts;
      return true;
    }
    case SV::StylePropertyNameListValue: {
      const auto* v = decl->value_as_StylePropertyNameListValue();
      if (!v) return false;
      PropertyNameList list;
      list.names.clear();
      if (const auto* names = v->names()) {
        list.names.reserve(names->size());
        for (const auto* s : *names) {
          if (s) list.names.push_back(s->str());
        }
      }
      out.value = std::move(list);
      return true;
    }
    case SV::StyleTimeListValue: {
      const auto* v = decl->value_as_StyleTimeListValue();
      if (!v) return false;
      TimeList list;
      list.seconds.clear();
      if (const auto* secs = v->seconds()) {
        list.seconds.reserve(secs->size());
        for (float s : *secs) list.seconds.push_back(FiniteOrZero(s));
      }
      out.value = std::move(list);
      return true;
    }
    case SV::StyleEasingListValue: {
      const auto* v = decl->value_as_StyleEasingListValue();
      if (!v) return false;
      EasingList list;
      list.modes.clear();
      if (const auto* modes = v->modes()) {
        list.modes.reserve(modes->size());
        for (auto m : *modes) {
          list.modes.push_back(
              ConvertEasing(static_cast<Mercury::Fbs::EasingMode>(m)));
        }
      }
      out.value = std::move(list);
      return true;
    }
    case SV::StyleInheritValue:
      out.kind = TypedStyleDeclaration::Kind::kInherit;
      return true;
    case SV::StyleInitialValue:
      out.kind = TypedStyleDeclaration::Kind::kInitial;
      return true;
    case SV::StyleRawTokensValue:
      return false;
  }
  return false;
}

BindingMode ConvertBindingMode(Mercury::Fbs::UxmlBindingMode m) {
  switch (m) {
    case Mercury::Fbs::UxmlBindingMode::TwoWay:
      return BindingMode::kTwoWay;
    case Mercury::Fbs::UxmlBindingMode::ToSource:
      return BindingMode::kToSource;
    case Mercury::Fbs::UxmlBindingMode::ToTarget:
      return BindingMode::kToTarget;
    case Mercury::Fbs::UxmlBindingMode::ToTargetOnce:
      return BindingMode::kToTargetOnce;
  }
  return BindingMode::kToTarget;
}

}  // namespace

std::shared_ptr<StyleSheet> StyleSheet::LoadCooked(
    std::span<const uint8_t> data, std::string* error) {
  if (data.size() < 8 ||
      !Mercury::Fbs::CookedStyleSheetBufferHasIdentifier(data.data())) {
    if (error) *error = "invalid cooked stylesheet buffer identifier";
    return nullptr;
  }
  flatbuffers::Verifier verifier(data.data(), data.size());
  if (!Mercury::Fbs::VerifyCookedStyleSheetBuffer(verifier)) {
    if (error) *error = "corrupted cooked stylesheet FlatBuffers payload";
    return nullptr;
  }
  const auto* fbs = Mercury::Fbs::GetCookedStyleSheet(data.data());
  if (!fbs) {
    if (error) *error = "empty cooked stylesheet root table";
    return nullptr;
  }

  auto sheet = std::make_shared<StyleSheet>();
  sheet->path = cooked::FbsResourcePath(fbs->source());

  if (const auto* imports = fbs->imports()) {
    sheet->imports.reserve(imports->size());
    for (const auto* imp : *imports) {
      std::string p = cooked::FbsResourcePath(imp);
      if (!p.empty()) sheet->imports.push_back(std::move(p));
    }
  }

  if (const auto* rules = fbs->rules()) {
    sheet->rules.reserve(rules->size());
    for (const auto* cr : *rules) {
      if (!cr) continue;
      StyleRule rule;
      rule.line = cr->line();

      if (const auto* sels = cr->selectors()) {
        rule.selectors.reserve(sels->size());
        for (const auto* cs : *sels) {
          if (!cs) continue;
          ComplexSelector sel;
          sel.specificity = cs->specificity();
          if (cs->text()) sel.text = cs->text()->str();
          if (const auto* parts = cs->parts()) {
            sel.parts.reserve(parts->size());
            for (const auto* cp : *parts) {
              if (!cp) continue;
              SimpleSelector part;
              if (cp->type_name()) part.type = cp->type_name()->str();
              if (cp->name()) part.name = cp->name()->str();
              if (const auto* classes = cp->classes()) {
                part.classes.reserve(classes->size());
                for (const auto* cls : *classes) {
                  if (cls) part.classes.push_back(cls->str());
                }
              }
              part.pseudo = cp->pseudo();
              part.not_pseudo = cp->not_pseudo();
              sel.parts.push_back(std::move(part));
            }
          }
          if (const auto* combs = cs->combinators()) {
            sel.combinators.reserve(combs->size());
            for (auto c : *combs) {
              sel.combinators.push_back(
                  static_cast<Mercury::Fbs::SelectorCombinator>(c) ==
                          Mercury::Fbs::SelectorCombinator::Child
                      ? ComplexSelector::Combinator::kChild
                      : ComplexSelector::Combinator::kDescendant);
            }
          }
          // Ensure combinators length matches parts.size() - 1 safely.
          if (sel.parts.size() > 1 &&
              sel.combinators.size() + 1 < sel.parts.size()) {
            sel.combinators.resize(sel.parts.size() - 1,
                                   ComplexSelector::Combinator::kDescendant);
          }
          rule.selectors.push_back(std::move(sel));
        }
      }

      if (const auto* decls = cr->declarations()) {
        rule.typed_declarations.reserve(decls->size());
        for (const auto* cd : *decls) {
          if (!cd) continue;
          TypedStyleDeclaration td;
          if (ConvertTypedDeclaration(cd, td)) {
            rule.typed_declarations.push_back(std::move(td));
          } else if (cd->value_type() ==
                     Mercury::Fbs::StyleValue::StyleRawTokensValue) {
            const auto raw_id = static_cast<uint8_t>(cd->property_id());
            if (raw_id < kStylePropertyCount) {
              const auto* rv = cd->value_as_StyleRawTokensValue();
              StyleDeclaration sd;
              sd.property =
                  GetStylePropertyInfo(static_cast<StylePropertyId>(raw_id))
                      .name;
              sd.tokens = ReconstructTokens(rv ? rv->tokens() : nullptr);
              sd.line = cr->line();
              rule.declarations.push_back(std::move(sd));
            }
          }
        }
      }

      if (const auto* vdecls = cr->var_declarations()) {
        rule.declarations.reserve(rule.declarations.size() + vdecls->size());
        for (const auto* vd : *vdecls) {
          if (!vd || !vd->property()) continue;
          StyleDeclaration sd;
          sd.property = vd->property()->str();
          if (vd->raw_value()) sd.value = vd->raw_value()->str();
          sd.tokens = ReconstructTokens(vd->tokens());
          sd.line = cr->line();
          rule.declarations.push_back(std::move(sd));
        }
      }

      sheet->rules.push_back(std::move(rule));
    }
  }

  return sheet;
}

std::shared_ptr<VisualTreeAsset> VisualTreeAsset::LoadCooked(
    std::span<const uint8_t> data, std::string* error) {
  if (data.size() < 8 ||
      !Mercury::Fbs::CookedVisualTreeBufferHasIdentifier(data.data())) {
    if (error) *error = "invalid cooked visual tree buffer identifier";
    return nullptr;
  }
  flatbuffers::Verifier verifier(data.data(), data.size());
  if (!Mercury::Fbs::VerifyCookedVisualTreeBuffer(verifier)) {
    if (error) *error = "corrupted cooked visual tree FlatBuffers payload";
    return nullptr;
  }
  const auto* fbs = Mercury::Fbs::GetCookedVisualTree(data.data());
  if (!fbs) {
    if (error) *error = "empty cooked visual tree root table";
    return nullptr;
  }

  const auto* fbs_nodes = fbs->nodes();
  if (!fbs_nodes || fbs_nodes->empty()) {
    if (error) *error = "cooked visual tree has no nodes";
    return nullptr;
  }

  constexpr size_t kMaxCookedUiNodes = 100000;
  constexpr int kMaxCookedUiDepth = 128;
  const size_t n = fbs_nodes->size();
  if (n > kMaxCookedUiNodes) {
    if (error) *error = "cooked visual tree exceeds maximum node count";
    return nullptr;
  }

  std::vector<std::vector<size_t>> children_of(n);
  std::vector<int> depths(n, 0);
  for (size_t i = 0; i < n; ++i) {
    const auto* cn = fbs_nodes->Get(i);
    if (!cn) {
      if (error) *error = "cooked visual tree contains null node";
      return nullptr;
    }
    const int32_t parent_idx = cn->parent_idx();
    if (i == 0) {
      if (parent_idx != -1) {
        if (error)
          *error = "cooked visual tree root node must have parent_idx == -1";
        return nullptr;
      }
    } else {
      if (parent_idx < 0 || static_cast<size_t>(parent_idx) >= i) {
        if (error)
          *error = "cooked visual tree node has invalid pre-order parent_idx";
        return nullptr;
      }
      depths[i] = depths[static_cast<size_t>(parent_idx)] + 1;
      if (depths[i] > kMaxCookedUiDepth) {
        if (error) *error = "cooked visual tree exceeds maximum nesting depth";
        return nullptr;
      }
      children_of[static_cast<size_t>(parent_idx)].push_back(i);
    }
  }

  auto build_node = [&](auto&& self, size_t idx) -> UxmlNode {
    const auto* cn = fbs_nodes->Get(idx);
    UxmlNode node;
    node.type = cn->type_name() ? cn->type_name()->str() : std::string("UXML");
    node.line = cn->line();

    if (const auto* attrs = cn->attributes()) {
      node.attributes.reserve(attrs->size());
      for (const auto* a : *attrs) {
        if (!a || !a->name()) continue;
        node.attributes.push_back(
            {a->name()->str(), a->value() ? a->value()->str() : std::string{}});
      }
    }
    if (const auto* sheets = cn->style_sheets()) {
      node.style_sheets.reserve(sheets->size());
      for (const auto* s : *sheets) {
        std::string p = cooked::FbsResourcePath(s);
        if (!p.empty()) node.style_sheets.push_back(std::move(p));
      }
    }
    if (const auto* istyle = cn->inline_style()) {
      node.inline_style.reserve(istyle->size());
      for (const auto* cd : *istyle) {
        TypedStyleDeclaration td;
        if (ConvertTypedDeclaration(cd, td)) {
          node.inline_style.push_back(std::move(td));
        }
      }
    }
    if (const auto* bindings = cn->bindings()) {
      node.bindings.reserve(bindings->size());
      for (const auto* b : *bindings) {
        if (!b || !b->property()) continue;
        UxmlBindingDesc desc;
        desc.property = b->property()->str();
        if (b->data_source_path()) {
          desc.data_source_path = b->data_source_path()->str();
        }
        desc.mode = ConvertBindingMode(b->mode());
        node.bindings.push_back(std::move(desc));
      }
    }
    if (const auto* overrides = cn->overrides()) {
      node.overrides.reserve(overrides->size());
      for (const auto* ov : *overrides) {
        if (!ov) continue;
        UxmlAttributeOverride o;
        if (ov->element_name()) o.element_name = ov->element_name()->str();
        if (const auto* oattrs = ov->attributes()) {
          o.attributes.reserve(oattrs->size());
          for (const auto* a : *oattrs) {
            if (!a || !a->name()) continue;
            o.attributes.push_back({a->name()->str(), a->value()
                                                          ? a->value()->str()
                                                          : std::string{}});
          }
        }
        node.overrides.push_back(std::move(o));
      }
    }
    node.children.reserve(children_of[idx].size());
    for (size_t child_idx : children_of[idx]) {
      node.children.push_back(self(self, child_idx));
    }
    return node;
  };

  auto asset = std::make_shared<VisualTreeAsset>();
  asset->path = cooked::FbsResourcePath(fbs->source());
  if (const auto* templates = fbs->templates()) {
    asset->templates.reserve(templates->size());
    for (const auto* t : *templates) {
      if (!t) continue;
      UxmlTemplateRef ref;
      if (t->name()) ref.name = t->name()->str();
      ref.src = cooked::FbsResourcePath(t->src());
      asset->templates.push_back(std::move(ref));
    }
  }
  asset->root = build_node(build_node, 0);
  return asset;
}

}  // namespace Mercury::UI
