#include "strategy/gamma_scalping/break_even.hpp"
#include "strategy/gamma_scalping/dynamic_hedge.hpp"
#include "strategy/gamma_scalping/gamma_score.hpp"

#include <cmath>
#include <iostream>
#include <limits>
#include <optional>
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

struct Spec {
    te::DeltaHedgeModel model = te::DeltaHedgeModel::Standard;
    double forward = 100;
    double gamma = 0.02;
    double delta = 0;
    double hedge_position = 0;
    double unit = 0.05;
    double multiplier = 5;
    double min_threshold = 1e-8;
    double max_threshold = 1;
    std::optional<double> critical;
    bool fresh = true;
    bool model_ok = true;
};

te::DynamicHedge Eval(const Spec& spec) {
    te::DynamicHedgeView view;
    view.model = spec.model;
    view.forward = spec.forward;
    view.gamma = spec.gamma;
    view.delta = spec.delta;
    view.hedge_position = spec.hedge_position;
    view.hedge_unit_cost = spec.unit;
    view.critical_delta_threshold = spec.critical;
    view.quotes_fresh = spec.fresh;
    view.model_ok = spec.model_ok;
    const std::optional<te::DeltaThresholdBand> band =
        te::MakeDeltaThresholdBand(spec.min_threshold, spec.max_threshold);
    const std::optional<te::HedgeMultiplier> multiplier = te::MakeHedgeMultiplier(spec.multiplier);
    te::DynamicHedge out;
    if (!band || !multiplier) {
        out.status = te::DynamicHedgeStatus::InvalidInput;
        return out;
    }
    te::FillDynamicHedge(view, *band, *multiplier, out);
    return out;
}

void TestBasic() {
    const te::DynamicHedge row = Eval(Spec{});
    CHECK(row.status == te::DynamicHedgeStatus::Valid);
    CHECK(!row.is_min_threshold_applied);
    CHECK(!row.is_max_threshold_applied);
    CHECK(!row.is_below_critical_threshold);
    CHECK(Near(row.critical_delta_threshold, 0.002, 1e-12));
    CHECK(Near(row.raw_delta_threshold, 0.01, 1e-12));
    CHECK(Near(row.dynamic_delta_threshold, 0.01, 1e-12));
    CHECK(row.actual_threshold_multiplier && Near(*row.actual_threshold_multiplier, 5, 1e-12));
    CHECK(row.hedge_price_threshold && Near(*row.hedge_price_threshold, 0.5, 1e-12));
    CHECK(row.hedge_relative_price_threshold && Near(*row.hedge_relative_price_threshold, 0.005, 1e-12));
    CHECK(row.hedge_price_threshold_bps && Near(*row.hedge_price_threshold_bps, 50, 1e-9));
    CHECK(row.hedge_cost_ratio && Near(*row.hedge_cost_ratio, 0.2, 1e-12));
    CHECK(row.gamma_retention_factor && Near(*row.gamma_retention_factor, 0.8, 1e-12));
    CHECK(Near(row.residual_delta_rms, 0.01 / std::sqrt(6.0), 1e-12));
    CHECK(Near(row.residual_delta_rms, 0.0040824829, 1e-10));
    CHECK(Near(row.max_residual_delta, 0.01, 1e-12));
    CHECK(Near(*row.hedge_price_threshold, 2.0 * 5.0 * 0.05, 1e-12));
}

