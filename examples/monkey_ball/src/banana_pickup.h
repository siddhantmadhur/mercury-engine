// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#ifndef MONKEY_BALL_BANANA_PICKUP_H
#define MONKEY_BALL_BANANA_PICKUP_H

#include "scripting/behaviour.h"

class BananaPickup : public Mercury::Behaviour {
 public:
  void Reflect(Mercury::Reflector& r) override {
    r.Field("points", points).Tooltip("Score awarded upon collection");
    r.Field("rotateSpeed", rotateSpeed)
        .Tooltip("Rotation speed in degrees/sec");
    r.Field("gameManager", gameManager).Tooltip("Node with GameManager script");
  }

  void OnTick(double dt) override;
  void OnTriggerEnter(Mercury::GameObject other) override;

  int points = 100;
  float rotateSpeed = 90.0f;
  Mercury::NodeRef gameManager{"GameManager"};

 private:
  bool collected_ = false;
};

#endif  // MONKEY_BALL_BANANA_PICKUP_H
