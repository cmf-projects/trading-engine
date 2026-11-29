#include "strategy/gamma_scalping/hedge_cost.hpp"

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

struct Inputs {
    double forward = 100;
    double gamma = 0.02;
    double gamma_effective = 0.03;
    bool effective_ok = true;
    double rv = 0.30;
    double threshold = 0.02;
    double seconds = kWeek;
    double expiry_years = 1;
    double bid = 99.96;
    double ask = 100.04;
    double fee = 0.005;
    double slippage = 0.005;
    bool quotes_live = true;
};

te::HedgeCostEstimate Eval(const Inputs& in) {
    const te::FuturesHedgeMarket market =
        te::MakeFuturesHedgeMarket(in.forward, in.bid, in.ask, in.fee, in.slippage, in.quotes_live);
    const te::OptionHedgeGamma option = te::MakeOptionHedgeGamma(in.gamma, in.gamma_effective, in.effective_ok);
    const std::optional<te::HoldingHorizon> horizon = te::MakeHoldingHorizon(in.seconds);
    const std::optional<te::RealizedVolScenario> vol = te::MakeVolScenario(in.rv);
    const std::optional<te::DeltaThresholdScenario> band = te::MakeDeltaThreshold(in.threshold);
    te::HedgeCostEstimate row;
    if (!horizon || !vol || !band) {
        return row;
    }
    te::FillHedgeCost(option, market, *horizon, *vol, *band, in.expiry_years, row);
    return row;
}

double DirectCount(double forward, double gamma, double rv, double seconds, double threshold) {
    const double price_variance = forward * forward * rv * rv * (seconds / te::kSecondsPerYear);
    const double level = threshold / std::abs(gamma);
    return price_variance / (level * level);
}

double SimpleCost(double unit, double gamma, double forward, double rv, double seconds, double threshold) {
    const double year = seconds / te::kSecondsPerYear;
    return unit * gamma * gamma * forward * forward * rv * rv * year / threshold;
}

void TestUnitCost() {
    const te::FuturesHedgeMarket book = te::MakeFuturesHedgeMarket(100, 99.96, 100.04, 0.005, 0.005, true);
    CHECK(book.futures_spread && Near(*book.futures_spread, 0.08, 1e-12));
    CHECK(book.hedge_unit_cost && Near(*book.hedge_unit_cost, 0.05, 1e-12));
    CHECK(Near(book.forward_sq, 10000, 1e-9));

    const te::HedgeCostEstimate row = Eval({});
    CHECK(row.hedge_trade_cost && Near(*row.hedge_trade_cost, 0.001, 1e-12));
    CHECK(row.delta_threshold == 0.02);
}

void TestHedgeTable() {
    struct Want {
        double threshold;
        double price;
        double count;
        double cost;
    };
    const Want table[] = {
        {0.01, 0.5, 69.041096, 0.034520548}, {0.02, 1.0, 17.260274, 0.017260274},
        {0.05, 2.5, 2.761644, 0.006904110},  {0.10, 5.0, 0.690411, 0.003452055},
        {0.20, 10.0, 0.172603, 0.001726027},
    };
    for (const Want& want : table) {
        const te::HedgeCostEstimate row = Eval({.effective_ok = false, .threshold = want.threshold});
        CHECK(row.hedge_price_threshold && Near(*row.hedge_price_threshold, want.price, 1e-12));
        CHECK(row.expected_hedge_count && Near(*row.expected_hedge_count, want.count, 5e-7));
        CHECK(row.expected_hedge_cost && Near(*row.expected_hedge_cost, want.cost, 1e-9));
        CHECK(!row.expected_hedge_count_effective);
        CHECK(!row.expected_hedge_cost_effective);
        CHECK(!row.hedge_price_threshold_effective);

        const double direct = DirectCount(100, 0.02, 0.30, kWeek, want.threshold);
        const double simple = SimpleCost(0.05, 0.02, 100, 0.30, kWeek, want.threshold);
        CHECK(Near(*row.expected_hedge_count, direct, 1e-9));
        CHECK(Near(*row.expected_hedge_cost, simple, 1e-12));
        CHECK(Near(direct * want.threshold * 0.05, simple, 1e-12));
        CHECK(row.hedge_trade_cost && Near(*row.expected_hedge_count * *row.hedge_trade_cost, *row.expected_hedge_cost, 1e-12));
    }
    CHECK(te::kSecondsPerYear == 365.0 * 24.0 * 60.0 * 60.0);
}

