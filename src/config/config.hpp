#pragma once

#include "config/smile_settings.hpp"
#include "estimator/settings.hpp"
#include "config/market_time.hpp"
#include <cstdint>
#include <iosfwd>
#include <optional>
#include <map>
#include <memory>
#include <string>
#include <vector>

namespace te {

inline constexpr double kDefaultKalmanRFloor = 1e-14;

enum class EntryMode { IvGap, ExpectedPnl };
enum class ExitMode { IvGap, HoldVsClose };
enum class EntryAllocation { Single, Staged, Portfolio };
enum class PortfolioManagement { Episode, Rebalance };

inline const char* EntryAllocationName(EntryAllocation allocation) {
    switch (allocation) {
        case EntryAllocation::Single: return "single";
        case EntryAllocation::Staged: return "staged";
        case EntryAllocation::Portfolio: return "portfolio";
    }
    return "unknown";
}

inline const char* PortfolioManagementName(PortfolioManagement management) {
    return management == PortfolioManagement::Rebalance ? "rebalance" : "episode";
}

enum class HedgeCostMethod { Analytical, FastMonteCarlo, MonteCarlo };

inline const char* HedgeCostMethodName(HedgeCostMethod method) {
    switch (method) {
        case HedgeCostMethod::Analytical: return "analytical";
        case HedgeCostMethod::FastMonteCarlo: return "fast_monte_carlo";
        case HedgeCostMethod::MonteCarlo: return "monte_carlo";
    }
    return "unknown";
}

struct HedgeCostSettings {
    bool enabled = true;
    HedgeCostMethod method = HedgeCostMethod::Analytical;
    int paths = 1000;
    int time_step_seconds = 60;
    std::uint64_t seed = 42;
};

struct OptionEntrySettings {
    HedgeCostSettings hedge_cost;
    double future_fx_to_pnl = 1, future_multiplier = 1;
    double futures_fee_per_contract = 0;
    EntryMode entry_mode = EntryMode::IvGap;
    ExitMode exit_mode = ExitMode::IvGap;
    EntryAllocation entry_allocation = EntryAllocation::Single;
    PortfolioManagement portfolio_management = PortfolioManagement::Episode;
    bool portfolio_rolling_exit = false;
    bool portfolio_adaptive_exit = false;
    bool portfolio_adaptive_entry = false;
    bool portfolio_allow_replacement = true;
    std::optional<std::uint64_t> portfolio_liquidate_from_ns;
    int portfolio_min_entry_qty = 1;
    std::optional<double> entry_max_residual_delta_pct;
    bool entry_require_hedge_resolution = false;
    bool iv_gap_short_only = false;
    std::optional<std::uint64_t> liquidate_from_ns;
    double holding_seconds = 0;
    double entry_pnl_buffer = 0;
    double entry_min_rv_iv_gap = 0;
    double exit_pnl_buffer = 0;
    std::optional<double> adaptive_exit_min_gain;
    double adaptive_exit_error_multiplier = 1;
    std::optional<int> adaptive_exit_hedge_step_seconds;
    bool adaptive_iv_forecast = false;
    double adaptive_delta_risk_sigma = 0;

    [[nodiscard]] bool UsesAdaptiveEntryForecast() const {
        return portfolio_adaptive_entry || adaptive_iv_forecast || adaptive_delta_risk_sigma > 0;
    }

    double option_multiplier = 1;
    std::map<std::string, double> option_multipliers; // component_id overrides
    std::map<std::string, double> option_fx_overrides;
    [[nodiscard]] double OptionFx(const std::string& id) const {
        const auto it = option_fx_overrides.find(id);
        return it == option_fx_overrides.end() ? option_fx_to_pnl : it->second;
    }
    double option_fx_to_pnl = 1;
    double option_entry_commission = 0, option_exit_commission = 0;
    [[nodiscard]] double OptionMultiplier(const std::string& id) const {
        auto it = option_multipliers.find(id);
        return it == option_multipliers.end() ? option_multiplier : it->second;
    }
    [[nodiscard]] double OptionPointValue(const std::string& id) const {
        return OptionMultiplier(id) * OptionFx(id);
    }
    [[nodiscard]] double FuturePointValue() const { return future_multiplier * future_fx_to_pnl; }
    [[nodiscard]] double FuturesPerDelta(const std::string& id, int option_quantity) const {
        return option_quantity * (OptionPointValue(id) / FuturePointValue());
    }
    std::map<std::string, double> option_exit_commissions;
    [[nodiscard]] double OptionExitCommission(const std::string& id) const {
        const auto it = option_exit_commissions.find(id);
        return it == option_exit_commissions.end() ? option_exit_commission : it->second;
    }
};

struct Config : OptionEntrySettings {
    // The task selects computation; strategy_mode selects the learning policy.
    std::string run_task = "strategy";
    EstimatorSettings estimator;
    std::uint32_t slot_id = 1;
    std::string strategy_name;
    std::string variant_name;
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
    // Present when the file has [strategy]. The feed still runs with these defaults otherwise.
    bool has_strategy = false;
    std::string strategy_mode = "train";
    double edge_in = 0.01;
    double edge_out = 0.003;
    int qty = 1;
    int position_limit = 1;
    SmileSettings smile;
    MarketTimeSettings market_time;
    bool allow_reduce_on_invalid_smile = true;
    double hedge_band = 0.2;
    double hedge_cost_ticks = 1;
    std::string hedge_spread_mode = "fixed";
    std::uint32_t hedge_spread_window_days = 7;
    double hedge_multiple = 12;
    std::optional<double> hedge_max_residual_pct;
    std::optional<double> hedge_max_residual_delta;
    int rv_bars = 15;
    int rv_window_bars = 0;
    double strategy_q = 0.001;
    double kalman_r_floor = kDefaultKalmanRFloor;
    bool full_diagnostics = true;
    std::string dump_dir = "dump";
    int dump_batch_trades = 20;
    std::string pnl_currency = "QUOTE";
};

// Reads uds_path and population_id. The feed keys are optional and keep the
// defaults in Config. Throws std::runtime_error when the file is missing, a
// required key is absent, or population_id is not [A-Za-z0-9_-]+.
// Retains the full estimator catalog for tools such as fit_rv.
[[nodiscard]] Config LoadConfig(const std::string& path);

void WriteConfig(std::ostream& out, const Config& cfg);

struct PopulationConfigSource;

struct PopulationConfig {
    std::vector<Config> slots;
    bool multi = false;
    std::uint32_t workers = 0;  // Zero selects automatic parallelism for slots and hedge candidates.
    // Retain user-defined inheritance for a replay of the loaded configuration.
    std::shared_ptr<const PopulationConfigSource> source{};
};

// Resolves estimator.model_id after inheritance, including for single-slot
// configs. Each run.task = "estimator" slot must select exactly one model.
[[nodiscard]] PopulationConfig LoadPopulationConfig(const std::string& path);
// Also called by RunFeed for programmatically constructed populations.
void ValidateEstimatorPaths(const std::vector<Config>& slots);
void WritePopulationConfig(std::ostream& out, const PopulationConfig& population);

}  // namespace te
