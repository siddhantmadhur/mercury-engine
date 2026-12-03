// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#include "breakout_game.h"

MERCURY_SCRIPT(BreakoutGame);

void BreakoutGame::OnStart() {
  bricks_ = static_cast<int>(GetScene().FindGameObjectsWithTag("Brick").size());
}

void BreakoutGame::OnTick(double /*dt*/) {
  if (bricks_ == 0 && !announced_win_) {
    announced_win_ = true;
    PDebug::log("You win!");
  }
}

void BreakoutGame::BrickDestroyed() {
  if (bricks_ > 0) bricks_--;
}

void BreakoutGame::BallLost() {
  lost_++;
  PDebug::log("Ball has fallen off");
}
