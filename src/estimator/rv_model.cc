#include "estimator/rv_model.hpp"

#include "estimator/adapter.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <limits>
#include <numbers>
#include <stdexcept>
#include <utility>

namespace te {
namespace {

const double kMeanAbsoluteGaussian = std::sqrt(2.0 / std::numbers::pi);

// log(exp(x²/2) * Phi(x)). Use the normal tail expansion if erfc
// would underflow, with the quadratic exponent already cancelled.
double LogHalfGaussianMoment(double x) {
    if (x >= -32) return 0.5 * x * x + std::log(0.5 * std::erfc(-x / std::numbers::sqrt2));
    const double t = 1 / (x * x);
    return -0.5 * std::log(2 * std::numbers::pi) - std::log(-x) +
        std::log1p(t * (-1 + t * (3 + t * (-15 + t * 105))));
}

double LogEgarchShockMoment(double weight, double alpha, double gamma) {
    const double a = LogHalfGaussianMoment(weight * (alpha + gamma));
    const double b = LogHalfGaussianMoment(weight * (alpha - gamma));
    return std::max(a, b) + std::log1p(std::exp(-std::abs(a - b))) - weight * alpha * kMeanAbsoluteGaussian;
}

// Integral of exp(-rate * |t-s|) over the unit square.
double IntegratedCorrelation(double rate, double integral) {
    return rate < 1e-4 ? 1 - rate / 3 + rate * rate / 12 : 2 * (1 - integral) / rate;
}

std::array<double, 2> LagWeights(const std::vector<double>& parameters) {
    std::array<double, 2> weights{};
    std::ranges::copy(parameters, weights.begin());
    return weights;
}

}  // namespace

HarVarianceWindows::HarVarianceWindows(std::span<const int> windows_seconds, int sample_seconds) {
    for (std::size_t i = 0; i < steps_.size(); ++i) steps_[i] = windows_seconds[i] / sample_seconds;
    OnGap();
}

void HarVarianceWindows::OnGap() {
    for (std::size_t i = 0; i < windows_.size(); ++i) windows_[i].ConfigureCount(steps_[i]);
}

void HarVarianceWindows::Observe(double log_return) {
    for (auto& window : windows_) window.Push(0, log_return);
}

std::optional<std::array<double, 3>> HarVarianceWindows::Features() const {
    if (windows_.back().count() != steps_.back()) return {};
    std::array<double, 3> features;
    for (std::size_t i = 0; i < features.size(); ++i) features[i] = windows_[i].sum_squares() / steps_[i];
    return features;
}

void RvEstimator::Rolling::OnGap() { variance.ConfigureCount(steps); }
void RvEstimator::Rolling::Observe(double log_return) { variance.Push(0, log_return); }

double RvEstimator::Rolling::Forecast(int future_steps) const {
    return (variance.sum_squares() / variance.count()) * future_steps;
}

void RvEstimator::Ewma::OnGap() { variance.OnGap(); }
void RvEstimator::Ewma::Observe(double log_return) { variance.Update(log_return); }

std::optional<double> RvEstimator::Ewma::Forecast(int steps) const {
    return variance.sample_variance().transform([steps](double value) { return value * steps; });
}

double RvEstimator::Garch::UnconditionalVariance() const {
    return omega / (1 - ((alpha[0] + alpha[1]) + (beta[0] + beta[1])));
}

void RvEstimator::Garch::OnGap() {
    const double initial = UnconditionalVariance();
    squares.fill(initial);
    variances.fill(initial);
}

void RvEstimator::Garch::Observe(double log_return) {
    squares = {log_return * log_return, squares[0]};
    const double next = omega + alpha[0] * squares[0] + alpha[1] * squares[1] +
        beta[0] * variances[0] + beta[1] * variances[1];
    variances = {next, variances[0]};
}

double RvEstimator::Garch::Forecast(int steps) const {
    if (steps == 1) return variances[0];
    if (!alpha[1] && !beta[1]) {
        const double persistence = alpha[0] + beta[0];
        const double steady = UnconditionalVariance();
        const double initial_weight = persistence == 0 ? 1 :
            std::min<double>(steps, -std::expm1(steps * std::log(persistence)) / (1 - persistence));
        return initial_weight * variances[0] + (steps - initial_weight) * steady;
    }
    auto expected = *this;
    double result = 0;
    for (int step = 0; step < steps; ++step) {
        const double next = expected.variances[0];
        result += next;
        expected.squares = {next, expected.squares[0]};
        expected.variances = {
            omega + alpha[0] * expected.squares[0] + alpha[1] * expected.squares[1] +
                beta[0] * expected.variances[0] + beta[1] * expected.variances[1],
            next,
        };
    }
    return result;
}

void RvEstimator::Egarch::OnGap() { log_variance = omega / (1 - beta); }

void RvEstimator::Egarch::Observe(double log_return) {
    const double z = log_return * std::exp(-0.5 * log_variance);
    log_variance = omega + beta * log_variance + alpha * (std::abs(z) - kMeanAbsoluteGaussian) + gamma * z;
}

double RvEstimator::Egarch::Forecast(int steps) const {
    double conditional_log = log_variance;
    double log_moment = 0, weight = 1, total = 0;
    for (int step = 0; step < steps; ++step) {
        const double variance = std::exp(conditional_log + log_moment);
        if (!(variance > 0) || !std::isfinite(variance)) return std::numeric_limits<double>::quiet_NaN();
        total += variance;
        if (step + 1 == steps) break;
        conditional_log = omega + beta * conditional_log;
        log_moment += LogEgarchShockMoment(weight, alpha, gamma);
        weight *= beta;
    }
    return total;
}

RvEstimator::Heston::Heston(const EstimatorModelSettings& settings)
    : theta(settings.heston_theta), kappa(settings.heston_kappa),
      relative_variance(settings.heston_relative_variance), decay(std::exp(-kappa)),
      integral_weight(-std::expm1(-kappa) / kappa) {
    const double integrated_correlation = IntegratedCorrelation(kappa, integral_weight);
    square_variance = 2 + 3 * relative_variance * integrated_correlation;
}

void RvEstimator::Heston::OnGap() {
    estimate = theta;
    explained = 0;
}

void RvEstimator::Heston::Observe(double log_return) {
    // Project the end-of-step variance on the innovation in the observed r².
    // Both moments are normalized by theta² (see ESTIMATOR_EVALUATION.md).
    const double innovation_variance = square_variance - integral_weight * integral_weight * explained;
    const double covariance = integral_weight * (relative_variance - decay * explained);
    const double gain = covariance / innovation_variance;
    explained = decay * decay * explained + gain * covariance;
    estimate = (decay - gain * integral_weight) * estimate +
        ((1 - decay) - gain * (1 - integral_weight)) * theta + gain * log_return * log_return;
}

double RvEstimator::Heston::Forecast(int steps) const {
    const double weight = steps == 1 ? integral_weight : -std::expm1(-kappa * steps) / kappa;
    const double total = weight * estimate + (steps - weight) * theta;
    return total > 0 ? total : std::numeric_limits<double>::quiet_NaN();
}

RvEstimator::HullWhite::HullWhite(const EstimatorModelSettings& settings)
    : initial_variance(settings.hull_white_initial_variance) {
    const double q = settings.hull_white_xi * settings.hull_white_xi;
    moment_growth = std::expm1(q);
    // Conditional moments of V_end and r² divided by V_start².
    // Expand (exp(q) - 1 - q) / q² near zero, including deterministic V.
    const double integral = q < 1e-3
        ? 0.5 + q * (1.0 / 6 + q * (1.0 / 24 + q / 120))
        : (moment_growth - q) / (q * q);
    cross_covariance = q * integral;
    square_variance = 6 * integral - 1;
}

void RvEstimator::HullWhite::OnGap() {
    estimate = initial_variance;
    relative_error = 0;
}

void RvEstimator::HullWhite::Observe(double log_return) {
    // Normalize by the unconditional second moment to avoid exp(q * elapsed_steps).
    const double covariance = relative_error + cross_covariance;
    const double gain = covariance / (relative_error + square_variance);
    estimate = (1 - gain) * estimate + gain * log_return * log_return;
    relative_error = (relative_error + moment_growth - gain * covariance) / (1 + moment_growth);
}

double RvEstimator::HullWhite::Forecast(int steps) const {
    // V is a martingale under the zero-drift specification.
    return estimate > 0 ? steps * estimate : std::numeric_limits<double>::quiet_NaN();
}

RvEstimator::Scott::Scott(const EstimatorModelSettings& settings) : theta(settings.scott_theta) {
    // Cov(V(t), V(t+s)) / theta² = exp(q exp(-kappa |s|)) - 1.
    // For q <= 2 the omitted tail after 20 terms is below 5e-14.
    const double q = settings.scott_log_variance_var;
    double weight = 1;
    for (int j = 1; j <= 20 && q > 0; ++j) {
        weight *= q / j;
        const double rate = settings.scott_kappa * j;
        const double integral = -std::expm1(-rate) / rate;
        square_variance += 3 * weight * IntegratedCorrelation(rate, integral);
        terms.push_back({rate, std::exp(-rate), weight * integral * integral});
    }
}

void RvEstimator::Scott::OnGap() {
    innovation_variance = square_variance;
    for (auto& term : terms) {
        term.forward = term.backward = term.covariance;
        term.prediction = 0;
    }
}

void RvEstimator::Scott::Observe(double log_return) {
    // Durbin-Levinson recursion for stationary squared returns. Forward and
    // backward covariances are in units of theta², predictions in raw RV units.
    double innovation = log_return * log_return - theta;
    double cross = 0;
    for (const auto& term : terms) {
        innovation -= term.prediction;
        cross += term.backward;
    }
    const double reflection = cross / innovation_variance;
    const double correction = innovation / innovation_variance;
    for (auto& term : terms) {
        term.prediction = term.decay * term.prediction + term.forward * correction;
        const double shifted = term.decay * term.backward;
        term.backward = shifted - reflection * term.forward;
        term.forward -= reflection * shifted;
    }
    innovation_variance *= 1 - reflection * reflection;
}

double RvEstimator::Scott::Forecast(int steps) const {
    double total = steps * theta;
    for (const auto& term : terms) {
        const double sum = steps == 1 ? 1 : std::expm1(-term.rate * steps) / std::expm1(-term.rate);
        total += sum * term.prediction;
    }
    return total > 0 && std::isfinite(total) ? total : std::numeric_limits<double>::quiet_NaN();
}

void RvEstimator::FastSlow::OnGap() { current_return = false; }
void RvEstimator::FastSlow::Observe(double log_return) {
    fast.Push(0, log_return);
    slow.Update(log_return);
    current_return = true;
}

std::optional<double> RvEstimator::FastSlow::Forecast(int steps) const {
    if (!current_return) return {};
    const double quick = fast.sum_squares() / fast.count();
    const double horizon = sample_seconds * steps;
    return slow.sample_variance().transform([&](double steady) {
        return steps * AverageMeanRevertingVariance(quick, steady, horizon, reversion_half_life_seconds);
    });
}

void RvEstimator::Har::OnGap() { windows.OnGap(); }
void RvEstimator::Har::Observe(double log_return) { windows.Observe(log_return); }
std::optional<double> RvEstimator::Har::Forecast(int steps, const HarModel* selected) const {
    const auto features = windows.Features();
    if (!features) return {};
    const auto model = models.find(steps);
    if (model == models.end()) return std::numeric_limits<double>::quiet_NaN();
    return PredictHar(selected ? *selected : model->second, *features)
        .value_or(std::numeric_limits<double>::quiet_NaN()) * steps;
}

RvEstimator::RvEstimator(const EstimatorModelSettings& settings, int sample_seconds)
    : min_observations_(settings.min_observations) {
    if (settings.kind == "ewma") {
        model_.emplace<Ewma>().variance.Configure(settings.half_life_seconds, sample_seconds, min_observations_);
    } else if (settings.kind == "garch11") {
        model_.emplace<Garch>(settings.garch_omega, std::array{settings.garch_alpha, 0.0},
                             std::array{settings.garch_beta, 0.0});
    } else if (settings.kind == "garch") {
        model_.emplace<Garch>(settings.garch_omega, LagWeights(settings.garch_alpha_lags), LagWeights(settings.garch_beta_lags));
    } else if (settings.kind == "egarch11") {
        model_.emplace<Egarch>(settings.egarch_omega, settings.egarch_alpha, settings.egarch_gamma, settings.egarch_beta);
    } else if (settings.kind == "heston") {
        model_.emplace<Heston>(settings);
    } else if (settings.kind == "hull_white") {
        model_.emplace<HullWhite>(settings);
    } else if (settings.kind == "scott") {
        model_.emplace<Scott>(settings);
    } else if (settings.kind == "har") {
        auto& har = model_.emplace<Har>(HarVarianceWindows(settings.har_windows_seconds, sample_seconds), std::map<int, HarModel>{});
        for (const auto& [horizon, beta] : settings.har_coefficients) har.models.emplace(horizon / sample_seconds, HarModel{beta, true});
    } else if (settings.kind == "fast_slow") {
        auto& state = model_.emplace<FastSlow>(RollingVariance{}, EwmaVolatility{},
                                             sample_seconds, settings.reversion_half_life_seconds);
        state.fast.ConfigureCount(settings.window_seconds / sample_seconds);
        state.slow.Configure(settings.half_life_seconds, sample_seconds, 1, GapPolicy::Hold);
    } else if (settings.kind == "rolling") {
        model_.emplace<Rolling>(settings.window_seconds / sample_seconds, RollingVariance{});
    } else {
        throw std::invalid_argument("unknown RV model kind: " + settings.kind);
    }
    OnGap();
}

void RvEstimator::OnGap() {
    if (!std::holds_alternative<FastSlow>(model_)) observed_ = 0;
    std::visit([](auto& model) {
        if constexpr (requires { model.OnGap(); }) model.OnGap();
    }, model_);
}

void RvEstimator::Observe(double log_return) {
    if (observed_ < min_observations_) ++observed_;
    std::visit([&](auto& model) {
        if constexpr (requires { model.Observe(log_return); }) model.Observe(log_return);
    }, model_);
}

bool RvEstimator::Ready() const {
    if (observed_ < min_observations_) return false;
    if (const auto* ewma = std::get_if<Ewma>(&model_)) return ewma->variance.ready();
    if (const auto* fs = std::get_if<FastSlow>(&model_)) return fs->current_return && fs->slow.ready();
    if (const auto* har = std::get_if<Har>(&model_)) return har->windows.Features().has_value();
    return true;
}

std::optional<double> RvEstimator::Forecast(int steps, const HarModel* selected_har) const {
    if (steps <= 0 || observed_ < min_observations_) return {};
    return std::visit([&](const auto& model) -> std::optional<double> {
        if constexpr (std::same_as<decltype(model), const Har&>) return model.Forecast(steps, selected_har);
        else if constexpr (requires { model.Forecast(steps); }) return model.Forecast(steps);
        else return {};
    }, model_);
}

namespace estimator {
namespace {

class RvModel {
public:
    using Observation = RvObservation;

