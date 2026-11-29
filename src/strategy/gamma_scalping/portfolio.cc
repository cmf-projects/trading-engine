#include "strategy/gamma_scalping/portfolio.hpp"
#include "strategy/gamma_scalping/vol_risk.hpp"

#include "strategy/gamma_scalping/numeric.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <vector>

namespace te {
namespace {

constexpr double kTol = 1e-8;
constexpr double kNaN = std::numeric_limits<double>::quiet_NaN();

[[nodiscard]] double Inf() noexcept { return std::numeric_limits<double>::infinity(); }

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

struct LegCost {
    double round_trip = 0;
    double entry = 0;
    double exit = 0;
    double fees = 0;
    bool ok = true;
};

[[nodiscard]] LegCost CostAt(const PortfolioLeg& leg, double quantity) {
    if (!(quantity > 0.0)) {
        return {};
    }
    const std::optional<OptionRoundTrip> cost = MakeOptionRoundTrip(
        quantity, leg.option_multiplier, leg.bid, leg.ask, quantity * leg.round_trip_fee_per_contract);
    return cost ? LegCost{cost->round_trip, cost->entry, cost->exit_estimate, cost->fees, true}
                : LegCost{0, 0, 0, 0, false};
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
            return snap.conservative_return_on_premium.value_or(-Inf());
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

[[nodiscard]] bool Usable(const PortfolioSnapshot& snap) noexcept {
    return snap.priced && snap.feasible && !snap.empty;
}

}  // namespace

std::span<const double> DefaultReoptimizeSeconds() {
    static constexpr double kSeconds[] = {0.1, 0.5, 1.0, 5.0, 10.0, 30.0};
    return kSeconds;
}

double RawPortfolioDeltaThreshold(double gamma_in_futures, double hedge_unit_cost, double threshold_multiplier) {
    if (!Finite(gamma_in_futures, threshold_multiplier) || !NonNeg(hedge_unit_cost) || !(threshold_multiplier >= 1.0)) {
        return kNaN;
    }
    return 2.0 * threshold_multiplier * hedge_unit_cost * std::abs(gamma_in_futures);
}

double GammaRetention(double gamma_in_futures, double hedge_unit_cost, double delta_threshold) {
    if (!Finite(gamma_in_futures) || !NonNeg(hedge_unit_cost) || !Pos(delta_threshold) ||
        !(std::abs(gamma_in_futures) > 0.0)) {
        return kNaN;
    }
    if (hedge_unit_cost == 0.0) {
        return 1.0;
    }
    return 1.0 - 2.0 * hedge_unit_cost * std::abs(gamma_in_futures) / delta_threshold;
}

double DynamicHedgeCost(double gamma_in_futures, double delta_threshold, double forward, double integrated_variance,
                        double cost_per_contract) {
    if (!Finite(gamma_in_futures) || !Pos(delta_threshold, forward) || !NonNeg(integrated_variance, cost_per_contract)) {
        return kNaN;
    }
    return cost_per_contract * gamma_in_futures * gamma_in_futures * forward * forward * integrated_variance /
           delta_threshold;
}

GreekBook AggregateGreeks(std::span<const PortfolioLeg> legs, std::span<const double> quantities,
                          double futures_multiplier) {
    GreekBook book;
    if (legs.size() != quantities.size() || !Pos(futures_multiplier)) {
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
    book.ok = Finite(book.delta, book.gamma, book.theta, book.vega, book.vanna, book.volga);
    return book;
}

void ApplyQuantityChange(PortfolioTotals& totals, const PortfolioLeg& leg, double old_quantity, double new_quantity) {
    const double held = std::max(0.0, new_quantity);
    const bool on_step = held == 0.0 ? Pos(leg.quantity_step) : OnStep(held, leg.quantity_step);
    if (!on_step || !Finite(old_quantity) || old_quantity < -kTol) {
        totals.steps_ok = false;
    }
    if (new_quantity < -kTol) {
        totals.steps_ok = false;
        totals.costs_ok = false;
        return;
    }
    const double dq = new_quantity - old_quantity;
    const double scale = leg.option_multiplier;
    if (!Pos(scale, leg.ask) || !Finite(leg.delta, leg.gamma, leg.theta, leg.vega, leg.vanna, leg.volga)) {
        totals.costs_ok = false;
        return;
    }
    totals.delta += dq * scale * leg.delta;
    totals.gamma += dq * scale * leg.gamma;
    totals.theta += dq * scale * leg.theta;
    totals.vega += dq * scale * leg.vega;
    totals.vanna += dq * scale * leg.vanna;
    totals.volga += dq * scale * leg.volga;
    if (!leg.effective_ok || !Finite(leg.delta_effective, leg.gamma_effective)) {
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
    const LegCost next = CostAt(leg, held);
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
    const auto near = [tolerance](double a, double b) { return Finite(a, b) && std::abs(a - b) <= tolerance; };
    return near(left.delta, right.delta) && near(left.gamma, right.gamma) && near(left.theta, right.theta) &&
           near(left.vega, right.vega) && near(left.vanna, right.vanna) && near(left.volga, right.volga) &&
           near(left.premium, right.premium) && near(left.round_trip, right.round_trip) &&
           near(left.option_quantity, right.option_quantity) && left.instrument_count == right.instrument_count &&
           left.costs_ok == right.costs_ok;
}

namespace {

[[nodiscard]] bool SpecReady(const PortfolioSpec& spec) noexcept {
    return Pos(spec.forward, spec.holding_seconds, spec.holding_seconds / kSecondsPerYear) &&
           NonNeg(spec.forecast_haircut) && spec.forecast_haircut <= 1.0 && Finite(spec.threshold_multiplier) &&
           spec.threshold_multiplier >= 1.0;
}

// Prices totals into snap and returns the status. The snapshot is filled up
// to the point where pricing stops.
[[nodiscard]] PortfolioStatus PriceInto(PortfolioSnapshot& snap, const PortfolioTotals& totals,
                                        std::span<const PortfolioLeg> legs, std::span<const double> quantities,
                                        const PortfolioSpec& spec, const PortfolioLimits& limits,
                                        bool with_break_even) {
    const auto violate = [&snap](bool hit, PortfolioViolation violation) {
        if (hit) {
            AddUnique(snap.violations, snap.violation_count, violation);
        }
    };
    if (!(totals.option_quantity > kTol) && totals.instrument_count == 0 && totals.costs_ok && totals.steps_ok) {
        snap.priced = true;
        snap.empty = true;
        snap.feasible = true;
        snap.economics_ok = true;
        snap.objective = 0.0;
        return PortfolioStatus::Valid;
    }
    if (!totals.costs_ok || !Finite(totals.delta, totals.gamma, totals.theta, totals.premium, totals.round_trip)) {
        violate(true, PortfolioViolation::Nan);
        return PortfolioStatus::NumericalError;
    }
    if (!spec.forecast_valid || !NonNeg(spec.forecast_rv)) {
        return PortfolioStatus::InvalidForecast;
    }
    const double years = spec.holding_seconds / kSecondsPerYear;
    const bool sticky = spec.greeks_model == DeltaHedgeModel::StickyMoneyness;
    const std::optional<FuturesTradeCost> trade = MakeFuturesTradeCost(spec.futures);
    const std::optional<HedgeMultiplier> multiplier = MakeHedgeMultiplier(spec.threshold_multiplier);
    if (!SpecReady(spec) || (spec.expiration > 0.0 && years > spec.expiration) || (sticky && !totals.effective_ok) ||
        !trade || !multiplier || !(spec.lot.step > 0.0) || spec.lot.min_ticks < 1 ||
        !(spec.band.max_delta_threshold >= spec.band.min_delta_threshold) || !(spec.band.min_delta_threshold > 0.0)) {
        return PortfolioStatus::InvalidInput;
    }

    const PositionExposure position{totals.delta,           totals.gamma,           totals.theta, totals.vega,
                                    totals.delta_effective, totals.gamma_effective, totals.effective_ok};
    const std::optional<FuturesExposure> futures = ToFutures(position, spec.futures.multiplier);
    if (!futures) {
        return PortfolioStatus::NumericalError;
    }
    const double delta_fut = sticky ? futures->delta_effective : futures->delta;
    const double gamma_fut = sticky ? futures->gamma_effective : futures->gamma;
    const double position_gamma = sticky ? totals.gamma_effective : totals.gamma;
    snap.delta_in_futures = delta_fut;
    snap.gamma_in_futures = gamma_fut;
    snap.delta_effective_in_futures = futures->delta_effective;
    snap.gamma_effective_in_futures = futures->gamma_effective;
    if (!(gamma_fut > 0.0) || !(position_gamma > 0.0)) {
        return PortfolioStatus::InvalidInput;
    }

    const InitialHedge initial = PlanInitialHedge(delta_fut, 0.0, spec.lot, trade->cost_per_contract);
    if (initial.status != DiscreteHedgeStatus::Valid) {
        return PortfolioStatus::NumericalError;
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
        return PortfolioStatus::NumericalError;
    }
    snap.raw_delta_threshold = hedge.raw_delta_threshold;
    snap.delta_threshold = hedge.dynamic_delta_threshold;
    snap.executable_delta_threshold = std::max(hedge.dynamic_delta_threshold, spec.lot.min_order * 0.5);
    snap.lot_incompatible = snap.executable_delta_threshold > spec.band.max_delta_threshold + kTol;
    snap.residual_delta_rms = hedge.dynamic_delta_threshold / std::sqrt(6.0);
    snap.price_move_threshold = hedge.hedge_price_threshold.value_or(0.0);
    snap.price_move_threshold_bps = hedge.hedge_price_threshold_bps.value_or(0.0);
    snap.gamma_retention = GammaRetention(gamma_fut, trade->unit_cost, snap.delta_threshold);
    snap.executable_gamma_retention = GammaRetention(gamma_fut, trade->unit_cost, snap.executable_delta_threshold);

    const double integrated = spec.forecast_has_integrated ? spec.forecast_integrated_variance
                                                           : spec.forecast_rv * spec.forecast_rv * years;
    if (!NonNeg(integrated)) {
        return PortfolioStatus::InvalidForecast;
    }
    snap.forecast_integrated_variance = integrated;
    const bool brownian = spec.final_hedge == FinalHedgeModel::Brownian;
    double final_cost = std::abs(initial.futures_position) * trade->cost_per_contract;
    if (brownian) {
        const BrownianFinal close =
            EstimateBrownianFinal(delta_fut, gamma_fut, spec.forward, integrated, trade->cost_per_contract);
        if (!close.ok) {
            return PortfolioStatus::NumericalError;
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
    if (!factors.ready) {
        return status == PnLStatus::InvalidForecast ? PortfolioStatus::InvalidForecast : PortfolioStatus::NumericalError;
    }
    ExpectedPnLResult priced;
    EvaluateExpectedPnL(factors, integrated, spec.forecast_rv, priced);
    if (!priced.is_valid) {
        return PortfolioStatus::NumericalError;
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
        return PortfolioStatus::InvalidInput;
    }
    double conservative_final = final_cost;
    if (brownian) {
        const BrownianFinal cons_close = EstimateBrownianFinal(delta_fut, gamma_fut, spec.forward,
                                                               cut.conservative_integrated_variance, trade->cost_per_contract);
        if (!cons_close.ok) {
            return PortfolioStatus::NumericalError;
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
    EvaluateExpectedPnL(conservative_factors, cut.conservative_integrated_variance, cut.conservative_rv, conservative);
    if (!conservative.is_valid) {
        return PortfolioStatus::NumericalError;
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
        const double inside = 2.0 * (-totals.theta + fixed / years) / (gamma_net * spec.forward * spec.forward);
        if (!Pos(snap.gamma_retention) || !(gamma_net > 0.0)) {
            snap.break_even_search = BreakEvenSearch::NoFiniteRoot;
        } else if (!Finite(inside)) {
            snap.break_even_search = BreakEvenSearch::Invalid;
        } else {
            snap.break_even_search = BreakEvenSearch::Found;
            snap.break_even_rv = inside <= 0.0 ? 0.0 : std::sqrt(inside);
        }
    } else if (with_break_even) {
        auto net_at = [&](double rv) {
            ExpectedPnLResult tmp;
            const double variance = rv * rv * years;
            EvaluateExpectedPnL(factors, variance, std::max(rv, 0.0), tmp);
            if (!tmp.is_valid) {
                return kNaN;
            }
            const BrownianFinal close =
                EstimateBrownianFinal(delta_fut, gamma_fut, spec.forward, variance, trade->cost_per_contract);
            return close.ok ? tmp.expected_net_pnl + final_cost - close.estimated_cost : kNaN;
        };
        const BreakEvenRoot root =
            BisectBreakEven(net_at, spec.max_search_rv, spec.root_tolerance, spec.max_root_iterations);
        snap.break_even_search = root.search;
        if (root.search == BreakEvenSearch::Found) {
            snap.break_even_rv = root.rv;
        }
    }

    snap.residual_delta_stress_loss =
        ResidualDeltaStress(snap.initial_residual_delta, spec.futures.multiplier, spec.forward, spec.stress_move_fraction)
            .residual_delta_stress_loss;

    violate(snap.entry_cash > limits.option_premium_budget + kTol * std::max(1.0, limits.option_premium_budget),
            PortfolioViolation::Budget);
    violate(std::abs(snap.initial_residual_delta) > limits.max_initial_residual_delta + kTol,
            PortfolioViolation::ResidualDelta);
    violate(Finite(limits.max_residual_delta_stress_loss) &&
                snap.residual_delta_stress_loss > limits.max_residual_delta_stress_loss + kTol,
            PortfolioViolation::DeltaStress);
    violate(std::abs(snap.target_futures_position) > limits.max_hedge_quantity + kTol,
            PortfolioViolation::HedgeQuantity);
    violate(limits.max_portfolio_vega && totals.vega > *limits.max_portfolio_vega, PortfolioViolation::Vega);
    violate(limits.max_abs_portfolio_vanna && std::abs(totals.vanna) > *limits.max_abs_portfolio_vanna,
            PortfolioViolation::Vanna);
    violate(limits.max_portfolio_volga && totals.volga > *limits.max_portfolio_volga, PortfolioViolation::Volga);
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
        violate(limits.max_abs_skew_vega && std::abs(skew) > *limits.max_abs_skew_vega, PortfolioViolation::SkewVega);
        violate(limits.max_abs_curvature_vega && std::abs(curvature) > *limits.max_abs_curvature_vega,
                PortfolioViolation::CurvatureVega);
    }
    for (std::size_t i = 0; i < legs.size() && i < quantities.size(); ++i) {
        const double quantity = quantities[i];
        violate(quantity < -kTol || (quantity > kTol && !OnStep(quantity, legs[i].quantity_step)),
                PortfolioViolation::Step);
        violate(quantity > limits.max_quantity_per_instrument + kTol, PortfolioViolation::Quantity);
        violate(legs[i].ask_quantity && Finite(*legs[i].ask_quantity) && quantity > *legs[i].ask_quantity + kTol,
                PortfolioViolation::Liquidity);
    }
    violate(totals.option_quantity > limits.max_portfolio_option_quantity + kTol, PortfolioViolation::Quantity);
    violate(totals.instrument_count > limits.max_portfolio_instruments, PortfolioViolation::InstrumentCount);
    snap.priced = true;
    snap.feasible = snap.violation_count == 0;
    snap.economics_ok = EconomicsOk(snap, limits);
    snap.objective = ObjectiveOf(snap, PortfolioObjective::ConservativeNet);
    return PortfolioStatus::Valid;
}

}  // namespace

PortfolioSnapshot PriceFromTotals(const PortfolioTotals& totals, std::span<const PortfolioLeg> legs,
                                  std::span<const double> quantities, const PortfolioSpec& spec,
                                  const PortfolioLimits& limits, bool with_break_even) {
    PortfolioSnapshot snap;
    snap.totals = totals;
    snap.status = PriceInto(snap, totals, legs, quantities, spec, limits, with_break_even);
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

// Best usable portfolio seen by a grid search.
struct Incumbent {
    std::vector<double> quantities;
    double objective = -Inf();
    bool found = false;
};

// Prices one grid point and keeps it when it beats the incumbent. False once
// the evaluation budget is spent; the point is not priced then.
[[nodiscard]] bool Visit(std::span<const PortfolioLeg> legs, std::span<const double> quantities,
                         const PortfolioSpec& spec, const PortfolioLimits& limits, const OptimizerConfig& config,
                         SearchOutcome& stats, Incumbent& best) {
    if (stats.evaluations >= config.max_evaluations) {
        stats.stop = StopReason::EvaluationLimit;
        return false;
    }
    const PortfolioSnapshot snap = PricePortfolio(legs, quantities, spec, limits, false);
    ++stats.evaluations;
    if (Usable(snap)) {
        const double objective = ObjectiveOf(snap, config.objective);
        if (!best.found || objective > best.objective) {
            best.objective = objective;
            best.found = true;
            best.quantities.assign(quantities.begin(), quantities.end());
        }
    }
    return true;
}

// Writes the incumbent, or the empty portfolio, back to quantities.
[[nodiscard]] SearchOutcome FinishGrid(SearchOutcome stats, const Incumbent& best, std::span<double> quantities) {
    std::copy(best.quantities.begin(), best.quantities.end(), quantities.begin());
    if (best.found) {
        stats.objective = best.objective;
        stats.found = true;
    }
    stats.completed_grid = stats.stop != StopReason::EvaluationLimit;
    return stats;
}

// True when trial is usable and beats best by more than the tolerance. best is raised to it.
[[nodiscard]] bool Improves(const PortfolioSnapshot& trial, const OptimizerConfig& config, double& best) noexcept {
    if (!Usable(trial) || !(ObjectiveOf(trial, config.objective) > best + config.improvement_tolerance)) {
        return false;
    }
    best = ObjectiveOf(trial, config.objective);
    return true;
}

[[nodiscard]] SearchOutcome FinishClimb(SearchOutcome stats, const PortfolioSnapshot& current,
                                        const OptimizerConfig& config) {
    if (stats.iterations >= config.max_iterations && stats.stop == StopReason::Completed) {
        stats.stop = StopReason::IterationLimit;
    }
    stats.found = Usable(current);
    stats.objective = current.empty ? 0.0 : ObjectiveOf(current, config.objective);
    return stats;
}

[[nodiscard]] SearchOutcome InvalidSearch(SearchOutcome stats = {}) noexcept {
    stats.stop = StopReason::InvalidInput;
    return stats;
}

}  // namespace

SearchOutcome SearchSingle(std::span<const PortfolioLeg> legs, const PortfolioSpec& spec, const PortfolioLimits& limits,
                           const OptimizerConfig& config, std::span<double> quantities) {
    if (quantities.size() != legs.size()) {
        return InvalidSearch();
    }
    SearchOutcome stats;
    Incumbent best{std::vector<double>(quantities.size(), 0.0)};
    std::ranges::fill(quantities, 0.0);
    bool open = true;
    for (std::size_t i = 0; i < legs.size() && open; ++i) {
        const int steps = MaxSteps(legs[i], limits, config.unguided_quantity_cap);
        for (int k = 1; k <= steps && open; ++k) {
            quantities[i] = static_cast<double>(k) * legs[i].quantity_step;
            open = Visit(legs, quantities, spec, limits, config, stats, best);
            quantities[i] = 0.0;
        }
    }
    return FinishGrid(stats, best, quantities);
}

SearchOutcome SearchPairs(std::span<const PortfolioLeg> legs, const PortfolioSpec& spec, const PortfolioLimits& limits,
                          const OptimizerConfig& config, std::span<double> quantities) {
    if (quantities.size() != legs.size()) {
        return InvalidSearch();
    }
    SearchOutcome stats;
    Incumbent best{std::vector<double>(quantities.size(), 0.0)};
    std::ranges::fill(quantities, 0.0);
    bool open = true;
    for (std::size_t i = 0; i < legs.size() && open; ++i) {
        const int steps_i = MaxSteps(legs[i], limits, config.unguided_quantity_cap);
        for (std::size_t j = i + 1; j < legs.size() && open; ++j) {
            const int steps_j = MaxSteps(legs[j], limits, config.unguided_quantity_cap);
            for (int ki = 0; ki <= steps_i && open; ++ki) {
                for (int kj = ki == 0 ? 1 : 0; kj <= steps_j && open; ++kj) {
                    quantities[i] = static_cast<double>(ki) * legs[i].quantity_step;
                    quantities[j] = static_cast<double>(kj) * legs[j].quantity_step;
                    open = Visit(legs, quantities, spec, limits, config, stats, best);
                }
            }
            quantities[i] = 0.0;
            quantities[j] = 0.0;
        }
    }
    return FinishGrid(stats, best, quantities);
}

SearchOutcome SearchGreedy(std::span<const PortfolioLeg> legs, const PortfolioSpec& spec, const PortfolioLimits& limits,
                           const OptimizerConfig& config, std::span<double> quantities) {
    if (quantities.size() != legs.size()) {
        return InvalidSearch();
    }
    SearchOutcome stats;
    PortfolioTotals totals = SumTotals(legs, quantities);
    auto price = [&](const PortfolioTotals& book) {
        return PriceFromTotals(book, legs, quantities, spec, limits, false);
    };
    PortfolioSnapshot current = price(totals);
    ++stats.evaluations;
    if (!current.priced || !(current.feasible || current.empty)) {
        return InvalidSearch(stats);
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
            const double previous = quantities[i];
            const double next = previous + legs[i].quantity_step;
            if (next > limits.max_quantity_per_instrument) {
                continue;
            }
            ApplyQuantityChange(totals, legs[i], previous, next);
            quantities[i] = next;
            const PortfolioSnapshot trial = price(totals);
            ++stats.evaluations;
            ++checks;
            const bool drifted = (checks % 32) == 0 && !TotalsClose(SumTotals(legs, quantities), totals, 1e-6);
            if (!drifted && Improves(trial, config, best_obj)) {
                best_leg = static_cast<int>(i);
                best_totals = totals;
                best_quantity = next;
            }
            ApplyQuantityChange(totals, legs[i], next, previous);
            quantities[i] = previous;
            if (drifted) {
                return InvalidSearch(stats);
            }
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
    return FinishClimb(stats, current, config);
}

SearchOutcome SearchLocal(std::span<const PortfolioLeg> legs, const PortfolioSpec& spec, const PortfolioLimits& limits,
                          const OptimizerConfig& config, std::span<double> quantities) {
    if (quantities.size() != legs.size()) {
        return InvalidSearch();
    }
    SearchOutcome stats;
    PortfolioSnapshot current = PricePortfolio(legs, quantities, spec, limits, false);
    ++stats.evaluations;
    if (!current.priced || !(current.feasible || current.empty)) {
        return InvalidSearch(stats);
    }
    while (stats.iterations < config.max_iterations && stats.evaluations < config.max_evaluations) {
        double best_obj = ObjectiveOf(current, config.objective);
        int best_index = -1;
        double best_quantity = 0.0;
        int second_index = -1;
        double second_delta = 0.0;
        // Prices the edited book and reports whether it is the best move so far.
        const auto improves = [&] {
            const PortfolioSnapshot trial = PricePortfolio(legs, quantities, spec, limits, false);
            ++stats.evaluations;
            return Improves(trial, config, best_obj);
        };
        for (std::size_t i = 0; i < legs.size(); ++i) {
            const double previous = quantities[i];
            for (const double next : {previous + legs[i].quantity_step, previous - legs[i].quantity_step, 0.0}) {
                if (next < -kTol || stats.evaluations >= config.max_evaluations || std::abs(next - previous) <= kTol) {
                    continue;
                }
                quantities[i] = std::max(0.0, next);
                const bool better = improves();
                quantities[i] = previous;
                if (better) {
                    best_index = static_cast<int>(i);
                    best_quantity = std::max(0.0, next);
                    second_index = -1;
                }
            }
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
                const bool better = improves();
                quantities[i] = prev_i;
                quantities[j] = prev_j;
                if (better) {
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
    return FinishClimb(stats, current, config);
}

SearchOutcome SearchExhaustive(std::span<const PortfolioLeg> legs, const PortfolioSpec& spec,
                               const PortfolioLimits& limits, const OptimizerConfig& config,
                               std::span<double> quantities) {
    if (quantities.size() != legs.size()) {
        return InvalidSearch();
    }
    SearchOutcome stats;
    std::vector<int> steps(legs.size(), 0);
    std::vector<int> max_steps(legs.size(), 0);
    Incumbent best{std::vector<double>(quantities.size(), 0.0)};
    for (std::size_t i = 0; i < legs.size(); ++i) {
        max_steps[i] = MaxSteps(legs[i], limits, config.unguided_quantity_cap);
    }
    bool more = true;
    while (more) {
        if (stats.evaluations >= config.max_evaluations) {
            stats.stop = StopReason::EvaluationLimit;
            break;
        }
        for (std::size_t i = 0; i < legs.size(); ++i) {
            quantities[i] = static_cast<double>(steps[i]) * legs[i].quantity_step;
        }
        if (std::any_of(quantities.begin(), quantities.end(), [](double q) { return q > 0.0; })) {
            (void)Visit(legs, quantities, spec, limits, config, stats, best);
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
    return FinishGrid(stats, best, quantities);
}

std::vector<int> SelectPool(std::span<const PortfolioLeg> legs, PoolMode mode, int k,
                            bool include_negative_individuals) {
    std::vector<int> ids;
    ids.reserve(legs.size());
    for (std::size_t i = 0; i < legs.size(); ++i) {
        if (legs[i].hard_valid && (include_negative_individuals || legs[i].economic_pass) &&
            (mode != PoolMode::Pareto || legs[i].on_pareto)) {
            ids.push_back(static_cast<int>(i));
        }
    }
    if (mode == PoolMode::AllHardValid || mode == PoolMode::Pareto || k <= 0) {
        return ids;
    }
    // The best k of pool by strike score or by conservative PnL. Ties go to the lower instrument id.
    const auto top = [&](std::vector<int> pool, bool by_score) {
        const auto leg = [&](int id) -> const PortfolioLeg& { return legs[static_cast<std::size_t>(id)]; };
        std::sort(pool.begin(), pool.end(), [&](int left, int right) {
            const double lv = by_score ? leg(left).strike_score : leg(left).conservative_pnl;
            const double rv = by_score ? leg(right).strike_score : leg(right).conservative_pnl;
            return lv != rv ? lv > rv : leg(left).instrument_id < leg(right).instrument_id;
        });
        if (static_cast<int>(pool.size()) > k) {
            pool.resize(static_cast<std::size_t>(k));
        }
        return pool;
    };
    if (mode == PoolMode::TopStrikeScore || mode == PoolMode::TopConservativePnL) {
        return top(std::move(ids), mode == PoolMode::TopStrikeScore);
    }
    std::vector<int> united = top(ids, true);
    for (const int id : top(std::move(ids), false)) {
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
    const auto invalid = [&out](PortfolioStatus status) {
        out.is_valid = false;
        out.status = status;
        out.termination_reason = StopReason::InvalidInput;
    };
    if (!spec.forecast_valid || !NonNeg(spec.forecast_rv) || !SpecReady(spec)) {
        return invalid(spec.forecast_valid ? PortfolioStatus::InvalidInput : PortfolioStatus::InvalidForecast);
    }
    for (const PortfolioLeg& leg : legs) {
        if (leg.hard_valid && !Finite(leg.delta, leg.gamma, leg.ask)) {
            return invalid(PortfolioStatus::NumericalError);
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
        take(SearchSingle(book, spec, limits, config, q), q, OptimizerKind::Single, out.best_single_instrument_pnl);
    }
    if (config.run_pairs) {
        std::vector<double> q(book.size(), 0.0);
        const SearchOutcome pairs = SearchPairs(book, spec, limits, config, q);
        if (pairs.found) {
            pair_quantities = q;
        }
        take(pairs, q, OptimizerKind::Pair, out.best_pair_pnl);
    }
    if (config.run_greedy) {
        std::vector<double> q(book.size(), 0.0);
        take(SearchGreedy(book, spec, limits, config, q), q, OptimizerKind::Greedy, out.greedy_pnl);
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
                if (Usable(snap) && ObjectiveOf(snap, config.objective) > local_best) {
                    local_best = ObjectiveOf(snap, config.objective);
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
        const auto climb = [&](std::vector<double> q) {
            const SearchOutcome outcome = SearchGreedy(book, spec, limits, config, q);
            take(outcome, q, OptimizerKind::MultiStart, out.greedy_pnl);
        };
        climb(std::vector<double>(book.size(), 0.0));
        for (const Seed& seed : seeds) {
            climb(seed.quantities);
        }
        if (!pair_quantities.empty()) {
            climb(pair_quantities);
        }
    }
    if (config.run_local) {
        std::vector<double> q = best;
        const double before = best_obj;
        SearchOutcome local = SearchLocal(book, spec, limits, config, q);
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
    out.optimization_duration = std::chrono::duration<double>(std::chrono::steady_clock::now() - started).count();
}

ReoptimizeDecision ShouldReoptimize(const MarketStamp& previous, const MarketStamp& now, const ReoptimizeConfig& config) {
    const auto moved = [](double before, double after, double fraction) {
        return fraction > 0.0 && Finite(before, after) &&
               std::abs(after - before) / std::max(1e-12, std::abs(before)) >= fraction;
    };
    using enum ReoptimizeCause;
    if (!now.has_previous || !previous.has_previous) {
        return {true, First};
    }
    if (config.on_parameter_change && now.parameter_epoch != previous.parameter_epoch) {
        return {true, Parameters};
    }
    if (config.min_interval > 0.0 && now.time - previous.time >= config.min_interval) {
        return {true, Interval};
    }
    if (moved(previous.forward, now.forward, config.price_fraction)) {
        return {true, Price};
    }
    if (moved(previous.forecast_rv, now.forecast_rv, config.rv_fraction)) {
        return {true, Forecast};
    }
    if (moved(previous.spread, now.spread, config.spread_fraction)) {
        return {true, Spread};
    }
    if (moved(previous.liquidity, now.liquidity, config.liquidity_fraction)) {
        return {true, Liquidity};
    }
    if (config.on_leader_change && now.leader_id != previous.leader_id) {
        return {true, Ranking};
    }
    return {};
}

bool ResultIsCurrent(const PortfolioOptimizationResult& result, int snapshot_version) noexcept {
    return result.snapshot_version == snapshot_version && result.is_valid;
}

}  // namespace te
