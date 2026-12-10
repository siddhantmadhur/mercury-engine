// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#ifndef MONKEY_BALL_ROTATING_HAZARD_H
#define MONKEY_BALL_ROTATING_HAZARD_H

#include "scripting/behaviour.h"

class RotatingHazard : public Mercury::Behaviour {
 public:
  void Reflect(Mercury::Reflector& r) override {
    r.Field("degreesPerSecond", degreesPerSecond)
        .Tooltip("Euler rotation speed in degrees per second");
  }

  void OnTick(double dt) override;

  glm::vec3 degreesPerSecond{0.0f, 60.0f, 0.0f};
};

#endif  // MONKEY_BALL_ROTATING_HAZARD_H
