// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#include "paddle.h"

#include <algorithm>

MERCURY_SCRIPT(Paddle);

void Paddle::Move(float velocity_y) {
  auto& transform = GetTransform();
  glm::vec3 pos = transform.GetPosition();
  if (pos.y > limit || pos.y < -limit) {
    pos.y = std::clamp(pos.y, -limit, limit);
    transform.SetPosition(pos);
  }
  if ((pos.y >= limit && velocity_y > 0.0f) ||
      (pos.y <= -limit && velocity_y < 0.0f)) {
    velocity_y = 0.0f;
  }
  transform.SetVelocity(glm::vec3(0.0f, velocity_y, 0.0f));
}
