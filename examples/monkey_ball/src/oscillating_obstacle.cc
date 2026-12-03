// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#include "oscillating_obstacle.h"

#include <cmath>

MERCURY_SCRIPT(OscillatingObstacle);

void OscillatingObstacle::OnStart() { origin_ = GetTransform().GetPosition(); }

void OscillatingObstacle::OnTick(double dt) {
  time_ += static_cast<float>(dt);
  const float offset = std::sin(time_ * speed) * distance;
  GetTransform().SetPosition(origin_ + moveAxis * offset);
}
