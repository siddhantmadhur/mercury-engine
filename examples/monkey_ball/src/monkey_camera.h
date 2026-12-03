// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#ifndef MONKEY_BALL_MONKEY_CAMERA_H
#define MONKEY_BALL_MONKEY_CAMERA_H

#include "scripting/behaviour.h"

// Smooth third-person chase camera for Monkey Ball with manual orbit control.
class MonkeyCamera : public Mercury::Behaviour {
 public:
  void Reflect(Mercury::Reflector& r) override {
    r.Field("target", target).Tooltip("Node to follow (typically Player)");
    r.Field("distance", distance).Tooltip("Distance behind the ball");
    r.Field("height", height).Tooltip("Height above the ball");
    r.Field("pitch", pitch).Tooltip("Downwards look angle in degrees");
    r.Field("yaw", yaw).Tooltip("Horizontal orbit angle in degrees");
    r.Field("turnSpeed", turnSpeed)
        .Tooltip("Rotation speed in degrees/sec when Q/E are held");
    r.Field("smoothSpeed", smoothSpeed).Tooltip("Follow interpolation rate");
  }

  void OnStart() override;
  void OnTick(double dt) override;

  Mercury::NodeRef target{"Player"};
  float distance = 7.0f;
  float height = 3.5f;
  float pitch = -22.0f;
  float yaw = 0.0f;
  float turnSpeed = 90.0f;
  float smoothSpeed = 10.0f;

 private:
  glm::vec3 Offset() const;
  Mercury::GameObject target_object_;
};

#endif  // MONKEY_BALL_MONKEY_CAMERA_H
