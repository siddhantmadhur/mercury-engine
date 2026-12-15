// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

//
// Created by smadhur on 5/8/2026.
//

#ifndef MERCURY_ENGINE_CAMERA_H
#define MERCURY_ENGINE_CAMERA_H
#include <glm/glm.hpp>

#include "transform.h"

namespace Mercury {
class Camera {
 public:
  Camera();
  ~Camera();

  // The camera reads its orientation (pitch, yaw, roll) from the entity's
  // Transform — rotation_.x is pitch, rotation_.y is yaw, rotation_.z is roll,
  // all in degrees. Position likewise comes from the Transform.
  glm::mat4 GetView(const Transform& t);
  glm::mat4 GetProjection(float width, float height);
  void SetZoom(float zoom);
  float GetZoom();
  glm::vec3 GetDirection(const Transform& t) const;
  glm::vec3 GetInterpolatedDirection(const Transform& t) const;

  void SetFOV(float);
  float GetFOV() const { return fov_; }
  void SetOrthographic(bool enabled, float half_height = 10.0f);
  bool IsOrthographic() const { return orthographic_; }
  float GetOrthoSize() const { return ortho_size_; }
  void SetClipPlanes(float near_plane, float far_plane);

  // Off (the default, used by the hand-written examples): pitch and yaw
  // point the camera and yaw 0 looks down +X. On (maps and the editor): the
  // camera turns like any other object, so rotation (0, 0, 0) looks down -Z
  // with +Y up, and roll is applied too.
  void SetUseObjectRotation(bool enabled) { use_object_rotation_ = enabled; }

  glm::vec3 GetRayFromScreen(glm::vec2 cursor, glm::vec2 res,
                             const Transform& t);

 private:
  glm::mat4 view_{};
  glm::mat4 proj_{};

  float fov_ = 60.0f;

  float zoom_ = 1.0f;
  float near_ = 0.1f;
  float far_ = 1000.0f;
  bool orthographic_ = false;
  float ortho_size_ = 10.0f;
  bool use_object_rotation_ = false;
};
}  // namespace Mercury

#endif  // MERCURY_ENGINE_CAMERA_H
