#include "strategy/gamma_scalping/black76.hpp"
#include "strategy/gamma_scalping/break_even.hpp"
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

constexpr double kWeek = 7.0 * 86400.0;

struct Spec {
    double forward = 100;
    double gamma = 0.02;
    double theta = -6;
    double round_trip = 0.22;
    double unit = 0.05;
    double threshold = 0.01;
    double seconds = kWeek;
    double expiry_years = 1;
    bool quotes_ok = true;
    bool model_ok = true;
    bool pass_previous = true;
};

double InsideWithCosts(const Spec& spec) {
    const double year = spec.seconds / te::kSecondsPerYear;
    return 2.0 * (std::abs(spec.theta) + spec.round_trip / year) / (spec.gamma * spec.forward * spec.forward);
}

double ExpectedPnL(const Spec& spec, double rv) {
    const double year = spec.seconds / te::kSecondsPerYear;
    const double variance = spec.forward * spec.forward * rv * rv * year;
    const double gamma_pnl = 0.5 * spec.gamma * variance;
    const double hedge = spec.unit * spec.gamma * spec.gamma * variance / spec.threshold;
    return gamma_pnl + spec.theta * year - spec.round_trip - hedge;
}

te::TotalBreakEven Eval(const Spec& spec) {
    te::TotalBreakEvenMarket market;
    market.forward = spec.forward;
    market.theta = spec.theta;
    market.option_round_trip = spec.round_trip;
    market.hedge_unit_cost = spec.unit;
    market.quotes_ok = spec.quotes_ok;

    te::TotalBreakEvenModel model;
    model.gamma = spec.gamma;
    model.model_ok = spec.model_ok;
    const bool priced = std::isfinite(spec.gamma) && spec.gamma > 0.0 && std::isfinite(spec.forward) &&
                        spec.forward > 0.0 && std::isfinite(spec.theta) && spec.theta < 0.0;
    if (priced) {
        model.break_even_rv =
            std::sqrt(2.0 * std::abs(spec.theta) / (spec.gamma * spec.forward * spec.forward));
    }

    te::HoldingHorizon horizon;
    if (const std::optional<te::HoldingHorizon> made = te::MakeHoldingHorizon(spec.seconds)) {
        horizon = *made;
    }
    std::optional<double> with_costs;
    if (spec.pass_previous && priced && std::isfinite(spec.round_trip) && spec.round_trip >= 0.0 &&
        std::isfinite(horizon.inv_year_fraction) && horizon.inv_year_fraction > 0.0) {
        const double inside = *model.break_even_rv * *model.break_even_rv +
                              2.0 * spec.round_trip * horizon.inv_year_fraction /
                                  (spec.gamma * spec.forward * spec.forward);
        if (std::isfinite(inside) && inside > 0.0) {
            with_costs = std::sqrt(inside);
        }
    }
    te::TotalBreakEven out;
    te::FillTotalBreakEven(market, model, with_costs, spec.threshold, horizon, spec.expiry_years, out);
    return out;
}

