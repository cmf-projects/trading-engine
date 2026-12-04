#pragma once

// Ranking of long-gamma option candidates. One candidate is one option, one
// quantity, one holding period, one hedge multiplier, and one greek model.
// A call and a put of the same strike stay separate.
//
// Comparable names share an expiration, a holding period, a realized-vol
// model, a greek model, a hedge multiplier, and a cost mode. Ranked lists are
// index vectors. The chain order, the Kalman state, and the smile knots are
// not rearranged.
//
// Fixed quantity uses the configured size. A premium budget picks the largest
// step-aligned size that fits the ask cash and, when the ask size is known,
// the size posted there. Position greeks, the dynamic threshold, the opening
// hedge, and Expected PnL are then computed at that size. A one-lot PnL is
// not multiplied by the quantity: the futures lot does not scale that way.
//
// The score is conservative expected cash PnL divided by the premium paid.
// Gamma, theta, and the option spread are already inside that cash figure and
// are not weighted again. The spread still has its own liquidity limits.
// Residual delta is a limit, not a penalty added to the score. Vega, vanna,
// and volga are stored and left out of the score.
//
// A haircut is a stress of the forecast, not a confidence interval. Variance
// is scaled by the square of the remaining forecast. Pareto is optional and
// is not part of the per-quote path. Nothing here sends an order, changes a
// position, or closes a position because the leading strike changed.

#include "strategy/gamma_scalping/expected_pnl.hpp"

#include <cstdint>
#include <optional>
#include <span>
#include <vector>

