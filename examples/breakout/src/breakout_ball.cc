// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#include "breakout_ball.h"

#include <cmath>

#include "breakout_game.h"

MERCURY_SCRIPT(BreakoutBall);

void BreakoutBall::OnStart() { Launch(); }

void BreakoutBall::Launch() {
  const float side = Mercury::Random::Value() < 0.5f ? -1.0f : 1.0f;
  const float degree = 90.0f + side * Mercury::Random::Range(20.0f, 40.0f);
  const float radians = degree * Mercury::Mathf::kDeg2Rad;
  const glm::vec3 direction(std::cos(radians), std::sin(radians), 0.0f);
  auto& transform = GetTransform();
  transform.SetPosition(glm::vec3(0.0f, startY, 0.0f));
  transform.SetVelocity(direction * speed);
  launched_this_tick_ = true;
}

void BreakoutBall::OnTick(double /*dt*/) {
  // A velocity set by Launch overrides this tick's bounce; leave it alone.
  if (launched_this_tick_) {
    launched_this_tick_ = false;
    return;
  }

  auto& transform = GetTransform();
  const glm::vec3 vel = transform.GetVelocity();
  const float current = glm::length(vel);
  if (current <= 0.0f) return;

  glm::vec3 dir = vel / current;
  bool correct = std::abs(current - speed) > 1.0f;
  if (std::abs(dir.y) < minVertical) {
    const float sign = dir.y == 0.0f ? 1.0f : std::copysign(1.0f, dir.y);
    dir.y = sign * minVertical;
    dir.x = std::copysign(std::sqrt(1.0f - minVertical * minVertical),
                          dir.x == 0.0f ? 1.0f : dir.x);
    correct = true;
  }
  if (correct) transform.SetVelocity(dir * speed);
}

void BreakoutBall::OnCollisionEnter(Mercury::GameObject other) {
  auto root = Find("Breakout");
  BreakoutGame* game = root ? root.GetBehaviour<BreakoutGame>() : nullptr;
  if (other.CompareTag("Floor")) {
    if (game) game->BallLost();
    Launch();
  } else if (other.CompareTag("Brick")) {
    Destroy(other);
    if (game) game->BrickDestroyed();
  }
}
