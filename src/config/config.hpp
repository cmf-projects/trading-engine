#pragma once

#include <cstdint>
#include <string>

namespace te {

struct Config {
    std::string uds_path;
    std::string population_id;
    // Legacy single-dataset path; feed runs require fut_dataset + opt_dataset.
    std::string dataset;
    // Future and option deliveries. Both required to open a feed.
    std::string fut_dataset;
    std::string opt_dataset;
    std::string class_code = "TQBR";
    std::string sec_code = "SBER";
    std::string tick_size = "0.01";
    std::uint64_t md_lag_ns = 60'000'000;
    std::uint64_t delta_ns = 30'000'000;
    std::int64_t step_ns = 100'000'000;
    std::string impact_lambda = "1e-15";
};

// Reads uds_path and population_id. The feed keys are optional and keep the
// defaults in Config. Throws std::runtime_error when the file is missing, a
// required key is absent, or population_id is not [A-Za-z0-9_-]+.
[[nodiscard]] Config LoadConfig(const std::string& path);

}  // namespace te
