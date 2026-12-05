#pragma once

// Local-level Kalman filter on implied volatility, in absolute vol (0.20 is 20%).
// The observation is the mid IV. Measurement variance is (iv_width / 2)^2, where
// iv_width is IV(ask) - IV(bid). A wide book gives a small gain, so the level
// barely moves. A tight book pulls the level toward the mid.
//
// process_var is the variance added at each tick. With variance near
// kVolProcessVar, width 0.10 moves a 0.03 innovation by about 0.0005, and
// width 0.004 moves a 0.012 innovation by about 0.011.
// Start level at the fair volatility. variance starts at 0.

namespace te {

inline constexpr double kVolProcessVar = 4e-5;

struct VolFilter {
    double level = 0;
    double variance = 0;
    double process_var = kVolProcessVar;
};

[[nodiscard]] bool PredictVol(VolFilter& filter, double variance_increment);
[[nodiscard]] bool CorrectVol(VolFilter& filter, double iv_mid, double measurement_variance);

// False when the observation is non-finite or the width is negative.
// The filter is left unchanged in that case.
[[nodiscard]] bool UpdateVol(VolFilter& filter, double iv_mid, double iv_width);

}  // namespace te
