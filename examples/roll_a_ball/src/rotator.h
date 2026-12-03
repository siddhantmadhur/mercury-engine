// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#ifndef ROLL_A_BALL_ROTATOR_H
#define ROLL_A_BALL_ROTATOR_H

#include "scripting/behaviour.h"

// Spins the node at a constant rate.
class Rotator : public Mercury::Behaviour {
 public:
  void Reflect(Mercury::Reflector& r) override {
    r.Field("degreesPerSecond", degreesPerSecond);
  }

  void OnTick(double dt) override;

  glm::vec3 degreesPerSecond{15.0f, 30.0f, 45.0f};
};

#endif  // ROLL_A_BALL_ROTATOR_H
