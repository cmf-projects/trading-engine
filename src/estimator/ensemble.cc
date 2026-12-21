#include "estimator/ensemble.hpp"

#include "estimator/checkpoint.hpp"
#include "estimator/model.hpp"
#include "estimator/rv_model.hpp"

#include <algorithm>
#include <cmath>
#include <limits>
#include <map>
#include <stdexcept>
#include <utility>

namespace te::estimator {
namespace {

using Clock = std::function<Timestamp()>;

IvObservation Select(IvObservation obs, FeatureRequirements required) {
    if (!required.iv_mid) obs.iv_mid.reset();
    return obs;
}

RvObservation Select(RvObservation obs, FeatureRequirements required) {
    if (!required.log_return) obs.log_return.reset();
    if (!required.spread) obs.spread.reset();
    return obs;
}

double Value(IvPrediction prediction) { return prediction.iv; }
double Value(RvPrediction prediction) { return prediction.variance; }

template<class Observation>
class Ensemble final : public IEstimator<Observation, typename Observation::Prediction> {
    using Prediction = typename Observation::Prediction;
    using Result = ForecastResult<Prediction>;
    using Member = EnsembleMember<Observation>;
    static constexpr bool iv = std::same_as<Observation, IvObservation>;

public:
    Ensemble(std::vector<Member> members, Clock clock, std::string id = {})
        : members_(std::move(members)), clock_(std::move(clock)), id_(std::move(id)) {
        if (members_.size() < 2 || !clock_)
            throw std::invalid_argument("ensemble requires at least two members and a clock");
        double scale = 0;
        for (const auto& member : members_) {
            if (!member.model || member.id.empty() || member.id.contains('\0') || member.id == id_ ||
                !std::isfinite(member.weight) || member.weight <= 0 ||
                !weights_.emplace(member.id, member.weight).second)
                throw std::invalid_argument("invalid ensemble member: " + member.id);
            scale = std::max(scale, member.weight);
            const auto need = member.model->Requirements();
            required_.iv_mid |= need.iv_mid;
            required_.log_return |= need.log_return;
            required_.spread |= need.spread;
        }
        if (iv ? required_.log_return || required_.spread : required_.iv_mid)
            throw std::invalid_argument("incompatible ensemble features");

        // Scale before summing so even multiple DBL_MAX weights are valid.
        long double total = 0;
        for (const auto& member : members_) {
            normalized_.push_back(static_cast<long double>(member.weight) / scale);
            total += normalized_.back();
        }
        for (auto& weight : normalized_) weight /= total;
    }

    FeatureRequirements Requirements() const override { return required_; }

    bool Observe(const Observation& obs) override {
        // Reject incomplete shared inputs before advancing any member.
        if constexpr (iv) {
            if (required_.iv_mid && !obs.iv_mid) return false;
        } else {
            if ((required_.log_return && !obs.log_return) || (required_.spread && !obs.spread)) return false;
        }
        std::size_t accepted = 0;
        for (auto& member : members_)
            accepted += member.model->Observe(Select(obs, member.model->Requirements()));
        // false means no state changed. After a partial update, wait for
        // the next observation accepted by every member before combining.
        if (!accepted) return false;
        if (accepted == members_.size()) last_ = obs.time;
        else last_.reset();
        return true;
    }

    void OnGap(const GapEvent& gap) override {
        for (auto& member : members_) member.model->OnGap(gap);
    }

    void Reset() override {
        for (auto& member : members_) member.model->Reset();
        last_.reset();
    }

    void Checkpoint(checkpoint::Archive& archive) override {
        archive.Match("ensemble_id", id_);
        archive.Match("target", std::string(iv ? "iv" : "rv"));
        archive.Match("weights", weights_);
        archive.Field("last", last_);
        archive.Require(!last_ || last_->ns <= archive.Time(), "future ensemble observation");
        auto models = archive.Object("members");
        for (auto& member : members_) {
            auto state = models.Object(member.id.c_str());
            member.model->Checkpoint(state);
        }
    }

    bool Ready() const override {
        return last_ && std::ranges::all_of(members_, [](const Member& member) { return member.model->Ready(); });
    }

