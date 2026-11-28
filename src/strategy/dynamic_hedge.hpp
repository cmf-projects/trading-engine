#pragma once

// Dynamic delta-hedge threshold. The raw threshold is a multiple of the
// critical threshold from step 14, using |gamma|. One call takes one delta
// and the gamma of the same model. Standard delta is not paired with
// effective gamma.
//
// The multiplier is chosen outside this function. A smaller break-even does
// not pick it. Critical delta is computed once per option and reused across
// multipliers. 1/multiplier is prepared with the scenario list. Greeks are
// not recomputed. No orders are sent, and the hedge quantity is not rounded.
//
// Without a clamp, the futures price move that reaches the threshold is
// 2 * multiplier * unit cost and does not depend on gamma. After a clamp the
// cost ratio, the retention and the break-even are recomputed from the
// applied threshold. A max clamp at or below the critical threshold is
// RiskCostConflict: the residual-delta limit wins, and the hedge signal is
// still allowed. Stale quotes suppress the signal.

#include "strategy/gamma_score.hpp"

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
    RiskCostConflict,
    NumericalError,
};

// inv_multiplier is 1/multiplier, filled when the scenario list changes.
struct HedgeMultiplier {
    double multiplier = 0;
    double inv_multiplier = 0;
};

struct DeltaThresholdBand {
    double min_delta_threshold = 0;
    double max_delta_threshold = 0;
};

// One option, one model. break_even_rv_with_costs is the step 12 value.
// quotes_fresh false suppresses the hedge signal.
struct DynamicHedgeView {
    DeltaHedgeModel model = DeltaHedgeModel::Standard;
    double gamma = 0;
    double delta = 0;
    double futures_position = 0;
    double hedge_unit_cost = 0;
    std::optional<double> break_even_rv_with_costs;
    bool quotes_fresh = false;
    bool model_ok = true;
};

struct DynamicHedge {
    double hedge_threshold_multiplier = 0;
    double critical_delta_threshold = 0;
    double raw_delta_threshold = 0;
    double applied_delta_threshold = 0;
    std::optional<double> hedge_price_threshold;
    std::optional<double> hedge_cost_ratio;
    std::optional<double> gamma_retention_factor;
    double residual_delta = 0;
    bool hedge_required = false;
    double hedge_quantity = 0;
    bool min_threshold_applied = false;
    bool max_threshold_applied = false;
    std::optional<double> break_even_rv_total;
    DynamicHedgeStatus status = DynamicHedgeStatus::InvalidInput;
};

// Empty unless the multiplier is finite and strictly greater than one.
[[nodiscard]] std::optional<HedgeMultiplier> MakeHedgeMultiplier(double multiplier);

// Invalid entries are left out. The formula does not read the default list.
[[nodiscard]] std::vector<HedgeMultiplier> MakeHedgeMultipliers(std::span<const double> multipliers);

[[nodiscard]] std::span<const double> DefaultHedgeMultipliers();

// Empty unless min is finite and positive and max is finite and at least min.
[[nodiscard]] std::optional<DeltaThresholdBand> MakeDeltaThresholdBand(double min_delta_threshold,
                                                                      double max_delta_threshold);

void FillDynamicHedge(const DynamicHedgeView& view, const DeltaThresholdBand& band,
                      const HedgeMultiplier& multiplier, DynamicHedge& out);

// out[i] is multipliers[i]. False when the span length differs; nothing is
// written then. No allocation. Critical delta is computed once.
[[nodiscard]] bool FillDynamicHedgeGrid(const DynamicHedgeView& view, const DeltaThresholdBand& band,
                                        std::span<const HedgeMultiplier> multipliers,
                                        std::span<DynamicHedge> out);

}  // namespace te
