#pragma once
#include <cstdint>
#include <string>
#include <iosfwd>
#include <toml++/toml.hpp>

namespace te {
struct DynamicsOptions {
    std::string mode = "disabled", model_path = "smile_dynamics.json";
    double initial_alpha = 0, initial_beta = 0, forgetting_factor = 0.99;
    double alpha_min = -3, alpha_max = 3, beta_min = -5, beta_max = 5;
    double prior_variance = 4, variance_floor = 1e-8, min_return = 1e-5;
    double max_condition = 1e7, max_standard_error = 1;
    int min_strikes = 3, min_observations = 30;
    std::int64_t max_gap_ns = 300'000'000'000;
};
struct SmileSettings {
    std::string approximation = "spline", greeks_mode = "market";
    DynamicsOptions dynamics;
    int svi_grid_points = 500, svi_max_iterations = 120;
    double svi_variance_floor = 1e-12, svi_epsilon = 1e-9, svi_max_iv_error = 0.05;
    std::int64_t svi_max_quote_age_ns = 60'000'000'000ULL;
};
SmileSettings ReadSmileSettings(const toml::table& root);
void WriteSmileSettings(std::ostream&, const SmileSettings&);
void ValidateSmileSettings(const SmileSettings&);
} // namespace te
