// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#include "goal_trigger.h"

#include "game_manager.h"
#include "player_ball.h"

MERCURY_SCRIPT(GoalTrigger);

void GoalTrigger::OnTriggerEnter(Mercury::GameObject other) {
  if (triggered_ || !other.GetBehaviour<PlayerBall>()) return;
  triggered_ = true;
  if (auto mgr_obj = Get(gameManager)) {
    if (auto* manager = mgr_obj.GetBehaviour<GameManager>()) {
      manager->OnGoalReached();
      return;
    }
  }
  auto managers = GetScene().FindObjectsOfType<GameManager>();
  if (!managers.empty()) managers.front()->OnGoalReached();
}
