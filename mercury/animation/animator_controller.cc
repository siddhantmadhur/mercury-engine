// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#include "animator_controller.h"

#include <cmath>
#include <format>
#include <map>

#include "animator_generated.h"
#include "os/filesystem.h"
#include "project/cooked_asset.h"
#include "serialization/mtext.h"

namespace Mercury {

namespace {

float FiniteOr(double value, float fallback = 0.0f) {
  const float f = static_cast<float>(value);
  return std::isfinite(f) ? f : fallback;
}

float ToFloat(const mtext::Variant* value, float fallback = 0.0f) {
  if (!value) return fallback;
  if (auto b = value->ToBool();
      b && value->GetType() == mtext::Variant::Type::kBool) {
    return *b ? 1.0f : 0.0f;
  }
  if (auto f = value->ToFloat()) return FiniteOr(*f, fallback);
  return fallback;
}

}  // namespace

std::shared_ptr<AnimatorController> AnimatorController::Load(
    const std::string& file, std::string* error,
    std::vector<std::string>* /*warnings*/) {
  if (auto cooked = cooked::TryReadCookedBytes(file, "MANM")) {
    auto controller = LoadCooked(*cooked, error);
    if (!controller && error) *error = file + ": " + *error;
    return controller;
  }
  if (error) {
    *error =
        file + ": cooked animator (.manim.mbin) not found; run mercury-cook";
  }
  return nullptr;
}

std::shared_ptr<AnimatorController> AnimatorController::LoadCooked(
    std::span<const uint8_t> data, std::string* error) {
  if (data.size() < 8 ||
      !Mercury::Fbs::CookedAnimatorControllerBufferHasIdentifier(data.data())) {
    if (error) *error = "invalid cooked animator buffer identifier";
    return nullptr;
  }
  flatbuffers::Verifier verifier(data.data(), data.size());
  if (!Mercury::Fbs::VerifyCookedAnimatorControllerBuffer(verifier)) {
    if (error) *error = "corrupted cooked animator FlatBuffers payload";
    return nullptr;
  }
  const auto* fbs = Mercury::Fbs::GetCookedAnimatorController(data.data());
  if (!fbs) {
    if (error) *error = "empty cooked animator root table";
    return nullptr;
  }

  auto controller = std::make_shared<AnimatorController>();
  controller->model_ = cooked::FbsResourcePath(fbs->model());
  controller->loop_all_ = fbs->loop_all();
  if (const auto* clips = fbs->loop_clips()) {
    for (const auto* c : *clips) {
      if (c) controller->loop_clips_.insert(c->str());
    }
  }
  if (fbs->root_motion_node()) {
    controller->root_motion_node_ = fbs->root_motion_node()->str();
  }

  if (const auto* params = fbs->parameters()) {
    controller->parameters_.reserve(params->size());
    for (const auto* p : *params) {
      if (!p) continue;
      AnimatorParameter param;
      if (p->name()) param.name = p->name()->str();
      switch (p->param_type()) {
        case Mercury::Fbs::AnimatorParamType::Float:
          param.type = AnimatorParameter::Type::kFloat;
          break;
        case Mercury::Fbs::AnimatorParamType::Int:
          param.type = AnimatorParameter::Type::kInt;
          break;
        case Mercury::Fbs::AnimatorParamType::Bool:
          param.type = AnimatorParameter::Type::kBool;
          break;
        case Mercury::Fbs::AnimatorParamType::Trigger:
          param.type = AnimatorParameter::Type::kTrigger;
          break;
      }
      param.default_value = FiniteOr(p->default_value(), 0.0f);
      controller->parameters_.push_back(std::move(param));
    }
  }

  if (const auto* layers = fbs->layers()) {
    controller->layers_.reserve(layers->size());
    for (const auto* l : *layers) {
      if (!l) continue;
      AnimatorLayer layer;
      if (l->name()) layer.name = l->name()->str();
      layer.weight = FiniteOr(l->weight(), 1.0f);
      layer.additive = l->additive();
      layer.default_state = l->default_state();
      if (l->has_entry_pos() && l->entry_pos()) {
        layer.entry_pos = glm::vec2(FiniteOr(l->entry_pos()->x()),
                                    FiniteOr(l->entry_pos()->y()));
      }
      if (l->has_any_state_pos() && l->any_state_pos()) {
        layer.any_state_pos = glm::vec2(FiniteOr(l->any_state_pos()->x()),
                                        FiniteOr(l->any_state_pos()->y()));
      }

      if (const auto* states = l->states()) {
        layer.states.reserve(states->size());
        for (const auto* s : *states) {
          if (!s) continue;
          AnimatorState state;
          if (s->name()) state.name = s->name()->str();
          state.speed = FiniteOr(s->speed(), 1.0f);
          if (s->speed_parameter()) {
            state.speed_parameter = s->speed_parameter()->str();
          }
          switch (s->blend()) {
            case Mercury::Fbs::AnimatorBlendType::Clip:
              state.blend = AnimatorState::Blend::kClip;
              break;
            case Mercury::Fbs::AnimatorBlendType::Blend1D:
              state.blend = AnimatorState::Blend::k1D;
              break;
            case Mercury::Fbs::AnimatorBlendType::Blend2DSimple:
              state.blend = AnimatorState::Blend::k2DSimple;
              break;
            case Mercury::Fbs::AnimatorBlendType::Blend2DFreeform:
              state.blend = AnimatorState::Blend::k2DFreeform;
              break;
            case Mercury::Fbs::AnimatorBlendType::Blend2DCartesian:
              state.blend = AnimatorState::Blend::k2DCartesian;
              break;
          }
          if (s->clip()) state.clip = s->clip()->str();
          if (s->parameter()) state.parameter = s->parameter()->str();
          if (s->parameter_y()) state.parameter_y = s->parameter_y()->str();
          if (s->has_editor_pos() && s->editor_pos()) {
            state.editor_pos = glm::vec2(FiniteOr(s->editor_pos()->x()),
                                         FiniteOr(s->editor_pos()->y()));
          }
          if (const auto* motions = s->motions()) {
            state.motions.reserve(motions->size());
            for (const auto* m : *motions) {
              if (!m) continue;
              BlendMotion bm;
              if (m->clip()) bm.clip = m->clip()->str();
              bm.threshold = FiniteOr(m->threshold(), 0.0f);
              if (m->position()) {
                bm.position = glm::vec2(FiniteOr(m->position()->x()),
                                        FiniteOr(m->position()->y()));
              }
              bm.time_scale = FiniteOr(m->time_scale(), 1.0f);
              state.motions.push_back(std::move(bm));
            }
          }
          layer.states.push_back(std::move(state));
        }
      }

      if (const auto* transitions = l->transitions()) {
        layer.transitions.reserve(transitions->size());
        for (const auto* t : *transitions) {
          if (!t) continue;
          AnimatorTransition tr;
          tr.from = t->from_state();
          tr.to = t->to_state();
          tr.duration = FiniteOr(t->duration(), 0.25f);
          tr.fixed_duration = t->fixed_duration();
          tr.offset = FiniteOr(t->offset(), 0.0f);
          tr.has_exit_time = t->has_exit_time();
          tr.exit_time = FiniteOr(t->exit_time(), 1.0f);
          if (const auto* conds = t->conditions()) {
            tr.conditions.reserve(conds->size());
            for (const auto* c : *conds) {
              if (!c) continue;
              AnimatorCondition cond;
              if (c->parameter() && !c->parameter()->empty()) {
                cond.parameter = c->parameter()->str();
              } else if (c->parameter_idx() >= 0 &&
                         static_cast<size_t>(c->parameter_idx()) <
                             controller->parameters_.size()) {
                cond.parameter =
                    controller->parameters_[c->parameter_idx()].name;
              }
              switch (c->mode()) {
                case Mercury::Fbs::AnimatorConditionMode::If:
                  cond.mode = AnimatorCondition::Mode::kIf;
                  break;
                case Mercury::Fbs::AnimatorConditionMode::IfNot:
                  cond.mode = AnimatorCondition::Mode::kIfNot;
                  break;
                case Mercury::Fbs::AnimatorConditionMode::Greater:
                  cond.mode = AnimatorCondition::Mode::kGreater;
                  break;
                case Mercury::Fbs::AnimatorConditionMode::Less:
                  cond.mode = AnimatorCondition::Mode::kLess;
                  break;
                case Mercury::Fbs::AnimatorConditionMode::Equals:
                  cond.mode = AnimatorCondition::Mode::kEquals;
                  break;
                case Mercury::Fbs::AnimatorConditionMode::NotEqual:
                  cond.mode = AnimatorCondition::Mode::kNotEqual;
                  break;
              }
              cond.threshold = FiniteOr(c->threshold(), 0.0f);
              tr.conditions.push_back(std::move(cond));
            }
          }
          layer.transitions.push_back(std::move(tr));
        }
      }

      if (!layer.states.empty() &&
          (layer.default_state < 0 ||
           static_cast<size_t>(layer.default_state) >= layer.states.size())) {
        layer.default_state = 0;
      }
      controller->layers_.push_back(std::move(layer));
    }
  }

  return controller;
}

namespace {

std::optional<glm::vec2> ReadPos(const mtext::Section& section,
                                 std::string_view key) {
  const mtext::Variant* val = mtext::FindKey(section, key);
  if (!val) return std::nullopt;
  if (const auto* v = val->Get<glm::vec2>()) {
    if (std::isfinite(v->x) && std::isfinite(v->y)) return *v;
    return std::nullopt;
  }
  if (const auto* arr = val->Get<mtext::Array>(); arr && arr->size() >= 2) {
    return glm::vec2(ToFloat(&(*arr)[0]), ToFloat(&(*arr)[1]));
  }
  return std::nullopt;
}

mtext::Array WritePos(const glm::vec2& p) {
  mtext::Array arr;
  arr.push_back(mtext::Variant(static_cast<double>(p.x)));
  arr.push_back(mtext::Variant(static_cast<double>(p.y)));
  return arr;
}

const mtext::KeySpec kModelKeys{
    "model", {}, {"model", "loop_clips", "root_motion_node"}};
const mtext::KeySpec kParameterKeys{
    "parameter", {"name", "type", "default"}, {}};
const mtext::KeySpec kLayerKeys{
    "layer",
    {"name"},  // weight/blending are props
    {"weight", "blending", "entry_pos", "any_state_pos"}};
const mtext::KeySpec kStateKeys{"state",
                                {"layer", "name", "speed", "default"},
                                {"clip", "blend", "parameter", "parameter_y",
                                 "motions", "speed_parameter", "editor_pos"}};
const mtext::KeySpec kTransitionKeys{
    "transition",
    {"layer", "from", "to"},
    {"duration", "fixed_duration", "offset", "has_exit_time", "exit_time",
     "conditions"}};

void CheckSection(const mtext::Section& section, const mtext::KeySpec& spec,
                  std::vector<std::string>* warnings) {
  if (!warnings) return;
  for (const mtext::KeyIssue& issue : mtext::CheckKeys(section, spec)) {
    warnings->push_back(issue.Message());
  }
}

}  // namespace

bool AnimatorController::IsLooping(std::string_view clip) const {
  return loop_all_ || loop_clips_.contains(clip);
}

std::string AnimatorController::SaveToString() const {
  mtext::Document document;
  document.Add("manimator").attributes.Set("format", 2);

  if (!model_.empty() || !loop_all_ || !root_motion_node_.empty()) {
    auto& section = document.Add("model");
    if (!model_.empty()) {
      section.properties.Set("model", mtext::Resource{model_});
    }
    if (!loop_all_) {
      mtext::Array clips;
      for (const auto& clip : loop_clips_) {
        clips.push_back(mtext::Variant(clip));
      }
      section.properties.Set("loop_clips", std::move(clips));
    }
    if (!root_motion_node_.empty()) {
      section.properties.Set("root_motion_node", root_motion_node_);
    }
  }

  for (const auto& param : parameters_) {
    auto& section = document.Add("parameter");
    section.attributes.Set("name", param.name);
    switch (param.type) {
      case AnimatorParameter::Type::kFloat:
        section.attributes.Set("type", std::string("float"));
        section.attributes.Set("default",
                               static_cast<double>(param.default_value));
        break;
      case AnimatorParameter::Type::kInt:
        section.attributes.Set("type", std::string("int"));
        section.attributes.Set("default",
                               static_cast<int64_t>(param.default_value));
        break;
      case AnimatorParameter::Type::kBool:
        section.attributes.Set("type", std::string("bool"));
        section.attributes.Set("default", param.default_value != 0.0f);
        break;
      case AnimatorParameter::Type::kTrigger:
        section.attributes.Set("type", std::string("trigger"));
        break;
    }
  }

  auto blend_name = [](AnimatorState::Blend blend) -> const char* {
    switch (blend) {
      case AnimatorState::Blend::k1D:
        return "1d";
      case AnimatorState::Blend::k2DSimple:
        return "2d_simple";
      case AnimatorState::Blend::k2DFreeform:
        return "2d_freeform";
      case AnimatorState::Blend::k2DCartesian:
        return "2d_cartesian";
      case AnimatorState::Blend::kClip:
      default:
        return nullptr;
    }
  };
  auto mode_name = [](AnimatorCondition::Mode mode) -> const char* {
    switch (mode) {
      case AnimatorCondition::Mode::kIf:
        return "if";
      case AnimatorCondition::Mode::kIfNot:
        return "ifnot";
      case AnimatorCondition::Mode::kGreater:
        return "greater";
      case AnimatorCondition::Mode::kLess:
        return "less";
      case AnimatorCondition::Mode::kEquals:
        return "equals";
      case AnimatorCondition::Mode::kNotEqual:
        return "notequal";
    }
    return "if";
  };

  for (const auto& layer : layers_) {
    {
      auto& section = document.Add("layer");
      section.attributes.Set("name", layer.name);
      section.properties.Set("weight", static_cast<double>(layer.weight));
      section.properties.Set(
          "blending", std::string(layer.additive ? "additive" : "override"));
      if (layer.entry_pos) {
        section.properties.Set("entry_pos", WritePos(*layer.entry_pos));
      }
      if (layer.any_state_pos) {
        section.properties.Set("any_state_pos", WritePos(*layer.any_state_pos));
      }
    }

    for (size_t i = 0; i < layer.states.size(); ++i) {
      const auto& state = layer.states[i];
      auto& section = document.Add("state");
      section.attributes.Set("layer", layer.name);
      section.attributes.Set("name", state.name);
      if (state.speed != 1.0f) {
        section.attributes.Set("speed", static_cast<double>(state.speed));
      }
      if (static_cast<int>(i) == layer.default_state) {
        section.attributes.Set("default", true);
      }
      if (!state.speed_parameter.empty()) {
        section.properties.Set("speed_parameter", state.speed_parameter);
      }
      if (const char* bname = blend_name(state.blend)) {
        section.properties.Set("blend", std::string(bname));
        if (!state.parameter.empty()) {
          section.properties.Set("parameter", state.parameter);
        }
        if (!state.parameter_y.empty()) {
          section.properties.Set("parameter_y", state.parameter_y);
        }
        mtext::Array motions;
        for (const auto& m : state.motions) {
          mtext::Array entry;
          entry.push_back(mtext::Variant(m.clip));
          entry.push_back(mtext::Variant(static_cast<double>(m.threshold)));
          entry.push_back(mtext::Variant(static_cast<double>(m.position.x)));
          entry.push_back(mtext::Variant(static_cast<double>(m.position.y)));
          entry.push_back(mtext::Variant(static_cast<double>(m.time_scale)));
          motions.push_back(mtext::Variant(std::move(entry)));
        }
        section.properties.Set("motions", std::move(motions));
      } else if (!state.clip.empty()) {
        section.properties.Set("clip", state.clip);
      }
      if (state.editor_pos) {
        section.properties.Set("editor_pos", WritePos(*state.editor_pos));
      }
    }

    for (const auto& tr : layer.transitions) {
      if (tr.to < 0 || tr.to >= static_cast<int>(layer.states.size())) continue;
      if (tr.from >= static_cast<int>(layer.states.size())) continue;
      auto& section = document.Add("transition");
      section.attributes.Set("layer", layer.name);
      section.attributes.Set("from", tr.from < 0 ? std::string("Any State")
                                                 : layer.states[tr.from].name);
      section.attributes.Set("to", layer.states[tr.to].name);
      section.properties.Set("duration", static_cast<double>(tr.duration));
      section.properties.Set("fixed_duration", tr.fixed_duration);
      if (tr.offset != 0.0f) {
        section.properties.Set("offset", static_cast<double>(tr.offset));
      }
      section.properties.Set("has_exit_time", tr.has_exit_time);
      if (tr.has_exit_time || tr.exit_time != 1.0f) {
        section.properties.Set("exit_time", static_cast<double>(tr.exit_time));
      }
      if (!tr.conditions.empty()) {
        mtext::Array conds;
        for (const auto& c : tr.conditions) {
          mtext::Array entry;
          entry.push_back(mtext::Variant(c.parameter));
          entry.push_back(mtext::Variant(std::string(mode_name(c.mode))));
          entry.push_back(mtext::Variant(static_cast<double>(c.threshold)));
          conds.push_back(mtext::Variant(std::move(entry)));
        }
        section.properties.Set("conditions", std::move(conds));
      }
    }
  }

  return mtext::Write(document);
}

bool AnimatorController::Save(const std::filesystem::path& path) const {
  return os::WriteFileAtomic(path, SaveToString());
}

}  // namespace Mercury
