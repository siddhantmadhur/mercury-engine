// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

//
// Created by smadhur on 4/12/2026.
//

#include "transform.h"

#include <algorithm>
#include <cmath>

#include "debugger/debugger.h"
#include "glm/common.hpp"
#include "glm/ext/matrix_transform.hpp"
#include "glm/glm.hpp"
#include "glm/trigonometric.hpp"

namespace Mercury {
Transform::Transform() : transformations_(0) {
  this->position_ = glm::vec3(0.0f);
  this->interpolated_position_ = glm::vec3(0.0f);
  this->previous_position_ = glm::vec3(0.0f);
  this->velocity_ = glm::vec3(0.0f);
  this->rotation_ = glm::vec3(0.0f);
  this->interpolated_rotation_ = glm::vec3(0.0f);
  this->previous_rotation_ = glm::vec3(0.0f);
  this->local_position_ = glm::vec3(0.0f);
  this->local_rotation_ = glm::vec3(0.0f);
  this->local_scale_ = glm::vec3(1.0f);
  this->interpolated_scale_ = glm::vec3(1.0f);
  this->previous_scale_ = glm::vec3(1.0f);
}
Transform::Transform(glm::vec3 position) : transformations_(0) {
  this->position_ = position;
  this->previous_position_ = position;
  this->interpolated_position_ = position;
  this->velocity_ = glm::vec3(0.0f);
  this->rotation_ = glm::vec3(0.0f);
  this->interpolated_rotation_ = glm::vec3(0.0f);
  this->previous_rotation_ = glm::vec3(0.0f);
  this->local_position_ = position;
  this->local_rotation_ = glm::vec3(0.0f);
  this->local_scale_ = glm::vec3(1.0f);
  this->interpolated_scale_ = glm::vec3(1.0f);
  this->previous_scale_ = glm::vec3(1.0f);
}

glm::vec3 Transform::GetPosition() const { return this->position_; }
void Transform::SetPosition(glm::vec3 position) {
  at_rest_ = false;
  this->position_ = position;
  MarkTransformation(kTransformPosition);
  dirty_ = true;
  if (on_world_changed_) on_world_changed_();
}

void Transform::SetLocalPosition(glm::vec3 position) {
  parent_inputs_valid_ = false;
  this->local_position_ = position;
  dirty_ = true;
  if (on_local_changed_) on_local_changed_();
}

void Transform::SetLocalRotate(glm::vec3 rotation) {
  parent_inputs_valid_ = false;
  this->local_rotation_ = rotation;
  dirty_ = true;
  if (on_local_changed_) on_local_changed_();
}

void Transform::SetLocalScale(glm::vec3 scale) {
  parent_inputs_valid_ = false;
  this->local_scale_ = scale;
  dirty_ = true;
  if (on_local_changed_) on_local_changed_();
}

void Transform::SetWorldTransformInternal(glm::vec3 pos, glm::vec3 rot,
                                          glm::vec3 scale) {
  at_rest_ = false;
  this->position_ = pos;
  this->rotation_ = rot;
  this->scale_ = scale;
  MarkTransformation(kTransformPosition);
  MarkTransformation(kTransformRotation);
  dirty_ = true;
}

void Transform::SetWorldPositionInternal(glm::vec3 pos) {
  at_rest_ = false;
  this->position_ = pos;
  MarkTransformation(kTransformPosition);
  dirty_ = true;
}

void Transform::SetWorldRotationInternal(glm::vec3 rot) {
  at_rest_ = false;
  this->rotation_ = rot;
  MarkTransformation(kTransformRotation);
  dirty_ = true;
}

void Transform::SetWorldScaleInternal(glm::vec3 scale) {
  at_rest_ = false;
  this->scale_ = scale;
  dirty_ = true;
}

void Transform::SetInterpolatedTransformInternal(glm::vec3 pos, glm::quat rot,
                                                 glm::vec3 scale) {
  at_rest_ = false;
  interpolated_position_ = pos;
  interpolated_rotation_quat_ = rot;
  interpolated_scale_ = scale;
  if (rot == glm::quat(1.0f, 0.0f, 0.0f, 0.0f)) {
    interpolated_rotation_ = glm::vec3(0.0f);
    rotation_matrix_ = glm::mat4(1.0f);
  } else {
    interpolated_rotation_ = QuatToEuler(rot);
    rotation_matrix_ = glm::mat4_cast(rot);
  }
  matrix_alpha_ = -1.0f;
  dirty_ = true;
}

glm::vec3 Transform::GetVelocity() const { return this->velocity_; }
void Transform::SetVelocity(glm::vec3 velocity) {
  this->velocity_ = velocity;
  MarkTransformation(kTransformLinearVelocity);
}
void Transform::SetRotate(glm::vec3 new_value) {
  at_rest_ = false;
  this->rotation_ = new_value;
  MarkTransformation(kTransformRotation);
  dirty_ = true;
  if (on_world_changed_) on_world_changed_();
}
void Transform::ChangeRotate(glm::vec3 delta) {
  at_rest_ = false;
  rotation_ += delta;
  MarkTransformation(kTransformRotation);
  dirty_ = true;
  if (on_world_changed_) on_world_changed_();
}

void Transform::SetScale(glm::vec3 scale) {
  at_rest_ = false;
  this->scale_ = scale;
  dirty_ = true;
  if (on_world_changed_) on_world_changed_();
}
glm::vec3 Transform::GetRotate() const { return this->rotation_; }
glm::vec3 Transform::GetScale() const { return this->scale_; }
glm::vec3 Transform::GetInterpolatedRotation() const {
  return this->interpolated_rotation_;
}
glm::quat Transform::GetInterpolatedRotationQuat() const {
  return this->interpolated_rotation_quat_;
}
glm::mat4 Transform::GetRotationMatrix() const { return rotation_matrix_; }
void Transform::SetVelocityMagnitude(float) {
  MarkTransformation(kTransformLinearMagnitude);
}

void Transform::Move(glm::vec3 movement) {
  at_rest_ = false;
  this->position_ += movement;
  MarkTransformation(kTransformPosition);
  dirty_ = true;
  if (on_world_changed_) on_world_changed_();
}

glm::vec3 Transform::GetInterpolatedPosition() const {
  return this->interpolated_position_;
}

glm::vec3 Transform::GetInterpolatedScale() const {
  return this->interpolated_scale_;
}

void Transform::Interpolate(float alpha) {
  if (at_rest_) return;
  float a = glm::clamp(alpha, 0.0f, 1.0f);
  interpolated_position_ = glm::mix(previous_position_, position_, a);
  interpolated_scale_ = glm::mix(previous_scale_, scale_, a);
  // Rebuild the rotation quat and matrix only when what they are built from
  // changed.
  const float matrix_alpha = previous_rotation_ == rotation_ ? 1.0f : a;
  if (previous_rotation_ != matrix_previous_ || rotation_ != matrix_current_ ||
      matrix_alpha != matrix_alpha_) {
    matrix_previous_ = previous_rotation_;
    matrix_current_ = rotation_;
    matrix_alpha_ = matrix_alpha;
    if (previous_rotation_ == glm::vec3(0.0f) && rotation_ == glm::vec3(0.0f)) {
      interpolated_rotation_quat_ = glm::quat(1.0f, 0.0f, 0.0f, 0.0f);
      interpolated_rotation_ = glm::vec3(0.0f);
      rotation_matrix_ = glm::mat4(1.0f);  // most entities never rotate
    } else if (previous_rotation_ == rotation_) {
      interpolated_rotation_quat_ = EulerToQuat(rotation_);
      interpolated_rotation_ = rotation_;
      rotation_matrix_ = glm::mat4_cast(interpolated_rotation_quat_);
    } else {
      // Slerp rather than mixing angles, so a body whose angle wraps from
      // 179 to -179 degrees turns 2 degrees instead of spinning back.
      interpolated_rotation_quat_ =
          glm::normalize(glm::slerp(EulerToQuat(previous_rotation_),
                                    EulerToQuat(rotation_), matrix_alpha));
      interpolated_rotation_ = QuatToEuler(interpolated_rotation_quat_);
      rotation_matrix_ = glm::mat4_cast(interpolated_rotation_quat_);
    }
  }
  if (interpolated_position_ != last_built_position_ ||
      interpolated_rotation_quat_ != last_built_rotation_ ||
      interpolated_scale_ != last_built_scale_) {
    dirty_ = true;
  }
  at_rest_ = previous_position_ == position_ &&
             previous_rotation_ == rotation_ && previous_scale_ == scale_ &&
             matrix_alpha_ == 1.0f;
}

glm::quat Transform::EulerToQuat(glm::vec3 degrees) {
  return glm::quat(glm::radians(degrees));
}

glm::vec3 Transform::QuatToEuler(glm::quat rotation) {
  glm::vec3 degrees = glm::degrees(glm::eulerAngles(rotation));
  // Tidy values that are 0 up to rounding, so saved maps stay readable.
  for (int i = 0; i < 3; i++) {
    if (std::abs(degrees[i]) < 1e-4f) degrees[i] = 0.0f;
  }
  return degrees;
}

void Transform::CaptureTickSnapshot() {
  previous_position_ = position_;
  previous_rotation_ = rotation_;
  previous_scale_ = scale_;
}
void Transform::SnapInterpolation() {
  CaptureTickSnapshot();
  Interpolate(1.0f);
  dirty_ = true;
}

void Transform::MarkTransformation(TransformationType type) {
  // The list only records which properties were written since the last clear,
  // in call order; recording a type twice would grow it without bound for
  // entities the physics system never clears.
  if (std::find(transformations_.begin(), transformations_.end(), type) ==
      transformations_.end()) {
    transformations_.push_back(type);
  }
}

std::vector<TransformationType> Transform::GetTransformations() {
  auto transformations = transformations_;
  return transformations;
}
void Transform::ClearTransformations() { transformations_.clear(); }
}  // namespace Mercury
