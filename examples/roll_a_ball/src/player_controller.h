// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#ifndef ROLL_A_BALL_PLAYER_CONTROLLER_H
#define ROLL_A_BALL_PLAYER_CONTROLLER_H

#include <optional>

#include "generated/game_input.h"
#include "scripting/behaviour.h"

class PlayerController : public Mercury::Behaviour {
 public:
  void Reflect(Mercury::Reflector& r) override {
    r.Field("force", force).Tooltip("Push in newtons at full Move input");
    r.Field("jumpImpulse", jumpImpulse)
        .Tooltip("Upward push when Jump is pressed on the ground");
  }

  void OnStart() override;
  void OnFrame(double dt) override;
  void OnTick(double dt) override;

  float force = 12.0f;
  float jumpImpulse = 5.0f;

 private:
  std::optional<GameInput> input_;
  bool jump_requested_ = false;
};

#endif  // ROLL_A_BALL_PLAYER_CONTROLLER_H