namespace te {

inline constexpr int kStrikeRankVersion = 1;
inline constexpr int kMaxRejectReasons = 12;

enum class RankMode { Working, Research };

enum class StrikeQuantityMode { Fixed, PremiumBudget };

enum class RankKey {
    NetPnl,
    ReturnOnPremium,
    PnlPerHour,
    BreakEven,
    RelativeVarianceEdge,
    ConservativePnl,
    StrikeScore,
};

enum class StrikeStatus : std::uint8_t { Rejected, Eligible };

// Reasons are kept. A rejected name is not promoted because the rest failed.
enum class RejectReason : std::uint8_t {
    MissingQuotes = 1,
    StaleQuotes,
    InvalidBid,
    InvalidAsk,
    CrossedBook,
    MissingIv,
    MissingGreeks,
    NonPositiveGamma,
    InvalidForecast,
    HorizonPastExpiry,
    MissingBreakEven,
    NetPnlBelowMinimum,
    InitialHedgeBeyondRisk,
    InvalidEffectiveSmile,
    SpreadTooWide,
    BidTooThin,
    AskTooThin,
    EntryCoverage,
    ExitCoverage,
    QuoteTooOld,
    ShortDated,
    AskSize,
    ResidualDeltaStress,
    NegativeConservativePnl,
    InvalidPremium,
    InvalidQuantity,
    InvalidHaircut,
    NumericalError,
};

// Downside forecast multiples. Integrated variance uses the square.
[[nodiscard]] std::span<const double> DefaultStrikeScenarioMultipliers();

// Research haircuts. The formula does not read this list.
[[nodiscard]] std::span<const double> DefaultForecastHaircuts();

struct Liquidity {
    double spread = 0;
    double relative_spread = 0;
    double relative_spread_bps = 0;
    std::optional<double> entry_coverage;
    std::optional<double> exit_coverage;
    std::optional<double> combined_coverage;
    bool quotes_ok = false;
};

// Ask size is the entry. Bid size is only a hint of exit liquidity.
// A missing size leaves the coverage empty. It is not stored as zero.
[[nodiscard]] Liquidity MeasureLiquidity(double bid, double ask, double mid, double quantity,
                                         const std::optional<double>& bid_quantity,
                                         const std::optional<double>& ask_quantity);

struct VolMargin {
    std::optional<double> volatility_edge;
    std::optional<double> variance_edge;
    std::optional<double> relative_variance_edge;
    std::optional<double> relative_volatility_edge;
    std::optional<double> forecast_tolerance;
};

// Ratios that would divide by a zero forecast are left empty.
[[nodiscard]] VolMargin MeasureVolMargin(double forecast_rv, double break_even_rv);

struct ConservativeForecast {
    double conservative_rv = 0;
    double forecast_annualized_variance = 0;
    double conservative_annualized_variance = 0;
    double conservative_integrated_variance = 0;
    bool ok = false;
};

// Haircut is in [0, 1]. Integrated variance scales by (1 - haircut)^2.
// When has_integrated is false, annualized variance is forecast_rv squared.
[[nodiscard]] ConservativeForecast MakeConservativeForecast(double forecast_rv, double haircut, double holding_years,
                                                           double integrated_variance, bool has_integrated);

struct PremiumSize {
    double quantity = 0;
    double premium_per_contract = 0;
    double spent = 0;
    bool capped_by_ask = false;
    bool ok = false;
};

// Largest step-aligned quantity with quantity * (ask * multiplier + entry fee)
// within the budget. cap_to_ask limits it by the posted ask size when that
// size is known. A missing ask size does not cap and is not a zero size.
[[nodiscard]] PremiumSize SizeForPremiumBudget(double budget, double ask, double multiplier, double step,
                                               double entry_fee_per_contract,
                                               const std::optional<double>& ask_quantity, bool cap_to_ask);

struct DeltaStress {
    double residual_delta_monetary = 0;
    double stress_price_move = 0;
    double residual_delta_stress_loss = 0;
    bool ok = false;
};

// Cash per futures-equivalent residual, times |F * fraction|. Not a VaR.
[[nodiscard]] DeltaStress ResidualDeltaStress(double residual_delta_in_futures, double futures_multiplier,
                                              double forward, double stress_move_fraction);

// Black-76 vega is per unit of absolute IV. One vol point is then 0.01.
// already_per_point skips that scale. Empty when the vega is not finite.
[[nodiscard]] std::optional<double> VegaPnlPerVolPoint(double position_vega, bool already_per_point);

struct StrikeCandidate {
    int instrument_id = 0;
    double expiration = 0;
    double strike = 0;
    int option_type = 1;
    double option_quantity = 0;
    double holding_seconds = 0;
    double threshold_multiplier = 0;
    DeltaHedgeModel greeks_model = DeltaHedgeModel::Standard;
    VolModel forecast_model = VolModel::Rolling;
    double snapshot_timestamp = 0;
    int cost_mode = 0;
    double time_to_expiration = 0;
    double quote_age = 0;

    // Standard long-option forecast before any futures hedge. Diagnostic only.
    std::optional<OptionPnL> option_pnl;
    std::optional<double> option_break_even_rv;
    double option_premium_paid = 0;
    double expected_net_pnl = 0;
    std::optional<double> expected_return_on_premium;
    std::optional<double> expected_pnl_per_hour;
    std::optional<double> premium_time_adjusted_score;
    double conservative_expected_pnl = 0;
    std::optional<double> conservative_expected_return_on_premium;
    std::optional<double> strike_score;

    double forecast_rv = 0;
    double conservative_rv = 0;
    std::optional<double> break_even_rv_with_boundary_costs;
    std::optional<double> volatility_edge;
    std::optional<double> variance_edge;
    std::optional<double> relative_variance_edge;
    std::optional<double> relative_volatility_edge;
    std::optional<double> forecast_tolerance;

    double option_spread = 0;
    double relative_option_spread = 0;
    double relative_option_spread_bps = 0;
    std::optional<double> entry_liquidity_coverage;
    std::optional<double> exit_liquidity_coverage;
    std::optional<double> combined_liquidity_coverage;
    std::optional<double> bid_quantity;
    std::optional<double> ask_quantity;

