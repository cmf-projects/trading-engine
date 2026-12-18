#pragma once

#include "estimator/contract.hpp"
#include "estimator/settings.hpp"

#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <optional>
#include <utility>

namespace te {

// Online option-IV level model. The horizon is measured in calendar seconds.
// Settings must pass ValidateEstimatorSettings before construction.
class IvEstimator {
public:
    explicit IvEstimator(EstimatorModelSettings settings);
    [[nodiscard]] const EstimatorModelSettings& settings() const { return settings_; }
    // Invalid values or non-increasing timestamps are rejected without mutation.
    [[nodiscard]] bool Observe(std::uint64_t now_ns, double iv);
    [[nodiscard]] bool Ready() const;
    [[nodiscard]] std::optional<double> Forecast(int horizon_seconds) const;
    [[nodiscard]] std::optional<estimator::Timestamp> LastObservation() const;
    void Checkpoint(checkpoint::Archive&);
    void Reset();

private:
    EstimatorModelSettings settings_;
    std::deque<std::pair<std::uint64_t, double>> window_;
    double level_ = 0, sum_ = 0;
    double anchor_iv_ = 0, latest_iv_ = 0;
    std::uint64_t last_ = 0;
    std::size_t count_ = 0;
};

namespace estimator {

// One instance per option and slot. The settings must be validated for target "iv".
[[nodiscard]] std::unique_ptr<IEstimator<IvObservation, IvPrediction>>
MakeIvEstimator(EstimatorModelSettings settings, std::function<Timestamp()> clock);

}  // namespace estimator

}  // namespace te
