#pragma once

#include <expected>
#include <string>
#include <vector>

namespace te {

// These models estimate option IV levels, not underlying realized variance.
struct EstimatorModelSettings {
    std::string id;
    std::string kind = "persistence";
    int window_seconds = 3600;
    int half_life_seconds = 1800;
    int min_observations = 2;
};

struct EstimatorSettings {
    bool enabled = false;
    int sample_seconds = 60;
    int forecast_seconds = 60;
    int max_quote_age_seconds = 120;
    std::vector<int> horizons_seconds{300, 900, 1800};
    std::vector<EstimatorModelSettings> models{
        {.id = "persistence", .kind = "persistence", .min_observations = 1},
        {.id = "ewma_30m", .kind = "ewma"},
        {.id = "rolling_60m", .kind = "rolling"},
    };
};

[[nodiscard]] std::expected<void, std::string> ValidateEstimatorSettings(const EstimatorSettings&);

}  // namespace te