void TestEffectiveGamma() {
    const te::HedgeCostEstimate row = Eval({});
    CHECK(row.hedge_price_threshold && Near(*row.hedge_price_threshold, 1.0, 1e-12));
    CHECK(row.hedge_price_threshold_effective && Near(*row.hedge_price_threshold_effective, 0.666666667, 1e-9));
    CHECK(row.expected_hedge_count && Near(*row.expected_hedge_count, 17.260273973, 1e-9));
    CHECK(row.expected_hedge_count_effective && Near(*row.expected_hedge_count_effective, 38.835616438, 1e-8));
    CHECK(row.expected_hedge_cost && Near(*row.expected_hedge_cost, 0.017260274, 1e-9));
    CHECK(row.expected_hedge_cost_effective && Near(*row.expected_hedge_cost_effective, 0.038835616, 1e-9));
    CHECK(Near(*row.expected_hedge_cost_effective / *row.expected_hedge_cost, 2.25, 1e-12));
    CHECK(Near(*row.expected_hedge_count_effective / *row.expected_hedge_count, 2.25, 1e-12));

    const double direct_eff = DirectCount(100, 0.03, 0.30, kWeek, 0.02);
    CHECK(Near(*row.expected_hedge_count_effective, direct_eff, 1e-9));
    CHECK(Near(*row.expected_hedge_cost_effective, SimpleCost(0.05, 0.03, 100, 0.30, kWeek, 0.02), 1e-12));
}

void TestScaling() {
    const te::HedgeCostEstimate base = Eval({});
    const te::HedgeCostEstimate rv = Eval({.rv = 0.60});
    CHECK(Near(*rv.expected_hedge_cost, 4.0 * *base.expected_hedge_cost, 1e-12));
    CHECK(Near(*rv.expected_hedge_count, 4.0 * *base.expected_hedge_count, 1e-12));
    CHECK(Near(*rv.expected_hedge_cost_effective, 4.0 * *base.expected_hedge_cost_effective, 1e-12));

    const te::HedgeCostEstimate gamma = Eval({.gamma = 0.04, .gamma_effective = 0.06});
    CHECK(Near(*gamma.expected_hedge_cost, 4.0 * *base.expected_hedge_cost, 1e-12));
    CHECK(Near(*gamma.expected_hedge_cost_effective, 4.0 * *base.expected_hedge_cost_effective, 1e-12));
    CHECK(Near(*gamma.hedge_price_threshold, 0.5 * *base.hedge_price_threshold, 1e-12));

    const te::HedgeCostEstimate wider = Eval({.threshold = 0.04});
    CHECK(Near(*wider.expected_hedge_cost, 0.5 * *base.expected_hedge_cost, 1e-12));
    CHECK(Near(*wider.expected_hedge_count, 0.25 * *base.expected_hedge_count, 1e-12));
    CHECK(Near(*wider.expected_hedge_cost_effective, 0.5 * *base.expected_hedge_cost_effective, 1e-12));
    CHECK(Near(*wider.hedge_trade_cost, 2.0 * *base.hedge_trade_cost, 1e-12));

    const te::HedgeCostEstimate held = Eval({.seconds = 14.0 * 86400.0});
    CHECK(Near(*held.expected_hedge_cost, 2.0 * *base.expected_hedge_cost, 1e-12));
    CHECK(Near(*held.expected_hedge_count, 2.0 * *base.expected_hedge_count, 1e-12));

    const te::HedgeCostEstimate richer = Eval({.bid = 99.92, .ask = 100.08, .fee = 0.01, .slippage = 0.01});
    CHECK(Near(*richer.expected_hedge_cost, 2.0 * *base.expected_hedge_cost, 1e-12));
    CHECK(Near(*richer.expected_hedge_count, *base.expected_hedge_count, 1e-12));

    const te::HedgeCostEstimate custom = Eval({.rv = 0.17, .threshold = 0.03, .seconds = 2.0 * 86400.0});
    CHECK(Near(*custom.expected_hedge_cost, SimpleCost(0.05, 0.02, 100, 0.17, 2.0 * 86400.0, 0.03), 1e-12));
    CHECK(custom.realized_volatility == 0.17);
}