void TestMultipliers() {
    struct Want {
        double multiplier;
        double threshold;
        double price;
        double retention;
        double rms;
    };
    const Want table[] = {
        {1.5, 0.003, 0.15, 1.0 / 3.0, 0.001225}, {2, 0.004, 0.20, 0.50, 0.001633},
        {3, 0.006, 0.30, 2.0 / 3.0, 0.002449},   {5, 0.010, 0.50, 0.80, 0.004082},
        {10, 0.020, 1.00, 0.90, 0.008165},       {20, 0.040, 2.00, 0.95, 0.016330},
    };
    Spec spec;
    double previous_rms = 0;
    double previous_ratio = 1;
    for (const Want& want : table) {
        spec.multiplier = want.multiplier;
        const te::DynamicHedge row = Eval(spec);
        CHECK(row.status == te::DynamicHedgeStatus::Valid);
        CHECK(!row.is_min_threshold_applied);
        CHECK(!row.is_max_threshold_applied);
        CHECK(Near(row.dynamic_delta_threshold, want.threshold, 1e-12));
        CHECK(row.hedge_price_threshold && Near(*row.hedge_price_threshold, want.price, 1e-12));
        CHECK(row.gamma_retention_factor && Near(*row.gamma_retention_factor, want.retention, 1e-12));
        CHECK(row.hedge_cost_ratio && Near(*row.hedge_cost_ratio, 1.0 - want.retention, 1e-12));
        CHECK(Near(row.residual_delta_rms, want.threshold / std::sqrt(6.0), 1e-12));
        CHECK(Near(row.residual_delta_rms, want.rms, 5e-7));
        CHECK(row.residual_delta_rms > previous_rms);
        CHECK(*row.hedge_cost_ratio < previous_ratio);
        previous_rms = row.residual_delta_rms;
        previous_ratio = *row.hedge_cost_ratio;
    }
    CHECK(te::MakeHedgeMultiplier(1.0));
    CHECK(!te::MakeHedgeMultiplier(0.5));
    spec.multiplier = 1;
    const te::DynamicHedge edge = Eval(spec);
    CHECK(edge.status == te::DynamicHedgeStatus::Valid);
    CHECK(edge.is_below_critical_threshold);
    CHECK(edge.gamma_retention_factor && Near(*edge.gamma_retention_factor, 0.0, 1e-12));
    CHECK(Near(edge.dynamic_delta_threshold, edge.critical_delta_threshold, 1e-12));
}

void TestUnitCost() {
    struct Want {
        double unit;
        double threshold;
        double price;
    };
    const Want table[] = {
        {0.01, 0.002, 0.10}, {0.025, 0.005, 0.25}, {0.05, 0.010, 0.50},
        {0.10, 0.020, 1.00}, {0.20, 0.040, 2.00},
    };
    Spec spec;
    double previous = 0;
    for (const Want& want : table) {
        spec.unit = want.unit;
        const te::DynamicHedge row = Eval(spec);
        CHECK(row.status == te::DynamicHedgeStatus::Valid);
        CHECK(Near(row.dynamic_delta_threshold, want.threshold, 1e-12));
        CHECK(row.hedge_price_threshold && Near(*row.hedge_price_threshold, want.price, 1e-12));
        CHECK(row.gamma_retention_factor && Near(*row.gamma_retention_factor, 0.8, 1e-12));
        CHECK(row.dynamic_delta_threshold > previous);
        previous = row.dynamic_delta_threshold;
    }
}

void TestGammas() {
    Spec standard;
    Spec effective = standard;
    effective.model = te::DeltaHedgeModel::StickyMoneyness;
    effective.gamma = 0.03;
    const te::DynamicHedge classic = Eval(standard);
    const te::DynamicHedge sticky = Eval(effective);
    CHECK(Near(classic.critical_delta_threshold, 0.002, 1e-12));
    CHECK(Near(sticky.critical_delta_threshold, 0.003, 1e-12));
    CHECK(Near(classic.dynamic_delta_threshold, 0.010, 1e-12));
    CHECK(Near(sticky.dynamic_delta_threshold, 0.015, 1e-12));
    CHECK(classic.hedge_price_threshold && sticky.hedge_price_threshold);
    CHECK(Near(*classic.hedge_price_threshold, 0.50, 1e-12));
    CHECK(Near(*sticky.hedge_price_threshold, *classic.hedge_price_threshold, 1e-12));
    CHECK(classic.hedge_cost_ratio && Near(*classic.hedge_cost_ratio, 0.20, 1e-12));
    CHECK(sticky.hedge_cost_ratio && Near(*sticky.hedge_cost_ratio, 0.20, 1e-12));
    CHECK(classic.gamma_retention_factor && Near(*classic.gamma_retention_factor, 0.80, 1e-12));
    CHECK(sticky.gamma_retention_factor && Near(*sticky.gamma_retention_factor, 0.80, 1e-12));
}

