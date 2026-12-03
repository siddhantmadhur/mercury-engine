// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#ifndef SPACE_INVADERS_SPACE_PELLET_H
#define SPACE_INVADERS_SPACE_PELLET_H

#include "scripting/behaviour.h"

class SpacePellet : public Mercury::Behaviour {
 public:
  void OnCollisionEnter(Mercury::GameObject other) override;
};

#endif  // SPACE_INVADERS_SPACE_PELLET_H
