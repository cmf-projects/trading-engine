#include "estimator/model.hpp"

#include <algorithm>
#include <cmath>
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

std::optional<double> IvEstimator::Forecast(int horizon_seconds) const {
    const bool mean_reversion = settings_.kind == "mean_reversion";
    // Mean reversion needs the current IV in addition to the observations used by its anchor.
    const auto minimum = static_cast<std::size_t>(settings_.min_observations) + mean_reversion;
    if (horizon_seconds <= 0 || count_ < minimum) return {};
    if (!mean_reversion) return level_;
    const double decay = std::exp2(-static_cast<double>(horizon_seconds) /
                                   settings_.reversion_half_life_seconds);
    return std::lerp(anchor_iv_, latest_iv_, decay);
}

}  // namespace te
