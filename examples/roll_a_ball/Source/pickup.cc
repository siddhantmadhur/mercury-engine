// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#include "pickup.h"

#include "game_manager.h"
#include "player_controller.h"

MERCURY_SCRIPT(Pickup);

void Pickup::OnTriggerEnter(Mercury::GameObject other) {
  if (collected_ || !other.GetBehaviour<PlayerController>()) return;
  collected_ = true;
  if (auto manager_obj = Get(game)) {
    if (auto* manager = manager_obj.GetBehaviour<GameManager>()) {
      manager->Collect(points);
    }
  }
  Destroy(GetGameObject());
}
