// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#ifndef MONKEY_BALL_GAME_MANAGER_H
#define MONKEY_BALL_GAME_MANAGER_H

#include "scripting/behaviour.h"

namespace Mercury::UI {
class VisualElement;
}

class GameManager : public Mercury::Behaviour {
 public:
  enum class StageState { kPlaying, kGoal, kFallOut };

  void Reflect(Mercury::Reflector& r) override {
    r.Field("player", player).Tooltip("Player ball node");
    r.Field("fallLimit", fallLimit)
        .Tooltip("Y height below which player falls out");
    r.Field("timeLimit", timeLimit)
        .Tooltip("Stage countdown time limit in seconds");
  }

  void ReflectData(Mercury::Reflector& r) override;

  void ReflectMethods(Mercury::MethodReflector& m) override {
    m.Method("CollectBanana", [this](int points) { CollectBanana(points); });
    m.Method("OnGoalReached", [this] { OnGoalReached(); });
  }

  void OnStart() override;
  void OnTick(double dt) override;
  void OnFrame(double dt) override;

  bool IsPaused() const { return paused_; }
  void CollectBanana(int points);
  void OnGoalReached();
  void RestartStage();

  Mercury::NodeRef player{"Player"};
  float fallLimit = -12.0f;
  float timeLimit = 60.0f;

 private:
  void SetupHud();
  void SetPaused(bool paused);
  void PutPlayerBack();

  int score_ = 0;
  int falls_ = 0;
  float time_remaining_ = 60.0f;
  StageState state_ = StageState::kPlaying;
  int bananas_collected_ = 0;
  int total_bananas_ = 0;
  float elapsed_ = 0.0f;
  float message_timer_ = 0.0f;
  glm::vec3 start_position_{0.0f, 1.2f, 0.0f};
  bool paused_ = false;
  Mercury::UI::VisualElement* hud_ = nullptr;
};

#endif  // MONKEY_BALL_GAME_MANAGER_H
