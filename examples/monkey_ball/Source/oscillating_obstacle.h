// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#ifndef MONKEY_BALL_OSCILLATING_OBSTACLE_H
#define MONKEY_BALL_OSCILLATING_OBSTACLE_H

#include "scripting/behaviour.h"

class OscillatingObstacle : public Mercury::Behaviour {
 public:
  void Reflect(Mercury::Reflector& r) override {
    r.Field("moveAxis", moveAxis).Tooltip("Direction of translation");
    r.Field("distance", distance).Tooltip("Half-distance of movement");
    r.Field("speed", speed).Tooltip("Oscillation frequency in radians/sec");
  }

  void OnStart() override;
  void OnTick(double dt) override;

  glm::vec3 moveAxis{1.0f, 0.0f, 0.0f};
  float distance = 2.5f;
  float speed = 2.0f;

 private:
  glm::vec3 origin_{0.0f};
  float time_ = 0.0f;
};

#endif  // MONKEY_BALL_OSCILLATING_OBSTACLE_H
