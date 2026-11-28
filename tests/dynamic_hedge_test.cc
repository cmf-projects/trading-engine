#include "strategy/dynamic_hedge.hpp"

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
    double gamma = 0.02;
    double delta = 0;
    double futures_position = 0;
    double unit = 0.05;
    double multiplier = 5;
    double min_threshold = 0.001;
    double max_threshold = 0.10;
    std::optional<double> with_costs;
    bool fresh = true;
    bool model_ok = true;
};

te::DynamicHedge Eval(const Spec& spec) {
    te::DynamicHedgeView view;
    view.model = spec.model;
    view.gamma = spec.gamma;
    view.delta = spec.delta;
    view.futures_position = spec.futures_position;
    view.hedge_unit_cost = spec.unit;
    view.break_even_rv_with_costs = spec.with_costs;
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
    CHECK(!row.min_threshold_applied);
    CHECK(!row.max_threshold_applied);
    CHECK(Near(row.critical_delta_threshold, 0.002, 1e-12));
    CHECK(Near(row.raw_delta_threshold, 0.01, 1e-12));
    CHECK(Near(row.applied_delta_threshold, 0.01, 1e-12));
    CHECK(row.hedge_price_threshold && Near(*row.hedge_price_threshold, 0.5, 1e-12));
    CHECK(row.hedge_cost_ratio && Near(*row.hedge_cost_ratio, 0.20, 1e-12));
    CHECK(row.gamma_retention_factor && Near(*row.gamma_retention_factor, 0.80, 1e-12));
    CHECK(Near(*row.hedge_cost_ratio + *row.gamma_retention_factor, 1.0, 1e-12));
    CHECK(Near(*row.hedge_price_threshold, 2.0 * 5.0 * 0.05, 1e-12));
}

void TestMultipliers() {
    struct Want {
        double multiplier;
        double threshold;
        double price;
        double ratio;
    };
    const Want table[] = {
        {1.25, 0.0025, 0.125, 0.80}, {1.5, 0.003, 0.15, 1.0 / 1.5}, {2, 0.004, 0.20, 0.50},
        {3, 0.006, 0.30, 1.0 / 3.0}, {5, 0.010, 0.50, 0.20},         {10, 0.020, 1.00, 0.10},
        {20, 0.040, 2.00, 0.05},
    };
    Spec spec;
    spec.min_threshold = 1e-8;
    spec.max_threshold = 1;
    for (const Want& want : table) {
        spec.multiplier = want.multiplier;
        const te::DynamicHedge row = Eval(spec);
        CHECK(row.status == te::DynamicHedgeStatus::Valid);
        CHECK(!row.min_threshold_applied);
        CHECK(!row.max_threshold_applied);
        CHECK(Near(row.applied_delta_threshold, want.threshold, 1e-12));
        CHECK(row.hedge_price_threshold && Near(*row.hedge_price_threshold, want.price, 1e-12));
        CHECK(row.hedge_cost_ratio && Near(*row.hedge_cost_ratio, want.ratio, 1e-12));
        CHECK(row.gamma_retention_factor && Near(*row.gamma_retention_factor, 1.0 - want.ratio, 1e-12));
        CHECK(Near(*row.hedge_cost_ratio, 1.0 / want.multiplier, 1e-12));
    }
    CHECK(!te::MakeHedgeMultiplier(1.0));
    CHECK(!te::MakeHedgeMultiplier(0.5));
}

void TestUnitCost() {
    struct Want {
        double unit;
        double critical;
        double threshold;
        double price;
    };
    const Want table[] = {
        {0.01, 0.0004, 0.002, 0.10},
        {0.05, 0.0020, 0.010, 0.50},
        {0.10, 0.0040, 0.020, 1.00},
        {0.20, 0.0080, 0.040, 2.00},
    };
    Spec spec;
    spec.min_threshold = 1e-8;
    spec.max_threshold = 1;
    double previous = 0;
    for (const Want& want : table) {
        spec.unit = want.unit;
        const te::DynamicHedge row = Eval(spec);
        CHECK(row.status == te::DynamicHedgeStatus::Valid);
        CHECK(Near(row.critical_delta_threshold, want.critical, 1e-12));
        CHECK(Near(row.applied_delta_threshold, want.threshold, 1e-12));
        CHECK(row.hedge_price_threshold && Near(*row.hedge_price_threshold, want.price, 1e-12));
        CHECK(row.hedge_cost_ratio && Near(*row.hedge_cost_ratio, 0.20, 1e-12));
        CHECK(row.gamma_retention_factor && Near(*row.gamma_retention_factor, 0.80, 1e-12));
        CHECK(row.applied_delta_threshold > previous);
        previous = row.applied_delta_threshold;
    }
    spec.unit = 0.20;
    spec.max_threshold = 0.01;
    const te::DynamicHedge capped = Eval(spec);
    CHECK(capped.max_threshold_applied);
    CHECK(Near(capped.applied_delta_threshold, 0.01, 1e-12));
    CHECK(capped.applied_delta_threshold < 0.04);
}

