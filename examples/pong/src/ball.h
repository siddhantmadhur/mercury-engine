// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#ifndef PONG_BALL_H
#define PONG_BALL_H

#include "scripting/behaviour.h"

// Serves the ball and keeps it moving at a constant speed.
class Ball : public Mercury::Behaviour {
 public:
  void Reflect(Mercury::Reflector& r) override {
    r.Field("speed", speed).Tooltip("World units per second");
    r.Field("minHorizontal", minHorizontal)
        .Tooltip("Smallest share of the direction that is horizontal");
    r.Field("serveAngle", serveAngle)
        .Tooltip("Serves go within this many degrees of horizontal");
  }

  void ReflectMethods(Mercury::MethodReflector& m) override {
    m.Method("Serve", [this] { Serve(); });
  }

  void OnStart() override;
  void OnTick(double dt) override;
  void Serve();

  float speed = 60.0f;
  float minHorizontal = 0.45f;
  float serveAngle = 35.0f;

 private:
  bool served_this_tick_ = false;
};

#endif  // PONG_BALL_H
