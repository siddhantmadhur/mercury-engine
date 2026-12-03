// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#include "breakout_paddle.h"

#include <algorithm>
#include <cmath>

MERCURY_SCRIPT(BreakoutPaddle);

void BreakoutPaddle::OnTick(double /*dt*/) {
  float direction = 0.0f;
  if (IsKeyPressed(GLFW_KEY_A) || IsKeyPressed(GLFW_KEY_LEFT))
    direction -= 1.0f;
  if (IsKeyPressed(GLFW_KEY_D) || IsKeyPressed(GLFW_KEY_RIGHT))
    direction += 1.0f;

  auto& transform = GetTransform();
  glm::vec3 pos = transform.GetPosition();
  if (std::abs(pos.x) > limit) {
    pos.x = std::clamp(pos.x, -limit, limit);
    transform.SetPosition(pos);
  }
  if ((pos.x >= limit && direction > 0.0f) ||
      (pos.x <= -limit && direction < 0.0f)) {
    direction = 0.0f;
  }
  transform.SetVelocity(glm::vec3(direction * speed, 0.0f, 0.0f));
}
