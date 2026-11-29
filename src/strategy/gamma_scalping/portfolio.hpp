#pragma once

// Target portfolio for long gamma. Legs of one expiration are aggregated
// first. The futures hedge, the dynamic threshold, and Expected PnL then see
// one book. Independent per-option hedges are only a comparison.
//
// Long options only. The futures hedge may be long or short. An empty book
// is a valid answer with zero PnL when nothing clears the objective.
// The result is a target. It does not send an order, change an actual
// position, or consume a fill. A full search is not meant to run on every
// quote. Reoptimize gates use the market clock.

#include "strategy/gamma_scalping/expected_pnl.hpp"
#include "strategy/gamma_scalping/strike_rank.hpp"

#include <cstdint>
#include <limits>
#include <optional>
#include <span>
#include <vector>

namespace te {

inline constexpr int kPortfolioVersion = 1;
inline constexpr int kMaxPortfolioViolations = 8;

enum class PortfolioObjective { ExpectedNet, ConservativeNet, ConservativeReturn };

enum class OptimizerKind { None, Single, Pair, Greedy, MultiStart, LocalSearch, Exhaustive };

enum class PortfolioStatus : std::uint8_t { Valid, InvalidInput, InvalidForecast, NumericalError };

enum class StopReason : std::uint8_t {
    Completed,
    NoImprovement,
    Budget,
    QuantityLimit,
    IterationLimit,
    EvaluationLimit,
    InvalidInput
};

enum class PortfolioViolation : std::uint8_t {
    Budget = 1,
    Quantity,
    InstrumentCount,
    Liquidity,
    ResidualDelta,
    DeltaStress,
    HedgeQuantity,
    MinNetPnl,
    MinConservativePnl,
    Vega,
    Vanna,
    Volga,
    Step,
    Nan,
    SkewVega,
    CurvatureVega,
    VolatilityStress
};

enum class PoolMode { AllHardValid, TopStrikeScore, TopConservativePnL, Union, Pareto };

enum class ReoptimizeCause : std::uint8_t {
    None,
    First,
    Interval,
    Price,
    Forecast,
    Spread,
    Liquidity,
    Ranking,
    Parameters
};

// One option, per contract, before the multiplier. hard_valid is quotes,
// greeks, and positive gamma. economic_pass is the single-name money filter
// and does not by itself remove the leg from a portfolio search.
struct PortfolioLeg {
    int instrument_id = 0;
    double strike = 0;
    int option_type = 1;
    double expiration = 0;
    double time_to_expiration = 0;
    double delta = 0;
    double gamma = 0;
    double theta = 0;
    double vega = 0;
    double vanna = 0;
    double volga = 0;
    double delta_effective = 0;
    double gamma_effective = 0;
    bool effective_ok = true;
    double bid = 0;
    double ask = 0;
    std::optional<double> ask_quantity;
    double option_multiplier = 0;
    double quantity_step = 1;
    double round_trip_fee_per_contract = 0;
    double entry_fee_per_contract = 0;
    bool hard_valid = false;
    bool economic_pass = true;
    double strike_score = 0;
    double conservative_pnl = 0;
    bool on_pareto = false;
    // Absolute IV. Zero means the leg has no vol input for a stress limit.
    double filtered_iv = 0;
};

struct PortfolioLimits {
    double option_premium_budget = std::numeric_limits<double>::infinity();
    double max_portfolio_option_quantity = std::numeric_limits<double>::infinity();
    double max_quantity_per_instrument = std::numeric_limits<double>::infinity();
    int max_portfolio_instruments = 256;
    double max_initial_residual_delta = std::numeric_limits<double>::infinity();
    double max_residual_delta_stress_loss = std::numeric_limits<double>::infinity();
    double max_hedge_quantity = std::numeric_limits<double>::infinity();
    double min_portfolio_expected_pnl = 0;
    double min_portfolio_conservative_pnl = 0;
    std::optional<double> max_portfolio_vega;
    std::optional<double> max_abs_portfolio_vanna;
    std::optional<double> max_portfolio_volga;
    std::optional<double> max_volatility_stress_loss;
    std::optional<double> max_abs_skew_vega;
    std::optional<double> max_abs_curvature_vega;
    std::optional<double> max_volatility_risk_ratio;
    std::optional<double> min_break_even_iv_drop;
};

// One expiration, one future, one forecast. The forecast is the future's,
// shared by every leg.
struct PortfolioSpec {
    double forward = 0;
    double holding_seconds = 0;
    double forecast_rv = 0;
    bool forecast_has_integrated = false;
    double forecast_integrated_variance = 0;
    bool forecast_valid = false;
    double forecast_haircut = 0;
    double threshold_multiplier = 1;
    DeltaHedgeModel greeks_model = DeltaHedgeModel::Standard;
    VolModel forecast_model = VolModel::Rolling;
    FinalHedgeModel final_hedge = FinalHedgeModel::ExistingEstimate;
    FuturesBook futures{};
    LotRules lot{};
    DeltaThresholdBand band{};
    double snapshot_timestamp = 0;
    int snapshot_version = 0;
    int underlying_instrument_id = 0;
    double expiration = 0;
    double stress_move_fraction = 0;
    double max_search_rv = 5;
    double root_tolerance = 1e-8;
    int max_root_iterations = 60;
};

struct OptimizerConfig {
    PortfolioObjective objective = PortfolioObjective::ConservativeNet;
    bool run_single = true;
    bool run_pairs = true;
    bool run_greedy = true;
    bool run_multistart = true;
    bool run_local = true;
    bool run_exhaustive = false;
    bool include_negative_individuals = true;
    // True only when the leg span is the whole chain, not a Top-K slice.
    bool space_is_complete = false;
    bool compute_break_even = true;
    int max_iterations = 200;
    int max_evaluations = 100000;
    double improvement_tolerance = 0;
    int multistart_singles = 3;
    int multistart_pairs = 3;
    // Grid cap used when budget, size, and the book do not already bound q.
    double unguided_quantity_cap = 8;
};

struct PortfolioTotals {
    double delta = 0;
    double gamma = 0;
    double theta = 0;
    double vega = 0;
    double vanna = 0;
    double volga = 0;
    double delta_effective = 0;
    double gamma_effective = 0;
    double premium = 0;
    double entry_fees = 0;
    double round_trip = 0;
    double entry_spread = 0;
    double exit_spread = 0;
    double round_trip_fees = 0;
    double option_quantity = 0;
    int instrument_count = 0;
    bool costs_ok = true;
    bool effective_ok = true;
    bool steps_ok = true;
};

struct GreekBook {
    double delta = 0;
    double gamma = 0;
    double theta = 0;
    double vega = 0;
    double vanna = 0;
    double volga = 0;
    double delta_effective = 0;
    double gamma_effective = 0;
    double delta_in_futures = 0;
    double gamma_in_futures = 0;
    double delta_effective_in_futures = 0;
    double gamma_effective_in_futures = 0;
    bool ok = false;
    bool effective_ok = false;
};

struct PortfolioSnapshot {
    bool priced = false;
    bool empty = false;
    bool feasible = false;
    bool economics_ok = false;
    PortfolioStatus status = PortfolioStatus::InvalidInput;
    PortfolioTotals totals{};
    double delta_in_futures = 0;
    double gamma_in_futures = 0;
    double delta_effective_in_futures = 0;
    double gamma_effective_in_futures = 0;
    double ideal_futures_position = 0;
    double target_futures_position = 0;
    double initial_residual_delta = 0;
    double initial_hedge_cost = 0;
    double estimated_final_hedge_cost = 0;
    double raw_delta_threshold = 0;
    double delta_threshold = 0;
    double executable_delta_threshold = 0;
    double price_move_threshold = 0;
    double price_move_threshold_bps = 0;
    double gamma_retention = 0;
    double executable_gamma_retention = 0;
    double residual_delta_rms = 0;
    bool lot_incompatible = false;
    double entry_cash = 0;
    double expected_gamma_pnl = 0;
    double expected_theta_pnl = 0;
    double expected_hedge_count = 0;
    double expected_hedge_turnover = 0;
    double expected_dynamic_hedge_cost = 0;
    double expected_net_pnl = 0;
    double conservative_gamma_pnl = 0;
    double conservative_dynamic_hedge_cost = 0;
    double conservative_final_hedge_cost = 0;
    double conservative_expected_pnl = 0;
    std::optional<double> return_on_premium;
    std::optional<double> conservative_return_on_premium;
    std::optional<double> score;
    std::optional<double> break_even_rv;
    BreakEvenSearch break_even_search = BreakEvenSearch::Invalid;
    double residual_delta_stress_loss = 0;
    double forecast_integrated_variance = 0;
    double objective = 0;
    PortfolioViolation violations[kMaxPortfolioViolations]{};
    int violation_count = 0;
};

struct HedgeComparison {
    double independent_net = 0;
    double joint_net = 0;
    double benefit = 0;
    double independent_initial = 0;
    double joint_initial = 0;
    double initial_saving = 0;
    double independent_dynamic = 0;
    double joint_dynamic = 0;
    double dynamic_saving = 0;
    double independent_final = 0;
    double joint_final = 0;
    double final_saving = 0;
    bool ok = false;
};

struct OptionTarget {
    int instrument_id = 0;
    double strike = 0;
    int option_type = 1;
    double target_quantity = 0;
    double estimated_entry_price = 0;
    double option_multiplier = 0;
    double premium_paid = 0;
};

struct PortfolioOptimizationResult {
    double expiration = 0;
    int underlying_instrument_id = 0;
    double snapshot_timestamp = 0;
    int snapshot_version = 0;
    std::vector<OptionTarget> option_positions;
    double target_futures_position = 0;
    int instrument_count = 0;
    double total_option_quantity = 0;

