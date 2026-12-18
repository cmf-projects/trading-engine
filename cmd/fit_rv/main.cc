#include "common/time.hpp"
#include "config/config.hpp"
#include "estimator/rv_model.hpp"

#include <algorithm>
#include <array>
#include <charconv>
#include <cmath>
#include <fstream>
#include <iostream>
#include <limits>
#include <map>
#include <numeric>
#include <optional>
#include <stdexcept>
#include <string_view>
#include <utility>
#include <vector>

namespace {

using te::EstimatorModelSettings;
using Segments = std::vector<std::vector<double>>;
using Parameters = std::vector<double>;

template <typename T>
T Number(std::string_view field) {
    T value{};
    const auto [end, error] = std::from_chars(field.data(), field.data() + field.size(), value);
    if (error != std::errc{} || end != field.data() + field.size())
        throw std::runtime_error("invalid numeric input: " + std::string(field));
    return value;
}

std::vector<std::string_view> Columns(std::string_view line) {
    std::vector<std::string_view> columns;
    line = line.substr(0, line.size() - static_cast<std::size_t>(line.ends_with('\r')));
    for (;;) {
        const auto tab = line.find('\t');
        columns.push_back(line.substr(0, tab));
        if (tab == std::string_view::npos) return columns;
        line.remove_prefix(tab + 1);
    }
}

Segments ReadReturns(const char* path, const te::RvTrainingPeriod& period) {
    std::ifstream input(path);
    std::string line;
    if (!std::getline(input, line)) throw std::runtime_error("cannot read RV observations: " + std::string(path));
    const auto header = Columns(line);
    const auto column = [&](std::string_view key) {
        const auto found = std::ranges::find(header, key);
        if (found == header.end()) throw std::runtime_error("missing RV observations column: " + std::string(key));
        return static_cast<std::size_t>(found - header.begin());
    };
    const auto future = column("future_id"), stamp = column("ts_ns"), ret = column("log_return"), status = column("status");
    const auto step = period.sample_seconds * te::kNanosecondsPerSecond;
    std::optional<std::uint64_t> previous;
    Segments segments;
    bool new_segment = true;
    while (std::getline(input, line)) {
        const auto fields = Columns(line);
        if (fields.size() != header.size()) throw std::runtime_error("malformed RV observations row");
        if (fields[future] != period.future_id) continue;
        const auto now = Number<std::uint64_t>(fields[stamp]);
        if (now < period.from_ns || now >= period.until_ns) continue;
        if (previous && (now <= *previous || (now - *previous) % step != 0))
            throw std::runtime_error("RV observations are out of order or disagree with sample_seconds");
        const bool consecutive = previous && now - *previous == step;
        previous = now;
        if (!consecutive || fields[ret].empty()) {
            new_segment = true;
            continue;
        }
        const auto value = Number<double>(fields[ret]);
        if (fields[status] != "ok" || !std::isfinite(value))
            throw std::runtime_error("invalid log_return in RV observations");
        if (new_segment) {
            segments.emplace_back();
            new_segment = false;
        }
        segments.back().push_back(value);
    }
    if (input.bad()) throw std::runtime_error("error reading RV observations");
    if (segments.empty()) throw std::runtime_error("no adjacent returns in the requested training period");
    return segments;
}

double VarianceScale(const Segments& segments) {
    double sum = 0;
    std::size_t count = 0;
    for (const auto& returns : segments) {
        sum += te::SumSquares(returns);
        count += returns.size();
    }
    const double units = sum / static_cast<double>(count);
    if (!(units > 0) || !std::isfinite(units))
        throw std::runtime_error("training requires positive finite mean squared return");
    return units;
}

std::map<int, Parameters> FitHarModel(const EstimatorModelSettings& model, const Segments& segments,
                                     const te::EstimatorSettings& settings, double units) {
    // All horizons share one training period. Return only this fit's weights.
    std::map<int, Parameters> coefficients;
    for (const auto horizon : settings.horizons_seconds) {
        const auto steps = static_cast<std::size_t>(horizon / settings.sample_seconds);
        std::vector<double> design, target;
        te::HarVarianceWindows windows(model.har_windows_seconds, settings.sample_seconds);
        for (const auto& returns : segments) {
            windows.OnGap();
            std::vector<long double> prefix(returns.size() + 1);
            for (std::size_t i = 0; i < returns.size(); ++i)
                prefix[i + 1] = prefix[i] + static_cast<long double>(returns[i]) * returns[i];
            for (std::size_t i = 0; i + steps < returns.size(); ++i) {
                windows.Observe(returns[i]);
                if (const auto features = windows.Features()) {
                    for (const double feature : *features) design.push_back(feature / units);
                    const double realized = static_cast<double>(prefix[i + steps + 1] - prefix[i + 1]);
                    target.push_back(realized / (units * steps));
                }
            }
        }
        auto fitted = te::FitHar(target, design, static_cast<int>(target.size()), 3);
        if (!fitted) throw std::runtime_error("HAR training is rank-deficient at " + std::to_string(horizon) + " seconds");
        fitted->beta[0] *= units;
        coefficients.emplace(horizon, std::move(fitted->beta));
        std::cerr << model.id << " horizon=" << horizon << " fit_pairs=" << target.size() << '\n';
    }
    return coefficients;
}

// Coordinates begin with the log variance scale relative to train RV.
// GARCH then uses nonnegative lag weights. EGARCH uses alpha, gamma and beta.
// Heston and Scott use stationary dispersion and one-step persistence.
std::optional<EstimatorModelSettings> WithParameters(const EstimatorModelSettings& base, const Parameters& values,
                                                      double units) {
    if (std::abs(values.front()) > 6) return {};
    auto model = base;
    if (base.kind == "hull_white") {
        if (values[1] < 0 || values[1] > 1) return {};
        model.hull_white_initial_variance = units * std::exp(values[0]);
        model.hull_white_xi = values[1];
    } else if (base.kind == "scott") {
        if (values[1] < 0 || values[1] > 2 || values[2] < std::exp(-1.0) || values[2] > 0.995) return {};
        model.scott_theta = units * std::exp(values[0]);
        model.scott_log_variance_var = values[1];
        model.scott_kappa = -std::log(values[2]);
    } else if (base.kind == "heston") {
        if (values[1] < 0 || values[1] > 1 || values[2] < std::exp(-1.0) || values[2] > 0.995) return {};
        model.heston_theta = units * std::exp(values[0]);
        model.heston_relative_variance = values[1];
        model.heston_kappa = -std::log(values[2]);
    } else if (base.kind == "egarch11") {
        const double beta = values[3];
        if (beta < 0 || beta > 0.995 || std::abs(values[1]) > 2 || std::abs(values[2]) > 2) return {};
        model.egarch_omega = (1 - beta) * (std::log(units) + values[0]);
        model.egarch_alpha = values[1];
        model.egarch_gamma = values[2];
        model.egarch_beta = beta;
    } else {
        if (std::ranges::any_of(values.begin() + 1, values.end(), [](double value) { return value < 0; })) return {};
        const double persistence = std::accumulate(values.begin() + 1, values.end(), 0.0);
        if (persistence > 0.995) return {};
        model.garch_omega = units * std::exp(values[0]) * (1 - persistence);
        if (base.kind == "garch11") {
            model.garch_alpha = values[1];
            model.garch_beta = values[2];
        } else {
            std::copy_n(values.begin() + 1, model.garch_alpha_lags.size(), model.garch_alpha_lags.begin());
            std::copy(values.end() - model.garch_beta_lags.size(), values.end(), model.garch_beta_lags.begin());
        }
    }
    return model;
}

double LikelihoodLoss(EstimatorModelSettings model, int step, const Segments& segments, double units) {
    model.min_observations = 1;
    te::RvEstimator estimator(model, step);
    const double normalizer = std::log(units);
    double loss = 0;
    std::size_t count = 0;
    for (const auto& returns : segments) {
        estimator.OnGap();
        for (const double value : returns) {
            if (const auto forecast = estimator.Forecast(1)) {
                const double variance = *forecast;
                if (!(variance > 0) || !std::isfinite(variance)) return std::numeric_limits<double>::infinity();
                loss += std::log(variance) - normalizer + value * value / variance;
                ++count;
            }
            estimator.Observe(value);
        }
    }
    return count && std::isfinite(loss) ? loss / count : std::numeric_limits<double>::infinity();
}

Parameters Start(const EstimatorModelSettings& base, double start) {
    if (base.kind == "hull_white") return {0, start};
    const double persistence = start;
    if (base.kind == "heston" || base.kind == "scott") return {0, 0.5, persistence};
    if (base.kind == "egarch11") return {0, 0.10, -0.04, persistence};
    const auto p = base.kind == "garch11" ? 1 : base.garch_alpha_lags.size();
    const auto q = base.kind == "garch11" ? 1 : base.garch_beta_lags.size();
    Parameters values{0};
    values.insert(values.end(), p, 0.10 / p);
    values.insert(values.end(), q, (persistence - 0.10) / q);
    return values;
}

void FitConditionalModel(EstimatorModelSettings& model, int step, const Segments& segments, double units) {
    const auto objective = [&](const Parameters& values) {
        const auto candidate = WithParameters(model, values, units);
        return candidate ? LikelihoodLoss(*candidate, step, segments, units) : std::numeric_limits<double>::infinity();
    };
    Parameters best;
    double best_loss = std::numeric_limits<double>::infinity();
    double best_step = 0;
    const bool garch = model.kind == "garch11" || model.kind == "garch";
    const auto starts = model.kind == "hull_white" ? std::array{0.02, 0.10, 0.30} : std::array{0.65, 0.90, 0.97};
    for (const double start : starts) {
        auto values = Start(model, start);
        Parameters sizes(values.size(), 0.05);
        sizes.front() = 0.5;
        double loss = objective(values);
        for (int sweep = 0; sweep < 120 && sizes.front() >= 0.0001; ++sweep) {
            bool better = false;
            const auto consider = [&](Parameters trial) {
                const double score = objective(trial);
                if (score < loss) {
                    values = std::move(trial);
                    loss = score;
                    better = true;
                }
            };
            for (std::size_t i = 0; i < values.size(); ++i) {
                for (const double sign : {-1.0, 1.0}) {
                    auto trial = values;
                    trial[i] += sign * sizes[i];
                    consider(std::move(trial));
                }
            }
            // A transfer can improve a GARCH fit on the persistence boundary
            // even when increasing either single lag weight is inadmissible.
            if (garch) {
                for (std::size_t i = 1; i < values.size(); ++i) {
                    for (std::size_t j = i + 1; j < values.size(); ++j) {
                        for (const double sign : {-1.0, 1.0}) {
                            auto trial = values;
                            trial[i] += sign * sizes[i];
                            trial[j] -= sign * sizes[i];
                            consider(std::move(trial));
                        }
                    }
                }
            }
            if (!better) for (auto& size : sizes) size *= 0.5;
        }
        if (loss < best_loss) {
            best = std::move(values);
            best_loss = loss;
            best_step = sizes.front();
        }
    }
    if (best.empty()) throw std::runtime_error("no finite conditional likelihood for " + model.id);
    model = *WithParameters(model, best, units);
    std::cerr << model.id << " normalized_quasi_likelihood_loss=" << best_loss;
    if (model.kind == "hull_white")
        std::cerr << " initial_variance=" << model.hull_white_initial_variance << " xi=" << model.hull_white_xi;
    else
        std::cerr << " persistence=" << (garch ? std::accumulate(best.begin() + 1, best.end(), 0.0) : best.back());
    std::cerr << " final_log_scale_step=" << best_step << '\n';
}

}  // namespace

