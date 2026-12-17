#include "estimator/model.hpp"
#include "estimator/adapter.hpp"

#include <algorithm>
#include <cmath>
#include <limits>
#include <stdexcept>
#include <utility>

namespace te {
namespace {
constexpr std::uint64_t kSecond = 1'000'000'000;
}

IvEstimator::IvEstimator(EstimatorModelSettings settings) : settings_(std::move(settings)) {}

void IvEstimator::Reset() {
    window_.clear();
    level_ = sum_ = anchor_iv_ = latest_iv_ = 0;
    last_ = 0;
    count_ = 0;
}

bool IvEstimator::Observe(std::uint64_t now_ns, double value) {
    if (!std::isfinite(value) || value < 0 || (count_ && now_ns <= last_)) return false;
    if (settings_.kind == "rolling") {
        const auto width = static_cast<std::uint64_t>(settings_.window_seconds) * kSecond;
        while (!window_.empty() && now_ns - window_.front().first >= width) {
            sum_ -= window_.front().second;
            window_.pop_front();
        }
        window_.emplace_back(now_ns, value);
        sum_ += value;
        count_ = window_.size();
        level_ = std::max(0.0, sum_ / static_cast<double>(count_));
    } else {
        const bool mean_reversion = settings_.kind == "mean_reversion";
        if (mean_reversion) {
            anchor_iv_ = level_;
            latest_iv_ = value;
        }
        if ((settings_.kind == "ewma" || mean_reversion) && count_) {
            const double elapsed = static_cast<double>(now_ns - last_) / kSecond;
            const double decay = std::exp2(-elapsed / settings_.half_life_seconds);
            level_ = decay * level_ + (1 - decay) * value;
        } else {
            level_ = value;
        }
        ++count_;
    }
    last_ = now_ns;
    return true;
}

bool IvEstimator::Ready() const {
    // Mean reversion needs the current IV in addition to the observations used by its anchor.
    return count_ >= static_cast<std::size_t>(settings_.min_observations) + (settings_.kind == "mean_reversion");
}

std::optional<double> IvEstimator::Forecast(int horizon_seconds) const {
    if (horizon_seconds <= 0 || !Ready()) return {};
    if (settings_.kind != "mean_reversion") return level_;
    const double decay = std::exp2(-static_cast<double>(horizon_seconds) /
                                   settings_.reversion_half_life_seconds);
    return std::lerp(anchor_iv_, latest_iv_, decay);
}

namespace estimator {
namespace {

class IvModel {
public:
    using Observation = IvObservation;

    explicit IvModel(EstimatorModelSettings settings) : model_(std::move(settings)) {}
    FeatureRequirements Requirements() const { return {.iv_mid = true}; }
    bool Observe(const Observation& obs) {
        if (!obs.iv_mid || obs.option_quote > obs.time || obs.underlying_quote > obs.time) return false;
        if (!model_.Observe(obs.time.ns, *obs.iv_mid)) return false;
        last_ = obs.time;
        return true;
    }
    void OnGap(const GapEvent&) { Reset(); }
    void Reset() {
        model_.Reset();
        last_.reset();
    }
    bool Ready() const { return model_.Ready(); }
    std::optional<Timestamp> LastObservation() const { return last_; }

    std::expected<IvPrediction, ForecastError> Forecast(const ForecastRequest& request) const {
        if (request.origin != last_) return std::unexpected(ForecastError::UnsupportedOrigin);
        constexpr auto second = std::chrono::seconds{1};
        const auto seconds = request.horizon / second;
        if (request.horizon % second != Duration::zero() || seconds > std::numeric_limits<int>::max())
            return std::unexpected(ForecastError::UnsupportedHorizon);
        const auto iv = model_.Forecast(static_cast<int>(seconds));
        if (!iv) return std::unexpected(ForecastError::Warmup);
        if (!std::isfinite(*iv)) return std::unexpected(ForecastError::NumericalError);
        return IvPrediction{*iv};
    }

private:
    IvEstimator model_;
    std::optional<Timestamp> last_;
};

}  // namespace

std::unique_ptr<IEstimator<IvObservation, IvPrediction>>
MakeIvEstimator(EstimatorModelSettings settings, std::function<Timestamp()> clock) {
    if (settings.kind != "persistence" && settings.kind != "rolling" &&
        settings.kind != "ewma" && settings.kind != "mean_reversion")
        throw std::invalid_argument("unknown IV model kind: " + settings.kind);
    if (!clock) throw std::invalid_argument("IV estimator requires a clock");
    using Adapter = EstimatorAdapter<IvModel, std::function<Timestamp()>>;
    return std::make_unique<Adapter>(IvModel(std::move(settings)), std::move(clock));
}

}  // namespace estimator

}  // namespace te
