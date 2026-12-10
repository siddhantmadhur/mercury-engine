// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#include "player_controller.h"

#include "paddle.h"

MERCURY_SCRIPT(PlayerController);

void PlayerController::OnStart() {
  paddle_ = GetBehaviour<Paddle>();
  if (!paddle_)
    PDebug::error("PlayerController needs a Paddle on the same node");
  up_ = Mercury::InputManager::KeyFromName(upKey);
  down_ = Mercury::InputManager::KeyFromName(downKey);
}

void PlayerController::OnTick(double /*dt*/) {
  if (!paddle_) return;
  float direction = 0.0f;
  if (IsKeyPressed(up_)) direction += 1.0f;
  if (IsKeyPressed(down_)) direction -= 1.0f;
  paddle_->Move(direction * speed);
}
