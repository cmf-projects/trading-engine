#pragma once

#include <cstdint>
#include <expected>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace te {

struct RvTrainingPeriod {
    std::string future_id;
    int sample_seconds;
    std::uint64_t from_ns;
    std::uint64_t until_ns;
};

struct EstimatorModelSettings {
    std::string id;
    std::string kind = "persistence";
    int window_seconds = 3600;
    int half_life_seconds = 1800;
    int min_observations = kind == "surface_persistence" ? 1 : 2;
    int reversion_half_life_seconds = 1800;
    double garch_omega = 0;
    double garch_alpha = 0;
    double garch_beta = 0;
    std::vector<double> garch_alpha_lags{};
    std::vector<double> garch_beta_lags{};
    double egarch_omega = 0;
    double egarch_alpha = 0;
    double egarch_gamma = 0;
    double egarch_beta = 0;
    double heston_theta = 0;
    double heston_kappa = 0;
    double heston_relative_variance = -1;
    double hull_white_initial_variance = 0;
    double hull_white_xi = -1;
    double scott_theta = 0;
    double scott_kappa = 0;
    double scott_log_variance_var = -1;
    std::vector<int> har_windows_seconds{};
    std::map<int, std::vector<double>> har_coefficients{};
    std::optional<RvTrainingPeriod> training{};

    // Each adapter currently implements exactly one policy.
    [[nodiscard]] std::string_view GapPolicyName() const {
        return kind == "fast_slow" ? "hold" : "reset";
    }
};

struct EnsembleSettings {
    std::string id;
    std::map<std::string, double> weights;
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
    std::string target = "iv";
    // fit_rv retains the catalog. Executable slots keep only the selected models.
    std::optional<std::string> model_id{};
    std::string start = "cold";
    std::string learning = "frozen";
    std::string checkpoint_in{}, checkpoint_out{};
    std::optional<EnsembleSettings> ensemble{};
    std::vector<double> surface_k{-0.10, -0.05, 0, 0.05, 0.10};
};

[[nodiscard]] constexpr bool UsesRvQuasiLikelihood(std::string_view kind) {
    return kind == "garch11" || kind == "garch" || kind == "egarch11" ||
           kind == "heston" || kind == "hull_white" || kind == "scott";
}

[[nodiscard]] std::expected<void, std::string> ValidateEstimatorSettings(const EstimatorSettings&);

}  // namespace te
