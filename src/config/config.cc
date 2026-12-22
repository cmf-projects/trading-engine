#include "config/config_table.hpp"

#include <toml++/toml.hpp>

#include <algorithm>
#include <bit>
#include <cmath>
#include <charconv>
#include <type_traits>
#include <cstdint>
#include <filesystem>
#include <limits>
#include <ostream>
#include <stdexcept>
#include <string>

namespace te {
namespace detail {

[[nodiscard]] bool IsIdentifier(const std::string& id) {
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

std::uint32_t ReadSlotId(const toml::table& table) {
    const auto* value = table["slot_id"].as_integer();
    if (!value || value->get() <= 0 || value->get() > std::numeric_limits<std::uint32_t>::max()) {
        throw std::runtime_error("slot_id must be a positive uint32 integer");
    }
    return static_cast<std::uint32_t>(value->get());
}

}  // namespace detail
namespace {

std::optional<double> StrategyNumber(const auto& node) {
    if (const auto* integer = node.as_integer()) {
        const auto value = integer->get();
        const auto bits = static_cast<std::uint64_t>(value);
        const auto magnitude = value < 0 ? -bits : bits;
        // A large integer can still fit exactly when its low bits are zero.
        if (std::bit_width(magnitude) > std::numeric_limits<double>::digits + std::countr_zero(magnitude))
            return std::nullopt;
        return static_cast<double>(value);
    }
    const auto* real = node.as_floating_point();
    if (!real || !std::isfinite(real->get())) return std::nullopt;
    return real->get();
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

void ReadMarketTime(const toml::table& root, Config& cfg) {
    auto& clock = cfg.market_time;
    if (cfg.class_code == "XEUR" && (cfg.sec_code == "FCEU" || cfg.sec_code == "EUCO")) {
        clock = {"Europe/Berlin", 60, 1380, 960, 900, true, 252, {}, 900, 900, {}, {}};
    }
    if (root.contains("market_time")) {
        const auto* table = root["market_time"].as_table();
        if (!table) {
            throw std::runtime_error("market_time must be a table");
        }
        clock.timezone = OptionalString(*table, "timezone", clock.timezone);
        const auto minute = [&](const char* key, int fallback) {
            const auto value = OptionalI64(*table, key, fallback);
            if (value < 0 || value > 1440) {
                throw std::runtime_error(std::string("invalid market_time.") + key);
            }
            return static_cast<int>(value);
        };
        clock.open_minute = minute("open_minute", clock.open_minute);
        clock.close_minute = minute("close_minute", clock.close_minute);
        if (table->contains("option_open_minute")) {
            clock.option_open_minute = minute("option_open_minute", clock.open_minute);
        }
        if (table->contains("option_close_minute")) {
            clock.option_close_minute = minute("option_close_minute", clock.close_minute);
        }
        clock.option_expiry_minute = minute("option_expiry_minute", clock.option_expiry_minute);
        clock.future_expiry_minute = minute("future_expiry_minute", clock.future_expiry_minute);
        if (table->contains("option_last_trade_minute")) {
            clock.option_last_trade_minute = minute("option_last_trade_minute", clock.option_expiry_minute);
        }
        if (table->contains("future_last_trade_minute")) {
            clock.future_last_trade_minute = minute("future_last_trade_minute", clock.future_expiry_minute);
        }
        if (table->contains("weekdays_only")) {
            const auto* value = (*table)["weekdays_only"].as_boolean();
            if (!value) throw std::runtime_error("market_time.weekdays_only must be boolean");
            clock.weekdays_only = value->get();
        }
        if (table->contains("sessions_per_year")) {
            const auto value = (*table)["sessions_per_year"].value<double>();
            if (!value) throw std::runtime_error("market_time.sessions_per_year must be numeric");
            clock.sessions_per_year = *value;
        }
        if (table->contains("closed_dates")) {
            const auto* dates = (*table)["closed_dates"].as_array();
            if (!dates) throw std::runtime_error("market_time.closed_dates must be an array");
            for (const auto& date : *dates) {
                const auto* value = date.as_integer();
                if (!value || value->get() < 19700101 || value->get() > 99991231) {
                    throw std::runtime_error("invalid market_time.closed_dates entry");
                }
                clock.closed_dates.push_back(static_cast<int>(value->get()));
            }
        }
    }
    MarketTime{}.Configure(clock);
}

void ReadHedgeCost(const toml::table& root, HedgeCostSettings& cfg) {
    if (!root.contains("hedge_cost")) return;
    const auto* table = root["hedge_cost"].as_table();
    if (!table) throw std::runtime_error("hedge_cost must be a table");
    if (const auto enabled = (*table)["enabled"]; enabled) {
        if (!enabled.is_boolean()) throw std::runtime_error("hedge_cost.enabled must be boolean");
        cfg.enabled = enabled.as_boolean()->get();
    }
    const auto method = OptionalString(*table, "method", "analytical");
    if (method == "monte_carlo") cfg.method = HedgeCostMethod::MonteCarlo;
    else if (method == "fast_monte_carlo") cfg.method = HedgeCostMethod::FastMonteCarlo;
    else if (method != "analytical") throw std::runtime_error("unknown hedge_cost.method");
    if (!table->contains("monte_carlo")) return;
    const auto* mc = (*table)["monte_carlo"].as_table();
    if (!mc) throw std::runtime_error("hedge_cost.monte_carlo must be a table");
    const auto positive_int = [&](const char* key, int fallback) {
        if (!mc->contains(key)) return fallback;
        const auto* v = (*mc)[key].as_integer();
        if (!v || v->get() <= 0 || v->get() > std::numeric_limits<int>::max())
            throw std::runtime_error(std::string("expected positive integer for monte_carlo.") + key);
        return static_cast<int>(v->get());
    };
    cfg.paths = positive_int("paths", cfg.paths);
    cfg.time_step_seconds = positive_int("time_step_seconds", cfg.time_step_seconds);
    if (mc->contains("seed")) {
        const auto* seed = (*mc)["seed"].as_integer();
        if (!seed || seed->get() < 0) throw std::runtime_error("monte_carlo.seed must be a non-negative integer");
        cfg.seed = static_cast<std::uint64_t>(seed->get());
    }
}

void EstimatorKeys(const toml::table& table, std::initializer_list<std::string_view> allowed,
                   std::string_view path) {
    for (const auto& [key, value] : table) {
        if (std::find(allowed.begin(), allowed.end(), key.str()) == allowed.end())
            throw std::runtime_error("unknown field " + std::string(path) + "." + std::string(key.str()));
    }
}

template <typename T, typename Node>
std::vector<T> EstimatorArray(const Node& node, std::string_view key) {
    const auto failure = [&] { return std::runtime_error("estimator." + std::string(key) + " must be an array of valid numbers"); };
    const auto* array = node.as_array();
    if (!array) throw failure();
    std::vector<T> result;
    for (const auto& item : *array) {
        const auto value = item.template value<T>();
        if constexpr (std::is_integral_v<T>) {
            if (!item.is_integer() || !value) throw failure();
        } else {
            if (!item.is_number() || !value || !std::isfinite(*value)) throw failure();
        }
        result.push_back(*value);
    }
    return result;
}

template <typename T>
toml::array EstimatorArray(const std::vector<T>& values) {
    toml::array array;
    for (const auto value : values) array.push_back(value);
    return array;
}

EnsembleSettings ReadEnsemble(const toml::table& estimator) {
    const auto* table = estimator["ensemble"].as_table();
    if (!table) throw std::runtime_error("estimator.ensemble must be a table");
    EstimatorKeys(*table, {"id", "weights"}, "estimator.ensemble");
    const auto* id = (*table)["id"].as_string();
    if (!id) throw std::runtime_error("estimator.ensemble.id must be a string");
    const auto* weights = (*table)["weights"].as_table();
    if (!weights) throw std::runtime_error("estimator.ensemble.weights must be a table");
    EnsembleSettings result{id->get(), {}};
    for (const auto& [model, node] : *weights) {
        const auto weight = node.value<double>();
        if (!node.is_number() || !weight)
            throw std::runtime_error("estimator.ensemble.weights." + std::string(model.str()) + " must be a number");
        result.weights.emplace(model.str(), *weight);
    }
    return result;
}

void ReadEstimator(const toml::table& root, EstimatorSettings& settings) {
    if (!root.contains("estimator")) return;
    const auto* table = root["estimator"].as_table();
    if (!table) throw std::runtime_error("estimator must be a table");
    EstimatorKeys(*table, {"enabled", "sample_seconds", "forecast_seconds", "max_quote_age_seconds",
                           "horizons_seconds", "models", "model_id", "target", "start", "learning",
                           "checkpoint_in", "checkpoint_out", "ensemble", "surface_k"}, "estimator");
    settings.start = OptionalString(*table, "start", settings.start);
    settings.learning = OptionalString(*table, "learning", settings.learning);
    settings.checkpoint_in = OptionalString(*table, "checkpoint_in", {});
    settings.checkpoint_out = OptionalString(*table, "checkpoint_out", {});
    settings.target = OptionalString(*table, "target", settings.target);
    if (table->contains("model_id")) settings.model_id = RequiredString(*table, "model_id");
    if (table->contains("ensemble")) settings.ensemble = ReadEnsemble(*table);
    if (table->contains("surface_k")) {
        if (settings.target != "surface") throw std::runtime_error("estimator.surface_k requires target = surface");
        settings.surface_k = EstimatorArray<double>((*table)["surface_k"], "surface_k");
    }
    if (settings.target == "surface") {
        settings.models = {{.id = "surface_persistence", .kind = "surface_persistence"}};
    } else if (settings.target == "rv") {
        settings.models = {
            {.id = "rolling_60m", .kind = "rolling", .min_observations = 15},
            {.id = "ewma_30m", .kind = "ewma", .min_observations = 15},
        };
    }
    if (const auto enabled = (*table)["enabled"]; enabled) {
        if (!enabled.is_boolean()) throw std::runtime_error("estimator.enabled must be boolean");
        settings.enabled = enabled.as_boolean()->get();
    }
    // Parsing checks TOML shape and representability. Domain rules are shared
    // with programmatic callers through ValidateEstimatorSettings in ReadRun.
    const auto integer = [](const toml::table& input, const char* key, int fallback) {
        if (!input.contains(key)) return fallback;
        const auto value = input[key].value<int>();
        if (!input[key].is_integer() || !value)
            throw std::runtime_error(std::string("estimator.") + key + " must be an integer within range");
        return *value;
    };
    settings.sample_seconds = integer(*table, "sample_seconds", settings.sample_seconds);
    settings.forecast_seconds = integer(*table, "forecast_seconds", settings.forecast_seconds);
    settings.max_quote_age_seconds = integer(*table, "max_quote_age_seconds", settings.max_quote_age_seconds);
    if (table->contains("horizons_seconds"))
        settings.horizons_seconds = EstimatorArray<int>((*table)["horizons_seconds"], "horizons_seconds");
    if (table->contains("models")) {
        const auto* models = (*table)["models"].as_array();
        if (!models) throw std::runtime_error("estimator.models must be an array of tables");
        settings.models.clear();
        for (const auto& item : *models) {
            const auto* model = item.as_table();
            if (!model) throw std::runtime_error("estimator.models entries must be tables");
            EstimatorKeys(*model, {"id", "kind", "gap_policy", "window_seconds", "half_life_seconds",
                                   "min_observations", "reversion_half_life_seconds",
                                   "garch_omega", "garch_alpha", "garch_beta", "garch_alpha_lags", "garch_beta_lags",
                                   "egarch_omega", "egarch_alpha", "egarch_gamma", "egarch_beta",
                                   "heston_theta", "heston_kappa", "heston_relative_variance",
                                   "hull_white_initial_variance", "hull_white_xi",
                                   "scott_theta", "scott_kappa", "scott_log_variance_var",
                                   "har_windows_seconds", "har_coefficients", "training"}, "estimator.models");
            const auto number = [&](const char* key, double fallback) {
                if (!model->contains(key)) return fallback;
                const auto node = (*model)[key];
                const auto value = node.value<double>();
                if (!node.is_number() || !value || !std::isfinite(*value))
                    throw std::runtime_error(std::string("estimator.models.") + key + " must be a finite number");
                return *value;
            };
            EstimatorModelSettings value{.id = RequiredString(*model, "id"), .kind = RequiredString(*model, "kind")};
            if (model->contains("gap_policy") && RequiredString(*model, "gap_policy") != value.GapPolicyName())
                throw std::runtime_error("estimator model " + value.id + " requires gap_policy = " +
                                         std::string(value.GapPolicyName()));
            value.window_seconds = integer(*model, "window_seconds", value.window_seconds);
            value.half_life_seconds = integer(*model, "half_life_seconds", value.half_life_seconds);
            value.min_observations = integer(*model, "min_observations", value.min_observations);
            value.reversion_half_life_seconds = integer(
                *model, "reversion_half_life_seconds", value.reversion_half_life_seconds);
            value.garch_omega = number("garch_omega", value.garch_omega);
            value.garch_alpha = number("garch_alpha", value.garch_alpha);
            value.garch_beta = number("garch_beta", value.garch_beta);
            if (model->contains("garch_alpha_lags"))
                value.garch_alpha_lags = EstimatorArray<double>((*model)["garch_alpha_lags"], "models.garch_alpha_lags");
            if (model->contains("garch_beta_lags"))
                value.garch_beta_lags = EstimatorArray<double>((*model)["garch_beta_lags"], "models.garch_beta_lags");
            value.egarch_omega = number("egarch_omega", value.egarch_omega);
            value.egarch_alpha = number("egarch_alpha", value.egarch_alpha);
            value.egarch_gamma = number("egarch_gamma", value.egarch_gamma);
            value.egarch_beta = number("egarch_beta", value.egarch_beta);
            value.heston_theta = number("heston_theta", value.heston_theta);
            value.heston_kappa = number("heston_kappa", value.heston_kappa);
            value.heston_relative_variance = number("heston_relative_variance", value.heston_relative_variance);
            value.hull_white_initial_variance = number("hull_white_initial_variance", value.hull_white_initial_variance);
            value.hull_white_xi = number("hull_white_xi", value.hull_white_xi);
            value.scott_theta = number("scott_theta", value.scott_theta);
            value.scott_kappa = number("scott_kappa", value.scott_kappa);
            value.scott_log_variance_var = number("scott_log_variance_var", value.scott_log_variance_var);
            if (model->contains("har_windows_seconds"))
                value.har_windows_seconds = EstimatorArray<int>((*model)["har_windows_seconds"], "models.har_windows_seconds");
            if (model->contains("har_coefficients")) {
                const auto* coefficients = (*model)["har_coefficients"].as_table();
                if (!coefficients) throw std::runtime_error("estimator.models.har_coefficients must be a table");
                for (const auto& [key, weights] : *coefficients) {
                    int horizon = 0;
                    const auto name = key.str();
                    const auto [end, code] = std::from_chars(name.data(), name.data() + name.size(), horizon);
                    if (code != std::errc{} || end != name.data() + name.size() || std::to_string(horizon) != name)
                        throw std::runtime_error("estimator.models.har_coefficients keys must be integer horizons in seconds");
                    value.har_coefficients.emplace(horizon, EstimatorArray<double>(weights, "models.har_coefficients"));
                }
            }
            if (model->contains("training")) {
                const auto* period = (*model)["training"].as_table();
                if (!period) throw std::runtime_error("estimator.models.training must be a table");
                EstimatorKeys(*period, {"future_id", "sample_seconds", "from_ns", "until_ns"}, "estimator.models.training");
                value.training = RvTrainingPeriod{RequiredString(*period, "future_id"), integer(*period, "sample_seconds", 0),
                    OptionalU64(*period, "from_ns", 0), OptionalU64(*period, "until_ns", 0)};
            }
            settings.models.push_back(std::move(value));
        }
    }
}

toml::table EstimatorTable(const EstimatorSettings& settings) {
    toml::array models;
    for (const auto& model : settings.models) {
        toml::table entry{{"id", model.id}, {"kind", model.kind}, {"gap_policy", model.GapPolicyName()},
            {"window_seconds", model.window_seconds}, {"half_life_seconds", model.half_life_seconds},
            {"min_observations", model.min_observations},
            {"reversion_half_life_seconds", model.reversion_half_life_seconds}};
        if (model.kind == "garch11") {
            entry.insert("garch_omega", model.garch_omega);
            entry.insert("garch_alpha", model.garch_alpha);
            entry.insert("garch_beta", model.garch_beta);
        } else if (model.kind == "garch") {
            entry.insert("garch_omega", model.garch_omega);
            entry.insert("garch_alpha_lags", EstimatorArray(model.garch_alpha_lags));
            entry.insert("garch_beta_lags", EstimatorArray(model.garch_beta_lags));
        } else if (model.kind == "egarch11") {
            entry.insert("egarch_omega", model.egarch_omega);
            entry.insert("egarch_alpha", model.egarch_alpha);
            entry.insert("egarch_gamma", model.egarch_gamma);
            entry.insert("egarch_beta", model.egarch_beta);
        } else if (model.kind == "heston") {
            entry.insert("heston_theta", model.heston_theta);
            entry.insert("heston_kappa", model.heston_kappa);
            entry.insert("heston_relative_variance", model.heston_relative_variance);
        } else if (model.kind == "hull_white") {
            entry.insert("hull_white_initial_variance", model.hull_white_initial_variance);
            entry.insert("hull_white_xi", model.hull_white_xi);
        } else if (model.kind == "scott") {
            entry.insert("scott_theta", model.scott_theta);
            entry.insert("scott_kappa", model.scott_kappa);
            entry.insert("scott_log_variance_var", model.scott_log_variance_var);
        } else if (model.kind == "har") {
            entry.insert("har_windows_seconds", EstimatorArray(model.har_windows_seconds));
            toml::table coefficients;
            for (const auto& [horizon, weights] : model.har_coefficients)
                coefficients.insert(std::to_string(horizon), EstimatorArray(weights));
            entry.insert("har_coefficients", std::move(coefficients));
        }
        if (model.training) {
            const auto& period = *model.training;
            entry.insert("training", toml::table{{"future_id", period.future_id}, {"sample_seconds", period.sample_seconds},
                {"from_ns", static_cast<std::int64_t>(period.from_ns)}, {"until_ns", static_cast<std::int64_t>(period.until_ns)}});
        }
        models.push_back(std::move(entry));
    }
    toml::table table{{"enabled", settings.enabled}, {"target", settings.target},
        {"sample_seconds", settings.sample_seconds},
        {"forecast_seconds", settings.forecast_seconds}, {"max_quote_age_seconds", settings.max_quote_age_seconds},
        {"horizons_seconds", EstimatorArray(settings.horizons_seconds)}, {"models", std::move(models)}};
    if (settings.target == "surface") table.insert("surface_k", EstimatorArray(settings.surface_k));
    if (settings.model_id) table.insert("model_id", *settings.model_id);
    if (settings.ensemble) {
        toml::table weights;
        for (const auto& [id, weight] : settings.ensemble->weights) weights.insert(id, weight);
        table.insert("ensemble", toml::table{{"id", settings.ensemble->id}, {"weights", std::move(weights)}});
    }
    table.insert("start", settings.start);
    table.insert("learning", settings.learning);
    if (!settings.checkpoint_in.empty()) table.insert("checkpoint_in", settings.checkpoint_in);
    if (!settings.checkpoint_out.empty()) table.insert("checkpoint_out", settings.checkpoint_out);
    return table;
}

void ReadRun(const toml::table& root, Config& cfg) {
    if (root.contains("run")) {
        const auto* run = root["run"].as_table();
        if (!run) throw std::runtime_error("run must be a table");
        EstimatorKeys(*run, {"task", "mode", "dump_dir", "workers"}, "run");
        cfg.run_task = OptionalString(*run, "task", cfg.run_task);
        cfg.strategy_mode = OptionalString(*run, "mode", cfg.strategy_mode);
        cfg.dump_dir = OptionalString(*run, "dump_dir", cfg.dump_dir);
        if (run->contains("workers") && (!(*run)["workers"].is_integer() || !(*run)["workers"].value<std::uint32_t>()))
            throw std::runtime_error("run.workers must be an integer between 0 and 4294967295");
        if (cfg.strategy_mode != "train" && cfg.strategy_mode != "frozen" && cfg.strategy_mode != "adaptive")
            throw std::runtime_error("run.mode must be train, frozen or adaptive");
    }
    if (cfg.run_task != "strategy" && cfg.run_task != "estimator")
        throw std::runtime_error("run.task must be strategy or estimator");
    const auto& dynamics = cfg.smile.dynamics.mode;
    if (cfg.run_task == "strategy" && cfg.strategy_mode == "frozen" &&
        (dynamics == "train" || dynamics == "adaptive")) {
        const std::string source = root["run"]["mode"] ? "run.mode" : "strategy.mode";
        throw std::runtime_error(source + "=frozen conflicts with smile.dynamics.mode=" + dynamics +
                                 ". Use frozen or disabled for smile.dynamics.mode");
    }
    ReadEstimator(root, cfg.estimator);
    if (cfg.run_task != "estimator" && cfg.estimator.target == "surface")
        throw std::runtime_error("target = surface requires run.task = estimator");
    if (cfg.run_task != "estimator" && cfg.estimator.ensemble)
        throw std::runtime_error("estimator.ensemble requires run.task = estimator");
    if (cfg.run_task != "estimator" && (!cfg.estimator.checkpoint_in.empty() || !cfg.estimator.checkpoint_out.empty()))
        throw std::runtime_error("estimator checkpoints require run.task = estimator");
    if (cfg.run_task == "estimator") {
        cfg.estimator.enabled = true;
        if (!cfg.estimator.model_id && !cfg.estimator.ensemble) {
            if (!root["estimator"]["models"] || cfg.estimator.models.size() == 1)
                cfg.estimator.model_id = cfg.estimator.models.front().id;
        }
    }
    if (const auto status = ValidateEstimatorSettings(cfg.estimator); !status)
        throw std::runtime_error(status.error());
}

}  // namespace

toml::table detail::ReadToml(const std::string& path) {
    if (!std::filesystem::exists(path)) {
        throw std::runtime_error(path + ": config file not found");
    }

    try {
        return toml::parse_file(path);
    } catch (const toml::parse_error& ex) {
        throw std::runtime_error(path + ": " + std::string(ex.description()));
    }
}

Config detail::ParseConfig(const toml::table& table) {
    Config cfg;
    if (table.contains("slot_id")) cfg.slot_id = ReadSlotId(table);
    cfg.strategy_name = OptionalString(table, "strategy_name", {});
    cfg.variant_name = OptionalString(table, "variant_name", {});
    ReadHedgeCost(table, cfg.hedge_cost);
    cfg.smile = ReadSmileSettings(table);
    cfg.uds_path = RequiredString(table, "uds_path");
    cfg.population_id = RequiredString(table, "population_id");
    if (!IsIdentifier(cfg.population_id)) {
        throw std::runtime_error("toml: population_id must match [A-Za-z0-9_-]+");
    }
    cfg.dataset = OptionalString(table, "dataset", cfg.dataset);
    cfg.fut_dataset = OptionalString(table, "fut_dataset", cfg.fut_dataset);
    cfg.opt_dataset = OptionalString(table, "opt_dataset", cfg.opt_dataset);
    cfg.class_code = OptionalString(table, "class_code", cfg.class_code);
    cfg.sec_code = OptionalString(table, "sec_code", cfg.sec_code);
    ReadMarketTime(table, cfg);
    cfg.tick_size = OptionalString(table, "tick_size", cfg.tick_size);
    if (const auto mode = table["source_timestamps"]) {
        if (!mode.is_boolean()) throw std::runtime_error("source_timestamps must be boolean");
        cfg.source_timestamps = *mode.value<bool>();
    }
    cfg.md_lag_ns = OptionalU64(table, "md_lag_ns", cfg.md_lag_ns);
    cfg.delta_ns = OptionalU64(table, "delta_ns", cfg.delta_ns);
    cfg.step_ns = OptionalI64(table, "step_ns", cfg.step_ns);
    cfg.impact_lambda = OptionalString(table, "impact_lambda", cfg.impact_lambda);
    if (cfg.delta_ns < 1) {
        throw std::runtime_error("toml: delta_ns must be >= 1");
    }
    if (const toml::table* strategy = table["strategy"].as_table()) {
        cfg.has_strategy = true;
        if (const auto* mode = (*strategy)["mode"].as_string()) {
            cfg.strategy_mode = mode->get();
        }
        const auto number = [&](const char* key, double& slot) {
            const auto node = (*strategy)[key];
            if (!node) return;
            const auto value = StrategyNumber(node);
            if (!value) {
                throw std::runtime_error(std::string("strategy.") + key + " must be a finite number representable as double");
            }
            slot = *value;
        };
        const auto integer = [](const toml::table& section, const char* key, int& slot, const char* prefix = "strategy.") {
            const auto node = section[key];
            if (!node) return;
            const auto value = node.is_integer() ? node.value<int>() : std::nullopt;
            if (!value) {
                throw std::runtime_error(std::string(prefix) + key + " must be an integer within range");
            }
            slot = *value;
        };
        if (const auto setting = (*strategy)["allow_reduce_on_invalid_smile"]; setting) {
            const auto* enabled = setting.as_boolean();
            if (!enabled) {
                throw std::runtime_error("toml: strategy.allow_reduce_on_invalid_smile must be a boolean");
            }
            cfg.allow_reduce_on_invalid_smile = enabled->get();
        }
        const auto entry = OptionalString(*strategy, "entry_mode", "iv_gap");
        if (entry == "expected_pnl") {
            cfg.entry_mode = EntryMode::ExpectedPnl;
        } else if (entry != "iv_gap") {
            throw std::runtime_error("toml: entry_mode must be iv_gap or expected_pnl");
        }
        if (strategy->contains("entry_allocation") && strategy->contains("staged_entry")) {
            throw std::runtime_error("toml: entry_allocation and staged_entry cannot be used together");
        }
        const auto allocation = OptionalString(*strategy, "entry_allocation", "single");
        if (allocation == "staged") {
            cfg.entry_allocation = EntryAllocation::Staged;
        } else if (allocation == "portfolio") {
            cfg.entry_allocation = EntryAllocation::Portfolio;
        } else if (allocation != "single") {
            throw std::runtime_error("toml: entry_allocation must be single, staged, or portfolio");
        }
        if (const auto setting = (*strategy)["staged_entry"]; setting) {
            const auto* enabled = setting.as_boolean();
            if (!enabled || (enabled->get() && cfg.entry_mode != EntryMode::ExpectedPnl)) {
                throw std::runtime_error("toml: staged_entry must be a boolean and requires expected_pnl when enabled");
            }
            if (enabled->get()) {
                cfg.entry_allocation = EntryAllocation::Staged;
            }
        }
        if (cfg.entry_allocation != EntryAllocation::Single && cfg.entry_mode != EntryMode::ExpectedPnl) {
            throw std::runtime_error("toml: entry_allocation staged or portfolio requires entry_mode expected_pnl");
        }
        if (strategy->contains("holding_seconds") || cfg.entry_mode == EntryMode::ExpectedPnl) {
            number("holding_seconds", cfg.holding_seconds);
            if (!std::isfinite(cfg.holding_seconds) || cfg.holding_seconds <= 0) {
                throw std::runtime_error("toml: holding_seconds must be explicit, finite and positive");
            }
        }
        const auto exit = OptionalString(*strategy, "exit_mode", "iv_gap");
        if (exit == "hold_vs_close" && cfg.entry_mode == EntryMode::ExpectedPnl) {
            cfg.exit_mode = ExitMode::HoldVsClose;
        } else if (exit == "hold_vs_close") {
            throw std::runtime_error("toml: exit_mode hold_vs_close requires entry_mode expected_pnl");
        } else if (exit != "iv_gap") {
            throw std::runtime_error("toml: exit_mode must be iv_gap or hold_vs_close");
        }
        if (strategy->contains("portfolio_management")) {
            const auto management = OptionalString(*strategy, "portfolio_management", "episode");
            if (cfg.entry_allocation != EntryAllocation::Portfolio) {
                throw std::runtime_error("toml: portfolio_management requires entry_allocation portfolio");
            }
            if (management == "rebalance" && cfg.exit_mode == ExitMode::HoldVsClose) {
                cfg.portfolio_management = PortfolioManagement::Rebalance;
            } else if (management == "rebalance") {
                throw std::runtime_error("toml: portfolio_management rebalance requires exit_mode hold_vs_close");
            } else if (management != "episode") {
                throw std::runtime_error("toml: portfolio_management must be episode or rebalance");
            }
        }
        if (const auto setting = (*strategy)["portfolio_rolling_exit"]; setting) {
            const auto* enabled = setting.as_boolean();
            if (!enabled || (enabled->get() && (cfg.entry_allocation != EntryAllocation::Portfolio ||
                cfg.portfolio_management != PortfolioManagement::Episode || cfg.exit_mode != ExitMode::HoldVsClose))) {
                throw std::runtime_error("toml: portfolio_rolling_exit must be a boolean and requires portfolio episode and hold_vs_close when enabled");
            }
            cfg.portfolio_rolling_exit = enabled->get();
        }
        if (const auto setting = (*strategy)["portfolio_adaptive_exit"]; setting) {
            const auto* enabled = setting.as_boolean();
            if (!enabled || (enabled->get() && (cfg.entry_allocation != EntryAllocation::Portfolio ||
                cfg.portfolio_management != PortfolioManagement::Episode || cfg.exit_mode != ExitMode::HoldVsClose ||
                cfg.portfolio_rolling_exit))) {
                throw std::runtime_error("toml: portfolio_adaptive_exit must be a boolean and requires portfolio episode, hold_vs_close and portfolio_rolling_exit disabled when enabled");
            }
            cfg.portfolio_adaptive_exit = enabled->get();
        }
        if (const auto setting = (*strategy)["portfolio_allow_replacement"]; setting) {
            const auto* enabled = setting.as_boolean();
            if (!enabled || cfg.portfolio_management != PortfolioManagement::Rebalance) {
                throw std::runtime_error("toml: portfolio_allow_replacement must be a boolean and requires portfolio_management rebalance");
            }
            cfg.portfolio_allow_replacement = enabled->get();
        }
        if (const auto setting = (*strategy)["portfolio_liquidate_from_ns"]; setting) {
            const auto* time = setting.as_integer();
            if (!time || time->get() <= 0 || cfg.entry_allocation != EntryAllocation::Portfolio) {
                throw std::runtime_error("toml: portfolio_liquidate_from_ns must be positive and requires entry_allocation portfolio");
            }
            cfg.portfolio_liquidate_from_ns = static_cast<std::uint64_t>(time->get());
        }
        if (const auto setting = (*strategy)["liquidate_from_ns"]; setting) {
            const auto* time = setting.as_integer();
            if (!time || time->get() <= 0 || cfg.entry_allocation == EntryAllocation::Portfolio) {
                throw std::runtime_error("toml: liquidate_from_ns must be positive and requires single or staged entry_allocation");
            }
            cfg.liquidate_from_ns = static_cast<std::uint64_t>(time->get());
        }
        if (const auto setting = (*strategy)["iv_gap_short_only"]; setting) {
            if (!setting.is_boolean() || cfg.entry_mode != EntryMode::IvGap) {
                throw std::runtime_error("toml: iv_gap_short_only must be a boolean and requires entry_mode iv_gap");
            }
            cfg.iv_gap_short_only = setting.as_boolean()->get();
        }
        if (strategy->contains("entry_pnl_buffer")) {
            cfg.entry_pnl_buffer = -1;
            number("entry_pnl_buffer", cfg.entry_pnl_buffer);
            if (cfg.entry_mode != EntryMode::ExpectedPnl || !std::isfinite(cfg.entry_pnl_buffer) ||
                cfg.entry_pnl_buffer < 0) {
                throw std::runtime_error("toml: entry_pnl_buffer requires expected_pnl and a finite nonnegative number");
            }
        }
        if (strategy->contains("entry_min_rv_iv_gap")) {
            cfg.entry_min_rv_iv_gap = -1;
            number("entry_min_rv_iv_gap", cfg.entry_min_rv_iv_gap);
            if (cfg.entry_mode != EntryMode::ExpectedPnl || !std::isfinite(cfg.entry_min_rv_iv_gap) ||
                cfg.entry_min_rv_iv_gap < 0) {
                throw std::runtime_error("toml: entry_min_rv_iv_gap requires expected_pnl and a finite nonnegative number");
            }
        }
        if (strategy->contains("exit_pnl_buffer")) {
            cfg.exit_pnl_buffer = -1;
            number("exit_pnl_buffer", cfg.exit_pnl_buffer);
            if (!std::isfinite(cfg.exit_pnl_buffer) || cfg.exit_pnl_buffer < 0) {
                throw std::runtime_error("toml: exit_pnl_buffer must be finite and nonnegative");
            }
        }
        if (const auto gain = (*strategy)["adaptive_exit_min_gain"]; gain) {
            cfg.adaptive_exit_min_gain = StrategyNumber(gain);
            if (!cfg.portfolio_adaptive_exit || !cfg.hedge_cost.enabled ||
                !cfg.adaptive_exit_min_gain || *cfg.adaptive_exit_min_gain <= 0) {
                throw std::runtime_error("toml: adaptive_exit_min_gain must be finite and positive and requires portfolio_adaptive_exit and hedge_cost.enabled");
            }
        }
        if (const auto error = (*strategy)["adaptive_exit_error_multiplier"]; error) {
            const auto multiplier = StrategyNumber(error);
            if (!cfg.adaptive_exit_min_gain || !multiplier || *multiplier < 0) {
                throw std::runtime_error("toml: adaptive_exit_error_multiplier must be finite and nonnegative and requires adaptive_exit_min_gain");
            }
            cfg.adaptive_exit_error_multiplier = *multiplier;
        }
        if (const auto step = (*strategy)["adaptive_exit_hedge_step_seconds"]; step) {
            const auto seconds = step.is_integer() ? step.value<int>() : std::nullopt;
            if (!cfg.portfolio_adaptive_exit || !cfg.hedge_cost.enabled || !seconds ||
                *seconds <= 0) {
                throw std::runtime_error("toml: adaptive_exit_hedge_step_seconds must be a positive integer and requires portfolio_adaptive_exit and hedge_cost.enabled");
            }
            cfg.adaptive_exit_hedge_step_seconds = *seconds;
        }
        if (const auto setting = (*strategy)["portfolio_adaptive_entry"]; setting) {
            const auto* enabled = setting.as_boolean();
            if (!enabled || (enabled->get() && !cfg.adaptive_exit_min_gain)) {
                throw std::runtime_error("toml: portfolio_adaptive_entry must be a boolean and requires adaptive_exit_min_gain when enabled");
            }
            cfg.portfolio_adaptive_entry = enabled->get();
        }
        if (const auto iv = (*strategy)["adaptive_iv_forecast"]; iv) {
            const auto* enabled = iv.as_boolean();
            if (!enabled || (enabled->get() && !cfg.adaptive_exit_min_gain)) {
                throw std::runtime_error("toml: adaptive_iv_forecast must be a boolean and requires adaptive_exit_min_gain when enabled");
            }
            cfg.adaptive_iv_forecast = enabled->get();
        }
        if (const auto risk = (*strategy)["adaptive_delta_risk_sigma"]; risk) {
            const auto multiplier = StrategyNumber(risk);
            if (!multiplier || *multiplier < 0 ||
                (*multiplier > 0 && !cfg.adaptive_exit_min_gain)) {
                throw std::runtime_error("toml: adaptive_delta_risk_sigma must be finite and nonnegative and requires adaptive_exit_min_gain when positive");
            }
            cfg.adaptive_delta_risk_sigma = *multiplier;
        }
        number("edge_in", cfg.edge_in);
        number("edge_out", cfg.edge_out);
        if (!(cfg.edge_out >= 0 && cfg.edge_out < cfg.edge_in))
            throw std::runtime_error("strategy.edge_out must be >= 0 and below strategy.edge_in");
        number("hedge_band", cfg.hedge_band);
        number("hedge_cost_ticks", cfg.hedge_cost_ticks);
        if (strategy->contains("hedge_spread_mode")) {
            const auto mode = (*strategy)["hedge_spread_mode"].value<std::string>();
            if (!mode || (*mode != "fixed" && *mode != "current" && *mode != "median" && *mode != "p90")) {
                throw std::runtime_error("toml: hedge_spread_mode must be fixed, current, median, or p90");
            }
            cfg.hedge_spread_mode = *mode;
        }
        if (strategy->contains("hedge_spread_window_days")) {
            const auto* days = (*strategy)["hedge_spread_window_days"].as_integer();
            if (days == nullptr || days->get() < 1 ||
                days->get() > std::numeric_limits<std::uint32_t>::max()) {
                throw std::runtime_error("toml: hedge_spread_window_days must be a positive 32-bit unsigned integer");
            }
            cfg.hedge_spread_window_days = static_cast<std::uint32_t>(days->get());
        }
        number("hedge_multiple", cfg.hedge_multiple);
        if (cfg.hedge_band < 0 || cfg.hedge_cost_ticks < 0 || cfg.hedge_multiple < 0)
            throw std::runtime_error("strategy.hedge_band, strategy.hedge_cost_ticks and strategy.hedge_multiple must be nonnegative");
        if (strategy->contains("hedge_max_residual_pct")) {
            double pct = -1.0;
            number("hedge_max_residual_pct", pct);
            if (!(pct >= 0.0 && pct <= 100.0)) {
                throw std::runtime_error("toml: hedge_max_residual_pct must be a number in [0, 100]");
            }
            cfg.hedge_max_residual_pct = pct;
        }
        if (strategy->contains("hedge_max_residual_delta")) {
            double limit = -1;
            number("hedge_max_residual_delta", limit);
            if (!(limit >= 0 && std::isfinite(limit))) {
                throw std::runtime_error("toml: hedge_max_residual_delta must be finite and non-negative");
            }
            cfg.hedge_max_residual_delta = limit;
        }
        number("q", cfg.strategy_q);
        if (!(cfg.strategy_q >= 0 && std::isfinite(cfg.strategy_q * cfg.strategy_q))) {
            throw std::runtime_error("toml: q must be non-negative with finite variance");
        }
        if (const auto setting = (*strategy)["kalman_r_floor"]; setting) {
            const auto floor = StrategyNumber(setting);
            if (!floor || *floor <= 0) {
                throw std::runtime_error("toml: kalman_r_floor must be finite and positive");
            }
            cfg.kalman_r_floor = *floor;
        }
        integer(*strategy, "qty", cfg.qty);
        integer(*strategy, "position_limit", cfg.position_limit);
        if (cfg.qty < 0 || cfg.position_limit < 0)
            throw std::runtime_error("strategy.qty and strategy.position_limit must be nonnegative");
        if (const auto setting = (*strategy)["portfolio_min_entry_qty"]; setting) {
            const auto minimum = setting.is_integer() ? setting.value<int>() : std::nullopt;
            if (!minimum || cfg.entry_allocation != EntryAllocation::Portfolio ||
                *minimum <= 0 || *minimum > std::min(cfg.qty, cfg.position_limit)) {
                throw std::runtime_error("toml: portfolio_min_entry_qty requires entry_allocation portfolio and must be within the position target");
            }
            cfg.portfolio_min_entry_qty = *minimum;
        }
        if (const auto setting = (*strategy)["entry_max_residual_delta_pct"]; setting) {
            const auto pct = StrategyNumber(setting);
            if (!pct || !(*pct >= 0 && *pct <= 100)) {
                throw std::runtime_error("toml: entry_max_residual_delta_pct must be a number in [0, 100]");
            }
            cfg.entry_max_residual_delta_pct = pct;
        }
        if (const auto setting = (*strategy)["entry_require_hedge_resolution"]; setting) {
            const auto* enabled = setting.as_boolean();
            if (!enabled || (enabled->get() && !cfg.entry_max_residual_delta_pct)) {
                throw std::runtime_error("toml: entry_require_hedge_resolution must be a boolean and requires entry_max_residual_delta_pct when enabled");
            }
            cfg.entry_require_hedge_resolution = enabled->get();
        }
        integer(*strategy, "rv_bars", cfg.rv_bars);
        if (cfg.rv_bars <= 0) throw std::runtime_error("strategy.rv_bars must be positive");
        if (const auto window = (*strategy)["rv_window_bars"]; window) {
            const auto bars = window.is_integer() ? window.value<int>() : std::nullopt;
            if (!bars || *bars < 0 || (*bars != 0 && *bars < cfg.rv_bars)) {
                throw std::runtime_error("toml: rv_window_bars must be zero or at least rv_bars");
            }
            cfg.rv_window_bars = *bars;
        }
        if (const toml::table* dump = (*strategy)["dump"].as_table()) {
            const auto diagnostics = OptionalString(*dump, "diagnostics", "full");
            if (diagnostics != "full" && diagnostics != "brief") {
                throw std::runtime_error("toml: diagnostics must be full or brief");
            }
            cfg.full_diagnostics = diagnostics == "full";
            cfg.pnl_currency = OptionalString(*dump, "pnl_currency", cfg.pnl_currency);
            if (!IsIdentifier(cfg.pnl_currency)) {
                throw std::runtime_error("invalid pnl_currency identifier");
            }
            const auto amount = [](const toml::node& node, const char* key, bool allow_zero) {
                const auto v = StrategyNumber(node);
                if (!v || *v < 0 || (!allow_zero && *v == 0)) {
                    throw std::runtime_error(std::string("invalid strategy.dump.") + key);
                }
                return *v;
            };
            const auto scalar = [&](const char* key, double& dest, bool allow_zero = false) {
                if (const auto* node = dump->get(key)) {
                    dest = amount(*node, key, allow_zero);
                }
            };
            const auto overrides = [&](const char* key, auto& dest, bool allow_zero = false) {
                if (const auto* node = dump->get(key)) {
                    if (!node->is_table()) {
                        throw std::runtime_error(std::string(key) + " must be a table of component IDs");
                    }
                    for (const auto& [id, value] : *node->as_table()) {
                        dest.emplace(id.str(), amount(value, key, allow_zero));
                    }
                }
            };
            overrides("option_exit_commissions", cfg.option_exit_commissions, true);
            scalar("option_multiplier", cfg.option_multiplier);
            overrides("option_multipliers", cfg.option_multipliers);
            scalar("option_fx_to_pnl", cfg.option_fx_to_pnl);
            overrides("option_fx_overrides", cfg.option_fx_overrides);
            scalar("future_fx_to_pnl", cfg.future_fx_to_pnl);
            scalar("future_multiplier", cfg.future_multiplier);
            scalar("futures_fee_per_contract", cfg.futures_fee_per_contract, true);
            scalar("option_entry_commission", cfg.option_entry_commission, true);
            scalar("option_exit_commission", cfg.option_exit_commission, true);
            if (const auto* dir = (*dump)["dir"].as_string()) {
                cfg.dump_dir = dir->get();
            }
            integer(*dump, "batch_trades", cfg.dump_batch_trades, "strategy.dump.");
        }
    }
    ReadRun(table, cfg);
    return cfg;
}

toml::table detail::ConfigTable(const Config& cfg, bool include_strategy) {
    toml::table root{
        {"run", toml::table{{"task", cfg.run_task}, {"mode", cfg.strategy_mode}, {"dump_dir", cfg.dump_dir.empty() ? "dump" : cfg.dump_dir}}},
        {"estimator", EstimatorTable(cfg.estimator)},
        {"uds_path", cfg.uds_path},
        {"population_id", cfg.population_id},
        {"class_code", cfg.class_code},
        {"sec_code", cfg.sec_code},
        {"tick_size", cfg.tick_size},
        {"step_ns", cfg.step_ns},
        {"source_timestamps", cfg.source_timestamps},
        {"impact_lambda", cfg.impact_lambda},
        {"md_lag_ns", static_cast<std::int64_t>(cfg.md_lag_ns)},
        {"delta_ns", static_cast<std::int64_t>(cfg.delta_ns)},
        {"smile", SmileSettingsTable(cfg.smile)},
        {"hedge_cost", toml::table{
            {"enabled", cfg.hedge_cost.enabled},
            {"method", HedgeCostMethodName(cfg.hedge_cost.method)},
            {"monte_carlo", toml::table{
                {"paths", cfg.hedge_cost.paths},
                {"time_step_seconds", cfg.hedge_cost.time_step_seconds},
                {"seed", static_cast<std::int64_t>(cfg.hedge_cost.seed)},
            }},
        }},
    };
    if (cfg.slot_id != 1 || !cfg.strategy_name.empty()) root.insert("slot_id", cfg.slot_id);
    if (!cfg.strategy_name.empty()) root.insert("strategy_name", cfg.strategy_name);
    if (!cfg.variant_name.empty()) root.insert("variant_name", cfg.variant_name);
    for (const auto& [key, value] : {std::pair{"dataset", &cfg.dataset},
                                     std::pair{"fut_dataset", &cfg.fut_dataset},
                                     std::pair{"opt_dataset", &cfg.opt_dataset}}) {
        if (!value->empty()) {
            root.insert(key, *value);
        }
    }

    const auto& clock = cfg.market_time;
    toml::array closed_dates;
    for (int date : clock.closed_dates) {
        closed_dates.push_back(date);
    }
    toml::table market_time{
        {"timezone", clock.timezone}, {"weekdays_only", clock.weekdays_only},
        {"open_minute", clock.open_minute}, {"close_minute", clock.close_minute},
        {"option_expiry_minute", clock.option_expiry_minute}, {"future_expiry_minute", clock.future_expiry_minute},
        {"sessions_per_year", clock.sessions_per_year}, {"closed_dates", std::move(closed_dates)},
    };
    if (clock.option_open_minute) {
        market_time.insert("option_open_minute", *clock.option_open_minute);
    }
    if (clock.option_close_minute) {
        market_time.insert("option_close_minute", *clock.option_close_minute);
    }
    if (clock.option_last_trade_minute) {
        market_time.insert("option_last_trade_minute", *clock.option_last_trade_minute);
    }
    if (clock.future_last_trade_minute) {
        market_time.insert("future_last_trade_minute", *clock.future_last_trade_minute);
    }
    root.insert("market_time", std::move(market_time));

    if (cfg.has_strategy || include_strategy) {
        toml::table strategy{
            {"mode", cfg.strategy_mode},
            {"entry_mode", cfg.entry_mode == EntryMode::ExpectedPnl ? "expected_pnl" : "iv_gap"},
            {"entry_allocation", EntryAllocationName(cfg.entry_allocation)},
            {"exit_mode", cfg.exit_mode == ExitMode::HoldVsClose ? "hold_vs_close" : "iv_gap"},
            {"exit_pnl_buffer", cfg.exit_pnl_buffer},
            {"q", cfg.strategy_q},
            {"kalman_r_floor", cfg.kalman_r_floor},
            {"edge_in", cfg.edge_in},
            {"edge_out", cfg.edge_out},
            {"qty", cfg.qty},
            {"position_limit", cfg.position_limit},
            {"allow_reduce_on_invalid_smile", cfg.allow_reduce_on_invalid_smile},
            {"hedge_band", cfg.hedge_band},
            {"hedge_spread_mode", cfg.hedge_spread_mode},
            {"hedge_spread_window_days", cfg.hedge_spread_window_days},
            {"hedge_cost_ticks", cfg.hedge_cost_ticks},
            {"hedge_multiple", cfg.hedge_multiple},
            {"rv_bars", cfg.rv_bars},
        };
        if (cfg.entry_pnl_buffer > 0) {
            strategy.insert("entry_pnl_buffer", cfg.entry_pnl_buffer);
        }
        if (cfg.entry_min_rv_iv_gap > 0) {
            strategy.insert("entry_min_rv_iv_gap", cfg.entry_min_rv_iv_gap);
        }
        if (cfg.rv_window_bars > 0) {
            strategy.insert("rv_window_bars", cfg.rv_window_bars);
        }
        if (cfg.holding_seconds > 0) {
            strategy.insert("holding_seconds", cfg.holding_seconds);
        }
        if (cfg.entry_allocation == EntryAllocation::Portfolio) {
            strategy.insert("portfolio_management", PortfolioManagementName(cfg.portfolio_management));
            if (cfg.portfolio_rolling_exit) strategy.insert("portfolio_rolling_exit", true);
            if (cfg.portfolio_adaptive_exit) strategy.insert("portfolio_adaptive_exit", true);
            if (cfg.portfolio_adaptive_entry) strategy.insert("portfolio_adaptive_entry", true);
            if (cfg.adaptive_exit_min_gain) {
                strategy.insert("adaptive_exit_min_gain", *cfg.adaptive_exit_min_gain);
                strategy.insert("adaptive_exit_error_multiplier", cfg.adaptive_exit_error_multiplier);
            }
            if (cfg.adaptive_exit_hedge_step_seconds) {
                strategy.insert("adaptive_exit_hedge_step_seconds", *cfg.adaptive_exit_hedge_step_seconds);
            }
            if (cfg.adaptive_iv_forecast) strategy.insert("adaptive_iv_forecast", true);
            if (cfg.adaptive_delta_risk_sigma > 0) {
                strategy.insert("adaptive_delta_risk_sigma", cfg.adaptive_delta_risk_sigma);
            }
            if (cfg.portfolio_min_entry_qty != 1) {
                strategy.insert("portfolio_min_entry_qty", cfg.portfolio_min_entry_qty);
            }
            if (cfg.portfolio_management == PortfolioManagement::Rebalance) {
                strategy.insert("portfolio_allow_replacement", cfg.portfolio_allow_replacement);
            }
            if (cfg.portfolio_liquidate_from_ns) {
                strategy.insert("portfolio_liquidate_from_ns", static_cast<std::int64_t>(*cfg.portfolio_liquidate_from_ns));
            }
        }
        if (cfg.entry_max_residual_delta_pct) {
            strategy.insert("entry_max_residual_delta_pct", *cfg.entry_max_residual_delta_pct);
        }
        if (cfg.entry_require_hedge_resolution) {
            strategy.insert("entry_require_hedge_resolution", true);
        }
        if (cfg.iv_gap_short_only) strategy.insert("iv_gap_short_only", true);
        if (cfg.liquidate_from_ns) {
            strategy.insert("liquidate_from_ns", static_cast<std::int64_t>(*cfg.liquidate_from_ns));
        }
        if (cfg.hedge_max_residual_pct) {
            strategy.insert("hedge_max_residual_pct", *cfg.hedge_max_residual_pct);
        }
        if (cfg.hedge_max_residual_delta) {
            strategy.insert("hedge_max_residual_delta", *cfg.hedge_max_residual_delta);
        }
        toml::table dump{
            {"dir", cfg.dump_dir.empty() ? "dump" : cfg.dump_dir},
            {"batch_trades", cfg.dump_batch_trades},
            {"diagnostics", cfg.full_diagnostics ? "full" : "brief"},
            {"pnl_currency", cfg.pnl_currency},
            {"option_multiplier", cfg.option_multiplier},
            {"option_fx_to_pnl", cfg.option_fx_to_pnl},
            {"future_fx_to_pnl", cfg.future_fx_to_pnl},
            {"future_multiplier", cfg.future_multiplier},
            {"futures_fee_per_contract", cfg.futures_fee_per_contract},
            {"option_entry_commission", cfg.option_entry_commission},
            {"option_exit_commission", cfg.option_exit_commission},
        };
        const auto insert_overrides = [&](const char* key, const auto& overrides) {
            if (!overrides.empty()) {
                toml::table values;
                for (const auto& [id, amount] : overrides) {
                    values.insert(id, amount);
                }
                dump.insert(key, std::move(values));
            }
        };
        insert_overrides("option_multipliers", cfg.option_multipliers);
        insert_overrides("option_fx_overrides", cfg.option_fx_overrides);
        insert_overrides("option_exit_commissions", cfg.option_exit_commissions);
        strategy.insert("dump", std::move(dump));
        root.insert("strategy", std::move(strategy));
    }
    return root;
}

Config LoadConfig(const std::string& path) {
    return detail::ParseConfig(detail::ReadToml(path));
}

void WriteConfig(std::ostream& out, const Config& cfg) {
    out << detail::ConfigTable(cfg) << '\n';
}

}  // namespace te