void TestSignal() {
    Spec spec;
    spec.delta = 0.52;
    spec.hedge_position = -0.50;
    const te::DynamicHedge row = Eval(spec);
    CHECK(row.status == te::DynamicHedgeStatus::Valid);
    CHECK(Near(row.dynamic_delta_threshold, 0.01, 1e-12));
    CHECK(Near(row.net_delta, 0.02, 1e-12));
    CHECK(row.should_hedge);
    CHECK(Near(row.target_hedge_trade, -0.02, 1e-12));
    CHECK(Near(row.estimated_hedge_trade_cost, 0.001, 1e-12));
    const double booked = spec.hedge_position + row.target_hedge_trade;
    CHECK(Near(booked, -0.52, 1e-12));
    CHECK(Near(spec.delta + booked, 0.0, 1e-12));

    struct Want {
        double net;
        bool hedge;
        double trade;
    };
    const Want table[] = {
        {0.005, false, 0}, {0.010, true, -0.010}, {0.020, true, -0.020}, {-0.020, true, 0.020}, {0.0, false, 0},
    };
    for (const Want& want : table) {
        spec.delta = want.net;
        spec.hedge_position = 0;
        const te::DynamicHedge signal = Eval(spec);
        CHECK(signal.should_hedge == want.hedge);
        CHECK(Near(signal.target_hedge_trade, want.trade, 1e-12));
        if (!want.hedge) {
            CHECK(signal.target_hedge_trade == 0.0);
            CHECK(signal.estimated_hedge_trade_cost == 0.0);
        } else {
            CHECK(Near(signal.net_delta + signal.target_hedge_trade, 0.0, 1e-15));
            CHECK(signal.target_hedge_trade > 0.0 || want.net > 0.0);
        }
    }
}

void TestClamp() {
    Spec spec;
    spec.min_threshold = 0.02;
    spec.max_threshold = 0.10;
    const te::DynamicHedge raised = Eval(spec);
    CHECK(raised.status == te::DynamicHedgeStatus::Valid);
    CHECK(Near(raised.raw_delta_threshold, 0.01, 1e-12));
    CHECK(Near(raised.dynamic_delta_threshold, 0.02, 1e-12));
    CHECK(raised.is_min_threshold_applied);
    CHECK(!raised.is_max_threshold_applied);
    CHECK(raised.actual_threshold_multiplier && Near(*raised.actual_threshold_multiplier, 10, 1e-12));
    CHECK(raised.hedge_cost_ratio && Near(*raised.hedge_cost_ratio, 0.1, 1e-12));
    CHECK(raised.gamma_retention_factor && Near(*raised.gamma_retention_factor, 0.9, 1e-12));

    spec.min_threshold = 0.001;
    spec.max_threshold = 0.005;
    const te::DynamicHedge capped = Eval(spec);
    CHECK(capped.status == te::DynamicHedgeStatus::Valid);
    CHECK(Near(capped.dynamic_delta_threshold, 0.005, 1e-12));
    CHECK(capped.is_max_threshold_applied);
    CHECK(!capped.is_below_critical_threshold);
    CHECK(capped.actual_threshold_multiplier && Near(*capped.actual_threshold_multiplier, 2.5, 1e-12));
    CHECK(capped.hedge_cost_ratio && Near(*capped.hedge_cost_ratio, 0.4, 1e-12));
    CHECK(capped.gamma_retention_factor && Near(*capped.gamma_retention_factor, 0.6, 1e-12));

    spec.min_threshold = 0.0005;
    spec.max_threshold = 0.001;
    const te::DynamicHedge blocked = Eval(spec);
    CHECK(blocked.status == te::DynamicHedgeStatus::Valid);
    CHECK(Near(blocked.dynamic_delta_threshold, 0.001, 1e-12));
    CHECK(blocked.is_max_threshold_applied);
    CHECK(blocked.is_below_critical_threshold);
    CHECK(blocked.gamma_retention_factor && Near(*blocked.gamma_retention_factor, -1.0, 1e-12));

    te::TotalBreakEvenMarket market;
    market.forward = 100;
    market.theta = -6;
    market.option_round_trip = 0.22;
    market.hedge_unit_cost = 0.05;
    market.quotes_ok = true;
    te::TotalBreakEvenModel model;
    model.gamma = 0.02;
    model.break_even_rv = std::sqrt(0.06);
    const te::HoldingHorizon week = *te::MakeHoldingHorizon(7.0 * 86400.0);
    te::TotalBreakEven priced;
    te::FillTotalBreakEven(market, model, std::sqrt(0.174714285714), blocked.dynamic_delta_threshold, week, 1,
                           priced);
    CHECK(priced.status == te::TotalBreakEvenStatus::HedgeCostsExceedGammaIncome);
    CHECK(!priced.break_even_rv_total);
}

