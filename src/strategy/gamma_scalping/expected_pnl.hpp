#pragma once

// Expected cash PnL of a long gamma position. Gamma, theta, hedge turnover
// and the two boundary hedges stay in separate terms. The forecast supplies
// integrated variance for the holding period; it is not multiplied by the
// horizon again.
//
// The hedge term is the step 13 turnover in futures contracts, priced with
// the step 16 cost per contract. Break-even from step 16 is only a check.
// A missing break-even does not hide a finite PnL. Nothing here sends an
// order or changes a position.

#include "strategy/gamma_scalping/discrete_hedge.hpp"
#include "strategy/gamma_scalping/realized_vol.hpp"
#include "strategy/gamma_scalping/option_spread.hpp"

#include <optional>
#include <span>

namespace te {

enum class ThresholdKind { Dynamic, Executable };

enum class PnLStatus {
    Valid,
    InvalidInput,
    InvalidForecast,
    StaleMarketData,
    NumericalError,
};

// Monetary greeks already include quantity and the option multiplier.
// Costs are money. Delta threshold is in futures contracts.
struct ExpectedPnLInput {
    int instrument_id = 0;
    double expiration = 0;
    double strike = 0;
    int option_type = 1;
    DeltaHedgeModel greeks_model = DeltaHedgeModel::Standard;
    VolModel forecast_model = VolModel::Rolling;
    double forecast_timestamp = 0;
    double holding_seconds = 0;
    double option_quantity = 0;
    double threshold_multiplier = 0;
    double delta_threshold = 0;
    ThresholdKind threshold_kind = ThresholdKind::Dynamic;

    double forward = 0;
    double position_gamma = 0;
    double position_theta = 0;
    double gamma_in_futures = 0;
    double option_round_trip = 0;
    double hedge_cost_per_contract = 0;
    double hedge_unit_cost = 0;
    double initial_hedge_cost = 0;
    double estimated_final_hedge_cost = 0;
    double option_premium = 0;

    double forecast_rv = 0;
    double forecast_integrated_variance = 0;
    bool forecast_has_integrated = false;
    bool forecast_valid = false;
    double forecast_horizon_seconds = 0;

    double expiry_years = 0;
    bool quotes_fresh = true;
};

// variance_coefficient multiplies integrated variance. fixed holds theta and
// the costs that do not depend on the forecast. Rebuild when inputs change.
struct PnLFactors {
    double gamma_coefficient = 0;
    double hedge_coefficient = 0;
    double variance_coefficient = 0;
    double theta_pnl = 0;
    double option_round_trip = 0;
    double initial_hedge_cost = 0;
    double estimated_final_hedge_cost = 0;
    double boundary = 0;
    double fixed = 0;
    double holding_years = 0;
    double holding_hours = 0;
    double holding_days = 0;
    double forward_sq = 0;
    double gamma_futures_sq_forward_sq = 0;
    double threshold = 0;
    double hedge_unit_cost = 0;
    double position_gamma = 0;
    double gamma_in_futures = 0;
    double option_quantity = 0;
    double option_premium = 0;
    double gamma_retention = 0;
    double gamma_net = 0;
    bool ready = false;
};

// Option leg in PnL currency. The hedge model can price its own turnover separately.
struct OptionPnL {
    double gamma_pnl;
    double theta_pnl;
    double round_trip_cost;
    [[nodiscard]] double gross() const { return gamma_pnl + theta_pnl; }
    [[nodiscard]] double net() const { return gross() - round_trip_cost; }
};

// Position gamma and annual theta include quantity and the monetary multiplier.
[[nodiscard]] std::optional<OptionPnL> PriceLongOption(double forward, double standard_position_gamma,
    double standard_position_theta, double annual_rv, double holding_years, double round_trip_cost,
    std::optional<double> variance_years = {});

struct OptionExitPnL {
    double gamma_pnl, theta_cost;
    double option_exit_now, futures_unwind_now;
    double hedge_adjustment, hedge_rebalance, option_exit_at_end, futures_unwind_at_end;
    double iv_pnl = 0;

