// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

//
// Created by smadhur on 5/8/2026.
//

#include "camera.h"

#include <algorithm>
#include <cmath>
#include <glm/glm.hpp>

#include "glm/ext/matrix_clip_space.hpp"
#include "glm/ext/matrix_transform.hpp"

namespace Mercury {
Camera::Camera() {}

Camera::~Camera() {}

glm::mat4 Camera::GetProjection(float width, float height) {
#ifdef TOPDOWN_2D_VIEW
  glm::mat4 proj = glm::ortho<float>(-width / 2, width / 2, -height / 2,
                                     height / 2, -1.0f, 1.0f);
#else
  // Before the first resize (or on a minimized window) the viewport has no
  // height, so fall back to 16:9 instead of dividing by zero.
  float aspect = height > 0.0f ? width / height : 16.0f / 9.0f;

  if (orthographic_) {
    const float half_h = std::max(ortho_size_, 0.01f);
    const float half_w = half_h * aspect;
    return glm::ortho(-half_w, half_w, -half_h, half_h, near_, far_);
  }
  glm::mat4 proj = glm::perspective(glm::radians(fov_), aspect, near_, far_);

#endif

  return proj;
}

void Camera::SetZoom(float zoom) { this->zoom_ = zoom; }
float Camera::GetZoom() { return this->zoom_; }

static glm::vec3 DirectionFromEuler(float pitch_deg, float yaw_deg) {
  glm::vec3 direction;
  float yaw = glm::radians(yaw_deg);
  float pitch = glm::radians(pitch_deg);
  direction.x = cos(yaw) * cos(pitch);
  direction.y = sin(pitch);
  direction.z = sin(yaw) * cos(pitch);
  return glm::normalize(direction);
}

glm::vec3 Camera::GetDirection(const Transform& t) const {
  if (use_object_rotation_) {
    return t.GetRotationQuat() * glm::vec3(0.0f, 0.0f, -1.0f);
  }
  auto rot = t.GetRotate();
  return DirectionFromEuler(rot.x, rot.y);
}

glm::vec3 Camera::GetInterpolatedDirection(const Transform& t) const {
  if (use_object_rotation_) {
    return glm::mat3(t.GetRotationMatrix()) * glm::vec3(0.0f, 0.0f, -1.0f);
  }
  auto rot = t.GetInterpolatedRotation();
  return DirectionFromEuler(rot.x, rot.y);
}

void Camera::SetFOV(float fov) { this->fov_ = fov; }

void Camera::SetOrthographic(bool enabled, float half_height) {
  orthographic_ = enabled;
  ortho_size_ = std::max(half_height, 0.01f);
}

void Camera::SetClipPlanes(float near_plane, float far_plane) {
  near_ = std::max(near_plane, 1e-4f);
  far_ = std::max(far_plane, near_ * 2.0f);
}

glm::vec3 Camera::GetRayFromScreen(glm::vec2 cursor, glm::vec2 res,
                                   const Transform& t) {
  if (res.x <= 0.0f || res.y <= 0.0f) return GetDirection(t);
  auto mouse = glm::vec2((2.0f * cursor.x) / res.x - 1.0f,
                         1.0 - (2.0f * cursor.y) / res.y);

  // GLM_FORCE_DEPTH_ZERO_TO_ONE: the near plane sits at NDC z = 0.
  glm::vec4 ray_start_ndc(mouse.x, mouse.y, 0.0f, 1.0f);
  glm::vec4 ray_end_ndc(mouse.x, mouse.y, 1.0f, 1.0f);

  glm::mat4 inv_vp = glm::inverse(GetProjection(res.x, res.y) * GetView(t));

  glm::vec4 ray_start_world = inv_vp * ray_start_ndc;
  if (std::abs(ray_start_world.w) < 1e-7f) return GetDirection(t);
  ray_start_world /= ray_start_world.w;

  glm::vec4 ray_end_world = inv_vp * ray_end_ndc;
  if (std::abs(ray_end_world.w) < 1e-7f) return GetDirection(t);
  ray_end_world /= ray_end_world.w;

  glm::vec3 delta = glm::vec3(ray_end_world) - glm::vec3(ray_start_world);
  if (glm::dot(delta, delta) < 1e-12f) return GetDirection(t);
  return glm::normalize(delta);
}

glm::mat4 Camera::GetView(const Transform& t) {
  glm::vec3 position = t.GetInterpolatedPosition();
#ifdef TOPDOWN_2D_VIEW
  glm::mat4 view = glm::scale(glm::mat4(1.0f), glm::vec3(zoom_, zoom_, 1.0f));
  view = glm::translate(view, glm::vec3(-position.x, -position.y, 0.0));
#else

  glm::vec3 cameraFront = GetInterpolatedDirection(t);

  glm::vec3 cameraPos(position);
  glm::vec3 cameraUp(0.0, 1.0, 0.0);
  if (use_object_rotation_) {
    cameraUp = glm::mat3(t.GetRotationMatrix()) * glm::vec3(0.0f, 1.0f, 0.0f);
  }

  glm::mat4 view = glm::lookAt(cameraPos, cameraPos + cameraFront, cameraUp);
#endif

  return view;
}

}  // namespace Mercury
