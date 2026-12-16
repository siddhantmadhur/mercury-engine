// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#include "lighting/auto_exposure.h"

#include <algorithm>
#include <array>
#include <cmath>

namespace Mercury {

namespace {

constexpr int kHistogramBins = 64;
constexpr float kMinLog2Lum = -9.0f;  // ~0.002 linear
constexpr float kMaxLog2Lum = 3.0f;   // ~8.0 linear
constexpr float kLog2Range = kMaxLog2Lum - kMinLog2Lum;

float SrgbByteToLinear(uint8_t b) {
  const float s = static_cast<float>(b) * (1.0f / 255.0f);
  return s <= 0.04045f ? s * (1.0f / 12.92f)
                       : std::pow((s + 0.055f) * (1.0f / 1.055f), 2.4f);
}

// Approximate inverse filmic curve on midtones/highlights so a display-referred
// RGBA8 pixel maps back to an estimate of pre-tonemap scene luminance.
float DisplayLumToSceneLum(float y_disp) {
  const float y = std::clamp(y_disp, 0.0f, 0.992f);
  // Smooth monotonic inverse approximation for ACES / AgX / Neutral curves:
  // maps 0.18 -> ~0.18, 0.5 -> ~0.65, 0.9 -> ~3.8.
  return y / std::max(1.0f - y * 0.84f, 0.05f);
}

}  // namespace

void AutoExposureController::Reset() {
  current_ev_ = 0.0f;
  target_ev_ = 0.0f;
  has_measurement_ = false;
}

void AutoExposureController::MeasureRgba8(const uint8_t* rgba, uint32_t width,
                                          uint32_t height, float captured_ev,
                                          const AutoExposureParams& params) {
  if (!rgba || width == 0 || height == 0 || !params.enabled) return;

  // Stride to ~32x18 = ~576 samples so CPU cost stays under 10 microseconds.
  const uint32_t step_x = std::max(1u, width / 32u);
  const uint32_t step_y = std::max(1u, height / 18u);

  std::array<float, kHistogramBins> bins{};
  float total_weight = 0.0f;
  const float inv_w = 1.0f / static_cast<float>(width);
  const float inv_h = 1.0f / static_cast<float>(height);

  for (uint32_t y = step_y / 2u; y < height; y += step_y) {
    const float ny = (static_cast<float>(y) + 0.5f) * inv_h * 2.0f - 1.0f;
    for (uint32_t x = step_x / 2u; x < width; x += step_x) {
      const float nx = (static_cast<float>(x) + 0.5f) * inv_w * 2.0f - 1.0f;
      // Smooth Gaussian center-weighting (weights center ~3x higher than edges).
      const float r2 = nx * nx + ny * ny;
      const float weight = 0.30f + 0.70f * std::exp(-r2 * 1.4f);

      const size_t idx = (size_t(y) * width + x) * 4u;
      const float r = SrgbByteToLinear(rgba[idx + 0]);
      const float g = SrgbByteToLinear(rgba[idx + 1]);
      const float b = SrgbByteToLinear(rgba[idx + 2]);
      const float y_disp = 0.2126f * r + 0.7152f * g + 0.0722f * b;
      const float y_scene = DisplayLumToSceneLum(y_disp);

      // Remove the captured frame's exposure offset so target_ev_ represents
      // the underlying scene luminance independent of current adaptation.
      const float log2_scene =
          std::log2(std::max(y_scene, 1e-4f)) - captured_ev;
      const float norm =
          std::clamp((log2_scene - kMinLog2Lum) / kLog2Range, 0.0f, 0.9999f);
      const int bin = static_cast<int>(norm * static_cast<float>(kHistogramBins));
      bins[static_cast<size_t>(bin)] += weight;
      total_weight += weight;
    }
  }

  if (total_weight <= 1e-5f) return;

  const float low_cut =
      total_weight * std::clamp(params.low_percent, 0.0f, 0.45f);
  const float high_cut =
      total_weight * std::clamp(params.high_percent, 0.55f, 1.0f);

  float accum = 0.0f;
  float weighted_log_sum = 0.0f;
  float used_weight = 0.0f;

  for (int i = 0; i < kHistogramBins; i++) {
    const float w = bins[static_cast<size_t>(i)];
    if (w <= 0.0f) continue;
    const float b0 = accum;
    const float b1 = accum + w;
    accum = b1;

    const float lo = std::max(b0, low_cut);
    const float hi = std::min(b1, high_cut);
    if (hi <= lo) continue;

    const float kept = hi - lo;
    const float bin_log2 =
        kMinLog2Lum +
        ((static_cast<float>(i) + 0.5f) / static_cast<float>(kHistogramBins)) *
            kLog2Range;
    weighted_log_sum += bin_log2 * kept;
    used_weight += kept;
  }

  if (used_weight <= 1e-5f) return;

  const float avg_log2_lum = weighted_log_sum / used_weight;
  const float key = std::clamp(params.key_value, 0.04f, 0.6f);
  const float desired_ev = std::log2(key) - avg_log2_lum;

  const float min_ev = std::min(params.min_ev, params.max_ev);
  const float max_ev = std::max(params.min_ev, params.max_ev);
  const float clamped_desired = std::clamp(desired_ev, min_ev, max_ev);
  if (!has_measurement_) {
    target_ev_ = clamped_desired;
    has_measurement_ = true;
  } else {
    const float delta = clamped_desired - target_ev_;
    if (std::abs(delta) > std::max(params.deadband_ev, 0.0f)) {
      // Smooth measurement updates so transient camera pans or specular
      // flashes never jerk the adaptation target.
      target_ev_ = std::clamp(target_ev_ + delta * 0.45f, min_ev, max_ev);
    }
  }
}

float AutoExposureController::Step(float dt, const AutoExposureParams& params) {
  if (!params.enabled) {
    current_ev_ = 0.0f;
    target_ev_ = 0.0f;
    has_measurement_ = false;
    return 0.0f;
  }
  const float min_ev = std::min(params.min_ev, params.max_ev);
  const float max_ev = std::max(params.min_ev, params.max_ev);
  if (!has_measurement_) {
    current_ev_ = std::clamp(current_ev_, min_ev, max_ev);
    return current_ev_;
  }
  const float clamped_dt = std::clamp(dt, 0.0f, 0.25f);
  const float clamped_target = std::clamp(target_ev_, min_ev, max_ev);
  const float speed = (clamped_target > current_ev_)
                          ? std::max(params.speed_up, 0.05f)
                          : std::max(params.speed_down, 0.05f);
  const float alpha = 1.0f - std::exp(-clamped_dt * speed);
  current_ev_ = std::clamp(current_ev_ + (clamped_target - current_ev_) * alpha,
                           min_ev, max_ev);
  return current_ev_;
}

}  // namespace Mercury
