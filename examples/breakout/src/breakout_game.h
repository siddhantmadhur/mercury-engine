// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#ifndef BREAKOUT_BREAKOUT_GAME_H
#define BREAKOUT_BREAKOUT_GAME_H

#include "scripting/behaviour.h"

class BreakoutGame : public Mercury::Behaviour {
 public:
  void ReflectData(Mercury::Reflector& r) override {
    r.Field("bricksLeft", bricks_);
    r.Field("ballsLost", lost_);
  }

  void ReflectMethods(Mercury::MethodReflector& m) override {
    m.Method("BrickDestroyed", [this] { BrickDestroyed(); });
    m.Method("BallLost", [this] { BallLost(); });
  }

  void OnStart() override;
  void OnTick(double dt) override;
  void BrickDestroyed();
  void BallLost();

 private:
  int bricks_ = 0;
  int lost_ = 0;
  bool announced_win_ = false;
};

#endif  // BREAKOUT_BREAKOUT_GAME_H
