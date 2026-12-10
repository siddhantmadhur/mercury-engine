// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#ifndef SPACE_INVADERS_SPACE_PLAYER_H
#define SPACE_INVADERS_SPACE_PLAYER_H

#include "scripting/behaviour.h"

class SpacePlayer : public Mercury::Behaviour {
 public:
  void Reflect(Mercury::Reflector& r) override {
    r.Field("speed", speed).Tooltip("World units per second");
  }

  void OnTick(double dt) override;

  float speed = 90.0f;
};

#endif  // SPACE_INVADERS_SPACE_PLAYER_H