    double portfolio_delta = 0;
    double portfolio_gamma = 0;
    double portfolio_theta = 0;
    double portfolio_vega = 0;
    double portfolio_vanna = 0;
    double portfolio_volga = 0;
    double portfolio_delta_effective = 0;
    double portfolio_gamma_effective = 0;
    double portfolio_delta_in_futures = 0;
    double portfolio_gamma_in_futures = 0;

    double portfolio_premium_paid = 0;
    double portfolio_entry_cash_required = 0;
    double portfolio_expected_gamma_pnl = 0;
    double portfolio_expected_theta_pnl = 0;
    double portfolio_expected_net_pnl = 0;
    double portfolio_conservative_expected_pnl = 0;
    std::optional<double> portfolio_expected_return_on_premium;
    std::optional<double> portfolio_conservative_return_on_premium;
    std::optional<double> portfolio_break_even_rv;
    std::optional<double> portfolio_score;

    double initial_hedge_cost = 0;
    double estimated_final_hedge_cost = 0;
    double expected_dynamic_hedge_cost = 0;
    double portfolio_delta_threshold = 0;
    double executable_portfolio_delta_threshold = 0;
    double initial_residual_delta = 0;
    double residual_delta_rms = 0;
    double expected_hedge_count = 0;
    double expected_hedge_turnover = 0;
    double portfolio_hedging_benefit = 0;

