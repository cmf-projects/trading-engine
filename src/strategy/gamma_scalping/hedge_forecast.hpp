#pragma once

#include "config/config.hpp"
#include "strategy/gamma_scalping/svi.hpp"

#include <span>
#include <vector>

namespace te {

class WorkerTeam;

enum class HedgeSpreadMode { Fixed, Current, Median, P90 };

struct HedgeBandPolicy {
    double hedge_band = 0.2;
    HedgeSpreadMode hedge_spread_mode = HedgeSpreadMode::Fixed;
    double hedge_multiple = 12;
    std::optional<double> hedge_max_residual_pct;
    std::optional<double> hedge_max_residual_delta;

    bool UsesFixedHedgeBand() const { return hedge_spread_mode == HedgeSpreadMode::Fixed && hedge_band > 0; }
    std::optional<double> ResidualLimit(double option_delta) const;
    double Band(double position_gamma, double option_delta, double tick, double cost_ticks) const;
};

struct HedgeDecision {
    double band;
    double residual;
    int order;
};

enum class HedgeAction { Rebalance, Flatten };

// futures_per_delta includes signed option quantity, contract point values and FX.
[[nodiscard]] HedgeDecision DecideDeltaHedge(const HedgeBandPolicy&, double futures_per_delta,
                                              DeltaGamma, double filled_futures, double tick,
                                              double cost_ticks, HedgeAction = HedgeAction::Rebalance);

struct FrozenSmileDynamics {
    RawSvi smile;
    double alpha, beta;
};

struct HedgeContract {
    Black76 option; // IV from the actual greek mode (including its fallback)
    OptionRight right;
    double futures_per_delta; // signed quantity * option point value in PnL FX / future point value in PnL FX
    double delta, gamma;      // selected per-option greeks at the decision
    std::optional<FrozenSmileDynamics> dynamics;
    // Executed whole futures lots. An entry forecast starts from zero.
    double starting_position = 0;
};

struct HedgeForecastMarket {
    double forward, rv, holding_seconds, tick, cost_ticks, cost_per_contract;
    const MarketTime* clock = nullptr;
    std::uint64_t time_ns = 0;
    const WorkerTeam* workers = nullptr;
};

// Elapsed calendar seconds of reviews spaced evenly in trading time.
[[nodiscard]] std::vector<double> HedgeReviewTimes(const HedgeForecastMarket&, double step);

struct HedgeForecast {
    double count = 0, volume = 0; // rebalances only
    double initial = 0, rebalance = 0, closing = 0;
    double stddev = NAN, p50 = NAN, p90 = NAN, p95 = NAN;
    double elapsed_us = 0;
    bool few_expected_rebalances = false;
    std::size_t analytical_grid_width = 0;
    double total() const { return initial + rebalance + closing; }
};

enum class HedgeForecastDetail { Full, CostsOnly };

// One independent hypothetical hedge per candidate. A held option supplies its
// existing futures inventory. Missing results indicate an unpriceable forecast.
std::vector<std::optional<HedgeForecast>> ForecastHedges(std::span<const HedgeContract>,
                                                         const HedgeForecastMarket&, const HedgeBandPolicy&,
                                                         const HedgeCostSettings&, HedgeForecastDetail = HedgeForecastDetail::Full);

struct HedgeLegQuantity {
    std::size_t leg;
    int quantity;
};

// Alternatives share a table of per-contract exposures and the actual futures
// inventory. Every review applies the hedge policy to the combined exposure.
std::vector<std::optional<HedgeForecast>> ForecastPortfolioHedges(
    std::span<const HedgeContract> unit_legs,
    std::span<const std::vector<HedgeLegQuantity>> alternatives, double starting_position,
    const HedgeForecastMarket&, const HedgeBandPolicy&, const HedgeCostSettings&,
    HedgeForecastDetail = HedgeForecastDetail::CostsOnly);

} // namespace te
