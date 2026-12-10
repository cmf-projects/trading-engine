#pragma once

#include "estimator/settings.hpp"

#include <cstdint>
#include <deque>
#include <optional>
#include <utility>

namespace te {

// Online option-IV level model. These first adapters use a flat forecast:
// the estimated level is the forecast at every requested future horizon.
// Settings must pass ValidateEstimatorSettings before construction.
class IvEstimator {
public:
    explicit IvEstimator(EstimatorModelSettings settings);
    [[nodiscard]] const EstimatorModelSettings& settings() const { return settings_; }
    // Invalid values or non-increasing timestamps are rejected without mutation.
    [[nodiscard]] bool Observe(std::uint64_t now_ns, double iv);
    [[nodiscard]] std::optional<double> Forecast() const;
    void Reset();

private:
    EstimatorModelSettings settings_;
    std::deque<std::pair<std::uint64_t, double>> window_;
    double level_ = 0, sum_ = 0;
    std::uint64_t last_ = 0;
    std::size_t count_ = 0;
};

}  // namespace te
