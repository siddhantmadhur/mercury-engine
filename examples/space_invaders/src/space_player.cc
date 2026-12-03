// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#include "space_player.h"

#include "space_game.h"

MERCURY_SCRIPT(SpacePlayer);

void SpacePlayer::OnTick(double /*dt*/) {
  float direction = 0.0f;
  if (IsKeyPressed(GLFW_KEY_A) || IsKeyPressed(GLFW_KEY_LEFT))
    direction -= 1.0f;
  if (IsKeyPressed(GLFW_KEY_D) || IsKeyPressed(GLFW_KEY_RIGHT))
    direction += 1.0f;

  auto& transform = GetTransform();
  transform.SetVelocity(glm::vec3(direction * speed, 0.0f, 0.0f));

  if (IsKeyJustPressed(GLFW_KEY_SPACE)) {
    auto root = Find("SpaceInvaders");
    if (auto* game = root ? root.GetBehaviour<SpaceGame>() : nullptr) {
      game->SpawnPellet(transform.GetPosition() + glm::vec3(0.0f, 12.0f, 0.0f));
    }
  }
}