void TestBasic() {
    CHECK(te::kSecondsPerYear == 365.0 * 24.0 * 60.0 * 60.0);
    const Spec spec;
    const te::TotalBreakEven row = Eval(spec);
    CHECK(row.status == te::TotalBreakEvenStatus::Valid);
    CHECK(!row.unstable);
    CHECK(row.critical_delta_threshold && Near(*row.critical_delta_threshold, 0.002, 1e-12));
    CHECK(row.delta_threshold_multiplier && Near(*row.delta_threshold_multiplier, 5, 1e-9));
    CHECK(row.hedge_cost_ratio && Near(*row.hedge_cost_ratio, 0.2, 1e-12));
    CHECK(row.gamma_retention_factor && Near(*row.gamma_retention_factor, 0.8, 1e-12));
    CHECK(row.gamma_net_of_hedge_costs && Near(*row.gamma_net_of_hedge_costs, 0.016, 1e-12));
    CHECK(Near(*row.hedge_cost_ratio + *row.gamma_retention_factor, 1, 1e-12));

    const double inside = InsideWithCosts(spec);
    CHECK(Near(inside, 0.174714285714, 1e-12));
    const double total = std::sqrt(inside / 0.8);
    CHECK(row.break_even_rv_total && Near(*row.break_even_rv_total, total, 1e-12));
    CHECK(Near(*row.break_even_rv_total, std::sqrt(inside) / std::sqrt(0.8), 1e-12));
    CHECK(Near(*row.break_even_rv_total * 100.0, 46.73, 0.005));
    CHECK(row.hedge_rv_cost_premium &&
          Near(*row.hedge_rv_cost_premium, *row.break_even_rv_total - std::sqrt(inside), 1e-12));
    CHECK(row.total_rv_cost_premium &&
          Near(*row.total_rv_cost_premium, *row.break_even_rv_total - std::sqrt(0.06), 1e-12));
    CHECK(*row.break_even_rv_total + 1e-12 >= std::sqrt(inside));

    Spec direct_spec = spec;
    direct_spec.pass_previous = false;
    const te::TotalBreakEven direct = Eval(direct_spec);
    CHECK(direct.break_even_rv_total && Near(*direct.break_even_rv_total, *row.break_even_rv_total, 1e-12));
    CHECK(!direct.hedge_rv_cost_premium);
    CHECK(direct.total_rv_cost_premium);

    te::StrikeAnalytics analytics;
    analytics.gamma = 0.02;
    CHECK(te::FillGammaScores(analytics, 100, -6, 1e-12, false));
    CHECK(analytics.break_even_rv && Near(*analytics.break_even_rv, std::sqrt(0.06), 1e-12));
    const te::TradeCost cost = te::MakeTradeCost(2.90, 3.10, 0.01, true);
    CHECK(cost.round_trip && Near(*cost.round_trip, 0.22, 1e-12));
    const te::HoldingHorizon week = *te::MakeHoldingHorizon(kWeek);
    te::HorizonCost priced;
    te::FillCostBreakEven(analytics, 100, -6, 1, cost, week, priced);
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
    te::FillTotalBreakEven(market, model, priced.break_even_rv_with_costs, 0.01, week, 1, linked);
    CHECK(linked.status == te::TotalBreakEvenStatus::Valid);
    CHECK(linked.break_even_rv_total && Near(*linked.break_even_rv_total, *row.break_even_rv_total, 1e-12));
}

void TestThresholdTable() {
    const Spec base;
    const double inside = InsideWithCosts(base);
    struct Want {
        double threshold;
        double ratio;
        double retention;
        double percent;
        bool solved;
    };
    const Want table[] = {
        {0.001, 2.00, -1.00, 0, false}, {0.002, 1.00, 0.00, 0, false}, {0.004, 0.50, 0.50, 59.11, true},
        {0.005, 0.40, 0.60, 53.96, true}, {0.010, 0.20, 0.80, 46.73, true}, {0.020, 0.10, 0.90, 44.06, true},
        {0.050, 0.04, 0.96, 42.66, true}, {0.100, 0.02, 0.98, 42.22, true},
    };
    double previous = 1e9;
    for (const Want& want : table) {
        Spec spec = base;
        spec.threshold = want.threshold;
        const te::TotalBreakEven row = Eval(spec);
        CHECK(row.hedge_cost_ratio && Near(*row.hedge_cost_ratio, want.ratio, 1e-9));
        CHECK(row.gamma_retention_factor && Near(*row.gamma_retention_factor, want.retention, 1e-9));
        CHECK(Near(*row.hedge_cost_ratio + *row.gamma_retention_factor, 1, 1e-12));
        if (!want.solved) {
            CHECK(row.status == te::TotalBreakEvenStatus::HedgeCostsExceedGammaIncome);
            CHECK(!row.break_even_rv_total);
            continue;
        }
        CHECK(row.status == te::TotalBreakEvenStatus::Valid);
        const double rv = std::sqrt(inside / want.retention);
        CHECK(row.break_even_rv_total && Near(*row.break_even_rv_total, rv, 1e-12));
        CHECK(Near(*row.break_even_rv_total * 100.0, want.percent, 0.005));
        CHECK(*row.break_even_rv_total < previous);
        previous = *row.break_even_rv_total;
    }
}

