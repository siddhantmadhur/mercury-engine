// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#ifndef ROLL_A_BALL_GAME_MANAGER_H
#define ROLL_A_BALL_GAME_MANAGER_H

#include "scripting/behaviour.h"

// Keeps the score and shows it (ui/score.uxml). Escape quits.
class GameManager : public Mercury::Behaviour {
 public:
  void Reflect(Mercury::Reflector& r) override {
    r.Field("player", player).Tooltip("Node with the PlayerController");
    r.Field("fallLimit", fallLimit)
        .Tooltip("Below this height the player is put back at the start");
  }

  void ReflectData(Mercury::Reflector& r) override {
    r.Property("scoreText", [this] {
      return Mercury::mtext::Variant("Score: " + std::to_string(score_) +
                                     " / " + std::to_string(total_));
    });
  }

  void ReflectMethods(Mercury::MethodReflector& m) override {
    m.Method("Collect", [this](int points) { Collect(points); });
  }

  void OnStart() override;
  void OnTick(double dt) override;
  void OnFrame(double dt) override;

  void Collect(int points);

  Mercury::NodeRef player{"Player"};
  float fallLimit = -10.0f;

 private:
  int score_ = 0;
  int total_ = 0;
  glm::vec3 start_position_ = glm::vec3(0.0f);
};

#endif  // ROLL_A_BALL_GAME_MANAGER_H
