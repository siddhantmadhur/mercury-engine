// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#include "rotating_hazard.h"

MERCURY_SCRIPT(RotatingHazard);

void RotatingHazard::OnTick(double dt) {
  auto& transform = GetTransform();
  const glm::vec3 rot =
      transform.GetRotate() + degreesPerSecond * static_cast<float>(dt);
  transform.SetRotate({Mercury::Mathf::Repeat(rot.x, 360.0f),
                       Mercury::Mathf::Repeat(rot.y, 360.0f),
                       Mercury::Mathf::Repeat(rot.z, 360.0f)});
}