int main(int argc, char** argv) {
    if (argc != 6) {
        std::cerr << "usage: fit_rv CONFIG OBSERVATIONS.tsv FUTURE_ID FROM_NS UNTIL_NS\n";
        return 2;
    }
    try {
        auto cfg = te::LoadConfig(argv[1]);
        auto& settings = cfg.estimator;
        if (settings.target != "rv") throw std::runtime_error("fit_rv requires estimator.target = rv");
        const te::RvTrainingPeriod period{argv[3], settings.sample_seconds, Number<std::uint64_t>(argv[4]),
            Number<std::uint64_t>(argv[5])};
        if (period.from_ns >= period.until_ns || period.until_ns > std::numeric_limits<std::int64_t>::max())
            throw std::runtime_error("require FROM_NS < UNTIL_NS within TOML integer range");
        const auto segments = ReadReturns(argv[2], period);
        const double units = VarianceScale(segments);
        bool any = false;
        for (auto& model : settings.models) {
            if (model.kind == "har") model.har_coefficients = FitHarModel(model, segments, settings, units);
            else if (te::UsesRvQuasiLikelihood(model.kind))
                FitConditionalModel(model, settings.sample_seconds, segments, units);
            else continue;
            model.training = period;
            any = true;
        }
        if (!any) throw std::runtime_error("config contains no trainable RV models");
        if (const auto valid = te::ValidateEstimatorSettings(settings); !valid) throw std::runtime_error(valid.error());
        te::WriteConfig(std::cout, cfg);
        if (!std::cout.flush()) throw std::runtime_error("failed to write fitted config");
        return 0;
    } catch (const std::exception& error) {
        std::cerr << "fit_rv: " << error.what() << '\n';
        return 1;
    }
}
