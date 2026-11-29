#include "strategy/gamma_scalping/expected_pnl.hpp"

#include <algorithm>
#include <cmath>

namespace te {
namespace {

constexpr double kScenarios[] = {0.50, 0.75, 0.90, 1.00, 1.10, 1.25, 1.50};

[[nodiscard]] bool Finite(double value) noexcept { return std::isfinite(value); }

[[nodiscard]] bool SameHorizon(double left, double right) noexcept {
    const double scale = std::max(1.0, std::max(std::abs(left), std::abs(right)));
    return Finite(left) && Finite(right) && std::abs(left - right) <= 1e-9 * scale;
}

void ClearMoney(ExpectedPnLResult& out) noexcept {
    out.expected_gamma_pnl = 0;
    out.expected_theta_pnl = 0;
    out.expected_gross_pnl = 0;
    out.option_round_trip_cost = 0;
    out.expected_dynamic_hedge_cost = 0;
    out.initial_hedge_cost = 0;
    out.estimated_final_hedge_cost = 0;
    out.expected_total_trading_cost = 0;
    out.expected_net_pnl = 0;
    out.expected_net_pnl_without_costs = 0;
    out.expected_net_pnl_with_option_costs = 0;
    out.expected_net_pnl_with_dynamic_hedge_costs = 0;
    out.expected_hedge_count = 0;
    out.expected_hedge_turnover = 0;
    out.break_even_rv.reset();
    out.variance_edge.reset();
    out.volatility_edge.reset();
    out.gamma_retention_factor.reset();
    out.expected_pnl_per_option.reset();
    out.expected_pnl_per_hour.reset();
    out.expected_pnl_per_day.reset();
    out.expected_return_on_premium.reset();
    out.trading_cost_ratio.reset();
    out.theta_cost_ratio.reset();
    out.net_gamma_income_ratio.reset();
    out.pnl_variance_sensitivity.reset();
    out.pnl_rv_sensitivity.reset();
    out.pnl_impact_of_one_vol_point.reset();
    out.is_valid = false;
    out.has_positive_expected_pnl = false;
    out.has_finite_break_even_rv = false;
}

void CopyIdentity(const ExpectedPnLInput& in, ExpectedPnLResult& out) noexcept {
    out.instrument_id = in.instrument_id;
    out.expiration = in.expiration;
    out.strike = in.strike;
    out.option_type = in.option_type;
    out.greeks_model = in.greeks_model;
    out.forecast_model = in.forecast_model;
    out.forecast_timestamp = in.forecast_timestamp;
    out.holding_period = in.holding_seconds;
    out.option_quantity = in.option_quantity;
    out.threshold_multiplier = in.threshold_multiplier;
    out.delta_threshold = in.delta_threshold;
    out.threshold_type = in.threshold_kind;
    out.is_discrete_hedge_approximation = in.threshold_kind == ThresholdKind::Executable;
    out.is_final_hedge_cost_estimated = true;
    out.is_forecast_valid = in.forecast_valid;
}

[[nodiscard]] PnLStatus CheckInput(const ExpectedPnLInput& in) noexcept {
    if (!in.quotes_fresh) {
        return PnLStatus::StaleMarketData;
    }
    if (!Finite(in.forward) || !(in.forward > 0.0) || !Finite(in.option_quantity) || !(in.option_quantity > 0.0) ||
        !Finite(in.holding_seconds) || !(in.holding_seconds > 0.0) || !Finite(in.position_gamma) ||
        !Finite(in.position_theta) || !Finite(in.gamma_in_futures) || !Finite(in.option_round_trip) ||
        in.option_round_trip < 0.0 || !Finite(in.hedge_cost_per_contract) || in.hedge_cost_per_contract < 0.0 ||
        !Finite(in.hedge_unit_cost) || in.hedge_unit_cost < 0.0 || !Finite(in.initial_hedge_cost) ||
        in.initial_hedge_cost < 0.0 || !Finite(in.estimated_final_hedge_cost) || in.estimated_final_hedge_cost < 0.0 ||
        !Finite(in.option_premium) || in.option_premium < 0.0 || !Finite(in.delta_threshold) ||
        !(in.delta_threshold > 0.0) || !Finite(in.threshold_multiplier) || !(in.threshold_multiplier > 0.0) ||
        !Finite(in.forecast_horizon_seconds)) {
        return PnLStatus::InvalidInput;
    }
    const double years = in.holding_seconds / kSecondsPerYear;
    if (!(years > 0.0) || !Finite(years)) {
        return PnLStatus::InvalidInput;
    }
    if (in.expiry_years > 0.0 && years > in.expiry_years) {
        return PnLStatus::InvalidInput;
    }
    if (!in.forecast_valid || !SameHorizon(in.holding_seconds, in.forecast_horizon_seconds) || !Finite(in.forecast_rv) ||
        in.forecast_rv < 0.0) {
        return PnLStatus::InvalidForecast;
    }
    if (in.forecast_has_integrated &&
        (!Finite(in.forecast_integrated_variance) || in.forecast_integrated_variance < 0.0)) {
        return PnLStatus::InvalidForecast;
    }
    return PnLStatus::Valid;
}

void WriteRatios(const PnLFactors& factors, double forecast_rv, ExpectedPnLResult& out) noexcept {
    if (!(factors.holding_hours > 0.0) || !(factors.holding_days > 0.0)) {
        return;
    }
    out.expected_pnl_per_hour = out.expected_net_pnl / factors.holding_hours;
    out.expected_pnl_per_day = out.expected_net_pnl / factors.holding_days;
    if (factors.option_quantity > 0.0) {
        out.expected_pnl_per_option = out.expected_net_pnl / factors.option_quantity;
    }
    if (factors.option_premium > 0.0) {
        out.expected_return_on_premium = out.expected_net_pnl / factors.option_premium;
    }
    const double net_of_hedge = factors.gamma_net;
    if (Finite(net_of_hedge)) {
        out.pnl_variance_sensitivity = 0.5 * net_of_hedge * factors.forward_sq * factors.holding_years;
        if (Finite(forecast_rv) && forecast_rv >= 0.0) {
            out.pnl_rv_sensitivity = net_of_hedge * factors.forward_sq * factors.holding_years * forecast_rv;
            const double bumped = forecast_rv + 0.01;
            const double base_iv = forecast_rv * forecast_rv * factors.holding_years;
            const double bumped_iv = bumped * bumped * factors.holding_years;
            out.pnl_impact_of_one_vol_point =
                factors.variance_coefficient * bumped_iv - factors.variance_coefficient * base_iv;
        }
    }
    if (!(out.expected_gamma_pnl > 0.0) && !(out.expected_gamma_pnl < 0.0)) {
        return;
    }
    out.trading_cost_ratio = out.expected_total_trading_cost / out.expected_gamma_pnl;
    out.theta_cost_ratio = -out.expected_theta_pnl / out.expected_gamma_pnl;
    out.net_gamma_income_ratio = out.expected_net_pnl / out.expected_gamma_pnl;
}

}  // namespace

std::optional<OptionRoundTrip> MakeOptionRoundTrip(double quantity, double multiplier, double bid, double ask,
                                                   double fees) {
    if (!Finite(quantity) || !(quantity > 0.0) || !Finite(multiplier) || !(multiplier > 0.0) || !Finite(bid) ||
        !(bid > 0.0) || !Finite(ask) || !(ask >= bid) || !Finite(fees) || fees < 0.0) {
        return std::nullopt;
    }
    const double mid = 0.5 * (bid + ask);
    const double scale = quantity * multiplier;
    OptionRoundTrip cost;
    cost.entry = scale * (ask - mid);
    cost.exit_estimate = scale * (mid - bid);
    cost.fees = fees;
    cost.round_trip = cost.entry + cost.exit_estimate + fees;
    if (!Finite(cost.round_trip) || cost.round_trip < 0.0) {
        return std::nullopt;
    }
    return cost;
}

std::span<const double> DefaultPnLScenarioMultipliers() { return kScenarios; }

PnLFactors PrepareExpectedPnL(const ExpectedPnLInput& in, PnLStatus& status) {
    PnLFactors factors;
    status = CheckInput(in);
    if (status != PnLStatus::Valid) {
        return factors;
    }
    factors.holding_years = in.holding_seconds / kSecondsPerYear;
    factors.holding_hours = in.holding_seconds / 3600.0;
    factors.holding_days = in.holding_seconds / 86400.0;
    factors.forward_sq = in.forward * in.forward;
    factors.threshold = in.delta_threshold;
    factors.hedge_unit_cost = in.hedge_unit_cost;
    factors.position_gamma = in.position_gamma;
    factors.gamma_in_futures = in.gamma_in_futures;
    factors.option_quantity = in.option_quantity;
    factors.option_premium = in.option_premium;
    factors.option_round_trip = in.option_round_trip;
    factors.initial_hedge_cost = in.initial_hedge_cost;
    factors.estimated_final_hedge_cost = in.estimated_final_hedge_cost;
    factors.boundary = in.initial_hedge_cost + in.estimated_final_hedge_cost;
    factors.theta_pnl = in.position_theta * factors.holding_years;
    factors.fixed = factors.theta_pnl - factors.option_round_trip - factors.boundary;
    factors.gamma_coefficient = 0.5 * in.position_gamma * factors.forward_sq;
    factors.gamma_futures_sq_forward_sq = in.gamma_in_futures * in.gamma_in_futures * factors.forward_sq;
    factors.hedge_coefficient =
        in.hedge_cost_per_contract * factors.gamma_futures_sq_forward_sq / in.delta_threshold;
    factors.variance_coefficient = factors.gamma_coefficient - factors.hedge_coefficient;
    factors.gamma_retention = 1.0 - 2.0 * in.hedge_unit_cost * in.gamma_in_futures / in.delta_threshold;
    factors.gamma_net = in.position_gamma * factors.gamma_retention;
    if (!Finite(factors.variance_coefficient) || !Finite(factors.fixed) || !Finite(factors.gamma_retention) ||
        !Finite(factors.hedge_coefficient)) {
        status = PnLStatus::NumericalError;
        return factors;
    }
    factors.ready = true;
    return factors;
}

void EvaluateExpectedPnL(const PnLFactors& factors, double integrated_variance, double forecast_rv,
                         ExpectedPnLResult& out) {
    if (!factors.ready || !Finite(integrated_variance) || integrated_variance < 0.0 || !Finite(forecast_rv) ||
        forecast_rv < 0.0) {
        out.status = !factors.ready ? out.status : PnLStatus::NumericalError;
        out.is_valid = false;
        return;
    }
    const double gamma = factors.gamma_coefficient * integrated_variance;
    const double hedge = factors.hedge_coefficient * integrated_variance;
    const double count =
        factors.threshold > 0.0 ? factors.gamma_futures_sq_forward_sq * integrated_variance /
                                      (factors.threshold * factors.threshold)
                                : 0.0;
    if (!Finite(gamma) || !Finite(hedge) || !Finite(count)) {
        out.status = PnLStatus::NumericalError;
        out.is_valid = false;
        return;
    }
    out.forecast_rv = forecast_rv;
    out.forecast_integrated_variance = integrated_variance;
    out.forecast_annualized_variance =
        factors.holding_years > 0.0 ? integrated_variance / factors.holding_years : 0.0;
    out.expected_gamma_pnl = gamma;
    out.expected_theta_pnl = factors.theta_pnl;
    out.expected_gross_pnl = gamma + factors.theta_pnl;
    out.option_round_trip_cost = factors.option_round_trip;
    out.expected_dynamic_hedge_cost = hedge;
    out.initial_hedge_cost = factors.initial_hedge_cost;
    out.estimated_final_hedge_cost = factors.estimated_final_hedge_cost;
    out.expected_total_trading_cost = factors.option_round_trip + hedge + factors.boundary;
    out.expected_net_pnl_without_costs = out.expected_gross_pnl;
    out.expected_net_pnl_with_option_costs = out.expected_gross_pnl - factors.option_round_trip;
    out.expected_net_pnl_with_dynamic_hedge_costs = out.expected_net_pnl_with_option_costs - hedge;
    out.expected_net_pnl = factors.variance_coefficient * integrated_variance + factors.fixed;
    out.expected_hedge_count = count;
    out.expected_hedge_turnover = count * factors.threshold;
    out.residual_delta_rms = factors.threshold / std::sqrt(6.0);
    out.gamma_retention_factor = factors.gamma_retention;
    out.has_positive_expected_pnl = out.expected_net_pnl > 0.0;
    out.is_valid = true;
    out.status = PnLStatus::Valid;
    WriteRatios(factors, forecast_rv, out);
}

void FillExpectedPnL(const ExpectedPnLInput& in, ExpectedPnLResult& out) {
    out = {};
    out.is_final_hedge_cost_estimated = true;
    CopyIdentity(in, out);
    PnLStatus status = PnLStatus::InvalidInput;
    const PnLFactors factors = PrepareExpectedPnL(in, status);
    if (!factors.ready) {
        ClearMoney(out);
        out.status = status;
        out.is_forecast_valid = in.forecast_valid;
        return;
    }
    const double integrated = in.forecast_has_integrated
                                  ? in.forecast_integrated_variance
                                  : in.forecast_rv * in.forecast_rv * factors.holding_years;
    const double rv = in.forecast_rv >= 0.0 && Finite(in.forecast_rv)
                          ? in.forecast_rv
                          : std::sqrt(integrated / factors.holding_years);
    EvaluateExpectedPnL(factors, integrated, rv, out);
    if (!out.is_valid) {
        return;
    }
    const double implied_position =
        in.hedge_cost_per_contract > 0.0 ? in.estimated_final_hedge_cost / in.hedge_cost_per_contract : 0.0;
    const BoundaryBreakEven break_even = BreakEvenWithBoundaryCosts(
        in.forward, in.position_gamma, in.position_theta, in.gamma_in_futures, in.hedge_unit_cost, in.delta_threshold,
        in.option_round_trip, in.initial_hedge_cost, implied_position, in.hedge_cost_per_contract,
        factors.holding_years);
    if (break_even.break_even_rv && *break_even.break_even_rv > 0.0) {
        out.break_even_rv = break_even.break_even_rv;
        out.has_finite_break_even_rv = true;
        if (const std::optional<VolatilityEdge> edge =
                CompareVolatility(rv, *break_even.break_even_rv, in.holding_seconds, in.holding_seconds)) {
            out.variance_edge = edge->variance_edge;
            out.volatility_edge = edge->volatility_edge;
        }
    }
}

bool FillPnLScenarios(const ExpectedPnLInput& in, std::span<const double> multipliers,
                      std::span<ExpectedPnLResult> out) {
    if (out.size() != multipliers.size()) {
        return false;
    }
    PnLStatus status = PnLStatus::InvalidInput;
    const PnLFactors factors = PrepareExpectedPnL(in, status);
    ExpectedPnLResult identity;
    FillExpectedPnL(in, identity);
    for (std::size_t i = 0; i < multipliers.size(); ++i) {
        out[i] = identity;
        if (!factors.ready || !Finite(multipliers[i]) || multipliers[i] < 0.0) {
            ClearMoney(out[i]);
            out[i].status = PnLStatus::InvalidInput;
            out[i].is_valid = false;
            continue;
        }
        const double rv = in.forecast_rv * multipliers[i];
        const double integrated = in.forecast_has_integrated
                                      ? in.forecast_integrated_variance * multipliers[i] * multipliers[i]
                                      : rv * rv * factors.holding_years;
        EvaluateExpectedPnL(factors, integrated, rv, out[i]);
        out[i].break_even_rv = identity.break_even_rv;
        out[i].has_finite_break_even_rv = identity.has_finite_break_even_rv;
    }
    return true;
}

void FillStressedPnL(const ExpectedPnLInput& in, const PnLStress& stress, ExpectedPnLResult& out) {
    ExpectedPnLInput stressed = in;
    if (!Finite(stress.hedge_cost_scale) || stress.hedge_cost_scale < 0.0 || !Finite(stress.option_cost_scale) ||
        stress.option_cost_scale < 0.0) {
        out = {};
        out.status = PnLStatus::InvalidInput;
        return;
    }
    stressed.hedge_cost_per_contract *= stress.hedge_cost_scale;
    stressed.hedge_unit_cost *= stress.hedge_cost_scale;
    stressed.option_round_trip *= stress.option_cost_scale;
    if (stress.mode == FuturesStressMode::RecomputeThreshold) {
        DynamicHedgeView view;
        view.model = in.greeks_model;
        view.forward = in.forward;
        view.gamma = in.gamma_in_futures;
        view.hedge_unit_cost = stressed.hedge_unit_cost;
        view.quotes_fresh = in.quotes_fresh;
        view.model_ok = true;
        const std::optional<DeltaThresholdBand> band =
            MakeDeltaThresholdBand(stress.min_delta_threshold, stress.max_delta_threshold);
        const std::optional<HedgeMultiplier> multiplier = MakeHedgeMultiplier(in.threshold_multiplier);
        if (!band || !multiplier) {
            out = {};
            out.status = PnLStatus::InvalidInput;
            return;
        }
        DynamicHedge hedge;
        FillDynamicHedge(view, *band, *multiplier, hedge);
        if (hedge.status != DynamicHedgeStatus::Valid || !(hedge.dynamic_delta_threshold > 0.0)) {
            out = {};
            out.status = PnLStatus::InvalidInput;
            return;
        }
        stressed.delta_threshold = hedge.dynamic_delta_threshold;
        stressed.threshold_kind = ThresholdKind::Dynamic;
    }
    FillExpectedPnL(stressed, out);
}

}  // namespace te
