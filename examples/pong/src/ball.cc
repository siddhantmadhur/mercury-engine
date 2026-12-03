// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#include "ball.h"

#include <cmath>

MERCURY_SCRIPT(Ball);

void Ball::OnStart() { Serve(); }

void Ball::Serve() {
  if (served_this_tick_) return;
  served_this_tick_ = true;
  PDebug::log("Starting new round...");

  const float degree = serveAngle > 0.0f
                           ? Mercury::Random::Range(-serveAngle, serveAngle)
                           : 0.0f;
  const float side = Mercury::Random::Value() < 0.5f ? 1.0f : -1.0f;
  const float radians = degree * Mercury::Mathf::kDeg2Rad;
  const glm::vec3 direction(side * std::cos(radians), std::sin(radians), 0.0f);

  auto& transform = GetTransform();
  transform.SetPosition(glm::vec3(0.0f));
  transform.SetVelocity(direction * speed);
}

void Ball::OnTick(double /*dt*/) {
  if (served_this_tick_) {
    served_this_tick_ = false;
    return;
  }

  auto& transform = GetTransform();
  const glm::vec3 vel = transform.GetVelocity();
  const float current = glm::length(vel);
  if (current <= 0.0f) return;

  glm::vec3 dir = vel / current;
  bool correct = std::abs(current - speed) > 1.0f;
  if (std::abs(dir.x) < minHorizontal) {
    dir.x = std::copysign(minHorizontal, dir.x == 0.0f ? 1.0f : dir.x);
    dir.y =
        std::copysign(std::sqrt(1.0f - minHorizontal * minHorizontal), dir.y);
    correct = true;
  }
  if (correct) transform.SetVelocity(dir * speed);
}
