// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#include "animator_window.h"

#include <algorithm>
#include <cmath>
#include <filesystem>
#include <queue>
#include <set>

namespace Mercury {

namespace fs = std::filesystem;

namespace {

constexpr size_t kMaxUndoDepth = 100;
constexpr glm::vec2 kDefaultEntryPos(60.0f, 120.0f);
constexpr glm::vec2 kDefaultAnyStatePos(60.0f, 260.0f);

}  // namespace

AnimatorWindow::AnimatorWindow(Console& console) : console_(console) {}

void AnimatorWindow::SetProject(std::shared_ptr<Project> project) {
  project_ = std::move(project);
  Close();
}

bool AnimatorWindow::Open(const std::string& res_path) {
  if (!project_ || res_path.empty()) return false;
  const fs::path file = project_->Resolve(res_path);
  if (file.empty()) {
    console_.Error("Animator: path escapes project root: " + res_path);
    return false;
  }
  std::string error;
  std::vector<std::string> warnings;
  auto loaded = AnimatorController::Load(file.string(), &error, &warnings);
  if (!loaded) {
    console_.Error("Could not open animator controller " + res_path + ": " +
                   error);
    return false;
  }
  path_ = res_path;
  controller_ = std::move(*loaded);
  warnings_ = std::move(warnings);
  EnsureLayerDefaults();
  layer_ = 0;
  selection_ = {};
  for (size_t i = 0; i < controller_.Layers().size(); ++i) {
    EnsurePositionsInitialized(static_cast<int>(i));
  }
  dirty_ = false;
  undo_.clear();
  redo_.clear();
  edit_open_ = false;
  edit_dirty_ = false;
  last_committed_ = {controller_, layer_, selection_};
  loaded_model_path_.clear();
  RefreshModelInfo();
  RecomputeWarnings();
  ++state_revision_;
  return true;
}

void AnimatorWindow::Close() {
  path_.clear();
  controller_ = AnimatorController{};
  warnings_.clear();
  available_clips_.clear();
  available_nodes_.clear();
  loaded_model_path_.clear();
  dirty_ = false;
  layer_ = 0;
  selection_ = {};
  undo_.clear();
  redo_.clear();
  edit_open_ = false;
  edit_dirty_ = false;
  ++state_revision_;
}

bool AnimatorWindow::Save() {
  if (!project_ || path_.empty()) return false;
  const fs::path file = project_->Resolve(path_);
  if (file.empty()) {
    console_.Error("Animator: path escapes project root: " + path_);
    return false;
  }
  // Round-trip validate before writing so broken references are surfaced.
  const std::string text = controller_.SaveToString();
  std::string error;
  std::vector<std::string> warnings;
  if (!AnimatorController::FromString(text, &error, &warnings)) {
    console_.Error("Could not save " + path_ + ": " + error);
    return false;
  }
  if (!controller_.Save(file)) {
    console_.Error("Could not write " + path_);
    return false;
  }
  dirty_ = false;
  warnings_ = std::move(warnings);
  RecomputeWarnings();
  ++state_revision_;
  console_.Info("Saved " + path_);
  return true;
}

void AnimatorWindow::Undo() {
  CommitEdit();
  if (undo_.empty()) return;
  redo_.push_back({controller_, layer_, selection_});
  Snapshot snap = std::move(undo_.back());
  undo_.pop_back();
  controller_ = std::move(snap.controller);
  layer_ = snap.layer;
  selection_ = snap.selection;
  EnsureLayerDefaults();
  if (selection_.kind == Selection::Kind::kState) {
    const auto* l = SelectedLayer();
    if (!l || selection_.index < 0 ||
        selection_.index >= static_cast<int>(l->states.size())) {
      selection_ = {};
    }
  } else if (selection_.kind == Selection::Kind::kTransition) {
    const auto* l = SelectedLayer();
    if (!l || selection_.index < 0 ||
        selection_.index >= static_cast<int>(l->transitions.size())) {
      selection_ = {};
    }
  }
  last_committed_ = {controller_, layer_, selection_};
  dirty_ = true;
  RefreshModelInfo();
  RecomputeWarnings();
  ++state_revision_;
}

void AnimatorWindow::Redo() {
  CommitEdit();
  if (redo_.empty()) return;
  undo_.push_back({controller_, layer_, selection_});
  Snapshot snap = std::move(redo_.back());
  redo_.pop_back();
  controller_ = std::move(snap.controller);
  layer_ = snap.layer;
  selection_ = snap.selection;
  EnsureLayerDefaults();
  if (selection_.kind == Selection::Kind::kState) {
    const auto* l = SelectedLayer();
    if (!l || selection_.index < 0 ||
        selection_.index >= static_cast<int>(l->states.size())) {
      selection_ = {};
    }
  } else if (selection_.kind == Selection::Kind::kTransition) {
    const auto* l = SelectedLayer();
    if (!l || selection_.index < 0 ||
        selection_.index >= static_cast<int>(l->transitions.size())) {
      selection_ = {};
    }
  }
  last_committed_ = {controller_, layer_, selection_};
  dirty_ = true;
  RefreshModelInfo();
  RecomputeWarnings();
  ++state_revision_;
}

void AnimatorWindow::BeginEdit() {
  if (edit_open_) return;
  edit_open_ = true;
  edit_dirty_ = false;
  last_committed_ = {controller_, layer_, selection_};
}

void AnimatorWindow::CommitEdit() {
  if (!edit_open_) return;
  edit_open_ = false;
  if (!edit_dirty_) return;
  edit_dirty_ = false;
  if (controller_.SaveToString() == last_committed_.controller.SaveToString()) {
    return;
  }
  Checkpoint();
}

void AnimatorWindow::Checkpoint() {
  undo_.push_back(std::move(last_committed_));
  if (undo_.size() > kMaxUndoDepth) undo_.erase(undo_.begin());
  redo_.clear();
  last_committed_ = {controller_, layer_, selection_};
}

void AnimatorWindow::MarkChanged(bool coalesced) {
  dirty_ = true;
  if (edit_open_) edit_dirty_ = true;
  if (!coalesced && !edit_open_) {
    Checkpoint();
  }
  RecomputeWarnings();
  ++state_revision_;
}

void AnimatorWindow::RefreshModelInfo() {
  const std::string& model_res = controller_.GetModel();
  if (model_res == loaded_model_path_) return;
  loaded_model_path_ = model_res;
  available_clips_.clear();
  available_nodes_.clear();
  if (!project_ || model_res.empty()) return;
  const fs::path file = project_->Resolve(model_res);
  std::error_code ec;
  if (file.empty() || !fs::exists(file, ec) || ec) return;
  ModelImportSettings defaults;
  defaults.allowed_root = project_->GetRoot();
  const ModelImportSettings settings =
      ModelImportSettings::ForFile(file.string(), defaults);
  auto model = Model::Load(file.string(), settings);
  if (!model) return;
  for (const auto& clip : model->Clips()) {
    available_clips_.push_back(clip.name);
  }
  for (const auto& node : model->Nodes()) {
    if (!node.name.empty()) available_nodes_.push_back(node.name);
  }
}

void AnimatorWindow::RecomputeWarnings() {
  warnings_.clear();
  std::string error;
  AnimatorController::FromString(controller_.SaveToString(), &error,
                                 &warnings_);
  if (!error.empty()) warnings_.push_back(error);
  if (!available_clips_.empty()) {
    auto has_clip = [&](const std::string& clip) {
      if (clip.empty()) return true;
      for (const std::string& avail : available_clips_) {
        if (avail == clip) return true;
        const size_t bar = avail.rfind('|');
        if (bar != std::string::npos && avail.substr(bar + 1) == clip) {
          return true;
        }
      }
      return false;
    };
    for (const auto& layer : controller_.Layers()) {
      for (const auto& state : layer.states) {
        if (state.blend == AnimatorState::Blend::kClip) {
          if (!has_clip(state.clip)) {
            warnings_.push_back("state \"" + state.name +
                                "\" references clip \"" + state.clip +
                                "\" not found in model");
          }
        } else {
          for (const auto& m : state.motions) {
            if (!has_clip(m.clip)) {
              warnings_.push_back("blend state \"" + state.name +
                                  "\" references clip \"" + m.clip +
                                  "\" not found in model");
            }
          }
        }
      }
    }
  }
}

void AnimatorWindow::EnsureLayerDefaults() {
  if (controller_.MutableLayers().empty()) {
    AnimatorLayer base;
    base.name = "Base";
    base.weight = 1.0f;
    base.entry_pos = kDefaultEntryPos;
    base.any_state_pos = kDefaultAnyStatePos;
    controller_.MutableLayers().push_back(std::move(base));
  }
  if (layer_ < 0 || layer_ >= static_cast<int>(controller_.Layers().size())) {
    layer_ = 0;
  }
}

AnimatorLayer* AnimatorWindow::MutableLayer(int layer_idx) {
  auto& layers = controller_.MutableLayers();
  if (layer_idx < 0 || layer_idx >= static_cast<int>(layers.size())) {
    return nullptr;
  }
  return &layers[layer_idx];
}

const AnimatorLayer* AnimatorWindow::SelectedLayer() const {
  const auto& layers = controller_.Layers();
  if (layer_ < 0 || layer_ >= static_cast<int>(layers.size())) return nullptr;
  return &layers[layer_];
}

void AnimatorWindow::SelectLayer(int index) {
  if (index < 0 || index >= static_cast<int>(controller_.Layers().size())) {
    return;
  }
  if (layer_ == index) return;
  layer_ = index;
  selection_ = {};
  EnsurePositionsInitialized(layer_);
  ++state_revision_;
}

void AnimatorWindow::Select(Selection selection) {
  if (selection_ == selection) return;
  selection_ = selection;
  ++state_revision_;
}

void AnimatorWindow::EnsurePositionsInitialized(int layer_idx) {
  AnimatorLayer* layer = MutableLayer(layer_idx);
  if (!layer) return;
  bool any_missing = !layer->entry_pos || !layer->any_state_pos;
  for (const auto& s : layer->states) {
    if (!s.editor_pos) {
      any_missing = true;
      break;
    }
  }
  if (!any_missing) return;
  if (!layer->entry_pos) layer->entry_pos = kDefaultEntryPos;
  if (!layer->any_state_pos) layer->any_state_pos = kDefaultAnyStatePos;

  // Assign deterministic BFS columns to states that don't have saved positions.
  const int n = static_cast<int>(layer->states.size());
  std::vector<int> depth(n, -1);
  std::queue<int> q;
  if (n > 0) {
    const int start = std::clamp(layer->default_state, 0, n - 1);
    depth[start] = 0;
    q.push(start);
  }
  while (!q.empty()) {
    const int u = q.front();
    q.pop();
    for (const auto& tr : layer->transitions) {
      if (tr.from == u && tr.to >= 0 && tr.to < n && depth[tr.to] == -1) {
        depth[tr.to] = depth[u] + 1;
        q.push(tr.to);
      }
    }
  }
  int max_depth = 0;
  for (int i = 0; i < n; ++i) {
    if (depth[i] >= 0) max_depth = std::max(max_depth, depth[i]);
  }
  for (int i = 0; i < n; ++i) {
    if (depth[i] < 0) depth[i] = max_depth + 1;
  }
  std::vector<int> row_in_col(max_depth + 2, 0);
  for (int i = 0; i < n; ++i) {
    const int col = depth[i];
    const int row = row_in_col[col]++;
    if (!layer->states[i].editor_pos) {
      layer->states[i].editor_pos =
          glm::vec2(300.0f + col * 240.0f, 120.0f + row * 120.0f);
    }
  }
}

glm::vec2 AnimatorWindow::StatePos(int layer_idx, int state_idx) const {
  const auto& layers = controller_.Layers();
  if (layer_idx < 0 || layer_idx >= static_cast<int>(layers.size())) {
    return glm::vec2(0.0f);
  }
  const auto& states = layers[layer_idx].states;
  if (state_idx < 0 || state_idx >= static_cast<int>(states.size())) {
    return glm::vec2(0.0f);
  }
  if (states[state_idx].editor_pos) return *states[state_idx].editor_pos;
  return glm::vec2(300.0f + state_idx * 240.0f, 120.0f);
}

glm::vec2 AnimatorWindow::EntryPos(int layer_idx) const {
  const auto& layers = controller_.Layers();
  if (layer_idx < 0 || layer_idx >= static_cast<int>(layers.size())) {
    return kDefaultEntryPos;
  }
  return layers[layer_idx].entry_pos.value_or(kDefaultEntryPos);
}

glm::vec2 AnimatorWindow::AnyStatePos(int layer_idx) const {
  const auto& layers = controller_.Layers();
  if (layer_idx < 0 || layer_idx >= static_cast<int>(layers.size())) {
    return kDefaultAnyStatePos;
  }
  return layers[layer_idx].any_state_pos.value_or(kDefaultAnyStatePos);
}

void AnimatorWindow::SetStatePos(int layer_idx, int state_idx, glm::vec2 pos,
                                 bool coalesced) {
  AnimatorLayer* layer = MutableLayer(layer_idx);
  if (!layer || state_idx < 0 ||
      state_idx >= static_cast<int>(layer->states.size()) ||
      !std::isfinite(pos.x) || !std::isfinite(pos.y)) {
    return;
  }
  if (layer->states[state_idx].editor_pos &&
      layer->states[state_idx].editor_pos->x == pos.x &&
      layer->states[state_idx].editor_pos->y == pos.y) {
    return;
  }
  layer->states[state_idx].editor_pos = pos;
  MarkChanged(coalesced);
}

void AnimatorWindow::SetEntryPos(int layer_idx, glm::vec2 pos, bool coalesced) {
  AnimatorLayer* layer = MutableLayer(layer_idx);
  if (!layer || !std::isfinite(pos.x) || !std::isfinite(pos.y)) return;
  const glm::vec2 cur = layer->entry_pos.value_or(kDefaultEntryPos);
  if (layer->entry_pos && cur.x == pos.x && cur.y == pos.y) return;
  layer->entry_pos = pos;
  MarkChanged(coalesced);
}

void AnimatorWindow::SetAnyStatePos(int layer_idx, glm::vec2 pos,
                                    bool coalesced) {
  AnimatorLayer* layer = MutableLayer(layer_idx);
  if (!layer || !std::isfinite(pos.x) || !std::isfinite(pos.y)) return;
  const glm::vec2 cur = layer->any_state_pos.value_or(kDefaultAnyStatePos);
  if (layer->any_state_pos && cur.x == pos.x && cur.y == pos.y) return;
  layer->any_state_pos = pos;
  MarkChanged(coalesced);
}

void AnimatorWindow::AutoLayout(int layer_idx) {
  AnimatorLayer* layer = MutableLayer(layer_idx);
  if (!layer) return;
  layer->entry_pos.reset();
  layer->any_state_pos.reset();
  for (auto& s : layer->states) s.editor_pos.reset();
  EnsurePositionsInitialized(layer_idx);
  MarkChanged(false);
}

// --------------------------------------------------------- Model settings ---

void AnimatorWindow::SetModel(const std::string& model_res_path) {
  if (controller_.GetModel() == model_res_path) return;
  controller_.SetModel(model_res_path);
  RefreshModelInfo();
  MarkChanged(false);
}

void AnimatorWindow::SetRootMotionNode(const std::string& node_name) {
  if (controller_.GetRootMotionNode() == node_name) return;
  controller_.SetRootMotionNode(node_name);
  MarkChanged(false);
}

void AnimatorWindow::SetLoopAll(bool loop_all) {
  if (controller_.LoopAll() == loop_all) return;
  if (loop_all) {
    controller_.SetLoopAll(true);
  } else {
    std::set<std::string, std::less<>> clips(available_clips_.begin(),
                                             available_clips_.end());
    controller_.SetLoopClips(std::move(clips));
  }
  MarkChanged(false);
}

void AnimatorWindow::SetClipLooping(const std::string& clip_name,
                                    bool looping) {
  std::set<std::string, std::less<>> clips;
  if (controller_.LoopAll()) {
    clips.insert(available_clips_.begin(), available_clips_.end());
  } else {
    clips = controller_.LoopClips();
  }
  if (looping) {
    clips.insert(clip_name);
  } else {
    clips.erase(clip_name);
  }
  controller_.SetLoopClips(std::move(clips));
  MarkChanged(false);
}

// ------------------------------------------------------------- Parameters ---

std::string AnimatorWindow::UniqueParamName(const std::string& base) const {
  auto exists = [&](const std::string& n) {
    for (const auto& p : controller_.Parameters()) {
      if (p.name == n) return true;
    }
    return false;
  };
  if (!exists(base)) return base;
  for (int i = 1;; ++i) {
    std::string cand = base + std::to_string(i);
    if (!exists(cand)) return cand;
  }
}

const AnimatorParameter* AnimatorWindow::FindParam(
    std::string_view name) const {
  for (const auto& p : controller_.Parameters()) {
    if (p.name == name) return &p;
  }
  return nullptr;
}

AnimatorCondition::Mode AnimatorWindow::DefaultModeForParam(
    const AnimatorParameter* param) {
  if (!param) return AnimatorCondition::Mode::kIf;
  switch (param->type) {
    case AnimatorParameter::Type::kFloat:
    case AnimatorParameter::Type::kInt:
      return AnimatorCondition::Mode::kGreater;
    case AnimatorParameter::Type::kBool:
    case AnimatorParameter::Type::kTrigger:
      return AnimatorCondition::Mode::kIf;
  }
  return AnimatorCondition::Mode::kIf;
}

int AnimatorWindow::AddParameter(AnimatorParameter::Type type,
                                 std::string name) {
  if (name.empty()) {
    switch (type) {
      case AnimatorParameter::Type::kFloat:
        name = "NewFloat";
        break;
      case AnimatorParameter::Type::kInt:
        name = "NewInt";
        break;
      case AnimatorParameter::Type::kBool:
        name = "NewBool";
        break;
      case AnimatorParameter::Type::kTrigger:
        name = "NewTrigger";
        break;
    }
  }
  AnimatorParameter p;
  p.name = UniqueParamName(name);
  p.type = type;
  p.default_value = 0.0f;
  auto& params = controller_.MutableParameters();
  params.push_back(std::move(p));
  MarkChanged(false);
  return static_cast<int>(params.size()) - 1;
}

bool AnimatorWindow::RenameParameter(int index, const std::string& new_name) {
  auto& params = controller_.MutableParameters();
  if (index < 0 || index >= static_cast<int>(params.size()) ||
      new_name.empty()) {
    return false;
  }
  const std::string old_name = params[index].name;
  if (old_name == new_name) return true;
  for (size_t i = 0; i < params.size(); ++i) {
    if (static_cast<int>(i) != index && params[i].name == new_name) {
      return false;
    }
  }
  params[index].name = new_name;
  for (auto& layer : controller_.MutableLayers()) {
    for (auto& state : layer.states) {
      if (state.parameter == old_name) state.parameter = new_name;
      if (state.parameter_y == old_name) state.parameter_y = new_name;
      if (state.speed_parameter == old_name) state.speed_parameter = new_name;
    }
    for (auto& tr : layer.transitions) {
      for (auto& cond : tr.conditions) {
        if (cond.parameter == old_name) cond.parameter = new_name;
      }
    }
  }
  MarkChanged(false);
  return true;
}

void AnimatorWindow::SetParameterType(int index, AnimatorParameter::Type type) {
  auto& params = controller_.MutableParameters();
  if (index < 0 || index >= static_cast<int>(params.size())) return;
  if (params[index].type == type) return;
  params[index].type = type;
  if (type == AnimatorParameter::Type::kTrigger) {
    params[index].default_value = 0.0f;
  } else if (type == AnimatorParameter::Type::kBool) {
    params[index].default_value =
        params[index].default_value != 0.0f ? 1.0f : 0.0f;
  } else if (type == AnimatorParameter::Type::kInt) {
    params[index].default_value = std::round(params[index].default_value);
  }
  MarkChanged(false);
}

void AnimatorWindow::SetParameterDefault(int index, float value,
                                         bool coalesced) {
  auto& params = controller_.MutableParameters();
  if (index < 0 || index >= static_cast<int>(params.size()) ||
      !std::isfinite(value)) {
    return;
  }
  float normalized = value;
  switch (params[index].type) {
    case AnimatorParameter::Type::kTrigger:
      normalized = 0.0f;
      break;
    case AnimatorParameter::Type::kBool:
      normalized = value != 0.0f ? 1.0f : 0.0f;
      break;
    case AnimatorParameter::Type::kInt:
      normalized = std::round(value);
      break;
    case AnimatorParameter::Type::kFloat:
      break;
  }
  if (params[index].default_value == normalized) return;
  params[index].default_value = normalized;
  MarkChanged(coalesced);
}

void AnimatorWindow::MoveParameter(int index, int delta) {
  auto& params = controller_.MutableParameters();
  if (index < 0 || index >= static_cast<int>(params.size())) return;
  const int target = index + delta;
  if (target < 0 || target >= static_cast<int>(params.size()) ||
      target == index) {
    return;
  }
  std::swap(params[index], params[target]);
  MarkChanged(false);
}

void AnimatorWindow::RemoveParameter(int index) {
  auto& params = controller_.MutableParameters();
  if (index < 0 || index >= static_cast<int>(params.size())) return;
  params.erase(params.begin() + index);
  MarkChanged(false);
}

// ----------------------------------------------------------------- Layers ---

std::string AnimatorWindow::UniqueLayerName(const std::string& base) const {
  auto exists = [&](const std::string& n) {
    for (const auto& l : controller_.Layers()) {
      if (l.name == n) return true;
    }
    return false;
  };
  if (!exists(base)) return base;
  for (int i = 1;; ++i) {
    std::string cand = base + std::to_string(i);
    if (!exists(cand)) return cand;
  }
}

int AnimatorWindow::AddLayer(std::string name) {
  if (name.empty()) name = "Layer";
  AnimatorLayer l;
  l.name = UniqueLayerName(name);
  l.weight = 1.0f;
  l.entry_pos = kDefaultEntryPos;
  l.any_state_pos = kDefaultAnyStatePos;
  auto& layers = controller_.MutableLayers();
  layers.push_back(std::move(l));
  layer_ = static_cast<int>(layers.size()) - 1;
  selection_ = {};
  MarkChanged(false);
  return layer_;
}

bool AnimatorWindow::RenameLayer(int index, const std::string& new_name) {
  auto& layers = controller_.MutableLayers();
  if (index < 0 || index >= static_cast<int>(layers.size()) ||
      new_name.empty()) {
    return false;
  }
  if (layers[index].name == new_name) return true;
  for (size_t i = 0; i < layers.size(); ++i) {
    if (static_cast<int>(i) != index && layers[i].name == new_name) {
      return false;
    }
  }
  layers[index].name = new_name;
  MarkChanged(false);
  return true;
}

void AnimatorWindow::SetLayerWeight(int index, float weight, bool coalesced) {
  AnimatorLayer* layer = MutableLayer(index);
  if (!layer || !std::isfinite(weight)) return;
  layer->weight = std::clamp(weight, 0.0f, 1.0f);
  MarkChanged(coalesced);
}

void AnimatorWindow::SetLayerAdditive(int index, bool additive) {
  AnimatorLayer* layer = MutableLayer(index);
  if (!layer || layer->additive == additive) return;
  layer->additive = additive;
  MarkChanged(false);
}

void AnimatorWindow::MoveLayer(int index, int delta) {
  auto& layers = controller_.MutableLayers();
  if (index < 0 || index >= static_cast<int>(layers.size())) return;
  const int target = index + delta;
  if (target < 0 || target >= static_cast<int>(layers.size()) ||
      target == index) {
    return;
  }
  std::swap(layers[index], layers[target]);
  if (layer_ == index) {
    layer_ = target;
  } else if (layer_ == target) {
    layer_ = index;
  }
  MarkChanged(false);
}

void AnimatorWindow::RemoveLayer(int index) {
  auto& layers = controller_.MutableLayers();
  if (layers.size() <= 1 || index < 0 ||
      index >= static_cast<int>(layers.size())) {
    return;
  }
  layers.erase(layers.begin() + index);
  if (layer_ >= static_cast<int>(layers.size())) {
    layer_ = static_cast<int>(layers.size()) - 1;
  }
  selection_ = {};
  MarkChanged(false);
}

// ----------------------------------------------------------------- States ---

std::string AnimatorWindow::UniqueStateName(int layer_idx,
                                            const std::string& base) const {
  const auto& layers = controller_.Layers();
  if (layer_idx < 0 || layer_idx >= static_cast<int>(layers.size())) {
    return base;
  }
  auto exists = [&](const std::string& n) {
    for (const auto& s : layers[layer_idx].states) {
      if (s.name == n) return true;
    }
    return false;
  };
  if (!exists(base)) return base;
  for (int i = 1;; ++i) {
    std::string cand = base + " " + std::to_string(i);
    if (!exists(cand)) return cand;
  }
}

int AnimatorWindow::AddState(int layer_idx, std::string name, glm::vec2 pos,
                             AnimatorState::Blend blend) {
  AnimatorLayer* layer = MutableLayer(layer_idx);
  if (!layer) return -1;
  if (name.empty()) {
    name = blend == AnimatorState::Blend::kClip ? "New State" : "Blend Tree";
  }
  AnimatorState state;
  state.name = UniqueStateName(layer_idx, name);
  state.blend = blend;
  state.editor_pos = pos;
  if (blend == AnimatorState::Blend::kClip && !available_clips_.empty()) {
    state.clip = available_clips_.front();
  } else if (blend != AnimatorState::Blend::kClip) {
    for (const auto& p : controller_.Parameters()) {
      if (p.type == AnimatorParameter::Type::kFloat) {
        if (state.parameter.empty()) {
          state.parameter = p.name;
        } else if (state.parameter_y.empty() &&
                   blend != AnimatorState::Blend::k1D) {
          state.parameter_y = p.name;
        }
      }
    }
  }
  const bool first = layer->states.empty();
  layer->states.push_back(std::move(state));
  const int idx = static_cast<int>(layer->states.size()) - 1;
  if (first) layer->default_state = 0;
  selection_ = {Selection::Kind::kState, idx};
  MarkChanged(false);
  return idx;
}

int AnimatorWindow::DuplicateState(int layer_idx, int state_idx) {
  AnimatorLayer* layer = MutableLayer(layer_idx);
  if (!layer || state_idx < 0 ||
      state_idx >= static_cast<int>(layer->states.size())) {
    return -1;
  }
  AnimatorState copy = layer->states[state_idx];
  copy.name = UniqueStateName(layer_idx, copy.name);
  copy.editor_pos = StatePos(layer_idx, state_idx) + glm::vec2(40.0f, 40.0f);
  layer->states.push_back(std::move(copy));
  const int idx = static_cast<int>(layer->states.size()) - 1;
  selection_ = {Selection::Kind::kState, idx};
  MarkChanged(false);
  return idx;
}

bool AnimatorWindow::RenameState(int layer_idx, int state_idx,
                                 const std::string& new_name) {
  AnimatorLayer* layer = MutableLayer(layer_idx);
  if (!layer || state_idx < 0 ||
      state_idx >= static_cast<int>(layer->states.size()) || new_name.empty() ||
      new_name == "Any State") {
    return false;
  }
  if (layer->states[state_idx].name == new_name) return true;
  for (size_t i = 0; i < layer->states.size(); ++i) {
    if (static_cast<int>(i) != state_idx && layer->states[i].name == new_name) {
      return false;
    }
  }
  layer->states[state_idx].name = new_name;
  MarkChanged(false);
  return true;
}

void AnimatorWindow::SetDefaultState(int layer_idx, int state_idx) {
  AnimatorLayer* layer = MutableLayer(layer_idx);
  if (!layer || state_idx < 0 ||
      state_idx >= static_cast<int>(layer->states.size())) {
    return;
  }
  if (layer->default_state == state_idx) return;
  layer->default_state = state_idx;
  MarkChanged(false);
}

void AnimatorWindow::RemoveState(int layer_idx, int state_idx) {
  AnimatorLayer* layer = MutableLayer(layer_idx);
  if (!layer || state_idx < 0 ||
      state_idx >= static_cast<int>(layer->states.size())) {
    return;
  }
  layer->states.erase(layer->states.begin() + state_idx);
  // Drop transitions referencing the removed state and shift higher indices.
  std::erase_if(layer->transitions, [&](const AnimatorTransition& tr) {
    return tr.from == state_idx || tr.to == state_idx;
  });
  for (auto& tr : layer->transitions) {
    if (tr.from > state_idx) --tr.from;
    if (tr.to > state_idx) --tr.to;
  }
  if (layer->default_state == state_idx) {
    layer->default_state = 0;
  } else if (layer->default_state > state_idx) {
    --layer->default_state;
  }
  if (layer->states.empty()) {
    layer->default_state = 0;
  } else {
    layer->default_state = std::clamp(
        layer->default_state, 0, static_cast<int>(layer->states.size()) - 1);
  }
  if (selection_.kind == Selection::Kind::kState &&
      selection_.index == state_idx) {
    selection_ = {};
  } else if (selection_.kind == Selection::Kind::kState &&
             selection_.index > state_idx) {
    --selection_.index;
  } else if (selection_.kind == Selection::Kind::kTransition) {
    selection_ = {};
  }
  MarkChanged(false);
}

void AnimatorWindow::SetStateSpeed(int layer_idx, int state_idx, float speed,
                                   bool coalesced) {
  AnimatorLayer* layer = MutableLayer(layer_idx);
  if (!layer || state_idx < 0 ||
      state_idx >= static_cast<int>(layer->states.size()) ||
      !std::isfinite(speed)) {
    return;
  }
  layer->states[state_idx].speed = speed;
  MarkChanged(coalesced);
}

void AnimatorWindow::SetStateSpeedParameter(int layer_idx, int state_idx,
                                            const std::string& param) {
  AnimatorLayer* layer = MutableLayer(layer_idx);
  if (!layer || state_idx < 0 ||
      state_idx >= static_cast<int>(layer->states.size())) {
    return;
  }
  if (layer->states[state_idx].speed_parameter == param) return;
  layer->states[state_idx].speed_parameter = param;
  MarkChanged(false);
}

void AnimatorWindow::SetStateClip(int layer_idx, int state_idx,
                                  const std::string& clip) {
  AnimatorLayer* layer = MutableLayer(layer_idx);
  if (!layer || state_idx < 0 ||
      state_idx >= static_cast<int>(layer->states.size())) {
    return;
  }
  if (layer->states[state_idx].clip == clip) return;
  layer->states[state_idx].clip = clip;
  MarkChanged(false);
}

void AnimatorWindow::SetStateBlend(int layer_idx, int state_idx,
                                   AnimatorState::Blend blend) {
  AnimatorLayer* layer = MutableLayer(layer_idx);
  if (!layer || state_idx < 0 ||
      state_idx >= static_cast<int>(layer->states.size())) {
    return;
  }
  AnimatorState& st = layer->states[state_idx];
  if (st.blend == blend) return;
  st.blend = blend;
  if (blend != AnimatorState::Blend::kClip && st.motions.empty() &&
      !st.clip.empty()) {
    BlendMotion m;
    m.clip = st.clip;
    st.motions.push_back(std::move(m));
  }
  MarkChanged(false);
}

void AnimatorWindow::SetStateParameter(int layer_idx, int state_idx,
                                       const std::string& param) {
  AnimatorLayer* layer = MutableLayer(layer_idx);
  if (!layer || state_idx < 0 ||
      state_idx >= static_cast<int>(layer->states.size())) {
    return;
  }
  if (layer->states[state_idx].parameter == param) return;
  layer->states[state_idx].parameter = param;
  MarkChanged(false);
}

void AnimatorWindow::SetStateParameterY(int layer_idx, int state_idx,
                                        const std::string& param) {
  AnimatorLayer* layer = MutableLayer(layer_idx);
  if (!layer || state_idx < 0 ||
      state_idx >= static_cast<int>(layer->states.size())) {
    return;
  }
  if (layer->states[state_idx].parameter_y == param) return;
  layer->states[state_idx].parameter_y = param;
  MarkChanged(false);
}

// ----------------------------------------------------- Blend tree motions ---

int AnimatorWindow::AddBlendMotion(int layer_idx, int state_idx,
                                   const std::string& clip) {
  AnimatorLayer* layer = MutableLayer(layer_idx);
  if (!layer || state_idx < 0 ||
      state_idx >= static_cast<int>(layer->states.size())) {
    return -1;
  }
  auto& motions = layer->states[state_idx].motions;
  BlendMotion m;
  m.clip = clip.empty() && !available_clips_.empty() ? available_clips_.front()
                                                     : clip;
  m.threshold = motions.empty() ? 0.0f : motions.back().threshold + 1.0f;
  m.time_scale = 1.0f;
  motions.push_back(std::move(m));
  MarkChanged(false);
  return static_cast<int>(motions.size()) - 1;
}

void AnimatorWindow::RemoveBlendMotion(int layer_idx, int state_idx,
                                       int motion_idx) {
  AnimatorLayer* layer = MutableLayer(layer_idx);
  if (!layer || state_idx < 0 ||
      state_idx >= static_cast<int>(layer->states.size())) {
    return;
  }
  auto& motions = layer->states[state_idx].motions;
  if (motion_idx < 0 || motion_idx >= static_cast<int>(motions.size())) return;
  motions.erase(motions.begin() + motion_idx);
  MarkChanged(false);
}

void AnimatorWindow::SetBlendMotionClip(int layer_idx, int state_idx,
                                        int motion_idx,
                                        const std::string& clip) {
  AnimatorLayer* layer = MutableLayer(layer_idx);
  if (!layer || state_idx < 0 ||
      state_idx >= static_cast<int>(layer->states.size())) {
    return;
  }
  auto& motions = layer->states[state_idx].motions;
  if (motion_idx < 0 || motion_idx >= static_cast<int>(motions.size())) return;
  if (motions[motion_idx].clip == clip) return;
  motions[motion_idx].clip = clip;
  MarkChanged(false);
}

void AnimatorWindow::SetBlendMotionThreshold(int layer_idx, int state_idx,
                                             int motion_idx, float threshold,
                                             bool coalesced) {
  AnimatorLayer* layer = MutableLayer(layer_idx);
  if (!layer || state_idx < 0 ||
      state_idx >= static_cast<int>(layer->states.size()) ||
      !std::isfinite(threshold)) {
    return;
  }
  auto& motions = layer->states[state_idx].motions;
  if (motion_idx < 0 || motion_idx >= static_cast<int>(motions.size())) return;
  motions[motion_idx].threshold = threshold;
  MarkChanged(coalesced);
}

void AnimatorWindow::SetBlendMotionPosition(int layer_idx, int state_idx,
                                            int motion_idx, glm::vec2 position,
                                            bool coalesced) {
  AnimatorLayer* layer = MutableLayer(layer_idx);
  if (!layer || state_idx < 0 ||
      state_idx >= static_cast<int>(layer->states.size()) ||
      !std::isfinite(position.x) || !std::isfinite(position.y)) {
    return;
  }
  auto& motions = layer->states[state_idx].motions;
  if (motion_idx < 0 || motion_idx >= static_cast<int>(motions.size())) return;
  motions[motion_idx].position = position;
  MarkChanged(coalesced);
}

void AnimatorWindow::SetBlendMotionTimeScale(int layer_idx, int state_idx,
                                             int motion_idx, float time_scale,
                                             bool coalesced) {
  AnimatorLayer* layer = MutableLayer(layer_idx);
  if (!layer || state_idx < 0 ||
      state_idx >= static_cast<int>(layer->states.size()) ||
      !std::isfinite(time_scale)) {
    return;
  }
  auto& motions = layer->states[state_idx].motions;
  if (motion_idx < 0 || motion_idx >= static_cast<int>(motions.size())) return;
  motions[motion_idx].time_scale = time_scale;
  MarkChanged(coalesced);
}

// ------------------------------------------------------------ Transitions ---

int AnimatorWindow::AddTransition(int layer_idx, int from, int to) {
  AnimatorLayer* layer = MutableLayer(layer_idx);
  if (!layer || to < 0 || to >= static_cast<int>(layer->states.size())) {
    return -1;
  }
  if (from < -1 || from >= static_cast<int>(layer->states.size())) return -1;
  AnimatorTransition tr;
  tr.from = from;
  tr.to = to;
  tr.duration = 0.25f;
  tr.fixed_duration = true;
  tr.has_exit_time = from >= 0 && controller_.Parameters().empty();
  tr.exit_time = 0.9f;
  layer->transitions.push_back(std::move(tr));
  const int idx = static_cast<int>(layer->transitions.size()) - 1;
  selection_ = {Selection::Kind::kTransition, idx};
  MarkChanged(false);
  return idx;
}

void AnimatorWindow::RemoveTransition(int layer_idx, int trans_idx) {
  AnimatorLayer* layer = MutableLayer(layer_idx);
  if (!layer || trans_idx < 0 ||
      trans_idx >= static_cast<int>(layer->transitions.size())) {
    return;
  }
  layer->transitions.erase(layer->transitions.begin() + trans_idx);
  if (selection_.kind == Selection::Kind::kTransition) {
    if (selection_.index == trans_idx) {
      selection_ = {};
    } else if (selection_.index > trans_idx) {
      --selection_.index;
    }
  }
  MarkChanged(false);
}

void AnimatorWindow::MoveTransition(int layer_idx, int trans_idx, int delta) {
  AnimatorLayer* layer = MutableLayer(layer_idx);
  if (!layer || trans_idx < 0 ||
      trans_idx >= static_cast<int>(layer->transitions.size())) {
    return;
  }
  const int target = trans_idx + delta;
  if (target < 0 || target >= static_cast<int>(layer->transitions.size())) {
    return;
  }
  std::swap(layer->transitions[trans_idx], layer->transitions[target]);
  if (selection_.kind == Selection::Kind::kTransition &&
      selection_.index == trans_idx) {
    selection_.index = target;
  }
  MarkChanged(false);
}

void AnimatorWindow::SetTransitionDuration(int layer_idx, int trans_idx,
                                           float duration, bool coalesced) {
  AnimatorLayer* layer = MutableLayer(layer_idx);
  if (!layer || trans_idx < 0 ||
      trans_idx >= static_cast<int>(layer->transitions.size()) ||
      !std::isfinite(duration)) {
    return;
  }
  layer->transitions[trans_idx].duration = std::max(0.0f, duration);
  MarkChanged(coalesced);
}

void AnimatorWindow::SetTransitionFixedDuration(int layer_idx, int trans_idx,
                                                bool fixed) {
  AnimatorLayer* layer = MutableLayer(layer_idx);
  if (!layer || trans_idx < 0 ||
      trans_idx >= static_cast<int>(layer->transitions.size())) {
    return;
  }
  if (layer->transitions[trans_idx].fixed_duration == fixed) return;
  layer->transitions[trans_idx].fixed_duration = fixed;
  MarkChanged(false);
}

void AnimatorWindow::SetTransitionOffset(int layer_idx, int trans_idx,
                                         float offset, bool coalesced) {
  AnimatorLayer* layer = MutableLayer(layer_idx);
  if (!layer || trans_idx < 0 ||
      trans_idx >= static_cast<int>(layer->transitions.size()) ||
      !std::isfinite(offset)) {
    return;
  }
  layer->transitions[trans_idx].offset = std::clamp(offset, 0.0f, 1.0f);
  MarkChanged(coalesced);
}

void AnimatorWindow::SetTransitionHasExitTime(int layer_idx, int trans_idx,
                                              bool has_exit_time) {
  AnimatorLayer* layer = MutableLayer(layer_idx);
  if (!layer || trans_idx < 0 ||
      trans_idx >= static_cast<int>(layer->transitions.size())) {
    return;
  }
  if (layer->transitions[trans_idx].has_exit_time == has_exit_time) return;
  layer->transitions[trans_idx].has_exit_time = has_exit_time;
  MarkChanged(false);
}

void AnimatorWindow::SetTransitionExitTime(int layer_idx, int trans_idx,
                                           float exit_time, bool coalesced) {
  AnimatorLayer* layer = MutableLayer(layer_idx);
  if (!layer || trans_idx < 0 ||
      trans_idx >= static_cast<int>(layer->transitions.size()) ||
      !std::isfinite(exit_time)) {
    return;
  }
  layer->transitions[trans_idx].exit_time = std::max(0.0f, exit_time);
  MarkChanged(coalesced);
}

int AnimatorWindow::AddCondition(int layer_idx, int trans_idx) {
  AnimatorLayer* layer = MutableLayer(layer_idx);
  if (!layer || trans_idx < 0 ||
      trans_idx >= static_cast<int>(layer->transitions.size())) {
    return -1;
  }
  AnimatorCondition cond;
  if (!controller_.Parameters().empty()) {
    const auto& first = controller_.Parameters().front();
    cond.parameter = first.name;
    cond.mode = DefaultModeForParam(&first);
  }
  auto& conds = layer->transitions[trans_idx].conditions;
  conds.push_back(std::move(cond));
  MarkChanged(false);
  return static_cast<int>(conds.size()) - 1;
}

void AnimatorWindow::RemoveCondition(int layer_idx, int trans_idx,
                                     int cond_idx) {
  AnimatorLayer* layer = MutableLayer(layer_idx);
  if (!layer || trans_idx < 0 ||
      trans_idx >= static_cast<int>(layer->transitions.size())) {
    return;
  }
  auto& conds = layer->transitions[trans_idx].conditions;
  if (cond_idx < 0 || cond_idx >= static_cast<int>(conds.size())) return;
  conds.erase(conds.begin() + cond_idx);
  MarkChanged(false);
}

void AnimatorWindow::SetConditionParameter(int layer_idx, int trans_idx,
                                           int cond_idx,
                                           const std::string& param) {
  AnimatorLayer* layer = MutableLayer(layer_idx);
  if (!layer || trans_idx < 0 ||
      trans_idx >= static_cast<int>(layer->transitions.size())) {
    return;
  }
  auto& conds = layer->transitions[trans_idx].conditions;
  if (cond_idx < 0 || cond_idx >= static_cast<int>(conds.size())) return;
  conds[cond_idx].parameter = param;
  conds[cond_idx].mode = DefaultModeForParam(FindParam(param));
  MarkChanged(false);
}

void AnimatorWindow::SetConditionMode(int layer_idx, int trans_idx,
                                      int cond_idx,
                                      AnimatorCondition::Mode mode) {
  AnimatorLayer* layer = MutableLayer(layer_idx);
  if (!layer || trans_idx < 0 ||
      trans_idx >= static_cast<int>(layer->transitions.size())) {
    return;
  }
  auto& conds = layer->transitions[trans_idx].conditions;
  if (cond_idx < 0 || cond_idx >= static_cast<int>(conds.size())) return;
  if (conds[cond_idx].mode == mode) return;
  conds[cond_idx].mode = mode;
  MarkChanged(false);
}

void AnimatorWindow::SetConditionThreshold(int layer_idx, int trans_idx,
                                           int cond_idx, float threshold,
                                           bool coalesced) {
  AnimatorLayer* layer = MutableLayer(layer_idx);
  if (!layer || trans_idx < 0 ||
      trans_idx >= static_cast<int>(layer->transitions.size()) ||
      !std::isfinite(threshold)) {
    return;
  }
  auto& conds = layer->transitions[trans_idx].conditions;
  if (cond_idx < 0 || cond_idx >= static_cast<int>(conds.size())) return;
  conds[cond_idx].threshold = threshold;
  MarkChanged(coalesced);
}

void AnimatorWindow::DeleteSelected() {
  if (selection_.kind == Selection::Kind::kState) {
    RemoveState(layer_, selection_.index);
  } else if (selection_.kind == Selection::Kind::kTransition) {
    RemoveTransition(layer_, selection_.index);
  }
}

void AnimatorWindow::DuplicateSelected() {
  if (selection_.kind == Selection::Kind::kState) {
    DuplicateState(layer_, selection_.index);
  }
}

const char* AnimatorWindow::ParamTypeLabel(AnimatorParameter::Type type) {
  switch (type) {
    case AnimatorParameter::Type::kFloat:
      return "Float";
    case AnimatorParameter::Type::kInt:
      return "Int";
    case AnimatorParameter::Type::kBool:
      return "Bool";
    case AnimatorParameter::Type::kTrigger:
      return "Trigger";
  }
  return "Float";
}

const char* AnimatorWindow::BlendModeLabel(AnimatorState::Blend blend) {
  switch (blend) {
    case AnimatorState::Blend::kClip:
      return "Single Clip";
    case AnimatorState::Blend::k1D:
      return "1D Blend Tree";
    case AnimatorState::Blend::k2DSimple:
      return "2D Simple Directional";
    case AnimatorState::Blend::k2DFreeform:
      return "2D Freeform Directional";
    case AnimatorState::Blend::k2DCartesian:
      return "2D Freeform Cartesian";
  }
  return "Single Clip";
}

const char* AnimatorWindow::ConditionModeLabel(AnimatorCondition::Mode mode) {
  switch (mode) {
    case AnimatorCondition::Mode::kIf:
      return "If (true)";
    case AnimatorCondition::Mode::kIfNot:
      return "If Not (false)";
    case AnimatorCondition::Mode::kGreater:
      return "Greater (>)";
    case AnimatorCondition::Mode::kLess:
      return "Less (<)";
    case AnimatorCondition::Mode::kEquals:
      return "Equals (==)";
    case AnimatorCondition::Mode::kNotEqual:
      return "Not Equal (!=)";
  }
  return "If (true)";
}

bool AnimatorWindow::IsModeValidForParam(AnimatorParameter::Type type,
                                         AnimatorCondition::Mode mode) {
  switch (type) {
    case AnimatorParameter::Type::kBool:
    case AnimatorParameter::Type::kTrigger:
      return mode == AnimatorCondition::Mode::kIf ||
             mode == AnimatorCondition::Mode::kIfNot;
    case AnimatorParameter::Type::kFloat:
      return mode == AnimatorCondition::Mode::kGreater ||
             mode == AnimatorCondition::Mode::kLess;
    case AnimatorParameter::Type::kInt:
      return mode == AnimatorCondition::Mode::kGreater ||
             mode == AnimatorCondition::Mode::kLess ||
             mode == AnimatorCondition::Mode::kEquals ||
             mode == AnimatorCondition::Mode::kNotEqual;
  }
  return true;
}

}  // namespace Mercury
