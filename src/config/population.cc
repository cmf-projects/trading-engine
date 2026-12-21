#include "config/config_table.hpp"
#include "config/dump_files.hpp"

#include <algorithm>
#include <cmath>
#include <filesystem>
#include <map>
#include <ostream>
#include <set>
#include <stdexcept>
#include <string_view>
#include <strings.h>
#include <sys/stat.h>
#include <unistd.h>

namespace te {

struct PopulationConfigSource {
    toml::table hierarchy;
    toml::table effective;
};

namespace {

namespace fs = std::filesystem;
using Keys = std::set<std::string_view>;
constexpr std::string_view slot_fields[] = {"md_lag_ns", "delta_ns", "impact_lambda",
                                             "strategy", "hedge_cost", "smile", "estimator"};

const toml::table& Table(const toml::table& parent, std::string_view key, std::string_view path) {
    const auto* result = parent[key].as_table();
    if (!result) throw std::runtime_error(std::string(path) + " must be a table");
    return *result;
}

std::string String(const toml::table& parent, const char* key, const std::string& path) {
    const auto* value = parent[key].as_string();
    if (!value || value->get().empty()) throw std::runtime_error(path + "." + key + " must be a non-empty string");
    return value->get();
}

toml::table& Subtable(toml::table& parent, std::string_view key) {
    if (!parent.contains(key)) parent.insert(key, toml::table{});
    return *parent[key].as_table();
}

void Merge(toml::table& base, const toml::table& overrides) {
    for (const auto& [key, value] : overrides) {
        if (value.is_table() && base[key].is_table()) {
            Merge(*base[key].as_table(), *value.as_table());
        } else {
            base.insert_or_assign(key, value);
        }
    }
}

void CheckKeys(const toml::table& input, const Keys& keys, const std::string& path) {
    for (const auto& [key, value] : input) {
        if (!keys.contains(key.str())) throw std::runtime_error("unknown field " + path + std::string(key.str()));
    }
}

void ValidatePopulation(const toml::table& population) {
    CheckKeys(population, {"population_id", "uds_path", "dataset", "fut_dataset", "opt_dataset",
        "class_code", "sec_code", "tick_size", "step_ns", "market_time"}, "population.");
    if (population.contains("step_ns") && !population["step_ns"].is_integer())
        throw std::runtime_error("population.step_ns must be an integer");
    if (population.contains("market_time")) {
        const auto& clock = Table(population, "market_time", "population.market_time");
        CheckKeys(clock, {"timezone", "open_minute", "close_minute", "option_open_minute", "option_close_minute",
            "option_expiry_minute", "option_last_trade_minute", "future_expiry_minute", "future_last_trade_minute",
            "weekdays_only", "sessions_per_year", "closed_dates"}, "population.market_time.");
        for (const auto& [key, value] : clock) {
            if (key.str().ends_with("_minute") && !value.is_integer())
                throw std::runtime_error("population.market_time." + std::string(key.str()) + " must be an integer");
        }
    }
}

void ValidateSettings(const toml::table& table, const std::string& path, const std::string& section = {}) {
    static const std::map<std::string, Keys> sections = {
        {"", {"strategy", "hedge_cost", "smile", "estimator", "md_lag_ns", "delta_ns", "impact_lambda"}},
        {"estimator", {"enabled", "target", "sample_seconds", "forecast_seconds", "max_quote_age_seconds",
                       "horizons_seconds", "models", "model_id", "start", "learning",
                       "checkpoint_in", "checkpoint_out", "ensemble", "surface_k"}},
        {"estimator.ensemble", {"id", "weights"}},
        {"strategy", {"entry_mode", "entry_allocation", "staged_entry", "exit_mode", "holding_seconds",
            "portfolio_management", "portfolio_rolling_exit", "portfolio_adaptive_exit", "portfolio_adaptive_entry",
            "portfolio_allow_replacement", "portfolio_liquidate_from_ns",
            "portfolio_min_entry_qty", "entry_max_residual_delta_pct", "iv_gap_short_only", "liquidate_from_ns",
            "entry_require_hedge_resolution",
            "entry_pnl_buffer", "entry_min_rv_iv_gap", "exit_pnl_buffer",
            "adaptive_exit_min_gain", "adaptive_exit_error_multiplier", "adaptive_exit_hedge_step_seconds",
            "adaptive_iv_forecast", "adaptive_delta_risk_sigma",
            "q", "kalman_r_floor",
            "edge_in", "edge_out", "qty", "position_limit",
            "allow_reduce_on_invalid_smile", "hedge_band", "hedge_spread_mode", "hedge_spread_window_days",
            "hedge_cost_ticks", "hedge_multiple", "hedge_max_residual_pct", "hedge_max_residual_delta",
            "rv_bars", "rv_window_bars", "dump"}},
        {"strategy.dump", {"batch_trades", "diagnostics", "pnl_currency", "option_multiplier",
            "option_fx_to_pnl", "future_fx_to_pnl", "future_multiplier", "futures_fee_per_contract",
            "option_entry_commission", "option_exit_commission", "option_multipliers", "option_fx_overrides",
            "option_exit_commissions"}},
        {"hedge_cost", {"enabled", "method", "monte_carlo"}},
        {"hedge_cost.monte_carlo", {"paths", "time_step_seconds", "seed"}},
    };
    static const toml::table smile = SmileSettingsTable(SmileSettings{});
    for (const auto& [name, value] : table) {
        const std::string key(name.str());
        const std::string field = section.empty() ? key : section + "." + key;
        if ((field == "delta_ns" || field == "md_lag_ns" || field == "strategy.portfolio_liquidate_from_ns" ||
             field == "strategy.liquidate_from_ns") && !value.is_integer())
            throw std::runtime_error(path + "." + field + " must be an integer");
        if (field == "strategy.mode" || field == "smile.dynamics.mode") {
            throw std::runtime_error(path + "." + field + ": use run.mode" +
                (field == "smile.dynamics.mode" ? " and smile.dynamics.enabled" : ""));
        }
        if (field == "strategy.dump.dir") throw std::runtime_error(path + "." + field + ": use run.dump_dir");
        if (auto found = sections.find(section); found != sections.end()) {
            if (!found->second.contains(key)) throw std::runtime_error("unknown field " + path + "." + field);
        } else {
            const auto& schema = section == "smile" ? smile : *smile["dynamics"].as_table();
            if (!schema.contains(key) && field != "smile.dynamics.enabled") {
                throw std::runtime_error("unknown field " + path + "." + field);
            }
        }
        if (sections.contains(field) || field == "smile" || field == "smile.dynamics") {
            ValidateSettings(Table(table, key, path + "." + field), path, field);
        }
    }
}

void PositiveDecimal(const std::string& text, const std::string& field) {
    size_t end = 0;
    double number = 0;
    try {
        number = std::stod(text, &end);
    } catch (const std::exception&) {
        // The same error identifies parse, range and sign failures.
    }
    if (end != text.size() || !std::isfinite(number) || number <= 0)
        throw std::runtime_error(field + " must be a positive decimal string");
}

// Resolve only executable slots. LoadConfig also serves fit_rv, which fits the full catalog.
Config ParseSlot(const toml::table& table, bool strict = false) {
    auto cfg = detail::ParseConfig(table, strict);
    auto& settings = cfg.estimator;
    // ParseConfig has already checked membership and uniqueness.
    if (settings.ensemble) {
        std::erase_if(settings.models, [&](const auto& model) { return !settings.ensemble->weights.contains(model.id); });
    } else if (settings.model_id) {
        std::erase_if(settings.models, [&](const auto& model) { return model.id != *settings.model_id; });
    } else if (cfg.run_task == "estimator") {
        throw std::runtime_error("multiple estimator.models: set estimator.model_id, define estimator.ensemble or use one "
                                 "strategies.<group>.variants.<name> per model with a distinct slot_id");
    }
    return cfg;
}

Config Expand(const toml::table& shared, const toml::table& parent, toml::table variant,
              const std::string& mode, const std::string& task, const std::string& dump_dir, const std::string& strategy_name,
              const std::string& variant_name, std::uint32_t id) {
    const auto path = "strategies." + strategy_name + ".variants." + variant_name;
    variant.erase("slot_id");
    ValidateSettings(variant, path);
    toml::table effective = shared;
    Merge(effective, parent);
    Merge(effective, variant);
    effective.insert_or_assign("run", toml::table{{"task", task}});
    auto& strategy = Subtable(effective, "strategy");
    strategy.insert("mode", mode);
    Subtable(strategy, "dump").insert("dir", dump_dir);
    auto& dynamics = Subtable(Subtable(effective, "smile"), "dynamics");
    bool enabled = false;
    if (auto* node = dynamics.get("enabled")) {
        if (!node->is_boolean()) throw std::runtime_error(path + ".smile.dynamics.enabled must be boolean");
        enabled = node->as_boolean()->get();
        dynamics.erase("enabled");
    }
    dynamics.insert("mode", enabled ? mode : "disabled");
    if (enabled && !dynamics.contains("model_path")) {
        dynamics.insert("model_path", (fs::path(dump_dir) / String(shared, "population_id", "population") /
            std::to_string(id) / "smile_dynamics.json").string());
    }
    Config cfg = ParseSlot(effective, true);
    cfg.slot_id = id;
    cfg.strategy_name = strategy_name;
    cfg.variant_name = variant_name;
    PositiveDecimal(cfg.impact_lambda, path + ".impact_lambda");
    if (!(cfg.edge_out >= 0 && cfg.edge_out < cfg.edge_in))
        throw std::runtime_error(path + ".strategy.edge_out must be >= 0 and below strategy.edge_in");
    if (cfg.qty < 0 || cfg.position_limit < 0)
        throw std::runtime_error(path + ".strategy.qty and strategy.position_limit must be nonnegative");
    if (cfg.rv_bars <= 0) throw std::runtime_error(path + ".strategy.rv_bars must be positive");
    if (cfg.hedge_band < 0 || cfg.hedge_cost_ticks < 0 || cfg.hedge_multiple < 0)
        throw std::runtime_error(path + ".strategy.hedge_band, hedge_cost_ticks and hedge_multiple must be nonnegative");
    return cfg;
}

fs::path DumpRoot(const Config& cfg) {
    return fs::absolute(fs::path(cfg.dump_dir.empty() ? "dump" : cfg.dump_dir) / cfg.population_id);
}

// weakly_canonical normalizes the nonexistent suffix lexically. A symlink there
// can become live when Begin creates a slot, changing the meaning of "..".
fs::path ResolvePath(const fs::path& name) {
    fs::path path;
    // Bound total work, including repeated expansion of the same noncyclic link.
    int links = 0;
    const auto append = [&](const auto& self, const fs::path& suffix) -> void {
        if (suffix.is_absolute()) path = suffix.root_path();
        for (const auto& part : suffix.relative_path()) {
            if (part.empty() || part == ".") continue;
            if (part == "..") {
                path = path.parent_path();
                continue;
            }
            const auto next = path / part;
            if (!fs::is_symlink(next)) {
                path = next;
                continue;
            }
            if (++links > 40) throw std::runtime_error("too many symlinks: " + name.string());
            self(self, fs::read_symlink(next));
        }
    };
    append(append, fs::absolute(name));
    return path;
}

std::vector<fs::path> OwnedDumpPaths(const std::vector<Config>& slots) {
    const auto root = DumpRoot(slots.front());
    std::vector<fs::path> paths{root, root / dump_files::config, root / dump_files::index};
    for (const auto& slot : slots) {
        const auto dir = DumpRoot(slot) / std::to_string(slot.slot_id);
        paths.push_back(dir);
        for (const auto name : {dump_files::config, dump_files::summary, dump_files::model}) {
            paths.push_back(dir / name);
        }
        paths.push_back(dir / dump_files::Trades(slot.strategy_mode));
        // BeginSlot removes old diagnostics in both brief and full mode.
        for (const auto name : dump_files::diagnostics) paths.push_back(dir / name);
        // EstimatorFeed also removes old journals when the estimator is off.
        const auto estimator = dir / dump_files::estimator_dir;
        paths.push_back(estimator);
        for (const auto name : dump_files::estimator) paths.push_back(estimator / name);
    }
    for (auto& path : paths) path = ResolvePath(path);
    return paths;
}

// Future files have no inode to compare. Query the volume containing their
// nearest existing parent without creating anything during validation.
bool CaseInsensitive(fs::path dir) {
    while (dir.has_relative_path() && !fs::exists(dir)) dir = dir.parent_path();
#ifdef _PC_CASE_SENSITIVE
    return ::pathconf(dir.c_str(), _PC_CASE_SENSITIVE) <= 0;
#else
    // Probe an existing directory name on systems without that pathconf key.
    struct stat volume{};
    if (::stat(dir.c_str(), &volume) != 0) return true;
    for (; dir.has_relative_path(); dir = dir.parent_path()) {
        // A mount point's name is looked up on its parent volume.
        struct stat parent{};
        if (::stat(dir.parent_path().c_str(), &parent) != 0 || parent.st_dev != volume.st_dev) return true;
        auto name = dir.filename().string();
        for (char& c : name) {
            if (c >= 'a' && c <= 'z') c -= 'a' - 'A';
            else if (c >= 'A' && c <= 'Z') c += 'a' - 'A';
            else continue;
            std::error_code ec;
            return fs::equivalent(dir, dir.parent_path() / name, ec);
        }
    }
    return true;
#endif
}

bool MatchesPath(const fs::path& a, const fs::path& b, bool include_ancestors = false) {
    bool folded = false;
    const auto [left, right] = std::mismatch(a.begin(), a.end(), b.begin(), b.end(),
        [&](const auto& x, const auto& y) {
            if (x == y) return true;
            folded = true;
            return ::strcasecmp(x.c_str(), y.c_str()) == 0;
        });
    const bool matches = include_ancestors ? left == a.end() || right == b.end() : left == a.end() && right == b.end();
    if (matches && (!folded || CaseInsensitive(a.parent_path()))) return true;
    std::error_code ec;
    return fs::equivalent(a, b, ec);
}

struct CheckpointFile {
    fs::path path;
    bool output;
    std::string field;
};

void RegisterCheckpoint(std::vector<CheckpointFile>& files, CheckpointFile next) {
    for (const auto& file : files)
        if ((next.output || file.output) && MatchesPath(next.path, file.path, true))
            throw std::runtime_error(next.field + " conflicts with " + file.field + ": " + next.path.string());
    files.push_back(std::move(next));
}

void ValidateDynamicsPaths(const std::vector<Config>& slots, const std::vector<fs::path>& outputs,
                           std::vector<CheckpointFile>& files) {
    for (const auto& slot : slots) {
        const auto& dynamics = slot.smile.dynamics;
        if (dynamics.mode == "disabled") continue;
        const auto prefix = slot.strategy_name.empty() ? "" :
            "strategies." + slot.strategy_name + ".variants." + slot.variant_name + ".";
        const auto field = prefix + "smile.dynamics.model_path (slot_id=" + std::to_string(slot.slot_id) + ")";
        if (dynamics.model_path.empty() || dynamics.model_path.contains('\0'))
            throw std::runtime_error(field + " must name a file");
        const auto path = ResolvePath(dynamics.model_path);
        if (!fs::path(dynamics.model_path).has_filename() || !path.has_filename() || fs::is_directory(path))
            throw std::runtime_error(field + " must name a file: " + path.string());
        for (const auto& output : outputs) {
            if (MatchesPath(path, output))
                throw std::runtime_error(field + " conflicts with dump path " + output.string());
        }
        RegisterCheckpoint(files, {path, dynamics.mode != "frozen", field});
    }
}

toml::table EffectivePopulationTable(const PopulationConfig& population) {
    const auto& first = population.slots.front();
    auto shared = detail::ConfigTable(first);
    for (const auto key : slot_fields) shared.erase(key);
    for (const auto key : {"slot_id", "strategy_name", "variant_name", "run"}) shared.erase(key);
    toml::table strategies;
    for (const auto& slot : population.slots) {
        auto effective = detail::ConfigTable(slot, true);
        toml::table variant{{"slot_id", slot.slot_id}};
        for (const auto key : slot_fields) variant.insert(key, effective.at(key));
        auto& strategy = Subtable(variant, "strategy");
        strategy.erase("mode");
        Subtable(strategy, "dump").erase("dir");
        auto& dynamics = Subtable(Subtable(variant, "smile"), "dynamics");
        dynamics.erase("mode");
        dynamics.insert("enabled", slot.smile.dynamics.mode != "disabled");
        Subtable(Subtable(strategies, slot.strategy_name), "variants").insert(slot.variant_name, std::move(variant));
    }
    return toml::table{{"population", std::move(shared)},
                       {"run", toml::table{{"task", first.run_task}, {"mode", first.strategy_mode}, {"dump_dir", first.dump_dir.empty() ? "dump" : first.dump_dir}}},
                       {"strategies", std::move(strategies)}};
}

}  // namespace

void ValidateCheckpointPaths(const std::vector<Config>& slots) {
    if (std::ranges::none_of(slots, [](const auto& cfg) {
        return cfg.smile.dynamics.mode != "disabled" ||
               !cfg.estimator.checkpoint_in.empty() || !cfg.estimator.checkpoint_out.empty();
    })) return;
    const auto owned = OwnedDumpPaths(slots);
    std::vector<CheckpointFile> files;
    ValidateDynamicsPaths(slots, owned, files);
    for (const auto& cfg : slots) {
        const auto& settings = cfg.estimator;
        if (settings.checkpoint_in.empty() && settings.checkpoint_out.empty()) continue;
        if (cfg.run_task != "estimator")
            throw std::runtime_error("estimator checkpoints require run.task = estimator");
        const auto root = ResolvePath(DumpRoot(cfg));
        for (bool output : {false, true}) {
            const auto& name = output ? settings.checkpoint_out : settings.checkpoint_in;
            if (name.empty()) continue;
            const auto path = ResolvePath(name);
            const auto entry = fs::absolute(name);
            const auto field = std::string(output ? "estimator.checkpoint_out" : "estimator.checkpoint_in")
                + " (slot_id=" + std::to_string(cfg.slot_id) + ") " + name;
            if (!entry.has_filename() || !path.has_filename() || (fs::exists(path) && !fs::is_regular_file(path)))
                throw std::runtime_error(field + " must name a file");
            // Begin may remove an old journal symlink before Publish uses its original name.
            const auto location = ResolvePath(entry.parent_path()) / entry.filename();
            if (MatchesPath(root, path, true) || MatchesPath(root, location, true) || std::ranges::any_of(owned, [&](const auto& dump) {
                    return MatchesPath(dump, path, true) || MatchesPath(dump, location, true);
                }))
                throw std::runtime_error(field + " conflicts with population dump");
            RegisterCheckpoint(files, {path, output, field});
        }
    }
}

PopulationConfig LoadPopulationConfig(const std::string& path) {
    auto root = detail::ReadToml(path);
    if (!root.contains("population") && !root.contains("strategies")) {
        PopulationConfig result{{ParseSlot(root)}, false};
        ValidateCheckpointPaths(result.slots);
        if (const auto* run = root["run"].as_table())
            result.workers = (*run)["workers"].value_or(std::uint32_t{0});
        return result;
    }
    CheckKeys(root, {"population", "run", "strategies", "estimator"}, "");
    const auto& shared = Table(root, "population", "population");
    ValidatePopulation(shared);
    String(shared, "fut_dataset", "population");
    String(shared, "opt_dataset", "population");
    const auto& run = Table(root, "run", "run");
    CheckKeys(run, {"task", "mode", "dump_dir", "workers"}, "run.");
    const auto task = run.contains("task") ? String(run, "task", "run") : "strategy";
    if (task != "strategy" && task != "estimator")
        throw std::runtime_error("run.task must be strategy or estimator");
    auto shared_settings = shared;
    if (root.contains("estimator")) shared_settings.insert("estimator", Table(root, "estimator", "estimator"));
    PopulationConfig result{{}, true};
    if (const auto workers = run["workers"]; workers) {
        const auto count = workers.value<std::uint32_t>();
        if (!workers.is_integer() || !count)
            throw std::runtime_error("run.workers must be an integer between 0 and 4294967295");
        result.workers = *count;
    }
    const auto mode = String(run, "mode", "run");
    if (mode != "train" && mode != "frozen" && mode != "adaptive")
        throw std::runtime_error("run.mode must be train, frozen or adaptive");
    const auto dump_dir = String(run, "dump_dir", "run");
    const auto& strategies = Table(root, "strategies", "strategies");
    if (strategies.empty()) throw std::runtime_error("strategies must contain at least one strategy");
    // Validate shared settings once, including constraints enforced by the venue at Open.
    try {
        const auto cfg = detail::ParseConfig(shared);
        if (cfg.step_ns != -1 && cfg.step_ns <= 0) throw std::runtime_error("step_ns must be -1 or positive");
        PositiveDecimal(cfg.tick_size, "tick_size");
    } catch (const std::exception& ex) {
        throw std::runtime_error(std::string("population: ") + ex.what());
    }

    std::set<std::uint32_t> ids;
    for (const auto& [key, value] : strategies) {
        const std::string name(key.str());
        const auto group_path = "strategies." + name;
        if (!detail::IsIdentifier(name)) throw std::runtime_error("invalid strategy name " + group_path);
        const auto& group = Table(strategies, name, group_path);
        const auto& variants = Table(group, "variants", group_path + ".variants");
        if (variants.empty()) throw std::runtime_error(group_path + ".variants must contain at least one variant");
        auto parent = group;
        parent.erase("variants");
        for (const auto& [variant_key, settings] : variants) {
            const std::string variant(variant_key.str());
            const auto slot_path = group_path + ".variants." + variant;
            if (!detail::IsIdentifier(variant)) throw std::runtime_error("invalid variant name " + slot_path);
            const auto& table = Table(variants, variant, slot_path);
            std::string context = slot_path;
            try {
                const auto id = detail::ReadSlotId(table);
                context += " (slot_id=" + std::to_string(id) + ")";
                if (!ids.insert(id).second) throw std::runtime_error("duplicate slot_id");
                ValidateSettings(parent, group_path);
                result.slots.push_back(Expand(shared_settings, parent, table, mode, task, dump_dir, name, variant, id));
            } catch (const std::exception& ex) {
                throw std::runtime_error(context + ": " + ex.what());
            }
        }
    }
    std::ranges::sort(result.slots, {}, &Config::slot_id);
    ValidateCheckpointPaths(result.slots);
    result.source = std::make_shared<const PopulationConfigSource>(std::move(root), EffectivePopulationTable(result));
    return result;
}

void WritePopulationConfig(std::ostream& out, const PopulationConfig& population) {
    if (population.slots.empty()) throw std::runtime_error("cannot write empty population");
    const auto& first = population.slots.front();
    if (!population.multi) {
        auto single = detail::ConfigTable(first);
        if (population.workers) single["run"].as_table()->insert_or_assign("workers", population.workers);
        out << single << '\n';
        return;
    }
    auto output = EffectivePopulationTable(population);
    if (population.source && population.source->effective == output) output = population.source->hierarchy;
    output["run"].as_table()->insert_or_assign("workers", population.workers);
    out << output << '\n';
}

}  // namespace te