void TestEffective() {
    Spec standard;
    Spec effective = standard;
    effective.gamma = 0.03;
    const te::TotalBreakEven classic = Eval(standard);
    const te::TotalBreakEven sticky = Eval(effective);
    CHECK(classic.critical_delta_threshold && Near(*classic.critical_delta_threshold, 0.002, 1e-12));
    CHECK(sticky.critical_delta_threshold && Near(*sticky.critical_delta_threshold, 0.003, 1e-12));
    CHECK(classic.hedge_cost_ratio && Near(*classic.hedge_cost_ratio, 0.20, 1e-12));
    CHECK(sticky.hedge_cost_ratio && Near(*sticky.hedge_cost_ratio, 0.30, 1e-12));
    CHECK(classic.gamma_retention_factor && Near(*classic.gamma_retention_factor, 0.80, 1e-12));
    CHECK(sticky.gamma_retention_factor && Near(*sticky.gamma_retention_factor, 0.70, 1e-12));
    CHECK(classic.gamma_net_of_hedge_costs && Near(*classic.gamma_net_of_hedge_costs, 0.016, 1e-12));
    CHECK(sticky.gamma_net_of_hedge_costs && Near(*sticky.gamma_net_of_hedge_costs, 0.021, 1e-12));
    CHECK(classic.break_even_rv_total && Near(*classic.break_even_rv_total * 100.0, 46.73, 0.005));
    CHECK(sticky.break_even_rv_total && Near(*sticky.break_even_rv_total * 100.0, 40.79, 0.005));
    CHECK(*sticky.hedge_cost_ratio > *classic.hedge_cost_ratio);
    CHECK(effective.gamma > standard.gamma);
    CHECK(*sticky.break_even_rv_total < *classic.break_even_rv_total);

    const te::TotalBreakEven matched = Eval(standard);
    CHECK(*matched.break_even_rv_total == *classic.break_even_rv_total);
    CHECK(*matched.gamma_net_of_hedge_costs == *classic.gamma_net_of_hedge_costs);
    CHECK(*matched.critical_delta_threshold == *classic.critical_delta_threshold);
}

void CheckPnL(const Spec& spec) {
    const te::TotalBreakEven row = Eval(spec);
    CHECK(row.status == te::TotalBreakEvenStatus::Valid);
    CHECK(row.break_even_rv_total);
    const double rv = *row.break_even_rv_total;
    CHECK(Near(ExpectedPnL(spec, rv), 0, 1e-9));
    CHECK(ExpectedPnL(spec, rv * 0.9) < 0.0);
    CHECK(ExpectedPnL(spec, rv * 1.1) > 0.0);
}

void TestPnL() {
    CheckPnL(Spec{});
    Spec effective;
    effective.gamma = 0.03;
    CheckPnL(effective);
    Spec wider;
    wider.threshold = 0.05;
    CheckPnL(wider);
}

