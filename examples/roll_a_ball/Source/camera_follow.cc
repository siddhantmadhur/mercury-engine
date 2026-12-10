// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#include "camera_follow.h"

MERCURY_SCRIPT(CameraFollow);

void CameraFollow::OnStart() {
  target_object_ = Get(target);
  if (target_object_) {
    offset_ = GetTransform().GetPosition() -
              target_object_.GetTransform()->GetPosition();
  }
}

void CameraFollow::OnTick(double /*dt*/) {
  if (!target_object_) return;
  GetTransform().SetPosition(target_object_.GetTransform()->GetPosition() +
                             offset_);
}
