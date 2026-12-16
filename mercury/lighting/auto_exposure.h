// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#ifndef MERCURY_LIGHTING_AUTO_EXPOSURE_H
#define MERCURY_LIGHTING_AUTO_EXPOSURE_H

#include <cstdint>

namespace Mercury {

struct AutoExposureParams {
  bool enabled = true;
  float min_ev = -1.5f;     // bright outdoor clamp (stops)
  float max_ev = 1.0f;      // dark interior boost (stops)
  float speed_up = 1.0f;    // adaptation speed brightening into dark (EV/s)
  float speed_down = 1.8f;  // adaptation speed darkening into bright (EV/s)
  float key_value = 0.155f; // target linear middle-gray luminance
  float low_percent = 0.10f;   // discard bottom 10% histogram outliers
  float high_percent = 0.90f;  // discard top 10% specular/sky outliers
  float deadband_ev = 0.06f;   // ignore tiny target jitter within +/- deadband
};

// Center-weighted 64-bin log-luminance histogram eye adaptation controller.
// Operates on post-tonemapped RGBA8 frames (subsampled with zero GPU stall)
// and computes a smooth pre-bloom EV offset to drive Filament's
// Camera::setExposure().
class AutoExposureController {
 public:
  void Reset();

  // Feeds an RGBA8 framebuffer (or centered crop) captured while the camera
  // was using `captured_ev` stops of adaptation offset. Updates the target EV
  // from the center-weighted trimmed log-luminance histogram.
  void MeasureRgba8(const uint8_t* rgba, uint32_t width, uint32_t height,
                    float captured_ev, const AutoExposureParams& params);

  // Advances the smoothed adapted EV by `dt` seconds using asymmetric
  // speed_up / speed_down exponential convergence.
  float Step(float dt, const AutoExposureParams& params);

  float CurrentEv() const { return current_ev_; }
  float TargetEv() const { return target_ev_; }
  bool HasMeasurement() const { return has_measurement_; }

 private:
  float current_ev_ = 0.0f;
  float target_ev_ = 0.0f;
  bool has_measurement_ = false;
};

}  // namespace Mercury

#endif  // MERCURY_LIGHTING_AUTO_EXPOSURE_H
