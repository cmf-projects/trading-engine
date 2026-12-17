#pragma once

#include <json-c/json.h>
#include <toml++/toml.hpp>

#include <filesystem>
#include <fstream>
#include <map>
#include <memory>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

namespace te::test::comparison {

using Row = std::map<std::string, std::string>;
using Rows = std::vector<Row>;

inline Rows ReadRows(const std::filesystem::path& file) {
    std::ifstream input(file);
    std::string line;
    if (!std::getline(input, line)) throw std::runtime_error("missing header in " + file.string());
    std::istringstream header(line);
    std::vector<std::string> names;
    for (std::string name; std::getline(header, name, '\t');) names.push_back(name);
    Rows rows;
    while (std::getline(input, line)) {
        auto& row = rows.emplace_back();
        std::istringstream fields(line + '\t');  // Keep empty trailing values.
        std::string value;
        for (const auto& name : names)
            if (!std::getline(fields, value, '\t') || !row.emplace(name, value).second)
                throw std::runtime_error("missing or duplicate field in " + file.string());
        if (std::getline(fields, value, '\t')) throw std::runtime_error("extra field in " + file.string());
    }
    if (!input.eof() || rows.empty()) throw std::runtime_error("empty or incomplete " + file.string());
    return rows;
}

inline std::string Manifest(const std::filesystem::path& file) {
    std::unique_ptr<json_object, decltype(&json_object_put)> manifest(json_object_from_file(file.c_str()), json_object_put);
    json_object* provenance = nullptr;
    if (!manifest || !json_object_object_get_ex(manifest.get(), "provenance", &provenance) ||
        !json_object_is_type(provenance, json_type_string))
        throw std::runtime_error("missing provenance in " + file.string());
    // EstimatorFeed writes revision and valuation tags before the effective TOML.
    std::string_view input(json_object_get_string(provenance));
    std::ostringstream normalized;
    while (input.starts_with("source_revision=") || input.starts_with("raw_iv_model=") ||
           input.starts_with("discount=") || input.starts_with("raw_rv_price=")) {
        const auto end = input.find('\n');
        if (end == input.npos) throw std::runtime_error("missing config in " + file.string());
        normalized << input.substr(0, end + 1);
        input.remove_prefix(end + 1);
    }
    auto config = toml::parse(input);
    if (config["run"]["task"] != "estimator") throw std::runtime_error("expected estimator run");
    // Expand adds a trading strategy to population slots even in research mode.
    // Keep the entire feed, clock, run mode and selected estimator settings.
    for (const auto* key : {"population_id", "slot_id", "uds_path", "strategy_name", "variant_name",
                            "strategy", "smile", "hedge_cost"})
        config.erase(key);
    config["run"].as_table()->erase("dump_dir");
    json_object_object_del(manifest.get(), "provenance");
    normalized << config << '\n' << json_object_to_json_string_ext(manifest.get(), JSON_C_TO_STRING_PLAIN);
    return normalized.str();
}

struct Journal {
    std::string manifest;
    Rows instruments, observations, forecasts, scores;
};

inline Journal Read(const std::filesystem::path& dir) {
    return {Manifest(dir / "manifest.json"), ReadRows(dir / "instruments.tsv"), ReadRows(dir / "observations.tsv"),
            ReadRows(dir / "forecasts.tsv"), ReadRows(dir / "scores.tsv")};
}

// A component's exchange symbol identifies it on a given tape. For IV the
// option_id is local. For RV the future_id is itself the exchange symbol.
using Index = std::map<std::string, Row>;

inline Index IndexRows(const Journal& journal) {
    Index result;
    std::map<std::string, std::string> symbols, observations, forecasts;
    const auto insert = [](auto& index, const std::string& key, const auto& value) {
        if (key.empty() || !index.emplace(key, value).second)
            throw std::runtime_error("empty or duplicate key " + key);
    };
    const auto instrument = journal.instruments.at(0).contains("option_id") ? "option_id" : "future_id";
    for (auto row : journal.instruments) {
        const auto id = row.at(instrument);
        const auto symbol = row.contains("symbol") ? row.at("symbol") : id;
        insert(symbols, id, symbol);
        row.erase(instrument);
        insert(result, "instrument\t" + symbol, row);
    }
    for (auto row : journal.observations) {
        auto& symbol = row.at(instrument);
        symbol = symbols.at(symbol);
        const auto key = symbol + '\t' + row.at("ts_ns");
        insert(observations, row.at("observation_id"), key);
        row.erase("observation_id");
        insert(result, "observation\t" + key, row);
    }
    for (auto row : journal.forecasts) {
        auto& symbol = row.at(instrument);
        symbol = symbols.at(symbol);
        const auto origin = symbol + '\t' + row.at("origin_ts_ns");
        if (observations.at(row.at("origin_observation_id")) != origin)
            throw std::runtime_error("wrong origin observation at " + origin);
        const auto key = origin + '\t' + row.at("horizon_seconds") + '\t' + row.at("target_ts_ns");
        insert(forecasts, row.at("forecast_id"), key);
        row.erase("forecast_id");
        row.erase("origin_observation_id");
        row.erase("forecast_compute_ns");
        insert(result, "forecast\t" + key, row);
    }
    for (auto row : journal.scores) {
        const auto& key = forecasts.at(row.at("forecast_id"));
        row.erase("forecast_id");
        auto& target = row.at("target_observation_id");
        if (!target.empty()) target = observations.at(target);
        insert(result, "score\t" + key, row);
    }
    if (journal.scores.size() != forecasts.size()) throw std::runtime_error("missing score");
    return result;
}

inline void Compare(const Journal& expected, const Journal& actual) {
    if (expected.manifest != actual.manifest) throw std::runtime_error("incompatible inputs or model settings");
    const auto lhs = IndexRows(expected);
    const auto rhs = IndexRows(actual);
    for (const auto& [key, row] : lhs) {
        const auto it = rhs.find(key);
        if (it == rhs.end()) throw std::runtime_error("missing row " + key);
        if (row != it->second) throw std::runtime_error("different values at " + key);
    }
    if (lhs.size() != rhs.size()) throw std::runtime_error("extra rows");
}

}  // namespace te::test::comparison
