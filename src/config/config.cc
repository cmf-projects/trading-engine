#include "config/config.hpp"

#include <toml++/toml.hpp>

#include <cstdint>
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

[[nodiscard]] std::string OptionalString(const toml::table& table, const char* key,
                                        const std::string& fallback) {
    if (!table.contains(key)) {
        return fallback;
    }
    return RequiredString(table, key);
}

[[nodiscard]] std::int64_t OptionalI64(const toml::table& table, const char* key,
                                       std::int64_t fallback) {
    if (!table.contains(key)) {
        return fallback;
    }
    const auto value = table[key].value<std::int64_t>();
    if (!value) {
        throw std::runtime_error(std::string("toml: ") + key + " must be an integer");
    }
    return *value;
}

[[nodiscard]] std::uint64_t OptionalU64(const toml::table& table, const char* key,
                                        std::uint64_t fallback) {
    const std::int64_t value = OptionalI64(table, key, static_cast<std::int64_t>(fallback));
    if (value < 0) {
        throw std::runtime_error(std::string("toml: ") + key + " must be >= 0");
    }
    return static_cast<std::uint64_t>(value);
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
    cfg.dataset = OptionalString(table, "dataset", cfg.dataset);
    cfg.fut_dataset = OptionalString(table, "fut_dataset", cfg.fut_dataset);
    cfg.opt_dataset = OptionalString(table, "opt_dataset", cfg.opt_dataset);
    cfg.class_code = OptionalString(table, "class_code", cfg.class_code);
    cfg.sec_code = OptionalString(table, "sec_code", cfg.sec_code);
    cfg.tick_size = OptionalString(table, "tick_size", cfg.tick_size);
    cfg.md_lag_ns = OptionalU64(table, "md_lag_ns", cfg.md_lag_ns);
    cfg.delta_ns = OptionalU64(table, "delta_ns", cfg.delta_ns);
    cfg.step_ns = OptionalI64(table, "step_ns", cfg.step_ns);
    cfg.impact_lambda = OptionalString(table, "impact_lambda", cfg.impact_lambda);
    if (cfg.delta_ns < 1) {
        throw std::runtime_error("toml: delta_ns must be >= 1");
    }
    return cfg;
}

}  // namespace te