void TestBreakEven() {
    const te::DynamicHedge hedge = Eval(Spec{});
    CHECK(Near(hedge.dynamic_delta_threshold, 0.01, 1e-12));
    CHECK(hedge.gamma_retention_factor && Near(*hedge.gamma_retention_factor, 0.8, 1e-12));

    te::StrikeAnalytics analytics;
    analytics.gamma = 0.02;
    CHECK(te::FillGammaScores(analytics, 100, -6, 1e-12, false));
    const te::TradeCost cost = te::MakeTradeCost(2.90, 3.10, 0.01, true);
    CHECK(cost.round_trip && Near(*cost.round_trip, 0.22, 1e-12));
    const te::HoldingHorizon week = *te::MakeHoldingHorizon(7.0 * 86400.0);
    te::HorizonCost horizon;
    te::FillCostBreakEven(analytics, 100, -6, 1, cost, week, horizon);
    const double inside = 2.0 * (6.0 + 0.22 / (7.0 / 365.0)) / (0.02 * 100.0 * 100.0);
    CHECK(horizon.break_even_rv_with_costs && Near(*horizon.break_even_rv_with_costs, std::sqrt(inside), 1e-12));
    CHECK(Near(*horizon.break_even_rv_with_costs, std::sqrt(0.174714285714), 1e-12));

    te::TotalBreakEvenMarket market;
    market.forward = 100;
    market.theta = -6;
    market.option_round_trip = *cost.round_trip;
    market.hedge_unit_cost = 0.05;
    market.quotes_ok = true;
    te::TotalBreakEvenModel model;
    model.gamma = 0.02;
    model.break_even_rv = analytics.break_even_rv;
    te::TotalBreakEven linked;
    te::FillTotalBreakEven(market, model, horizon.break_even_rv_with_costs, hedge.dynamic_delta_threshold, week, 1,
                           linked);
    te::TotalBreakEven fixed;
    te::FillTotalBreakEven(market, model, horizon.break_even_rv_with_costs, 0.01, week, 1, fixed);
    CHECK(linked.status == te::TotalBreakEvenStatus::Valid);
    CHECK(fixed.status == te::TotalBreakEvenStatus::Valid);
    CHECK(linked.break_even_rv_total && fixed.break_even_rv_total);
    CHECK(Near(*linked.break_even_rv_total, *fixed.break_even_rv_total, 1e-12));
    CHECK(Near(*linked.break_even_rv_total, std::sqrt(0.218392857143), 1e-12));
    CHECK(Near(*linked.break_even_rv_total * 100.0, 46.73, 0.005));
    CHECK(linked.gamma_retention_factor && Near(*linked.gamma_retention_factor, 0.8, 1e-12));
}