void TestGamma() {
    const double gammas[] = {0.01, 0.02, 0.04, 0.08};
    const double thresholds[] = {0.005, 0.010, 0.020, 0.040};
    Spec spec;
    spec.min_threshold = 1e-8;
    spec.max_threshold = 1;
    for (int i = 0; i < 4; ++i) {
        spec.gamma = gammas[i];
        const te::DynamicHedge row = Eval(spec);
        CHECK(row.status == te::DynamicHedgeStatus::Valid);
        CHECK(Near(row.applied_delta_threshold, thresholds[i], 1e-12));
        CHECK(row.hedge_price_threshold && Near(*row.hedge_price_threshold, 0.50, 1e-12));
        CHECK(Near(*row.hedge_price_threshold, 2.0 * spec.multiplier * spec.unit, 1e-12));
    }
}

void TestClamp() {
    Spec spec;
    spec.max_threshold = 0.005;
    spec.with_costs = 0.40;
    const te::DynamicHedge row = Eval(spec);
    CHECK(row.status == te::DynamicHedgeStatus::Valid);
    CHECK(Near(row.raw_delta_threshold, 0.01, 1e-12));
    CHECK(Near(row.applied_delta_threshold, 0.005, 1e-12));
    CHECK(row.max_threshold_applied);
    CHECK(!row.min_threshold_applied);
    CHECK(row.hedge_price_threshold && Near(*row.hedge_price_threshold, 0.25, 1e-12));
    CHECK(row.hedge_cost_ratio && Near(*row.hedge_cost_ratio, 0.40, 1e-12));
    CHECK(row.gamma_retention_factor && Near(*row.gamma_retention_factor, 0.60, 1e-12));
    CHECK(row.break_even_rv_total && Near(*row.break_even_rv_total, 0.40 / std::sqrt(0.60), 1e-12));

    spec.max_threshold = 0.0015;
    spec.delta = 0.50;
    spec.futures_position = -0.50 + 0.002;
    const te::DynamicHedge conflict = Eval(spec);
    CHECK(conflict.status == te::DynamicHedgeStatus::RiskCostConflict);
    CHECK(Near(conflict.applied_delta_threshold, 0.0015, 1e-12));
    CHECK(conflict.hedge_cost_ratio && Near(*conflict.hedge_cost_ratio, 1.333333, 1e-6));
    CHECK(conflict.gamma_retention_factor && Near(*conflict.gamma_retention_factor, -0.333333, 1e-6));
    CHECK(!conflict.break_even_rv_total);
    CHECK(conflict.hedge_required);
    CHECK(Near(conflict.residual_delta + conflict.hedge_quantity, 0.0, 1e-15));
}

void TestSignal() {
    struct Want {
        double delta;
        double position;
        double residual;
        bool required;
        double quantity;
    };
    const Want table[] = {
        {0.500, -0.500, 0.000, false, 0},  {0.505, -0.500, 0.005, false, 0},
        {0.510, -0.500, 0.010, true, -0.010}, {0.515, -0.500, 0.015, true, -0.015},
        {0.485, -0.500, -0.015, true, 0.015},
    };
    Spec spec;
    for (const Want& want : table) {
        spec.delta = want.delta;
        spec.futures_position = want.position;
        const te::DynamicHedge row = Eval(spec);
        CHECK(row.status == te::DynamicHedgeStatus::Valid);
        CHECK(Near(row.applied_delta_threshold, 0.01, 1e-12));
        CHECK(Near(row.residual_delta, want.residual, 1e-12));
        CHECK(row.hedge_required == want.required);
        CHECK(Near(row.hedge_quantity, want.quantity, 1e-12));
        if (!want.required) {
            CHECK(row.hedge_quantity == 0.0);
        } else {
            CHECK(Near(row.residual_delta + row.hedge_quantity, 0.0, 1e-15));
        }
    }

    spec.delta = 0.508;
    spec.futures_position = -0.500;
    spec.multiplier = 5;
    const te::DynamicHedge wide = Eval(spec);
    CHECK(!wide.hedge_required);
    spec.multiplier = 2;
    const te::DynamicHedge tight = Eval(spec);
    CHECK(tight.hedge_required);
    CHECK(Near(tight.residual_delta, wide.residual_delta, 0.0));
}

