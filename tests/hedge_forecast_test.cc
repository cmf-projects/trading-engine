#include "strategy/gamma_scalping/discrete_hedge.hpp"
#include "strategy/gamma_scalping/hedge_forecast.hpp"
#include "strategy/strategy.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <iostream>
#include <random>

namespace {
int failures = 0;
#define CHECK(x)                                                                                                 \
    do {                                                                                                         \
        if (!(x)) {                                                                                              \
            std::cerr << __LINE__ << " failed: " #x "\n";                                                        \
            ++failures;                                                                                          \
        }                                                                                                        \
    } while (false)

te::HedgeContract Contract(double scale, double strike = 100) {
    te::Black76 spec{100, strike, .20, 1, 1};
    auto g = te::PriceGreeks(te::OptionRight::Call, spec);
    return {spec, te::OptionRight::Call, scale, g.delta, g.gamma, {}};
}

te::HedgeForecast Forecast(te::HedgeContract c, te::HedgeForecastMarket m, double band,
                           const te::HedgeCostSettings& cfg = {}) {
    te::HedgeBandPolicy policy;
    policy.hedge_band = band;
    auto r = te::ForecastHedges(std::span(&c, 1), m, policy, cfg);
    CHECK(r.front());
    return r.front().value_or(te::HedgeForecast{});
}

void Edges() {
    auto c = Contract(10);
    c.right = te::OptionRight::Put;
    c.delta = -.26;
    c.gamma = .04;
    te::HedgeForecastMarket m{100, .30, te::kSecondsPerYear / 100, .01, 1, 2};
    auto base = Forecast(c, m, 1);
    CHECK(base.initial == 6);
    CHECK(base.count > 0 && base.count == base.volume);
    CHECK(base.rebalance == 2 * base.volume);
    auto quarter = m;
    quarter.holding_seconds *= .25;
    CHECK(Forecast(c, quarter, 1).count < base.count);
    CHECK(Forecast(c, quarter, 1).few_expected_rebalances);
    CHECK(Forecast(c, m, 2).count < base.count);
    c.gamma *= -2;
    CHECK(Forecast(c, m, 1).count > base.count);
    c.gamma = 0;
    CHECK(Forecast(c, m, 1).count == 0 && Forecast(c, m, 1).total() == 12);
    m.rv = 0;
    c.gamma = .04;
    CHECK(Forecast(c, m, 1).count == 0 && Forecast(c, m, 1).closing == 6);
    const auto mc = te::HedgeCostSettings{true, te::HedgeCostMethod::MonteCarlo, 16, 60, 3};
    m.holding_seconds = 30;
    for (auto cfg : {te::HedgeCostSettings{}, mc}) {
        auto entry = Contract(1);
        for (double delta : {-3.1, -3., -2.5, 2.5, 3., 3.1}) {
            entry.delta = delta;
            const auto forecast = Forecast(entry, m, 3, cfg);
            const double cost = std::abs(delta) > 3 ? 6 : 0;
            CHECK(forecast.initial == cost && forecast.rebalance == 0 && forecast.closing == cost);
        }
        auto held = Contract(1);
        held.delta = 6;
        held.starting_position = -6;
        const auto forecast = Forecast(held, m, 3, cfg);
        CHECK(forecast.initial == 0 && forecast.rebalance == 0 && forecast.closing == 12);
    }

    c = Contract(10);
    m.holding_seconds = 59;
    for (auto cfg : {te::HedgeCostSettings{}, mc}) {
        CHECK(Forecast(c, m, 1, cfg).total() == 20);
        auto free = m;
        free.cost_per_contract = 0;
        CHECK(Forecast(c, free, 1, cfg).total() == 0);
    }
    auto flat = Forecast(c, m, 1, mc);
    CHECK(flat.count == 0 && flat.p50 == 20 && flat.p90 == 20 && flat.p95 == 20 && flat.stddev == 0);
}

void DecisionAndLimits() {
    te::HedgeBandPolicy policy;
    for (double sign : {-1., 1.}) {
        policy.hedge_band = 1.25;
        auto edge = te::DecideDeltaHedge(policy, sign * 4, {.delta = .5625, .gamma = .25}, -sign, .5, 1);
        auto outside = te::DecideDeltaHedge(policy, sign * 4, {.delta = .625, .gamma = .25}, -sign, .5, 1);
        CHECK(edge.residual == sign * 1.25 && edge.order == 0);
        CHECK(outside.residual == sign * 1.5 && outside.order == -sign * 2);
        policy.hedge_band = .2;
        CHECK(te::DecideDeltaHedge(policy, sign, {.delta = .49}, 0, .5, 1).order == 0);
        CHECK(te::DecideDeltaHedge(policy, sign, {.delta = .5}, 0, .5, 1).order == -sign);
        policy.hedge_band = 0;
        policy.hedge_multiple = 3;
        auto dynamic = te::DecideDeltaHedge(policy, sign * 4, {.delta = .625, .gamma = .25}, -sign, .5, 1);
        CHECK(dynamic.band == 1.5 && dynamic.order == 0);
        policy.hedge_max_residual_pct = 50;
        dynamic = te::DecideDeltaHedge(policy, sign * 4, {.delta = .625, .gamma = .25}, -sign, .5, 1);
        CHECK(dynamic.band == 1.25 && dynamic.order == -sign * 2);
        policy.hedge_max_residual_pct.reset();
    }

    const te::HedgeForecastMarket market{100, 2, 3600, .01, 1, 2};
    const te::HedgeCostSettings mc{true, te::HedgeCostMethod::MonteCarlo, 64, 60, 42};
    for (double scale : {-.49, .49}) {
        const auto c = Contract(scale);
        CHECK(Forecast(c, market, .2).total() == 0);
        CHECK(Forecast(c, market, .2, mc).total() == 0);
    }
    auto c = Contract(1.4);
    c.delta = .4;
    c.gamma = .4;
    const auto bounded = Forecast(c, market, .75);
    CHECK(bounded.volume > 0 && bounded.closing <= market.cost_per_contract);
    CHECK(Forecast(c, market, 1.4).total() == 0);
    c.futures_per_delta = 1.3;
    const auto single = Forecast(c, market, 1.2);
    CHECK(single.count <= 1 && single.volume <= 1);
    CHECK(single.closing <= market.cost_per_contract);

    c = Contract(10);
    c.gamma = .04;
    c.delta = .25;
    const auto centered = Forecast(c, market, 1.25);
    c.delta = .251;
    const auto residual = Forecast(c, market, 1.25);
    CHECK(residual.initial == centered.initial && residual.count < centered.count);
}

void PathsAndDistribution() {
    te::HedgeForecastMarket m{100, .3, 3600, .01, 1, 1};
    te::HedgeCostSettings mc{true, te::HedgeCostMethod::MonteCarlo, 500, 30, 42};
    auto c = Contract(1200);
    auto a = Forecast(c, m, 2, mc);
    auto b = Forecast(c, m, 2, mc);
    CHECK(a.total() == b.total() && a.p95 == b.p95 && a.stddev == b.stddev);
    CHECK(a.stddev > 0 && a.p50 < a.p90 && a.p90 <= a.p95);
    CHECK(a.count > 0 && a.volume >= 2 * a.count);
    // Same mid and band, twice the futures spread, with the point value in PnL currency.
    const auto narrow_cost = te::MakeFuturesTradeCost({100, 99.75, 100.25, 4, 0, 0, true});
    const auto wide_cost = te::MakeFuturesTradeCost({100, 99.5, 100.5, 4, 0, 0, true});
    CHECK(narrow_cost && wide_cost && narrow_cost->cost_per_contract == m.cost_per_contract);
    m.cost_per_contract = wide_cost.value().cost_per_contract;
    auto wide = Forecast(c, m, 2, mc);
    CHECK(wide.volume == a.volume && wide.total() == 2 * a.total() && wide.p95 == 2 * a.p95);
    m.rv *= 2;
    CHECK(Forecast(c, m, 2, mc).volume > wide.volume);
    const double high_rv_volume = Forecast(c, m, 2, mc).volume;
    CHECK(Forecast(c, m, 3, mc).volume < high_rv_volume);
    ++mc.seed;
    CHECK(Forecast(c, m, 2, mc).volume != high_rv_volume);
    --mc.seed;
    m.rv *= .5;
    m.cost_per_contract = 1;
    std::array contracts{Contract(1200, 99), c, c};
    te::HedgeBandPolicy policy;
    policy.hedge_band = 2;
    auto batch = te::ForecastHedges(contracts, m, policy, mc);
    CHECK(batch[1] && batch[2] && batch[1]->volume == a.volume && batch[2]->closing == a.closing);
    auto eff = c;
    eff.dynamics = te::FrozenSmileDynamics{{.035, .03, -.5, 0, .15}, .7, -.3};
    CHECK(Forecast(eff, m, 2, mc).volume != a.volume);
}

// Independent constant-gamma hedge on the same GBM grid, with integer trades.
// Over an hour near ATM the Black-76 delta is locally almost linear.
double ConstantGammaVolume(const te::HedgeContract& c, const te::HedgeForecastMarket& m, double band,
                           const te::HedgeCostSettings& mc) {
    std::mt19937_64 rng(mc.seed);
    std::normal_distribution<double> z;
    const double sigma = m.rv * std::sqrt(mc.time_step_seconds / te::kSecondsPerYear);
    double turnover = 0;
    for (int p = 0; p < mc.paths; ++p) {
        double f = m.forward;
        const double delta = c.futures_per_delta * c.delta;
        double pos = std::abs(delta) > band ? std::round(-delta) : 0;
        for (int t = mc.time_step_seconds; t < m.holding_seconds; t += mc.time_step_seconds) {
            f *= std::exp(sigma * z(rng) - .5 * sigma * sigma);
            double error = pos + c.futures_per_delta * (c.delta + c.gamma * (f - m.forward));
            if (std::abs(error) > band) {
                double order = std::round(-error);
                turnover += std::abs(order);
                pos += order;
            }
        }
    }
    return turnover / mc.paths;
}

void Convergence() {
    te::HedgeForecastMarket m{100, .3, 3600, .01, 1, 1};
    auto c = Contract(1800);
    constexpr double band = 3;
    const te::HedgeCostSettings mc{true, te::HedgeCostMethod::MonteCarlo, 512, 1, 512};
    auto analytical_settings = mc;
    analytical_settings.method = te::HedgeCostMethod::Analytical;
    const double analytical = Forecast(c, m, band, analytical_settings).volume;
    auto fine = Forecast(c, m, band, mc);
    const double linear = ConstantGammaVolume(c, m, band, mc);
    CHECK(std::abs(linear - analytical) < .30 * analytical);
    CHECK(std::abs(fine.volume - analytical) < .30 * analytical);
    std::cout << "1 s review grid, mean futures turnover: analytical=" << analytical
              << " monte_carlo=" << fine.volume << '\n';
    CHECK(std::abs(fine.volume - linear) < .02 * linear);
    auto coarse = mc;
    coarse.time_step_seconds = 120;
    auto coarse_analytical = coarse;
    coarse_analytical.method = te::HedgeCostMethod::Analytical;
    CHECK(Forecast(c, m, band, coarse_analytical).volume < analytical);
    CHECK(Forecast(c, m, band, coarse).volume < fine.volume);
    // Independent estimates agree within four pooled standard errors.
    auto small = mc;
    small.paths = 32;
    ++small.seed;
    auto sample = Forecast(c, m, band, small);
    CHECK(std::abs(fine.total() - sample.total()) <
          4 * std::hypot(fine.stddev / std::sqrt(mc.paths), sample.stddev / std::sqrt(small.paths)));
}

void HeldInventory() {
    const te::HedgeForecastMarket market{100, .3, 3600, .01, 1, 2};
    for (auto method : {te::HedgeCostMethod::Analytical, te::HedgeCostMethod::MonteCarlo}) {
        const te::HedgeCostSettings settings{true, method, 128, 60, 42};
        for (int sign : {-1, 1}) {
            auto contract = Contract(1000);
            contract.right = sign > 0 ? te::OptionRight::Put : te::OptionRight::Call;
            const auto greeks = te::PriceGreeks(contract.right, contract.option);
            contract.delta = greeks.delta;
            contract.gamma = greeks.gamma;
            const double position = te::FuturesOrderQuantity(-contract.delta * contract.futures_per_delta);
            contract.starting_position = position;
            const auto held = Forecast(contract, market, 1, settings);
            CHECK(held.initial == 0 && held.rebalance > 0 && held.closing > 0);
            auto short_horizon = market;
            short_horizon.holding_seconds = 30;
            short_horizon.rv = 0;
            const auto balanced = Forecast(contract, short_horizon, 1, settings);
            CHECK(balanced.initial == 0 && balanced.rebalance == 0);
            CHECK(balanced.closing == std::abs(position) * market.cost_per_contract);
            contract.starting_position = position + sign * 3;
            const auto adjusted = Forecast(contract, short_horizon, 1, settings);
            CHECK(adjusted.initial == 3 * market.cost_per_contract && adjusted.closing == balanced.closing);
        }
    }
}

void Performance() {
    std::vector<te::HedgeContract> chain;
    for (int i = 0; i < 40; ++i)
        chain.push_back(Contract(100, 90 + .5 * i));
    te::HedgeForecastMarket m{100, .30, 3600, .01, 1, .1};
    for (auto method : {te::HedgeCostMethod::Analytical, te::HedgeCostMethod::MonteCarlo}) {
        const auto start = std::chrono::steady_clock::now();
        auto rows = te::ForecastHedges(chain, m, {}, {true, method, 1000, 60, 42});
        const double ms =
            std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
        CHECK(rows.size() == 40 &&
              std::ranges::all_of(rows, [](const auto& r) { return r && r->elapsed_us >= 0; }));
        std::cout << te::HedgeCostMethodName(method) << " 40 strikes: " << ms << " ms\n";
    }
}
} // namespace
int main() {
    Edges();
    DecisionAndLimits();
    PathsAndDistribution();
    Convergence();
    HeldInventory();
    Performance();
    return failures != 0;
}
