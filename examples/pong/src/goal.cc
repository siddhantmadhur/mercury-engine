// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#include "goal.h"

#include "ball.h"
#include "pong_game.h"

MERCURY_SCRIPT(Goal);

void Goal::OnCollisionEnter(Mercury::GameObject other) {
  if (!other.GetBehaviour<Ball>()) return;
  if (auto target = Get(game)) {
    if (auto* pong = target.GetBehaviour<PongGame>()) {
      pong->Score(scorer);
    }
  }
}
