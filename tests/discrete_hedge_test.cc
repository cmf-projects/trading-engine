#include "strategy/gamma_scalping/discrete_hedge.hpp"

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

te::HedgeClip Round(double net, double step, double min_order) {
    const std::optional<te::LotRules> rules = te::MakeLotRules(step, min_order);
    CHECK(rules);
    if (!rules) {
        return {};
    }
    return te::RoundFuturesHedge(net, *rules);
}

te::PositionExposure One(double quantity, double option_multiplier, double delta, double gamma, double theta = 0,
                         double delta_effective = 0, double gamma_effective = 0, bool effective_ok = true) {
    te::OptionExposure leg;
    leg.quantity = quantity;
    leg.multiplier = option_multiplier;
    leg.delta = delta;
    leg.gamma = gamma;
    leg.theta = theta;
    leg.vega = 0.1;
    leg.delta_effective = delta_effective;
    leg.gamma_effective = gamma_effective;
    leg.effective_ok = effective_ok;
    te::PositionExposure position;
    CHECK(te::AddExposure(position, leg));
    return position;
}

void TestMultipliers() {
    te::OptionExposure leg;
    leg.quantity = 10;
    leg.multiplier = 100;
    leg.delta = 0.52;
    leg.gamma = 0.02;
    leg.theta = -6;
    leg.vega = 0.25;
    te::PositionExposure position;
    CHECK(te::AddExposure(position, leg));
    CHECK(Near(position.delta, 520, 1e-9));
    CHECK(Near(position.gamma, 20, 1e-12));
    CHECK(Near(position.theta, -6000, 1e-9));
    CHECK(Near(position.vega, 250, 1e-12));
    const std::optional<te::FuturesExposure> futures = te::ToFutures(position, 50);
    CHECK(futures);
    CHECK(Near(futures->delta, 10.4, 1e-12));
    CHECK(Near(futures->gamma, 0.4, 1e-12));
    CHECK(Near(-futures->delta, -10.4, 1e-12));
    CHECK(!te::ToFutures(position, 0));
    CHECK(!te::ToFutures(position, -50));
}

void TestRounding() {
    struct Want {
        double net;
        double trade;
        double residual;
    };
    const Want whole[] = {
        {0.20, 0, 0.20}, {0.49, 0, 0.49}, {0.50, 0, 0.50},  {0.51, -1, -0.49}, {0.80, -1, -0.20},
        {1.20, -1, 0.20}, {1.50, -1, 0.50}, {1.80, -2, -0.20}, {-0.80, 1, 0.20}, {-1.80, 2, 0.20},
    };
    for (const Want& want : whole) {
        const te::HedgeClip clip = Round(want.net, 1, 1);
        CHECK(Near(clip.trade, want.trade, 1e-12));
        CHECK(Near(clip.residual, want.residual, 1e-9));
        CHECK(std::abs(clip.residual) <= std::abs(want.net) + 1e-9);
    }
    const Want blocks[] = {
        {0.80, 0, 0.80}, {1.40, 0, 1.40}, {1.50, 0, 1.50}, {1.60, -3, -1.40},
        {2.00, -3, -1.00}, {3.20, -3, 0.20}, {3.80, -4, -0.20},
    };
    for (const Want& want : blocks) {
        const te::HedgeClip clip = Round(want.net, 1, 3);
        CHECK(Near(clip.trade, want.trade, 1e-12));
        CHECK(Near(clip.residual, want.residual, 1e-9));
        if (want.trade != 0.0) {
            CHECK(std::abs(want.trade) + 1e-12 >= 3.0);
        }
    }
    const te::HedgeClip half = Round(0.8, 0.5, 0.5);
    CHECK(Near(half.trade, -1.0, 1e-12));
    CHECK(Near(half.residual, -0.2, 1e-9));
    CHECK(!te::MakeLotRules(0.5, 0.2));
    CHECK(!te::MakeLotRules(0, 1));
    CHECK(!te::MakeLotRules(1, -1));
}

