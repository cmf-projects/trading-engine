#include "strategy/gamma_scalping/portfolio.hpp"
#include "strategy/gamma_scalping/vol_risk.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <vector>

namespace te {
namespace {

constexpr double kTol = 1e-8;

[[nodiscard]] bool Finite(double value) noexcept { return std::isfinite(value); }

[[nodiscard]] double Inf() noexcept { return std::numeric_limits<double>::infinity(); }

[[nodiscard]] bool OnStep(double quantity, double step) noexcept {
    if (quantity == 0.0) {
        return Finite(step) && step > 0.0;
    }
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

[[nodiscard]] int WholeSteps(double cap, double step) noexcept {
    if (!(cap > 0.0) || !(step > 0.0) || !Finite(cap)) {
        return 0;
    }
    const double ticks = std::floor(cap / step + 1e-9);
    if (!Finite(ticks) || ticks > 1e9) {
        return 0;
    }
    return static_cast<int>(ticks);
}

void AddViolation(PortfolioSnapshot& snap, PortfolioViolation violation) noexcept {
    if (snap.violation_count >= kMaxPortfolioViolations) {
        return;
    }
    for (int i = 0; i < snap.violation_count; ++i) {
        if (snap.violations[i] == violation) {
            return;
        }
    }
    snap.violations[snap.violation_count++] = violation;
}

struct LegCost {
    double round_trip = 0;
    double entry = 0;
    double exit = 0;
    double fees = 0;
    bool ok = true;
};

[[nodiscard]] LegCost CostAt(const PortfolioLeg& leg, double quantity) {
    LegCost cost;
    if (!(quantity > 0.0)) {
        return cost;
    }
    const std::optional<OptionRoundTrip> round_trip = MakeOptionRoundTrip(
        quantity, leg.option_multiplier, leg.bid, leg.ask, quantity * leg.round_trip_fee_per_contract);
    if (!round_trip) {
        cost.ok = false;
        return cost;
    }
    cost.round_trip = round_trip->round_trip;
    cost.entry = round_trip->entry;
    cost.exit = round_trip->exit_estimate;
    cost.fees = round_trip->fees;
    return cost;
}

[[nodiscard]] double IntegratedVariance(const PortfolioSpec& spec, double years) noexcept {
    if (spec.forecast_has_integrated) {
        return spec.forecast_integrated_variance;
    }
    return spec.forecast_rv * spec.forecast_rv * years;
}

[[nodiscard]] double ObjectiveOf(const PortfolioSnapshot& snap, PortfolioObjective objective) noexcept {
    if (!snap.priced || !snap.feasible) {
        return -Inf();
    }
    if (snap.empty) {
        return 0.0;
    }
    switch (objective) {
        case PortfolioObjective::ExpectedNet:
            return snap.expected_net_pnl;
        case PortfolioObjective::ConservativeNet:
            return snap.conservative_expected_pnl;
        case PortfolioObjective::ConservativeReturn:
            return snap.conservative_return_on_premium ? *snap.conservative_return_on_premium : -Inf();
    }
    return -Inf();
}

[[nodiscard]] bool EconomicsOk(const PortfolioSnapshot& snap, const PortfolioLimits& limits) noexcept {
    if (!snap.priced || !snap.feasible) {
        return false;
    }
    if (snap.empty) {
        return true;
    }
    return snap.expected_net_pnl >= limits.min_portfolio_expected_pnl &&
           snap.conservative_expected_pnl >= limits.min_portfolio_conservative_pnl;
}

[[nodiscard]] int MaxSteps(const PortfolioLeg& leg, const PortfolioLimits& limits, double unguided_cap) noexcept {
    double cap = Inf();
    if (Finite(limits.max_quantity_per_instrument)) {
        cap = std::min(cap, limits.max_quantity_per_instrument);
    }
    if (Finite(limits.max_portfolio_option_quantity)) {
        cap = std::min(cap, limits.max_portfolio_option_quantity);
    }
    if (leg.ask_quantity && Finite(*leg.ask_quantity)) {
        cap = std::min(cap, std::max(0.0, *leg.ask_quantity));
    }
    const double unit = leg.ask * leg.option_multiplier + leg.entry_fee_per_contract;
    if (unit > 0.0 && Finite(limits.option_premium_budget)) {
        cap = std::min(cap, limits.option_premium_budget / unit);
    }
    if (!Finite(cap)) {
        cap = unguided_cap;
    }
    return std::max(0, WholeSteps(cap, leg.quantity_step));
}

void ZeroQuantities(std::span<double> quantities) noexcept {
    for (double& quantity : quantities) {
        quantity = 0.0;
    }
}

}  // namespace

std::span<const double> DefaultReoptimizeSeconds() {
    static constexpr double kSeconds[] = {0.1, 0.5, 1.0, 5.0, 10.0, 30.0};
    return kSeconds;
}

double RawPortfolioDeltaThreshold(double gamma_in_futures, double hedge_unit_cost, double threshold_multiplier) {
    if (!Finite(gamma_in_futures) || !Finite(hedge_unit_cost) || hedge_unit_cost < 0.0 || !Finite(threshold_multiplier) ||
        !(threshold_multiplier >= 1.0)) {
        return std::numeric_limits<double>::quiet_NaN();
    }
    return 2.0 * threshold_multiplier * hedge_unit_cost * std::abs(gamma_in_futures);
}

double GammaRetention(double gamma_in_futures, double hedge_unit_cost, double delta_threshold) {
    if (!Finite(gamma_in_futures) || !Finite(hedge_unit_cost) || hedge_unit_cost < 0.0 || !Finite(delta_threshold) ||
        !(delta_threshold > 0.0) || !(std::abs(gamma_in_futures) > 0.0)) {
        return std::numeric_limits<double>::quiet_NaN();
    }
    if (hedge_unit_cost == 0.0) {
        return 1.0;
    }
    return 1.0 - 2.0 * hedge_unit_cost * std::abs(gamma_in_futures) / delta_threshold;
}

double DynamicHedgeCost(double gamma_in_futures, double delta_threshold, double forward, double integrated_variance,
                        double cost_per_contract) {
    if (!Finite(gamma_in_futures) || !Finite(delta_threshold) || !(delta_threshold > 0.0) || !Finite(forward) ||
        !(forward > 0.0) || !Finite(integrated_variance) || integrated_variance < 0.0 || !Finite(cost_per_contract) ||
        cost_per_contract < 0.0) {
        return std::numeric_limits<double>::quiet_NaN();
    }
    return cost_per_contract * gamma_in_futures * gamma_in_futures * forward * forward * integrated_variance /
           delta_threshold;
}

GreekBook AggregateGreeks(std::span<const PortfolioLeg> legs, std::span<const double> quantities,
                          double futures_multiplier) {
    GreekBook book;
    if (legs.size() != quantities.size() || !Finite(futures_multiplier) || !(futures_multiplier > 0.0)) {
        return book;
    }
    PositionExposure position;
    position.effective_ok = true;
    for (std::size_t i = 0; i < legs.size(); ++i) {
        if (!(quantities[i] > 0.0)) {
            continue;
        }
        OptionExposure leg;
        leg.quantity = quantities[i];
        leg.multiplier = legs[i].option_multiplier;
        leg.delta = legs[i].delta;
        leg.gamma = legs[i].gamma;
        leg.theta = legs[i].theta;
        leg.vega = legs[i].vega;
        leg.delta_effective = legs[i].delta_effective;
        leg.gamma_effective = legs[i].gamma_effective;
        leg.effective_ok = legs[i].effective_ok;
        if (!AddExposure(position, leg)) {
            return book;
        }
    }
    const std::optional<FuturesExposure> futures = ToFutures(position, futures_multiplier);
    if (!futures) {
        return book;
    }
    book.delta = position.delta;
    book.gamma = position.gamma;
    book.theta = position.theta;
    book.vega = position.vega;
    book.delta_effective = position.delta_effective;
    book.gamma_effective = position.gamma_effective;
    book.delta_in_futures = futures->delta;
    book.gamma_in_futures = futures->gamma;
    book.delta_effective_in_futures = futures->delta_effective;
    book.gamma_effective_in_futures = futures->gamma_effective;
    book.effective_ok = position.effective_ok;
    for (std::size_t i = 0; i < legs.size(); ++i) {
        if (!(quantities[i] > 0.0)) {
            continue;
        }
        const double scale = quantities[i] * legs[i].option_multiplier;
        book.vanna += scale * legs[i].vanna;
        book.volga += scale * legs[i].volga;
    }
    book.ok = Finite(book.delta) && Finite(book.gamma) && Finite(book.theta) && Finite(book.vega) &&
              Finite(book.vanna) && Finite(book.volga);
    return book;
}

void ApplyQuantityChange(PortfolioTotals& totals, const PortfolioLeg& leg, double old_quantity, double new_quantity) {
    if (!OnStep(std::max(0.0, new_quantity), leg.quantity_step) || !Finite(old_quantity) || old_quantity < -kTol) {
        totals.steps_ok = false;
    }
    if (new_quantity < -kTol) {
        totals.steps_ok = false;
        totals.costs_ok = false;
        return;
    }
    const double dq = new_quantity - old_quantity;
    const double scale = leg.option_multiplier;
    if (!Finite(scale) || !(scale > 0.0) || !Finite(leg.delta) || !Finite(leg.gamma) || !Finite(leg.theta) ||
        !Finite(leg.vega) || !Finite(leg.vanna) || !Finite(leg.volga) || !Finite(leg.ask) || !(leg.ask > 0.0)) {
        totals.costs_ok = false;
        return;
    }
    totals.delta += dq * scale * leg.delta;
    totals.gamma += dq * scale * leg.gamma;
    totals.theta += dq * scale * leg.theta;
    totals.vega += dq * scale * leg.vega;
    totals.vanna += dq * scale * leg.vanna;
    totals.volga += dq * scale * leg.volga;
    if (!leg.effective_ok || !Finite(leg.delta_effective) || !Finite(leg.gamma_effective)) {
        totals.effective_ok = false;
    } else {
        totals.delta_effective += dq * scale * leg.delta_effective;
        totals.gamma_effective += dq * scale * leg.gamma_effective;
    }
    const bool was_open = old_quantity > kTol;
    const bool now_open = new_quantity > kTol;
    if (was_open != now_open) {
        totals.instrument_count += now_open ? 1 : -1;
    }
    totals.option_quantity += dq;
    totals.premium += dq * scale * leg.ask;
    totals.entry_fees += dq * leg.entry_fee_per_contract;
    const LegCost next = CostAt(leg, std::max(0.0, new_quantity));
    const LegCost prev = CostAt(leg, std::max(0.0, old_quantity));
    if (!next.ok || !prev.ok) {
        totals.costs_ok = false;
        return;
    }
    totals.round_trip += next.round_trip - prev.round_trip;
    totals.entry_spread += next.entry - prev.entry;
    totals.exit_spread += next.exit - prev.exit;
    totals.round_trip_fees += next.fees - prev.fees;
}

PortfolioTotals SumTotals(std::span<const PortfolioLeg> legs, std::span<const double> quantities) {
    PortfolioTotals totals;
    if (legs.size() != quantities.size()) {
        totals.costs_ok = false;
        totals.steps_ok = false;
        return totals;
    }
    for (std::size_t i = 0; i < legs.size(); ++i) {
        ApplyQuantityChange(totals, legs[i], 0.0, quantities[i]);
    }
    return totals;
}

bool TotalsClose(const PortfolioTotals& left, const PortfolioTotals& right, double tolerance) noexcept {
    const auto near = [tolerance](double a, double b) { return Finite(a) && Finite(b) && std::abs(a - b) <= tolerance; };
    return near(left.delta, right.delta) && near(left.gamma, right.gamma) && near(left.theta, right.theta) &&
           near(left.vega, right.vega) && near(left.vanna, right.vanna) && near(left.volga, right.volga) &&
           near(left.premium, right.premium) && near(left.round_trip, right.round_trip) &&
           near(left.option_quantity, right.option_quantity) && left.instrument_count == right.instrument_count &&
           left.costs_ok == right.costs_ok;
}

namespace {

void FinishEmpty(PortfolioSnapshot& snap) noexcept {
    snap.priced = true;
    snap.empty = true;
    snap.feasible = true;
    snap.economics_ok = true;
    snap.status = PortfolioStatus::Valid;
    snap.objective = 0.0;
}

[[nodiscard]] bool SpecReady(const PortfolioSpec& spec) noexcept {
    const double years = spec.holding_seconds / kSecondsPerYear;
    return Finite(spec.forward) && spec.forward > 0.0 && Finite(spec.holding_seconds) && spec.holding_seconds > 0.0 &&
           Finite(years) && years > 0.0 && Finite(spec.forecast_haircut) && spec.forecast_haircut >= 0.0 &&
           spec.forecast_haircut <= 1.0 && Finite(spec.threshold_multiplier) && spec.threshold_multiplier >= 1.0;
}

}  // namespace

PortfolioSnapshot PriceFromTotals(const PortfolioTotals& totals, std::span<const PortfolioLeg> legs,
                                  std::span<const double> quantities, const PortfolioSpec& spec,
                                  const PortfolioLimits& limits, bool with_break_even) {
    PortfolioSnapshot snap;
    snap.totals = totals;
    if (!(totals.option_quantity > kTol) && totals.instrument_count == 0 && totals.costs_ok && totals.steps_ok) {
        FinishEmpty(snap);
        return snap;
    }
    if (!totals.costs_ok || !Finite(totals.delta) || !Finite(totals.gamma) || !Finite(totals.theta) ||
        !Finite(totals.premium) || !Finite(totals.round_trip)) {
        snap.status = PortfolioStatus::NumericalError;
        AddViolation(snap, PortfolioViolation::Nan);
        return snap;
    }
    if (!spec.forecast_valid || !Finite(spec.forecast_rv) || spec.forecast_rv < 0.0) {
        snap.status = PortfolioStatus::InvalidForecast;
        return snap;
    }
    if (!SpecReady(spec)) {
        snap.status = PortfolioStatus::InvalidInput;
        return snap;
    }
    const double years = spec.holding_seconds / kSecondsPerYear;
    if (spec.expiration > 0.0 && years > spec.expiration) {
        snap.status = PortfolioStatus::InvalidInput;
        return snap;
    }
    const bool sticky = spec.greeks_model == DeltaHedgeModel::StickyMoneyness;
    if (sticky && !totals.effective_ok) {
        snap.status = PortfolioStatus::InvalidInput;
        return snap;
    }
    const std::optional<FuturesTradeCost> trade = MakeFuturesTradeCost(spec.futures);
    const std::optional<HedgeMultiplier> multiplier = MakeHedgeMultiplier(spec.threshold_multiplier);
    if (!trade || !multiplier || !(spec.lot.step > 0.0) || spec.lot.min_ticks < 1 ||
        !(spec.band.max_delta_threshold >= spec.band.min_delta_threshold) || !(spec.band.min_delta_threshold > 0.0)) {
        snap.status = PortfolioStatus::InvalidInput;
        return snap;
    }

    PositionExposure position;
    position.delta = totals.delta;
    position.gamma = totals.gamma;
    position.theta = totals.theta;
    position.vega = totals.vega;
    position.delta_effective = totals.delta_effective;
    position.gamma_effective = totals.gamma_effective;
    position.effective_ok = totals.effective_ok;
    const std::optional<FuturesExposure> futures = ToFutures(position, spec.futures.multiplier);
    if (!futures) {
        snap.status = PortfolioStatus::NumericalError;
        return snap;
    }
    const double delta_fut = sticky ? futures->delta_effective : futures->delta;
    const double gamma_fut = sticky ? futures->gamma_effective : futures->gamma;
    const double position_gamma = sticky ? totals.gamma_effective : totals.gamma;
    snap.delta_in_futures = delta_fut;
    snap.gamma_in_futures = gamma_fut;
    snap.delta_effective_in_futures = futures->delta_effective;
    snap.gamma_effective_in_futures = futures->gamma_effective;
    if (!(gamma_fut > 0.0) || !(position_gamma > 0.0)) {
        snap.status = PortfolioStatus::InvalidInput;
        return snap;
    }

    const InitialHedge initial = PlanInitialHedge(delta_fut, 0.0, spec.lot, trade->cost_per_contract);
    if (initial.status != DiscreteHedgeStatus::Valid) {
        snap.status = PortfolioStatus::NumericalError;
        return snap;
    }
    snap.ideal_futures_position = initial.ideal_trade;
    snap.target_futures_position = initial.futures_position;
    snap.initial_residual_delta = initial.residual_delta;
    snap.initial_hedge_cost = initial.cost;

    DynamicHedgeView view;
    view.model = spec.greeks_model;
    view.forward = spec.forward;
    view.gamma = gamma_fut;
    view.delta = delta_fut;
    view.hedge_unit_cost = trade->unit_cost;
    view.quotes_fresh = true;
    view.model_ok = true;
    DynamicHedge hedge;
    FillDynamicHedge(view, spec.band, *multiplier, hedge);
    if (hedge.status != DynamicHedgeStatus::Valid || !(hedge.dynamic_delta_threshold > 0.0)) {
        snap.status = PortfolioStatus::NumericalError;
        return snap;
    }
    snap.raw_delta_threshold = hedge.raw_delta_threshold;
    snap.delta_threshold = hedge.dynamic_delta_threshold;
    snap.executable_delta_threshold = std::max(hedge.dynamic_delta_threshold, spec.lot.min_order * 0.5);
    snap.lot_incompatible = snap.executable_delta_threshold > spec.band.max_delta_threshold + kTol;
    snap.residual_delta_rms = hedge.dynamic_delta_threshold / std::sqrt(6.0);
    if (hedge.hedge_price_threshold) {
        snap.price_move_threshold = *hedge.hedge_price_threshold;
    }
    if (hedge.hedge_price_threshold_bps) {
        snap.price_move_threshold_bps = *hedge.hedge_price_threshold_bps;
    }
    snap.gamma_retention = GammaRetention(gamma_fut, trade->unit_cost, snap.delta_threshold);
    snap.executable_gamma_retention = GammaRetention(gamma_fut, trade->unit_cost, snap.executable_delta_threshold);

    const double integrated = IntegratedVariance(spec, years);
    if (!Finite(integrated) || integrated < 0.0) {
        snap.status = PortfolioStatus::InvalidForecast;
        return snap;
    }
    snap.forecast_integrated_variance = integrated;
    const bool brownian = spec.final_hedge == FinalHedgeModel::Brownian;
    double final_cost = std::abs(initial.futures_position) * trade->cost_per_contract;
    if (brownian) {
        const BrownianFinal close =
            EstimateBrownianFinal(delta_fut, gamma_fut, spec.forward, integrated, trade->cost_per_contract);
        if (!close.ok) {
            snap.status = PortfolioStatus::NumericalError;
            return snap;
        }
        final_cost = close.estimated_cost;
    }
    snap.estimated_final_hedge_cost = final_cost;

    ExpectedPnLInput input;
    input.holding_seconds = spec.holding_seconds;
    input.option_quantity = std::max(totals.option_quantity, 1.0);
    input.threshold_multiplier = spec.threshold_multiplier;
    input.delta_threshold = snap.delta_threshold;
    input.threshold_kind = ThresholdKind::Dynamic;
    input.forward = spec.forward;
    input.position_gamma = position_gamma;
    input.position_theta = totals.theta;
    input.gamma_in_futures = gamma_fut;
    input.option_round_trip = totals.round_trip;
    input.hedge_cost_per_contract = trade->cost_per_contract;
    input.hedge_unit_cost = trade->unit_cost;
    input.initial_hedge_cost = initial.cost;
    input.estimated_final_hedge_cost = final_cost;
    input.option_premium = totals.premium;
    input.forecast_rv = spec.forecast_rv;
    input.forecast_has_integrated = true;
    input.forecast_integrated_variance = integrated;
    input.forecast_valid = true;
    input.forecast_horizon_seconds = spec.holding_seconds;
    input.expiry_years = spec.expiration;
    input.quotes_fresh = true;
    input.greeks_model = spec.greeks_model;
    input.forecast_model = spec.forecast_model;

    PnLStatus status = PnLStatus::InvalidInput;
    const PnLFactors factors = PrepareExpectedPnL(input, status);
    ExpectedPnLResult priced;
    if (!factors.ready) {
        snap.status = status == PnLStatus::InvalidForecast ? PortfolioStatus::InvalidForecast
                                                           : PortfolioStatus::NumericalError;
        return snap;
    }
    EvaluateExpectedPnL(factors, integrated, spec.forecast_rv, priced);
    if (!priced.is_valid) {
        snap.status = PortfolioStatus::NumericalError;
        return snap;
    }
    snap.expected_gamma_pnl = priced.expected_gamma_pnl;
    snap.expected_theta_pnl = priced.expected_theta_pnl;
    snap.expected_hedge_count = priced.expected_hedge_count;
    snap.expected_hedge_turnover = priced.expected_hedge_turnover;
    snap.expected_dynamic_hedge_cost = priced.expected_dynamic_hedge_cost;
    snap.expected_net_pnl = priced.expected_net_pnl;

    const ConservativeForecast cut =
        MakeConservativeForecast(spec.forecast_rv, spec.forecast_haircut, years, integrated, true);
    if (!cut.ok) {
        snap.status = PortfolioStatus::InvalidInput;
        return snap;
    }
    double conservative_final = final_cost;
    if (brownian) {
        const BrownianFinal cons_close = EstimateBrownianFinal(delta_fut, gamma_fut, spec.forward,
                                                               cut.conservative_integrated_variance, trade->cost_per_contract);
        if (!cons_close.ok) {
            snap.status = PortfolioStatus::NumericalError;
            return snap;
        }
        conservative_final = cons_close.estimated_cost;
    }
    ExpectedPnLInput conservative_input = input;
    conservative_input.estimated_final_hedge_cost = conservative_final;
    conservative_input.forecast_rv = cut.conservative_rv;
    conservative_input.forecast_integrated_variance = cut.conservative_integrated_variance;
    PnLStatus conservative_status = PnLStatus::InvalidInput;
    const PnLFactors conservative_factors = PrepareExpectedPnL(conservative_input, conservative_status);
    ExpectedPnLResult conservative;
    if (!conservative_factors.ready) {
        snap.status = PortfolioStatus::NumericalError;
        return snap;
    }
    EvaluateExpectedPnL(conservative_factors, cut.conservative_integrated_variance, cut.conservative_rv, conservative);
    if (!conservative.is_valid) {
        snap.status = PortfolioStatus::NumericalError;
        return snap;
    }
    snap.conservative_gamma_pnl = conservative.expected_gamma_pnl;
    snap.conservative_dynamic_hedge_cost = conservative.expected_dynamic_hedge_cost;
    snap.conservative_final_hedge_cost = conservative_final;
    snap.conservative_expected_pnl = conservative.expected_net_pnl;
    snap.entry_cash = totals.premium + totals.entry_fees;
    if (totals.premium > 0.0) {
        snap.return_on_premium = snap.expected_net_pnl / totals.premium;
        snap.conservative_return_on_premium = snap.conservative_expected_pnl / totals.premium;
        snap.score = snap.conservative_return_on_premium;
    }

    if (with_break_even && !brownian) {
        const double gamma_net = position_gamma * snap.gamma_retention;
        const double fixed = totals.round_trip + initial.cost + final_cost;
        if (!Finite(snap.gamma_retention) || !(snap.gamma_retention > 0.0) || !(gamma_net > 0.0)) {
            snap.break_even_search = BreakEvenSearch::NoFiniteRoot;
        } else {
            const double inside =
                2.0 * (-totals.theta + fixed / years) / (gamma_net * spec.forward * spec.forward);
            if (!Finite(inside)) {
                snap.break_even_search = BreakEvenSearch::Invalid;
            } else if (inside <= 0.0) {
                snap.break_even_search = BreakEvenSearch::Found;
                snap.break_even_rv = 0.0;
            } else {
                snap.break_even_search = BreakEvenSearch::Found;
                snap.break_even_rv = std::sqrt(inside);
            }
        }
    } else if (with_break_even && brownian) {
        const double base_final = final_cost;
        auto net_at = [&](double rv) {
            ExpectedPnLResult tmp;
            const double variance = rv * rv * years;
            EvaluateExpectedPnL(factors, variance, std::max(rv, 0.0), tmp);
            if (!tmp.is_valid) {
                return std::numeric_limits<double>::quiet_NaN();
            }
            const BrownianFinal close =
                EstimateBrownianFinal(delta_fut, gamma_fut, spec.forward, variance, trade->cost_per_contract);
            if (!close.ok) {
                return std::numeric_limits<double>::quiet_NaN();
            }
            return tmp.expected_net_pnl + base_final - close.estimated_cost;
        };
        const BreakEvenRoot root =
            BisectBreakEven(net_at, spec.max_search_rv, spec.root_tolerance, spec.max_root_iterations);
        snap.break_even_search = root.search;
        if (root.search == BreakEvenSearch::Found) {
            snap.break_even_rv = root.rv;
        }
    } else if (with_break_even) {
        snap.break_even_search = BreakEvenSearch::NoFiniteRoot;
    }

    const DeltaStress stress = ResidualDeltaStress(snap.initial_residual_delta, spec.futures.multiplier, spec.forward,
                                                   spec.stress_move_fraction);
    if (stress.ok) {
        snap.residual_delta_stress_loss = stress.residual_delta_stress_loss;
    }

    const double budget_tol = kTol * std::max(1.0, limits.option_premium_budget);
    if (snap.entry_cash > limits.option_premium_budget + budget_tol) {
        AddViolation(snap, PortfolioViolation::Budget);
    }
    if (std::abs(snap.initial_residual_delta) > limits.max_initial_residual_delta + kTol) {
        AddViolation(snap, PortfolioViolation::ResidualDelta);
    }
    if (Finite(limits.max_residual_delta_stress_loss) &&
        snap.residual_delta_stress_loss > limits.max_residual_delta_stress_loss + kTol) {
        AddViolation(snap, PortfolioViolation::DeltaStress);
    }
    if (std::abs(snap.target_futures_position) > limits.max_hedge_quantity + kTol) {
        AddViolation(snap, PortfolioViolation::HedgeQuantity);
    }
    if (limits.max_portfolio_vega && totals.vega > *limits.max_portfolio_vega) {
        AddViolation(snap, PortfolioViolation::Vega);
    }
    if (limits.max_abs_portfolio_vanna && std::abs(totals.vanna) > *limits.max_abs_portfolio_vanna) {
        AddViolation(snap, PortfolioViolation::Vanna);
    }
    if (limits.max_portfolio_volga && totals.volga > *limits.max_portfolio_volga) {
        AddViolation(snap, PortfolioViolation::Volga);
    }
    if ((limits.max_abs_skew_vega || limits.max_abs_curvature_vega) && spec.forward > 0.0) {
        const double k_scale = 0.10;
        double skew = 0;
        double curvature = 0;
        for (std::size_t i = 0; i < legs.size() && i < quantities.size(); ++i) {
            if (!(quantities[i] > 0.0) || !(legs[i].strike > 0.0)) {
                continue;
            }
            const double z = std::log(legs[i].strike / spec.forward) / k_scale;
            const double money = quantities[i] * legs[i].option_multiplier * legs[i].vega;
            skew += money * z;
            curvature += money * z * z;
        }
        if (limits.max_abs_skew_vega && std::abs(skew) > *limits.max_abs_skew_vega) {
            AddViolation(snap, PortfolioViolation::SkewVega);
        }
        if (limits.max_abs_curvature_vega && std::abs(curvature) > *limits.max_abs_curvature_vega) {
            AddViolation(snap, PortfolioViolation::CurvatureVega);
        }
    }
    bool liquidity = totals.steps_ok;
    for (std::size_t i = 0; i < legs.size() && i < quantities.size(); ++i) {
        const double quantity = quantities[i];
        if (quantity < -kTol || (quantity > kTol && !OnStep(quantity, legs[i].quantity_step))) {
            AddViolation(snap, PortfolioViolation::Step);
            liquidity = false;
        }
        if (quantity > limits.max_quantity_per_instrument + kTol) {
            AddViolation(snap, PortfolioViolation::Quantity);
        }
        if (legs[i].ask_quantity && Finite(*legs[i].ask_quantity) && quantity > *legs[i].ask_quantity + kTol) {
            AddViolation(snap, PortfolioViolation::Liquidity);
            liquidity = false;
        }
    }
    if (totals.option_quantity > limits.max_portfolio_option_quantity + kTol) {
        AddViolation(snap, PortfolioViolation::Quantity);
    }
    if (totals.instrument_count > limits.max_portfolio_instruments) {
        AddViolation(snap, PortfolioViolation::InstrumentCount);
    }
    (void)liquidity;
    snap.priced = true;
    snap.feasible = snap.violation_count == 0;
    snap.economics_ok = EconomicsOk(snap, limits);
    snap.status = PortfolioStatus::Valid;
    snap.objective = ObjectiveOf(snap, PortfolioObjective::ConservativeNet);
    return snap;
}

PortfolioSnapshot PricePortfolio(std::span<const PortfolioLeg> legs, std::span<const double> quantities,
                                 const PortfolioSpec& spec, const PortfolioLimits& limits, bool with_break_even) {
    if (legs.size() != quantities.size()) {
        PortfolioSnapshot snap;
        snap.status = PortfolioStatus::InvalidInput;
        return snap;
    }
    return PriceFromTotals(SumTotals(legs, quantities), legs, quantities, spec, limits, with_break_even);
}

HedgeComparison CompareHedging(std::span<const PortfolioLeg> legs, std::span<const double> quantities,
                               const PortfolioSpec& spec, const PortfolioLimits& limits) {
    HedgeComparison out;
    const PortfolioSnapshot joint = PricePortfolio(legs, quantities, spec, limits, false);
    if (!joint.priced || joint.empty) {
        return out;
    }
    out.joint_net = joint.expected_net_pnl;
    out.joint_initial = joint.initial_hedge_cost;
    out.joint_dynamic = joint.expected_dynamic_hedge_cost;
    out.joint_final = joint.estimated_final_hedge_cost;
    PortfolioLimits wide = limits;
    wide.max_initial_residual_delta = Inf();
    wide.max_residual_delta_stress_loss = Inf();
    wide.max_hedge_quantity = Inf();
    wide.min_portfolio_expected_pnl = -Inf();
    wide.min_portfolio_conservative_pnl = -Inf();
    for (std::size_t i = 0; i < legs.size(); ++i) {
        if (!(quantities[i] > 0.0)) {
            continue;
        }
        const PortfolioLeg one_leg[] = {legs[i]};
        const double one_q[] = {quantities[i]};
        const PortfolioSnapshot alone = PricePortfolio(one_leg, one_q, spec, wide, false);
        if (!alone.priced) {
            return {};
        }
        out.independent_net += alone.expected_net_pnl;
        out.independent_initial += alone.initial_hedge_cost;
        out.independent_dynamic += alone.expected_dynamic_hedge_cost;
        out.independent_final += alone.estimated_final_hedge_cost;
    }
    out.benefit = out.joint_net - out.independent_net;
    out.initial_saving = out.independent_initial - out.joint_initial;
    out.dynamic_saving = out.independent_dynamic - out.joint_dynamic;
    out.final_saving = out.independent_final - out.joint_final;
    out.ok = true;
    return out;
}

namespace {

struct Trial {
    PortfolioSnapshot snap{};
    bool usable = false;
};

[[nodiscard]] Trial EvaluateAt(std::span<const PortfolioLeg> legs, std::span<const double> quantities,
                               const PortfolioSpec& spec, const PortfolioLimits& limits, SearchOutcome& stats) {
    Trial trial;
    if (stats.stop == StopReason::EvaluationLimit) {
        return trial;
    }
    trial.snap = PricePortfolio(legs, quantities, spec, limits, false);
    ++stats.evaluations;
    trial.usable = trial.snap.priced && trial.snap.feasible && !trial.snap.empty;
    return trial;
}

void Consider(const Trial& trial, PortfolioObjective objective, std::span<const double> quantities,
              std::vector<double>& best_q, double& best_obj, bool& found) {
    if (!trial.usable) {
        return;
    }
    const double objective_value = ObjectiveOf(trial.snap, objective);
    if (!found || objective_value > best_obj) {
        best_obj = objective_value;
        found = true;
        best_q.assign(quantities.begin(), quantities.end());
    }
}

}  // namespace

SearchOutcome SearchSingle(std::span<const PortfolioLeg> legs, const PortfolioSpec& spec, const PortfolioLimits& limits,
                           const OptimizerConfig& config, std::span<double> quantities) {
    SearchOutcome stats;
    if (quantities.size() != legs.size()) {
        stats.stop = StopReason::InvalidInput;
        return stats;
    }
    std::vector<double> best(quantities.size(), 0.0);
    double best_obj = -Inf();
    bool found = false;
    ZeroQuantities(quantities);
    for (std::size_t i = 0; i < legs.size(); ++i) {
        const int steps = MaxSteps(legs[i], limits, config.unguided_quantity_cap);
        for (int k = 1; k <= steps; ++k) {
            if (stats.evaluations >= config.max_evaluations) {
                stats.stop = StopReason::EvaluationLimit;
                break;
            }
            quantities[i] = static_cast<double>(k) * legs[i].quantity_step;
            const Trial trial = EvaluateAt(legs, quantities, spec, limits, stats);
            Consider(trial, config.objective, quantities, best, best_obj, found);
            quantities[i] = 0.0;
        }
        if (stats.stop == StopReason::EvaluationLimit) {
            break;
        }
    }
    ZeroQuantities(quantities);
    if (found) {
        for (std::size_t i = 0; i < quantities.size(); ++i) {
            quantities[i] = best[i];
        }
        stats.objective = best_obj;
        stats.found = true;
    }
    stats.completed_grid = stats.stop != StopReason::EvaluationLimit;
    return stats;
}

SearchOutcome SearchPairs(std::span<const PortfolioLeg> legs, const PortfolioSpec& spec, const PortfolioLimits& limits,
                          const OptimizerConfig& config, std::span<double> quantities) {
    SearchOutcome stats;
    if (quantities.size() != legs.size()) {
        stats.stop = StopReason::InvalidInput;
        return stats;
    }
    std::vector<double> best(quantities.size(), 0.0);
    double best_obj = -Inf();
    bool found = false;
    ZeroQuantities(quantities);
    for (std::size_t i = 0; i < legs.size(); ++i) {
        const int steps_i = MaxSteps(legs[i], limits, config.unguided_quantity_cap);
        for (std::size_t j = i + 1; j < legs.size(); ++j) {
            const int steps_j = MaxSteps(legs[j], limits, config.unguided_quantity_cap);
            for (int ki = 0; ki <= steps_i; ++ki) {
                for (int kj = 0; kj <= steps_j; ++kj) {
                    if (ki == 0 && kj == 0) {
                        continue;
                    }
                    if (stats.evaluations >= config.max_evaluations) {
                        stats.stop = StopReason::EvaluationLimit;
                        break;
                    }
                    quantities[i] = static_cast<double>(ki) * legs[i].quantity_step;
                    quantities[j] = static_cast<double>(kj) * legs[j].quantity_step;
                    const Trial trial = EvaluateAt(legs, quantities, spec, limits, stats);
                    Consider(trial, config.objective, quantities, best, best_obj, found);
                }
                if (stats.stop == StopReason::EvaluationLimit) {
                    break;
                }
            }
            quantities[i] = 0.0;
            quantities[j] = 0.0;
            if (stats.stop == StopReason::EvaluationLimit) {
                break;
            }
        }
        if (stats.stop == StopReason::EvaluationLimit) {
            break;
        }
    }
    ZeroQuantities(quantities);
    if (found) {
        for (std::size_t i = 0; i < quantities.size(); ++i) {
            quantities[i] = best[i];
        }
        stats.objective = best_obj;
        stats.found = true;
    }
    stats.completed_grid = stats.stop != StopReason::EvaluationLimit;
    return stats;
}

SearchOutcome SearchGreedy(std::span<const PortfolioLeg> legs, const PortfolioSpec& spec, const PortfolioLimits& limits,
                           const OptimizerConfig& config, std::span<double> quantities) {
    SearchOutcome stats;
    if (quantities.size() != legs.size()) {
        stats.stop = StopReason::InvalidInput;
        return stats;
    }
    PortfolioTotals totals = SumTotals(legs, quantities);
    auto price = [&](const PortfolioTotals& book) {
        return PriceFromTotals(book, legs, quantities, spec, limits, false);
    };
    PortfolioSnapshot current = price(totals);
    ++stats.evaluations;
    if (!current.priced || !(current.feasible || current.empty)) {
        stats.stop = StopReason::InvalidInput;
        return stats;
    }
    int checks = 0;
    while (stats.iterations < config.max_iterations && stats.evaluations < config.max_evaluations) {
        int best_leg = -1;
        double best_obj = ObjectiveOf(current, config.objective);
        PortfolioTotals best_totals = totals;
        double best_quantity = 0.0;
        for (std::size_t i = 0; i < legs.size(); ++i) {
            if (stats.evaluations >= config.max_evaluations) {
                stats.stop = StopReason::EvaluationLimit;
                break;
            }
            const double next = quantities[i] + legs[i].quantity_step;
            if (next > limits.max_quantity_per_instrument) {
                continue;
            }
            const double previous = quantities[i];
            ApplyQuantityChange(totals, legs[i], previous, next);
            quantities[i] = next;
            const PortfolioSnapshot trial = price(totals);
            ++stats.evaluations;
            ++checks;
            if ((checks % 32) == 0) {
                const PortfolioTotals full = SumTotals(legs, quantities);
                if (!TotalsClose(full, totals, 1e-6)) {
                    stats.stop = StopReason::InvalidInput;
                    ApplyQuantityChange(totals, legs[i], next, previous);
                    quantities[i] = previous;
                    return stats;
                }
            }
            const bool take = trial.priced && trial.feasible && !trial.empty &&
                              ObjectiveOf(trial, config.objective) > best_obj + config.improvement_tolerance;
            if (take) {
                best_obj = ObjectiveOf(trial, config.objective);
                best_leg = static_cast<int>(i);
                best_totals = totals;
                best_quantity = next;
            }
            ApplyQuantityChange(totals, legs[i], next, previous);
            quantities[i] = previous;
        }
        if (stats.stop == StopReason::EvaluationLimit || best_leg < 0) {
            if (stats.stop != StopReason::EvaluationLimit) {
                stats.stop = StopReason::NoImprovement;
            }
            break;
        }
        totals = best_totals;
        quantities[static_cast<std::size_t>(best_leg)] = best_quantity;
        current = price(totals);
        ++stats.iterations;
    }
    if (stats.iterations >= config.max_iterations && stats.stop == StopReason::Completed) {
        stats.stop = StopReason::IterationLimit;
    }
    stats.found = current.priced && current.feasible && !current.empty;
    stats.objective = stats.found ? ObjectiveOf(current, config.objective) : ObjectiveOf(current, config.objective);
    if (current.empty) {
        stats.objective = 0.0;
        stats.found = false;
    }
    return stats;
}

SearchOutcome SearchLocal(std::span<const PortfolioLeg> legs, const PortfolioSpec& spec, const PortfolioLimits& limits,
                          const OptimizerConfig& config, std::span<double> quantities) {
    SearchOutcome stats;
    if (quantities.size() != legs.size()) {
        stats.stop = StopReason::InvalidInput;
        return stats;
    }
    PortfolioSnapshot current = PricePortfolio(legs, quantities, spec, limits, false);
    ++stats.evaluations;
    if (!current.priced || !(current.feasible || current.empty)) {
        stats.stop = StopReason::InvalidInput;
        return stats;
    }
    auto try_move = [&](std::size_t index, double next, double& best_obj, int& best_index, double& best_quantity,
                        int& pair_index) {
        if (next < -kTol || stats.evaluations >= config.max_evaluations) {
            return;
        }
        const double previous = quantities[index];
        if (std::abs(next - previous) <= kTol) {
            return;
        }
        quantities[index] = std::max(0.0, next);
        const PortfolioSnapshot trial = PricePortfolio(legs, quantities, spec, limits, false);
        ++stats.evaluations;
        quantities[index] = previous;
        if (trial.priced && trial.feasible && !trial.empty &&
            ObjectiveOf(trial, config.objective) > best_obj + config.improvement_tolerance) {
            best_obj = ObjectiveOf(trial, config.objective);
            best_index = static_cast<int>(index);
            best_quantity = std::max(0.0, next);
            pair_index = -1;
        }
    };
    while (stats.iterations < config.max_iterations && stats.evaluations < config.max_evaluations) {
        double best_obj = ObjectiveOf(current, config.objective);
        int best_index = -1;
        double best_quantity = 0.0;
        int second_index = -1;
        double second_delta = 0.0;
        for (std::size_t i = 0; i < legs.size(); ++i) {
            const double step = legs[i].quantity_step;
            try_move(i, quantities[i] + step, best_obj, best_index, best_quantity, second_index);
            try_move(i, quantities[i] - step, best_obj, best_index, best_quantity, second_index);
            try_move(i, 0.0, best_obj, best_index, best_quantity, second_index);
        }
        for (std::size_t i = 0; i < legs.size() && stats.evaluations < config.max_evaluations; ++i) {
            for (std::size_t j = 0; j < legs.size(); ++j) {
                if (i == j || quantities[i] + kTol < legs[i].quantity_step) {
                    continue;
                }
                if (stats.evaluations >= config.max_evaluations) {
                    break;
                }
                const double prev_i = quantities[i];
                const double prev_j = quantities[j];
                quantities[i] = prev_i - legs[i].quantity_step;
                quantities[j] = prev_j + legs[j].quantity_step;
                const PortfolioSnapshot trial = PricePortfolio(legs, quantities, spec, limits, false);
                ++stats.evaluations;
                quantities[i] = prev_i;
                quantities[j] = prev_j;
                if (trial.priced && trial.feasible && !trial.empty &&
                    ObjectiveOf(trial, config.objective) > best_obj + config.improvement_tolerance) {
                    best_obj = ObjectiveOf(trial, config.objective);
                    best_index = static_cast<int>(i);
                    best_quantity = prev_i - legs[i].quantity_step;
                    second_index = static_cast<int>(j);
                    second_delta = legs[j].quantity_step;
                }
            }
        }
        if (stats.evaluations >= config.max_evaluations) {
            stats.stop = StopReason::EvaluationLimit;
            break;
        }
        if (best_index < 0) {
            stats.stop = StopReason::NoImprovement;
            break;
        }
        quantities[static_cast<std::size_t>(best_index)] = best_quantity;
        if (second_index >= 0) {
            quantities[static_cast<std::size_t>(second_index)] += second_delta;
        }
        current = PricePortfolio(legs, quantities, spec, limits, false);
        ++stats.evaluations;
        ++stats.iterations;
    }
    if (stats.iterations >= config.max_iterations && stats.stop == StopReason::Completed) {
        stats.stop = StopReason::IterationLimit;
    }
    stats.found = current.priced && current.feasible && !current.empty;
    stats.objective = current.empty ? 0.0 : ObjectiveOf(current, config.objective);
    return stats;
}

SearchOutcome SearchExhaustive(std::span<const PortfolioLeg> legs, const PortfolioSpec& spec,
                               const PortfolioLimits& limits, const OptimizerConfig& config,
                               std::span<double> quantities) {
    SearchOutcome stats;
    if (quantities.size() != legs.size()) {
        stats.stop = StopReason::InvalidInput;
        return stats;
    }
    std::vector<int> steps(legs.size(), 0);
    std::vector<int> max_steps(legs.size(), 0);
    std::vector<double> best(quantities.size(), 0.0);
    double best_obj = -Inf();
    bool found = false;
    for (std::size_t i = 0; i < legs.size(); ++i) {
        max_steps[i] = MaxSteps(legs[i], limits, config.unguided_quantity_cap);
    }
    auto write = [&]() {
        for (std::size_t i = 0; i < legs.size(); ++i) {
            quantities[i] = static_cast<double>(steps[i]) * legs[i].quantity_step;
        }
    };
    bool more = true;
    while (more) {
        if (stats.evaluations >= config.max_evaluations) {
            stats.stop = StopReason::EvaluationLimit;
            stats.completed_grid = false;
            break;
        }
        write();
        const bool any = std::any_of(quantities.begin(), quantities.end(), [](double q) { return q > 0.0; });
        if (any) {
            const Trial trial = EvaluateAt(legs, quantities, spec, limits, stats);
            Consider(trial, config.objective, quantities, best, best_obj, found);
        }
        std::size_t cursor = 0;
        for (; cursor < steps.size(); ++cursor) {
            if (steps[cursor] < max_steps[cursor]) {
                ++steps[cursor];
                break;
            }
            steps[cursor] = 0;
        }
        more = cursor < steps.size();
    }
    if (stats.stop != StopReason::EvaluationLimit) {
        stats.completed_grid = true;
        stats.stop = StopReason::Completed;
    }
    ZeroQuantities(quantities);
    if (found) {
        for (std::size_t i = 0; i < quantities.size(); ++i) {
            quantities[i] = best[i];
        }
        stats.objective = best_obj;
        stats.found = true;
    }
    return stats;
}

std::vector<int> SelectPool(std::span<const PortfolioLeg> legs, PoolMode mode, int k,
                            bool include_negative_individuals) {
    std::vector<int> ids;
    ids.reserve(legs.size());
    for (std::size_t i = 0; i < legs.size(); ++i) {
        if (!legs[i].hard_valid) {
            continue;
        }
        if (!include_negative_individuals && !legs[i].economic_pass) {
            continue;
        }
        if (mode == PoolMode::Pareto && !legs[i].on_pareto) {
            continue;
        }
        ids.push_back(static_cast<int>(i));
    }
    if (mode == PoolMode::AllHardValid || mode == PoolMode::Pareto || k <= 0) {
        return ids;
    }
    auto better = [&](int left, int right, bool by_score) {
        const double lv = by_score ? legs[static_cast<std::size_t>(left)].strike_score
                                   : legs[static_cast<std::size_t>(left)].conservative_pnl;
        const double rv = by_score ? legs[static_cast<std::size_t>(right)].strike_score
                                   : legs[static_cast<std::size_t>(right)].conservative_pnl;
        if (lv != rv) {
            return lv > rv;
        }
        return legs[static_cast<std::size_t>(left)].instrument_id < legs[static_cast<std::size_t>(right)].instrument_id;
    };
    if (mode == PoolMode::TopStrikeScore || mode == PoolMode::TopConservativePnL) {
        const bool by_score = mode == PoolMode::TopStrikeScore;
        std::sort(ids.begin(), ids.end(), [&](int left, int right) { return better(left, right, by_score); });
        if (static_cast<int>(ids.size()) > k) {
            ids.resize(static_cast<std::size_t>(k));
        }
        return ids;
    }
    std::vector<int> by_score = ids;
    std::vector<int> by_pnl = ids;
    std::sort(by_score.begin(), by_score.end(), [&](int left, int right) { return better(left, right, true); });
    std::sort(by_pnl.begin(), by_pnl.end(), [&](int left, int right) { return better(left, right, false); });
    if (static_cast<int>(by_score.size()) > k) {
        by_score.resize(static_cast<std::size_t>(k));
    }
    if (static_cast<int>(by_pnl.size()) > k) {
        by_pnl.resize(static_cast<std::size_t>(k));
    }
    std::vector<int> united = by_score;
    for (const int id : by_pnl) {
        if (std::find(united.begin(), united.end(), id) == united.end()) {
            united.push_back(id);
        }
    }
    std::sort(united.begin(), united.end());
    return united;
}

namespace {

void CopySnapshot(const PortfolioSnapshot& snap, const HedgeComparison& hedges, PortfolioOptimizationResult& out) {
    out.portfolio_delta = snap.totals.delta;
    out.portfolio_gamma = snap.totals.gamma;
    out.portfolio_theta = snap.totals.theta;
    out.portfolio_vega = snap.totals.vega;
    out.portfolio_vanna = snap.totals.vanna;
    out.portfolio_volga = snap.totals.volga;
    out.portfolio_delta_effective = snap.totals.delta_effective;
    out.portfolio_gamma_effective = snap.totals.gamma_effective;
    out.portfolio_delta_in_futures = snap.delta_in_futures;
    out.portfolio_gamma_in_futures = snap.gamma_in_futures;
    out.portfolio_premium_paid = snap.totals.premium;
    out.portfolio_entry_cash_required = snap.entry_cash;
    out.portfolio_expected_gamma_pnl = snap.expected_gamma_pnl;
    out.portfolio_expected_theta_pnl = snap.expected_theta_pnl;
    out.portfolio_expected_net_pnl = snap.expected_net_pnl;
    out.portfolio_conservative_expected_pnl = snap.conservative_expected_pnl;
    out.portfolio_expected_return_on_premium = snap.return_on_premium;
    out.portfolio_conservative_return_on_premium = snap.conservative_return_on_premium;
    out.portfolio_break_even_rv = snap.break_even_rv;
    out.portfolio_score = snap.score;
    out.initial_hedge_cost = snap.initial_hedge_cost;
    out.estimated_final_hedge_cost = snap.estimated_final_hedge_cost;
    out.expected_dynamic_hedge_cost = snap.expected_dynamic_hedge_cost;
    out.portfolio_delta_threshold = snap.delta_threshold;
    out.executable_portfolio_delta_threshold = snap.executable_delta_threshold;
    out.initial_residual_delta = snap.initial_residual_delta;
    out.residual_delta_rms = snap.residual_delta_rms;
    out.expected_hedge_count = snap.expected_hedge_count;
    out.expected_hedge_turnover = snap.expected_hedge_turnover;
    out.portfolio_hedging_benefit = hedges.ok ? hedges.benefit : 0.0;
    out.instrument_count = snap.totals.instrument_count;
    out.total_option_quantity = snap.totals.option_quantity;
    out.target_futures_position = snap.target_futures_position;
    out.is_budget_satisfied = true;
    out.is_liquidity_satisfied = true;
    out.is_risk_satisfied = true;
    out.has_positive_conservative_pnl = snap.conservative_expected_pnl > 0.0;
    out.violation_count = 0;
}

void FillPositions(std::span<const PortfolioLeg> legs, std::span<const double> quantities,
                   PortfolioOptimizationResult& out) {
    out.option_positions.clear();
    for (std::size_t i = 0; i < legs.size(); ++i) {
        if (!(quantities[i] > kTol)) {
            continue;
        }
        OptionTarget target;
        target.instrument_id = legs[i].instrument_id;
        target.strike = legs[i].strike;
        target.option_type = legs[i].option_type;
        target.target_quantity = quantities[i];
        target.estimated_entry_price = legs[i].ask;
        target.option_multiplier = legs[i].option_multiplier;
        target.premium_paid = quantities[i] * legs[i].option_multiplier * legs[i].ask;
        out.option_positions.push_back(target);
    }
    std::sort(out.option_positions.begin(), out.option_positions.end(), [](const OptionTarget& left, const OptionTarget& right) {
        if (left.instrument_id != right.instrument_id) {
            return left.instrument_id < right.instrument_id;
        }
        if (left.option_type != right.option_type) {
            return left.option_type < right.option_type;
        }
        return left.strike < right.strike;
    });
}

}  // namespace

void OptimizePortfolio(std::span<const PortfolioLeg> legs, const PortfolioSpec& spec, const PortfolioLimits& limits,
                       const OptimizerConfig& config, PortfolioOptimizationResult& out) {
    const auto started = std::chrono::steady_clock::now();
    out = {};
    out.expiration = spec.expiration;
    out.underlying_instrument_id = spec.underlying_instrument_id;
    out.snapshot_timestamp = spec.snapshot_timestamp;
    out.snapshot_version = spec.snapshot_version;
    out.objective_type = config.objective;
    out.is_empty_portfolio = true;
    out.is_budget_satisfied = true;
    out.is_liquidity_satisfied = true;
    out.is_risk_satisfied = true;
    if (!spec.forecast_valid || !Finite(spec.forecast_rv) || spec.forecast_rv < 0.0 || !SpecReady(spec)) {
        out.is_valid = false;
        out.status = spec.forecast_valid ? PortfolioStatus::InvalidInput : PortfolioStatus::InvalidForecast;
        out.termination_reason = StopReason::InvalidInput;
        return;
    }
    for (const PortfolioLeg& leg : legs) {
        if (leg.hard_valid && (!Finite(leg.delta) || !Finite(leg.gamma) || !Finite(leg.ask))) {
            out.is_valid = false;
            out.status = PortfolioStatus::NumericalError;
            out.termination_reason = StopReason::InvalidInput;
            return;
        }
    }
    const std::vector<int> pool =
        SelectPool(legs, PoolMode::AllHardValid, 0, config.include_negative_individuals);
    std::vector<PortfolioLeg> chosen;
    chosen.reserve(pool.size());
    for (const int id : pool) {
        chosen.push_back(legs[static_cast<std::size_t>(id)]);
    }
    const std::span<const PortfolioLeg> book = chosen;
    std::vector<double> empty(book.size(), 0.0);
    std::vector<double> best = empty;
    double best_obj = 0.0;
    OptimizerKind best_kind = OptimizerKind::None;
    SearchOutcome single;
    SearchOutcome pairs;
    SearchOutcome greedy;
    SearchOutcome local;
    SearchOutcome exhaustive;
    std::vector<double> pair_quantities;
    auto take = [&](const SearchOutcome& outcome, std::span<const double> quantities, OptimizerKind kind, double& slot) {
        out.iterations += outcome.iterations;
        out.evaluated_portfolios += outcome.evaluations;
        if (outcome.stop == StopReason::EvaluationLimit || outcome.stop == StopReason::IterationLimit) {
            out.termination_reason = outcome.stop;
        }
        if (!outcome.found) {
            slot = 0.0;
            return;
        }
        slot = outcome.objective;
        const PortfolioSnapshot snap = PricePortfolio(book, quantities, spec, limits, false);
        if (!EconomicsOk(snap, limits)) {
            return;
        }
        if (outcome.objective > best_obj) {
            best_obj = outcome.objective;
            best.assign(quantities.begin(), quantities.end());
            best_kind = kind;
        }
    };
    if (config.run_single) {
        std::vector<double> q(book.size(), 0.0);
        single = SearchSingle(book, spec, limits, config, q);
        take(single, q, OptimizerKind::Single, out.best_single_instrument_pnl);
    }
    if (config.run_pairs) {
        std::vector<double> q(book.size(), 0.0);
        pairs = SearchPairs(book, spec, limits, config, q);
        if (pairs.found) {
            pair_quantities = q;
        }
        take(pairs, q, OptimizerKind::Pair, out.best_pair_pnl);
    }
    if (config.run_greedy) {
        std::vector<double> q(book.size(), 0.0);
        greedy = SearchGreedy(book, spec, limits, config, q);
        take(greedy, q, OptimizerKind::Greedy, out.greedy_pnl);
    }
    if (config.run_multistart) {
        struct Seed {
            std::vector<double> quantities;
            double objective = 0;
        };
        std::vector<Seed> seeds;
        const int seed_cap = std::max(1, config.multistart_singles);
        for (std::size_t i = 0; i < book.size() && out.evaluated_portfolios < config.max_evaluations; ++i) {
            std::vector<double> q(book.size(), 0.0);
            double local_best = -Inf();
            std::vector<double> local_q = q;
            const int steps = MaxSteps(book[i], limits, config.unguided_quantity_cap);
            for (int k = 1; k <= steps && out.evaluated_portfolios < config.max_evaluations; ++k) {
                q[i] = static_cast<double>(k) * book[i].quantity_step;
                const PortfolioSnapshot snap = PricePortfolio(book, q, spec, limits, false);
                ++out.evaluated_portfolios;
                if (!snap.priced || !snap.feasible || snap.empty) {
                    continue;
                }
                const double objective = ObjectiveOf(snap, config.objective);
                if (objective > local_best) {
                    local_best = objective;
                    local_q = q;
                }
            }
            if (!(local_best > -Inf() / 2.0)) {
                continue;
            }
            seeds.push_back(Seed{local_q, local_best});
            std::sort(seeds.begin(), seeds.end(),
                      [](const Seed& left, const Seed& right) { return left.objective > right.objective; });
            if (static_cast<int>(seeds.size()) > seed_cap) {
                seeds.pop_back();
            }
        }
        std::vector<double> from_empty(book.size(), 0.0);
        const SearchOutcome empty_start = SearchGreedy(book, spec, limits, config, from_empty);
        take(empty_start, from_empty, OptimizerKind::MultiStart, out.greedy_pnl);
        for (const Seed& seed : seeds) {
            std::vector<double> q = seed.quantities;
            const SearchOutcome seeded = SearchGreedy(book, spec, limits, config, q);
            take(seeded, q, OptimizerKind::MultiStart, out.greedy_pnl);
        }
        if (!pair_quantities.empty()) {
            std::vector<double> q = pair_quantities;
            const SearchOutcome seeded = SearchGreedy(book, spec, limits, config, q);
            take(seeded, q, OptimizerKind::MultiStart, out.greedy_pnl);
        }
    }
    if (config.run_local) {
        std::vector<double> q = best;
        const double before = best_obj;
        local = SearchLocal(book, spec, limits, config, q);
        if (local.found && local.objective + kTol < before) {
            local.objective = before;
        } else {
            take(local, q, OptimizerKind::LocalSearch, out.local_search_pnl);
        }
        if (!local.found) {
            out.local_search_pnl = before;
        }
    }
    if (config.run_exhaustive) {
        std::vector<double> q(book.size(), 0.0);
        exhaustive = SearchExhaustive(book, spec, limits, config, q);
        double slot = 0.0;
        take(exhaustive, q, OptimizerKind::Exhaustive, slot);
        out.is_global_optimum_proven = config.space_is_complete && exhaustive.completed_grid &&
                                       std::abs(best_obj - (exhaustive.found ? exhaustive.objective : 0.0)) <= 1e-8;
    }
    const PortfolioSnapshot chosen_snap = PricePortfolio(book, best, spec, limits, config.compute_break_even);
    const bool keep = chosen_snap.empty || (chosen_snap.priced && chosen_snap.feasible && EconomicsOk(chosen_snap, limits) &&
                                            ObjectiveOf(chosen_snap, config.objective) > 0.0);
    out.optimizer_type = best_kind;
    out.objective_value = keep && !chosen_snap.empty ? ObjectiveOf(chosen_snap, config.objective) : 0.0;
    out.is_valid = true;
    out.status = PortfolioStatus::Valid;
    out.is_empty_portfolio = !keep || chosen_snap.empty || !(ObjectiveOf(chosen_snap, config.objective) > 0.0);
    if (out.is_empty_portfolio) {
        out.optimizer_type = OptimizerKind::None;
        out.objective_value = 0.0;
        out.target_futures_position = 0.0;
        out.is_global_optimum_proven = out.is_global_optimum_proven && !exhaustive.found;
    } else {
        const HedgeComparison hedges = CompareHedging(book, best, spec, limits);
        CopySnapshot(chosen_snap, hedges, out);
        FillPositions(book, best, out);
        const bool stress_limit = limits.max_volatility_stress_loss.has_value() ||
                                  limits.max_volatility_risk_ratio.has_value() ||
                                  limits.min_break_even_iv_drop.has_value();
        if (stress_limit) {
            std::vector<VolLeg> vol_legs;
            vol_legs.reserve(book.size());
            bool missing_iv = false;
            for (std::size_t i = 0; i < book.size(); ++i) {
                if (!(best[i] > 0.0)) {
                    continue;
                }
                if (!(book[i].filtered_iv > 0.0)) {
                    missing_iv = true;
                }
                VolLeg leg;
                leg.instrument_id = book[i].instrument_id;
                leg.strike = book[i].strike;
                leg.option_type = book[i].option_type;
                leg.quantity = best[i];
                leg.multiplier = book[i].option_multiplier;
                leg.expiry = book[i].time_to_expiration > 0.0 ? book[i].time_to_expiration : spec.expiration;
                leg.iv = book[i].filtered_iv;
                leg.delta = book[i].delta;
                leg.gamma = book[i].gamma;
                leg.theta = book[i].theta;
                leg.vega = book[i].vega;
                leg.vanna = book[i].vanna;
                leg.volga = book[i].volga;
                vol_legs.push_back(leg);
            }
            PortfolioRiskView view;
            view.forward = spec.forward;
            view.expiration = spec.expiration;
            view.conservative_pnl = out.portfolio_conservative_expected_pnl;
            view.expected_net_pnl = out.portfolio_expected_net_pnl;
            view.futures_position = out.target_futures_position;
            view.futures_multiplier = spec.futures.multiplier;
            view.book = BookKind::Target;
            ShockSpec mandatory;
            mandatory.kind = IvShockKind::Factor;
            mandatory.factor.level = -0.03;
            VolRiskLimits gate;
            gate.enabled = true;
            gate.max_volatility_stress_loss = limits.max_volatility_stress_loss;
            gate.max_volatility_risk_ratio = limits.max_volatility_risk_ratio;
            gate.min_break_even_iv_drop = limits.min_break_even_iv_drop;
            const PortfolioVolatilityRiskResult risk =
                missing_iv ? PortfolioVolatilityRiskResult{}
                           : AssessBook(view, vol_legs, mandatory, gate, {}, {});
            if (missing_iv || !risk.is_risk_limit_satisfied) {
                out = {};
                out.is_valid = true;
                out.is_empty_portfolio = true;
                out.status = PortfolioStatus::Valid;
                out.objective_value = 0;
                out.is_budget_satisfied = true;
                out.is_liquidity_satisfied = true;
                out.is_risk_satisfied = false;
                out.constraint_violations[0] = PortfolioViolation::VolatilityStress;
                out.violation_count = 1;
                out.expiration = spec.expiration;
                out.underlying_instrument_id = spec.underlying_instrument_id;
            }
        }
    }
    if (out.termination_reason == StopReason::Completed && !config.run_exhaustive && !config.run_local &&
        !config.run_greedy && !config.run_pairs && !config.run_single) {
        out.termination_reason = StopReason::Completed;
    }
    const auto stopped = std::chrono::steady_clock::now();
    out.optimization_duration = std::chrono::duration<double>(stopped - started).count();
}

ReoptimizeDecision ShouldReoptimize(const MarketStamp& previous, const MarketStamp& now, const ReoptimizeConfig& config) {
    ReoptimizeDecision decision;
    if (!now.has_previous || !previous.has_previous) {
        decision.due = true;
        decision.cause = ReoptimizeCause::First;
        return decision;
    }
    if (config.on_parameter_change && now.parameter_epoch != previous.parameter_epoch) {
        decision.due = true;
        decision.cause = ReoptimizeCause::Parameters;
        return decision;
    }
    if (config.min_interval > 0.0 && now.time - previous.time >= config.min_interval) {
        decision.due = true;
        decision.cause = ReoptimizeCause::Interval;
        return decision;
    }
    const auto moved = [](double before, double after, double fraction) {
        if (!(fraction > 0.0) || !std::isfinite(before) || !std::isfinite(after)) {
            return false;
        }
        const double scale = std::max(1e-12, std::abs(before));
        return std::abs(after - before) / scale >= fraction;
    };
    if (moved(previous.forward, now.forward, config.price_fraction)) {
        decision.due = true;
        decision.cause = ReoptimizeCause::Price;
        return decision;
    }
    if (moved(previous.forecast_rv, now.forecast_rv, config.rv_fraction)) {
        decision.due = true;
        decision.cause = ReoptimizeCause::Forecast;
        return decision;
    }
    if (moved(previous.spread, now.spread, config.spread_fraction)) {
        decision.due = true;
        decision.cause = ReoptimizeCause::Spread;
        return decision;
    }
    if (moved(previous.liquidity, now.liquidity, config.liquidity_fraction)) {
        decision.due = true;
        decision.cause = ReoptimizeCause::Liquidity;
        return decision;
    }
    if (config.on_leader_change && now.leader_id != previous.leader_id) {
        decision.due = true;
        decision.cause = ReoptimizeCause::Ranking;
        return decision;
    }
    return decision;
}

bool ResultIsCurrent(const PortfolioOptimizationResult& result, int snapshot_version) noexcept {
    return result.snapshot_version == snapshot_version && result.is_valid;
}

}  // namespace te
