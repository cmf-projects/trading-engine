#include "strategy/gamma_scalping/discrete_hedge.hpp"

#include <algorithm>
#include <cmath>
#include <numbers>

namespace te {
namespace {

constexpr double kGridTol = 1e-8;

[[nodiscard]] bool Finite(double value) noexcept { return std::isfinite(value); }

[[nodiscard]] double ScaleTol(double value) noexcept { return kGridTol * std::max(1.0, std::abs(value)); }

[[nodiscard]] bool NearInt(double ticks) noexcept {
    const double nearest = std::round(ticks);
    return std::abs(ticks - nearest) <= ScaleTol(ticks);
}

void AddScaled(PositionExposure& total, const OptionExposure& leg, double scale) noexcept {
    total.delta += scale * leg.delta;
    total.gamma += scale * leg.gamma;
    total.theta += scale * leg.theta;
    total.vega += scale * leg.vega;
    if (!leg.effective_ok) {
        total.effective_ok = false;
        return;
    }
    if (!Finite(leg.delta_effective) || !Finite(leg.gamma_effective)) {
        total.effective_ok = false;
        return;
    }
    total.delta_effective += scale * leg.delta_effective;
    total.gamma_effective += scale * leg.gamma_effective;
}

[[nodiscard]] DiscreteHedgeStatus FromDynamic(DynamicHedgeStatus status) noexcept {
    switch (status) {
        case DynamicHedgeStatus::Valid:
            return DiscreteHedgeStatus::Valid;
        case DynamicHedgeStatus::InvalidSmile:
            return DiscreteHedgeStatus::InvalidSmile;
        case DynamicHedgeStatus::StaleMarketData:
            return DiscreteHedgeStatus::StaleMarketData;
        case DynamicHedgeStatus::NumericalError:
            return DiscreteHedgeStatus::NumericalError;
        case DynamicHedgeStatus::InvalidInput:
            return DiscreteHedgeStatus::InvalidInput;
    }
    return DiscreteHedgeStatus::InvalidInput;
}

}  // namespace

bool AddExposure(PositionExposure& total, const OptionExposure& leg) {
    if (!Finite(leg.quantity) || !Finite(leg.multiplier) || !(leg.multiplier > 0.0) || !Finite(leg.delta) ||
        !Finite(leg.gamma) || !Finite(leg.theta) || !Finite(leg.vega)) {
        return false;
    }
    const double scale = leg.quantity * leg.multiplier;
    if (!Finite(scale)) {
        return false;
    }
    AddScaled(total, leg, scale);
    return true;
}

PositionExposure ExposureOf(const OptionExposure& leg) {
    PositionExposure total;
    if (!AddExposure(total, leg)) {
        total = {};
        total.effective_ok = false;
    }
    return total;
}

std::optional<FuturesExposure> ToFutures(const PositionExposure& position, double futures_multiplier) {
    if (!Finite(futures_multiplier) || !(futures_multiplier > 0.0) || !Finite(position.delta) ||
        !Finite(position.gamma)) {
        return std::nullopt;
    }
    FuturesExposure out;
    out.delta = position.delta / futures_multiplier;
    out.gamma = position.gamma / futures_multiplier;
    out.effective_ok = position.effective_ok;
    if (position.effective_ok) {
        if (!Finite(position.delta_effective) || !Finite(position.gamma_effective)) {
            return std::nullopt;
        }
        out.delta_effective = position.delta_effective / futures_multiplier;
        out.gamma_effective = position.gamma_effective / futures_multiplier;
    }
    if (!Finite(out.delta) || !Finite(out.gamma)) {
        return std::nullopt;
    }
    return out;
}

std::optional<LotRules> MakeLotRules(double step, double min_order) {
    if (!Finite(step) || !(step > 0.0) || !Finite(min_order) || !(min_order > 0.0)) {
        return std::nullopt;
    }
    const double ticks = min_order / step;
    if (!Finite(ticks) || !NearInt(ticks)) {
        return std::nullopt;
    }
    const auto min_ticks = static_cast<std::int64_t>(std::llround(ticks));
    if (min_ticks < 1) {
        return std::nullopt;
    }
    LotRules rules;
    rules.step = step;
    rules.min_ticks = min_ticks;
    rules.min_order = static_cast<double>(min_ticks) * step;
    return rules;
}

std::optional<FuturesTradeCost> MakeFuturesTradeCost(const FuturesBook& book) {
    if (!Finite(book.bid) || !(book.bid > 0.0) || !Finite(book.ask) || !(book.ask >= book.bid) ||
        !Finite(book.multiplier) || !(book.multiplier > 0.0) || !Finite(book.fee_per_contract) ||
        book.fee_per_contract < 0.0 || !Finite(book.slippage) || book.slippage < 0.0) {
        return std::nullopt;
    }
    const double spread = book.ask - book.bid;
    const double per_contract = (spread * 0.5 + book.slippage) * book.multiplier + book.fee_per_contract;
    const double unit = per_contract / book.multiplier;
    if (!Finite(spread) || !Finite(per_contract) || !Finite(unit) || per_contract < 0.0 || unit < 0.0) {
        return std::nullopt;
    }
    return FuturesTradeCost{spread, per_contract, unit};
}

std::optional<double> ExecutionPrice(bool buy, double bid, double ask, double slippage) {
    if (!Finite(bid) || !(bid > 0.0) || !Finite(ask) || !(ask >= bid) || !Finite(slippage) || slippage < 0.0) {
        return std::nullopt;
    }
    const double price = buy ? ask + slippage : bid - slippage;
    if (!Finite(price)) {
        return std::nullopt;
    }
    return price;
}

HedgeClip RoundFuturesHedge(double net_delta, const LotRules& rules) {
    HedgeClip clip;
    clip.residual = net_delta;
    if (!Finite(net_delta) || !(rules.step > 0.0) || rules.min_ticks < 1) {
        return clip;
    }
    if (!(std::abs(net_delta) > ScaleTol(rules.step))) {
        clip.residual = 0.0;
        return clip;
    }
    const double direction = net_delta > 0.0 ? -1.0 : 1.0;
    const double units = std::abs(net_delta) / rules.step;
    if (!Finite(units) || units > 1e15) {
        return clip;
    }
    std::int64_t below = 0;
    std::int64_t above = 0;
    if (NearInt(units)) {
        below = static_cast<std::int64_t>(std::llround(units));
        above = below;
    } else {
        below = static_cast<std::int64_t>(std::floor(units));
        above = below + 1;
    }

    struct Best {
        std::int64_t ticks = 0;
        double abs_residual = 0;
        bool set = false;
    } best;
    const double tie = ScaleTol(net_delta);
    auto consider = [&](std::int64_t ticks) {
        if (ticks < 0 || (ticks > 0 && ticks < rules.min_ticks)) {
            return;
        }
        const double trade_abs = static_cast<double>(ticks) * rules.step;
        const double residual = net_delta + direction * trade_abs;
        if (!Finite(residual)) {
            return;
        }
        const double abs_residual = std::abs(residual);
        if (!best.set || abs_residual < best.abs_residual - tie ||
            (abs_residual <= best.abs_residual + tie && ticks < best.ticks)) {
            best.ticks = ticks;
            best.abs_residual = abs_residual;
            best.set = true;
        }
    };
    consider(0);
    consider(below);
    consider(above);
    consider(rules.min_ticks);
    clip.trade = direction * static_cast<double>(best.ticks) * rules.step;
    clip.residual = net_delta + clip.trade;
    return clip;
}

void FillDiscreteHedge(DeltaHedgeModel model, const PositionExposure& position, double futures_position,
                       const FuturesBook& book, const FuturesTradeCost& cost, const HedgeMultiplier& multiplier,
                       const DeltaThresholdBand& band, const LotRules& rules, DiscreteHedge& out) {
    out = {};
    out.hedge_cost_per_contract = cost.cost_per_contract;
    out.hedge_unit_cost = cost.unit_cost;
    out.position_delta = position.delta;
    out.position_gamma = position.gamma;
    out.position_theta = position.theta;
    out.position_vega = position.vega;
    const bool sticky = model == DeltaHedgeModel::StickyMoneyness;
    if (sticky && !position.effective_ok) {
        out.status = DiscreteHedgeStatus::InvalidSmile;
        return;
    }
    const std::optional<FuturesExposure> futures = ToFutures(position, book.multiplier);
    if (!futures || !Finite(futures_position) || !Finite(book.forward) || !(book.forward > 0.0)) {
        out.status = DiscreteHedgeStatus::InvalidInput;
        return;
    }
    const double delta = sticky ? futures->delta_effective : futures->delta;
    const double gamma = sticky ? futures->gamma_effective : futures->gamma;
    if (!Finite(delta) || !Finite(gamma)) {
        out.status = DiscreteHedgeStatus::InvalidInput;
        return;
    }

    DynamicHedgeView view;
    view.model = model;
    view.forward = book.forward;
    view.gamma = gamma;
    view.delta = delta;
    view.hedge_position = futures_position;
    view.hedge_unit_cost = cost.unit_cost;
    view.quotes_fresh = book.quotes_fresh;
    view.model_ok = !sticky || position.effective_ok;
    DynamicHedge threshold;
    FillDynamicHedge(view, band, multiplier, threshold);
    out.status = FromDynamic(threshold.status);
    if (out.status == DiscreteHedgeStatus::InvalidInput || out.status == DiscreteHedgeStatus::InvalidSmile ||
        out.status == DiscreteHedgeStatus::NumericalError) {
        return;
    }

    out.delta_in_futures = delta;
    out.gamma_in_futures = gamma;
    out.critical_delta_threshold = threshold.critical_delta_threshold;
    out.dynamic_delta_threshold = threshold.dynamic_delta_threshold;
    out.rounding_delta_floor = rules.min_order * 0.5;
    out.executable_delta_threshold = std::max(out.dynamic_delta_threshold, out.rounding_delta_floor);
    out.is_risk_limit_incompatible_with_lot_size =
        out.executable_delta_threshold > band.max_delta_threshold + ScaleTol(band.max_delta_threshold);

    const double net = delta + futures_position;
    out.net_delta_in_futures = net;
    out.ideal_hedge_trade = -net;
    out.is_risk_limit_exceeded = std::abs(net) > band.max_delta_threshold + ScaleTol(band.max_delta_threshold);
    out.estimated_ideal_hedge_cost = std::abs(out.ideal_hedge_trade) * cost.cost_per_contract;

    const HedgeClip clip = RoundFuturesHedge(net, rules);
    const bool reduces = clip.trade != 0.0 && std::abs(clip.residual) < std::abs(net) - ScaleTol(net);
    const bool theoretical = threshold.should_hedge;
    if (book.quotes_fresh && theoretical && reduces) {
        out.executable_hedge_trade = clip.trade;
        out.should_hedge_theoretical = true;
        out.should_hedge_executable = true;
    } else if (book.quotes_fresh && theoretical) {
        out.should_hedge_theoretical = true;
        out.is_hedge_blocked_by_lot_size = clip.trade == 0.0 || !reduces;
    }
    out.futures_position_after_hedge = futures_position + out.executable_hedge_trade;
    out.residual_delta_after_hedge = delta + out.futures_position_after_hedge;
    out.residual_delta_monetary = out.residual_delta_after_hedge * book.multiplier;
    out.residual_delta_reduction = std::abs(net) - std::abs(out.residual_delta_after_hedge);
    if (std::abs(net) > ScaleTol(rules.step)) {
        out.hedge_efficiency = 1.0 - std::abs(out.residual_delta_after_hedge) / std::abs(net);
    }
    out.estimated_executable_hedge_cost = std::abs(out.executable_hedge_trade) * cost.cost_per_contract;
    if (!Finite(out.residual_delta_monetary) || !Finite(out.estimated_ideal_hedge_cost) ||
        !Finite(out.estimated_executable_hedge_cost)) {
        out.status = DiscreteHedgeStatus::NumericalError;
        out.should_hedge_executable = false;
        out.executable_hedge_trade = 0.0;
    }
}

InitialHedge PlanInitialHedge(double delta_in_futures, double futures_position, const LotRules& rules,
                              double cost_per_contract) {
    InitialHedge plan;
    if (!Finite(delta_in_futures) || !Finite(futures_position) || !Finite(cost_per_contract) ||
        cost_per_contract < 0.0 || !(rules.step > 0.0)) {
        plan.status = DiscreteHedgeStatus::InvalidInput;
        return plan;
    }
    const double net = delta_in_futures + futures_position;
    plan.ideal_trade = -net;
    const HedgeClip clip = RoundFuturesHedge(net, rules);
    plan.trade = clip.trade;
    plan.futures_position = futures_position + clip.trade;
    plan.residual_delta = delta_in_futures + plan.futures_position;
    plan.cost = std::abs(plan.trade) * cost_per_contract;
    if (!Finite(plan.residual_delta) || !Finite(plan.cost)) {
        plan.status = DiscreteHedgeStatus::NumericalError;
        return plan;
    }
    plan.status = DiscreteHedgeStatus::Valid;
    return plan;
}

FinalHedge PlanFinalHedge(double futures_position, const LotRules& rules, double cost_per_contract,
                          bool allow_close_below_min) {
    FinalHedge plan;
    plan.futures_position_after = futures_position;
    if (!Finite(futures_position) || !Finite(cost_per_contract) || cost_per_contract < 0.0 || !(rules.step > 0.0)) {
        plan.status = DiscreteHedgeStatus::InvalidInput;
        return plan;
    }
    if (!(std::abs(futures_position) > ScaleTol(rules.step))) {
        plan.futures_position_after = 0.0;
        plan.closed = true;
        plan.status = DiscreteHedgeStatus::Valid;
        return plan;
    }
    const double ticks = futures_position / rules.step;
    if (!Finite(ticks) || !NearInt(ticks)) {
        plan.status = DiscreteHedgeStatus::CannotClose;
        return plan;
    }
    const auto signed_ticks = static_cast<std::int64_t>(std::llround(ticks));
    const auto abs_ticks = signed_ticks < 0 ? -signed_ticks : signed_ticks;
    if (abs_ticks < rules.min_ticks && !allow_close_below_min) {
        plan.status = DiscreteHedgeStatus::CannotClose;
        return plan;
    }
    plan.trade = -static_cast<double>(signed_ticks) * rules.step;
    plan.futures_position_after = 0.0;
    plan.cost = std::abs(plan.trade) * cost_per_contract;
    plan.closed = true;
    plan.status = DiscreteHedgeStatus::Valid;
    if (!Finite(plan.cost)) {
        plan = {};
        plan.futures_position_after = futures_position;
        plan.status = DiscreteHedgeStatus::NumericalError;
    }
    return plan;
}

BrownianFinal EstimateBrownianFinal(double delta_in_futures, double gamma_in_futures, double forward,
                                    double integrated_variance, double cost_per_contract) {
    BrownianFinal out;
    if (!Finite(delta_in_futures) || !Finite(gamma_in_futures) || !Finite(forward) || !(forward > 0.0) ||
        !Finite(integrated_variance) || integrated_variance < 0.0 || !Finite(cost_per_contract) ||
        cost_per_contract < 0.0) {
        return out;
    }
    out.price_move_std = forward * std::sqrt(integrated_variance);
    out.delta_move_std = std::abs(gamma_in_futures) * out.price_move_std;
    const double mu = delta_in_futures;
    const double width = out.delta_move_std;
    if (!(width > 0.0)) {
        out.expected_absolute_position = std::abs(mu);
    } else {
        const double z = std::abs(mu) / (std::sqrt(2.0) * width);
        const double gaussian = std::exp(-(mu * mu) / (2.0 * width * width));
        out.expected_absolute_position =
            width * std::sqrt(2.0 / std::numbers::pi) * gaussian + std::abs(mu) * std::erf(z);
    }
    out.estimated_cost = cost_per_contract * out.expected_absolute_position;
    out.ok = Finite(out.price_move_std) && Finite(out.delta_move_std) && Finite(out.expected_absolute_position) &&
             Finite(out.estimated_cost);
    if (!out.ok) {
        return {};
    }
    return out;
}

BoundaryBreakEven BreakEvenWithBoundaryCosts(double forward, double position_gamma, double position_theta,
                                             double gamma_in_futures, double hedge_unit_cost, double delta_threshold,
                                             double option_round_trip_monetary, double initial_hedge_cost,
                                             double initial_futures_position, double cost_per_contract,
                                             double holding_years) {
    BoundaryBreakEven out;
    out.final_cost_is_estimate = true;
    if (!Finite(forward) || !(forward > 0.0) || !Finite(position_gamma) || !Finite(position_theta) ||
        !Finite(gamma_in_futures) || !Finite(hedge_unit_cost) || hedge_unit_cost < 0.0 || !Finite(delta_threshold) ||
        !(delta_threshold > 0.0) || !Finite(option_round_trip_monetary) || option_round_trip_monetary < 0.0 ||
        !Finite(initial_hedge_cost) || initial_hedge_cost < 0.0 || !Finite(initial_futures_position) ||
        !Finite(cost_per_contract) || cost_per_contract < 0.0 || !Finite(holding_years) || !(holding_years > 0.0)) {
        out.status = DiscreteHedgeStatus::InvalidInput;
        return out;
    }
    out.estimated_final_hedge_cost = std::abs(initial_futures_position) * cost_per_contract;
    out.estimated_boundary_hedge_cost = initial_hedge_cost + out.estimated_final_hedge_cost;
    out.total_fixed_trading_cost = option_round_trip_monetary + out.estimated_boundary_hedge_cost;
    if (!(position_gamma > 0.0) || !(gamma_in_futures > 0.0)) {
        out.status = DiscreteHedgeStatus::Valid;
        return out;
    }
    const double retention = 1.0 - 2.0 * hedge_unit_cost * gamma_in_futures / delta_threshold;
    if (!Finite(retention)) {
        out.status = DiscreteHedgeStatus::NumericalError;
        return out;
    }
    out.gamma_retention_factor = retention;
    if (!(retention > 0.0)) {
        out.status = DiscreteHedgeStatus::Valid;
        return out;
    }
    const double inside = 2.0 * (std::abs(position_theta) + out.total_fixed_trading_cost / holding_years) /
                          (position_gamma * retention * forward * forward);
    if (!(inside > 0.0) || !Finite(inside)) {
        out.status = DiscreteHedgeStatus::NumericalError;
        return out;
    }
    const double rv = std::sqrt(inside);
    if (!Finite(rv) || !(rv > 0.0)) {
        out.status = DiscreteHedgeStatus::NumericalError;
        return out;
    }
    out.break_even_rv = rv;
    out.status = DiscreteHedgeStatus::Valid;
    return out;
}

}  // namespace te
