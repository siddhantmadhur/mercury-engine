// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#ifndef MONKEY_BALL_PLAYER_BALL_H
#define MONKEY_BALL_PLAYER_BALL_H

#include "scripting/behaviour.h"

class PlayerBall : public Mercury::Behaviour {
 public:
  void Reflect(Mercury::Reflector& r) override {
    r.Field("rollForce", rollForce)
        .Tooltip("Continuous push force applied when rolling");
    r.Field("jumpImpulse", jumpImpulse)
        .Tooltip("Upward impulse applied when Space is pressed");
    r.Field("maxSpeed", maxSpeed)
        .Tooltip("Maximum horizontal speed before damping is applied");
    r.Field("cameraNode", cameraNode)
        .Tooltip("Camera node for orienting movement direction");
  }

  void OnStart() override;
  void OnTick(double dt) override;
  void OnCollisionEnter(Mercury::GameObject other) override;
  void OnCollisionLeave(Mercury::GameObject other) override;

  bool IsGrounded() const { return grounded_; }
  void ResetPhysics();

  float rollForce = 24.0f;
  float jumpImpulse = 7.5f;
  float maxSpeed = 20.0f;
  Mercury::NodeRef cameraNode{"Camera"};

 private:
  static bool IsGhost(Mercury::GameObject other);

  int contact_count_ = 0;
  bool grounded_ = false;
  float jump_cooldown_ = 0.0f;
};

#endif  // MONKEY_BALL_PLAYER_BALL_H