void TestZeros() {
    const te::HedgeCostEstimate quiet = Eval({.rv = 0});
    CHECK(quiet.hedge_price_threshold && Near(*quiet.hedge_price_threshold, 1.0, 1e-12));
    CHECK(quiet.expected_hedge_count && *quiet.expected_hedge_count == 0.0);
    CHECK(quiet.expected_hedge_cost && *quiet.expected_hedge_cost == 0.0);
    CHECK(quiet.expected_hedge_count_effective && *quiet.expected_hedge_count_effective == 0.0);
    CHECK(quiet.hedge_trade_cost && Near(*quiet.hedge_trade_cost, 0.001, 1e-12));

    const te::HedgeCostEstimate free = Eval({.bid = 100, .ask = 100, .fee = 0, .slippage = 0});
    CHECK(free.hedge_trade_cost && *free.hedge_trade_cost == 0.0);
    CHECK(free.expected_hedge_cost && *free.expected_hedge_cost == 0.0);
    CHECK(free.expected_hedge_cost_effective && *free.expected_hedge_cost_effective == 0.0);
    CHECK(free.expected_hedge_count && *free.expected_hedge_count > 0.0);

    const te::HedgeCostEstimate flat = Eval({.gamma = 0, .gamma_effective = 0});
    CHECK(!flat.hedge_price_threshold);
    CHECK(!flat.hedge_price_threshold_effective);
    CHECK(flat.expected_hedge_count && *flat.expected_hedge_count == 0.0);
    CHECK(flat.expected_hedge_cost && *flat.expected_hedge_cost == 0.0);
    CHECK(flat.expected_hedge_count_effective && *flat.expected_hedge_count_effective == 0.0);
    CHECK(flat.expected_hedge_cost_effective && *flat.expected_hedge_cost_effective == 0.0);
    CHECK(flat.hedge_trade_cost && Near(*flat.hedge_trade_cost, 0.001, 1e-12));

    const te::HedgeCostEstimate classic_only = Eval({.gamma = 0, .gamma_effective = 0.03});
    CHECK(!classic_only.hedge_price_threshold);
    CHECK(classic_only.expected_hedge_count && *classic_only.expected_hedge_count == 0.0);
    CHECK(classic_only.expected_hedge_cost && *classic_only.expected_hedge_cost == 0.0);
    CHECK(classic_only.hedge_price_threshold_effective);
    CHECK(classic_only.expected_hedge_count_effective && *classic_only.expected_hedge_count_effective > 0.0);
}

void TestSignAndSmile() {
    const te::HedgeCostEstimate positive = Eval({.gamma = 0.02, .gamma_effective = 0.02});
    const te::HedgeCostEstimate negative = Eval({.gamma = -0.02, .gamma_effective = -0.02});
    CHECK(Near(*positive.expected_hedge_cost, *negative.expected_hedge_cost, 1e-15));
    CHECK(Near(*positive.expected_hedge_count, *negative.expected_hedge_count, 1e-15));
    CHECK(Near(*positive.hedge_price_threshold, *negative.hedge_price_threshold, 1e-15));
    CHECK(Near(*positive.expected_hedge_cost_effective, *negative.expected_hedge_cost_effective, 1e-15));
    CHECK(Near(*positive.expected_hedge_cost, *positive.expected_hedge_cost_effective, 1e-15));
    CHECK(Near(*positive.expected_hedge_count, *positive.expected_hedge_count_effective, 1e-15));
    CHECK(Near(*positive.hedge_price_threshold, *positive.hedge_price_threshold_effective, 1e-15));

    const te::HedgeCostEstimate blind = Eval({.effective_ok = false});
    CHECK(blind.expected_hedge_cost);
    CHECK(blind.expected_hedge_count);
    CHECK(!blind.expected_hedge_cost_effective);
    CHECK(!blind.expected_hedge_count_effective);
    CHECK(!blind.hedge_price_threshold_effective);

    const te::OptionHedgeGamma dropped = te::MakeOptionHedgeGamma(0.02, 1e6, false);
    CHECK(dropped.classic_ok);
    CHECK(!dropped.effective_ok);
    CHECK(dropped.gamma_effective_sq == 0.0);
}