void TestProperties() {
    Spec base;
    const te::DynamicHedge first = Eval(base);
    Spec richer = base;
    richer.gamma = 0.04;
    const te::DynamicHedge doubled_gamma = Eval(richer);
    CHECK(Near(doubled_gamma.raw_delta_threshold, 2.0 * first.raw_delta_threshold, 1e-12));
    CHECK(Near(*doubled_gamma.hedge_price_threshold, *first.hedge_price_threshold, 1e-12));

    richer = base;
    richer.unit = 0.10;
    const te::DynamicHedge doubled_cost = Eval(richer);
    CHECK(Near(doubled_cost.raw_delta_threshold, 2.0 * first.raw_delta_threshold, 1e-12));
    CHECK(Near(*doubled_cost.hedge_price_threshold, 2.0 * *first.hedge_price_threshold, 1e-12));

    richer = base;
    richer.multiplier = 10;
    const te::DynamicHedge doubled_m = Eval(richer);
    CHECK(Near(doubled_m.raw_delta_threshold, 2.0 * first.raw_delta_threshold, 1e-12));

    Spec spec;
    spec.gamma = 0;
    spec.min_threshold = 0.001;
    spec.delta = 0.01;
    const te::DynamicHedge flat = Eval(spec);
    CHECK(flat.status == te::DynamicHedgeStatus::Valid);
    CHECK(flat.critical_delta_threshold == 0.0);
    CHECK(flat.raw_delta_threshold == 0.0);
    CHECK(Near(flat.dynamic_delta_threshold, 0.001, 1e-15));
    CHECK(flat.is_min_threshold_applied);
    CHECK(!flat.hedge_price_threshold);
    CHECK(!flat.hedge_relative_price_threshold);
    CHECK(!flat.hedge_price_threshold_bps);
    CHECK(!flat.hedge_cost_ratio);
    CHECK(!flat.gamma_retention_factor);
    CHECK(!flat.actual_threshold_multiplier);
    CHECK(flat.should_hedge);
    CHECK(Near(flat.target_hedge_trade, -0.01, 1e-15));

    spec = Spec{};
    spec.unit = 0;
    spec.min_threshold = 0.001;
    const te::DynamicHedge free = Eval(spec);
    CHECK(free.critical_delta_threshold == 0.0);
    CHECK(free.raw_delta_threshold == 0.0);
    CHECK(Near(free.dynamic_delta_threshold, 0.001, 1e-15));
    CHECK(free.hedge_cost_ratio && *free.hedge_cost_ratio == 0.0);
    CHECK(free.gamma_retention_factor && *free.gamma_retention_factor == 1.0);
    CHECK(!free.actual_threshold_multiplier);

    spec = Spec{};
    spec.gamma = -0.02;
    const te::DynamicHedge negative = Eval(spec);
    CHECK(negative.status == te::DynamicHedgeStatus::Valid);
    CHECK(Near(negative.dynamic_delta_threshold, 0.01, 1e-12));
    CHECK(negative.hedge_price_threshold && Near(*negative.hedge_price_threshold, 0.5, 1e-12));
    CHECK(!negative.hedge_cost_ratio);
    CHECK(!negative.gamma_retention_factor);

    spec = Spec{};
    spec.fresh = false;
    spec.delta = 0.6;
    spec.hedge_position = -0.5;
    const te::DynamicHedge stale = Eval(spec);
    CHECK(stale.status == te::DynamicHedgeStatus::StaleMarketData);
    CHECK(!stale.should_hedge);
    CHECK(stale.target_hedge_trade == 0.0);
    CHECK(Near(stale.dynamic_delta_threshold, 0.01, 1e-12));

    spec = Spec{};
    spec.model = te::DeltaHedgeModel::StickyMoneyness;
    spec.model_ok = false;
    CHECK(Eval(spec).status == te::DynamicHedgeStatus::InvalidSmile);
    spec.model = te::DeltaHedgeModel::Standard;
    spec.model_ok = false;
    CHECK(Eval(spec).status == te::DynamicHedgeStatus::Valid);

    spec = Spec{};
    spec.critical = 0.002;
    const te::DynamicHedge reused = Eval(spec);
    CHECK(Near(reused.critical_delta_threshold, 0.002, 1e-15));
    CHECK(Near(reused.dynamic_delta_threshold, 0.01, 1e-12));

    CHECK(!te::MakeDeltaThresholdBand(0, 0.1));
    CHECK(!te::MakeDeltaThresholdBand(0.2, 0.1));
    spec = Spec{};
    spec.forward = 0;
    CHECK(Eval(spec).status == te::DynamicHedgeStatus::InvalidInput);
    spec = Spec{};
    spec.unit = -0.01;
    CHECK(Eval(spec).status == te::DynamicHedgeStatus::InvalidInput);
}

