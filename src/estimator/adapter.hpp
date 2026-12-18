#pragma once

#include "estimator/contract.hpp"

#include <limits>
#include <utility>

namespace te::estimator {

struct ForecastRequest {
    Timestamp now, origin;
    Duration horizon;
};

template<class Model>
concept EstimatorModel = requires(Model& model, const Model& view, const typename Model::Observation& obs,
                                  const GapEvent& gap, const ForecastRequest& request) {
    { view.Requirements() } -> std::same_as<FeatureRequirements>;
    { model.Observe(obs) } -> std::same_as<bool>;
    { model.OnGap(gap) } -> std::same_as<void>;
    { model.Reset() } -> std::same_as<void>;
    { view.Ready() } -> std::same_as<bool>;
    { view.LastObservation() } -> std::same_as<std::optional<Timestamp>>;
    { view.Forecast(request) }
        -> std::same_as<std::expected<typename Model::Observation::Prediction, ForecastError>>;
};

template<class Clock>
concept EngineClock = requires(const Clock& clock) {
    { clock() } -> std::same_as<Timestamp>;
};

template<EstimatorModel Model, EngineClock Clock>
class EstimatorAdapter final
    : public IEstimator<typename Model::Observation, typename Model::Observation::Prediction> {
    using Observation = typename Model::Observation;
    using Result = ForecastResult<typename Observation::Prediction>;

public:
    EstimatorAdapter(Model model, Clock clock) : model_(std::move(model)), clock_(std::move(clock)) {}

    [[nodiscard]] FeatureRequirements Requirements() const override { return model_.Requirements(); }
    [[nodiscard]] bool Observe(const Observation& obs) override { return model_.Observe(obs); }
    void OnGap(const GapEvent& gap) override { model_.OnGap(gap); }
    void Reset() override { model_.Reset(); }
    void Checkpoint(checkpoint::Archive& archive) override {
        if constexpr (requires { model_.Checkpoint(archive); }) model_.Checkpoint(archive);
        else IEstimator<Observation, typename Observation::Prediction>::Checkpoint(archive);
    }
    [[nodiscard]] bool Ready() const override { return model_.Ready(); }

    [[nodiscard]] Result Forecast(Duration horizon) const override {
        const auto last = model_.LastObservation();
        return Predict({clock_(), last, last, std::nullopt}, horizon);
    }

    [[nodiscard]] Result ForecastAt(Timestamp now, Duration horizon) const override {
        return Predict({now, model_.LastObservation(), now, std::nullopt}, horizon);
    }

private:
    Result Predict(Result result, Duration horizon) const {
        if (!result.origin) return result;
        const auto origin = *result.origin;
        const auto ns = static_cast<std::uint64_t>(horizon.count());
        if (horizon <= Duration::zero() || ns > std::numeric_limits<std::uint64_t>::max() - origin.ns) {
            result.prediction = std::unexpected(ForecastError::UnsupportedHorizon);
            return result;
        }
        result.target = Timestamp{origin.ns + ns};
        if (!result.last_observation) return result;
        if (result.now < *result.last_observation) {
            result.prediction = std::unexpected(ForecastError::UnsupportedOrigin);
            return result;
        }
        // The model decides freshness, readiness for this horizon and support for a shifted origin.
        const ForecastRequest request{result.now, origin, horizon};
        result.prediction = model_.Forecast(request);
        return result;
    }

    Model model_;
    Clock clock_;
};

}  // namespace te::estimator