void TestValidation() {
    CHECK(!te::MakeFuturesHedgeMarket(100, 0, 100.04, 0.005, 0.005, true).hedge_unit_cost);
    CHECK(!te::MakeFuturesHedgeMarket(100, -1, 100.04, 0.005, 0.005, true).hedge_unit_cost);
    CHECK(!te::MakeFuturesHedgeMarket(100, 100.1, 100.0, 0.005, 0.005, true).hedge_unit_cost);
    CHECK(!te::MakeFuturesHedgeMarket(100, 99.96, 100.04, -0.001, 0.005, true).hedge_unit_cost);
    CHECK(!te::MakeFuturesHedgeMarket(100, 99.96, 100.04, 0.005, -0.001, true).hedge_unit_cost);
    const te::FuturesHedgeMarket stale = te::MakeFuturesHedgeMarket(100, 99.96, 100.04, 0.005, 0.005, false);
    CHECK(!stale.futures_spread);
    CHECK(!stale.hedge_unit_cost);
    CHECK(stale.forward == 100);
    const te::HedgeCostEstimate no_quote = Eval({.quotes_live = false});
    CHECK(no_quote.expected_hedge_count && *no_quote.expected_hedge_count > 0.0);
    CHECK(!no_quote.expected_hedge_cost);
    CHECK(!no_quote.hedge_trade_cost);
    CHECK(!no_quote.expected_hedge_cost_effective);

    const te::FuturesHedgeMarket locked = te::MakeFuturesHedgeMarket(100, 100, 100, 0.005, 0.005, true);
    CHECK(locked.futures_spread && *locked.futures_spread == 0.0);
    CHECK(locked.hedge_unit_cost && Near(*locked.hedge_unit_cost, 0.01, 1e-15));

    const te::FuturesHedgeMarket bad_forward = te::MakeFuturesHedgeMarket(0, 99.96, 100.04, 0.005, 0.005, true);
    CHECK(bad_forward.forward == 0.0);
    CHECK(bad_forward.hedge_unit_cost);
    te::HedgeCostEstimate blank;
    const te::OptionHedgeGamma option = te::MakeOptionHedgeGamma(0.02, 0.03, true);
    const te::HoldingHorizon week = *te::MakeHoldingHorizon(kWeek);
    const te::RealizedVolScenario vol = *te::MakeVolScenario(0.30);
    const te::DeltaThresholdScenario band = *te::MakeDeltaThreshold(0.02);
    te::FillHedgeCost(option, bad_forward, week, vol, band, 1, blank);
    CHECK(!blank.expected_hedge_count);
    CHECK(!blank.expected_hedge_cost);
    CHECK(!blank.hedge_trade_cost);
    CHECK(bad_forward.hedge_unit_cost);

    CHECK(!te::MakeVolScenario(-0.1));
    CHECK(!te::MakeDeltaThreshold(0));
    CHECK(!te::MakeDeltaThreshold(-0.02));
    CHECK(!te::MakeHoldingHorizon(0));
    CHECK(!te::MakeHoldingHorizon(-kWeek));
    CHECK(!Eval({.threshold = 0}).expected_hedge_count);
    CHECK(!Eval({.rv = -0.3}).expected_hedge_cost);
    CHECK(!Eval({.seconds = 0}).expected_hedge_count);

    const te::HedgeCostEstimate past = Eval({.seconds = 30.0 * 86400.0, .expiry_years = 7.0 / 365.0});
    CHECK(past.holding_seconds == 30.0 * 86400.0);
    CHECK(!past.expected_hedge_count);
    CHECK(!past.expected_hedge_cost);
    CHECK(!past.hedge_trade_cost);
    CHECK(!past.hedge_price_threshold);
    const te::HedgeCostEstimate on_expiry = Eval({.seconds = kWeek, .expiry_years = 7.0 / 365.0});
    CHECK(on_expiry.expected_hedge_cost);

    const double mixed[] = {0.10, -0.2, 0.30};
    const std::vector<te::RealizedVolScenario> vols = te::MakeVolScenarios(mixed);
    CHECK(vols.size() == 2);
    CHECK(vols[0].realized_volatility == 0.10);
    CHECK(vols[1].realized_volatility == 0.30);
    const double bands[] = {0.01, 0.0, 0.05};
    CHECK(te::MakeDeltaThresholds(bands).size() == 2);
}

