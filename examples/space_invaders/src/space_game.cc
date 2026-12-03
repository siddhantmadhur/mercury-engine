// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#include "space_game.h"

MERCURY_SCRIPT(SpaceGame);

void SpaceGame::OnStart() {
  enemies_ =
      static_cast<int>(GetScene().FindGameObjectsWithTag("Enemy").size());
  pellets_ = GetScene().FindGameObjectsWithTag("Pellet");
  for (Mercury::GameObject& pellet : pellets_) pellet.SetActive(false);
}

void SpaceGame::OnTick(double /*dt*/) {
  if (enemies_ == 0 && !announced_win_) {
    announced_win_ = true;
    PDebug::log("You win! Score: {}", score_);
  }
}

void SpaceGame::SpawnPellet(glm::vec3 position) {
  for (Mercury::GameObject& pellet : pellets_) {
    if (pellet.IsActiveSelf()) continue;
    if (auto* transform = pellet.GetTransform()) {
      transform->SetPosition(position);
      transform->SetVelocity(glm::vec3(0.0f, 140.0f, 0.0f));
    }
    pellet.SetActive(true);
    return;
  }
}

void SpaceGame::EnemyKilled() {
  if (enemies_ > 0) enemies_--;
}

void SpaceGame::AddScore(int points) { score_ += points; }
