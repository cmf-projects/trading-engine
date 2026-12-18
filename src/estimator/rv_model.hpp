#pragma once

#include "estimator/contract.hpp"
#include "estimator/settings.hpp"
#include "strategy/gamma_scalping/realized_vol.hpp"

#include <array>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <variant>
#include <vector>

namespace te {

class HarVarianceWindows {
public:
    HarVarianceWindows(std::span<const int> windows_seconds, int sample_seconds);
    void Checkpoint(checkpoint::Archive&, int observed, int min_observations);
    void OnGap();
    void Observe(double log_return);
    [[nodiscard]] std::optional<std::array<double, 3>> Features() const;

private:
    std::array<RollingVariance, 3> windows_;
    std::array<int, 3> steps_{};
};

// Each model forecasts the sum of conditional variances for a fixed grid.
// A missing optional means warmup, a nonfinite result means numerical failure.
class RvEstimator {
public:
    RvEstimator(const EstimatorModelSettings&, int sample_seconds);

    void Checkpoint(checkpoint::Archive&, bool has_observation, bool gap);
    void OnGap();
    void Observe(double log_return);
    // History only. Scope, training cutoff and horizon are checked at prediction time.
    [[nodiscard]] bool Ready() const;
    // The typed estimator selects any newer HAR weights for this origin.
    [[nodiscard]] std::optional<double> Forecast(int steps, const HarModel* selected_har = nullptr) const;

private:
    struct Rolling {
        int steps = 0;
        RollingVariance variance;
        void OnGap();
        void Observe(double log_return);
        [[nodiscard]] double Forecast(int future_steps) const;
    };

    struct Ewma {
        EwmaVolatility variance;
        void OnGap();
        void Observe(double log_return);
        [[nodiscard]] std::optional<double> Forecast(int steps) const;
    };

    struct Garch {
        double omega;
        std::array<double, 2> alpha, beta;
        std::array<double, 2> squares{}, variances{};
        [[nodiscard]] double UnconditionalVariance() const;
        void OnGap();
        void Observe(double log_return);
        [[nodiscard]] double Forecast(int steps) const;
    };

    struct Egarch {
        double omega, alpha, gamma, beta;
        double log_variance = 0;
        void OnGap();
        void Observe(double log_return);
        [[nodiscard]] double Forecast(int steps) const;
    };

    struct Heston {
        explicit Heston(const EstimatorModelSettings&);
        void OnGap();
        void Observe(double log_return);
        [[nodiscard]] double Forecast(int steps) const;

        double theta, kappa, relative_variance;
        double decay, integral_weight, square_variance;
        double estimate = 0;
        double explained = 0;  // Var(estimate) / theta²
    };

    struct HullWhite {
        explicit HullWhite(const EstimatorModelSettings&);
        void OnGap();
        void Observe(double log_return);
        [[nodiscard]] double Forecast(int steps) const;

        double initial_variance, moment_growth, cross_covariance, square_variance;
        double estimate = 0;
        double relative_error = 0;  // Mean squared projection error / E[V²]
    };

    struct Scott {
        explicit Scott(const EstimatorModelSettings&);
        void OnGap();
        void Observe(double log_return);
        [[nodiscard]] double Forecast(int steps) const;

        // Coefficients of geometric sequences indexed by the forecast lag.
        struct Term {
            double rate, decay, covariance;
            double forward = 0, backward = 0, prediction = 0;
        };
        std::vector<Term> terms;
        double theta, square_variance = 2, innovation_variance = 0;
    };

    struct FastSlow {
        RollingVariance fast;
        EwmaVolatility slow;
        double sample_seconds;
        double reversion_half_life_seconds;
        bool current_return = false;
        void OnGap();
        void Observe(double log_return);
        [[nodiscard]] std::optional<double> Forecast(int steps) const;
    };

    struct Har {
        HarVarianceWindows windows;
        std::map<int, HarModel> models;
        void OnGap();
        void Observe(double log_return);
        [[nodiscard]] std::optional<double> Forecast(int steps, const HarModel* selected) const;
    };

    std::variant<std::monostate, Rolling, Ewma, Garch, Egarch, Heston, HullWhite, Scott, FastSlow, Har> model_;
    int min_observations_;
    int observed_ = 0;
};

namespace estimator {

// A slot's online adapter can supply a replacement for a fitted horizon.
// Query by forecast origin, not request time. Reset clears only the sampler.
struct HarUpdate {
    std::string future_id;
    int sample_seconds;
    int horizon_seconds;
    Timestamp available;
    HarModel model;
    void Checkpoint(checkpoint::Archive&);
};
using ReadHarUpdate = std::function<std::optional<HarUpdate>(int horizon_seconds, Timestamp origin)>;

// One instance per future. Model parameters and grid must pass ValidateEstimatorSettings.
[[nodiscard]] std::unique_ptr<IEstimator<RvObservation, RvPrediction>>
MakeRvEstimator(EstimatorModelSettings settings, int sample_seconds, std::string future_id,
                std::function<Timestamp()> clock, ReadHarUpdate updates = {});

}  // namespace estimator
}  // namespace te
