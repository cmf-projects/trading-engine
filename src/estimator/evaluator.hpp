#pragma once

#include "estimator/contract.hpp"

#include <functional>
#include <map>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace te {

struct EstimatorObservation;
struct EstimatorModelSettings;
struct RvObservation;

namespace estimator {

using IvView = IEstimator<IvObservation, IvPrediction>;
using RvView = IEstimator<RvObservation, RvPrediction>;

// Read the timestamps of the last accepted update, even if the latest
// snapshot was rejected or the model is holding through a gap.
struct SourceTimes {
    std::optional<Timestamp> observation, option_quote, future_quote;
};
using ReadSourceTimes = std::function<SourceTimes()>;

struct MemberEvaluation {
    std::string id;
    Timestamp now;
    std::optional<Timestamp> last, origin, target;
    std::string_view status;
    std::optional<double> value;
};

// The requested interval is retained for coverage even on rejected requests.
// The model's actual timestamps and value are never replaced by that interval.
struct Evaluation {
    std::uint64_t request, target;
    std::optional<Timestamp> last, origin, model_target;
    std::optional<double> value;
    std::string_view model_status, consumer_status, status;
    std::optional<Duration> compute_time;
    std::vector<MemberEvaluation> members{};

    [[nodiscard]] std::optional<double> Issued() const {
        return status == "ok" ? value : std::nullopt;
    }
    [[nodiscard]] std::string_view ScoreStatus() const {
        return status == "warmup" ? "model_not_ready" : status;
    }
};

struct Fact {
    std::uint64_t observation_id, time, available;
    double value;
    [[nodiscard]] double Error(double forecast) const { return forecast - value; }
};

// Called once per complete snapshot, independently of the models and horizons.
// Sample times increase strictly. Instruments, models and horizons are unique
// within a snapshot, so no unbounded history of issued keys is needed.
class Evaluator {
public:
    void Checkpoint(checkpoint::Archive&, std::optional<std::uint64_t> last_sample, int forecast_seconds);
    [[nodiscard]] bool Due(std::uint64_t now, int forecast_seconds);
    [[nodiscard]] Evaluation Request(const IvView&, int horizon_seconds, const EstimatorObservation&) const;
    [[nodiscard]] Evaluation Request(const RvView&, int horizon_seconds, const te::RvObservation&,
                                     const EstimatorModelSettings&, bool valid, bool has_return) const;
    [[nodiscard]] Evaluation Request(const RvView&, int horizon_seconds, const te::RvObservation&,
                                     std::span<const EstimatorModelSettings>, bool valid, bool has_return) const;

    // The caller supplies the last snapshot at or before target. 'available'
    // is the tick (or Finish) at which we can rule out a better match.
    [[nodiscard]] static std::expected<Fact, std::string_view> MatchIv(
        const EstimatorObservation&, std::uint64_t observation_id, std::uint64_t time,
        std::uint64_t target, std::uint64_t available, int max_quote_age_seconds);

private:
    std::optional<std::uint64_t> request_;
};

// Each future has its own sequence of exact grid points. Any missing return
// invalidates all open windows, independently of the model's gap policy.
class RvTargets {
public:
    void Checkpoint(checkpoint::Archive&);
    template<class Visit>
    void ForEachPending(Visit visit) const {
        for (const auto& [target, forecasts] : pending_)
            for (const auto& forecast : forecasts) visit(target, forecast.id, forecast.predicted);
    }
    void Track(std::uint64_t target, std::uint64_t id, double predicted) {
        pending_[target].push_back({id, 0, predicted});
    }

    [[nodiscard]] bool Empty() const { return pending_.empty(); }

    template<class Emit>
    void Advance(std::uint64_t now, std::uint64_t observation_id, std::optional<double> ret, Emit emit) {
        if (!ret) {
            Close("gap_in_target", emit);
            return;
        }
        if (Empty()) return;
        // Track follows Advance, so each sum covers (origin, target]. Subtracting
        // prefixes would let unrelated returns affect rounding and erase small facts.
        const long double square = static_cast<long double>(*ret) * *ret;
        for (auto& [target, forecasts] : pending_)
            for (auto& forecast : forecasts) forecast.interval_variance += square;
        auto it = pending_.find(now);
        if (it == pending_.end()) return;
        for (const auto& forecast : it->second) {
            const Fact fact{observation_id, now, now, static_cast<double>(forecast.interval_variance)};
            emit(forecast.id, "scored", fact, fact.Error(forecast.predicted));
        }
        pending_.erase(it);
    }

    template<class Emit>
    void Close(std::string_view status, Emit emit) {
        for (const auto& [target, forecasts] : pending_)
            for (const auto& forecast : forecasts) emit(forecast.id, status, std::nullopt, std::nullopt);
        pending_.clear();
    }

private:
    struct Pending {
        std::uint64_t id;
        long double interval_variance;
        double predicted;
        void Checkpoint(checkpoint::Archive&);
    };
    std::map<std::uint64_t, std::vector<Pending>> pending_;
};

}  // namespace estimator
}  // namespace te
