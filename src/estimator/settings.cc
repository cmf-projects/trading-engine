#include "estimator/settings.hpp"

#include <algorithm>
#include <cmath>
#include <functional>
#include <numeric>
#include <ranges>
#include <set>

namespace te {
namespace {

bool Identifier(const std::string& value) {
    return !value.empty() && std::ranges::all_of(value, [](unsigned char c) {
        return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
               (c >= '0' && c <= '9') || c == '_' || c == '-' || c == '.';
    });
}

}  // namespace

std::expected<void, std::string> ValidateEstimatorSettings(const EstimatorSettings& settings) {
    const bool surface = settings.target == "surface";
    if (surface) {
        if (settings.ensemble)
            return std::unexpected("surface does not support estimator.ensemble");
        if (settings.start != "cold" || settings.learning != "frozen" ||
            !settings.checkpoint_in.empty() || !settings.checkpoint_out.empty())
            return std::unexpected("surface requires estimator.start = cold and estimator.learning = frozen without checkpoints");
        const auto& grid = settings.surface_k;
        if (grid.empty() || !std::ranges::all_of(grid, [](double k) { return std::isfinite(k); }) ||
            std::ranges::adjacent_find(grid, std::greater_equal{}) != grid.end())
            return std::unexpected("estimator.surface_k must be nonempty, finite and strictly increasing");
    }
    if (settings.start != "cold" && settings.start != "resume")
        return std::unexpected("estimator.start must be cold or resume");
    if (settings.learning == "adaptive")
        return std::unexpected("estimator.learning adaptive requires an online adapter unavailable in listen");
    if (settings.learning != "frozen")
        return std::unexpected("estimator.learning must be frozen or adaptive");
    if ((settings.start == "resume") != !settings.checkpoint_in.empty())
        return std::unexpected("estimator.checkpoint_in is required only for start = resume");
    if (settings.checkpoint_in.contains('\0') || settings.checkpoint_out.contains('\0'))
        return std::unexpected("estimator checkpoint paths cannot contain NUL");
    if (!settings.checkpoint_in.empty() && settings.checkpoint_in == settings.checkpoint_out)
        return std::unexpected("estimator.checkpoint_in and checkpoint_out must be distinct");
    if (settings.sample_seconds <= 0 || settings.forecast_seconds <= 0 || settings.max_quote_age_seconds < 0)
        return std::unexpected("estimator sampling/forecast seconds must be positive and max quote age nonnegative");
    if (settings.forecast_seconds % settings.sample_seconds != 0)
        return std::unexpected("estimator forecast_seconds must be a multiple of sample_seconds");
    if (settings.horizons_seconds.empty() || settings.models.empty())
        return std::unexpected("estimator requires horizons and models");
    const bool rv = settings.target == "rv";
    if (!rv && !surface && settings.target != "iv")
        return std::unexpected("estimator target must be iv, rv or surface");
    std::set<int> horizons;
    for (const int horizon : settings.horizons_seconds) {
        if (horizon <= 0 || !horizons.insert(horizon).second)
            return std::unexpected("estimator horizons must be positive and unique");
        if (rv && horizon % settings.sample_seconds != 0)
            return std::unexpected("RV estimator horizons must be multiples of sample_seconds");
    }
    std::set<std::string> names;
    for (const auto& model : settings.models) {
        if (!Identifier(model.id) || !names.insert(model.id).second)
            return std::unexpected("estimator model IDs must be unique nonempty ASCII identifiers");
        const bool common = model.kind == "ewma" || model.kind == "rolling";
        const bool target_model = rv ? UsesRvQuasiLikelihood(model.kind) || model.kind == "har" || model.kind == "fast_slow"
                                     : model.kind == "persistence" || model.kind == "mean_reversion";
        if (surface ? model.kind != "surface_persistence" : !common && !target_model)
            return std::unexpected("unknown estimator model kind for target " + settings.target + ": " + model.kind);
        if (surface && model.min_observations != 1)
            return std::unexpected("surface_persistence requires min_observations = 1");
        if (model.min_observations <= 0 || model.window_seconds <= 0 || model.half_life_seconds <= 0)
            return std::unexpected("estimator model parameters must be positive");
        if (model.reversion_half_life_seconds <= 0)
            return std::unexpected("estimator model reversion_half_life_seconds must be positive");
        if (rv && (model.kind == "rolling" || model.kind == "fast_slow") &&
            (model.window_seconds % settings.sample_seconds != 0 ||
             model.window_seconds / settings.sample_seconds < model.min_observations))
            return std::unexpected("RV model window must be a multiple of sample_seconds and fit min_observations");
        if (model.training) {
            const auto& period = *model.training;
            if (!rv || period.future_id.empty() || period.sample_seconds != settings.sample_seconds ||
                period.from_ns >= period.until_ns)
                return std::unexpected("invalid estimator training scope or sample_seconds mismatch");
        }
        if (model.kind == "garch11" || model.kind == "garch") {
            const auto valid_lags = [](const std::vector<double>& lags) {
                return !lags.empty() && lags.size() <= 2 && std::ranges::all_of(lags, [](double value) {
                    return std::isfinite(value) && value >= 0;
                });
            };
            const auto sum = [](const auto& lags) { return std::accumulate(lags.begin(), lags.end(), 0.0); };
            const bool scalar = model.kind == "garch11";
            const bool valid = scalar ? model.garch_alpha >= 0 && model.garch_beta >= 0
                                      : valid_lags(model.garch_alpha_lags) && valid_lags(model.garch_beta_lags);
            const double persistence = scalar ? model.garch_alpha + model.garch_beta
                                              : sum(model.garch_alpha_lags) + sum(model.garch_beta_lags);
            if (!valid || !(model.garch_omega > 0) || !(persistence < 1) ||
                !std::isfinite(model.garch_omega / (1 - persistence)))
                return std::unexpected("GARCH requires finite omega > 0, one or two nonnegative lags per term, and total lag weight < 1");
        }
        if (model.kind == "egarch11") {
            const double log_variance = model.egarch_omega / (1 - model.egarch_beta);
            const double variance = std::exp(log_variance);
            if (!(std::abs(model.egarch_beta) < 1) || !std::isfinite(model.egarch_alpha) ||
                !std::isfinite(model.egarch_gamma) || !(variance > 0) || !std::isfinite(variance))
                return std::unexpected("EGARCH requires finite coefficients, |beta| < 1, and a positive finite initial variance");
        }
        if (model.kind == "heston") {
            if (!(model.heston_theta > 0 && std::isfinite(model.heston_theta) &&
                  model.heston_kappa > 0 && model.heston_kappa <= 1 &&
                  model.heston_relative_variance >= 0 && model.heston_relative_variance <= 1))
                return std::unexpected("Heston requires finite theta > 0, 0 < kappa <= 1 and relative_variance in [0,1]");
        }
        if (model.kind == "hull_white" &&
            !(model.hull_white_initial_variance > 0 && std::isfinite(model.hull_white_initial_variance) &&
              model.hull_white_xi >= 0 && model.hull_white_xi <= 1))
            return std::unexpected("Hull-White requires finite hull_white_initial_variance > 0 and hull_white_xi in [0,1]");
        if (model.kind == "scott" &&
            !(model.scott_theta > 0 && std::isfinite(model.scott_theta) &&
              model.scott_kappa > 0 && model.scott_kappa <= 1 &&
              model.scott_log_variance_var >= 0 && model.scott_log_variance_var <= 2))
            return std::unexpected("Scott requires finite theta > 0, 0 < kappa <= 1 and scott_log_variance_var in [0,2]");
        if (model.kind == "har") {
            const auto& windows = model.har_windows_seconds;
            if (windows.size() != 3 || !(windows[0] < windows[1] && windows[1] < windows[2]) ||
                !std::ranges::all_of(windows, [&](int width) { return width > 0 && width % settings.sample_seconds == 0; }))
                return std::unexpected("HAR requires three increasing windows in multiples of sample_seconds");
            for (const int horizon : settings.horizons_seconds) {
                if (!model.har_coefficients.contains(horizon))
                    return std::unexpected("HAR requires coefficients for every configured horizon");
            }
            for (const auto& [horizon, weights] : model.har_coefficients) {
                if (horizon <= 0 || horizon % settings.sample_seconds != 0 ||
                    weights.size() != windows.size() + 1 ||
                    !std::ranges::all_of(weights, [](double weight) { return std::isfinite(weight); }))
                    return std::unexpected("HAR requires a finite intercept and three finite coefficients per horizon");
            }
        }
    }
    if (settings.ensemble) {
        const auto& ensemble = *settings.ensemble;
        if (settings.model_id)
            return std::unexpected("estimator.ensemble and estimator.model_id are mutually exclusive");
        if (!Identifier(ensemble.id) || names.contains(ensemble.id))
            return std::unexpected("estimator.ensemble.id must be a nonempty ASCII identifier distinct from all model IDs");
        if (ensemble.weights.size() < 2)
            return std::unexpected("estimator.ensemble.weights requires at least two models");
        for (const auto& [id, weight] : ensemble.weights) {
            if (!names.contains(id))
                return std::unexpected("unknown model in estimator.ensemble.weights: " + id);
            if (!std::isfinite(weight) || weight <= 0)
                return std::unexpected("estimator.ensemble.weights." + id + " must be finite and positive");
        }
    }
    if (settings.model_id && !names.contains(*settings.model_id))
        return std::unexpected("unknown estimator.model_id: " + *settings.model_id);
    return {};
}

}  // namespace te
