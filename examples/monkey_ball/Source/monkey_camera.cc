// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#include "monkey_camera.h"

#include <algorithm>
#include <cmath>

MERCURY_SCRIPT(MonkeyCamera);

glm::vec3 MonkeyCamera::Offset() const {
  const float yaw_rad = yaw * Mercury::Mathf::kDeg2Rad;
  return glm::vec3(std::sin(yaw_rad) * distance, height,
                   std::cos(yaw_rad) * distance);
}

void MonkeyCamera::OnStart() {
  target_object_ = Get(target);
  if (target_object_) {
    auto& transform = GetTransform();
    transform.SetPosition(target_object_.GetTransform()->GetPosition() +
                          Offset());
    transform.SetRotate(glm::vec3(pitch, yaw, 0.0f));
  }
}

void MonkeyCamera::OnTick(double dt) {
  if (!target_object_) {
    target_object_ = Get(target);
    if (!target_object_) return;
  }
  const float fdt = static_cast<float>(dt);
  if (IsKeyPressed(GLFW_KEY_Q)) yaw -= turnSpeed * fdt;
  if (IsKeyPressed(GLFW_KEY_E)) yaw += turnSpeed * fdt;
  yaw = Mercury::Mathf::Repeat(yaw, 360.0f);

  auto& transform = GetTransform();
  const glm::vec3 target_pos =
      target_object_.GetTransform()->GetPosition() + Offset();
  const float factor = std::min(1.0f, smoothSpeed * fdt);
  const glm::vec3 cur = transform.GetPosition();
  transform.SetPosition(cur + (target_pos - cur) * factor);
  transform.SetRotate(glm::vec3(pitch, yaw, 0.0f));
}
