// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#include "player_ball.h"

#include <algorithm>
#include <cmath>

#include "banana_pickup.h"
#include "game_manager.h"
#include "goal_trigger.h"

MERCURY_SCRIPT(PlayerBall);

void PlayerBall::OnStart() {
  contact_count_ = 0;
  grounded_ = true;
  jump_cooldown_ = 0.0f;
}

void PlayerBall::ResetPhysics() {
  contact_count_ = 0;
  grounded_ = true;
  jump_cooldown_ = 0.0f;
  GetTransform().SetVelocity(glm::vec3(0.0f));
  Physics().SetAngularVelocity(GetEntity(), glm::vec3(0.0f));
}

void PlayerBall::OnTick(double dt) {
  if (auto mgr_obj = Find("GameManager")) {
    if (auto* manager = mgr_obj.GetBehaviour<GameManager>();
        manager && manager->IsPaused()) {
      return;
    }
  }

  jump_cooldown_ = std::max(0.0f, jump_cooldown_ - static_cast<float>(dt));
  const auto& transform = GetTransform();
  const glm::vec3 vel = transform.GetVelocity();
  const glm::vec3 pos = transform.GetPosition();

  grounded_ = contact_count_ > 0 || std::abs(vel.y) < 0.2f;

  glm::vec3 forward(0.0f, 0.0f, -1.0f);
  if (auto cam = Get(cameraNode)) {
    glm::vec3 to_ball = pos - cam.GetTransform()->GetPosition();
    to_ball.y = 0.0f;
    if (glm::length(to_ball) > 1e-3f) forward = glm::normalize(to_ball);
  }
  const glm::vec3 right(-forward.z, 0.0f, forward.x);

  glm::vec3 input_dir(0.0f);
  if (IsKeyPressed(GLFW_KEY_W) || IsKeyPressed(GLFW_KEY_UP))
    input_dir += forward;
  if (IsKeyPressed(GLFW_KEY_S) || IsKeyPressed(GLFW_KEY_DOWN))
    input_dir -= forward;
  if (IsKeyPressed(GLFW_KEY_A) || IsKeyPressed(GLFW_KEY_LEFT))
    input_dir -= right;
  if (IsKeyPressed(GLFW_KEY_D) || IsKeyPressed(GLFW_KEY_RIGHT))
    input_dir += right;

  if (glm::length(input_dir) > 1e-3f) {
    input_dir = glm::normalize(input_dir);
    Physics().AddForce(GetEntity(), input_dir * rollForce);
    const glm::vec2 horizontal_vel(vel.x, vel.z);
    const glm::vec2 horizontal_input(input_dir.x, input_dir.z);
    if (glm::dot(horizontal_vel, horizontal_input) < 0.0f) {
      Physics().AddForce(GetEntity(), input_dir * (rollForce * 0.7f));
    }
  }

  const float horizontal_speed = std::sqrt(vel.x * vel.x + vel.z * vel.z);
  if (horizontal_speed > maxSpeed) {
    const float excess = horizontal_speed - maxSpeed;
    const glm::vec3 brake((-vel.x / horizontal_speed) * excess * 5.0f, 0.0f,
                          (-vel.z / horizontal_speed) * excess * 5.0f);
    Physics().AddForce(GetEntity(), brake);
  }

  if (IsKeyJustPressed(GLFW_KEY_SPACE) && grounded_ && jump_cooldown_ <= 0.0f) {
    Physics().AddImpulse(GetEntity(), glm::vec3(0.0f, jumpImpulse, 0.0f));
    grounded_ = false;
    jump_cooldown_ = 0.25f;
  }
}

bool PlayerBall::IsGhost(Mercury::GameObject other) {
  return other.GetBehaviour<BananaPickup>() != nullptr ||
         other.GetBehaviour<GoalTrigger>() != nullptr;
}

void PlayerBall::OnCollisionEnter(Mercury::GameObject other) {
  if (IsGhost(other)) return;
  contact_count_++;
}

void PlayerBall::OnCollisionLeave(Mercury::GameObject other) {
  if (IsGhost(other)) return;
  contact_count_ = contact_count_ > 0 ? contact_count_ - 1 : 0;
}
