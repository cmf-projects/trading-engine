#pragma once

#include <chrono>
#include <compare>
#include <concepts>
#include <cstdint>
#include <expected>
#include <optional>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace te::checkpoint { class Archive; }

namespace te::estimator {

using Duration = std::chrono::nanoseconds;

struct Timestamp {
    std::uint64_t ns;  // Engine clock, same epoch as the feed.
    auto operator<=>(const Timestamp&) const = default;
    void Checkpoint(checkpoint::Archive&);
};

struct IvPrediction {
    double iv;  // Annualized volatility as a fraction at target.
};

struct RvPrediction {
    double variance;  // Sum of squared log returns over (origin, target].
};

struct IvObservation {
    using Prediction = IvPrediction;
    Timestamp time;
    std::optional<double> iv_mid;
    std::optional<Timestamp> option_quote, underlying_quote;
};

struct RvObservation {
    using Prediction = RvPrediction;
    Timestamp time;
    std::optional<double> log_return;
    std::optional<Timestamp> future_quote;
    std::optional<double> spread{};  // Ask minus bid in futures price units.
};

// Observation time is always required.
struct FeatureRequirements {
    bool iv_mid = false;
    bool log_return = false;
    bool spread = false;
};

enum class GapReason { MissingData, StaleQuote, SessionBreak, Overnight, Weekend, TradingHalt };
enum class GapPolicy { Reset, Hold, Decay, ModelSpecific };

struct GapEvent {
    GapReason reason;
    Timestamp from, to;
};

enum class ForecastError {
    Warmup, MissingData, Stale, UnsupportedHorizon, UnsupportedOrigin, NumericalError,
    OutsideTrainingScope, PreTrainingCutoff, MissingCoefficients
};

template<class Prediction>
struct ForecastResult {
    Timestamp now;
    std::optional<Timestamp> last_observation, origin, target;
    // Success always carries a value, including exact zero. Errors never do.
    std::expected<Prediction, ForecastError> prediction = std::unexpected(ForecastError::Warmup);
    // The parent carries the only aggregate prediction. Keep diagnostics from the same call.
    std::vector<std::pair<std::string, ForecastResult<Prediction>>> members{};
};

template<class Observation, class Prediction>
concept EstimatorPair = std::same_as<typename Observation::Prediction, Prediction>;

// The engine owns the instance. Consumers receive a const IEstimator&.
template<class Observation, class Prediction>
    requires EstimatorPair<Observation, Prediction>
class IEstimator {
public:
    virtual ~IEstimator() = default;
    [[nodiscard]] virtual FeatureRequirements Requirements() const = 0;
    [[nodiscard]] virtual bool Observe(const Observation&) = 0;  // false leaves state unchanged
    virtual void OnGap(const GapEvent&) = 0;
    virtual void Reset() = 0;  // Clear history, retaining configuration and learned parameters.
    virtual void Checkpoint(checkpoint::Archive&) {
        throw std::runtime_error("estimator does not support checkpoints");
    }
    [[nodiscard]] virtual bool Ready() const = 0;
    [[nodiscard]] virtual ForecastResult<Prediction> Forecast(Duration horizon) const = 0;
    [[nodiscard]] virtual ForecastResult<Prediction> ForecastAt(Timestamp now, Duration horizon) const = 0;
};

}  // namespace te::estimator
