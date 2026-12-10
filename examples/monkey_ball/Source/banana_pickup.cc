// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#include "banana_pickup.h"

#include "game_manager.h"
#include "player_ball.h"

MERCURY_SCRIPT(BananaPickup);

void BananaPickup::OnTick(double dt) {
  auto& transform = GetTransform();
  transform.SetRotate(
      transform.GetRotate() +
      glm::vec3(0.0f, rotateSpeed * static_cast<float>(dt), 0.0f));
}

void BananaPickup::OnTriggerEnter(Mercury::GameObject other) {
  if (collected_ || !other.GetBehaviour<PlayerBall>()) return;
  collected_ = true;
  GameManager* manager = nullptr;
  if (auto mgr_obj = Get(gameManager)) {
    manager = mgr_obj.GetBehaviour<GameManager>();
  }
  if (!manager) {
    auto managers = GetScene().FindObjectsOfType<GameManager>();
    if (!managers.empty()) manager = managers.front();
  }
  if (manager) manager->CollectBanana(points);
  Destroy(GetGameObject());
}