void TestZeroCosts() {
    Spec hedge_free;
    hedge_free.unit = 0;
    const te::TotalBreakEven row = Eval(hedge_free);
    CHECK(row.status == te::TotalBreakEvenStatus::Valid);
    CHECK(row.critical_delta_threshold && *row.critical_delta_threshold == 0.0);
    CHECK(!row.delta_threshold_multiplier);
    CHECK(row.hedge_cost_ratio && *row.hedge_cost_ratio == 0.0);
    CHECK(row.gamma_retention_factor && *row.gamma_retention_factor == 1.0);
    CHECK(row.gamma_net_of_hedge_costs && *row.gamma_net_of_hedge_costs == hedge_free.gamma);
    CHECK(row.break_even_rv_total && Near(*row.break_even_rv_total, std::sqrt(InsideWithCosts(hedge_free)), 1e-12));
    CHECK(row.hedge_rv_cost_premium && Near(*row.hedge_rv_cost_premium, 0, 1e-12));

    Spec both = hedge_free;
    both.round_trip = 0;
    const te::TotalBreakEven bare = Eval(both);
    CHECK(bare.break_even_rv_total && Near(*bare.break_even_rv_total, std::sqrt(0.06), 1e-12));
    CHECK(bare.total_rv_cost_premium && Near(*bare.total_rv_cost_premium, 0, 1e-12));

    const te::Black76 contract{.forward = 100, .strike = 100, .vol = 0.25, .expiry = 0.5, .discount = 1};
    const te::Black76Greeks greeks = te::PriceGreeks(te::OptionRight::Call, contract);
    CHECK(greeks.theta < 0.0);
    CHECK(greeks.gamma > 0.0);
    te::StrikeAnalytics analytics;
    analytics.gamma = greeks.gamma;
    CHECK(te::FillGammaScores(analytics, contract.forward, greeks.theta, 1e-12, false));
    CHECK(analytics.break_even_rv && Near(*analytics.break_even_rv, contract.vol, 1e-6));
    const te::HoldingHorizon week = *te::MakeHoldingHorizon(kWeek);
    te::TotalBreakEvenMarket market;
    market.forward = contract.forward;
    market.theta = greeks.theta;
    market.option_round_trip = 0;
    market.hedge_unit_cost = 0;
    market.quotes_ok = true;
    te::TotalBreakEvenModel model;
    model.gamma = greeks.gamma;
    model.break_even_rv = analytics.break_even_rv;
    te::TotalBreakEven priced;
    te::FillTotalBreakEven(market, model, analytics.break_even_rv, 0.01, week, contract.expiry, priced);
    CHECK(priced.status == te::TotalBreakEvenStatus::Valid);
    CHECK(priced.break_even_rv_total && Near(*priced.break_even_rv_total, contract.vol, 1e-6));
}

void TestProperties() {
    const Spec base;
    const te::TotalBreakEven base_row = Eval(base);
    Spec richer = base;
    richer.unit = 0.08;
    CHECK(*Eval(richer).break_even_rv_total > *base_row.break_even_rv_total);
    Spec looser = base;
    looser.threshold = 0.02;
    CHECK(*Eval(looser).break_even_rv_total < *base_row.break_even_rv_total);
    Spec wide = base;
    wide.round_trip = 0.50;
    CHECK(*Eval(wide).break_even_rv_total > *base_row.break_even_rv_total);

    Spec day = base;
    day.seconds = 86400;
    Spec month = base;
    month.seconds = 30.0 * 86400.0;
    const te::TotalBreakEven day_row = Eval(day);
    const te::TotalBreakEven month_row = Eval(month);
    CHECK(*month_row.break_even_rv_total < *day_row.break_even_rv_total);
    CHECK(*month_row.hedge_cost_ratio == *day_row.hedge_cost_ratio);
    CHECK(*month_row.gamma_retention_factor == *day_row.gamma_retention_factor);
    const double floor = std::sqrt(0.06) / std::sqrt(*base_row.gamma_retention_factor);
    CHECK((*day_row.break_even_rv_total - floor) > (*month_row.break_even_rv_total - floor));

    const double critical = *base_row.critical_delta_threshold;
    double previous = 0;
    const double scales[] = {1.5, 1.1, 1.01};
    for (const double scale : scales) {
        Spec spec = base;
        spec.threshold = critical * scale;
        const te::TotalBreakEven row = Eval(spec);
        CHECK(row.status == te::TotalBreakEvenStatus::Valid);
        CHECK(row.break_even_rv_total && *row.break_even_rv_total > previous);
        previous = *row.break_even_rv_total;
    }
    CHECK(previous > 1.0);

    Spec thin = base;
    thin.threshold = critical / (1.0 - 0.1 * te::kBreakEvenRetentionUnstable);
    const te::TotalBreakEven close = Eval(thin);
    CHECK(close.status == te::TotalBreakEvenStatus::Valid);
    CHECK(close.unstable);
    CHECK(close.gamma_retention_factor && *close.gamma_retention_factor < te::kBreakEvenRetentionUnstable);
    CHECK(close.break_even_rv_total && *close.break_even_rv_total > previous);

    Spec low = base;
    low.gamma = 0.05;
    Spec high = base;
    high.gamma = 0.09;
    const te::TotalBreakEven low_row = Eval(low);
    const te::TotalBreakEven high_row = Eval(high);
    CHECK(*high_row.hedge_cost_ratio > *low_row.hedge_cost_ratio);
    CHECK(*high_row.break_even_rv_total > *low_row.break_even_rv_total);
}