void TestCost() {
    te::FuturesBook book;
    book.forward = 100;
    book.bid = 99.96;
    book.ask = 100.04;
    book.multiplier = 50;
    book.fee_per_contract = 0.25;
    book.slippage = 0.005;
    book.quotes_fresh = true;
    const std::optional<te::FuturesTradeCost> cost = te::MakeFuturesTradeCost(book);
    CHECK(cost);
    CHECK(Near(cost->spread, 0.08, 1e-12));
    CHECK(Near(cost->cost_per_contract, 2.50, 1e-12));
    CHECK(Near(cost->unit_cost, 0.05, 1e-12));
    CHECK(Near(std::abs(-3.0) * cost->cost_per_contract, 7.50, 1e-12));
    const std::optional<double> sell = te::ExecutionPrice(false, book.bid, book.ask, book.slippage);
    CHECK(sell && Near(*sell, 99.955, 1e-12));
    const std::optional<double> buy = te::ExecutionPrice(true, book.bid, book.ask, book.slippage);
    CHECK(buy && Near(*buy, 100.045, 1e-12));
    book.ask = 99;
    CHECK(!te::MakeFuturesTradeCost(book));
    book.ask = 100.04;
    book.fee_per_contract = -1;
    CHECK(!te::MakeFuturesTradeCost(book));
}

te::DiscreteHedge HedgeAt(double net_futures, double gamma_futures, double unit, double cost_per, double min_delta,
                          double max_delta) {
    te::PositionExposure position;
    position.delta = net_futures * 50.0;
    position.gamma = gamma_futures * 50.0;
    position.theta = -6;
    position.effective_ok = true;
    position.delta_effective = position.delta;
    position.gamma_effective = position.gamma;
    te::FuturesBook book;
    book.forward = 100;
    book.multiplier = 50;
    book.quotes_fresh = true;
    te::FuturesTradeCost cost;
    cost.cost_per_contract = cost_per;
    cost.unit_cost = unit;
    const te::HedgeMultiplier multiplier = *te::MakeHedgeMultiplier(5);
    const te::DeltaThresholdBand band = *te::MakeDeltaThresholdBand(min_delta, max_delta);
    const te::LotRules lots = *te::MakeLotRules(1, 1);
    te::DiscreteHedge hedge;
    te::FillDiscreteHedge(te::DeltaHedgeModel::Standard, position, 0, book, cost, multiplier, band, lots, hedge);
    return hedge;
}

void TestLotAndThreshold() {
    const te::DiscreteHedge blocked = HedgeAt(0.30, 0.4, 0.05, 2.5, 0.01, 1);
    CHECK(blocked.status == te::DiscreteHedgeStatus::Valid);
    CHECK(Near(blocked.critical_delta_threshold, 0.04, 1e-12));
    CHECK(Near(blocked.dynamic_delta_threshold, 0.20, 1e-12));
    CHECK(Near(blocked.rounding_delta_floor, 0.50, 1e-12));
    CHECK(Near(blocked.executable_delta_threshold, 0.50, 1e-12));
    CHECK(blocked.should_hedge_theoretical);
    CHECK(!blocked.should_hedge_executable);
    CHECK(blocked.is_hedge_blocked_by_lot_size);
    CHECK(blocked.executable_hedge_trade == 0.0);
    CHECK(!blocked.is_risk_limit_incompatible_with_lot_size);

    const te::DiscreteHedge live = HedgeAt(0.70, 0.4, 0.05, 2.5, 0.01, 1);
    CHECK(live.should_hedge_theoretical);
    CHECK(live.should_hedge_executable);
    CHECK(Near(live.executable_hedge_trade, -1, 1e-12));
    CHECK(Near(live.residual_delta_after_hedge, -0.30, 1e-9));
    CHECK(Near(live.futures_position_after_hedge, -1, 1e-12));
    CHECK(Near(live.estimated_executable_hedge_cost, 2.5, 1e-12));
    CHECK(live.estimated_ideal_hedge_cost > live.estimated_executable_hedge_cost * 0.5);
    CHECK(Near(live.residual_delta_monetary, -0.30 * 50.0, 1e-9));
    CHECK(Near(te::DeltaPnl(live.net_delta_in_futures, 50, 0.1), live.net_delta_in_futures * 50.0 * 0.1, 1e-12));
}