    Result Forecast(Duration horizon) const override { return Predict(clock_(), horizon, false); }
    Result ForecastAt(Timestamp now, Duration horizon) const override { return Predict(now, horizon, true); }

private:
    Result Predict(Timestamp now, Duration horizon, bool shifted) const {
        Result result{now, {}, {}, {}};
        result.members.reserve(members_.size());
        std::optional<ForecastError> refusal;
        for (const auto& member : members_) {
            auto part = shifted ? member.model->ForecastAt(now, horizon) : member.model->Forecast(horizon);
            if (!part.prediction && !refusal) refusal = part.prediction.error();
            if (result.members.empty()) result.last_observation = part.last_observation;
            else if (result.last_observation != part.last_observation) result.last_observation.reset();
            result.members.emplace_back(member.id, std::move(part));
        }
        // A hold and a reset may disagree on the last observation after a gap.
        // Never borrow an interval from just one member.
        result.origin = shifted ? std::optional{now} : result.last_observation;
        const auto ns = static_cast<std::uint64_t>(horizon.count());
        if (result.origin && horizon > Duration::zero() &&
            ns <= std::numeric_limits<std::uint64_t>::max() - result.origin->ns)
            result.target = Timestamp{result.origin->ns + ns};

        if (refusal) result.prediction = std::unexpected(*refusal);
        else result.prediction = Combine(result);
        return result;
    }

    std::expected<Prediction, ForecastError> Combine(const Result& result) const {
        if (!result.last_observation || result.last_observation != last_ || *last_ > result.now)
            return std::unexpected(ForecastError::UnsupportedOrigin);
        if (!result.target) return std::unexpected(ForecastError::UnsupportedHorizon);
        long double mean = 0;
        double maximum = 0;
        for (std::size_t i = 0; i < members_.size(); ++i) {
            const auto& part = result.members[i].second;
            if (part.now != result.now || part.origin != result.origin)
                return std::unexpected(ForecastError::UnsupportedOrigin);
            if (part.target != result.target)
                return std::unexpected(ForecastError::UnsupportedHorizon);
            const auto value = Value(*part.prediction);
            if (!std::isfinite(value) || value < 0)
                return std::unexpected(ForecastError::NumericalError);
            mean += normalized_[i] * value;
            maximum = std::max(maximum, value);
        }
        // Roundoff at the upper end of the range cannot put a convex mean above its maximum.
        return Prediction{static_cast<double>(std::min<long double>(mean, maximum))};
    }

    std::vector<Member> members_;
    Clock clock_;
    std::string id_;
    std::map<std::string, double> weights_;
    std::vector<long double> normalized_;
    FeatureRequirements required_;
    std::optional<Timestamp> last_;
};

template<class Observation, class Factory>
auto Build(const EstimatorSettings& settings, const Clock& clock, Factory make) {
    constexpr bool iv = std::same_as<Observation, IvObservation>;
    if (settings.target != (iv ? "iv" : "rv") || !settings.ensemble || settings.ensemble->id.empty() ||
        settings.ensemble->weights.size() != settings.models.size())
        throw std::invalid_argument("incompatible ensemble configuration");
    std::vector<EnsembleMember<Observation>> members;
    for (const auto& model : settings.models) {
        const auto weight = settings.ensemble->weights.find(model.id);
        if (weight == settings.ensemble->weights.end())
            throw std::invalid_argument("missing ensemble weight: " + model.id);
        members.push_back({model.id, weight->second, make(model)});
    }
    return std::make_unique<Ensemble<Observation>>(std::move(members), clock, settings.ensemble->id);
}

}  // namespace

std::unique_ptr<IEstimator<IvObservation, IvPrediction>>
MakeIvEnsemble(const EstimatorSettings& settings, Clock clock) {
    return Build<IvObservation>(settings, clock, [&](const auto& model) {
        return MakeIvEstimator(model, clock);
    });
}

std::unique_ptr<IEstimator<RvObservation, RvPrediction>>
MakeRvEnsemble(const EstimatorSettings& settings, std::string future_id, Clock clock) {
    return Build<RvObservation>(settings, clock, [&](const auto& model) {
        return MakeRvEstimator(model, settings.sample_seconds, future_id, clock);
    });
}

std::unique_ptr<IEstimator<IvObservation, IvPrediction>>
MakeIvEnsemble(std::vector<EnsembleMember<IvObservation>> members, Clock clock) {
    return std::make_unique<Ensemble<IvObservation>>(std::move(members), std::move(clock));
}

std::unique_ptr<IEstimator<RvObservation, RvPrediction>>
MakeRvEnsemble(std::vector<EnsembleMember<RvObservation>> members, Clock clock) {
    return std::make_unique<Ensemble<RvObservation>>(std::move(members), std::move(clock));
}

}  // namespace te::estimator
