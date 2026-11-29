#pragma once

// Break-even realized vol of a long gamma position after theta, the option
// round trip, and the futures delta-hedge. The root is closed form. No scan
// over realized vol.
//
// gamma_net_of_hedge_costs is a coefficient in that PnL, not a greek. It does
// not size the hedge. Classic and effective gamma each use this same function;
// one call does not mix them. A missing break-even stays empty.
//
// Critical delta is computed once per option. Retention, the net gamma and
// 1/sqrt(retention) are computed once per delta threshold and reused for every
// holding period. Greeks and the option round trip are inputs, not recomputed.
//
// Status order: invalid smile, holding period, other inputs, non-positive
// gamma, hedge costs that eat the gamma income, a non-finite result, then a
// finite break-even. Retention below kBreakEvenRetentionUnstable is still
// reported when the result is finite, and unstable is set. A large finite
// break-even is not capped.

#include "strategy/gamma_scalping/gamma_score.hpp"

#include <optional>
#include <span>
#include <vector>

namespace te {

// Retention this close to zero is a finite result with a numerical warning.
inline constexpr double kBreakEvenRetentionUnstable = 1e-8;

enum class TotalBreakEvenStatus {
    Valid,
    InvalidInput,
    NonPositiveGamma,
    HedgeCostsExceedGammaIncome,
    InvalidSmile,
    InvalidHoldingPeriod,
    NumericalError,
};

// Quotes and costs are the step 12 and step 13 results, already in price units.
struct TotalBreakEvenMarket {
    double forward = 0;
    double theta = 0;
    double option_round_trip = 0;
    double hedge_unit_cost = 0;
    bool quotes_ok = false;
};

// One model: classic or effective. break_even_rv is the step 11 value.
// model_ok is false when this model has no smile.
struct TotalBreakEvenModel {
    double gamma = 0;
    std::optional<double> break_even_rv;
    bool model_ok = true;
};

struct TotalBreakEven {
    double holding_seconds = 0;
    double delta_threshold = 0;
    std::optional<double> critical_delta_threshold;
    std::optional<double> delta_threshold_multiplier;
    std::optional<double> hedge_cost_ratio;
    std::optional<double> gamma_retention_factor;
    std::optional<double> gamma_net_of_hedge_costs;
    std::optional<double> break_even_rv_total;
    std::optional<double> hedge_rv_cost_premium;
    std::optional<double> total_rv_cost_premium;
    TotalBreakEvenStatus status = TotalBreakEvenStatus::InvalidInput;
    bool unstable = false;
};

// break_even_with_costs is the step 12 value for this horizon. Empty falls
// back to the direct formula. A value that is not finite and positive is
// invalid input.
void FillTotalBreakEven(const TotalBreakEvenMarket& market, const TotalBreakEvenModel& model,
                        const std::optional<double>& break_even_with_costs, double delta_threshold,
                        const HoldingHorizon& horizon, double expiry_years, TotalBreakEven& out);

// Row (h, d) is at h * delta_thresholds.size() + d.
// break_even_with_costs has one entry per horizon. False when the spans do not
// match; nothing is written then. No allocation.
[[nodiscard]] bool FillTotalBreakEvenGrid(const TotalBreakEvenMarket& market, const TotalBreakEvenModel& model,
                                          std::span<const HoldingHorizon> horizons,
                                          std::span<const std::optional<double>> break_even_with_costs,
                                          std::span<const double> delta_thresholds, double expiry_years,
                                          std::span<TotalBreakEven> out);

// Ascending break-even. A row without a finite result is left out. Ties keep
// the input order. The strike list is not rearranged.
[[nodiscard]] std::vector<double> RankTotalBreakEven(std::span<const StrikeAnalytics> rows,
                                                     std::span<const TotalBreakEven> totals);

}  // namespace te
