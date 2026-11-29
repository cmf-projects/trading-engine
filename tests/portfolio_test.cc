#include "strategy/gamma_scalping/portfolio.hpp"

#include <cmath>
#include <iostream>
#include <limits>
#include <vector>

namespace {

int g_failures = 0;

void Check(bool cond, const char* expr, int line) {
    if (!cond) {
        std::cerr << "FAIL " << line << ": " << expr << "\n";
        ++g_failures;
    }
}

#define CHECK(cond) Check(static_cast<bool>(cond), #cond, __LINE__)

bool Near(double got, double want, double tol) { return std::abs(got - want) <= tol; }

constexpr double kWeek = 7.0 * 86400.0;

te::FuturesBook Book() {
    te::FuturesBook book;
    book.forward = 100;
    book.bid = 99.96;
    book.ask = 100.04;
    book.multiplier = 50;
    book.fee_per_contract = 0.5;
    book.slippage = 0;
    book.quotes_fresh = true;
    return book;
}

te::PortfolioSpec Spec() {
    te::PortfolioSpec spec;
    spec.forward = 100;
    spec.holding_seconds = kWeek;
    spec.forecast_rv = 0.50;
    spec.forecast_valid = true;
    spec.forecast_haircut = 0;
    spec.threshold_multiplier = 5;
    spec.futures = Book();
    spec.lot = *te::MakeLotRules(1, 1);
    spec.band = *te::MakeDeltaThresholdBand(1e-4, 100);
    spec.expiration = 40.0 / 365.0;
    spec.stress_move_fraction = 0.02;
    spec.underlying_instrument_id = 1;
    spec.snapshot_version = 3;
    return spec;
}

te::PortfolioLeg Leg(int id, double strike, int right, double delta, double gamma) {
    te::PortfolioLeg leg;
    leg.instrument_id = id;
    leg.strike = strike;
    leg.option_type = right;
    leg.expiration = 40.0 / 365.0;
    leg.time_to_expiration = 40.0 / 365.0;
    leg.delta = delta;
    leg.gamma = gamma;
    leg.theta = -6;
    leg.vega = 20;
    leg.vanna = 0.1;
    leg.volga = 5;
    leg.delta_effective = delta * 0.9;
    leg.gamma_effective = gamma * 1.1;
    leg.effective_ok = true;
    leg.bid = 0.95;
    leg.ask = 1.05;
    leg.option_multiplier = 100;
    leg.quantity_step = 1;
    leg.hard_valid = true;
    leg.economic_pass = true;
    return leg;
}

void TestAggregate() {
    const te::PortfolioLeg legs[] = {Leg(1, 100, 1, 0.52, 0.02), Leg(2, 100, -1, -0.48, 0.02)};
    const double q[] = {10, 10};
    const te::GreekBook book = te::AggregateGreeks(legs, q, 50);
    CHECK(book.ok);
    CHECK(Near(book.delta, 40, 1e-9));
    CHECK(Near(book.gamma, 40, 1e-9));
    CHECK(Near(book.theta, -12000, 1e-9));
    CHECK(Near(book.vega, 40000, 1e-9));
    CHECK(Near(book.vanna, 200, 1e-9));
    CHECK(Near(book.volga, 10000, 1e-9));
    CHECK(Near(book.delta_in_futures, 0.8, 1e-12));
    CHECK(Near(book.gamma_in_futures, 0.8, 1e-12));
    CHECK(Near(book.delta_effective, 10 * 100 * (0.52 * 0.9 - 0.48 * 0.9), 1e-9));
    CHECK(std::abs(book.delta_effective - book.delta) > 1.0);
    CHECK(book.effective_ok);
    CHECK(Near(book.gamma_effective_in_futures, book.gamma_effective / 50.0, 1e-12));
}

void TestHedgeOffset() {
    te::PortfolioLeg legs[] = {Leg(1, 100, 1, 0.52, 0.02), Leg(2, 100, -1, -0.48, 0.02)};
    const double q[] = {10, 10};
    te::PortfolioSpec spec = Spec();
    te::PortfolioLimits limits;
    const te::HedgeComparison compared = te::CompareHedging(legs, q, spec, limits);
    CHECK(compared.ok);
    CHECK(Near(compared.independent_initial, 50, 1e-9));
    CHECK(Near(compared.joint_initial, 2.5, 1e-9));
    CHECK(Near(compared.initial_saving, 47.5, 1e-9));
    const te::PortfolioSnapshot joint = te::PricePortfolio(legs, q, spec, limits, false);
    CHECK(joint.priced);
    CHECK(Near(joint.delta_in_futures, 0.8, 1e-12));
    CHECK(Near(joint.target_futures_position, -1, 1e-12));
    CHECK(Near(joint.initial_residual_delta, -0.2, 1e-12));
    CHECK(Near(joint.totals.gamma, 40, 1e-9));
    CHECK(joint.totals.gamma > 1.0);
}

void TestThreshold() {
    CHECK(Near(te::RawPortfolioDeltaThreshold(0.8, 0.05, 5), 0.4, 1e-12));
    CHECK(Near(te::GammaRetention(0.8, 0.05, 0.4), 0.8, 1e-12));
    CHECK(Near(te::GammaRetention(0.8, 0.05, 0.5), 0.84, 1e-12));
    te::PortfolioLeg legs[] = {Leg(1, 100, 1, 0.05, 0.04)};
    const double q[] = {10};
    te::PortfolioSpec spec = Spec();
    const te::PortfolioSnapshot snap = te::PricePortfolio(legs, q, spec, {}, true);
    CHECK(snap.priced);
    CHECK(Near(snap.gamma_in_futures, 0.8, 1e-12));
    CHECK(Near(snap.raw_delta_threshold, 0.4, 1e-12));
    CHECK(Near(snap.delta_threshold, 0.4, 1e-12));
    CHECK(Near(snap.price_move_threshold, 0.5, 1e-12));
    CHECK(Near(snap.price_move_threshold_bps, 50, 1e-9));
    CHECK(Near(snap.gamma_retention, 0.8, 1e-12));
    CHECK(Near(snap.executable_delta_threshold, 0.5, 1e-12));
    CHECK(Near(snap.executable_gamma_retention, 0.84, 1e-12));
    CHECK(std::abs(snap.executable_gamma_retention - snap.gamma_retention) > 0.01);
}

void TestPortfolioPnl() {
    te::PortfolioLeg leg = Leg(1, 100, 1, 0.05, 0.04);
    leg.theta = -12;
    leg.bid = 0.56;
    leg.ask = 1.00;
    const te::PortfolioLeg legs[] = {leg};
    const double q[] = {10};
    te::PortfolioSpec spec = Spec();
    spec.band = *te::MakeDeltaThresholdBand(0.5, 0.5);
    te::PortfolioLimits limits;
    const te::PortfolioSnapshot snap = te::PricePortfolio(legs, q, spec, limits, true);
    CHECK(snap.priced);
    CHECK(Near(snap.forecast_integrated_variance, 0.25 * 7.0 / 365.0, 1e-12));
    CHECK(Near(snap.expected_gamma_pnl, 958.904109589, 1e-6));
    CHECK(Near(snap.expected_theta_pnl, -230.136986301, 1e-6));
    CHECK(Near(snap.expected_hedge_count, 122.739726027, 1e-6));
    CHECK(Near(snap.expected_hedge_turnover, 61.369863014, 1e-6));
    CHECK(Near(snap.expected_dynamic_hedge_cost, 153.424657534, 1e-6));
    CHECK(Near(snap.initial_hedge_cost, 2.5, 1e-9));
    CHECK(Near(snap.estimated_final_hedge_cost, 2.5, 1e-9));
    CHECK(Near(snap.totals.round_trip, 440, 1e-9));
    CHECK(Near(snap.expected_net_pnl, 130.342465753, 1e-6));

    te::ExpectedPnLInput input;
    input.holding_seconds = kWeek;
    input.option_quantity = 10;
    input.threshold_multiplier = 5;
    input.delta_threshold = snap.delta_threshold;
    input.forward = 100;
    input.position_gamma = 40;
    input.position_theta = -12000;
    input.gamma_in_futures = 0.8;
    input.option_round_trip = 440;
    input.hedge_cost_per_contract = 2.5;
    input.hedge_unit_cost = 0.05;
    input.initial_hedge_cost = 2.5;
    input.estimated_final_hedge_cost = 2.5;
    input.option_premium = snap.totals.premium;
    input.forecast_rv = 0.50;
    input.forecast_valid = true;
    input.forecast_horizon_seconds = kWeek;
    input.expiry_years = spec.expiration;
    input.quotes_fresh = true;
    te::ExpectedPnLResult priced;
    te::FillExpectedPnL(input, priced);
    CHECK(priced.is_valid);
    CHECK(Near(priced.expected_net_pnl, snap.expected_net_pnl, 1e-8));
    CHECK(snap.break_even_search == te::BreakEvenSearch::Found);
    CHECK(snap.break_even_rv && *snap.break_even_rv > 0.0);
}

void TestBrownianFlatDelta() {
    const te::BrownianFinal close = te::EstimateBrownianFinal(0.0, 0.8, 100, 0.01, 2.5);
    CHECK(close.ok);
    CHECK(Near(close.price_move_std, 10, 1e-12));
    CHECK(Near(close.delta_move_std, 8, 1e-12));
    const double expect = 8.0 * std::sqrt(2.0 / 3.14159265358979323846);
    CHECK(Near(close.expected_absolute_position, expect, 1e-9));
    CHECK(Near(close.expected_absolute_position, 6.383076486, 1e-8));
    CHECK(Near(close.estimated_cost, 15.957691216, 1e-7));
    CHECK(close.estimated_cost > 1.0);

    te::PortfolioLeg leg = Leg(1, 100, 1, 0.0, 0.02);
    const te::PortfolioLeg legs[] = {leg};
    const double q[] = {10};
    te::PortfolioSpec fixed = Spec();
    te::PortfolioSpec brownian = fixed;
    brownian.final_hedge = te::FinalHedgeModel::Brownian;
    const te::PortfolioSnapshot plain = te::PricePortfolio(legs, q, fixed, {}, false);
    const te::PortfolioSnapshot stressed = te::PricePortfolio(legs, q, brownian, {}, false);
    CHECK(plain.priced && stressed.priced);
    CHECK(Near(plain.initial_residual_delta, 0.0, 1e-12));
    CHECK(Near(plain.estimated_final_hedge_cost, 0.0, 1e-12));
    CHECK(stressed.estimated_final_hedge_cost > 1.0);
    CHECK(stressed.expected_net_pnl < plain.expected_net_pnl - 1.0);
}

void TestScaleHedgeCost() {
    const double years = 7.0 / 365.0;
    const double integrated = 0.25 * years;
    const double one = te::DynamicHedgeCost(0.4, 0.2, 100, integrated, 2.5);
    const double two = te::DynamicHedgeCost(0.8, 0.4, 100, integrated, 2.5);
    CHECK(Near(two, 2.0 * one, 1e-9));
    const double clamped = te::DynamicHedgeCost(0.8, 0.25, 100, integrated, 2.5);
    CHECK(std::abs(clamped - 2.0 * one) > 1.0);

    te::PortfolioLeg leg = Leg(7, 100, 1, 0.05, 0.02);
    const te::PortfolioLeg one_leg[] = {leg};
    te::PortfolioLeg two_legs[] = {leg, leg};
    two_legs[1].instrument_id = 8;
    const double q1[] = {10};
    const double q2[] = {10, 10};
    te::PortfolioSpec spec = Spec();
    const te::PortfolioSnapshot alone = te::PricePortfolio(one_leg, q1, spec, {}, false);
    const te::PortfolioSnapshot both = te::PricePortfolio(two_legs, q2, spec, {}, false);
    CHECK(alone.priced && both.priced);
    CHECK(Near(alone.delta_threshold, 0.2, 1e-12));
    CHECK(Near(both.delta_threshold, 0.4, 1e-12));
    CHECK(Near(both.expected_dynamic_hedge_cost, 2.0 * alone.expected_dynamic_hedge_cost, 1e-8));

    spec.band = *te::MakeDeltaThresholdBand(1e-4, 0.25);
    const te::PortfolioSnapshot capped = te::PricePortfolio(two_legs, q2, spec, {}, false);
    CHECK(capped.priced);
    CHECK(Near(capped.delta_threshold, 0.25, 1e-12));
    CHECK(std::abs(capped.expected_dynamic_hedge_cost - 2.0 * alone.expected_dynamic_hedge_cost) > 1.0);
}

void TestBudget() {
    te::PortfolioLeg call = Leg(1, 100, 1, 0.52, 0.02);
    te::PortfolioLeg put = Leg(2, 100, -1, -0.48, 0.02);
    call.ask = 3;
    call.bid = 2.9;
    put.ask = 2;
    put.bid = 1.9;
    const te::PortfolioLeg legs[] = {call, put};
    const double fit[] = {2, 2};
    te::PortfolioLimits limits;
    limits.option_premium_budget = 1000;
    const te::PortfolioSnapshot snap = te::PricePortfolio(legs, fit, Spec(), limits, false);
    CHECK(snap.priced);
    CHECK(snap.feasible);
    CHECK(Near(snap.totals.option_quantity, 4, 1e-12));
    CHECK(snap.totals.instrument_count == 2);
    CHECK(Near(snap.totals.premium, 1000, 1e-9));
    CHECK(Near(snap.entry_cash, 1000, 1e-9));
    CHECK(snap.violation_count == 0);

    const double over_call[] = {3, 2};
    const te::PortfolioSnapshot too_many = te::PricePortfolio(legs, over_call, Spec(), limits, false);
    CHECK(too_many.priced);
    CHECK(!too_many.feasible);
    CHECK(too_many.entry_cash > 1000);
    const double over_put[] = {2, 3};
    const te::PortfolioSnapshot too_put = te::PricePortfolio(legs, over_put, Spec(), limits, false);
    CHECK(!too_put.feasible);
}

double BestObjective(const te::PortfolioLeg* legs, int n, int max_q, const te::PortfolioSpec& spec,
                     const te::PortfolioLimits& limits) {
    double best = 0.0;
    std::vector<double> q(static_cast<std::size_t>(n), 0.0);
    const int cells = max_q + 1;
    const int total = cells * cells * cells;
    for (int code = 0; code < total; ++code) {
        int rest = code;
        bool any = false;
        for (int i = 0; i < n; ++i) {
            q[static_cast<std::size_t>(i)] = static_cast<double>(rest % cells);
            rest /= cells;
            any = any || q[static_cast<std::size_t>(i)] > 0.0;
        }
        if (!any) {
            continue;
        }
        const te::PortfolioSnapshot snap = te::PricePortfolio(std::span<const te::PortfolioLeg>(legs, static_cast<std::size_t>(n)),
                                                              q, spec, limits, false);
        if (!snap.priced || !snap.feasible || snap.empty) {
            continue;
        }
        if (snap.expected_net_pnl < limits.min_portfolio_expected_pnl ||
            snap.conservative_expected_pnl < limits.min_portfolio_conservative_pnl) {
            continue;
        }
        best = std::max(best, snap.conservative_expected_pnl);
    }
    return best;
}

void TestOptimizers() {
    te::PortfolioLeg legs[] = {Leg(1, 90, 1, 0.62, 0.025), Leg(2, 100, 1, 0.20, 0.03),
                               Leg(3, 110, -1, -0.55, 0.02)};
    legs[0].ask = 1.2;
    legs[0].bid = 1.1;
    legs[1].ask = 0.8;
    legs[1].bid = 0.74;
    legs[2].ask = 1.1;
    legs[2].bid = 1.0;
    te::PortfolioSpec spec = Spec();
    spec.forecast_rv = 0.80;
    te::PortfolioLimits limits;
    limits.max_quantity_per_instrument = 5;
    limits.option_premium_budget = 50000;
    const double oracle = BestObjective(legs, 3, 5, spec, limits);
    CHECK(oracle > 1.0);

    te::OptimizerConfig config;
    config.run_exhaustive = true;
    config.space_is_complete = true;
    config.max_evaluations = 100000;
    config.include_negative_individuals = true;
    te::PortfolioOptimizationResult first;
    te::PortfolioOptimizationResult second;
    te::OptimizePortfolio(legs, spec, limits, config, first);
    te::OptimizePortfolio(legs, spec, limits, config, second);
    CHECK(first.is_valid);
    CHECK(!first.is_empty_portfolio);
    CHECK(first.objective_value <= oracle + 1e-6);
    CHECK(Near(first.objective_value, oracle, 1e-6));
    CHECK(first.is_global_optimum_proven);
    CHECK(first.best_single_instrument_pnl <= oracle + 1e-6);
    CHECK(first.best_pair_pnl <= oracle + 1e-6);
    CHECK(first.greedy_pnl <= oracle + 1e-6);
    CHECK(first.local_search_pnl <= oracle + 1e-8 || first.local_search_pnl <= first.objective_value + 1e-6);
    CHECK(Near(second.objective_value, first.objective_value, 1e-12));
    CHECK(second.option_positions.size() == first.option_positions.size());
    for (std::size_t i = 0; i < first.option_positions.size(); ++i) {
        CHECK(second.option_positions[i].instrument_id == first.option_positions[i].instrument_id);
        CHECK(Near(second.option_positions[i].target_quantity, first.option_positions[i].target_quantity, 1e-12));
    }
    CHECK(first.optimizer_type != te::OptimizerKind::None);
}

void TestNoTrade() {
    te::PortfolioLeg legs[] = {Leg(1, 100, 1, 0.52, 0.01), Leg(2, 110, -1, -0.40, 0.01)};
    legs[0].bid = 0.2;
    legs[0].ask = 3.0;
    legs[1].bid = 0.2;
    legs[1].ask = 3.0;
    legs[0].theta = -30;
    legs[1].theta = -30;
    te::PortfolioSpec spec = Spec();
    spec.forecast_rv = 0.05;
    te::PortfolioLimits limits;
    limits.max_quantity_per_instrument = 3;
    limits.option_premium_budget = 100000;
    te::OptimizerConfig config;
    config.run_exhaustive = true;
    config.space_is_complete = true;
    te::PortfolioOptimizationResult result;
    te::OptimizePortfolio(legs, spec, limits, config, result);
    CHECK(result.is_valid);
    CHECK(result.status == te::PortfolioStatus::Valid);
    CHECK(result.is_empty_portfolio);
    CHECK(result.option_positions.empty());
    CHECK(Near(result.target_futures_position, 0, 0));
    CHECK(Near(result.objective_value, 0, 0));
}

void TestJointAttractive() {
    te::PortfolioLeg call = Leg(1, 100, 1, 0.52, 0.02);
    te::PortfolioLeg put = Leg(2, 100, -1, -0.48, 0.008);
    call.theta = -6;
    call.bid = 0.95;
    call.ask = 1.05;
    put.theta = -3;
    put.bid = 0.90;
    put.ask = 1.05;
    put.economic_pass = false;
    te::PortfolioSpec spec = Spec();
    spec.forecast_rv = 0.60;
    te::PortfolioLimits limits;
    limits.max_quantity_per_instrument = 10;
    limits.option_premium_budget = 100000;
    double best_call = 0;
    double best_pair = 0;
    int pair_put_q = 0;
    double put_alone = 0;
    for (int q = 1; q <= 10; ++q) {
        const te::PortfolioLeg one[] = {call};
        const double qq[] = {static_cast<double>(q)};
        const te::PortfolioSnapshot snap = te::PricePortfolio(one, qq, spec, limits, false);
        if (snap.priced && snap.feasible) {
            best_call = std::max(best_call, snap.conservative_expected_pnl);
        }
    }
    for (int qc = 1; qc <= 10; ++qc) {
        for (int qp = 1; qp <= 10; ++qp) {
            const te::PortfolioLeg both[] = {call, put};
            const double qq[] = {static_cast<double>(qc), static_cast<double>(qp)};
            const te::PortfolioSnapshot snap = te::PricePortfolio(both, qq, spec, limits, false);
            if (snap.priced && snap.feasible && snap.conservative_expected_pnl > best_pair) {
                best_pair = snap.conservative_expected_pnl;
                pair_put_q = qp;
            }
        }
    }
    const te::PortfolioLeg put_only[] = {put};
    const double pq[] = {static_cast<double>(pair_put_q)};
    const te::PortfolioSnapshot put_snap = te::PricePortfolio(put_only, pq, spec, limits, false);
    put_alone = put_snap.conservative_expected_pnl;
    if (!(best_pair > best_call + 1.0) || !(put_alone < 0.0)) {
        std::cerr << "pair " << best_pair << " call " << best_call << " put " << put_alone << " q " << pair_put_q
                  << "\n";
    }
    CHECK(put_snap.priced);
    CHECK(put_alone < 0.0);
    CHECK(best_pair > best_call + 1.0);

    const te::PortfolioLeg legs[] = {call, put};
    te::OptimizerConfig config;
    config.run_exhaustive = true;
    config.space_is_complete = true;
    config.max_evaluations = 200000;
    config.include_negative_individuals = true;
    te::PortfolioOptimizationResult found;
    te::OptimizePortfolio(legs, spec, limits, config, found);
    CHECK(found.is_valid);
    CHECK(found.objective_value + 1e-6 >= best_pair);
    bool saw_put = false;
    for (const te::OptionTarget& target : found.option_positions) {
        if (target.instrument_id == 2 && target.target_quantity > 0.0) {
            saw_put = true;
        }
    }
    CHECK(saw_put);

    config.include_negative_individuals = false;
    te::PortfolioOptimizationResult filtered;
    te::OptimizePortfolio(legs, spec, limits, config, filtered);
    for (const te::OptionTarget& target : filtered.option_positions) {
        CHECK(target.instrument_id != 2);
    }
}

void TestExtras() {
    te::PortfolioLeg leg = Leg(1, 100, 1, 0.2, 0.02);
    te::PortfolioTotals grown;
    te::ApplyQuantityChange(grown, leg, 0, 4);
    te::ApplyQuantityChange(grown, leg, 4, 7);
    te::ApplyQuantityChange(grown, leg, 7, 3);
    const double q[] = {3};
    const te::PortfolioTotals full = te::SumTotals(std::span<const te::PortfolioLeg>(&leg, 1), q);
    CHECK(te::TotalsClose(grown, full, 1e-8));

    te::PortfolioSpec bad = Spec();
    bad.forecast_valid = false;
    te::PortfolioOptimizationResult invalid;
    te::OptimizePortfolio(std::span<const te::PortfolioLeg>(&leg, 1), bad, {}, {}, invalid);
    CHECK(!invalid.is_valid);
    CHECK(invalid.status == te::PortfolioStatus::InvalidForecast);

    leg.delta = std::numeric_limits<double>::quiet_NaN();
    leg.hard_valid = true;
    te::PortfolioOptimizationResult nan;
    te::OptimizePortfolio(std::span<const te::PortfolioLeg>(&leg, 1), Spec(), {}, {}, nan);
    CHECK(!nan.is_valid);

    te::PortfolioLeg missing = Leg(4, 90, 1, 0.2, 0.02);
    missing.hard_valid = false;
    te::OptimizerConfig config;
    config.run_single = true;
    config.run_pairs = false;
    config.run_greedy = false;
    config.run_multistart = false;
    config.run_local = false;
    te::PortfolioOptimizationResult skipped;
    te::OptimizePortfolio(std::span<const te::PortfolioLeg>(&missing, 1), Spec(), {}, config, skipped);
    CHECK(skipped.is_valid);
    CHECK(skipped.is_empty_portfolio);

    te::PortfolioLeg live = Leg(5, 100, 1, 0.2, 0.03);
    live.ask_quantity = 2;
    te::PortfolioLimits limits;
    limits.max_quantity_per_instrument = 5;
    const te::PortfolioLeg capped[] = {live};
    const double too_big[] = {4};
    const te::PortfolioSnapshot over = te::PricePortfolio(capped, too_big, Spec(), limits, false);
    CHECK(over.priced);
    CHECK(!over.feasible);

    te::OptimizerConfig tiny;
    tiny.max_evaluations = 1;
    tiny.run_pairs = false;
    tiny.run_greedy = false;
    tiny.run_multistart = false;
    tiny.run_local = false;
    tiny.run_exhaustive = false;
    te::PortfolioOptimizationResult stopped;
    te::OptimizePortfolio(capped, Spec(), limits, tiny, stopped);
    CHECK(stopped.is_valid);
    CHECK(stopped.termination_reason == te::StopReason::EvaluationLimit);
    CHECK(stopped.evaluated_portfolios <= 2);

    te::MarketStamp earlier;
    earlier.has_previous = true;
    earlier.time = 1000;
    earlier.forward = 100;
    earlier.forecast_rv = 0.2;
    te::MarketStamp later = earlier;
    later.time = 1000.05;
    te::ReoptimizeConfig gate;
    gate.min_interval = 0.1;
    CHECK(!te::ShouldReoptimize(earlier, later, gate).due);
    later.time = 1000.2;
    const te::ReoptimizeDecision interval = te::ShouldReoptimize(earlier, later, gate);
    CHECK(interval.due);
    CHECK(interval.cause == te::ReoptimizeCause::Interval);
    later.time = 1000.01;
    later.forward = 103;
    gate.price_fraction = 0.02;
    const te::ReoptimizeDecision price = te::ShouldReoptimize(earlier, later, gate);
    CHECK(price.due);
    CHECK(price.cause == te::ReoptimizeCause::Price);

    te::PortfolioOptimizationResult stamped;
    stamped.is_valid = true;
    stamped.snapshot_version = 3;
    CHECK(te::ResultIsCurrent(stamped, 3));
    CHECK(!te::ResultIsCurrent(stamped, 4));
    CHECK(te::DefaultReoptimizeSeconds().size() == 6);
}

}  // namespace

int main() {
    TestAggregate();
    TestHedgeOffset();
    TestThreshold();
    TestPortfolioPnl();
    TestBrownianFlatDelta();
    TestScaleHedgeCost();
    TestBudget();
    TestOptimizers();
    TestNoTrade();
    TestJointAttractive();
    TestExtras();
    if (g_failures != 0) {
        std::cerr << g_failures << " check(s) failed\n";
        return 1;
    }
    std::cout << "ok\n";
    return 0;
}