    OptimizerKind optimizer_type = OptimizerKind::None;
    PortfolioObjective objective_type = PortfolioObjective::ConservativeNet;
    double objective_value = 0;
    int iterations = 0;
    int evaluated_portfolios = 0;
    double optimization_duration = 0;
    StopReason termination_reason = StopReason::Completed;
    double best_single_instrument_pnl = 0;
    double best_pair_pnl = 0;
    double greedy_pnl = 0;
    double local_search_pnl = 0;
    bool is_global_optimum_proven = false;

    bool is_valid = false;
    bool is_empty_portfolio = true;
    bool is_budget_satisfied = false;
    bool is_liquidity_satisfied = false;
    bool is_risk_satisfied = false;
    bool has_positive_conservative_pnl = false;
    PortfolioViolation constraint_violations[kMaxPortfolioViolations]{};
    int violation_count = 0;
    PortfolioStatus status = PortfolioStatus::InvalidInput;
};

struct SearchOutcome {
    int iterations = 0;
    int evaluations = 0;
    StopReason stop = StopReason::Completed;
    double objective = 0;
    bool found = false;
    bool completed_grid = false;
};

struct MarketStamp {
    double time = 0;
    double forward = 0;
    double forecast_rv = 0;
    double spread = 0;
    double liquidity = 0;
    int leader_id = 0;
    int parameter_epoch = 0;
    int snapshot_version = 0;
    bool has_previous = false;
};

struct ReoptimizeConfig {
    double min_interval = 1;
    double price_fraction = 0;
    double rv_fraction = 0;
    double spread_fraction = 0;
    double liquidity_fraction = 0;
    bool on_leader_change = false;
    bool on_parameter_change = true;
};

struct ReoptimizeDecision {
    bool due = false;
    ReoptimizeCause cause = ReoptimizeCause::None;
};

// Research intervals, in seconds. The gate does not read this list.
[[nodiscard]] std::span<const double> DefaultReoptimizeSeconds();

[[nodiscard]] double RawPortfolioDeltaThreshold(double gamma_in_futures, double hedge_unit_cost,
                                                double threshold_multiplier);

[[nodiscard]] double GammaRetention(double gamma_in_futures, double hedge_unit_cost, double delta_threshold);

[[nodiscard]] double DynamicHedgeCost(double gamma_in_futures, double delta_threshold, double forward,
                                      double integrated_variance, double cost_per_contract);

[[nodiscard]] GreekBook AggregateGreeks(std::span<const PortfolioLeg> legs, std::span<const double> quantities,
                                        double futures_multiplier);

// quantity_change is new minus old. Costs are the difference of the two sizes,
// so a non-linear fill does not have to be differentiated by hand.
void ApplyQuantityChange(PortfolioTotals& totals, const PortfolioLeg& leg, double old_quantity, double new_quantity);

[[nodiscard]] PortfolioTotals SumTotals(std::span<const PortfolioLeg> legs, std::span<const double> quantities);

[[nodiscard]] bool TotalsClose(const PortfolioTotals& left, const PortfolioTotals& right, double tolerance) noexcept;

// Writes the money, the hedge, and the constraint flags. Does not allocate.
[[nodiscard]] PortfolioSnapshot PricePortfolio(std::span<const PortfolioLeg> legs, std::span<const double> quantities,
                                               const PortfolioSpec& spec, const PortfolioLimits& limits,
                                               bool with_break_even);

[[nodiscard]] PortfolioSnapshot PriceFromTotals(const PortfolioTotals& totals, std::span<const PortfolioLeg> legs,
                                                std::span<const double> quantities, const PortfolioSpec& spec,
                                                const PortfolioLimits& limits, bool with_break_even);

[[nodiscard]] HedgeComparison CompareHedging(std::span<const PortfolioLeg> legs, std::span<const double> quantities,
                                             const PortfolioSpec& spec, const PortfolioLimits& limits);

// q is overwritten with the best quantities of that search. Size must match legs.
[[nodiscard]] SearchOutcome SearchSingle(std::span<const PortfolioLeg> legs, const PortfolioSpec& spec,
                                         const PortfolioLimits& limits, const OptimizerConfig& config,
                                         std::span<double> quantities);

[[nodiscard]] SearchOutcome SearchPairs(std::span<const PortfolioLeg> legs, const PortfolioSpec& spec,
                                        const PortfolioLimits& limits, const OptimizerConfig& config,
                                        std::span<double> quantities);

[[nodiscard]] SearchOutcome SearchGreedy(std::span<const PortfolioLeg> legs, const PortfolioSpec& spec,
                                         const PortfolioLimits& limits, const OptimizerConfig& config,
                                         std::span<double> quantities);

[[nodiscard]] SearchOutcome SearchLocal(std::span<const PortfolioLeg> legs, const PortfolioSpec& spec,
                                        const PortfolioLimits& limits, const OptimizerConfig& config,
                                        std::span<double> quantities);

[[nodiscard]] SearchOutcome SearchExhaustive(std::span<const PortfolioLeg> legs, const PortfolioSpec& spec,
                                             const PortfolioLimits& limits, const OptimizerConfig& config,
                                             std::span<double> quantities);

// Hard-valid legs, optionally dropping names that failed the single-name money filter.
[[nodiscard]] std::vector<int> SelectPool(std::span<const PortfolioLeg> legs, PoolMode mode, int k,
                                          bool include_negative_individuals);

// One target. Does not send an order.
void OptimizePortfolio(std::span<const PortfolioLeg> legs, const PortfolioSpec& spec, const PortfolioLimits& limits,
                       const OptimizerConfig& config, PortfolioOptimizationResult& out);

[[nodiscard]] ReoptimizeDecision ShouldReoptimize(const MarketStamp& previous, const MarketStamp& now,
                                                  const ReoptimizeConfig& config);

[[nodiscard]] bool ResultIsCurrent(const PortfolioOptimizationResult& result, int snapshot_version) noexcept;

}  // namespace te