void TestBreakEven() {
    struct Want {
        double multiplier;
        double percent;
    };
    const Want table[] = {
        {1.25, 89.4427}, {1.5, 69.2820}, {2, 56.5685}, {3, 48.9898},
        {5, 44.7214},    {10, 42.1637},  {20, 41.0391},
    };
    Spec spec;
    spec.min_threshold = 1e-8;
    spec.max_threshold = 1;
    spec.with_costs = 0.40;
    double previous = 1e9;
    for (const Want& want : table) {
        spec.multiplier = want.multiplier;
        const te::DynamicHedge row = Eval(spec);
        const double retention = 1.0 - 1.0 / want.multiplier;
        const double rv = 0.40 / std::sqrt(retention);
        CHECK(row.status == te::DynamicHedgeStatus::Valid);
        CHECK(row.break_even_rv_total && Near(*row.break_even_rv_total, rv, 1e-12));
        CHECK(Near(*row.break_even_rv_total * 100.0, want.percent, 5e-4));
        CHECK(*row.break_even_rv_total < previous);
        previous = *row.break_even_rv_total;
    }
}

void TestEdges() {
    Spec spec;
    spec.gamma = 0;
    spec.min_threshold = 0.001;
    spec.delta = 0.01;
    spec.futures_position = 0;
    const te::DynamicHedge flat = Eval(spec);
    CHECK(flat.status == te::DynamicHedgeStatus::Valid);
    CHECK(flat.critical_delta_threshold == 0.0);
    CHECK(flat.raw_delta_threshold == 0.0);
    CHECK(Near(flat.applied_delta_threshold, 0.001, 1e-15));
    CHECK(flat.min_threshold_applied);
    CHECK(!flat.hedge_price_threshold);
    CHECK(!flat.hedge_cost_ratio);
    CHECK(!flat.gamma_retention_factor);
    CHECK(!flat.break_even_rv_total);
    CHECK(flat.hedge_required);
    CHECK(Near(flat.hedge_quantity, -0.01, 1e-15));

    spec = Spec{};
    spec.unit = 0;
    spec.with_costs = 0.40;
    spec.min_threshold = 0.001;
    const te::DynamicHedge free = Eval(spec);
    CHECK(free.status == te::DynamicHedgeStatus::Valid);
    CHECK(free.critical_delta_threshold == 0.0);
    CHECK(free.raw_delta_threshold == 0.0);
    CHECK(Near(free.applied_delta_threshold, 0.001, 1e-15));
    CHECK(free.hedge_cost_ratio && *free.hedge_cost_ratio == 0.0);
    CHECK(free.gamma_retention_factor && *free.gamma_retention_factor == 1.0);
    CHECK(free.hedge_price_threshold && Near(*free.hedge_price_threshold, 0.001 / 0.02, 1e-12));
    CHECK(free.break_even_rv_total && Near(*free.break_even_rv_total, 0.40, 1e-12));

    spec = Spec{};
    spec.gamma = -0.02;
    spec.with_costs = 0.40;
    spec.min_threshold = 1e-8;
    spec.max_threshold = 1;
    const te::DynamicHedge negative = Eval(spec);
    CHECK(negative.status == te::DynamicHedgeStatus::Valid);
    CHECK(Near(negative.critical_delta_threshold, 0.002, 1e-12));
    CHECK(Near(negative.applied_delta_threshold, 0.01, 1e-12));
    CHECK(negative.hedge_price_threshold && Near(*negative.hedge_price_threshold, 0.5, 1e-12));
    CHECK(!negative.hedge_cost_ratio);
    CHECK(!negative.gamma_retention_factor);
    CHECK(!negative.break_even_rv_total);

    spec = Spec{};
    spec.fresh = false;
    spec.delta = 0.6;
    spec.futures_position = -0.5;
    const te::DynamicHedge stale = Eval(spec);
    CHECK(stale.status == te::DynamicHedgeStatus::StaleMarketData);
    CHECK(!stale.hedge_required);
    CHECK(stale.hedge_quantity == 0.0);
    CHECK(Near(stale.applied_delta_threshold, 0.01, 1e-12));

    spec = Spec{};
    spec.model = te::DeltaHedgeModel::StickyMoneyness;
    spec.model_ok = false;
    spec.delta = 0.6;
    const te::DynamicHedge blind = Eval(spec);
    CHECK(blind.status == te::DynamicHedgeStatus::InvalidSmile);
    CHECK(!blind.hedge_required);
    CHECK(!blind.hedge_price_threshold);

    spec.model = te::DeltaHedgeModel::Standard;
    spec.model_ok = false;
    CHECK(Eval(spec).status == te::DynamicHedgeStatus::Valid);

    CHECK(!te::MakeDeltaThresholdBand(0, 0.1));
    CHECK(!te::MakeDeltaThresholdBand(0.2, 0.1));
    CHECK(!te::MakeDeltaThresholdBand(-0.01, 0.1));
    spec = Spec{};
    spec.min_threshold = 0;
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

    const te::DeltaThresholdBand band = *te::MakeDeltaThresholdBand(0.001, 0.1);
    const te::HedgeMultiplier multiplier = *te::MakeHedgeMultiplier(5);
    te::DynamicHedgeView view;
    view.gamma = 0.02;
    view.delta = 0.1;
    view.futures_position = 0;
    view.hedge_unit_cost = 0.05;
    view.quotes_fresh = true;
    te::DynamicHedge row;

    view.gamma = kNan;
    te::FillDynamicHedge(view, band, multiplier, row);
    CHECK(row.status == te::DynamicHedgeStatus::InvalidInput);
    CHECK(!row.hedge_required);
    view.gamma = kInf;
    te::FillDynamicHedge(view, band, multiplier, row);
    CHECK(row.status == te::DynamicHedgeStatus::InvalidInput);

    view.gamma = 0.02;
    view.delta = kNan;
    te::FillDynamicHedge(view, band, multiplier, row);
    CHECK(row.status == te::DynamicHedgeStatus::InvalidInput);
    view.delta = 0.1;
    view.futures_position = kInf;
    te::FillDynamicHedge(view, band, multiplier, row);
    CHECK(row.status == te::DynamicHedgeStatus::InvalidInput);
    view.futures_position = 0;
    view.hedge_unit_cost = kNan;
    te::FillDynamicHedge(view, band, multiplier, row);
    CHECK(row.status == te::DynamicHedgeStatus::InvalidInput);
    view.hedge_unit_cost = 0.05;
    view.break_even_rv_with_costs = kNan;
    te::FillDynamicHedge(view, band, multiplier, row);
    CHECK(row.status == te::DynamicHedgeStatus::InvalidInput);
    CHECK(!row.break_even_rv_total);
}

