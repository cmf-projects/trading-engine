#include "config/config.hpp"

#include <toml++/toml.hpp>

#include <filesystem>
#include <stdexcept>
#include <string>

namespace te {
namespace {

[[nodiscard]] bool IsPopulationId(const std::string& id) {
    if (id.empty()) {
        return false;
    }
    for (const char c : id) {
        const bool ok = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
                        (c >= '0' && c <= '9') || c == '_' || c == '-';
        if (!ok) {
            return false;
        }
    }
    return true;
}

[[nodiscard]] std::string RequiredString(const toml::table& table, const char* key) {
    const auto* value = table[key].as_string();
    if (value == nullptr || value->get().empty()) {
        throw std::runtime_error(std::string("toml: ") + key + " must be a non-empty string");
    }
    return value->get();
}

}  // namespace

Config LoadConfig(const std::string& path) {
    if (!std::filesystem::exists(path)) {
        throw std::runtime_error(path + ": config file not found");
    }

    toml::table table;
    try {
        table = toml::parse_file(path);
    } catch (const toml::parse_error& ex) {
        throw std::runtime_error(path + ": " + std::string(ex.description()));
    }

    Config cfg;
    cfg.uds_path = RequiredString(table, "uds_path");
    cfg.population_id = RequiredString(table, "population_id");
    if (!IsPopulationId(cfg.population_id)) {
        throw std::runtime_error("toml: population_id must match [A-Za-z0-9_-]+");
    }
    return cfg;
}

}  // namespace te
