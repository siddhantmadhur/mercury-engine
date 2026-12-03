// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#ifndef SPACE_INVADERS_SPACE_GAME_H
#define SPACE_INVADERS_SPACE_GAME_H

#include <vector>

#include "scripting/behaviour.h"

class SpaceGame : public Mercury::Behaviour {
 public:
  void ReflectData(Mercury::Reflector& r) override {
    r.Field("score", score_);
    r.Field("enemiesLeft", enemies_);
  }

  void ReflectMethods(Mercury::MethodReflector& m) override {
    m.Method("EnemyKilled", [this] { EnemyKilled(); });
    m.Method("AddScore", [this](int points) { AddScore(points); });
  }

  void OnStart() override;
  void OnTick(double dt) override;
  void SpawnPellet(glm::vec3 position);
  void EnemyKilled();
  void AddScore(int points);

 private:
  int score_ = 0;
  int enemies_ = 0;
  bool announced_win_ = false;
  std::vector<Mercury::GameObject> pellets_;
};

#endif  // SPACE_INVADERS_SPACE_GAME_H
