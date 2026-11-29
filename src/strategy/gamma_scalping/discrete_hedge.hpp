#pragma once

// Discrete delta hedge. Greeks of one option are per contract and do not
// already include the multiplier. Position greeks are quantity times
// multiplier times that greek, then divided by the futures multiplier to get
// an equivalent futures position. Option and futures multipliers may differ.
//
// The dynamic threshold is step 15, in futures contracts. The order size is
// the admissible lot that most reduces absolute residual delta. A tie keeps
// the smaller trade. A trade that would increase absolute residual delta is
// not sent. Initial flattening ignores the threshold. Closing the strategy
// futures is a separate trade and does not touch other strategies.
//
// Final hedge cost in the break-even is an estimate: the same size as the
// initial futures position. Break-even with that cost sits beside step 14,
// it does not replace it. No orders are sent.

#include "strategy/gamma_scalping/dynamic_hedge.hpp"

#include <cmath>
#include <cstdint>
#include <optional>

namespace te {

enum class DiscreteHedgeStatus {
    Valid,
    InvalidInput,
    InvalidSmile,
    StaleMarketData,
    CannotClose,
    NumericalError,
};

// Signed quantity. Delta and gamma are for one option, without the multiplier.
struct OptionExposure {
    double quantity = 0;
    double multiplier = 0;
    double delta = 0;
    double gamma = 0;
    double theta = 0;
    double vega = 0;
    double delta_effective = 0;
    double gamma_effective = 0;
    bool effective_ok = true;
};

struct PositionExposure {
    double delta = 0;
    double gamma = 0;
    double theta = 0;
    double vega = 0;
    double delta_effective = 0;
    double gamma_effective = 0;
    bool effective_ok = true;
};

struct FuturesExposure {
    double delta = 0;
    double gamma = 0;
    double delta_effective = 0;
    double gamma_effective = 0;
    bool effective_ok = true;
};

// Step and minimum size must be positive. The minimum must sit on the step grid.
struct LotRules {
    double step = 0;
    double min_order = 0;
    std::int64_t min_ticks = 0;
};

struct HedgeClip {
    double trade = 0;
    double residual = 0;
};

struct FuturesBook {
    double forward = 0;
    double bid = 0;
    double ask = 0;
    double multiplier = 0;
    double fee_per_contract = 0;
    double slippage = 0;
    bool quotes_fresh = false;
    // Close a leftover smaller than the minimum order when the venue allows it.
    bool allow_close_below_min = false;
};

struct FuturesTradeCost {
    double spread = 0;
    double cost_per_contract = 0;
    double unit_cost = 0;
};

struct DiscreteHedge {
    double position_delta = 0;
    double position_gamma = 0;
    double position_theta = 0;
    double position_vega = 0;
    double delta_in_futures = 0;
    double gamma_in_futures = 0;
    double critical_delta_threshold = 0;
    double dynamic_delta_threshold = 0;
    double rounding_delta_floor = 0;
    double executable_delta_threshold = 0;
    double net_delta_in_futures = 0;
    double ideal_hedge_trade = 0;
    double executable_hedge_trade = 0;
    double futures_position_after_hedge = 0;
    double residual_delta_after_hedge = 0;
    double residual_delta_monetary = 0;
    double residual_delta_reduction = 0;
    std::optional<double> hedge_efficiency;
    bool should_hedge_theoretical = false;
    bool should_hedge_executable = false;
    double hedge_cost_per_contract = 0;
    double hedge_unit_cost = 0;
    double estimated_ideal_hedge_cost = 0;
    double estimated_executable_hedge_cost = 0;
    bool is_hedge_blocked_by_lot_size = false;
    bool is_risk_limit_exceeded = false;
    bool is_risk_limit_incompatible_with_lot_size = false;
    DiscreteHedgeStatus status = DiscreteHedgeStatus::InvalidInput;
};

struct InitialHedge {
    double ideal_trade = 0;
    double trade = 0;
    double futures_position = 0;
    double residual_delta = 0;
    double cost = 0;
    DiscreteHedgeStatus status = DiscreteHedgeStatus::InvalidInput;
};

struct FinalHedge {
    double trade = 0;
    double cost = 0;
    double futures_position_after = 0;
    bool closed = false;
    DiscreteHedgeStatus status = DiscreteHedgeStatus::InvalidInput;
};

// Final cost is estimated as the same number of contracts as the initial hedge.
// break_even_rv uses the given threshold. Pass the dynamic threshold for the
// main figure, or the executable threshold for the separate lot-size approximation.
struct BoundaryBreakEven {
    double estimated_final_hedge_cost = 0;
    double estimated_boundary_hedge_cost = 0;
    double total_fixed_trading_cost = 0;
    bool final_cost_is_estimate = true;
    std::optional<double> gamma_retention_factor;
    std::optional<double> break_even_rv;
    DiscreteHedgeStatus status = DiscreteHedgeStatus::InvalidInput;
};

// False when the leg multiplier is not positive or a used greek is not finite.
bool AddExposure(PositionExposure& total, const OptionExposure& leg);

[[nodiscard]] PositionExposure ExposureOf(const OptionExposure& leg);

// Empty when the futures multiplier is not positive.
[[nodiscard]] std::optional<FuturesExposure> ToFutures(const PositionExposure& position, double futures_multiplier);

[[nodiscard]] std::optional<LotRules> MakeLotRules(double step, double min_order);

// Empty when the book is crossed, the bid is not positive, or a cost is negative.
[[nodiscard]] std::optional<FuturesTradeCost> MakeFuturesTradeCost(const FuturesBook& book);

// Buy lifts the ask plus slippage. Sell hits the bid minus slippage. Fee is separate.
[[nodiscard]] std::optional<double> ExecutionPrice(bool buy, double bid, double ask, double slippage);

// O(1). Considers no trade, the minimum lot, and the step ticks around |net|.
[[nodiscard]] HedgeClip RoundFuturesHedge(double net_delta, const LotRules& rules);

// Local delta PnL for a futures-equivalent net delta. Does not subtract the spread again.
[[nodiscard]] inline double DeltaPnl(double net_delta_in_futures, double futures_multiplier, double price_change) {
    return net_delta_in_futures * futures_multiplier * price_change;
}

// Position greeks are monetary, before the futures multiplier. The dynamic
// threshold is step 15, in futures contracts. The executable trade is the lot.
void FillDiscreteHedge(DeltaHedgeModel model, const PositionExposure& position, double futures_position,
                       const FuturesBook& book, const FuturesTradeCost& cost, const HedgeMultiplier& multiplier,
                       const DeltaThresholdBand& band, const LotRules& rules, DiscreteHedge& out);

[[nodiscard]] InitialHedge PlanInitialHedge(double delta_in_futures, double futures_position, const LotRules& rules,
                                            double cost_per_contract);

[[nodiscard]] FinalHedge PlanFinalHedge(double futures_position, const LotRules& rules, double cost_per_contract,
                                        bool allow_close_below_min);

// ExistingEstimate repeats the opening futures size. Brownian is the mean
// absolute ending futures position if the option delta is normal: mean mu,
// standard deviation |gamma| * F * sqrt(V). It ignores the lot, the hedge
// threshold, and gamma convexity. A zero opening delta does not make it zero.
enum class FinalHedgeModel { ExistingEstimate, Brownian };

enum class BreakEvenSearch : std::uint8_t { Found, BeyondRange, NoFiniteRoot, Invalid };

struct BreakEvenRoot {
    BreakEvenSearch search = BreakEvenSearch::Invalid;
    std::optional<double> rv;
    int iterations = 0;
};

struct BrownianFinal {
    double price_move_std = 0;
    double delta_move_std = 0;
    double expected_absolute_position = 0;
    double estimated_cost = 0;
    bool ok = false;
};

// mu is the option delta in futures, before the lot rounding.
[[nodiscard]] BrownianFinal EstimateBrownianFinal(double delta_in_futures, double gamma_in_futures, double forward,
                                                  double integrated_variance, double cost_per_contract);

// net_at_rv(0) and net_at_rv(max) decide the bracket. A negative value at the
// top of an increasing curve is BeyondRange, not proof that no root exists.
template <class Fn>
[[nodiscard]] BreakEvenRoot BisectBreakEven(Fn&& net_at_rv, double max_rv, double tolerance, int max_iterations) {
    BreakEvenRoot out;
    if (!(max_rv > 0.0) || !std::isfinite(max_rv) || !(tolerance > 0.0) || max_iterations < 1) {
        return out;
    }
    const double low_pnl = net_at_rv(0.0);
    const double high_pnl = net_at_rv(max_rv);
    out.iterations = 2;
    if (!std::isfinite(low_pnl) || !std::isfinite(high_pnl)) {
        return out;
    }
    if (low_pnl >= 0.0) {
        out.search = BreakEvenSearch::Found;
        out.rv = 0.0;
        return out;
    }
    if (high_pnl < 0.0) {
        out.search = high_pnl > low_pnl ? BreakEvenSearch::BeyondRange : BreakEvenSearch::NoFiniteRoot;
        return out;
    }
    double lo = 0.0;
    double hi = max_rv;
    for (int i = 0; i < max_iterations; ++i) {
        const double mid = 0.5 * (lo + hi);
        const double pnl = net_at_rv(mid);
        ++out.iterations;
        if (!std::isfinite(pnl)) {
            return out;
        }
        if (pnl >= 0.0) {
            hi = mid;
        } else {
            lo = mid;
        }
        if (hi - lo <= tolerance) {
            break;
        }
    }
    out.search = BreakEvenSearch::Found;
    out.rv = hi;
    return out;
}

// position_gamma and position_theta are monetary. option_round_trip_monetary is too.
[[nodiscard]] BoundaryBreakEven BreakEvenWithBoundaryCosts(double forward, double position_gamma,
                                                           double position_theta, double gamma_in_futures,
                                                           double hedge_unit_cost, double delta_threshold,
                                                           double option_round_trip_monetary, double initial_hedge_cost,
                                                           double initial_futures_position, double cost_per_contract,
                                                           double holding_years);

}  // namespace te