    double initial_residual_delta = 0;
    double residual_delta_rms = 0;
    double dynamic_delta_threshold = 0;
    double executable_delta_threshold = 0;
    bool is_risk_limit_incompatible_with_lot_size = false;
    double residual_delta_stress_loss = 0;
    double position_vega = 0;
    double position_vanna = 0;
    double position_volga = 0;
    std::optional<double> vega_pnl_per_vol_point;

    double base_expected_pnl = 0;
    double worst_scenario_pnl = 0;
    int positive_scenario_count = 0;
    int total_scenario_count = 0;

    // Gates. The filter reads these and does not recompute the models.
    bool quotes_present = false;
    bool quotes_fresh = false;
    bool bid_valid = false;
    bool ask_valid = false;
    bool book_crossed = false;
    bool iv_ok = false;
    bool greeks_ok = false;
    bool gamma_positive = false;
    bool forecast_ok = false;
    bool horizon_ok = false;
    bool effective_model_ok = true;
    bool haircut_ok = true;
    bool quantity_ok = false;
    bool setup_ok = true;
    bool hedge_checked = false;
    bool initial_hedge_within_risk = false;
    bool pnl_ok = false;
    bool conservative_ok = false;
    bool premium_ok = false;
    bool score_finite = false;
    bool sized_within_ask = true;

    bool is_eligible = false;
    bool is_pareto_optimal = false;
    bool has_positive_expected_pnl = false;
    bool has_positive_conservative_pnl = false;
    RejectReason rejection_reasons[kMaxRejectReasons]{};
    int rejection_count = 0;
    int rank = 0;
    StrikeStatus status = StrikeStatus::Rejected;
};

struct StrikeFilter {
    double min_expected_net_pnl = 0;
    bool check_min_net_pnl = true;
    bool reject_non_positive_conservative = false;
    bool best_price_only = true;
    bool reject_lot_incompatible = false;
    std::optional<double> max_relative_spread;
    std::optional<double> min_bid_quantity;
    std::optional<double> min_ask_quantity;
    std::optional<double> min_entry_coverage;
    std::optional<double> min_exit_coverage;
    std::optional<double> max_quote_age;
    std::optional<double> min_time_to_expiration;
    std::optional<double> max_residual_delta_stress_loss;
    std::optional<double> max_abs_initial_residual;
};

// Fills return, score, per-hour figures, and the break-even margin.
// Does not subtract the spread again.
void FillStrikeScores(StrikeCandidate& row);

// Writes reasons, eligibility, and status. Clears any previous reasons.
void ApplyStrikeFilter(StrikeCandidate& row, const StrikeFilter& filter);

[[nodiscard]] bool HasRejectReason(const StrikeCandidate& row, RejectReason reason) noexcept;

// Strict weak order. Break-even ascends. The other keys descend.
// Ties: larger conservative PnL, larger net PnL, larger volatility edge,
// then smaller instrument id, option type, and strike.
[[nodiscard]] bool CandidatePrecedes(const StrikeCandidate& left, const StrikeCandidate& right, RankKey key) noexcept;

// Sorts ids in place. Each id must point into rows.
void SortCandidateIds(std::span<const StrikeCandidate> rows, RankKey key, std::span<int> ids);

// The first min(k, ids.size()) entries become the best, in order.
void PartialSortCandidateIds(std::span<const StrikeCandidate> rows, RankKey key, std::span<int> ids, int k);

// left dominates right when it is no worse on conservative PnL (more),
// premium (less), and delta stress (less), and strictly better on one.
[[nodiscard]] bool DominatesCandidate(const StrikeCandidate& left, const StrikeCandidate& right) noexcept;

// Marks the undominated subset of ids. Other rows are left unchanged.
void MarkPareto(std::span<StrikeCandidate> rows, std::span<const int> ids);

// Empty when the factors are not ready, the haircut is outside [0, 1],
// or the premium is not positive. Costs inside the factors stay put.
// Only the integrated variance is scaled, by (1 - haircut)^2.
[[nodiscard]] std::optional<double> ConservativeStrikeScore(const PnLFactors& factors, double integrated_variance,
                                                            double forecast_rv, double haircut, double premium);

// One option, per contract, without the multiplier. The ranker scales the
// greeks by the chosen quantity. It does not invert a new implied vol and
// does not rebuild the smile.
struct StrikeOffer {
    int instrument_id = 0;
    double expiration = 0;
    double strike = 0;
    int option_type = 1;
    int cost_mode = 0;
    double time_to_expiration = 0;
    double quote_timestamp = 0;

