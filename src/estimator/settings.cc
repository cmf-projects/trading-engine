#include "estimator/settings.hpp"

#include <algorithm>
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
    if (settings.sample_seconds <= 0 || settings.forecast_seconds <= 0 || settings.max_quote_age_seconds < 0)
        return std::unexpected("estimator sampling/forecast seconds must be positive and max quote age nonnegative");
    if (settings.forecast_seconds % settings.sample_seconds != 0)
        return std::unexpected("estimator forecast_seconds must be a multiple of sample_seconds");
    if (settings.horizons_seconds.empty() || settings.models.empty())
        return std::unexpected("estimator requires horizons and models");
    std::set<int> horizons;
    for (const int horizon : settings.horizons_seconds) {
        if (horizon <= 0 || !horizons.insert(horizon).second)
            return std::unexpected("estimator horizons must be positive and unique");
    }
    std::set<std::string> names;
    for (const auto& model : settings.models) {
        if (!Identifier(model.id) || !names.insert(model.id).second)
            return std::unexpected("estimator model IDs must be unique nonempty ASCII identifiers");
        if (model.kind != "persistence" && model.kind != "ewma" && model.kind != "rolling")
            return std::unexpected("unknown estimator model kind: " + model.kind);
        if (model.min_observations <= 0 || model.window_seconds <= 0 || model.half_life_seconds <= 0)
            return std::unexpected("estimator model parameters must be positive");
    }
    return {};
}

}  // namespace te
