#pragma once

// Dynamic delta-hedge threshold. The raw threshold is a multiple of the
// critical threshold, using |gamma|. One call takes one delta and the gamma
// of the same model. Standard delta is not paired with effective gamma.
//
// m > 1 is the working range. m = 1 is the critical boundary and is accepted
// for diagnostics. The multiplier is chosen outside this function. A smaller
// break-even does not pick it. Critical delta is taken from the caller when
// step 14 already produced it, otherwise computed once and reused across
// multipliers. 1/m is prepared with the scenario list. Greeks are not
// recomputed. Break-even RV is FillTotalBreakEven at this threshold, not a
// second copy of that formula. No orders are sent, and the trade is not rounded.
//
// Without a clamp the futures move that reaches the threshold is
// 2 * m * unit cost and does not depend on gamma. After a clamp the cost
// ratio and the retention are recomputed from the dynamic threshold. A
// threshold at or below the critical level sets is_below_critical_threshold.
// The residual-delta limit is not widened to restore the gamma income. Stale
// quotes suppress the signal.

#include "strategy/gamma_scalping/gamma_score.hpp"

#include <optional>
#include <span>
#include <vector>

namespace te {

enum class DeltaHedgeModel { Standard, StickyMoneyness };

enum class DynamicHedgeStatus {
    Valid,
    InvalidInput,
    InvalidSmile,
    StaleMarketData,
    NumericalError,
};

// inv_multiplier is 1/multiplier, filled when the scenario list changes.
// multiplier >= 1. The value 1 is the critical boundary.
struct HedgeMultiplier {
    double multiplier = 0;
    double inv_multiplier = 0;
};

struct DeltaThresholdBand {
    double min_delta_threshold = 0;
    double max_delta_threshold = 0;
};

// One option, one model. critical_delta_threshold, when set, is the step 14
// value and is not recomputed. quotes_fresh false suppresses the hedge signal.
// Positive hedge_position is long futures.
struct DynamicHedgeView {
    DeltaHedgeModel model = DeltaHedgeModel::Standard;
    double forward = 0;
    double gamma = 0;
    double delta = 0;
    double hedge_position = 0;
    double hedge_unit_cost = 0;
    std::optional<double> critical_delta_threshold;
    bool quotes_fresh = false;
    bool model_ok = true;
};

struct DynamicHedge {
    double threshold_multiplier = 0;
    double critical_delta_threshold = 0;
    double raw_delta_threshold = 0;
    double dynamic_delta_threshold = 0;
    std::optional<double> actual_threshold_multiplier;
    std::optional<double> hedge_price_threshold;
    std::optional<double> hedge_relative_price_threshold;
    std::optional<double> hedge_price_threshold_bps;
    std::optional<double> hedge_cost_ratio;
    std::optional<double> gamma_retention_factor;
    double residual_delta_rms = 0;
    double max_residual_delta = 0;
    double net_delta = 0;
    bool should_hedge = false;
    double target_hedge_trade = 0;
    double estimated_hedge_trade_cost = 0;
    bool is_min_threshold_applied = false;
    bool is_max_threshold_applied = false;
    bool is_below_critical_threshold = false;
    DynamicHedgeStatus status = DynamicHedgeStatus::InvalidInput;
};

// Empty unless the multiplier is finite and at least one.
[[nodiscard]] std::optional<HedgeMultiplier> MakeHedgeMultiplier(double multiplier);

// Invalid entries are left out. The formula does not read the default list.
[[nodiscard]] std::vector<HedgeMultiplier> MakeHedgeMultipliers(std::span<const double> multipliers);

// Six research multipliers. The formula does not read this.
[[nodiscard]] std::span<const double> DefaultHedgeMultipliers();

// Empty unless min is finite and positive and max is finite and at least min.
[[nodiscard]] std::optional<DeltaThresholdBand> MakeDeltaThresholdBand(double min_delta_threshold,
                                                                      double max_delta_threshold);

void FillDynamicHedge(const DynamicHedgeView& view, const DeltaThresholdBand& band,
                      const HedgeMultiplier& multiplier, DynamicHedge& out);

// out[i] is multipliers[i]. False when the span length differs; nothing is
// written then. No allocation. Critical delta is resolved once.
[[nodiscard]] bool FillDynamicHedgeGrid(const DynamicHedgeView& view, const DeltaThresholdBand& band,
                                        std::span<const HedgeMultiplier> multipliers,
                                        std::span<DynamicHedge> out);

}  // namespace te