void TestOpenAndClose() {
    const te::LotRules lots = *te::MakeLotRules(1, 1);
    const te::InitialHedge opened = te::PlanInitialHedge(10.4, 0, lots, 2.5);
    CHECK(opened.status == te::DiscreteHedgeStatus::Valid);
    CHECK(Near(opened.ideal_trade, -10.4, 1e-12));
    CHECK(Near(opened.trade, -10, 1e-12));
    CHECK(Near(opened.futures_position, -10, 1e-12));
    CHECK(Near(opened.residual_delta, 0.4, 1e-9));
    CHECK(Near(opened.cost, 25, 1e-12));

    const te::InitialHedge already = te::PlanInitialHedge(10.4, -10, lots, 2.5);
    CHECK(already.trade == 0.0);
    CHECK(Near(already.residual_delta, 0.4, 1e-9));

    const te::FinalHedge closed = te::PlanFinalHedge(-12, lots, 2.5, false);
    CHECK(closed.status == te::DiscreteHedgeStatus::Valid);
    CHECK(closed.closed);
    CHECK(Near(closed.trade, 12, 1e-12));
    CHECK(Near(closed.cost, 30, 1e-12));
    CHECK(closed.futures_position_after == 0.0);
    CHECK(Near(opened.cost + closed.cost, 55, 1e-12));

    const te::BoundaryBreakEven estimate = te::BreakEvenWithBoundaryCosts(
        100, 20, -6000, 0.4, 0.05, 0.2, 0, opened.cost, opened.futures_position, 2.5, 7.0 / 365.0);
    CHECK(estimate.final_cost_is_estimate);
    CHECK(Near(estimate.estimated_final_hedge_cost, 25, 1e-12));
    CHECK(Near(estimate.estimated_boundary_hedge_cost, 50, 1e-12));
    CHECK(estimate.gamma_retention_factor && Near(*estimate.gamma_retention_factor, 0.8, 1e-12));
    CHECK(estimate.break_even_rv);

    const te::BoundaryBreakEven executable = te::BreakEvenWithBoundaryCosts(
        100, 20, -6000, 0.4, 0.05, 0.5, 0, opened.cost, opened.futures_position, 2.5, 7.0 / 365.0);
    CHECK(executable.break_even_rv && *executable.break_even_rv < *estimate.break_even_rv);

    const te::FinalHedge stuck = te::PlanFinalHedge(2, *te::MakeLotRules(1, 3), 2.5, false);
    CHECK(stuck.status == te::DiscreteHedgeStatus::CannotClose);
    CHECK(!stuck.closed);
    CHECK(stuck.trade == 0.0);
    CHECK(stuck.futures_position_after == 2.0);
    const te::FinalHedge waiver = te::PlanFinalHedge(2, *te::MakeLotRules(1, 3), 2.5, true);
    CHECK(waiver.closed);
    CHECK(Near(waiver.trade, -2, 1e-12));
    CHECK(te::PlanFinalHedge(0.4, lots, 2.5, true).status == te::DiscreteHedgeStatus::CannotClose);
}