void TestNonFinite() {
    constexpr double kNan = std::numeric_limits<double>::quiet_NaN();
    constexpr double kInf = std::numeric_limits<double>::infinity();
    CHECK(!te::MakeVolScenario(kNan));
    CHECK(!te::MakeVolScenario(kInf));
    CHECK(!te::MakeDeltaThreshold(kNan));
    CHECK(!te::MakeDeltaThreshold(kInf));
    CHECK(!te::MakeHoldingHorizon(kInf));
    const te::FuturesHedgeMarket nan_forward = te::MakeFuturesHedgeMarket(kNan, 99.96, 100.04, 0.005, 0.005, true);
    CHECK(nan_forward.forward == 0.0);
    CHECK(nan_forward.hedge_unit_cost);
    const te::FuturesHedgeMarket inf_forward = te::MakeFuturesHedgeMarket(kInf, 99.96, 100.04, 0.005, 0.005, true);
    CHECK(inf_forward.forward == 0.0);
    CHECK(inf_forward.hedge_unit_cost);
    CHECK(!te::MakeFuturesHedgeMarket(100, kNan, 100.04, 0.005, 0.005, true).hedge_unit_cost);
    CHECK(!te::MakeFuturesHedgeMarket(100, 99.96, kInf, 0.005, 0.005, true).hedge_unit_cost);
    CHECK(!te::MakeFuturesHedgeMarket(100, 99.96, 100.04, kInf, 0.005, true).hedge_unit_cost);
    CHECK(!te::MakeFuturesHedgeMarket(100, 99.96, 100.04, 0.005, kNan, true).hedge_unit_cost);

    const te::OptionHedgeGamma poisoned = te::MakeOptionHedgeGamma(kNan, kInf, true);
    CHECK(!poisoned.classic_ok);
    CHECK(!poisoned.effective_ok);
    const te::OptionHedgeGamma half = te::MakeOptionHedgeGamma(kInf, 0.03, true);
    CHECK(!half.classic_ok);
    CHECK(half.effective_ok);

    const te::FuturesHedgeMarket book = te::MakeFuturesHedgeMarket(100, 99.96, 100.04, 0.005, 0.005, true);
    const te::OptionHedgeGamma option = te::MakeOptionHedgeGamma(0.02, 0.03, true);
    const te::HoldingHorizon week = *te::MakeHoldingHorizon(kWeek);
    const te::RealizedVolScenario vol = *te::MakeVolScenario(0.30);
    const te::DeltaThresholdScenario band = *te::MakeDeltaThreshold(0.02);
    te::HedgeCostEstimate row;

    te::RealizedVolScenario nan_vol = vol;
    nan_vol.realized_volatility = kNan;
    te::FillHedgeCost(option, book, week, nan_vol, band, 1, row);
    CHECK(!row.expected_hedge_count);
    CHECK(!row.expected_hedge_cost);
    CHECK(!row.expected_hedge_cost_effective);
    CHECK(!row.hedge_price_threshold);

    te::RealizedVolScenario inf_sq = vol;
    inf_sq.realized_volatility_sq = kInf;
    te::FillHedgeCost(option, book, week, inf_sq, band, 1, row);
    CHECK(!row.expected_hedge_count);
    CHECK(!row.expected_hedge_cost);

    te::DeltaThresholdScenario nan_band = band;
    nan_band.delta_threshold = kNan;
    te::FillHedgeCost(option, book, week, vol, nan_band, 1, row);
    CHECK(!row.expected_hedge_count);
    CHECK(!row.hedge_trade_cost);
    CHECK(!row.expected_hedge_cost);

    te::FuturesHedgeMarket inf_book = book;
    inf_book.forward = kInf;
    inf_book.forward_sq = kInf;
    te::FillHedgeCost(option, inf_book, week, vol, band, 1, row);
    CHECK(!row.expected_hedge_count);
    CHECK(!row.expected_hedge_cost);

    te::OptionHedgeGamma nan_gamma = option;
    nan_gamma.gamma = kNan;
    nan_gamma.gamma_sq = kNan;
    te::FillHedgeCost(nan_gamma, book, week, vol, band, 1, row);
    CHECK(!row.expected_hedge_count);
    CHECK(!row.expected_hedge_cost);
    CHECK(row.expected_hedge_count_effective);
    CHECK(row.expected_hedge_cost_effective);

    te::HoldingHorizon inf_horizon = week;
    inf_horizon.year_fraction = kInf;
    te::FillHedgeCost(option, book, inf_horizon, vol, band, 1, row);
    CHECK(!row.expected_hedge_count);
    CHECK(!row.expected_hedge_cost);

    te::FillHedgeCost(option, book, week, vol, band, kNan, row);
    CHECK(!row.expected_hedge_count);
    CHECK(!row.expected_hedge_cost);
}

