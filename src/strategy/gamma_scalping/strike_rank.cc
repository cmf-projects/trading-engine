#include "strategy/gamma_scalping/strike_rank.hpp"

#include <algorithm>
#include <cmath>
#include <limits>

namespace te {
namespace {

constexpr double kScenarios[] = {1.00, 0.95, 0.90, 0.80, 0.70};
constexpr double kHaircuts[] = {0.0, 0.05, 0.10, 0.20, 0.30};

[[nodiscard]] bool Finite(double value) noexcept { return std::isfinite(value); }

[[nodiscard]] bool Close(double left, double right) noexcept {
    const double scale = std::max(1.0, std::max(std::abs(left), std::abs(right)));
    return Finite(left) && Finite(right) && std::abs(left - right) <= 1e-9 * scale;
}

[[nodiscard]] bool OnStep(double quantity, double step) noexcept {
    if (!Finite(quantity) || !(quantity > 0.0) || !Finite(step) || !(step > 0.0)) {
        return false;
    }
    const double ticks = quantity / step;
    if (!Finite(ticks)) {
        return false;
    }
    const double nearest = std::round(ticks);
    return nearest >= 1.0 && std::abs(ticks - nearest) <= 1e-8 * std::max(1.0, std::abs(ticks));
}

[[nodiscard]] double FloorToStep(double amount, double step) noexcept {
    if (!Finite(amount) || amount < 0.0 || !Finite(step) || !(step > 0.0)) {
        return 0.0;
    }
    const double ticks = std::floor(amount / step + 1e-9);
    if (!Finite(ticks) || ticks < 0.0 || ticks > 1e15) {
        return 0.0;
    }
    return ticks * step;
}

void AddReason(StrikeCandidate& row, RejectReason reason) noexcept {
    if (row.rejection_count >= kMaxRejectReasons) {
        return;
    }
    for (int i = 0; i < row.rejection_count; ++i) {
        if (row.rejection_reasons[i] == reason) {
            return;
        }
    }
    row.rejection_reasons[row.rejection_count++] = reason;
}

void CopyIdentity(const StrikeOffer& offer, const RankPolicy& policy, StrikeCandidate& row) noexcept {
    row.instrument_id = offer.instrument_id;
    row.expiration = offer.expiration;
    row.strike = offer.strike;
    row.option_type = offer.option_type;
    row.holding_seconds = policy.holding_seconds;
    row.threshold_multiplier = policy.threshold_multiplier;
    row.greeks_model = offer.greeks_model;
    row.forecast_model = offer.forecast_model;
    row.snapshot_timestamp = policy.snapshot_timestamp;
    row.cost_mode = offer.cost_mode;
    row.time_to_expiration = offer.time_to_expiration;
    row.forecast_rv = offer.forecast_rv;
    row.bid_quantity = offer.bid_quantity;
    row.ask_quantity = offer.ask_quantity;
    if (Finite(policy.snapshot_timestamp) && Finite(offer.quote_timestamp)) {
        const double age = policy.snapshot_timestamp - offer.quote_timestamp;
        row.quote_age = age > 0.0 ? age : 0.0;
    }
}

void AssessGates(const StrikeOffer& offer, const RankPolicy& policy, StrikeCandidate& row) noexcept {
    const bool bid_finite = Finite(offer.bid);
    const bool ask_finite = Finite(offer.ask);
    row.quotes_present = bid_finite && ask_finite;
    row.bid_valid = bid_finite && offer.bid > 0.0;
    row.ask_valid = ask_finite && offer.ask > 0.0;
    row.book_crossed = row.bid_valid && row.ask_valid && offer.ask < offer.bid;
    row.quotes_fresh = offer.quotes_fresh && offer.futures.quotes_fresh;
    row.iv_ok = offer.iv_ok;
    row.greeks_ok = offer.greeks_ok && Finite(offer.delta) && Finite(offer.gamma) && Finite(offer.theta) &&
                    Finite(offer.vega) && Finite(offer.vanna) && Finite(offer.volga);
    const bool sticky = offer.greeks_model == DeltaHedgeModel::StickyMoneyness;
    row.effective_model_ok = !sticky || (offer.smile_ok && Finite(offer.delta_effective) &&
                                         Finite(offer.gamma_effective));
    if (sticky) {
        row.gamma_positive = row.effective_model_ok && offer.gamma_effective > 0.0;
    } else {
        row.gamma_positive = Finite(offer.gamma) && offer.gamma > 0.0;
    }
    row.forecast_ok = offer.forecast_valid && Finite(offer.forecast_rv) && offer.forecast_rv >= 0.0;
    if (offer.forecast_has_integrated &&
        (!Finite(offer.forecast_integrated_variance) || offer.forecast_integrated_variance < 0.0)) {
        row.forecast_ok = false;
    }
    if (offer.forecast_horizon_seconds > 0.0 && !Close(offer.forecast_horizon_seconds, policy.holding_seconds)) {
        row.forecast_ok = false;
    }
    const double years = policy.holding_seconds / kSecondsPerYear;
    row.horizon_ok = Finite(policy.holding_seconds) && policy.holding_seconds > 0.0 && Finite(years) && years > 0.0;
    if (offer.time_to_expiration > 0.0 && !(years < offer.time_to_expiration || Close(years, offer.time_to_expiration))) {
        row.horizon_ok = false;
    }
    row.haircut_ok =
        Finite(policy.forecast_haircut) && policy.forecast_haircut >= 0.0 && policy.forecast_haircut <= 1.0;
}

[[nodiscard]] bool QuotesUsable(const StrikeCandidate& row) noexcept {
    return row.quotes_present && row.bid_valid && row.ask_valid && !row.book_crossed && row.quotes_fresh;
}

void ApplyLiquidity(const StrikeOffer& offer, double quantity, StrikeCandidate& row) noexcept {
    const double mid = Finite(offer.mid) && offer.mid > 0.0 ? offer.mid : 0.5 * (offer.bid + offer.ask);
    const Liquidity book = MeasureLiquidity(offer.bid, offer.ask, mid, quantity, offer.bid_quantity, offer.ask_quantity);
    row.option_spread = book.spread;
    row.relative_option_spread = book.relative_spread;
    row.relative_option_spread_bps = book.relative_spread_bps;
    row.entry_liquidity_coverage = book.entry_coverage;
    row.exit_liquidity_coverage = book.exit_coverage;
    row.combined_liquidity_coverage = book.combined_coverage;
    if (offer.ask_quantity && Finite(*offer.ask_quantity) && *offer.ask_quantity >= 0.0 && quantity > *offer.ask_quantity) {
        row.sized_within_ask = false;
    } else {
        row.sized_within_ask = true;
    }
}

[[nodiscard]] double ChosenQuantity(const StrikeOffer& offer, const RankPolicy& policy, bool& capped) noexcept {
    capped = false;
    if (policy.quantity_mode == StrikeQuantityMode::Fixed) {
        return policy.option_quantity;
    }
    // Budget sizing never assumes the whole order lifts the best ask.
    const PremiumSize sized =
        SizeForPremiumBudget(policy.option_premium_budget, offer.ask, offer.option_multiplier, policy.quantity_step,
                             offer.entry_fee_per_contract, offer.ask_quantity, true);
    capped = sized.capped_by_ask;
    return sized.ok ? sized.quantity : 0.0;
}

[[nodiscard]] bool SameGroup(const StrikeCandidate& left, const StrikeCandidate& right) noexcept {
    return Close(left.expiration, right.expiration) && Close(left.holding_seconds, right.holding_seconds) &&
           left.forecast_model == right.forecast_model && left.greeks_model == right.greeks_model &&
           Close(left.threshold_multiplier, right.threshold_multiplier) && left.cost_mode == right.cost_mode;
}

enum class OptionalOrder { Ascending, Descending };

[[nodiscard]] int CompareOptional(const std::optional<double>& left, const std::optional<double>& right,
                                  OptionalOrder order) noexcept {
    const bool left_ok = left && Finite(*left);
    const bool right_ok = right && Finite(*right);
    if (left_ok != right_ok) {
        return left_ok ? -1 : 1;
    }
    if (!left_ok || *left == *right) {
        return 0;
    }
    const bool left_smaller = *left < *right;
    if (order == OptionalOrder::Ascending) {
        return left_smaller ? -1 : 1;
    }
    return left_smaller ? 1 : -1;
}

[[nodiscard]] int CompareFinite(double left, double right, OptionalOrder order) noexcept {
    const bool left_ok = Finite(left);
    const bool right_ok = Finite(right);
    if (left_ok != right_ok) {
        return left_ok ? -1 : 1;
    }
    if (!left_ok || left == right) {
        return 0;
    }
    const bool left_smaller = left < right;
    if (order == OptionalOrder::Ascending) {
        return left_smaller ? -1 : 1;
    }
    return left_smaller ? 1 : -1;
}

[[nodiscard]] int ComparePrimary(const StrikeCandidate& left, const StrikeCandidate& right, RankKey key) noexcept {
    switch (key) {
        case RankKey::NetPnl:
            return CompareFinite(left.expected_net_pnl, right.expected_net_pnl, OptionalOrder::Descending);
        case RankKey::ReturnOnPremium:
            return CompareOptional(left.expected_return_on_premium, right.expected_return_on_premium,
                                   OptionalOrder::Descending);
        case RankKey::PnlPerHour:
            return CompareOptional(left.expected_pnl_per_hour, right.expected_pnl_per_hour, OptionalOrder::Descending);
        case RankKey::BreakEven:
            return CompareOptional(left.break_even_rv_with_boundary_costs, right.break_even_rv_with_boundary_costs,
                                   OptionalOrder::Ascending);
        case RankKey::RelativeVarianceEdge:
            return CompareOptional(left.relative_variance_edge, right.relative_variance_edge, OptionalOrder::Descending);
        case RankKey::ConservativePnl:
            return CompareFinite(left.conservative_expected_pnl, right.conservative_expected_pnl,
                                 OptionalOrder::Descending);
        case RankKey::StrikeScore:
            return CompareOptional(left.strike_score, right.strike_score, OptionalOrder::Descending);
    }
    return 0;
}

struct ScenarioHedge {
    bool brownian = false;
    double delta_fut = 0;
    double gamma_fut = 0;
    double forward = 0;
    double cost_per_contract = 0;
    double base_final = 0;
};

void SummarizeScenarios(const PnLFactors& factors, double integrated, double forecast_rv, double base_pnl,
                        std::span<const double> multipliers, StrikeCandidate& row,
                        const ScenarioHedge& hedge = {}) noexcept {
    row.base_expected_pnl = base_pnl;
    row.worst_scenario_pnl = base_pnl;
    row.positive_scenario_count = 0;
    row.total_scenario_count = 0;
    if (!factors.ready) {
        return;
    }
    bool any = false;
    ExpectedPnLResult scenario;
    for (const double multiplier : multipliers) {
        if (!Finite(multiplier) || multiplier < 0.0) {
            continue;
        }
        const double rv = forecast_rv * multiplier;
        const double variance = integrated * multiplier * multiplier;
        EvaluateExpectedPnL(factors, variance, rv, scenario);
        if (!scenario.is_valid) {
            continue;
        }
        double pnl = scenario.expected_net_pnl;
        if (hedge.brownian) {
            const BrownianFinal close = EstimateBrownianFinal(hedge.delta_fut, hedge.gamma_fut, hedge.forward, variance,
                                                              hedge.cost_per_contract);
            if (!close.ok) {
                continue;
            }
            pnl += hedge.base_final - close.estimated_cost;
        }
        if (!any || pnl < row.worst_scenario_pnl) {
            row.worst_scenario_pnl = pnl;
        }
        any = true;
        ++row.total_scenario_count;
        if (pnl > 0.0) {
            ++row.positive_scenario_count;
        }
        if (Close(multiplier, 1.0)) {
            row.base_expected_pnl = pnl;
        }
    }
}

void PriceQuantity(const StrikeOffer& offer, const RankPolicy& policy, double quantity, StrikeCandidate& row) {
    row.option_quantity = quantity;
    row.quantity_ok = OnStep(quantity, policy.quantity_step);
    ApplyLiquidity(offer, quantity, row);
    if (!row.quantity_ok || !QuotesUsable(row) || !row.greeks_ok || !row.gamma_positive || !row.effective_model_ok ||
        !row.forecast_ok || !row.horizon_ok || !row.haircut_ok) {
        return;
    }
    if (!Finite(offer.option_multiplier) || !(offer.option_multiplier > 0.0) || !Finite(offer.forward) ||
        !(offer.forward > 0.0) || offer.round_trip_fee_per_contract < 0.0 || !Finite(offer.round_trip_fee_per_contract)) {
        row.setup_ok = false;
        return;
    }

    const std::optional<HedgeMultiplier> multiplier = MakeHedgeMultiplier(policy.threshold_multiplier);
    const std::optional<FuturesTradeCost> trade = MakeFuturesTradeCost(offer.futures);
    if (!multiplier || !trade || !(policy.lot.step > 0.0) || policy.lot.min_ticks < 1 ||
        !(policy.band.min_delta_threshold > 0.0) ||
        !(policy.band.max_delta_threshold >= policy.band.min_delta_threshold)) {
        row.setup_ok = false;
        return;
    }

    OptionExposure leg;
    leg.quantity = quantity;
    leg.multiplier = offer.option_multiplier;
    leg.delta = offer.delta;
    leg.gamma = offer.gamma;
    leg.theta = offer.theta;
    leg.vega = offer.vega;
    leg.delta_effective = offer.delta_effective;
    leg.gamma_effective = offer.gamma_effective;
    leg.effective_ok = row.effective_model_ok;
    const PositionExposure position = ExposureOf(leg);
    const std::optional<FuturesExposure> futures = ToFutures(position, offer.futures.multiplier);
    if (!futures) {
        row.setup_ok = false;
        return;
    }

    const bool sticky = offer.greeks_model == DeltaHedgeModel::StickyMoneyness;
    DiscreteHedge hedge;
    FillDiscreteHedge(offer.greeks_model, position, policy.futures_position, offer.futures, *trade, *multiplier,
                      policy.band, policy.lot, hedge);
    if (hedge.status == DiscreteHedgeStatus::InvalidSmile) {
        row.effective_model_ok = false;
        return;
    }
    if (hedge.status == DiscreteHedgeStatus::StaleMarketData) {
        row.quotes_fresh = false;
        return;
    }
    if (hedge.status != DiscreteHedgeStatus::Valid || !(hedge.dynamic_delta_threshold > 0.0)) {
        row.setup_ok = false;
        return;
    }

    const InitialHedge initial =
        PlanInitialHedge(hedge.delta_in_futures, policy.futures_position, policy.lot, trade->cost_per_contract);
    row.hedge_checked = true;
    row.dynamic_delta_threshold = hedge.dynamic_delta_threshold;
    row.executable_delta_threshold = hedge.executable_delta_threshold;
    row.is_risk_limit_incompatible_with_lot_size = hedge.is_risk_limit_incompatible_with_lot_size;
    row.residual_delta_rms = hedge.dynamic_delta_threshold / std::sqrt(6.0);
    if (initial.status != DiscreteHedgeStatus::Valid) {
        row.initial_hedge_within_risk = false;
        return;
    }
    row.initial_residual_delta = initial.residual_delta;
    row.initial_hedge_within_risk = true;

    const double scale = quantity * offer.option_multiplier;
    row.position_vega = position.vega;
    row.position_vanna = scale * offer.vanna;
    row.position_volga = scale * offer.volga;
    row.vega_pnl_per_vol_point = VegaPnlPerVolPoint(row.position_vega, offer.vega_is_per_vol_point);

    const double fees = quantity * offer.round_trip_fee_per_contract;
    const std::optional<OptionRoundTrip> round_trip =
        MakeOptionRoundTrip(quantity, offer.option_multiplier, offer.bid, offer.ask, fees);
    if (!round_trip) {
        row.setup_ok = false;
        return;
    }
    const double premium = scale * offer.ask;
    const double delta_fut = sticky ? futures->delta_effective : futures->delta;
    const double gamma_fut = sticky ? futures->gamma_effective : futures->gamma;
    const double years = policy.holding_seconds / kSecondsPerYear;
    const double integrated = offer.forecast_has_integrated ? offer.forecast_integrated_variance
                                                            : offer.forecast_rv * offer.forecast_rv * years;
    const bool brownian = policy.final_hedge == FinalHedgeModel::Brownian;
    double final_cost = std::abs(initial.futures_position) * trade->cost_per_contract;
    if (brownian) {
        const BrownianFinal close =
            EstimateBrownianFinal(delta_fut, gamma_fut, offer.forward, integrated, trade->cost_per_contract);
        if (!close.ok) {
            row.setup_ok = false;
            return;
        }
        final_cost = close.estimated_cost;
    }
    if (!Finite(premium) || premium < 0.0 || !Finite(final_cost)) {
        row.setup_ok = false;
        return;
    }

    ExpectedPnLInput input;
    input.instrument_id = offer.instrument_id;
    input.expiration = offer.expiration;
    input.strike = offer.strike;
    input.option_type = offer.option_type;
    input.greeks_model = offer.greeks_model;
    input.forecast_model = offer.forecast_model;
    input.forecast_timestamp = offer.forecast_timestamp;
    input.holding_seconds = policy.holding_seconds;
    input.option_quantity = quantity;
    input.threshold_multiplier = policy.threshold_multiplier;
    input.delta_threshold = hedge.dynamic_delta_threshold;
    input.threshold_kind = ThresholdKind::Dynamic;
    input.forward = offer.forward;
    input.position_gamma = sticky ? position.gamma_effective : position.gamma;
    input.position_theta = position.theta;
    input.gamma_in_futures = sticky ? futures->gamma_effective : futures->gamma;
    input.option_round_trip = round_trip->round_trip;
    input.hedge_cost_per_contract = trade->cost_per_contract;
    input.hedge_unit_cost = trade->unit_cost;
    input.initial_hedge_cost = initial.cost;
    input.estimated_final_hedge_cost = final_cost;
    input.option_premium = premium;
    input.forecast_rv = offer.forecast_rv;
    input.forecast_has_integrated = offer.forecast_has_integrated;
    input.forecast_integrated_variance = offer.forecast_integrated_variance;
    input.forecast_valid = true;
    input.forecast_horizon_seconds = policy.holding_seconds;
    input.expiry_years = offer.time_to_expiration;
    input.quotes_fresh = true;

    ExpectedPnLResult priced;
    FillExpectedPnL(input, priced);
    if (!priced.is_valid) {
        row.pnl_ok = false;
        if (priced.status == PnLStatus::InvalidForecast) {
            row.forecast_ok = false;
        } else if (priced.status == PnLStatus::StaleMarketData) {
            row.quotes_fresh = false;
        } else {
            row.setup_ok = false;
        }
        return;
    }

    row.pnl_ok = true;
    row.option_premium_paid = premium;
    row.expected_net_pnl = priced.expected_net_pnl;
    row.residual_delta_rms = priced.residual_delta_rms;
    if (priced.break_even_rv && *priced.break_even_rv > 0.0) {
        row.break_even_rv_with_boundary_costs = priced.break_even_rv;
    }

    PnLStatus status = PnLStatus::InvalidInput;
    const PnLFactors factors = PrepareExpectedPnL(input, status);
    const ConservativeForecast cut = MakeConservativeForecast(offer.forecast_rv, policy.forecast_haircut, years,
                                                              integrated, true);
    if (!factors.ready || !cut.ok) {
        row.conservative_ok = false;
        row.setup_ok = factors.ready;
        FillStrikeScores(row);
        return;
    }
    ExpectedPnLResult conservative;
    EvaluateExpectedPnL(factors, cut.conservative_integrated_variance, cut.conservative_rv, conservative);
    row.conservative_rv = cut.conservative_rv;
    if (!conservative.is_valid) {
        row.conservative_ok = false;
    } else {
        row.conservative_ok = true;
        row.conservative_expected_pnl = conservative.expected_net_pnl;
        if (brownian) {
            const BrownianFinal cons_close = EstimateBrownianFinal(
                delta_fut, gamma_fut, offer.forward, cut.conservative_integrated_variance, trade->cost_per_contract);
            if (!cons_close.ok) {
                row.conservative_ok = false;
            } else {
                row.conservative_expected_pnl += final_cost - cons_close.estimated_cost;
            }
        }
    }

    const std::span<const double> scenarios = policy.scenario_multipliers.empty() ? DefaultStrikeScenarioMultipliers()
                                                                                  : policy.scenario_multipliers;
    ScenarioHedge scenario_hedge;
    if (brownian) {
        scenario_hedge.brownian = true;
        scenario_hedge.delta_fut = delta_fut;
        scenario_hedge.gamma_fut = gamma_fut;
        scenario_hedge.forward = offer.forward;
        scenario_hedge.cost_per_contract = trade->cost_per_contract;
        scenario_hedge.base_final = final_cost;
        auto net_at = [&](double rv) {
            ExpectedPnLResult tmp;
            const double variance = rv * rv * years;
            EvaluateExpectedPnL(factors, variance, rv, tmp);
            if (!tmp.is_valid) {
                return std::numeric_limits<double>::quiet_NaN();
            }
            const BrownianFinal close =
                EstimateBrownianFinal(delta_fut, gamma_fut, offer.forward, variance, trade->cost_per_contract);
            if (!close.ok) {
                return std::numeric_limits<double>::quiet_NaN();
            }
            return tmp.expected_net_pnl + final_cost - close.estimated_cost;
        };
        const BreakEvenRoot root = BisectBreakEven(net_at, 5.0, 1e-8, 60);
        row.break_even_rv_with_boundary_costs.reset();
        if (root.search == BreakEvenSearch::Found && root.rv && *root.rv > 0.0) {
            row.break_even_rv_with_boundary_costs = root.rv;
        }
    }
    SummarizeScenarios(factors, integrated, offer.forecast_rv, priced.expected_net_pnl, scenarios, row, scenario_hedge);

    const DeltaStress stress = ResidualDeltaStress(row.initial_residual_delta, offer.futures.multiplier, offer.forward,
                                                   policy.stress_move_fraction);
    if (stress.ok) {
        row.residual_delta_stress_loss = stress.residual_delta_stress_loss;
    }
    FillStrikeScores(row);
}

void FillGroupOrders(std::span<StrikeCandidate> rows, RankGroup& group, int top_k, bool pareto) {
    const std::span<const StrikeCandidate> view = rows;
    auto order = [&](RankKey key, std::vector<int>& dest) {
        dest = group.eligible;
        SortCandidateIds(view, key, dest);
    };
    order(RankKey::NetPnl, group.by_net_pnl);
    order(RankKey::ReturnOnPremium, group.by_return_on_premium);
    order(RankKey::PnlPerHour, group.by_pnl_per_hour);
    order(RankKey::BreakEven, group.by_break_even);
    order(RankKey::RelativeVarianceEdge, group.by_relative_variance_edge);
    order(RankKey::ConservativePnl, group.by_conservative_pnl);
    order(RankKey::StrikeScore, group.by_strike_score);
    for (int place = 0; place < static_cast<int>(group.by_strike_score.size()); ++place) {
        rows[group.by_strike_score[static_cast<std::size_t>(place)]].rank = place + 1;
    }
    if (top_k > 0 && !group.by_strike_score.empty()) {
        const int count = std::min(top_k, static_cast<int>(group.by_strike_score.size()));
        group.top.assign(group.by_strike_score.begin(), group.by_strike_score.begin() + count);
    }
    if (!pareto) {
        return;
    }
    MarkPareto(rows, group.eligible);
    group.pareto.reserve(group.eligible.size());
    for (const int id : group.eligible) {
        if (rows[static_cast<std::size_t>(id)].is_pareto_optimal) {
            group.pareto.push_back(id);
        }
    }
}

[[nodiscard]] bool Above(const std::optional<double>& limit, double value) noexcept {
    return limit && Finite(value) && value > *limit;
}

[[nodiscard]] bool Below(const std::optional<double>& floor, double value) noexcept {
    return floor && Finite(value) && value < *floor;
}

}  // namespace

std::span<const double> DefaultStrikeScenarioMultipliers() { return kScenarios; }

std::span<const double> DefaultForecastHaircuts() { return kHaircuts; }

Liquidity MeasureLiquidity(double bid, double ask, double mid, double quantity,
                           const std::optional<double>& bid_quantity, const std::optional<double>& ask_quantity) {
    Liquidity out;
    if (!Finite(bid) || !(bid > 0.0) || !Finite(ask) || !(ask >= bid)) {
        return out;
    }
    out.spread = ask - bid;
    const double used_mid = Finite(mid) && mid > 0.0 ? mid : 0.5 * (bid + ask);
    if (!(used_mid > 0.0) || !Finite(out.spread)) {
        return out;
    }
    out.relative_spread = out.spread / used_mid;
    out.relative_spread_bps = out.relative_spread * 10000.0;
    if (!Finite(out.relative_spread) || !Finite(out.relative_spread_bps)) {
        return out;
    }
    out.quotes_ok = true;
    if (!Finite(quantity) || !(quantity > 0.0)) {
        return out;
    }
    if (ask_quantity && Finite(*ask_quantity) && *ask_quantity >= 0.0) {
        out.entry_coverage = *ask_quantity / quantity;
    }
    if (bid_quantity && Finite(*bid_quantity) && *bid_quantity >= 0.0) {
        out.exit_coverage = *bid_quantity / quantity;
    }
    if (out.entry_coverage && out.exit_coverage && Finite(*out.entry_coverage) && Finite(*out.exit_coverage)) {
        out.combined_coverage = std::min(*out.entry_coverage, *out.exit_coverage);
    }
    return out;
}

VolMargin MeasureVolMargin(double forecast_rv, double break_even_rv) {
    VolMargin out;
    if (!Finite(forecast_rv) || forecast_rv < 0.0 || !Finite(break_even_rv) || !(break_even_rv > 0.0)) {
        return out;
    }
    const double forecast_variance = forecast_rv * forecast_rv;
    const double break_even_variance = break_even_rv * break_even_rv;
    out.volatility_edge = forecast_rv - break_even_rv;
    out.variance_edge = forecast_variance - break_even_variance;
    out.relative_volatility_edge = forecast_rv / break_even_rv - 1.0;
    out.relative_variance_edge = forecast_variance / break_even_variance - 1.0;
    if (forecast_rv > 0.0) {
        out.forecast_tolerance = 1.0 - break_even_rv / forecast_rv;
    }
    if (!Finite(*out.volatility_edge) || !Finite(*out.variance_edge) || !Finite(*out.relative_volatility_edge) ||
        !Finite(*out.relative_variance_edge) || (out.forecast_tolerance && !Finite(*out.forecast_tolerance))) {
        return {};
    }
    return out;
}

ConservativeForecast MakeConservativeForecast(double forecast_rv, double haircut, double holding_years,
                                              double integrated_variance, bool has_integrated) {
    ConservativeForecast out;
    if (!Finite(forecast_rv) || forecast_rv < 0.0 || !Finite(haircut) || haircut < 0.0 || haircut > 1.0 ||
        !Finite(holding_years) || !(holding_years > 0.0)) {
        return out;
    }
    const double scale = 1.0 - haircut;
    const double variance_scale = scale * scale;
    out.conservative_rv = forecast_rv * scale;
    if (has_integrated) {
        if (!Finite(integrated_variance) || integrated_variance < 0.0) {
            return {};
        }
        out.forecast_annualized_variance = integrated_variance / holding_years;
        out.conservative_integrated_variance = integrated_variance * variance_scale;
        out.conservative_annualized_variance = out.conservative_integrated_variance / holding_years;
    } else {
        out.forecast_annualized_variance = forecast_rv * forecast_rv;
        out.conservative_annualized_variance = out.forecast_annualized_variance * variance_scale;
        out.conservative_integrated_variance = out.conservative_annualized_variance * holding_years;
    }
    if (!Finite(out.conservative_rv) || !Finite(out.forecast_annualized_variance) ||
        !Finite(out.conservative_annualized_variance) || !Finite(out.conservative_integrated_variance)) {
        return {};
    }
    out.ok = true;
    return out;
}

PremiumSize SizeForPremiumBudget(double budget, double ask, double multiplier, double step,
                                 double entry_fee_per_contract, const std::optional<double>& ask_quantity,
                                 bool cap_to_ask) {
    PremiumSize out;
    if (!Finite(budget) || budget < 0.0 || !Finite(ask) || !(ask > 0.0) || !Finite(multiplier) || !(multiplier > 0.0) ||
        !Finite(step) || !(step > 0.0) || !Finite(entry_fee_per_contract) || entry_fee_per_contract < 0.0) {
        return out;
    }
    out.premium_per_contract = ask * multiplier;
    const double unit = out.premium_per_contract + entry_fee_per_contract;
    if (!Finite(out.premium_per_contract) || !(out.premium_per_contract > 0.0) || !Finite(unit) || !(unit > 0.0)) {
        return out;
    }
    double room = budget / unit;
    if (cap_to_ask && ask_quantity) {
        if (!Finite(*ask_quantity) || *ask_quantity < 0.0) {
            return out;
        }
        if (*ask_quantity < room) {
            room = *ask_quantity;
            out.capped_by_ask = true;
        }
    }
    double quantity = FloorToStep(room, step);
    const double tolerance = 1e-8 * std::max(1.0, budget);
    while (quantity > 0.0 && quantity * unit > budget + tolerance) {
        quantity -= step;
    }
    if (!Finite(quantity) || quantity < 0.0) {
        quantity = 0.0;
    }
    out.quantity = quantity;
    out.spent = quantity * unit;
    out.ok = quantity > 0.0 && Finite(out.spent) && out.spent <= budget + tolerance;
    if (!out.ok) {
        out.quantity = 0.0;
        out.spent = 0.0;
    }
    return out;
}

DeltaStress ResidualDeltaStress(double residual_delta_in_futures, double futures_multiplier, double forward,
                                double stress_move_fraction) {
    DeltaStress out;
    if (!Finite(residual_delta_in_futures) || !Finite(futures_multiplier) || !(futures_multiplier > 0.0) ||
        !Finite(forward) || !(forward > 0.0) || !Finite(stress_move_fraction)) {
        return out;
    }
    out.residual_delta_monetary = residual_delta_in_futures * futures_multiplier;
    out.stress_price_move = forward * stress_move_fraction;
    out.residual_delta_stress_loss = std::abs(out.residual_delta_monetary) * std::abs(out.stress_price_move);
    out.ok = Finite(out.residual_delta_monetary) && Finite(out.stress_price_move) &&
             Finite(out.residual_delta_stress_loss);
    if (!out.ok) {
        return {};
    }
    return out;
}

std::optional<double> VegaPnlPerVolPoint(double position_vega, bool already_per_point) {
    if (!Finite(position_vega)) {
        return std::nullopt;
    }
    const double pnl = already_per_point ? position_vega : position_vega * 0.01;
    if (!Finite(pnl)) {
        return std::nullopt;
    }
    return pnl;
}

void FillStrikeScores(StrikeCandidate& row) {
    row.has_positive_expected_pnl = Finite(row.expected_net_pnl) && row.expected_net_pnl > 0.0;
    row.has_positive_conservative_pnl = Finite(row.conservative_expected_pnl) && row.conservative_expected_pnl > 0.0;
    row.premium_ok = Finite(row.option_premium_paid) && row.option_premium_paid > 0.0;
    row.expected_return_on_premium.reset();
    row.expected_pnl_per_hour.reset();
    row.premium_time_adjusted_score.reset();
    row.conservative_expected_return_on_premium.reset();
    row.strike_score.reset();
    if (row.premium_ok) {
        const double ret = row.expected_net_pnl / row.option_premium_paid;
        const double conservative = row.conservative_expected_pnl / row.option_premium_paid;
        if (Finite(ret)) {
            row.expected_return_on_premium = ret;
        }
        if (Finite(conservative)) {
            row.conservative_expected_return_on_premium = conservative;
            row.strike_score = conservative;
        }
    }
    if (Finite(row.holding_seconds) && row.holding_seconds > 0.0 && Finite(row.expected_net_pnl)) {
        const double hours = row.holding_seconds / 3600.0;
        const double days = row.holding_seconds / 86400.0;
        if (hours > 0.0) {
            const double per_hour = row.expected_net_pnl / hours;
            if (Finite(per_hour)) {
                row.expected_pnl_per_hour = per_hour;
            }
        }
        if (days > 0.0 && row.expected_return_on_premium) {
            const double per_day = *row.expected_return_on_premium / days;
            if (Finite(per_day)) {
                row.premium_time_adjusted_score = per_day;
            }
        }
    }
    row.volatility_edge.reset();
    row.variance_edge.reset();
    row.relative_variance_edge.reset();
    row.relative_volatility_edge.reset();
    row.forecast_tolerance.reset();
    if (row.break_even_rv_with_boundary_costs) {
        const VolMargin margin = MeasureVolMargin(row.forecast_rv, *row.break_even_rv_with_boundary_costs);
        row.volatility_edge = margin.volatility_edge;
        row.variance_edge = margin.variance_edge;
        row.relative_variance_edge = margin.relative_variance_edge;
        row.relative_volatility_edge = margin.relative_volatility_edge;
        row.forecast_tolerance = margin.forecast_tolerance;
    }
    row.score_finite = row.strike_score && Finite(*row.strike_score);
}

void ApplyStrikeFilter(StrikeCandidate& row, const StrikeFilter& filter) {
    row.rejection_count = 0;
    row.is_eligible = false;
    row.status = StrikeStatus::Rejected;
    row.is_pareto_optimal = false;
    row.rank = 0;

    if (!row.quotes_present) {
        AddReason(row, RejectReason::MissingQuotes);
    } else {
        if (!row.bid_valid) {
            AddReason(row, RejectReason::InvalidBid);
        }
        if (!row.ask_valid) {
            AddReason(row, RejectReason::InvalidAsk);
        }
        if (row.book_crossed) {
            AddReason(row, RejectReason::CrossedBook);
        }
    }
    if (!row.quotes_fresh) {
        AddReason(row, RejectReason::StaleQuotes);
    }
    if (Above(filter.max_quote_age, row.quote_age)) {
        AddReason(row, RejectReason::QuoteTooOld);
    }
    if (!row.iv_ok) {
        AddReason(row, RejectReason::MissingIv);
    }
    if (!row.greeks_ok) {
        AddReason(row, RejectReason::MissingGreeks);
    }
    if (!row.effective_model_ok) {
        AddReason(row, RejectReason::InvalidEffectiveSmile);
    } else if (!row.gamma_positive) {
        AddReason(row, RejectReason::NonPositiveGamma);
    }
    if (!row.forecast_ok) {
        AddReason(row, RejectReason::InvalidForecast);
    }
    if (!row.horizon_ok) {
        AddReason(row, RejectReason::HorizonPastExpiry);
    }
    if (!row.haircut_ok) {
        AddReason(row, RejectReason::InvalidHaircut);
    }
    if (!row.quantity_ok || !Finite(row.option_quantity) || !(row.option_quantity > 0.0)) {
        AddReason(row, RejectReason::InvalidQuantity);
    }
    if (!row.setup_ok) {
        AddReason(row, RejectReason::NumericalError);
    }
    if (Below(filter.min_time_to_expiration, row.time_to_expiration)) {
        AddReason(row, RejectReason::ShortDated);
    }
    if (QuotesUsable(row) && Above(filter.max_relative_spread, row.relative_option_spread)) {
        AddReason(row, RejectReason::SpreadTooWide);
    }
    if (filter.min_bid_quantity && row.bid_quantity && Finite(*row.bid_quantity) &&
        *row.bid_quantity < *filter.min_bid_quantity) {
        AddReason(row, RejectReason::BidTooThin);
    }
    if (filter.min_ask_quantity && row.ask_quantity && Finite(*row.ask_quantity) &&
        *row.ask_quantity < *filter.min_ask_quantity) {
        AddReason(row, RejectReason::AskTooThin);
    }
    if (filter.min_entry_coverage && row.entry_liquidity_coverage &&
        *row.entry_liquidity_coverage < *filter.min_entry_coverage) {
        AddReason(row, RejectReason::EntryCoverage);
    }
    if (filter.min_exit_coverage && row.exit_liquidity_coverage &&
        *row.exit_liquidity_coverage < *filter.min_exit_coverage) {
        AddReason(row, RejectReason::ExitCoverage);
    }
    if (filter.best_price_only && row.quantity_ok && !row.sized_within_ask) {
        AddReason(row, RejectReason::AskSize);
    }
    if (row.hedge_checked && !row.initial_hedge_within_risk) {
        AddReason(row, RejectReason::InitialHedgeBeyondRisk);
    }
    if (row.hedge_checked && filter.max_abs_initial_residual &&
        std::abs(row.initial_residual_delta) > *filter.max_abs_initial_residual) {
        AddReason(row, RejectReason::InitialHedgeBeyondRisk);
    }
    if (row.hedge_checked && filter.reject_lot_incompatible && row.is_risk_limit_incompatible_with_lot_size) {
        AddReason(row, RejectReason::InitialHedgeBeyondRisk);
    }
    if (row.hedge_checked && Above(filter.max_residual_delta_stress_loss, row.residual_delta_stress_loss)) {
        AddReason(row, RejectReason::ResidualDeltaStress);
    }
    if (row.pnl_ok && !row.break_even_rv_with_boundary_costs) {
        AddReason(row, RejectReason::MissingBreakEven);
    }
    if (row.pnl_ok && filter.check_min_net_pnl && !(row.expected_net_pnl > filter.min_expected_net_pnl)) {
        AddReason(row, RejectReason::NetPnlBelowMinimum);
    }
    if (row.conservative_ok && filter.reject_non_positive_conservative && !(row.conservative_expected_pnl > 0.0)) {
        AddReason(row, RejectReason::NegativeConservativePnl);
    }
    if (row.pnl_ok && QuotesUsable(row) && row.quantity_ok && !row.premium_ok) {
        AddReason(row, RejectReason::InvalidPremium);
    }
    if (row.premium_ok && !row.score_finite) {
        AddReason(row, RejectReason::NumericalError);
    }

    if (row.rejection_count == 0) {
        row.is_eligible = true;
        row.status = StrikeStatus::Eligible;
    }
}

bool HasRejectReason(const StrikeCandidate& row, RejectReason reason) noexcept {
    for (int i = 0; i < row.rejection_count; ++i) {
        if (row.rejection_reasons[i] == reason) {
            return true;
        }
    }
    return false;
}

bool CandidatePrecedes(const StrikeCandidate& left, const StrikeCandidate& right, RankKey key) noexcept {
    const int primary = ComparePrimary(left, right, key);
    if (primary != 0) {
        return primary < 0;
    }
    const int conservative =
        CompareFinite(left.conservative_expected_pnl, right.conservative_expected_pnl, OptionalOrder::Descending);
    if (conservative != 0) {
        return conservative < 0;
    }
    const int net = CompareFinite(left.expected_net_pnl, right.expected_net_pnl, OptionalOrder::Descending);
    if (net != 0) {
        return net < 0;
    }
    const double left_edge = left.volatility_edge ? *left.volatility_edge : -std::numeric_limits<double>::infinity();
    const double right_edge = right.volatility_edge ? *right.volatility_edge : -std::numeric_limits<double>::infinity();
    const int edge = CompareFinite(left_edge, right_edge, OptionalOrder::Descending);
    if (edge != 0) {
        return edge < 0;
    }
    if (left.instrument_id != right.instrument_id) {
        return left.instrument_id < right.instrument_id;
    }
    if (left.option_type != right.option_type) {
        return left.option_type < right.option_type;
    }
    if (left.strike != right.strike) {
        return left.strike < right.strike;
    }
    return false;
}

void SortCandidateIds(std::span<const StrikeCandidate> rows, RankKey key, std::span<int> ids) {
    std::sort(ids.begin(), ids.end(), [&](int left, int right) {
        return CandidatePrecedes(rows[static_cast<std::size_t>(left)], rows[static_cast<std::size_t>(right)], key);
    });
}

void PartialSortCandidateIds(std::span<const StrikeCandidate> rows, RankKey key, std::span<int> ids, int k) {
    if (ids.empty() || k <= 0) {
        return;
    }
    const int count = std::min(k, static_cast<int>(ids.size()));
    std::partial_sort(ids.begin(), ids.begin() + count, ids.end(), [&](int left, int right) {
        return CandidatePrecedes(rows[static_cast<std::size_t>(left)], rows[static_cast<std::size_t>(right)], key);
    });
}

bool DominatesCandidate(const StrikeCandidate& left, const StrikeCandidate& right) noexcept {
    if (!Finite(left.conservative_expected_pnl) || !Finite(right.conservative_expected_pnl) ||
        !Finite(left.option_premium_paid) || !Finite(right.option_premium_paid) ||
        !Finite(left.residual_delta_stress_loss) || !Finite(right.residual_delta_stress_loss)) {
        return false;
    }
    const bool pnl = left.conservative_expected_pnl >= right.conservative_expected_pnl;
    const bool premium = left.option_premium_paid <= right.option_premium_paid;
    const bool stress = left.residual_delta_stress_loss <= right.residual_delta_stress_loss;
    if (!pnl || !premium || !stress) {
        return false;
    }
    return left.conservative_expected_pnl > right.conservative_expected_pnl ||
           left.option_premium_paid < right.option_premium_paid ||
           left.residual_delta_stress_loss < right.residual_delta_stress_loss;
}

void MarkPareto(std::span<StrikeCandidate> rows, std::span<const int> ids) {
    for (const int id : ids) {
        rows[static_cast<std::size_t>(id)].is_pareto_optimal = false;
    }
    for (const int id : ids) {
        bool dominated = false;
        for (const int other : ids) {
            if (other == id) {
                continue;
            }
            if (DominatesCandidate(rows[static_cast<std::size_t>(other)], rows[static_cast<std::size_t>(id)])) {
                dominated = true;
                break;
            }
        }
        rows[static_cast<std::size_t>(id)].is_pareto_optimal = !dominated;
    }
}

std::optional<double> ConservativeStrikeScore(const PnLFactors& factors, double integrated_variance, double forecast_rv,
                                              double haircut, double premium) {
    if (!factors.ready || !Finite(premium) || !(premium > 0.0)) {
        return std::nullopt;
    }
    const ConservativeForecast cut =
        MakeConservativeForecast(forecast_rv, haircut, factors.holding_years, integrated_variance, true);
    if (!cut.ok) {
        return std::nullopt;
    }
    ExpectedPnLResult priced;
    EvaluateExpectedPnL(factors, cut.conservative_integrated_variance, cut.conservative_rv, priced);
    if (!priced.is_valid || !Finite(priced.expected_net_pnl)) {
        return std::nullopt;
    }
    const double score = priced.expected_net_pnl / premium;
    if (!Finite(score)) {
        return std::nullopt;
    }
    return score;
}

void RankOffers(std::span<const StrikeOffer> offers, const RankPolicy& policy, RankResult& out) {
    out = {};
    if (offers.empty() || offers.size() > static_cast<std::size_t>(std::numeric_limits<int>::max())) {
        return;
    }
    std::vector<StrikeCandidate> built;
    built.reserve(offers.size());
    for (const StrikeOffer& offer : offers) {
        StrikeCandidate row;
        CopyIdentity(offer, policy, row);
        AssessGates(offer, policy, row);
        bool capped = false;
        const double quantity = ChosenQuantity(offer, policy, capped);
        PriceQuantity(offer, policy, quantity, row);
        if (capped) {
            row.sized_within_ask = true;
        }
        ApplyStrikeFilter(row, policy.filter);
        if (row.is_eligible || policy.keep_rejected) {
            built.push_back(row);
        }
    }
    out.candidates = std::move(built);

    const bool pareto = policy.pareto || policy.mode == RankMode::Research;
    const int count = static_cast<int>(out.candidates.size());
    for (int i = 0; i < count; ++i) {
        int group_index = -1;
        for (int g = 0; g < static_cast<int>(out.groups.size()); ++g) {
            const int head = out.groups[static_cast<std::size_t>(g)].members.front();
            if (SameGroup(out.candidates[static_cast<std::size_t>(head)], out.candidates[static_cast<std::size_t>(i)])) {
                group_index = g;
                break;
            }
        }
        if (group_index < 0) {
            RankGroup created;
            const StrikeCandidate& head = out.candidates[static_cast<std::size_t>(i)];
            created.expiration = head.expiration;
            created.holding_seconds = head.holding_seconds;
            created.forecast_model = head.forecast_model;
            created.greeks_model = head.greeks_model;
            created.threshold_multiplier = head.threshold_multiplier;
            created.cost_mode = head.cost_mode;
            out.groups.push_back(std::move(created));
            group_index = static_cast<int>(out.groups.size()) - 1;
        }
        RankGroup& group = out.groups[static_cast<std::size_t>(group_index)];
        group.members.push_back(i);
        if (out.candidates[static_cast<std::size_t>(i)].is_eligible) {
            group.eligible.push_back(i);
        }
    }
    for (RankGroup& group : out.groups) {
        FillGroupOrders(out.candidates, group, policy.top_k, pareto);
    }
}

}  // namespace te
