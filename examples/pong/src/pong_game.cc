// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#include "pong_game.h"

#include "ball.h"

MERCURY_SCRIPT(PongGame);

void PongGame::OnStart() {
  if (auto ball_obj = Get(ball)) {
    ball_script_ = ball_obj.GetBehaviour<Ball>();
  }
  if (!ball_script_) {
    PDebug::error("PongGame: \"{}\" has no Ball script", ball.path);
  }
  if (auto* document = GetDocument();
      document && document->rootVisualElement()) {
    document->rootVisualElement()->SetDataSource(AsDataSource());
  }
}

void PongGame::Score(Side scorer) {
  if (scored_this_tick_) return;
  scored_this_tick_ = true;
  if (scorer == Side::kPlayer) {
    PDebug::log("Player scored");
    player_wins_ += 1;
  } else {
    PDebug::log("Enemy scored");
    enemy_wins_ += 1;
  }
  if (ball_script_) ball_script_->Serve();
}

void PongGame::OnTick(double /*dt*/) {
  scored_this_tick_ = false;
  if (IsKeyPressed(GLFW_KEY_ESCAPE)) Quit();
}