void TestNonFinite() {
    constexpr double kNan = std::numeric_limits<double>::quiet_NaN();
    constexpr double kInf = std::numeric_limits<double>::infinity();
    CHECK(!te::MakeHedgeMultiplier(kNan));
    CHECK(!te::MakeHedgeMultiplier(kInf));
    CHECK(!te::MakeDeltaThresholdBand(kNan, 0.1));
    CHECK(!te::MakeDeltaThresholdBand(0.01, kInf));

    const te::DeltaThresholdBand band = *te::MakeDeltaThresholdBand(1e-8, 1);
    const te::HedgeMultiplier multiplier = *te::MakeHedgeMultiplier(5);
    te::DynamicHedgeView view;
    view.forward = 100;
    view.gamma = 0.02;
    view.delta = 0.1;
    view.hedge_unit_cost = 0.05;
    view.quotes_fresh = true;
    te::DynamicHedge row;

    view.forward = kNan;
    te::FillDynamicHedge(view, band, multiplier, row);
    CHECK(row.status == te::DynamicHedgeStatus::InvalidInput);
    CHECK(!row.should_hedge);
    view.forward = kInf;
    te::FillDynamicHedge(view, band, multiplier, row);
    CHECK(row.status == te::DynamicHedgeStatus::InvalidInput);

    view.forward = 100;
    view.gamma = kNan;
    te::FillDynamicHedge(view, band, multiplier, row);
    CHECK(row.status == te::DynamicHedgeStatus::InvalidInput);
    view.gamma = kInf;
    te::FillDynamicHedge(view, band, multiplier, row);
    CHECK(row.status == te::DynamicHedgeStatus::InvalidInput);
    view.gamma = 0.02;
    view.delta = kNan;
    te::FillDynamicHedge(view, band, multiplier, row);
    CHECK(row.status == te::DynamicHedgeStatus::InvalidInput);
    view.delta = 0.1;
    view.hedge_position = kInf;
    te::FillDynamicHedge(view, band, multiplier, row);
    CHECK(row.status == te::DynamicHedgeStatus::InvalidInput);
    view.hedge_position = 0;
    view.hedge_unit_cost = kNan;
    te::FillDynamicHedge(view, band, multiplier, row);
    CHECK(row.status == te::DynamicHedgeStatus::InvalidInput);
    view.hedge_unit_cost = 0.05;
    view.critical_delta_threshold = kNan;
    te::FillDynamicHedge(view, band, multiplier, row);
    CHECK(row.status == te::DynamicHedgeStatus::InvalidInput);
    CHECK(!row.should_hedge);
}

void TestGrid() {
    const std::vector<te::HedgeMultiplier> multipliers = te::MakeHedgeMultipliers(te::DefaultHedgeMultipliers());
    CHECK(multipliers.size() == 6);
    CHECK(multipliers.front().multiplier == 1.5);
    CHECK(multipliers.back().multiplier == 20);
    const te::DeltaThresholdBand band = *te::MakeDeltaThresholdBand(1e-8, 1);
    te::DynamicHedgeView view;
    view.forward = 100;
    view.gamma = 0.02;
    view.hedge_unit_cost = 0.05;
    view.quotes_fresh = true;
    std::vector<te::DynamicHedge> rows(multipliers.size());
    CHECK(te::FillDynamicHedgeGrid(view, band, multipliers, rows));
    for (std::size_t i = 0; i < rows.size(); ++i) {
        CHECK(rows[i].status == te::DynamicHedgeStatus::Valid);
        CHECK(rows[i].threshold_multiplier == multipliers[i].multiplier);
        if (i > 0) {
            CHECK(rows[i].dynamic_delta_threshold > rows[i - 1].dynamic_delta_threshold);
            CHECK(rows[i].residual_delta_rms > rows[i - 1].residual_delta_rms);
        }
    }
    CHECK(Near(rows[3].dynamic_delta_threshold, 0.01, 1e-12));
    te::DynamicHedge one;
    te::FillDynamicHedge(view, band, multipliers[3], one);
    CHECK(one.dynamic_delta_threshold == rows[3].dynamic_delta_threshold);

    rows[0].dynamic_delta_threshold = 123;
    CHECK(!te::FillDynamicHedgeGrid(view, band, multipliers,
                                    std::span<te::DynamicHedge>(rows.data(), rows.size() - 1)));
    CHECK(rows[0].dynamic_delta_threshold == 123);

    const double mixed[] = {2.0, 1.0, 0.5, 5.0};
    const std::vector<te::HedgeMultiplier> kept = te::MakeHedgeMultipliers(mixed);
    CHECK(kept.size() == 3);
    CHECK(kept[1].multiplier == 1.0);
}

}  // namespace

int main() {
    TestBasic();
    TestMultipliers();
    TestUnitCost();
    TestGammas();
    TestSignal();
    TestClamp();
    TestBreakEven();
    TestProperties();
    TestNonFinite();
    TestGrid();
    if (g_failures != 0) {
        std::cerr << g_failures << " check(s) failed\n";
        return 1;
    }
    std::cout << "ok\n";
    return 0;
}