    RvModel(EstimatorModelSettings settings, int sample_seconds, std::string future_id, ReadHarUpdate updates)
        : settings_(std::move(settings)), sample_seconds_(sample_seconds), future_id_(std::move(future_id)),
          updates_(std::move(updates)), model_(settings_, sample_seconds_),
          invalid_decay_((settings_.kind == "ewma" || settings_.kind == "fast_slow") &&
                         EwmaLambda(sample_seconds_, settings_.half_life_seconds) == 0) {}

    FeatureRequirements Requirements() const { return {.log_return = true}; }
    bool Ready() const { return model_.Ready(); }
    std::optional<Timestamp> LastObservation() const {
        if (!last_) return {};
        return last_->time;
    }

    bool Observe(const Observation& obs) {
        if (!obs.log_return || !std::isfinite(*obs.log_return) || obs.future_quote > obs.time) return false;
        if (last_) {
            if (obs.time <= last_->time) return false;
            const auto elapsed = obs.time.ns - last_->time.ns;
            const auto step = static_cast<std::uint64_t>(Step().count());
            // Only an explicit gap permits skipping samples on the same grid.
            if (elapsed % step != 0 || (!gap_until_ && elapsed != step) || gap_until_ > obs.time) return false;
        }
        model_.Observe(*obs.log_return);
        last_ = obs;
        gap_until_.reset();
        return true;
    }

