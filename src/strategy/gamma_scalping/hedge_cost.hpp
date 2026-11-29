#pragma once

// Expected futures cost of delta-hedging one option over a holding period.
// Price is a driftless Brownian motion with absolute volatility F * RV.
// Gamma, the futures spread, the fee and the slippage stay constant. Each
// hedge resets delta to zero, and the hedge size may be fractional. The count
// is a mean number of threshold hits, not a rounded trade count. The opening
// hedge and the closing hedge are not included. A small count is a rough
// estimate.
//
// Classic and effective gamma are separate. A missing smile leaves the
// effective fields empty. Zero gamma yields a zero count and, when the unit
// cost is known, a zero cost; the price threshold stays empty. A negative
// gamma is kept: the cost uses its absolute value. An unusable input stays
// empty. It is not written as zero.
//
// RV^2, 1/threshold, 1/threshold^2 and the year fraction are prepared when the
// scenario lists change. F^2 and the unit hedge cost are prepared when the
// futures quote changes. gamma^2 is prepared per option. The fill reuses those
// values and does not recompute greeks. The formula does not read the default
// scenario lists.
//
// Counts need a positive forward. Costs also need a live futures book. Fee
// and slippage are already in futures price units, on the same position size
// as gamma.

#include "strategy/gamma_scalping/gamma_score.hpp"

#include <cstddef>
#include <optional>
#include <span>
#include <vector>

namespace te {

struct RealizedVolScenario {
    double realized_volatility = 0;
    double realized_volatility_sq = 0;
};

struct DeltaThresholdScenario {
    double delta_threshold = 0;
    double inv_delta_threshold = 0;
    double inv_delta_threshold_sq = 0;
};

// Spread and unit cost are empty when the book is not live or not usable.
// Forward is set on its own: a bad quote does not erase a positive F.
struct FuturesHedgeMarket {
    double forward = 0;
    double forward_sq = 0;
    std::optional<double> futures_spread;
    std::optional<double> hedge_unit_cost;
};

// Squares are filled here, once per option, and reused for every scenario.
struct OptionHedgeGamma {
    double gamma = 0;
    double gamma_sq = 0;
    double gamma_effective = 0;
    double gamma_effective_sq = 0;
    bool classic_ok = false;
    bool effective_ok = false;
};

struct HedgeCostEstimate {
    double holding_seconds = 0;
    double realized_volatility = 0;
    double delta_threshold = 0;
    std::optional<double> hedge_price_threshold;
    std::optional<double> hedge_price_threshold_effective;
    std::optional<double> expected_hedge_count;
    std::optional<double> expected_hedge_count_effective;
    std::optional<double> hedge_trade_cost;
    std::optional<double> expected_hedge_cost;
    std::optional<double> expected_hedge_cost_effective;
};

// Empty when volatility is not finite or is negative.
[[nodiscard]] std::optional<RealizedVolScenario> MakeVolScenario(double realized_volatility);

// Empty when the threshold is not finite and strictly positive.
[[nodiscard]] std::optional<DeltaThresholdScenario> MakeDeltaThreshold(double delta_threshold);

// Invalid entries are left out.
[[nodiscard]] std::vector<RealizedVolScenario> MakeVolScenarios(std::span<const double> realized_volatilities);

[[nodiscard]] std::vector<DeltaThresholdScenario> MakeDeltaThresholds(std::span<const double> delta_thresholds);

// The formula does not read these. Seven vols, five thresholds.
[[nodiscard]] std::span<const double> DefaultRealizedVolatilities();

[[nodiscard]] std::span<const double> DefaultDeltaThresholds();

// Bid must be strictly positive. Ask may equal bid. quotes_live false leaves
// the spread and the unit cost empty.
[[nodiscard]] FuturesHedgeMarket MakeFuturesHedgeMarket(double forward, double bid, double ask, double fee,
                                                       double slippage, bool quotes_live);

// effective_ok false leaves the effective square unset, whatever value was passed.
[[nodiscard]] OptionHedgeGamma MakeOptionHedgeGamma(double gamma, double gamma_effective, bool effective_ok);

// One horizon, one RV, one threshold. A holding longer than expiry leaves the
// estimate empty. Greeks are not recomputed.
void FillHedgeCost(const OptionHedgeGamma& option, const FuturesHedgeMarket& book, const HoldingHorizon& horizon,
                   const RealizedVolScenario& vol, const DeltaThresholdScenario& band, double expiry_years,
                   HedgeCostEstimate& out);

// Row (h, v, d) is at ((h * vols.size()) + v) * bands.size() + d.
// False when out does not have one slot per combination; nothing is written then.
// No allocation. O(horizons * vols * thresholds), classic and effective together.
[[nodiscard]] bool FillHedgeGrid(const OptionHedgeGamma& option, const FuturesHedgeMarket& book,
                                 std::span<const HoldingHorizon> horizons,
                                 std::span<const RealizedVolScenario> vols,
                                 std::span<const DeltaThresholdScenario> bands, double expiry_years,
                                 std::span<HedgeCostEstimate> out);

}  // namespace te
