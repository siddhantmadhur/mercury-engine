// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#include "enemy_ai.h"

#include <algorithm>

#include "paddle.h"

MERCURY_SCRIPT(EnemyAI);

void EnemyAI::OnStart() {
  paddle_ = GetBehaviour<Paddle>();
  if (!paddle_) PDebug::error("EnemyAI needs a Paddle on the same node");
  ball_object_ = Get(ball);
}

void EnemyAI::OnTick(double /*dt*/) {
  if (!paddle_ || !ball_object_) return;
  const float diff = ball_object_.GetTransform()->GetPosition().y -
                     GetTransform().GetPosition().y;
  paddle_->Move(std::clamp(diff * gain, -speed, speed));
}