    void OnGap(const GapEvent& gap) {
        // These windows are empty after construction or the first reset.
        // Reconfiguring them on every missing step rewrites the entire history.
        if (!last_ && (settings_.kind == "rolling" || settings_.kind == "har")) return;
        model_.OnGap();
        if (settings_.kind == "fast_slow") gap_until_ = gap.to;
        else last_.reset();
    }

    void Reset() {
        model_ = RvEstimator(settings_, sample_seconds_);
        last_.reset();
        gap_until_.reset();
    }

    std::expected<RvPrediction, ForecastError> Forecast(const ForecastRequest& req) const {
        if (req.origin != last_->time) return std::unexpected(ForecastError::UnsupportedOrigin);
        const auto steps = req.horizon / Step();
        if (req.horizon % Step() != Duration::zero() || steps > std::numeric_limits<int>::max())
            return std::unexpected(ForecastError::UnsupportedHorizon);
        if (const auto& period = settings_.training) {
            if (period->future_id != future_id_ || period->sample_seconds != sample_seconds_)
                return std::unexpected(ForecastError::OutsideTrainingScope);
            if (req.origin.ns < period->until_ns) return std::unexpected(ForecastError::PreTrainingCutoff);
        }
        std::optional<HarUpdate> update;
        if (settings_.kind == "har") {
            const auto seconds = std::chrono::duration_cast<std::chrono::seconds>(req.horizon).count();
            if (seconds > std::numeric_limits<int>::max() || !settings_.har_coefficients.contains(static_cast<int>(seconds)))
                return std::unexpected(ForecastError::MissingCoefficients);
            if (updates_) {
                update = updates_(static_cast<int>(seconds), req.origin);
                if (update && (update->future_id != future_id_ || update->sample_seconds != sample_seconds_ ||
                               update->horizon_seconds != seconds || update->available > req.origin))
                    update.reset();
            }
        }
        if (gap_until_) return std::unexpected(ForecastError::MissingData);
        // A zero lambda disables every EWMA update, so warmup cannot finish.
        if (invalid_decay_) return std::unexpected(ForecastError::NumericalError);
        const auto value = model_.Forecast(static_cast<int>(steps), update ? &update->model : nullptr);
        if (!value && !Ready()) return std::unexpected(ForecastError::Warmup);
        if (!value || !std::isfinite(*value) || *value < 0) return std::unexpected(ForecastError::NumericalError);
        return RvPrediction{*value};
    }

private:
    Duration Step() const { return std::chrono::seconds{sample_seconds_}; }

    EstimatorModelSettings settings_;
    int sample_seconds_;
    std::string future_id_;
    ReadHarUpdate updates_;
    RvEstimator model_;
    bool invalid_decay_;
    std::optional<Observation> last_;
    std::optional<Timestamp> gap_until_;
};

}  // namespace

std::unique_ptr<IEstimator<RvObservation, RvPrediction>>
MakeRvEstimator(EstimatorModelSettings settings, int sample_seconds, std::string future_id,
                std::function<Timestamp()> clock, ReadHarUpdate updates) {
    if (sample_seconds <= 0 || future_id.empty() || !clock)
        throw std::invalid_argument("RV estimator requires a positive sample interval, future ID and clock");
    return std::make_unique<EstimatorAdapter<RvModel, std::function<Timestamp()>>>(
        RvModel(std::move(settings), sample_seconds, std::move(future_id), std::move(updates)), std::move(clock));
}

}  // namespace estimator
}  // namespace te