void TestGrid() {
    const std::vector<te::HedgeMultiplier> multipliers = te::MakeHedgeMultipliers(te::DefaultHedgeMultipliers());
    CHECK(multipliers.size() == 7);
    CHECK(multipliers.front().multiplier == 1.25);
    CHECK(multipliers.back().multiplier == 20);
    const te::DeltaThresholdBand band = *te::MakeDeltaThresholdBand(1e-8, 1);
    te::DynamicHedgeView view;
    view.gamma = 0.02;
    view.delta = 0;
    view.hedge_unit_cost = 0.05;
    view.break_even_rv_with_costs = 0.40;
    view.quotes_fresh = true;
    std::vector<te::DynamicHedge> rows(multipliers.size());
    CHECK(te::FillDynamicHedgeGrid(view, band, multipliers, rows));
    double best = 1e9;
    std::size_t best_at = 0;
    for (std::size_t i = 0; i < rows.size(); ++i) {
        CHECK(rows[i].status == te::DynamicHedgeStatus::Valid);
        CHECK(rows[i].hedge_threshold_multiplier == multipliers[i].multiplier);
        CHECK(rows[i].break_even_rv_total);
        if (*rows[i].break_even_rv_total < best) {
            best = *rows[i].break_even_rv_total;
            best_at = i;
        }
    }
    CHECK(best_at == rows.size() - 1);
    CHECK(rows[4].hedge_threshold_multiplier == 5);
    CHECK(Near(rows[4].applied_delta_threshold, 0.01, 1e-12));

    te::DynamicHedge one;
    te::FillDynamicHedge(view, band, multipliers[4], one);
    CHECK(*one.break_even_rv_total == *rows[4].break_even_rv_total);

    rows[0].applied_delta_threshold = 123;
    CHECK(!te::FillDynamicHedgeGrid(view, band, multipliers, std::span<te::DynamicHedge>(rows.data(), rows.size() - 1)));
    CHECK(rows[0].applied_delta_threshold == 123);

    const double mixed[] = {2.0, 1.0, 5.0};
    CHECK(te::MakeHedgeMultipliers(mixed).size() == 2);
}

}  // namespace

int main() {
    TestBasic();
    TestMultipliers();
    TestUnitCost();
    TestGamma();
    TestClamp();
    TestSignal();
    TestBreakEven();
    TestEdges();
    TestNonFinite();
    TestGrid();
    if (g_failures != 0) {
        std::cerr << g_failures << " check(s) failed\n";
        return 1;
    }
    std::cout << "ok\n";
    return 0;
}
