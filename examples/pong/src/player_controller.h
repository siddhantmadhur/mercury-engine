// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#ifndef PONG_PLAYER_CONTROLLER_H
#define PONG_PLAYER_CONTROLLER_H

#include "scripting/behaviour.h"

class Paddle;

// Moves the Paddle on the same node with the keyboard.
class PlayerController : public Mercury::Behaviour {
 public:
  void Reflect(Mercury::Reflector& r) override {
    r.Field("speed", speed).Tooltip("World units per second");
    r.Field("upKey", upKey).Tooltip("Key name, e.g. W or Up");
    r.Field("downKey", downKey);
  }

  void OnStart() override;
  void OnTick(double dt) override;

  float speed = 70.0f;
  std::string upKey = "W";
  std::string downKey = "S";

 private:
  Paddle* paddle_ = nullptr;
  Mercury::Key up_ = GLFW_KEY_UNKNOWN;
  Mercury::Key down_ = GLFW_KEY_UNKNOWN;
};

#endif  // PONG_PLAYER_CONTROLLER_H