void TestValidation() {
    Spec spec;
    spec.quotes_ok = false;
    CHECK(Eval(spec).status == te::TotalBreakEvenStatus::InvalidInput);
    spec = Spec{};
    spec.forward = 0;
    CHECK(Eval(spec).status == te::TotalBreakEvenStatus::InvalidInput);
    spec = Spec{};
    spec.theta = 0;
    CHECK(Eval(spec).status == te::TotalBreakEvenStatus::InvalidInput);
    spec.theta = 1;
    CHECK(Eval(spec).status == te::TotalBreakEvenStatus::InvalidInput);
    spec = Spec{};
    spec.round_trip = -0.01;
    CHECK(Eval(spec).status == te::TotalBreakEvenStatus::InvalidInput);
    spec = Spec{};
    spec.unit = -0.01;
    CHECK(Eval(spec).status == te::TotalBreakEvenStatus::InvalidInput);
    spec = Spec{};
    spec.threshold = 0;
    CHECK(Eval(spec).status == te::TotalBreakEvenStatus::InvalidInput);
    spec.threshold = -0.01;
    CHECK(Eval(spec).status == te::TotalBreakEvenStatus::InvalidInput);

    spec = Spec{};
    spec.gamma = 0;
    const te::TotalBreakEven flat = Eval(spec);
    CHECK(flat.status == te::TotalBreakEvenStatus::NonPositiveGamma);
    CHECK(!flat.break_even_rv_total);
    CHECK(!flat.critical_delta_threshold);
    spec.gamma = -0.02;
    CHECK(Eval(spec).status == te::TotalBreakEvenStatus::NonPositiveGamma);

    spec = Spec{};
    spec.model_ok = false;
    spec.seconds = 30.0 * 86400.0;
    spec.expiry_years = 7.0 / 365.0;
    const te::TotalBreakEven blind = Eval(spec);
    CHECK(blind.status == te::TotalBreakEvenStatus::InvalidSmile);
    CHECK(!blind.break_even_rv_total);
    CHECK(!blind.critical_delta_threshold);

    spec = Spec{};
    spec.seconds = 30.0 * 86400.0;
    spec.expiry_years = 7.0 / 365.0;
    const te::TotalBreakEven past = Eval(spec);
    CHECK(past.status == te::TotalBreakEvenStatus::InvalidHoldingPeriod);
    CHECK(past.holding_seconds == spec.seconds);
    CHECK(!past.break_even_rv_total);
    spec.seconds = kWeek;
    spec.expiry_years = 7.0 / 365.0;
    CHECK(Eval(spec).status == te::TotalBreakEvenStatus::Valid);
    spec.seconds = 0;
    CHECK(Eval(spec).status == te::TotalBreakEvenStatus::InvalidHoldingPeriod);
}

