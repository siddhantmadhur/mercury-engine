// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#ifndef PONG_PADDLE_H
#define PONG_PADDLE_H

#include "scripting/behaviour.h"

class Paddle : public Mercury::Behaviour {
 public:
  void Reflect(Mercury::Reflector& r) override {
    r.Field("limit", limit)
        .Tooltip("Furthest the paddle's center may go from y = 0");
  }

  void Move(float velocity_y);

  float limit = 40.0f;
};

#endif  // PONG_PADDLE_H
