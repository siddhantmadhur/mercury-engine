// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#ifndef BREAKOUT_BREAKOUT_BALL_H
#define BREAKOUT_BREAKOUT_BALL_H

#include "scripting/behaviour.h"

class BreakoutBall : public Mercury::Behaviour {
 public:
  void Reflect(Mercury::Reflector& r) override {
    r.Field("speed", speed).Tooltip("World units per second");
    r.Field("minVertical", minVertical)
        .Tooltip("Smallest share of the direction that is vertical");
    r.Field("startY", startY).Tooltip("Y position the ball is served from");
  }

  void ReflectMethods(Mercury::MethodReflector& m) override {
    m.Method("Launch", [this] { Launch(); });
  }

  void OnStart() override;
  void OnTick(double dt) override;
  void OnCollisionEnter(Mercury::GameObject other) override;
  void Launch();

  float speed = 160.0f;
  float minVertical = 0.35f;
  float startY = -136.0f;

 private:
  bool launched_this_tick_ = false;
};

#endif  // BREAKOUT_BREAKOUT_BALL_H