void TestPositionSize() {
    struct Want {
        double quantity;
        double delta_futures;
        double trade;
        double residual;
    };
    const Want table[] = {
        {1, 0.52, -1, -0.48}, {2, 1.04, -1, 0.04},   {5, 2.60, -3, -0.40},
        {10, 5.20, -5, 0.20}, {20, 10.40, -10, 0.40}, {100, 52, -52, 0},
    };
    const te::LotRules lots = *te::MakeLotRules(1, 1);
    double previous_relative = 1e9;
    bool rose = false;
    for (const Want& want : table) {
        const te::PositionExposure position = One(want.quantity, 100, 0.52, 0.02);
        const te::FuturesExposure futures = *te::ToFutures(position, 100);
        CHECK(Near(futures.delta, want.delta_futures, 1e-9));
        const te::InitialHedge hedge = te::PlanInitialHedge(futures.delta, 0, lots, 1);
        CHECK(Near(hedge.trade, want.trade, 1e-12));
        CHECK(Near(hedge.residual_delta, want.residual, 1e-9));
        CHECK(std::abs(hedge.residual_delta) <= 0.5 + 1e-9);
        const double relative = std::abs(hedge.residual_delta) / std::abs(futures.delta);
        if (relative > previous_relative + 1e-12) {
            rose = true;
        }
        previous_relative = relative;
    }
    CHECK(rose);
    const te::InitialHedge large = te::PlanInitialHedge(52, 0, lots, 1);
    const te::InitialHedge small = te::PlanInitialHedge(0.52, 0, lots, 1);
    CHECK(std::abs(large.residual_delta) / 52.0 < std::abs(small.residual_delta) / 0.52);
}

void TestSignsAndPortfolio() {
    const te::PositionExposure short_call = One(-10, 100, 0.52, 0.02);
    CHECK(Near(short_call.delta, -520, 1e-9));
    const te::FuturesExposure futures = *te::ToFutures(short_call, 50);
    CHECK(Near(futures.delta, -10.4, 1e-12));
    const te::InitialHedge bought = te::PlanInitialHedge(futures.delta, 0, *te::MakeLotRules(1, 1), 2.5);
    CHECK(Near(bought.trade, 10, 1e-12));
    CHECK(Near(bought.residual_delta, -0.4, 1e-9));

    te::PositionExposure book;
    CHECK(te::AddExposure(book, [] {
        te::OptionExposure leg;
        leg.quantity = 5;
        leg.multiplier = 100;
        leg.delta = 0.20;
        leg.gamma = 0.01;
        return leg;
    }()));
    te::OptionExposure hedge_leg;
    hedge_leg.quantity = -5;
    hedge_leg.multiplier = 100;
    hedge_leg.delta = 0.20;
    hedge_leg.gamma = 0.01;
    CHECK(te::AddExposure(book, hedge_leg));
    CHECK(Near(book.delta, 0, 1e-12));
    CHECK(Near(book.gamma, 0, 1e-12));

    te::PositionExposure flat_gamma;
    te::OptionExposure up;
    up.quantity = 10;
    up.multiplier = 100;
    up.delta = 0.1;
    up.gamma = 0.02;
    te::OptionExposure down = up;
    down.gamma = -0.02;
    CHECK(te::AddExposure(flat_gamma, up));
    CHECK(te::AddExposure(flat_gamma, down));
    CHECK(Near(flat_gamma.gamma, 0, 1e-12));
    CHECK(flat_gamma.delta > 0.0);

    te::PositionExposure standard = One(10, 100, 0.52, 0.02, -6, 0.40, 0.03);
    te::FuturesBook market;
    market.forward = 100;
    market.multiplier = 50;
    market.quotes_fresh = true;
    te::FuturesTradeCost cost;
    cost.unit_cost = 0.05;
    cost.cost_per_contract = 2.5;
    const te::HedgeMultiplier multiplier = *te::MakeHedgeMultiplier(5);
    const te::DeltaThresholdBand band = *te::MakeDeltaThresholdBand(0.01, 100);
    const te::LotRules lots = *te::MakeLotRules(1, 1);
    te::DiscreteHedge classic;
    te::DiscreteHedge sticky;
    te::FillDiscreteHedge(te::DeltaHedgeModel::Standard, standard, 0, market, cost, multiplier, band, lots, classic);
    te::FillDiscreteHedge(te::DeltaHedgeModel::StickyMoneyness, standard, 0, market, cost, multiplier, band, lots,
                          sticky);
    CHECK(classic.status == te::DiscreteHedgeStatus::Valid);
    CHECK(sticky.status == te::DiscreteHedgeStatus::Valid);
    CHECK(Near(classic.gamma_in_futures, 0.4, 1e-12));
    CHECK(Near(sticky.gamma_in_futures, 0.6, 1e-12));
    CHECK(sticky.dynamic_delta_threshold > classic.dynamic_delta_threshold);
    CHECK(Near(classic.dynamic_delta_threshold / classic.gamma_in_futures,
               sticky.dynamic_delta_threshold / sticky.gamma_in_futures, 1e-9));

    standard.effective_ok = false;
    te::DiscreteHedge blind;
    te::FillDiscreteHedge(te::DeltaHedgeModel::StickyMoneyness, standard, 0, market, cost, multiplier, band, lots,
                          blind);
    CHECK(blind.status == te::DiscreteHedgeStatus::InvalidSmile);
    te::FillDiscreteHedge(te::DeltaHedgeModel::Standard, standard, 0, market, cost, multiplier, band, lots, classic);
    CHECK(classic.status == te::DiscreteHedgeStatus::Valid);

    market.quotes_fresh = false;
    te::FillDiscreteHedge(te::DeltaHedgeModel::Standard, standard, 0, market, cost, multiplier, band, lots, classic);
    CHECK(classic.status == te::DiscreteHedgeStatus::StaleMarketData);
    CHECK(!classic.should_hedge_theoretical);
    CHECK(!classic.should_hedge_executable);
    CHECK(classic.executable_hedge_trade == 0.0);
}