    [[nodiscard]] double close_now() const { return -option_exit_now - futures_unwind_now; }
    [[nodiscard]] double hold() const {
        return gamma_pnl - theta_cost + iv_pnl - hedge_adjustment - hedge_rebalance - option_exit_at_end - futures_unwind_at_end;
    }
    [[nodiscard]] double advantage() const {
        return gamma_pnl - theta_cost + iv_pnl - hedge_adjustment - hedge_rebalance
             + (option_exit_now - option_exit_at_end) + (futures_unwind_now - futures_unwind_at_end);
    }
    [[nodiscard]] bool should_close(double buffer) const { return advantage() < -buffer; }
};

struct ExpectedPnLResult {
    int instrument_id = 0;
    double expiration = 0;
    double strike = 0;
    int option_type = 0;
    DeltaHedgeModel greeks_model = DeltaHedgeModel::Standard;
    VolModel forecast_model = VolModel::Rolling;
    double forecast_timestamp = 0;
    double holding_period = 0;
    double option_quantity = 0;
    double threshold_multiplier = 0;
    double delta_threshold = 0;
    ThresholdKind threshold_type = ThresholdKind::Dynamic;

    double forecast_rv = 0;
    double forecast_annualized_variance = 0;
    double forecast_integrated_variance = 0;
    std::optional<double> break_even_rv;
    std::optional<double> variance_edge;
    std::optional<double> volatility_edge;

    double expected_gamma_pnl = 0;
    double expected_theta_pnl = 0;
    double expected_gross_pnl = 0;
    double option_round_trip_cost = 0;
    double expected_dynamic_hedge_cost = 0;
    double initial_hedge_cost = 0;
    double estimated_final_hedge_cost = 0;
    double expected_total_trading_cost = 0;
    double expected_net_pnl = 0;
    double expected_net_pnl_without_costs = 0;
    double expected_net_pnl_with_option_costs = 0;
    double expected_net_pnl_with_dynamic_hedge_costs = 0;

    double expected_hedge_count = 0;
    double expected_hedge_turnover = 0;
    std::optional<double> gamma_retention_factor;
    double residual_delta_rms = 0;

    std::optional<double> expected_pnl_per_option;
    std::optional<double> expected_pnl_per_hour;
    std::optional<double> expected_pnl_per_day;
    std::optional<double> expected_return_on_premium;
    std::optional<double> trading_cost_ratio;
    std::optional<double> theta_cost_ratio;
    std::optional<double> net_gamma_income_ratio;
    std::optional<double> pnl_variance_sensitivity;
    std::optional<double> pnl_rv_sensitivity;
    std::optional<double> pnl_impact_of_one_vol_point;

    bool is_valid = false;
    bool has_positive_expected_pnl = false;
    bool has_finite_break_even_rv = false;
    bool is_forecast_valid = false;
    bool is_discrete_hedge_approximation = false;
    bool is_final_hedge_cost_estimated = true;
    PnLStatus status = PnLStatus::InvalidInput;
};

[[nodiscard]] std::span<const double> DefaultPnLScenarioMultipliers();

// Empty factors when the inputs cannot price a forecast. Does not allocate.
[[nodiscard]] PnLFactors PrepareExpectedPnL(const ExpectedPnLInput& in, PnLStatus& status);

// Writes the money terms for one integrated variance. Identity fields are left as they are.
void EvaluateExpectedPnL(const PnLFactors& factors, double integrated_variance, double forecast_rv,
                         ExpectedPnLResult& out);

void FillExpectedPnL(const ExpectedPnLInput& in, ExpectedPnLResult& out);

// out[i] matches multipliers[i]. False when the lengths differ. No allocation.
[[nodiscard]] bool FillPnLScenarios(const ExpectedPnLInput& in, std::span<const double> multipliers,
                                    std::span<ExpectedPnLResult> out);

enum class FuturesStressMode { FixedThreshold, RecomputeThreshold };

struct PnLStress {
    double hedge_cost_scale = 1;
    double option_cost_scale = 1;
    FuturesStressMode mode = FuturesStressMode::FixedThreshold;
    double min_delta_threshold = 0;
    double max_delta_threshold = 0;
};

void FillStressedPnL(const ExpectedPnLInput& in, const PnLStress& stress, ExpectedPnLResult& out);

}  // namespace te