void TestNonFinite() {
    constexpr double kNan = std::numeric_limits<double>::quiet_NaN();
    constexpr double kInf = std::numeric_limits<double>::infinity();
    const te::HoldingHorizon week = *te::MakeHoldingHorizon(kWeek);
    te::TotalBreakEvenMarket market;
    market.forward = 100;
    market.theta = -6;
    market.option_round_trip = 0.22;
    market.hedge_unit_cost = 0.05;
    market.quotes_ok = true;
    te::TotalBreakEvenModel model;
    model.gamma = 0.02;
    model.break_even_rv = std::sqrt(0.06);
    te::TotalBreakEven row;

    te::TotalBreakEvenMarket bad = market;
    bad.forward = kNan;
    te::FillTotalBreakEven(bad, model, std::nullopt, 0.01, week, 1, row);
    CHECK(row.status == te::TotalBreakEvenStatus::InvalidInput);
    CHECK(!row.break_even_rv_total);
    bad.forward = kInf;
    te::FillTotalBreakEven(bad, model, std::nullopt, 0.01, week, 1, row);
    CHECK(row.status == te::TotalBreakEvenStatus::InvalidInput);

    bad = market;
    bad.theta = kNan;
    te::FillTotalBreakEven(bad, model, std::nullopt, 0.01, week, 1, row);
    CHECK(row.status == te::TotalBreakEvenStatus::InvalidInput);
    bad.theta = -kInf;
    te::FillTotalBreakEven(bad, model, std::nullopt, 0.01, week, 1, row);
    CHECK(row.status == te::TotalBreakEvenStatus::InvalidInput);
    bad = market;
    bad.option_round_trip = kInf;
    te::FillTotalBreakEven(bad, model, std::nullopt, 0.01, week, 1, row);
    CHECK(row.status == te::TotalBreakEvenStatus::InvalidInput);
    bad = market;
    bad.hedge_unit_cost = kNan;
    te::FillTotalBreakEven(bad, model, std::nullopt, 0.01, week, 1, row);
    CHECK(row.status == te::TotalBreakEvenStatus::InvalidInput);

    te::TotalBreakEvenModel bad_model = model;
    bad_model.gamma = kNan;
    te::FillTotalBreakEven(market, bad_model, std::nullopt, 0.01, week, 1, row);
    CHECK(row.status == te::TotalBreakEvenStatus::InvalidInput);
    CHECK(!row.break_even_rv_total);
    bad_model.gamma = kInf;
    te::FillTotalBreakEven(market, bad_model, std::nullopt, 0.01, week, 1, row);
    CHECK(row.status == te::TotalBreakEvenStatus::InvalidInput);
    bad_model = model;
    bad_model.break_even_rv = kNan;
    te::FillTotalBreakEven(market, bad_model, std::nullopt, 0.01, week, 1, row);
    CHECK(row.status == te::TotalBreakEvenStatus::InvalidInput);

    te::FillTotalBreakEven(market, model, kNan, 0.01, week, 1, row);
    CHECK(row.status == te::TotalBreakEvenStatus::InvalidInput);
    CHECK(!row.break_even_rv_total);
    te::FillTotalBreakEven(market, model, kInf, 0.01, week, 1, row);
    CHECK(row.status == te::TotalBreakEvenStatus::InvalidInput);
    te::FillTotalBreakEven(market, model, std::nullopt, kNan, week, 1, row);
    CHECK(row.status == te::TotalBreakEvenStatus::InvalidInput);
    te::FillTotalBreakEven(market, model, std::nullopt, kInf, week, 1, row);
    CHECK(row.status == te::TotalBreakEvenStatus::InvalidInput);

    te::HoldingHorizon bad_horizon = week;
    bad_horizon.year_fraction = kInf;
    te::FillTotalBreakEven(market, model, std::nullopt, 0.01, bad_horizon, 1, row);
    CHECK(row.status == te::TotalBreakEvenStatus::InvalidHoldingPeriod);
    CHECK(!row.break_even_rv_total);
    te::FillTotalBreakEven(market, model, std::nullopt, 0.01, week, kNan, row);
    CHECK(row.status == te::TotalBreakEvenStatus::InvalidHoldingPeriod);
}

