// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#ifndef MONKEY_BALL_GOAL_TRIGGER_H
#define MONKEY_BALL_GOAL_TRIGGER_H

#include "scripting/behaviour.h"

class GoalTrigger : public Mercury::Behaviour {
 public:
  void Reflect(Mercury::Reflector& r) override {
    r.Field("gameManager", gameManager).Tooltip("Node with GameManager script");
  }

  void OnTriggerEnter(Mercury::GameObject other) override;

  Mercury::NodeRef gameManager{"GameManager"};

 private:
  bool triggered_ = false;
};

#endif  // MONKEY_BALL_GOAL_TRIGGER_H
