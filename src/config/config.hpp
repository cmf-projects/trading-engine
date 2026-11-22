#pragma once

#include <string>

namespace te {

struct Config {
    std::string uds_path;
    std::string population_id;
};

// Reads both keys from a TOML file. Throws std::runtime_error when the file
// is missing, a key is absent, or population_id is not [A-Za-z0-9_-]+.
[[nodiscard]] Config LoadConfig(const std::string& path);

}  // namespace te