void TestGrid() {
    const te::FuturesHedgeMarket book = te::MakeFuturesHedgeMarket(100, 99.96, 100.04, 0.005, 0.005, true);
    const te::OptionHedgeGamma option = te::MakeOptionHedgeGamma(0.02, 0.03, true);
    const double seconds[] = {86400.0, kWeek, 30.0 * 86400.0};
    std::vector<te::HoldingHorizon> horizons;
    for (const double value : seconds) {
        horizons.push_back(*te::MakeHoldingHorizon(value));
    }
    const double vol_values[] = {0.10, 0.30};
    const double band_values[] = {0.02, 0.05, -1.0};
    const std::vector<te::RealizedVolScenario> vols = te::MakeVolScenarios(vol_values);
    const std::vector<te::DeltaThresholdScenario> bands = te::MakeDeltaThresholds(band_values);
    CHECK(vols.size() == 2);
    CHECK(bands.size() == 2);
    const double expiry = 14.0 / 365.0;
    std::vector<te::HedgeCostEstimate> rows(horizons.size() * vols.size() * bands.size());
    CHECK(te::FillHedgeGrid(option, book, horizons, vols, bands, expiry, rows));

    CHECK(rows[0].holding_seconds == 86400.0);
    CHECK(rows[0].realized_volatility == 0.10);
    CHECK(rows[0].delta_threshold == 0.02);
    CHECK(rows[0].expected_hedge_cost);
    CHECK(rows[1].delta_threshold == 0.05);
    CHECK(rows[2].realized_volatility == 0.30);

    te::HedgeCostEstimate one;
    te::FillHedgeCost(option, book, horizons[0], vols[0], bands[0], expiry, one);
    CHECK(*one.expected_hedge_cost == *rows[0].expected_hedge_cost);
    CHECK(*one.expected_hedge_cost_effective == *rows[0].expected_hedge_cost_effective);
    CHECK(*one.expected_hedge_count == *rows[0].expected_hedge_count);

    const std::size_t past = 2 * vols.size() * bands.size();
    for (std::size_t i = past; i < rows.size(); ++i) {
        CHECK(rows[i].holding_seconds == 30.0 * 86400.0);
        CHECK(!rows[i].expected_hedge_count);
        CHECK(!rows[i].expected_hedge_cost);
        CHECK(!rows[i].hedge_trade_cost);
    }

    rows[0].expected_hedge_cost = 123;
    CHECK(!te::FillHedgeGrid(option, book, horizons, vols, bands, expiry,
                             std::span<te::HedgeCostEstimate>(rows.data(), rows.size() - 1)));
    CHECK(rows[0].expected_hedge_cost && *rows[0].expected_hedge_cost == 123);

    std::span<te::HedgeCostEstimate> none;
    CHECK(te::FillHedgeGrid(option, book, {}, {}, {}, 1, none));
}

void TestDefaults() {
    const std::span<const double> vols = te::DefaultRealizedVolatilities();
    const std::span<const double> bands = te::DefaultDeltaThresholds();
    const std::span<const double> holdings = te::DefaultHoldingSeconds();
    CHECK(vols.size() == 7);
    CHECK(bands.size() == 5);
    CHECK(holdings.size() == 8);
    CHECK(vols[0] == 0.10 && vols[2] == 0.30 && vols[5] == 0.75 && vols[6] == 1.00);
    CHECK(bands[0] == 0.01 && bands[1] == 0.02 && bands[2] == 0.05 && bands[3] == 0.10 && bands[4] == 0.20);
    const std::vector<te::RealizedVolScenario> built = te::MakeVolScenarios(vols);
    CHECK(built.size() == 7);
    CHECK(Near(built[2].realized_volatility_sq, 0.09, 1e-15));
    const std::vector<te::DeltaThresholdScenario> built_bands = te::MakeDeltaThresholds(bands);
    CHECK(built_bands.size() == 5);
    CHECK(Near(built_bands[1].inv_delta_threshold, 50, 1e-12));
    CHECK(Near(built_bands[1].inv_delta_threshold_sq, 2500, 1e-9));
}

}  // namespace

int main() {
    TestUnitCost();
    TestHedgeTable();
    TestEffectiveGamma();
    TestScaling();
    TestZeros();
    TestSignAndSmile();
    TestValidation();
    TestNonFinite();
    TestGrid();
    TestDefaults();
    if (g_failures != 0) {
        std::cerr << g_failures << " check(s) failed\n";
        return 1;
    }
    std::cout << "ok\n";
    return 0;
}
