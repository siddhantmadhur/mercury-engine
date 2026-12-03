// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#include "game_manager.h"

#include "pickup.h"

MERCURY_SCRIPT(GameManager);

void GameManager::OnStart() {
  for (Pickup* pickup : GetScene().FindObjectsOfType<Pickup>()) {
    total_ += pickup->points;
  }
  if (auto object = Get(player)) {
    start_position_ = object.GetTransform()->GetPosition();
  }
  if (auto* document = GetDocument();
      document && document->rootVisualElement()) {
    document->rootVisualElement()->SetDataSource(AsDataSource());
  }
}

void GameManager::Collect(int points) {
  score_ += points;
  PDebug::log("Picked up {} of {}", score_, total_);
}

void GameManager::OnTick(double /*dt*/) {
  if (IsKeyPressed(GLFW_KEY_ESCAPE)) Quit();
  auto object = Get(player);
  if (!object) return;
  auto* transform = object.GetTransform();
  if (transform->GetPosition().y < fallLimit) {
    transform->SetPosition(start_position_);
    transform->SetVelocity(glm::vec3(0.0f));
  }
}

void GameManager::OnFrame(double /*dt*/) {
  auto* document = GetDocument();
  if (!document || !document->rootVisualElement()) return;
  if (auto* win = document->rootVisualElement()->Q("win")) {
    win->EnableInClassList("win--hidden", total_ == 0 || score_ < total_);
  }
}
