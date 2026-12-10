// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#ifndef ROLL_A_BALL_CAMERA_FOLLOW_H
#define ROLL_A_BALL_CAMERA_FOLLOW_H

#include "scripting/behaviour.h"

// Keeps the camera at the offset it starts with from the target.
class CameraFollow : public Mercury::Behaviour {
 public:
  void Reflect(Mercury::Reflector& r) override { r.Field("target", target); }

  void OnStart() override;
  void OnTick(double dt) override;

  Mercury::NodeRef target;

 private:
  Mercury::GameObject target_object_;
  glm::vec3 offset_ = glm::vec3(0.0f);
};

#endif  // ROLL_A_BALL_CAMERA_FOLLOW_H
