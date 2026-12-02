// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#include "animator_controller.h"

#include <format>
#include <map>

#include "os/filesystem.h"
#include "serialization/mtext.h"

namespace Mercury {

namespace {

float ToFloat(const mtext::Variant* value, float fallback = 0.0f) {
  if (!value) return fallback;
  if (auto b = value->ToBool();
      b && value->GetType() == mtext::Variant::Type::kBool) {
    return *b ? 1.0f : 0.0f;
  }
  if (auto f = value->ToFloat()) return static_cast<float>(*f);
  return fallback;
}

}  // namespace

std::shared_ptr<AnimatorController> AnimatorController::Load(
    const std::string& file, std::string* error,
    std::vector<std::string>* warnings) {
  auto text = os::ReadText(file);
  if (!text) {
    if (error) *error = "could not open " + file;
    return nullptr;
  }
  auto controller = FromString(*text, error, warnings);
  if (!controller && error) *error = file + ": " + *error;
  return controller;
}

namespace {

const mtext::KeySpec kModelKeys{
    "model", {}, {"model", "loop_clips", "root_motion_node"}};
const mtext::KeySpec kParameterKeys{
    "parameter", {"name", "type", "default"}, {}};
const mtext::KeySpec kLayerKeys{"layer",
                                {"name"},  // weight/blending are props
                                {"weight", "blending"}};
const mtext::KeySpec kStateKeys{"state",
                                {"layer", "name", "speed", "default"},
                                {"clip", "blend", "parameter", "parameter_y",
                                 "motions", "speed_parameter"}};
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

std::shared_ptr<AnimatorController> AnimatorController::FromString(
    std::string_view text, std::string* error,
    std::vector<std::string>* warnings) {
  mtext::Document document;
  mtext::ParseError parse_error;
  if (!mtext::Parse(text, document, &parse_error)) {
    if (error) *error = parse_error.ToString();
    return nullptr;
  }
  auto controller = std::make_shared<AnimatorController>();
  std::map<std::string, int> layer_index;
  auto layer_of = [&](const mtext::Section& section) -> AnimatorLayer* {
    const std::string name = mtext::GetStringKey(section, "layer");
    auto it = layer_index.find(name);
    if (it == layer_index.end()) {
      // States before (or without) their [layer] get one.
      layer_index[name] = static_cast<int>(controller->layers_.size());
      controller->layers_.push_back(AnimatorLayer{name});
      return &controller->layers_.back();
    }
    return &controller->layers_[it->second];
  };

  // The TOML format groups sections by tag, so [layer] sections can come
  // after the states that use them. Create every named layer up front so
  // its weight and blending always apply.
  for (const auto& section : document.sections) {
    if (section.tag != "layer") continue;
    CheckSection(section, kLayerKeys, warnings);
    const std::string name = mtext::GetStringKey(section, "name");
    if (!layer_index.contains(name)) {
      layer_index[name] = static_cast<int>(controller->layers_.size());
      controller->layers_.push_back(AnimatorLayer{name});
    }
    AnimatorLayer* layer = &controller->layers_[layer_index[name]];
    layer->weight =
        static_cast<float>(mtext::GetFloatKey(section, "weight", 1.0));
    layer->additive = mtext::GetStringKey(section, "blending") == "additive";
  }

  for (const auto& section : document.sections) {
    if (section.tag == "model") {
      CheckSection(section, kModelKeys, warnings);
      if (auto model = mtext::FindKey(section, "model")) {
        if (auto res = model->Get<mtext::Resource>())
          controller->model_ = res->path;
        if (auto s = model->ToString()) controller->model_ = *s;
      }
      if (auto loops = mtext::FindKey(section, "loop_clips")) {
        controller->loop_all_ = false;
        if (auto array = loops->Get<mtext::Array>()) {
          for (const auto& item : *array) {
            if (auto s = item.ToString()) controller->loop_clips_.insert(*s);
          }
        }
      }
      controller->root_motion_node_ =
          mtext::GetStringKey(section, "root_motion_node");
    } else if (section.tag == "parameter") {
      CheckSection(section, kParameterKeys, warnings);
      AnimatorParameter parameter;
      parameter.name = mtext::GetStringKey(section, "name");
      const std::string type = mtext::GetStringKey(section, "type", "float");
      if (type == "int") parameter.type = AnimatorParameter::Type::kInt;
      if (type == "bool") parameter.type = AnimatorParameter::Type::kBool;
      if (type == "trigger") parameter.type = AnimatorParameter::Type::kTrigger;
      parameter.default_value = ToFloat(mtext::FindKey(section, "default"));
      controller->parameters_.push_back(parameter);
    } else if (section.tag == "state") {
      CheckSection(section, kStateKeys, warnings);
      AnimatorLayer* layer = layer_of(section);
      AnimatorState state;
      state.name = mtext::GetStringKey(section, "name");
      state.speed =
          static_cast<float>(mtext::GetFloatKey(section, "speed", 1.0));
      state.speed_parameter = mtext::GetStringKey(section, "speed_parameter");
      state.clip = mtext::GetStringKey(section, "clip");
      const std::string blend = mtext::GetStringKey(section, "blend");
      if (blend == "1d") state.blend = AnimatorState::Blend::k1D;
      if (blend == "2d_simple") state.blend = AnimatorState::Blend::k2DSimple;
      if (blend == "2d_freeform")
        state.blend = AnimatorState::Blend::k2DFreeform;
      if (blend == "2d_cartesian")
        state.blend = AnimatorState::Blend::k2DCartesian;
      state.parameter = mtext::GetStringKey(section, "parameter");
      state.parameter_y = mtext::GetStringKey(section, "parameter_y");
      if (auto motions = mtext::FindKey(section, "motions")) {
        if (auto array = motions->Get<mtext::Array>()) {
          for (const auto& item : *array) {
            auto parts = item.Get<mtext::Array>();
            if (!parts || parts->empty()) continue;
            BlendMotion motion;
            motion.clip = (*parts)[0].ToString().value_or("");
            if (parts->size() > 1) motion.threshold = ToFloat(&(*parts)[1]);
            if (parts->size() > 3) {
              motion.position =
                  glm::vec2(ToFloat(&(*parts)[2]), ToFloat(&(*parts)[3]));
            }
            if (parts->size() > 4)
              motion.time_scale = ToFloat(&(*parts)[4], 1.0f);
            state.motions.push_back(motion);
          }
        }
      }
      if (mtext::GetBoolKey(section, "default", false))
        layer->default_state = static_cast<int>(layer->states.size());
      layer->states.push_back(std::move(state));
    }
  }

  // Transitions name their states, so read them once every state exists.
  for (const auto& section : document.sections) {
    if (section.tag != "transition") continue;
    CheckSection(section, kTransitionKeys, warnings);
    AnimatorLayer* layer = layer_of(section);
    auto find = [&](const std::string& name) {
      for (size_t i = 0; i < layer->states.size(); i++) {
        if (layer->states[i].name == name) return static_cast<int>(i);
      }
      return -2;
    };
    AnimatorTransition transition;
    const std::string from = mtext::GetStringKey(section, "from");
    const std::string to = mtext::GetStringKey(section, "to");
    transition.from = from == "Any State" ? -1 : find(from);
    transition.to = find(to);
    if (transition.from == -2 || transition.to < 0) {
      if (error)
        *error = std::format("{}: transition {} -> {} names a missing state",
                             section.line, from, to);
      return nullptr;
    }
    transition.duration =
        static_cast<float>(mtext::GetFloatKey(section, "duration", 0.25));
    transition.fixed_duration =
        mtext::GetBoolKey(section, "fixed_duration", true);
    transition.offset =
        static_cast<float>(mtext::GetFloatKey(section, "offset", 0.0));
    transition.has_exit_time =
        mtext::GetBoolKey(section, "has_exit_time", false);
    transition.exit_time =
        static_cast<float>(mtext::GetFloatKey(section, "exit_time", 1.0));
    if (auto conditions = mtext::FindKey(section, "conditions")) {
      if (auto array = conditions->Get<mtext::Array>()) {
        for (const auto& item : *array) {
          auto parts = item.Get<mtext::Array>();
          if (!parts || parts->size() < 2) continue;
          AnimatorCondition condition;
          condition.parameter = (*parts)[0].ToString().value_or("");
          const std::string mode = (*parts)[1].ToString().value_or("if");
          using Mode = AnimatorCondition::Mode;
          static const std::map<std::string, Mode> kModes = {
              {"if", Mode::kIf},           {"ifnot", Mode::kIfNot},
              {"greater", Mode::kGreater}, {"less", Mode::kLess},
              {"equals", Mode::kEquals},   {"notequal", Mode::kNotEqual}};
          if (auto it = kModes.find(mode); it != kModes.end())
            condition.mode = it->second;
          if (parts->size() > 2) condition.threshold = ToFloat(&(*parts)[2]);
          transition.conditions.push_back(condition);
        }
      }
    }
    layer->transitions.push_back(std::move(transition));
  }

  if (warnings) {
    std::vector<std::string> parameter_names;
    for (const auto& parameter : controller->parameters_) {
      parameter_names.push_back(parameter.name);
    }
    auto known = [&](const std::string& name) {
      return name.empty() ||
             std::find(parameter_names.begin(), parameter_names.end(), name) !=
                 parameter_names.end();
    };
    for (const auto& section : document.sections) {
      if (section.tag == "state") {
        for (const char* key :
             {"parameter", "parameter_y", "speed_parameter"}) {
          const std::string name = mtext::GetStringKey(section, key);
          if (!known(name)) {
            warnings->push_back(std::format(
                "line {}: state \"{}\" names undeclared parameter \"{}\"",
                section.line, mtext::GetStringKey(section, "name"), name));
          }
        }
        if (mtext::GetStringKey(section, "clip").empty() &&
            !mtext::FindKey(section, "motions")) {
          warnings->push_back(
              std::format("line {}: state \"{}\" has no clip or motions",
                          section.line, mtext::GetStringKey(section, "name")));
        }
      } else if (section.tag == "transition") {
        if (auto conditions = mtext::FindKey(section, "conditions")) {
          if (auto array = conditions->Get<mtext::Array>()) {
            for (const auto& item : *array) {
              auto parts = item.Get<mtext::Array>();
              if (!parts || parts->empty()) continue;
              const std::string name = (*parts)[0].ToString().value_or("");
              if (!known(name)) {
                warnings->push_back(std::format(
                    "line {}: transition condition names undeclared "
                    "parameter \"{}\"",
                    section.line, name));
              }
            }
          }
        }
      }
    }
  }
  return controller;
}

bool AnimatorController::IsLooping(std::string_view clip) const {
  return loop_all_ || loop_clips_.contains(clip);
}

}  // namespace Mercury
