// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#ifndef PONG_PONG_GAME_H
#define PONG_PONG_GAME_H

#include "goal.h"
#include "scripting/behaviour.h"

class Ball;

// Keeps the score (shown by ui/scoreboard.uxml) and quits on Escape.
class PongGame : public Mercury::Behaviour {
 public:
  void Reflect(Mercury::Reflector& r) override { r.Field("ball", ball); }

  void ReflectData(Mercury::Reflector& r) override {
    r.Field("playerWins", player_wins_);
    r.Field("enemyWins", enemy_wins_);
  }

  void ReflectMethods(Mercury::MethodReflector& m) override {
    m.Method("Score", [this](int scorer) {
      Score(scorer == 0 ? Side::kPlayer : Side::kEnemy);
    });
  }

  void OnStart() override;
  void OnTick(double dt) override;
  void Score(Side scorer);

  Mercury::NodeRef ball{"Ball"};

 private:
  Ball* ball_script_ = nullptr;
  int player_wins_ = 0;
  int enemy_wins_ = 0;
  bool scored_this_tick_ = false;
};

#endif  // PONG_PONG_GAME_H
