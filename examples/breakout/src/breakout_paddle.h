// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#ifndef BREAKOUT_BREAKOUT_PADDLE_H
#define BREAKOUT_BREAKOUT_PADDLE_H

#include "scripting/behaviour.h"

class BreakoutPaddle : public Mercury::Behaviour {
 public:
  void Reflect(Mercury::Reflector& r) override {
    r.Field("speed", speed).Tooltip("World units per second");
    r.Field("limit", limit)
        .Tooltip("Furthest the paddle's center may go from x = 0");
  }

  void OnTick(double dt) override;

  float speed = 260.0f;
  float limit = 300.0f;
};

#endif  // BREAKOUT_BREAKOUT_PADDLE_H
