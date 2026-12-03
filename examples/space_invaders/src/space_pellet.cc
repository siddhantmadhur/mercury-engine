// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#include "space_pellet.h"

#include "space_game.h"

MERCURY_SCRIPT(SpacePellet);

void SpacePellet::OnCollisionEnter(Mercury::GameObject other) {
  auto root = Find("SpaceInvaders");
  SpaceGame* game = root ? root.GetBehaviour<SpaceGame>() : nullptr;
  if (other.CompareTag("Roof")) {
    GetGameObject().SetActive(false);
  } else if (other.CompareTag("Enemy")) {
    Destroy(other);
    if (game) {
      game->EnemyKilled();
      game->AddScore(10);
    }
    GetGameObject().SetActive(false);
  }
}