void TestRank() {
    const double strikes[] = {90, 100, 110, 120, 130};
    const double gammas[] = {0.02, 0.03, 0.015, 0, 0.02};
    te::StrikeAnalytics rows[5];
    te::TotalBreakEven totals[5];
    for (int i = 0; i < 5; ++i) {
        rows[i].strike = strikes[i];
        rows[i].gamma = gammas[i];
        Spec spec;
        spec.gamma = gammas[i];
        if (i == 4) {
            spec.threshold = 0.001;
        }
        totals[i] = Eval(spec);
    }
    const std::vector<double> order = te::RankTotalBreakEven(rows, totals);
    CHECK(order.size() == 3);
    CHECK(order[0] == 100 && order[1] == 90 && order[2] == 110);
    CHECK(rows[0].strike == 90 && rows[1].strike == 100 && rows[2].strike == 110 && rows[3].strike == 120 &&
          rows[4].strike == 130);

    te::StrikeAnalytics tied[2];
    tied[0].strike = 90;
    tied[1].strike = 110;
    te::TotalBreakEven same[2];
    same[0] = Eval(Spec{});
    same[1] = same[0];
    const std::vector<double> tie = te::RankTotalBreakEven(tied, same);
    CHECK(tie.size() == 2 && tie[0] == 90 && tie[1] == 110);
    CHECK(te::RankTotalBreakEven(std::span<const te::StrikeAnalytics>(tied, 1), same).empty());
}

void TestGrid() {
    te::TotalBreakEvenMarket market;
    market.forward = 100;
    market.theta = -6;
    market.option_round_trip = 0.22;
    market.hedge_unit_cost = 0.05;
    market.quotes_ok = true;
    te::TotalBreakEvenModel model;
    model.gamma = 0.02;
    model.break_even_rv = std::sqrt(0.06);

    const te::HoldingHorizon horizons_raw[] = {*te::MakeHoldingHorizon(86400), *te::MakeHoldingHorizon(30.0 * 86400)};
    std::vector<std::optional<double>> costs(2);
    for (int i = 0; i < 2; ++i) {
        const double inside = *model.break_even_rv * *model.break_even_rv +
                              2.0 * market.option_round_trip * horizons_raw[i].inv_year_fraction /
                                  (model.gamma * market.forward * market.forward);
        costs[static_cast<std::size_t>(i)] = std::sqrt(inside);
    }
    const double thresholds[] = {0.01, 0.001};
    std::vector<te::TotalBreakEven> rows(4);
    CHECK(te::FillTotalBreakEvenGrid(market, model, horizons_raw, costs, thresholds, 14.0 / 365.0, rows));
    CHECK(rows[0].status == te::TotalBreakEvenStatus::Valid);
    CHECK(rows[0].holding_seconds == 86400);
    CHECK(rows[0].delta_threshold == 0.01);
    CHECK(rows[1].status == te::TotalBreakEvenStatus::HedgeCostsExceedGammaIncome);
    CHECK(!rows[1].break_even_rv_total);
    CHECK(rows[1].delta_threshold == 0.001);
    CHECK(rows[2].status == te::TotalBreakEvenStatus::InvalidHoldingPeriod);
    CHECK(rows[3].status == te::TotalBreakEvenStatus::InvalidHoldingPeriod);
    CHECK(!rows[2].break_even_rv_total);

    te::TotalBreakEven one;
    te::FillTotalBreakEven(market, model, costs[0], thresholds[0], horizons_raw[0], 14.0 / 365.0, one);
    CHECK(one.break_even_rv_total && *one.break_even_rv_total == *rows[0].break_even_rv_total);

    rows[0].break_even_rv_total = 123;
    CHECK(!te::FillTotalBreakEvenGrid(market, model, horizons_raw, costs, thresholds, 14.0 / 365.0,
                                      std::span<te::TotalBreakEven>(rows.data(), rows.size() - 1)));
    CHECK(rows[0].break_even_rv_total && *rows[0].break_even_rv_total == 123);

    std::span<te::TotalBreakEven> none;
    CHECK(te::FillTotalBreakEvenGrid(market, model, {}, {}, {}, 1, none));
}

}  // namespace

int main() {
    TestBasic();
    TestThresholdTable();
    TestEffective();
    TestPnL();
    TestZeroCosts();
    TestProperties();
    TestValidation();
    TestNonFinite();
    TestRank();
    TestGrid();
    if (g_failures != 0) {
        std::cerr << g_failures << " check(s) failed\n";
        return 1;
    }
    std::cout << "ok\n";
    return 0;
}