    double forward = 0;
    double bid = 0;
    double ask = 0;
    double mid = 0;
    std::optional<double> bid_quantity;
    std::optional<double> ask_quantity;
    bool quotes_fresh = false;
    bool iv_ok = false;
    bool greeks_ok = false;
    bool smile_ok = true;

    double delta = 0;
    double gamma = 0;
    double theta = 0;
    double vega = 0;
    double vanna = 0;
    double volga = 0;
    double delta_effective = 0;
    double gamma_effective = 0;
    bool vega_is_per_vol_point = false;

    double forecast_rv = 0;
    double forecast_integrated_variance = 0;
    bool forecast_has_integrated = false;
    bool forecast_valid = false;
    double forecast_horizon_seconds = 0;
    double forecast_timestamp = 0;
    VolModel forecast_model = VolModel::Rolling;
    DeltaHedgeModel greeks_model = DeltaHedgeModel::Standard;

    // PnL currency per quoted point per contract (contract multiplier times FX).
    // Fees below are already in PnL currency per contract.
    double option_multiplier = 0;
    double round_trip_fee_per_contract = 0;
    double entry_fee_per_contract = 0;
    FuturesBook futures;
};

struct RankPolicy {
    RankMode mode = RankMode::Working;
    StrikeQuantityMode quantity_mode = StrikeQuantityMode::Fixed;
    double option_quantity = 0;
    double quantity_step = 1;
    double option_premium_budget = 0;
    double forecast_haircut = 0;
    double holding_seconds = 0;
    double threshold_multiplier = 1;
    double stress_move_fraction = 0;
    double snapshot_timestamp = 0;
    double futures_position = 0;
    LotRules lot{};
    DeltaThresholdBand band{};
    StrikeFilter filter{};
    int top_k = 0;
    bool keep_rejected = true;
    bool pareto = false;
    // ExistingEstimate keeps step 16. Brownian recomputes the final hedge from
    // the forecast variance so a single name stays comparable with a portfolio.
    FinalHedgeModel final_hedge = FinalHedgeModel::ExistingEstimate;
    // Empty selects DefaultStrikeScenarioMultipliers. The memory must outlive the call.
    std::span<const double> scenario_multipliers{};
};

struct RankGroup {
    double expiration = 0;
    double holding_seconds = 0;
    VolModel forecast_model = VolModel::Rolling;
    DeltaHedgeModel greeks_model = DeltaHedgeModel::Standard;
    double threshold_multiplier = 0;
    int cost_mode = 0;
    std::vector<int> members;
    std::vector<int> eligible;
    std::vector<int> by_net_pnl;
    std::vector<int> by_return_on_premium;
    std::vector<int> by_pnl_per_hour;
    std::vector<int> by_break_even;
    std::vector<int> by_relative_variance_edge;
    std::vector<int> by_conservative_pnl;
    std::vector<int> by_strike_score;
    std::vector<int> top;
    std::vector<int> pareto;
};

struct RankResult {
    // Input order. Rejected rows stay when keep_rejected is set.
    // Ranked lists point here and contain only eligible rows.
    std::vector<StrikeCandidate> candidates;
    std::vector<RankGroup> groups;
};

// One pass over offers. Ranked lists are empty when nothing is eligible.
// Does not send an order and does not read or write a position.
void RankOffers(std::span<const StrikeOffer> offers, const RankPolicy& policy, RankResult& out);

}  // namespace te
