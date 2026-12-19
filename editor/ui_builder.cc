// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#include "ui_builder.h"

#include <algorithm>
#include <cmath>
#include <format>
#include <fstream>
#include <sstream>
#include <unordered_map>

#include "os/filesystem.h"
#include "ui/controls.h"
#include "ui/style_resolver.h"

namespace Mercury {

namespace fs = std::filesystem;
using namespace UI;

namespace {

constexpr size_t kMaxUndoSteps = 200;

constexpr OverlayColor kSelectionColor{60, 150, 255, 255};
constexpr OverlayColor kHoverColor{120, 190, 255, 140};
constexpr OverlayColor kMarginColor{255, 160, 60, 60};
constexpr OverlayColor kPaddingColor{110, 200, 110, 60};

bool ReadFile(const fs::path& path, std::string& out) {
  std::ifstream file(path, std::ios::binary);
  if (!file) return false;
  std::ostringstream buffer;
  buffer << file.rdbuf();
  out = buffer.str();
  return true;
}

bool WriteFile(const fs::path& path, const std::string& text) {
  // Atomic write: it replaces a symlink at `path` rather than following it
  // (an ofstream would create the link's target, possibly outside the
  // project), and it refuses the empty path Project::Resolve returns for
  // locations outside the project.
  return os::WriteFileAtomic(path, text);
}

// Elements point at nodes owned by the current VisualTreeAsset. Before that
// asset is replaced or destroyed, drop the pointers so no later walk can
// compare or dereference freed nodes.
void ClearUxmlSources(VisualElement* root) {
  if (!root) return;
  std::function<void(VisualElement*)> walk = [&](VisualElement* element) {
    element->uxmlSource = nullptr;
    for (const auto& child : element->hierarchyChildren()) walk(child.get());
  };
  walk(root);
}

}  // namespace

UIBuilder::UIBuilder(Console& console) : console_(console) {}

UIBuilder::~UIBuilder() = default;

void UIBuilder::SetProject(std::shared_ptr<Project> project) {
  Close();
  project_ = std::move(project);
}

const std::vector<UIBuilder::StyleGroup>& UIBuilder::StyleGroups() {
  using P = StylePropertyId;
  static const std::vector<StyleGroup> kGroups = {
      {"Display", {P::kOpacity, P::kDisplay, P::kVisibility, P::kOverflow}},
      {"Position", {P::kPosition, P::kLeft, P::kTop, P::kRight, P::kBottom}},
      {"Flex",
       {P::kFlexBasis, P::kFlexShrink, P::kFlexGrow, P::kFlexDirection,
        P::kFlexWrap}},
      {"Align",
       {P::kAlignItems, P::kJustifyContent, P::kAlignSelf, P::kAlignContent}},
      {"Size",
       {P::kWidth, P::kHeight, P::kMinWidth, P::kMinHeight, P::kMaxWidth,
        P::kMaxHeight}},
      {"Margin & Padding",
       {P::kMarginLeft, P::kMarginTop, P::kMarginRight, P::kMarginBottom,
        P::kPaddingLeft, P::kPaddingTop, P::kPaddingRight, P::kPaddingBottom}},
      {"Text",
       {P::kFont, P::kFontStyle, P::kFontSize, P::kColor, P::kTextAlign,
        P::kWhiteSpace, P::kTextOverflow, P::kLetterSpacing, P::kWordSpacing,
        P::kParagraphSpacing, P::kTextOutlineWidth, P::kTextOutlineColor,
        P::kTextShadow}},
      {"Background",
       {P::kBackgroundColor, P::kBackgroundImage, P::kBackgroundImageTintColor,
        P::kBackgroundScaleMode, P::kSliceLeft, P::kSliceTop, P::kSliceRight,
        P::kSliceBottom, P::kSliceScale}},
      {"Border",
       {P::kBorderLeftColor, P::kBorderTopColor, P::kBorderRightColor,
        P::kBorderBottomColor, P::kBorderLeftWidth, P::kBorderTopWidth,
        P::kBorderRightWidth, P::kBorderBottomWidth, P::kBorderTopLeftRadius,
        P::kBorderTopRightRadius, P::kBorderBottomRightRadius,
        P::kBorderBottomLeftRadius}},
      {"Transform",
       {P::kTransformOrigin, P::kTranslate, P::kScale, P::kRotate}},
      {"Transition Animations",
       {P::kTransitionProperty, P::kTransitionDuration,
        P::kTransitionTimingFunction, P::kTransitionDelay}},
  };
  return kGroups;
}

bool UIBuilder::IsListValue(const StyleValue& v) {
  return std::holds_alternative<PropertyNameList>(v) ||
         std::holds_alternative<TimeList>(v) ||
         std::holds_alternative<EasingList>(v);
}

std::string UIBuilder::NodeLabel(const UxmlNode& node) {
  std::string label = node.type;
  if (node.type == "Instance") {
    if (auto t = node.FindAttribute("template")) label = "Instance of " + *t;
  }
  if (auto name = node.FindAttribute("name"); name && !name->empty()) {
    label += "  #" + *name;
  }
  if (auto cls = node.FindAttribute("class")) {
    std::istringstream in(*cls);
    std::string c;
    while (in >> c) label += " ." + c;
  }
  return label;
}

// --------------------------------------------------------------- Document ---

bool UIBuilder::Open(const std::string& res_path) {
  if (!project_) return false;
  std::string text;
  if (!ReadFile(project_->Resolve(res_path), text)) {
    console_.Error("UI Builder: could not read " + res_path);
    return false;
  }
  std::vector<UxmlError> errors;
  auto doc = VisualTreeAsset::Parse(text, res_path, &errors);
  for (const auto& e : errors) {
    console_.Error(std::format("{}:{}: {}", res_path, e.line, e.message));
  }
  // The old document's nodes are about to be freed.
  ClearUxmlSources(preview_root_);
  hovered_node_ = nullptr;
  doc_ = doc;
  doc_path_ = res_path;
  dirty_ = false;
  undo_.clear();
  redo_.clear();
  selection_ = {Selection::Kind::kDocument};
  active_sheet_ = 0;
  LoadSheets();
  last_committed_ = TakeSnapshot();
  saved_snapshot_ = last_committed_;
  edit_open_ = false;
  preview_dirty_ = true;
  fit_on_open_ = true;
  hovered_node_ = nullptr;
  doc_revision_++;
  selection_revision_++;
  preview_revision_++;
  return true;
}

void UIBuilder::Close() {
  ClearUxmlSources(preview_root_);
  doc_.reset();
  doc_path_.clear();
  sheets_.clear();
  panel_.reset();
  preview_root_ = nullptr;
  resources_.reset();
  undo_.clear();
  redo_.clear();
  last_committed_ = {};
  saved_snapshot_ = {};
  dirty_ = false;
  edit_open_ = false;
  selection_ = {};
  hovered_node_ = nullptr;
  drag_ = Handle::kNone;
  doc_revision_++;
  selection_revision_++;
  preview_revision_++;
}

void UIBuilder::LoadSheets() {
  sheets_.clear();
  if (!doc_) return;
  for (const auto& src : doc_->root.style_sheets) {
    SheetEntry entry;
    entry.src = src;
    entry.res_path = ResolveRelativePath(doc_path_, src);
    std::string text;
    if (!project_ || !ReadFile(project_->Resolve(entry.res_path), text)) {
      console_.Warn("UI Builder: could not read " + entry.res_path);
    }
    std::vector<StyleParseError> errors;
    entry.sheet = StyleSheet::Parse(text, entry.res_path, &errors);
    for (const auto& e : errors) {
      console_.Warn(
          std::format("{}:{}: {}", entry.res_path, e.line, e.message));
    }
    sheets_.push_back(std::move(entry));
  }
}

void UIBuilder::SetActiveSheet(int index) {
  if (index >= 0 && index < static_cast<int>(sheets_.size()) &&
      active_sheet_ != index) {
    active_sheet_ = index;
    selection_revision_++;
  }
}

int UIBuilder::AddSheet(const std::string& src) {
  if (!doc_) return 0;
  for (size_t i = 0; i < sheets_.size(); i++) {
    if (sheets_[i].src == src) return static_cast<int>(i);
  }
  BeginEdit();
  doc_->root.style_sheets.push_back(src);
  SheetEntry entry;
  entry.src = src;
  entry.res_path = ResolveRelativePath(doc_path_, src);
  std::string text;
  if (project_ && ReadFile(project_->Resolve(entry.res_path), text)) {
    entry.sheet = StyleSheet::Parse(text, entry.res_path);
  } else {
    entry.sheet = std::make_shared<StyleSheet>();
    entry.sheet->path = entry.res_path;
    entry.dirty = true;
  }
  sheets_.push_back(std::move(entry));
  MarkChanged();
  CommitEdit();
  return static_cast<int>(sheets_.size()) - 1;
}

int UIBuilder::CreateNewSheetNextToDoc() {
  if (!doc_) return 0;
  const std::string stem = fs::path(doc_path_).stem().string();
  std::string name = stem + ".uss";
  for (int i = 2;
       project_ &&
       fs::exists(project_->Resolve(ResolveRelativePath(doc_path_, name)));
       i++) {
    name = stem + std::to_string(i) + ".uss";
  }
  active_sheet_ = AddSheet(name);
  selection_revision_++;
  return active_sheet_;
}

void UIBuilder::RemoveSheet(int sheet_idx) {
  if (!doc_ || sheet_idx < 0 || sheet_idx >= static_cast<int>(sheets_.size()))
    return;
  BeginEdit();
  std::erase(doc_->root.style_sheets, sheets_[sheet_idx].src);
  sheets_.erase(sheets_.begin() + sheet_idx);
  active_sheet_ = 0;
  selection_ = {Selection::Kind::kDocument};
  MarkChanged();
  CommitEdit();
  selection_revision_++;
}

bool UIBuilder::ValidateSelectorList(const std::string& text,
                                     std::string* error_out) {
  if (text.empty()) return false;
  for (size_t start = 0; start <= text.size();) {
    size_t comma = text.find(',', start);
    if (comma == std::string::npos) comma = text.size();
    if (!ParseSelector(text.substr(start, comma - start), error_out)
             .has_value()) {
      return false;
    }
    start = comma + 1;
  }
  return true;
}

bool UIBuilder::AddRuleToActiveSheet(const std::string& selector_text,
                                     std::string* error_out) {
  if (!doc_ || !ValidateSelectorList(selector_text, error_out)) return false;
  BeginEdit();
  if (sheets_.empty()) {
    const std::string stem = fs::path(doc_path_).stem().string();
    doc_->root.style_sheets.push_back(stem + ".uss");
    SheetEntry entry;
    entry.src = stem + ".uss";
    entry.res_path = ResolveRelativePath(doc_path_, entry.src);
    std::string text;
    if (project_ && ReadFile(project_->Resolve(entry.res_path), text)) {
      entry.sheet = StyleSheet::Parse(text, entry.res_path);
    } else {
      entry.sheet = std::make_shared<StyleSheet>();
      entry.sheet->path = entry.res_path;
      entry.dirty = true;
    }
    sheets_.push_back(std::move(entry));
    active_sheet_ = 0;
  }
  auto& sheet = sheets_[active_sheet_];
  sheet.sheet->AddRule(selector_text);
  sheet.dirty = true;
  selection_ = {Selection::Kind::kSelector,
                {},
                active_sheet_,
                static_cast<int>(sheet.sheet->rules.size()) - 1};
  MarkChanged();
  CommitEdit();
  selection_revision_++;
  return true;
}

void UIBuilder::DuplicateRule(int sheet_idx, int rule_idx) {
  if (sheet_idx < 0 || sheet_idx >= static_cast<int>(sheets_.size())) return;
  auto& entry = sheets_[sheet_idx];
  if (rule_idx < 0 || rule_idx >= static_cast<int>(entry.sheet->rules.size()))
    return;
  BeginEdit();
  StyleRule copy = entry.sheet->rules[rule_idx];
  entry.sheet->rules.insert(entry.sheet->rules.begin() + rule_idx + 1,
                            std::move(copy));
  entry.dirty = true;
  selection_ = {Selection::Kind::kSelector, {}, sheet_idx, rule_idx + 1};
  MarkChanged();
  CommitEdit();
  selection_revision_++;
}

void UIBuilder::DeleteRule(int sheet_idx, int rule_idx) {
  if (sheet_idx < 0 || sheet_idx >= static_cast<int>(sheets_.size())) return;
  auto& entry = sheets_[sheet_idx];
  if (rule_idx < 0 || rule_idx >= static_cast<int>(entry.sheet->rules.size()))
    return;
  BeginEdit();
  entry.sheet->rules.erase(entry.sheet->rules.begin() + rule_idx);
  entry.dirty = true;
  if (selection_.kind == Selection::Kind::kSelector &&
      selection_.sheet == sheet_idx) {
    if (selection_.rule == rule_idx) {
      selection_ = {Selection::Kind::kDocument};
      selection_revision_++;
    } else if (selection_.rule > rule_idx) {
      selection_.rule--;
      selection_revision_++;
    }
  }
  MarkChanged();
  CommitEdit();
}

bool UIBuilder::RenameRule(StyleRule* rule, int sheet_idx,
                           const std::string& selector_text) {
  if (!rule || sheet_idx < 0 || sheet_idx >= static_cast<int>(sheets_.size()))
    return false;
  StyleRule renamed;
  bool ok = !selector_text.empty();
  for (size_t start = 0; ok && start <= selector_text.size();) {
    size_t comma = selector_text.find(',', start);
    if (comma == std::string::npos) comma = selector_text.size();
    auto parsed = ParseSelector(selector_text.substr(start, comma - start));
    if (!parsed) {
      ok = false;
    } else {
      renamed.selectors.push_back(*parsed);
    }
    start = comma + 1;
  }
  if (!ok || renamed.selectors.empty()) {
    console_.Error("\"" + selector_text + "\" is not a valid selector");
    return false;
  }
  BeginEdit();
  rule->selectors = std::move(renamed.selectors);
  sheets_[sheet_idx].dirty = true;
  MarkChanged();
  CommitEdit();
  return true;
}

std::string UIBuilder::RelativeToDocument(const std::string& res_path) const {
  if (!res_path.starts_with("res://") || !doc_path_.starts_with("res://"))
    return res_path;
  const fs::path target(res_path.substr(6));
  const fs::path base = fs::path(doc_path_.substr(6)).parent_path();
  return target.lexically_relative(base).generic_string();
}

std::string UIBuilder::WriteUxml() const { return doc_ ? doc_->Write() : ""; }

std::string UIBuilder::WriteSheet(size_t index) const {
  return index < sheets_.size() && sheets_[index].sheet
             ? sheets_[index].sheet->Write()
             : "";
}

UIBuilder::Snapshot UIBuilder::TakeSnapshot() const {
  Snapshot s;
  if (!doc_) return s;
  s.uxml = doc_->Write();
  for (const auto& sheet : sheets_)
    s.sheets.emplace_back(sheet.src, sheet.sheet->Write());
  s.selection = selection_;
  return s;
}

void UIBuilder::RestoreSnapshot(const Snapshot& snapshot) {
  // Undo/redo replaces the asset, so the preview's pointers into the old
  // document must go first.
  ClearUxmlSources(preview_root_);
  hovered_node_ = nullptr;
  doc_ = VisualTreeAsset::Parse(snapshot.uxml, doc_path_);
  std::vector<SheetEntry> sheets;
  for (const auto& [src, text] : snapshot.sheets) {
    SheetEntry entry;
    entry.src = src;
    entry.res_path = ResolveRelativePath(doc_path_, src);
    auto same = std::find_if(
        sheets_.begin(), sheets_.end(), [&](const SheetEntry& old) {
          return old.src == src && old.sheet->Write() == text;
        });
    if (same != sheets_.end()) {
      entry.sheet = same->sheet;
      entry.dirty = same->dirty;
    } else {
      entry.sheet = StyleSheet::Parse(text, entry.res_path);
      entry.dirty = true;
    }
    sheets.push_back(std::move(entry));
  }
  sheets_ = std::move(sheets);
  selection_ = snapshot.selection;
  if (selection_.kind == Selection::Kind::kElement &&
      !NodeAt(selection_.element)) {
    selection_ = {Selection::Kind::kDocument};
  }
  if (selection_.kind == Selection::Kind::kSelector && !SelectedRule()) {
    selection_ = {Selection::Kind::kDocument};
  }
  active_sheet_ =
      std::clamp(active_sheet_, 0, std::max(0, int(sheets_.size()) - 1));
  hovered_node_ = nullptr;
  UpdateDirtyFromSaved();
  preview_dirty_ = true;
  doc_revision_++;
  selection_revision_++;
  preview_revision_++;
}

void UIBuilder::UpdateDirtyFromSaved() {
  if (!doc_) {
    dirty_ = false;
    return;
  }
  const Snapshot current = TakeSnapshot();
  const bool uxml_dirty = current.uxml != saved_snapshot_.uxml;
  bool any_sheet_dirty = false;
  for (auto& entry : sheets_) {
    auto saved = std::find_if(
        saved_snapshot_.sheets.begin(), saved_snapshot_.sheets.end(),
        [&](const auto& pair) { return pair.first == entry.src; });
    const std::string cur_text = entry.sheet ? entry.sheet->Write() : "";
    entry.dirty =
        (saved == saved_snapshot_.sheets.end()) || (saved->second != cur_text);
    any_sheet_dirty = any_sheet_dirty || entry.dirty;
  }
  // Removing a previously saved sheet also leaves the document dirty.
  const bool sheets_changed =
      current.sheets.size() != saved_snapshot_.sheets.size();
  dirty_ = uxml_dirty || any_sheet_dirty || sheets_changed;
}

void UIBuilder::BeginEdit() {
  if (!edit_open_ && doc_) {
    last_committed_ = TakeSnapshot();
    edit_open_ = true;
  }
}

void UIBuilder::CommitEdit() {
  if (!edit_open_ || !doc_) return;
  Snapshot current = TakeSnapshot();
  if (current.uxml != last_committed_.uxml ||
      current.sheets != last_committed_.sheets) {
    undo_.push_back(std::move(last_committed_));
    if (undo_.size() > kMaxUndoSteps) undo_.erase(undo_.begin());
    redo_.clear();
    last_committed_ = std::move(current);
    UpdateDirtyFromSaved();
  }
  edit_open_ = false;
}

void UIBuilder::MarkChanged(bool coalesced) {
  if (!edit_open_) {
    undo_.push_back(last_committed_);
    if (undo_.size() > kMaxUndoSteps) undo_.erase(undo_.begin());
    redo_.clear();
    if (coalesced) {
      edit_open_ = true;
    } else {
      last_committed_ = TakeSnapshot();
    }
  }
  dirty_ = true;
  preview_dirty_ = true;
  doc_revision_++;
  preview_revision_++;
}

void UIBuilder::Undo() {
  if (!doc_) return;
  drag_ = Handle::kNone;
  hovered_node_ = nullptr;
  CommitEdit();
  if (undo_.empty()) return;
  redo_.push_back(last_committed_);
  last_committed_ = undo_.back();
  undo_.pop_back();
  RestoreSnapshot(last_committed_);
}

void UIBuilder::Redo() {
  if (!doc_) return;
  drag_ = Handle::kNone;
  hovered_node_ = nullptr;
  CommitEdit();
  if (redo_.empty()) return;
  undo_.push_back(last_committed_);
  last_committed_ = redo_.back();
  redo_.pop_back();
  RestoreSnapshot(last_committed_);
}

bool UIBuilder::Save() {
  if (!doc_ || !project_) return false;
  CommitEdit();
  bool ok = WriteFile(project_->Resolve(doc_path_), doc_->Write());
  if (!ok) console_.Error("UI Builder: could not write " + doc_path_);
  for (auto& sheet : sheets_) {
    if (!sheet.dirty) continue;
    if (WriteFile(project_->Resolve(sheet.res_path), sheet.sheet->Write())) {
      sheet.dirty = false;
    } else {
      console_.Error("UI Builder: could not write " + sheet.res_path);
      ok = false;
    }
  }
  if (ok) {
    saved_snapshot_ = TakeSnapshot();
    dirty_ = false;
    console_.Info("Saved " + doc_path_);
    doc_revision_++;
  }
  return ok;
}

void UIBuilder::Select(Selection selection) {
  if (selection_ != selection) {
    CommitEdit();
    selection_ = std::move(selection);
    if (selection_.kind == Selection::Kind::kSelector &&
        selection_.sheet >= 0 &&
        selection_.sheet < static_cast<int>(sheets_.size())) {
      active_sheet_ = selection_.sheet;
    }
    selection_revision_++;
  }
}

UxmlNode* UIBuilder::NodeAt(const std::vector<int>& path) {
  if (!doc_) return nullptr;
  UxmlNode* node = &doc_->root;
  for (int index : path) {
    if (index < 0 || index >= static_cast<int>(node->children.size()))
      return nullptr;
    node = &node->children[index];
  }
  return node;
}

std::optional<std::vector<int>> UIBuilder::PathOf(
    const UxmlNode* target) const {
  if (!doc_ || !target) return std::nullopt;
  std::vector<int> path;
  std::function<bool(const UxmlNode&)> find = [&](const UxmlNode& node) {
    if (&node == target) return true;
    for (size_t i = 0; i < node.children.size(); i++) {
      path.push_back(static_cast<int>(i));
      if (find(node.children[i])) return true;
      path.pop_back();
    }
    return false;
  };
  if (!find(doc_->root)) return std::nullopt;
  return path;
}

UxmlNode* UIBuilder::SelectedNode() {
  if (selection_.kind != Selection::Kind::kElement) return nullptr;
  return NodeAt(selection_.element);
}

StyleRule* UIBuilder::SelectedRule() {
  if (selection_.kind != Selection::Kind::kSelector) return nullptr;
  if (selection_.sheet < 0 ||
      selection_.sheet >= static_cast<int>(sheets_.size())) {
    return nullptr;
  }
  auto& rules = sheets_[selection_.sheet].sheet->rules;
  if (selection_.rule < 0 || selection_.rule >= static_cast<int>(rules.size()))
    return nullptr;
  return &rules[selection_.rule];
}

VisualElement* UIBuilder::ElementFor(const UxmlNode* node) const {
  if (!preview_root_ || !node) return nullptr;
  VisualElement* found = nullptr;
  std::function<void(VisualElement*)> walk = [&](VisualElement* e) {
    if (found) return;
    if (e->uxmlSource == node) {
      found = e;
      return;
    }
    for (const auto& child : e->hierarchyChildren()) walk(child.get());
  };
  walk(preview_root_);
  return found;
}

bool UIBuilder::IsContainerType(std::string_view type) {
  if (const auto* info = UxmlFactoryRegistry::Instance().Find(type)) {
    return info->category == "Containers";
  }
  return type == "VisualElement" || type == "ScrollView" ||
         type == "ListView" || type == "GroupBox" || type == "Foldout" ||
         type == "Box" || type == "TemplateContainer";
}

UxmlNode UIBuilder::NewNode(const std::string& type) const {
  UxmlNode node;
  node.type = type;
  if (type == "Label" || type == "Button" || type == "RepeatButton") {
    node.attributes.push_back({"text", type});
  } else if (type == "Toggle" || type == "Slider" || type == "SliderInt" ||
             type == "TextField" || type == "IntegerField" ||
             type == "FloatField" || type == "RadioButton") {
    node.attributes.push_back({"label", type});
  } else if (type == "Foldout" || type == "GroupBox") {
    node.attributes.push_back({"text", type});
  } else if (type == "ProgressBar") {
    node.attributes.push_back({"title", "Progress"});
    node.attributes.push_back({"value", "50"});
  }
  return node;
}

void UIBuilder::InsertNode(const std::vector<int>& parent_path, int index,
                           UxmlNode node) {
  if (!NodeAt(parent_path)) return;
  BeginEdit();
  UxmlNode* parent = NodeAt(parent_path);
  if (!parent) {
    CommitEdit();
    return;
  }
  index = std::clamp(index, 0, static_cast<int>(parent->children.size()));
  parent->children.insert(parent->children.begin() + index, std::move(node));
  selection_.kind = Selection::Kind::kElement;
  selection_.element = parent_path;
  selection_.element.push_back(index);
  hovered_node_ = nullptr;
  MarkChanged();
  CommitEdit();
  selection_revision_++;
}

std::optional<UxmlNode> UIBuilder::RemoveNode(const std::vector<int>& path) {
  if (path.empty()) return std::nullopt;
  std::vector<int> parent_path(path.begin(), path.end() - 1);
  UxmlNode* parent = NodeAt(parent_path);
  if (!parent || path.back() >= static_cast<int>(parent->children.size())) {
    return std::nullopt;
  }
  UxmlNode node = std::move(parent->children[path.back()]);
  parent->children.erase(parent->children.begin() + path.back());
  hovered_node_ = nullptr;
  MarkChanged(true);
  return node;
}

void UIBuilder::MoveNode(const std::vector<int>& from,
                         const std::vector<int>& parent_path, int index) {
  if (from.empty()) return;
  if (parent_path.size() >= from.size() &&
      std::equal(from.begin(), from.end(), parent_path.begin())) {
    return;
  }
  std::vector<int> from_parent(from.begin(), from.end() - 1);
  if (from_parent == parent_path &&
      (index == from.back() || index == from.back() + 1)) {
    return;
  }
  if (!NodeAt(from) || !NodeAt(parent_path)) return;
  BeginEdit();
  std::vector<int> target = parent_path;
  if (from.size() <= target.size()) {
    const size_t depth = from.size() - 1;
    if (std::equal(from.begin(), from.end() - 1, target.begin()) &&
        target[depth] > from.back()) {
      target[depth]--;
    }
  }
  if (from_parent == parent_path && index > from.back()) index--;
  auto node = RemoveNode(from);
  if (!node) {
    CommitEdit();
    return;
  }
  UxmlNode* parent = NodeAt(target);
  if (!parent) {
    CommitEdit();
    return;
  }
  index = std::clamp(index, 0, static_cast<int>(parent->children.size()));
  parent->children.insert(parent->children.begin() + index, std::move(*node));
  selection_.kind = Selection::Kind::kElement;
  selection_.element = target;
  selection_.element.push_back(index);
  hovered_node_ = nullptr;
  MarkChanged();
  CommitEdit();
  selection_revision_++;
}

void UIBuilder::MoveSibling(const std::vector<int>& path, int delta) {
  if (path.empty() || delta == 0) return;
  std::vector<int> parent_path(path.begin(), path.end() - 1);
  UxmlNode* parent = NodeAt(parent_path);
  if (!parent) return;
  const int cur = path.back();
  const int count = static_cast<int>(parent->children.size());
  if (cur < 0 || cur >= count) return;
  const int target_idx = std::clamp(cur + delta, 0, count - 1);
  if (target_idx == cur) return;
  // MoveNode adjusts index downward when moving forward inside the same parent.
  const int insert_pos = delta > 0 ? target_idx + 1 : target_idx;
  MoveNode(path, parent_path, insert_pos);
}

void UIBuilder::SelectParent() {
  if (selection_.kind == Selection::Kind::kElement) {
    if (selection_.element.size() <= 1) {
      Select({Selection::Kind::kDocument});
    } else {
      std::vector<int> parent(selection_.element.begin(),
                              selection_.element.end() - 1);
      Select({Selection::Kind::kElement, std::move(parent)});
    }
  } else if (selection_.kind == Selection::Kind::kSelector) {
    Select({Selection::Kind::kDocument});
  }
}

void UIBuilder::WrapInVisualElement(const std::vector<int>& path) {
  if (path.empty()) return;
  BeginEdit();
  auto removed = RemoveNode(path);
  if (!removed) {
    CommitEdit();
    return;
  }
  std::vector<int> parent(path.begin(), path.end() - 1);
  UxmlNode wrapper = NewNode("VisualElement");
  wrapper.children.push_back(std::move(*removed));
  InsertNode(parent, path.back(), std::move(wrapper));
}

void UIBuilder::UnwrapElement(const std::vector<int>& path) {
  if (path.empty()) return;
  UxmlNode* node = NodeAt(path);
  if (!node || node->children.empty()) return;
  BeginEdit();
  auto removed = RemoveNode(path);
  if (!removed) {
    CommitEdit();
    return;
  }
  std::vector<int> parent_path(path.begin(), path.end() - 1);
  UxmlNode* parent = NodeAt(parent_path);
  if (!parent) {
    CommitEdit();
    return;
  }
  int index =
      std::clamp(path.back(), 0, static_cast<int>(parent->children.size()));
  for (size_t i = 0; i < removed->children.size(); i++) {
    parent->children.insert(
        parent->children.begin() + index + static_cast<int>(i),
        std::move(removed->children[i]));
  }
  selection_ = {Selection::Kind::kElement, parent_path};
  selection_.element.push_back(index);
  hovered_node_ = nullptr;
  MarkChanged();
  CommitEdit();
  selection_revision_++;
}

void UIBuilder::DeleteSelected() {
  if (selection_.kind == Selection::Kind::kElement) {
    if (selection_.element.empty() || !NodeAt(selection_.element)) return;
    BeginEdit();
    RemoveNode(selection_.element);
    selection_ = {Selection::Kind::kDocument};
    MarkChanged();
    CommitEdit();
    selection_revision_++;
  } else if (selection_.kind == Selection::Kind::kSelector && SelectedRule()) {
    DeleteRule(selection_.sheet, selection_.rule);
  }
}

void UIBuilder::DuplicateSelected() {
  if (selection_.kind == Selection::Kind::kSelector && SelectedRule()) {
    DuplicateRule(selection_.sheet, selection_.rule);
    return;
  }
  UxmlNode* node = SelectedNode();
  if (!node || selection_.element.empty()) return;
  UxmlNode copy = *node;
  if (auto name = copy.FindAttribute("name"); name && !name->empty()) {
    copy.SetAttribute("name", *name + "-copy");
  }
  std::vector<int> parent(selection_.element.begin(),
                          selection_.element.end() - 1);
  InsertNode(parent, selection_.element.back() + 1, std::move(copy));
}

void UIBuilder::RemoveTemplate(size_t index) {
  if (!doc_ || index >= doc_->templates.size()) return;
  BeginEdit();
  doc_->templates.erase(doc_->templates.begin() +
                        static_cast<ptrdiff_t>(index));
  MarkChanged();
  CommitEdit();
}

// ------------------------------------------------------------------ Style ---

std::vector<StyleDeclaration> UIBuilder::InlineDeclarations(
    const UxmlNode& node) const {
  if (auto style = node.FindAttribute("style")) return ParseInlineStyle(*style);
  return {};
}

void UIBuilder::SetInlineDeclarations(
    UxmlNode& node, const std::vector<StyleDeclaration>& declarations) {
  std::string text;
  for (const auto& d : declarations) {
    text += (text.empty() ? "" : " ") + d.property + ": " + d.value + ";";
  }
  if (text.empty()) {
    node.RemoveAttribute("style");
  } else {
    node.SetAttribute("style", text);
  }
}

void UIBuilder::ResolveDeclaredStyles(
    const UxmlNode* node, const StyleRule* rule,
    std::vector<std::optional<StyleValue>>& declared,
    std::vector<std::string>& declared_text) const {
  declared.assign(kStylePropertyCount, std::nullopt);
  declared_text.assign(kStylePropertyCount, "");
  std::vector<StyleDeclaration> declarations =
      rule ? rule->declarations
           : (node ? InlineDeclarations(*node)
                   : std::vector<StyleDeclaration>{});
  std::unordered_map<std::string, TokenList> variables;
  const std::string base = (rule && selection_.sheet >= 0 &&
                            selection_.sheet < static_cast<int>(sheets_.size()))
                               ? sheets_[selection_.sheet].res_path
                               : doc_path_;
  for (const auto& d : declarations) {
    for (const auto& e : ExpandDeclaration(d.property, d.tokens)) {
      declared_text[static_cast<size_t>(e.id)] = TokensToString(e.tokens);
      TokenList tokens;
      if (!SubstituteVariables(e.tokens, variables, tokens)) continue;
      if (auto v = ParseStyleValue(e.id, tokens, base))
        declared[static_cast<size_t>(e.id)] = *v;
    }
  }
}

void UIBuilder::SetStyle(UxmlNode* node, StyleRule* rule,
                         std::string_view property, std::string_view value,
                         bool coalesced) {
  const bool has_rule = rule && selection_.sheet >= 0 &&
                        selection_.sheet < static_cast<int>(sheets_.size());
  if (!has_rule && !node) return;
  if (!coalesced) BeginEdit();
  if (has_rule) {
    rule->SetDeclaration(property, value);
    sheets_[selection_.sheet].dirty = true;
  } else if (node) {
    auto decls = InlineDeclarations(*node);
    bool found = false;
    for (auto& d : decls) {
      if (d.property == property) {
        d.value = std::string(value);
        found = true;
      }
    }
    if (!found)
      decls.push_back({std::string(property), std::string(value), {}, 0});
    SetInlineDeclarations(*node, decls);
  }
  MarkChanged(coalesced);
  if (!coalesced) CommitEdit();
}

void UIBuilder::UnsetStyle(UxmlNode* node, StyleRule* rule,
                           std::string_view property) {
  const bool has_rule = rule && selection_.sheet >= 0 &&
                        selection_.sheet < static_cast<int>(sheets_.size());
  if (!has_rule && !node) return;
  auto covers = [&](const StyleDeclaration& d) {
    if (d.property == property) return true;
    for (const auto& e : ExpandDeclaration(d.property, d.tokens)) {
      if (GetStylePropertyInfo(e.id).name == property) return true;
    }
    return false;
  };
  BeginEdit();
  if (has_rule) {
    std::erase_if(rule->declarations, covers);
    sheets_[selection_.sheet].dirty = true;
  } else if (node) {
    auto decls = InlineDeclarations(*node);
    std::erase_if(decls, covers);
    SetInlineDeclarations(*node, decls);
  }
  MarkChanged();
  CommitEdit();
}

void UIBuilder::SetVariable(StyleRule* rule, int sheet_idx,
                            const std::string& property,
                            const std::string& value, bool coalesced) {
  if (!rule || sheet_idx < 0 || sheet_idx >= static_cast<int>(sheets_.size()))
    return;
  if (!coalesced) BeginEdit();
  rule->SetDeclaration(property, value);
  sheets_[sheet_idx].dirty = true;
  MarkChanged(coalesced);
  if (!coalesced) CommitEdit();
}

void UIBuilder::RemoveVariable(StyleRule* rule, int sheet_idx,
                               size_t decl_index) {
  if (!rule || sheet_idx < 0 || sheet_idx >= static_cast<int>(sheets_.size()))
    return;
  if (decl_index >= rule->declarations.size()) return;
  BeginEdit();
  rule->declarations.erase(rule->declarations.begin() +
                           static_cast<ptrdiff_t>(decl_index));
  sheets_[sheet_idx].dirty = true;
  MarkChanged();
  CommitEdit();
}

bool UIBuilder::AddVariable(StyleRule* rule, int sheet_idx,
                            const std::string& property) {
  if (!rule || sheet_idx < 0 || sheet_idx >= static_cast<int>(sheets_.size()))
    return false;
  if (!property.starts_with("--") || property.size() <= 2) return false;
  BeginEdit();
  rule->SetDeclaration(property, "0");
  sheets_[sheet_idx].dirty = true;
  MarkChanged();
  CommitEdit();
  return true;
}

void UIBuilder::ExtractInlineStylesToClass(UxmlNode& node,
                                           const std::string& class_name) {
  std::string clean = class_name;
  if (clean.starts_with('.')) clean = clean.substr(1);
  if (clean.empty() || !ParseSelector("." + clean)) {
    console_.Error("\"" + class_name + "\" is not a valid class name");
    return;
  }
  BeginEdit();
  if (sheets_.empty()) {
    const std::string stem = fs::path(doc_path_).stem().string();
    doc_->root.style_sheets.push_back(stem + ".uss");
    SheetEntry entry;
    entry.src = stem + ".uss";
    entry.res_path = ResolveRelativePath(doc_path_, entry.src);
    std::string text;
    if (project_ && ReadFile(project_->Resolve(entry.res_path), text)) {
      entry.sheet = StyleSheet::Parse(text, entry.res_path);
    } else {
      entry.sheet = std::make_shared<StyleSheet>();
      entry.sheet->path = entry.res_path;
      entry.dirty = true;
    }
    sheets_.push_back(std::move(entry));
    active_sheet_ = 0;
  }
  auto& sheet = sheets_[active_sheet_];
  StyleRule* rule = sheet.sheet->FindRule("." + clean);
  if (!rule) rule = &sheet.sheet->AddRule("." + clean);
  for (const auto& d : InlineDeclarations(node))
    rule->SetDeclaration(d.property, d.value);
  sheet.dirty = true;
  node.RemoveAttribute("style");
  std::string classes =
      node.FindAttribute("class") ? *node.FindAttribute("class") : "";
  node.SetAttribute("class", classes.empty() ? clean : classes + " " + clean);
  MarkChanged();
  CommitEdit();
}

std::vector<UIBuilder::MatchingRuleInfo> UIBuilder::MatchingSelectors(
    VisualElement* element) const {
  std::vector<MatchingRuleInfo> result;
  if (!element || !resources_ || !panel_) return result;
  std::vector<const StyleSheet*> panel_sheets;
  if (auto theme = theme_.empty() ? resources_->DefaultTheme()
                                  : resources_->LoadStyleSheet(theme_)) {
    resources_->CollectSheets(theme, panel_sheets);
  }
  const auto sheets = ApplicableSheets(element, *resources_, panel_sheets);
  const auto matches = MatchRules(element, sheets);
  for (auto it = matches.rbegin(); it != matches.rend(); ++it) {
    MatchingRuleInfo info;
    info.selector_text = it->selector->text;
    info.sheet_file = fs::path(it->sheet->path).filename().string();
    for (size_t s = 0; s < sheets_.size(); s++) {
      if (sheets_[s].sheet.get() == it->sheet)
        info.sheet_index = static_cast<int>(s);
    }
    info.rule_order = it->rule_order;
    for (const auto& d : it->rule->declarations) {
      info.tooltip += d.property + ": " + d.value + ";\n";
    }
    result.push_back(std::move(info));
  }
  return result;
}

void UIBuilder::SetAttribute(UxmlNode& node, const std::string& name,
                             const std::string& value,
                             const std::string& default_value, bool coalesced) {
  if (!coalesced) BeginEdit();
  if (value == default_value && name != "text") {
    node.RemoveAttribute(name);
  } else {
    node.SetAttribute(name, value);
  }
  MarkChanged(coalesced);
  if (!coalesced) CommitEdit();
}

void UIBuilder::UnsetAttribute(UxmlNode& node, const std::string& name) {
  BeginEdit();
  node.RemoveAttribute(name);
  MarkChanged();
  CommitEdit();
}

void UIBuilder::SetClassList(UxmlNode& node,
                             const std::vector<std::string>& classes) {
  BeginEdit();
  std::string joined;
  for (const auto& c : classes) joined += (joined.empty() ? "" : " ") + c;
  if (joined.empty()) {
    node.RemoveAttribute("class");
  } else {
    node.SetAttribute("class", joined);
  }
  MarkChanged();
  CommitEdit();
}

void UIBuilder::AddBinding(UxmlNode& node) {
  BeginEdit();
  const UxmlTypeInfo* type = UxmlFactoryRegistry::Instance().Find(node.type);
  const std::string prop =
      node.FindAttribute("value") ||
              (type && type->name != "Label" && type->name != "Button")
          ? "value"
          : "text";
  node.bindings.push_back({prop, "", BindingMode::kToTarget});
  MarkChanged();
  CommitEdit();
}

void UIBuilder::RemoveBinding(UxmlNode& node, size_t idx) {
  if (idx >= node.bindings.size()) return;
  BeginEdit();
  node.bindings.erase(node.bindings.begin() + static_cast<ptrdiff_t>(idx));
  MarkChanged();
  CommitEdit();
}

void UIBuilder::UpdateBinding(UxmlNode& node, size_t idx,
                              const UI::UxmlBindingDesc& binding,
                              bool coalesced) {
  if (idx >= node.bindings.size()) return;
  if (!coalesced) BeginEdit();
  node.bindings[idx] = binding;
  MarkChanged(coalesced);
  if (!coalesced) CommitEdit();
}

// ---------------------------------------------------------------- Preview ---

void UIBuilder::RebuildPreview() {
  preview_dirty_ = false;
  preview_root_ = nullptr;
  hovered_node_ = nullptr;
  if (!doc_) return;
  if (!resources_) {
    resources_ = std::make_unique<UIResources>();
    resources_->on_error = [this](const std::string& message) {
      console_.Warn("UI Builder: " + message);
    };
  }
  resources_->SetResolver([project = project_](std::string_view path) {
    return project ? project->Resolve(path) : fs::path(std::string(path));
  });
  resources_->ClearOverrides();
  resources_->Reload();
  for (const auto& sheet : sheets_)
    resources_->Override(sheet.res_path, sheet.sheet);

  panel_ = std::make_unique<Panel>(resources_.get());
  PanelSettings settings;
  settings.scale = 1.0f;
  settings.theme_style_sheet = theme_;
  panel_->SetSettings(settings);
  if (clipboard_get) panel_->clipboard.get = clipboard_get;
  if (clipboard_set) panel_->clipboard.set = clipboard_set;
  auto root = std::make_unique<TemplateContainer>();
  root->AddToClassList("unity-ui-document__root");
  root->SetPickingMode(PickingMode::kIgnore);
  root->SetPseudoState(kPseudoRoot, true);
  auto& s = root->style();
  s.position = Position::kAbsolute;
  s.left = s.top = s.right = s.bottom = Length::Px(0);
  doc_->CloneTree(root.get(), *resources_);
  preview_root_ = panel_->visualTree()->Add(std::move(root));
}

void UIBuilder::UpdatePreview(RenderHost* host, float dt) {
  if (preview_dirty_ || !panel_) RebuildPreview();
  if (!panel_) {
    if (host) host->SetUIPreview(nullptr, 1, 1, background_);
    return;
  }
  PanelSettings settings = panel_->settings();
  if (settings.scale != 1.0f || settings.theme_style_sheet != theme_) {
    settings.scale = 1.0f;
    settings.theme_style_sheet = theme_;
    panel_->SetSettings(settings);
  }
  const glm::vec2 pixels(std::max(canvas_size_.x, 1),
                         std::max(canvas_size_.y, 1));
  panel_->Update(dt, pixels);
  if (host) {
    host->SetUIPreview(&panel_->drawData(), static_cast<int>(pixels.x),
                       static_cast<int>(pixels.y), background_);
  }
}

void UIBuilder::DispatchPreviewInput(const UIInputFrame& frame) {
  if (panel_) {
    panel_->DispatchInput(frame);
    ++preview_revision_;
  }
}

void UIBuilder::SetCanvasSize(glm::ivec2 size, bool fit) {
  size.x = std::clamp(size.x, 16, 8192);
  size.y = std::clamp(size.y, 16, 8192);
  if (canvas_size_ != size) {
    canvas_size_ = size;
    ++preview_revision_;
  }
  if (fit) fit_on_open_ = true;
}

void UIBuilder::SetZoom(float zoom) { zoom_ = std::clamp(zoom, 0.1f, 4.0f); }

void UIBuilder::SetPan(glm::vec2 pan) { pan_ = pan; }

void UIBuilder::SetBackground(glm::vec4 bg) {
  if (background_ != bg) {
    background_ = bg;
    ++preview_revision_;
  }
}

void UIBuilder::SetTheme(const std::string& theme) {
  if (theme_ != theme) {
    theme_ = theme;
    ++preview_revision_;
  }
}

void UIBuilder::SetPreviewMode(bool preview) {
  if (preview_mode_ != preview) {
    preview_mode_ = preview;
    drag_ = Handle::kNone;
    hovered_node_ = nullptr;
    selection_revision_++;
    ++preview_revision_;
  }
}

bool UIBuilder::FitIfRequested(glm::vec2 viewport_size) {
  if (!fit_on_open_ || viewport_size.x < 8.0f || viewport_size.y < 8.0f)
    return false;
  FitToViewport(viewport_size);
  fit_on_open_ = false;
  return true;
}

void UIBuilder::FitToViewport(glm::vec2 viewport_size) {
  if (viewport_size.x < 8.0f || viewport_size.y < 8.0f) return;
  zoom_ =
      std::min((viewport_size.x - 40.0f) / static_cast<float>(canvas_size_.x),
               (viewport_size.y - 40.0f) / static_cast<float>(canvas_size_.y));
  zoom_ = std::clamp(zoom_, 0.1f, 4.0f);
  pan_ = {0.0f, 0.0f};
}

void UIBuilder::ResetZoom1To1() {
  zoom_ = 1.0f;
  pan_ = {0.0f, 0.0f};
}

glm::vec2 UIBuilder::ComputeCanvasOrigin(glm::vec2 viewport_size) const {
  const glm::vec2 canvas_px(std::round(canvas_size_.x * zoom_),
                            std::round(canvas_size_.y * zoom_));
  return glm::vec2(std::round((viewport_size.x - canvas_px.x) * 0.5f + pan_.x),
                   std::round((viewport_size.y - canvas_px.y) * 0.5f + pan_.y));
}

glm::vec2 UIBuilder::ScreenToCanvas(glm::vec2 local_mouse,
                                    glm::vec2 origin) const {
  const float safe_zoom = std::max(zoom_, 0.05f);
  return (local_mouse - origin) / safe_zoom;
}

glm::vec2 UIBuilder::CanvasToScreen(glm::vec2 canvas_point,
                                    glm::vec2 origin) const {
  return origin + canvas_point * zoom_;
}

bool UIBuilder::IsElementAbsolute(const VisualElement* element) {
  return element && element->resolvedStyle().position == Position::kAbsolute;
}

void UIBuilder::SetZoomAnchored(float new_zoom,
                                std::optional<glm::vec2> local_mouse,
                                std::optional<glm::vec2> viewport_size) {
  const float old_zoom = std::max(zoom_, 0.05f);
  const float clamped = std::clamp(new_zoom, 0.1f, 4.0f);
  if (std::abs(clamped - old_zoom) < 1e-6f) return;

  if (local_mouse && viewport_size) {
    // Keep the exact canvas point under `local_mouse` stationary.
    const glm::vec2 old_origin = ComputeCanvasOrigin(*viewport_size);
    const glm::vec2 doc_pt = (*local_mouse - old_origin) / old_zoom;
    zoom_ = clamped;
    const glm::vec2 new_canvas_px(std::round(canvas_size_.x * zoom_),
                                  std::round(canvas_size_.y * zoom_));
    pan_ =
        *local_mouse - doc_pt * zoom_ - (*viewport_size - new_canvas_px) * 0.5f;
  } else {
    const float ratio = clamped / old_zoom;
    zoom_ = clamped;
    pan_ *= ratio;
  }
}

void UIBuilder::ZoomBy(float factor, std::optional<glm::vec2> local_mouse,
                       std::optional<glm::vec2> viewport_size) {
  if (factor <= 0.0f) return;
  SetZoomAnchored(zoom_ * factor, local_mouse, viewport_size);
}

VisualElement* UIBuilder::PickForEditing(glm::vec2 point) const {
  if (!preview_root_) return nullptr;
  VisualElement* found = nullptr;
  std::function<void(VisualElement*)> walk = [&](VisualElement* e) {
    if (e->resolvedStyle().display == DisplayStyle::kNone) return;
    if (e->uxmlSource && e != preview_root_ && e->worldBound().Contains(point))
      found = e;
    for (const auto& child : e->hierarchyChildren()) walk(child.get());
  };
  walk(preview_root_);
  return found;
}

VisualElement* UIBuilder::CyclePickForEditing(glm::vec2 point) const {
  if (!preview_root_) return nullptr;
  std::vector<VisualElement*> hits;
  std::function<void(VisualElement*)> walk = [&](VisualElement* e) {
    if (e->resolvedStyle().display == DisplayStyle::kNone) return;
    if (e->uxmlSource && e != preview_root_ && e->worldBound().Contains(point))
      hits.push_back(e);
    for (const auto& child : e->hierarchyChildren()) walk(child.get());
  };
  walk(preview_root_);
  if (hits.empty()) return nullptr;
  // Walk backwards (topmost first) and cycle to the next layer under the
  // cursor.
  const UxmlNode* cur = const_cast<UIBuilder*>(this)->SelectedNode();
  for (int i = static_cast<int>(hits.size()) - 1; i >= 0; --i) {
    if (hits[static_cast<size_t>(i)]->uxmlSource == cur) {
      const int next = (i == 0) ? static_cast<int>(hits.size()) - 1 : i - 1;
      return hits[static_cast<size_t>(next)];
    }
  }
  return hits.back();
}

UIBuilder::Handle UIBuilder::HitTestHandle(glm::vec2 local_mouse,
                                           glm::vec2 origin) const {
  if (preview_mode_) return Handle::kNone;
  UxmlNode* node = const_cast<UIBuilder*>(this)->SelectedNode();
  VisualElement* element = ElementFor(node);
  if (!element) return Handle::kNone;
  const Rect b = element->worldBound();
  const glm::vec2 min = CanvasToScreen({b.x, b.y}, origin);
  const glm::vec2 max = CanvasToScreen({b.xMax(), b.yMax()}, origin);
  const glm::vec2 mid((min.x + max.x) * 0.5f, (min.y + max.y) * 0.5f);
  const bool is_abs = IsElementAbsolute(element);
  constexpr float kHitRadius = 8.0f;
  auto near_pt = [&](glm::vec2 p) {
    return std::abs(local_mouse.x - p.x) <= kHitRadius &&
           std::abs(local_mouse.y - p.y) <= kHitRadius;
  };
  if (near_pt(max)) return Handle::kCorner;
  if (is_abs) {
    if (near_pt(min)) return Handle::kTopLeft;
    if (near_pt({max.x, min.y})) return Handle::kTopRight;
    if (near_pt({min.x, max.y})) return Handle::kBottomLeft;
  }
  if (near_pt({max.x, mid.y})) return Handle::kRight;
  if (near_pt({mid.x, max.y})) return Handle::kBottom;
  if (is_abs) {
    if (near_pt({min.x, mid.y})) return Handle::kLeft;
    if (near_pt({mid.x, min.y})) return Handle::kTop;
  }
  if (local_mouse.x >= min.x && local_mouse.y >= min.y &&
      local_mouse.x <= max.x && local_mouse.y <= max.y && is_abs) {
    return Handle::kMove;
  }
  return Handle::kNone;
}

void UIBuilder::OnCanvasWheel(float wheel_delta, float wheel_h, bool ctrl_down,
                              std::optional<glm::vec2> local_mouse,
                              std::optional<glm::vec2> viewport_size) {
  if (ctrl_down && wheel_delta != 0.0f) {
    SetZoomAnchored(zoom_ * std::pow(1.15f, wheel_delta), local_mouse,
                    viewport_size);
  } else if (wheel_delta != 0.0f || wheel_h != 0.0f) {
    pan_.y += wheel_delta * 40.0f;
    pan_.x += wheel_h * 40.0f;
  }
}

void UIBuilder::OnCanvasMouseDown(glm::vec2 local_mouse, glm::vec2 origin,
                                  int button, bool alt_down) {
  drag_start_mouse_ = local_mouse;
  if (button == 1 || alt_down) {
    drag_ = Handle::kPan;
    return;
  }
  if (preview_mode_ || button != 0) return;

  const glm::vec2 point = ScreenToCanvas(local_mouse, origin);
  VisualElement* hover = PickForEditing(point);
  UxmlNode* node = SelectedNode();
  drag_ = HitTestHandle(local_mouse, origin);
  if (drag_ == Handle::kNone ||
      (drag_ == Handle::kMove && hover && hover->uxmlSource != node)) {
    if (hover) {
      if (auto path = PathOf(static_cast<const UxmlNode*>(hover->uxmlSource))) {
        Select({Selection::Kind::kElement, *path});
      }
    } else {
      Select({Selection::Kind::kDocument});
    }
    drag_ = Handle::kNone;
    VisualElement* element = ElementFor(SelectedNode());
    if (IsElementAbsolute(element)) {
      drag_ = Handle::kMove;
    }
  }
  if (drag_ != Handle::kNone && drag_ != Handle::kPan) {
    VisualElement* element = ElementFor(SelectedNode());
    if (element) {
      drag_start_size_ = {element->layout().width, element->layout().height};
      drag_start_pos_ = {element->layout().x, element->layout().y};
      BeginEdit();
    } else {
      drag_ = Handle::kNone;
    }
  }
}

void UIBuilder::OnCanvasDoubleClick(glm::vec2 local_mouse, glm::vec2 origin) {
  if (preview_mode_) return;
  const glm::vec2 point = ScreenToCanvas(local_mouse, origin);
  VisualElement* target = CyclePickForEditing(point);
  if (target) {
    if (auto path = PathOf(static_cast<const UxmlNode*>(target->uxmlSource))) {
      Select({Selection::Kind::kElement, *path});
    }
  }
}

void UIBuilder::OnCanvasMouseDrag(glm::vec2 local_mouse,
                                  glm::vec2 mouse_delta) {
  if (drag_ == Handle::kNone) return;
  if (drag_ == Handle::kPan) {
    pan_ += mouse_delta;
    return;
  }
  UxmlNode* node = SelectedNode();
  const glm::vec2 delta = local_mouse - drag_start_mouse_;
  if (!node || (delta.x == 0.0f && delta.y == 0.0f)) return;
  const float safe_zoom = std::max(zoom_, 0.05f);
  const glm::vec2 doc_delta = delta / safe_zoom;
  auto px_str = [](float v) {
    return std::format("{}px", static_cast<int>(std::round(v)));
  };
  auto dim_str = [&](float v) { return px_str(std::max(0.0f, v)); };

  const float new_w_right = std::max(0.0f, drag_start_size_.x + doc_delta.x);
  const float new_h_bottom = std::max(0.0f, drag_start_size_.y + doc_delta.y);
  const float clamped_dx_left =
      std::min(doc_delta.x, std::max(0.0f, drag_start_size_.x));
  const float clamped_dy_top =
      std::min(doc_delta.y, std::max(0.0f, drag_start_size_.y));

  switch (drag_) {
    case Handle::kRight:
      SetStyle(node, nullptr, "width", dim_str(new_w_right), true);
      break;
    case Handle::kBottom:
      SetStyle(node, nullptr, "height", dim_str(new_h_bottom), true);
      break;
    case Handle::kCorner:
      SetStyle(node, nullptr, "width", dim_str(new_w_right), true);
      SetStyle(node, nullptr, "height", dim_str(new_h_bottom), true);
      break;
    case Handle::kLeft:
      SetStyle(node, nullptr, "left",
               px_str(drag_start_pos_.x + clamped_dx_left), true);
      SetStyle(node, nullptr, "width",
               dim_str(drag_start_size_.x - clamped_dx_left), true);
      break;
    case Handle::kTop:
      SetStyle(node, nullptr, "top", px_str(drag_start_pos_.y + clamped_dy_top),
               true);
      SetStyle(node, nullptr, "height",
               dim_str(drag_start_size_.y - clamped_dy_top), true);
      break;
    case Handle::kTopLeft:
      SetStyle(node, nullptr, "left",
               px_str(drag_start_pos_.x + clamped_dx_left), true);
      SetStyle(node, nullptr, "top", px_str(drag_start_pos_.y + clamped_dy_top),
               true);
      SetStyle(node, nullptr, "width",
               dim_str(drag_start_size_.x - clamped_dx_left), true);
      SetStyle(node, nullptr, "height",
               dim_str(drag_start_size_.y - clamped_dy_top), true);
      break;
    case Handle::kTopRight:
      SetStyle(node, nullptr, "top", px_str(drag_start_pos_.y + clamped_dy_top),
               true);
      SetStyle(node, nullptr, "width", dim_str(new_w_right), true);
      SetStyle(node, nullptr, "height",
               dim_str(drag_start_size_.y - clamped_dy_top), true);
      break;
    case Handle::kBottomLeft:
      SetStyle(node, nullptr, "left",
               px_str(drag_start_pos_.x + clamped_dx_left), true);
      SetStyle(node, nullptr, "width",
               dim_str(drag_start_size_.x - clamped_dx_left), true);
      SetStyle(node, nullptr, "height", dim_str(new_h_bottom), true);
      break;
    case Handle::kMove:
      if (std::abs(delta.x) + std::abs(delta.y) < 3.0f) return;
      SetStyle(node, nullptr, "left", px_str(drag_start_pos_.x + doc_delta.x),
               true);
      SetStyle(node, nullptr, "top", px_str(drag_start_pos_.y + doc_delta.y),
               true);
      break;
    default:
      break;
  }
}

void UIBuilder::OnCanvasMouseUp() {
  if (drag_ != Handle::kNone && drag_ != Handle::kPan) CommitEdit();
  drag_ = Handle::kNone;
}

bool UIBuilder::UpdateHoveredElement(glm::vec2 local_mouse, glm::vec2 origin) {
  const UxmlNode* prev = hovered_node_;
  if (preview_mode_) {
    hovered_node_ = nullptr;
    return hovered_node_ != prev;
  }
  const glm::vec2 point = ScreenToCanvas(local_mouse, origin);
  VisualElement* hover = PickForEditing(point);
  hovered_node_ =
      hover ? static_cast<const UxmlNode*>(hover->uxmlSource) : nullptr;
  return hovered_node_ != prev;
}

void UIBuilder::SetHoveredNode(const UxmlNode* node) { hovered_node_ = node; }

void UIBuilder::RenderCanvasOverlay(OverlayCanvas& draw,
                                    glm::vec2 origin) const {
  if (preview_mode_ || zoom_ <= 0.0f) return;

  // Draw subtle frame border around the document artboard.
  const glm::vec2 art_min = CanvasToScreen({0.0f, 0.0f}, origin);
  const glm::vec2 art_max = CanvasToScreen(
      {static_cast<float>(canvas_size_.x), static_cast<float>(canvas_size_.y)},
      origin);
  constexpr OverlayColor kArtboardBorder{255, 255, 255, 55};
  draw.AddRect(art_min, art_max, kArtboardBorder, 0.0f, 1.0f);

  auto to_screen = [&](float x, float y) {
    return CanvasToScreen({x, y}, origin);
  };
  UxmlNode* selected_node = const_cast<UIBuilder*>(this)->SelectedNode();
  if (hovered_node_ && hovered_node_ != selected_node) {
    if (auto* hover = ElementFor(hovered_node_)) {
      const Rect b = hover->worldBound();
      draw.AddRect(to_screen(b.x, b.y), to_screen(b.xMax(), b.yMax()),
                   kHoverColor, 0.0f, 1.0f);
    }
  }

  VisualElement* element = ElementFor(selected_node);
  if (!element) return;
  const Rect b = element->worldBound();
  const ComputedStyle& s = element->resolvedStyle();
  const float parent_width = element->hierarchyParent()
                                 ? element->hierarchyParent()->layout().width
                                 : 0.0f;
  const float ml = s.marginLeft.Resolve(parent_width),
              mr = s.marginRight.Resolve(parent_width);
  const float mt = s.marginTop.Resolve(parent_width),
              mb = s.marginBottom.Resolve(parent_width);
  const glm::vec2 outer_min = to_screen(b.x - ml, b.y - mt);
  const glm::vec2 outer_max = to_screen(b.xMax() + mr, b.yMax() + mb);
  const glm::vec2 min = to_screen(b.x, b.y);
  const glm::vec2 max = to_screen(b.xMax(), b.yMax());
  draw.AddRectFilled(outer_min, glm::vec2(outer_max.x, min.y), kMarginColor);
  draw.AddRectFilled(glm::vec2(outer_min.x, max.y), outer_max, kMarginColor);
  draw.AddRectFilled(glm::vec2(outer_min.x, min.y), glm::vec2(min.x, max.y),
                     kMarginColor);
  draw.AddRectFilled(glm::vec2(max.x, min.y), glm::vec2(outer_max.x, max.y),
                     kMarginColor);

  const Rect content = element->contentRect();
  const glm::vec2 cmin = to_screen(b.x + content.x, b.y + content.y);
  const glm::vec2 cmax = to_screen(b.x + content.xMax(), b.y + content.yMax());
  draw.AddRectFilled(min, glm::vec2(max.x, cmin.y), kPaddingColor);
  draw.AddRectFilled(glm::vec2(min.x, cmax.y), max, kPaddingColor);
  draw.AddRectFilled(glm::vec2(min.x, cmin.y), glm::vec2(cmin.x, cmax.y),
                     kPaddingColor);
  draw.AddRectFilled(glm::vec2(cmax.x, cmin.y), glm::vec2(max.x, cmax.y),
                     kPaddingColor);

  draw.AddRect(min, max, kSelectionColor, 0.0f, 2.0f);
  constexpr OverlayColor kWhite{255, 255, 255, 255};
  const glm::vec2 mid((min.x + max.x) * 0.5f, (min.y + max.y) * 0.5f);
  auto draw_handle = [&](glm::vec2 h) {
    draw.AddRectFilled(glm::vec2(h.x - 4.0f, h.y - 4.0f),
                       glm::vec2(h.x + 4.0f, h.y + 4.0f), kWhite);
    draw.AddRect(glm::vec2(h.x - 4.0f, h.y - 4.0f),
                 glm::vec2(h.x + 4.0f, h.y + 4.0f), kSelectionColor);
  };
  draw_handle(max);
  draw_handle({max.x, mid.y});
  draw_handle({mid.x, max.y});
  if (IsElementAbsolute(element)) {
    draw_handle(min);
    draw_handle({max.x, min.y});
    draw_handle({min.x, max.y});
    draw_handle({min.x, mid.y});
    draw_handle({mid.x, min.y});
  }

  const std::string size_label =
      std::format("{} × {}", static_cast<int>(std::round(b.width)),
                  static_cast<int>(std::round(b.height)));
  const float pill_w = std::max(54.0f, size_label.size() * 7.0f + 12.0f);
  const glm::vec2 pill_min(min.x, max.y + 5.0f);
  const glm::vec2 pill_max(min.x + pill_w, max.y + 23.0f);
  draw.AddRectFilled(pill_min, pill_max, OverlayColor{22, 26, 36, 225}, 4.0f);
  draw.AddRect(pill_min, pill_max, kSelectionColor, 4.0f, 1.0f);
  draw.AddText(glm::vec2(pill_min.x + 6.0f, pill_min.y + 3.0f), kWhite,
               size_label);
}

void UIBuilder::DropNewTypeAtPoint(const std::string& type_name,
                                   glm::vec2 local_mouse, glm::vec2 origin) {
  if (!doc_) return;
  const glm::vec2 pt = ScreenToCanvas(local_mouse, origin);
  VisualElement* target = PickForEditing(pt);
  std::vector<int> parent;
  if (target) {
    if (auto p = PathOf(static_cast<const UxmlNode*>(target->uxmlSource)))
      parent = *p;
  }
  UxmlNode* parent_node = NodeAt(parent);
  if (parent_node && !parent.empty() && !IsContainerType(parent_node->type)) {
    parent.pop_back();
    parent_node = NodeAt(parent);
  }
  const int index =
      parent_node ? static_cast<int>(parent_node->children.size()) : 0;
  InsertNode(parent, index, NewNode(type_name));
}

void UIBuilder::DropTemplateAtPoint(const std::string& template_res_path,
                                    glm::vec2 local_mouse, glm::vec2 origin) {
  if (!doc_) return;
  const glm::vec2 pt = ScreenToCanvas(local_mouse, origin);
  VisualElement* target = PickForEditing(pt);
  std::vector<int> parent;
  if (target) {
    if (auto p = PathOf(static_cast<const UxmlNode*>(target->uxmlSource)))
      parent = *p;
  }
  UxmlNode* parent_node = NodeAt(parent);
  if (parent_node && !parent.empty() && !IsContainerType(parent_node->type)) {
    parent.pop_back();
    parent_node = NodeAt(parent);
  }
  const int index =
      parent_node ? static_cast<int>(parent_node->children.size()) : 0;
  std::string name = fs::path(template_res_path).stem().string();
  BeginEdit();
  if (!doc_->FindTemplate(name)) {
    doc_->templates.push_back({name, RelativeToDocument(template_res_path)});
  }
  UxmlNode instance;
  instance.type = "Instance";
  instance.attributes.push_back({"template", name});
  InsertNode(parent, index, std::move(instance));
}

}  // namespace Mercury
