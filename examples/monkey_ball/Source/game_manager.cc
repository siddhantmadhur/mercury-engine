// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#include "game_manager.h"

#include <algorithm>
#include <format>

#include "banana_pickup.h"
#include "player_ball.h"
#include "ui/controls.h"

MERCURY_SCRIPT(GameManager);

using namespace Mercury::UI;

void GameManager::ReflectData(Mercury::Reflector& r) {
  r.Field("score", score_);
  r.Field("falls", falls_);
  r.Field("timeRemaining", time_remaining_);
  r.Field("timeLimit", timeLimit);
  r.Property("timeText", [this] {
    return Mercury::mtext::Variant(std::format("{:.2f} s", time_remaining_));
  });
  r.Property("bananasText", [this] {
    return Mercury::mtext::Variant(
        std::format("{} / {}", bananas_collected_, total_bananas_));
  });
}

void GameManager::SetupHud() {
  auto* document = GetDocument();
  hud_ = document ? document->rootVisualElement() : nullptr;
  if (!hud_) return;
  hud_->SetDataSource(AsDataSource());

  if (auto* btn = hud_->Q<Button>("resume"))
    btn->clicked += [this] { SetPaused(false); };
  if (auto* btn = hud_->Q<Button>("restart")) {
    btn->clicked += [this] {
      SetPaused(false);
      RestartStage();
    };
  }
  if (auto* btn = hud_->Q<Button>("play-again"))
    btn->clicked += [this] { RestartStage(); };
  if (auto* btn = hud_->Q<Button>("quit")) btn->clicked += [this] { Quit(); };
  if (auto* btn = hud_->Q<Button>("goal-quit"))
    btn->clicked += [this] { Quit(); };
  if (auto* hints = hud_->Q<Toggle>("show-hints")) {
    hints->RegisterValueChangedCallback<bool>([this](ChangeEvent<bool>& e) {
      if (auto* hint = hud_->Q<Label>({}, "hint")) {
        hint->EnableInClassList("hint--hidden", !e.newValue);
      }
    });
  }
}

void GameManager::SetPaused(bool paused) {
  paused_ = paused;
  if (!hud_) return;
  if (auto* pause = hud_->Q("pause")) {
    pause->EnableInClassList("hidden", !paused);
  }
  if (paused) {
    if (auto* resume = hud_->Q<Button>("resume")) resume->Focus();
  } else if (hud_->panel()) {
    if (auto* focused = hud_->panel()->focusedElement()) focused->Blur();
  }
}

void GameManager::PutPlayerBack() {
  if (auto p = Get(player)) {
    p.GetTransform()->SetPosition(start_position_);
    if (auto* ball = p.GetBehaviour<PlayerBall>()) ball->ResetPhysics();
  }
}

void GameManager::OnStart() {
  score_ = 0;
  bananas_collected_ = 0;
  total_bananas_ =
      static_cast<int>(GetScene().FindObjectsOfType<BananaPickup>().size());
  falls_ = 0;
  elapsed_ = 0.0f;
  time_remaining_ = timeLimit;
  state_ = StageState::kPlaying;

  if (auto p = Get(player)) {
    start_position_ = p.GetTransform()->GetPosition();
  }
  SetupHud();
}

void GameManager::CollectBanana(int points) {
  bananas_collected_++;
  score_ += points;
  time_remaining_ = std::min(timeLimit + 30.0f, time_remaining_ + 3.0f);
}

void GameManager::OnGoalReached() {
  if (state_ == StageState::kPlaying) {
    state_ = StageState::kGoal;
    score_ += static_cast<int>(time_remaining_ * 50.0f);
  }
}

void GameManager::RestartStage() {
  state_ = StageState::kPlaying;
  time_remaining_ = timeLimit;
  elapsed_ = 0.0f;
  score_ = 0;
  bananas_collected_ = 0;
  PutPlayerBack();
}

void GameManager::OnTick(double dt) {
  if (IsKeyJustPressed(GLFW_KEY_ESCAPE)) SetPaused(!paused_);
  if (paused_) return;
  if (IsKeyJustPressed(GLFW_KEY_R)) RestartStage();

  if (state_ == StageState::kPlaying) {
    elapsed_ += static_cast<float>(dt);
    time_remaining_ = std::max(0.0f, time_remaining_ - static_cast<float>(dt));

    if (auto p = Get(player);
        p && p.GetTransform()->GetPosition().y < fallLimit) {
      falls_++;
      message_timer_ = 1.5f;
      state_ = StageState::kFallOut;
      PutPlayerBack();
    }
  } else if (state_ == StageState::kFallOut) {
    message_timer_ -= static_cast<float>(dt);
    if (message_timer_ <= 0.0f) state_ = StageState::kPlaying;
  }
}

void GameManager::OnFrame(double /*dt*/) {
  if (!hud_) return;
  if (auto* time_el = hud_->Q("time")) {
    time_el->EnableInClassList("stat__value--low", time_remaining_ < 10.0f);
  }
  if (auto* fall_out = hud_->Q("fall-out")) {
    fall_out->EnableInClassList("banner--hidden",
                                state_ != StageState::kFallOut);
  }
  if (auto* goal = hud_->Q("goal")) {
    const bool cleared = state_ == StageState::kGoal;
    if (cleared && goal->ClassListContains("banner--hidden")) {
      if (auto* summary = hud_->Q<Label>("goal-summary")) {
        summary->SetText(
            std::format("Time <b>{:.2f}s</b>   Bananas <color=#FFE433><b>{} / "
                        "{}</b></color>\n"
                        "Score <b>{}</b>   Falls <b>{}</b>",
                        time_remaining_, bananas_collected_, total_bananas_,
                        score_, falls_));
      }
    }
    goal->EnableInClassList("banner--hidden", !cleared);
  }
}