void TestNonFinite() {
    constexpr double kNan = std::numeric_limits<double>::quiet_NaN();
    te::OptionExposure leg;
    leg.quantity = kNan;
    leg.multiplier = 100;
    leg.delta = 0.5;
    leg.gamma = 0.02;
    te::PositionExposure total;
    CHECK(!te::AddExposure(total, leg));
    leg.quantity = 1;
    leg.multiplier = kNan;
    CHECK(!te::AddExposure(total, leg));
    CHECK(te::RoundFuturesHedge(kNan, *te::MakeLotRules(1, 1)).trade == 0.0);
    CHECK(te::PlanInitialHedge(kNan, 0, *te::MakeLotRules(1, 1), 1).status ==
          te::DiscreteHedgeStatus::InvalidInput);
    CHECK(te::PlanFinalHedge(std::numeric_limits<double>::infinity(), *te::MakeLotRules(1, 1), 1, false).status ==
          te::DiscreteHedgeStatus::InvalidInput);
    CHECK(te::BreakEvenWithBoundaryCosts(0, 1, -1, 1, 0.05, 0.2, 0, 0, 0, 1, 0.1).status ==
          te::DiscreteHedgeStatus::InvalidInput);
    const te::BoundaryBreakEven flat = te::BreakEvenWithBoundaryCosts(100, -20, 6000, -0.4, 0.05, 0.2, 0, 0, 0, 1,
                                                                      0.1);
    CHECK(flat.status == te::DiscreteHedgeStatus::Valid);
    CHECK(!flat.break_even_rv);
}

}  // namespace

int main() {
    TestMultipliers();
    TestRounding();
    TestCost();
    TestLotAndThreshold();
    TestOpenAndClose();
    TestPositionSize();
    TestSignsAndPortfolio();
    TestNonFinite();
    if (g_failures != 0) {
        std::cerr << g_failures << " check(s) failed\n";
        return 1;
    }
    std::cout << "ok\n";
    return 0;
}
