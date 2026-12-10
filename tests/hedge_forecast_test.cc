#include "parallel/worker_team.hpp"
#include "strategy/gamma_scalping/discrete_hedge.hpp"
#include "strategy/gamma_scalping/hedge_forecast.hpp"
#include "strategy/strategy.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <iostream>
#include <random>

namespace {
constexpr auto kForecastMethods = {te::HedgeCostMethod::Analytical, te::HedgeCostMethod::FastMonteCarlo,
                                   te::HedgeCostMethod::MonteCarlo};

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

void CandidateBlocksMatchSerial() {
    const std::array contracts{Contract(7, 90), Contract(-3, 103), Contract(15), Contract(5, -1),
                               Contract(1, 98), Contract(11, 101), Contract(2, 105)};
    const te::HedgeForecastMarket market{100, .30, 1800, .01, 1, 2};
    const te::HedgeBandPolicy policy;
    for (auto method : kForecastMethods) {
        const te::HedgeCostSettings cfg{true, method, 96, 60, 77};
        const auto expected = te::ForecastHedges(contracts, market, policy, cfg);
        for (int workers : {1, 2, 4}) {
            // Two concurrent slots can both join their own candidate tasks.
            std::array<std::vector<std::optional<te::HedgeForecast>>, 2> slots;
            te::WorkerTeam::Run(workers, [&](const te::WorkerTeam& team) {
                auto context = market;
                context.workers = &team;
                team.ForEach(slots.size(), [&](std::size_t i) {
                    slots[i] = te::ForecastHedges(contracts, context, policy, cfg);
                });
            });
            for (const auto& actual : slots) {
                CHECK(actual.size() == expected.size());
                for (std::size_t i = 0; i < actual.size(); ++i) {
                    CHECK(actual[i].has_value() == expected[i].has_value());
                    if (!expected[i] || !actual[i]) continue;
                    const auto values = [](const te::HedgeForecast& f) {
                        return std::array{f.count, f.volume, f.initial, f.rebalance, f.closing,
                                          f.stddev, f.p50, f.p90, f.p95};
                    };
                    CHECK(std::ranges::equal(values(*actual[i]), values(*expected[i]), [](double a, double b) {
                        return a == b || (std::isnan(a) && std::isnan(b));
                    }));
                    CHECK(actual[i]->few_expected_rebalances == expected[i]->few_expected_rebalances);
                    CHECK(actual[i]->analytical_grid_width == expected[i]->analytical_grid_width);
                }
            }
        }
    }
}

void Edges() {
    auto c = Contract(10, 90);
    c.right = te::OptionRight::Put;
    const auto greeks = te::PriceDeltaGamma(c.right, c.option);
    c.delta = greeks.delta;
    c.gamma = greeks.gamma;
    te::HedgeForecastMarket m{100, .30, te::kSecondsPerYear / 100, .01, 1, 2};
    const auto base = Forecast(c, m, 1);
    CHECK(base.initial == 6);
    CHECK(base.count > 0 && base.volume >= base.count);
    CHECK(base.rebalance == 2 * base.volume);
    auto quarter = m;
    quarter.holding_seconds *= .25;
    CHECK(Forecast(c, quarter, 1).count < base.count);
    CHECK(Forecast(c, m, 2).count < base.count);
    m.rv = 0;
    CHECK(Forecast(c, m, 1).count == 0 && Forecast(c, m, 1).closing == 6);
    const auto mc = te::HedgeCostSettings{true, te::HedgeCostMethod::MonteCarlo, 16, 60, 3};
    m.holding_seconds = 30;
    for (const auto method : kForecastMethods) {
        auto cfg = mc;
        cfg.method = method;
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
    for (const auto method : kForecastMethods) {
        auto cfg = mc;
        cfg.method = method;
        CHECK(Forecast(c, m, 1, cfg).total() == 20);
        auto free = m;
        free.cost_per_contract = 0;
        CHECK(Forecast(c, free, 1, cfg).total() == 0);
    }
    auto flat = Forecast(c, m, 1, mc);
    CHECK(flat.count == 0 && flat.p50 == 20 && flat.p90 == 20 && flat.p95 == 20 && flat.stddev == 0);
}

void AnalyticalFindsInteriorNoTradeInterval() {
    const te::Black76 option{100, 265.91877475221924, 1, 1, 1};
    const auto greeks = te::PriceDeltaGamma(te::OptionRight::Put, option);
    const te::HedgeContract put{option, te::OptionRight::Put, 1, greeks.delta, greeks.gamma, {}};
    const te::HedgeForecastMarket market{100, .30, 86401, 1, 1, 1};
    const te::HedgeCostSettings analytical{true, te::HedgeCostMethod::Analytical, 1, 86400, 42};
    te::HedgeBandPolicy policy;
    policy.hedge_band = 0;
    policy.hedge_multiple = 192.24150363108004;
    const auto result = te::ForecastHedges(std::span(&put, 1), market, policy, analytical).front();
    const double no_trade = .5 * (std::erf(.20634 / std::sqrt(2.)) - std::erf(.04368 / std::sqrt(2.)));
    CHECK(result && result->initial == 0 && std::abs(result->volume - (1 - no_trade)) < 1e-5);
}

void FullResidualPercentageAllowsZeroTurnover() {
    const te::Black76 option{100, 115, .2, 1, 1};
    const auto greeks = te::PriceDeltaGamma(te::OptionRight::Put, option);
    const te::HedgeContract put{option, te::OptionRight::Put, 1, greeks.delta, greeks.gamma,
                                te::FrozenSmileDynamics{{.04, 0, 0, 0, .2}, 0, 0}};
    const te::HedgeForecastMarket market{100, .3, 61, 1, 1, 1};
    const te::HedgeCostSettings settings{true, te::HedgeCostMethod::Analytical, 1, 60, 42};
    te::HedgeBandPolicy policy;
    policy.hedge_band = 0;
    policy.hedge_multiple = 100;
    policy.hedge_max_residual_pct = 100;
    const auto forecast = [&] { return te::ForecastHedges(std::span(&put, 1), market, policy, settings).front(); };
    const auto capped = forecast();
    CHECK(capped && capped->count == 0 && capped->volume == 0 && capped->total() == 0);

    policy.hedge_max_residual_delta = .55;
    const auto tighter = forecast();
    CHECK(tighter && tighter->initial == 1 && tighter->closing == 1);
}

void NearFullResidualPercentagePreservesTurnover() {
    const te::Black76 option{100, 102, .2, 1, 1};
    const auto greeks = te::PriceDeltaGamma(te::OptionRight::Put, option);
    te::HedgeContract vanilla{option, te::OptionRight::Put, 1, greeks.delta, greeks.gamma, {}};
    auto effective = vanilla;
    effective.dynamics = te::FrozenSmileDynamics{{.04, 0, 0, 0, .2}, 0, 0};
    const te::HedgeForecastMarket market{100, .3, 61, 1, 1, 1};
    const te::HedgeCostSettings settings{true, te::HedgeCostMethod::Analytical, 1, 60, 42};
    te::HedgeBandPolicy policy;
    policy.hedge_band = 0;
    policy.hedge_multiple = 100;
    for (const double pct : {99., 99.999999, 99.9999999, 100.}) {
        policy.hedge_max_residual_pct = pct;
        const double expected_volume = pct == 100 ? 0 : .316797207;
        for (const auto* put : {&vanilla, &effective}) {
            const auto forecast = te::ForecastHedges(std::span(put, 1), market, policy, settings).front();
            CHECK(forecast && std::abs(forecast->volume - expected_volume) < 1e-8);
        }
    }
}

void EffectiveGreeksFindInteriorNoTradeInterval() {
    const te::Black76 option{100, 265.85353826426433, 1, 1, 1};
    const auto greeks = te::PriceDeltaGamma(te::OptionRight::Put, option);
    te::HedgeContract put{option, te::OptionRight::Put, 1, greeks.delta, greeks.gamma, {}};
    const te::HedgeForecastMarket market{100, .30, 86401, 1, 1, 1};
    const te::HedgeCostSettings settings{true, te::HedgeCostMethod::Analytical, 1, 86400, 42};
    te::HedgeBandPolicy policy;
    policy.hedge_band = 0;
    policy.hedge_multiple = 192.1942678;
    const auto forecast = [&] { return te::ForecastHedges(std::span(&put, 1), market, policy, settings).front(); };
    const auto vanilla = forecast();
    put.dynamics = te::FrozenSmileDynamics{{1, 0, 0, 0, .2}, 0, 0};
    const auto flat = forecast();
    CHECK(vanilla && flat && std::abs(vanilla->volume - flat->volume) < 1e-8);
    CHECK(flat && std::abs(flat->volume - .991612) < 1e-6);

    // A nonzero response to the forward still leaves a narrow no-trade interval.
    put.dynamics->beta = .001;
    auto initial = te::PriceGreeks(put.right, option);
    CHECK(te::ApplySmileDynamics(initial, option.forward, 0, 0, 0, put.dynamics->beta));
    put.delta = initial.delta_effective;
    put.gamma = initial.gamma_effective;
    policy.hedge_multiple = 191.7195957;
    const auto moving = forecast();
    double no_trade = 0;
    constexpr int samples = 200'000;
    const double years = 86400 / te::kSecondsPerYear;
    const double sigma = market.rv * std::sqrt(years);
    for (int i = 0; i < samples; ++i) {
        const double a = -1 + 2. * i / samples;
        const double b = -1 + 2. * (i + 1) / samples;
        const double log_return = -.5 * sigma * sigma + .5 * (a + b) * sigma;
        auto spec = option;
        spec.expiry -= years;
        spec.forward *= std::exp(log_return);
        spec.vol += put.dynamics->beta * log_return;
        auto g = te::PriceGreeks(put.right, spec);
        if (te::ApplySmileDynamics(g, spec.forward, 0, 0, 0, put.dynamics->beta) &&
            te::DecideDeltaHedge(policy, 1, {g.delta_effective, g.gamma_effective}, 0, 1, 1).order == 0) {
            no_trade += .5 * (std::erf(b / std::sqrt(2.)) - std::erf(a / std::sqrt(2.)));
        }
    }
    CHECK(no_trade > .005 && moving && std::abs(moving->volume - (1 - no_trade)) < 1e-5);
}

void FixedBandPreservesTransitionMass() {
    auto atm = Contract(600);
    atm.option.expiry = 660 / te::kSecondsPerYear;
    const auto greeks = te::PriceDeltaGamma(atm.right, atm.option);
    atm.delta = greeks.delta;
    atm.gamma = greeks.gamma;
    const te::HedgeForecastMarket market{100, .30, 601, 1, 1, 1};
    const te::HedgeCostSettings settings{true, te::HedgeCostMethod::Analytical, 1, 10, 42};
    const auto result = Forecast(atm, market, .55, settings);
    CHECK(std::abs(result.volume - 1722.647) < .001);
}

void CostsOnlySkipsZeroTariffTurnover() {
    auto contract = Contract(100);
    te::HedgeForecastMarket market{100, .40, 3600, .01, 1, 0};
    const te::HedgeCostSettings mc{true, te::HedgeCostMethod::MonteCarlo, 1000, 60, 42};
    const te::HedgeBandPolicy policy;
    const auto forecast = [&](te::HedgeForecastDetail detail) {
        return te::ForecastHedges(std::span(&contract, 1), market, policy, mc, detail).front();
    };
    const auto full = forecast(te::HedgeForecastDetail::Full);
    const auto costs = forecast(te::HedgeForecastDetail::CostsOnly);
    CHECK(full && full->total() == 0 && full->volume > 0 && full->p95 == 0);
    CHECK(costs && costs->total() == 0 && costs->volume == 0);
    market.cost_per_contract = .5;
    const auto priced = forecast(te::HedgeForecastDetail::CostsOnly);
    CHECK(priced && full && priced->volume == full->volume && priced->total() > 0);
    market.cost_per_contract = 0;
    contract.option.vol = NAN;
    CHECK(!forecast(te::HedgeForecastDetail::CostsOnly));
}

void AnalyticalSplitsCellsAtHedgeBoundary() {
    constexpr double band = .55;
    constexpr double tenor = 30. / 365;
    constexpr double step = 60;
    const te::HedgeForecastMarket market{100, .30, 61, .01, 1, 1};
    const te::HedgeCostSettings analytical{true, te::HedgeCostMethod::Analytical, 1, 60, 42};
    // Phi(d1) = 0.55 at this standard normal quantile.
    constexpr double threshold_z = .12566134685507416;
    const double initial_width = .2 * std::sqrt(tenor);
    const double review_width = .2 * std::sqrt(tenor - step / te::kSecondsPerYear);
    const double diffusion = market.rv * std::sqrt(step / te::kSecondsPerYear);
    for (auto right : {te::OptionRight::Call, te::OptionRight::Put}) {
        const double z = static_cast<int>(right) * threshold_z;
        for (double offset : {-2.53e-5, 2.53e-5}) {
            const double strike = market.forward * std::exp(.5 * initial_width * initial_width
                                                           - (z + offset) * initial_width);
            const te::Black76 option{market.forward, strike, .2, tenor, 1};
            const auto g = te::PriceDeltaGamma(right, option);
            const te::HedgeContract contract{option, right, 1, g.delta, g.gamma, {}};
            const auto forecast = Forecast(contract, market, band, analytical);
            auto other = contract;
            other.right = right == te::OptionRight::Call ? te::OptionRight::Put : te::OptionRight::Call;
            other.delta = te::PriceDeltaGamma(other.right, option).delta;
            const std::array legs{contract, other};
            const std::vector<std::vector<te::HedgeLegQuantity>> portfolios{{{0, 1}}, {{0, 1}, {1, 1}}};
            te::HedgeBandPolicy policy;
            policy.hedge_band = band;
            const auto alone = te::ForecastPortfolioHedges(legs, std::span(portfolios).first(1), 0,
                                                           market, policy, analytical);
            const auto batch = te::ForecastPortfolioHedges(legs, portfolios, 0, market, policy, analytical);
            CHECK(alone.front() && batch.front() && batch.back());
            if (alone.front() && batch.front()) {
                CHECK(alone.front()->initial == forecast.initial);
                CHECK(alone.front()->rebalance == forecast.rebalance && alone.front()->closing == forecast.closing);
                CHECK(batch.front()->initial == forecast.initial);
                if (std::abs(batch.front()->rebalance - forecast.rebalance) >= 1e-7) {
                    std::cerr << "batch " << static_cast<int>(right) << " offset=" << offset
                              << " rebalance=" << batch.front()->rebalance
                              << " reference=" << forecast.rebalance << '\n';
                }
                CHECK(std::abs(batch.front()->rebalance - forecast.rebalance) < 1e-7);
                CHECK(std::abs(batch.front()->closing - forecast.closing) < 1e-7);
            }
            if (std::abs(g.delta) > band) {
                // The started hedge can unwind only when abs(delta) falls below 0.45.
                const double cut = std::log(strike / market.forward) - z * review_width
                                   - .5 * review_width * review_width;
                const double probability = .5 * std::erfc(-static_cast<int>(right) *
                    (cut + .5 * diffusion * diffusion) / (std::sqrt(2.) * diffusion));
                CHECK(forecast.initial == 1);
                CHECK(std::abs(forecast.rebalance - probability) < 1e-7);
                CHECK(std::abs(forecast.closing - (1 - probability)) < 1e-7);
            } else {
                const double cut = std::log(strike / market.forward) + z * review_width
                                   - .5 * review_width * review_width;
                const double probability = .5 * std::erfc(static_cast<int>(right) *
                    (cut + .5 * diffusion * diffusion) / (std::sqrt(2.) * diffusion));
                CHECK(forecast.initial == 0);
                CHECK(std::abs(forecast.rebalance - probability) < 1e-7);
                CHECK(std::abs(forecast.closing - probability) < 1e-7);
            }
        }
    }
    // 0.75 Call + 0.25 Put on the same strike has delta Phi(d1) - 0.25.
    // The exact Gaussian boundary for a one-lot trade is therefore Phi(d1) = 0.80.
    constexpr double z80 = .8416212335729143;
    const double strike = market.forward * std::exp(.5 * initial_width * initial_width
                                                   - (z80 - 2.53e-5) * initial_width);
    const te::Black76 option{market.forward, strike, .2, tenor, 1};
    const auto c = te::PriceDeltaGamma(te::OptionRight::Call, option);
    const auto p = te::PriceDeltaGamma(te::OptionRight::Put, option);
    const std::array legs{
        te::HedgeContract{option, te::OptionRight::Call, .75, c.delta, c.gamma, {}},
        te::HedgeContract{option, te::OptionRight::Put, .25, p.delta, p.gamma, {}},
    };
    te::HedgeBandPolicy policy;
    policy.hedge_band = band;
    const std::vector<std::vector<te::HedgeLegQuantity>> paired{{{0, 1}, {1, 1}}};
    const auto result = te::ForecastPortfolioHedges(legs, paired, 0, market, policy, analytical);
    const double cut = std::log(strike / market.forward) + z80 * review_width - .5 * review_width * review_width;
    const double probability = .5 * std::erfc((cut + .5 * diffusion * diffusion) / (std::sqrt(2.) * diffusion));
    CHECK(result.front());
    if (result.front()) {
        if (std::abs(result.front()->rebalance - probability) >= 1e-7) {
            std::cerr << "two legs rebalance=" << result.front()->rebalance << " reference=" << probability << '\n';
        }
        CHECK(result.front()->initial == 0);
        CHECK(std::abs(result.front()->rebalance - probability) < 1e-7);
        CHECK(std::abs(result.front()->closing - probability) < 1e-7);
    }
}

void AnalyticalIsIndependentOfSampling() {
    const auto contract = Contract(1000);
    const te::HedgeForecastMarket market{100, .3, 3600, .01, 1, 2};
    const auto a = Forecast(contract, market, 1, {true, te::HedgeCostMethod::Analytical, 12, 60, 3});
    const auto b = Forecast(contract, market, 1, {true, te::HedgeCostMethod::Analytical, 2000, 60, 42});
    CHECK(a.volume > 0 && a.volume == b.volume && a.closing == b.closing);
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
        CHECK(te::DecideDeltaHedge(policy, sign, {.delta = .49, .gamma = 0}, 0, .5, 1).order == 0);
        CHECK(te::DecideDeltaHedge(policy, sign, {.delta = .5, .gamma = 0}, 0, .5, 1).order == -sign);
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

    // Only one review. At the same option delta a one-lot offset makes
    // the same side of the band easier to reach.
    c = Contract(10, 100 * std::exp(.5 * .2 * .2));
    c.starting_position = -5;
    auto single_review = market;
    single_review.holding_seconds = 61;
    single_review.rv = 10;
    const auto centered = Forecast(c, single_review, 1.25);
    c.starting_position = -4;
    const auto offset = Forecast(c, single_review, 1.25);
    CHECK(offset.initial == centered.initial && offset.count > centered.count);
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

struct Moments {
    double sum = 0;
    double squares = 0;

    void Add(double value) {
        sum += value;
        squares += value * value;
    }
    double Mean(int paths) const { return sum / paths; }
    double Sd(int paths) const { return std::sqrt(std::max(0., squares / paths - std::pow(Mean(paths), 2))); }
};

struct Reference {
    Moments count, volume, closing;
};

// Independent IOC book-keeping. The pricing callback supplies per-option delta
// at the current forward and elapsed time on the same observation grid.
template <typename Delta>
Reference StepHedge(const te::HedgeContract& c, const te::HedgeForecastMarket& m, double band,
                    const te::HedgeCostSettings& cfg, Delta delta_at) {
    std::mt19937_64 rng(cfg.seed);
    std::normal_distribution<double> z;
    const double sigma = m.rv * std::sqrt(cfg.time_step_seconds / te::kSecondsPerYear);
    const auto trade = [band](double delta, long long inventory) {
        const double residual = delta + inventory;
        return std::abs(residual) > band ? std::llround(-residual) : 0LL;
    };
    const auto starting = std::llround(c.starting_position);
    const auto opening = starting + trade(c.futures_per_delta * c.delta, starting);
    Reference ref;
    for (int p = 0; p < cfg.paths; ++p) {
        double f = m.forward;
        auto inventory = opening;
        int count = 0;
        long long turnover = 0;
        for (int t = cfg.time_step_seconds; t < m.holding_seconds; t += cfg.time_step_seconds) {
            f *= std::exp(sigma * z(rng) - .5 * sigma * sigma);
            const auto order = trade(c.futures_per_delta * delta_at(f, t / te::kSecondsPerYear), inventory);
            count += order != 0;
            turnover += std::abs(order);
            inventory += order;
        }
        ref.count.Add(count);
        ref.volume.Add(turnover);
        ref.closing.Add(std::abs(inventory) * m.cost_per_contract);
    }
    return ref;
}

Reference ConstantGamma(const te::HedgeContract& c, const te::HedgeForecastMarket& m, double band,
                        const te::HedgeCostSettings& cfg) {
    return StepHedge(c, m, band, cfg, [&](double f, double) {
        return c.delta + c.gamma * (f - m.forward);
    });
}

double MeanTolerance(const Moments& ref, int reference_paths, int independent_samples, double model_error = 0) {
    // Five pooled standard errors. An antithetic pair counts as one sample.
    // The absolute floor applies to near-zero means, including all-zero samples.
    return .03 + model_error * std::abs(ref.Mean(reference_paths)) +
           5 * ref.Sd(reference_paths) * std::sqrt(1. / independent_samples + 1. / reference_paths);
}

void DiscreteReviewGrid() {
    constexpr int reference_paths = 8192;
    const te::HedgeForecastMarket base_market{100, .3, 3600, .01, 1, 2};
    for (double band : {.5, .55, 3.}) {
        const double offset = band == .5 ? .4 : band == .55 ? .42 : 2.42;
        for (double residual : {0., offset}) {
            // Set the Black-76 strike to realize the required starting delta.
            // One hour near ATM keeps the constant-gamma linearization local.
            auto c = Contract(1800);
            c.starting_position = -900;
            double low = 101, high = 103;
            for (int i = 0; i < 48; ++i) {
                c.option.strike = (low + high) / 2;
                const auto greeks = te::PriceDeltaGamma(c.right, c.option);
                c.delta = greeks.delta;
                c.gamma = greeks.gamma;
                if (1800 * c.delta + c.starting_position > residual)
                    low = c.option.strike;
                else
                    high = c.option.strike;
            }
            for (int step : {30, 120}) {
                const double sd = c.futures_per_delta * c.gamma * base_market.forward * base_market.rv *
                                  std::sqrt(base_market.holding_seconds / te::kSecondsPerYear);
                // Continuous variance/band^2 approximation from 75a49f9.
                const double old_count = std::pow(sd / band, 2);
                const double old_volume = old_count * std::max(1., std::round(band));
                for (std::uint64_t seed : {11, 42, 97}) {
                    const te::HedgeCostSettings cfg{true, te::HedgeCostMethod::Analytical, 4096, step, seed};
                    auto reference_cfg = cfg;
                    reference_cfg.paths = reference_paths;
                    reference_cfg.seed += 1000;
                    const auto ref = ConstantGamma(c, base_market, band, reference_cfg);
                    const double count_tolerance = MeanTolerance(ref.count, reference_paths, 256, .015);
                    const double volume_tolerance = MeanTolerance(ref.volume, reference_paths, 256, .015);
                    for (const auto method : kForecastMethods) {
                        auto settings = cfg;
                        settings.method = method;
                        const auto forecast = Forecast(c, base_market, band, settings);
                        CHECK(std::abs(forecast.count - ref.count.Mean(reference_paths)) <= count_tolerance);
                        CHECK(std::abs(forecast.volume - ref.volume.Mean(reference_paths)) <= volume_tolerance);
                        CHECK(forecast.rebalance == forecast.volume * base_market.cost_per_contract);
                        std::cout << "grid " << te::HedgeCostMethodName(method) << ' ' << band << ' ' << residual
                                  << ' ' << step << ' ' << seed << " | " << old_count << ' ' << old_volume
                                  << " | " << forecast.count << ' ' << forecast.volume
                                  << " | " << ref.count.Mean(reference_paths) << ' '
                                  << ref.volume.Mean(reference_paths) << '\n';
                    }
                }
            }
        }
    }

    auto market = base_market;
    market.holding_seconds = 30;
    const auto c = Contract(1800);
    te::HedgeCostSettings cfg{true, te::HedgeCostMethod::Analytical, 64, 60, 42};
    for (auto method : kForecastMethods) {
        cfg.method = method;
        const auto short_horizon = Forecast(c, market, .5, cfg);
        CHECK(short_horizon.count == 0 && short_horizon.volume == 0 && short_horizon.rebalance == 0);
        market.holding_seconds = 60;
        CHECK(Forecast(c, market, .55, cfg).count == 0);
        market.holding_seconds = 30;
    }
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
    const double linear = ConstantGamma(c, m, band, mc).volume.Mean(mc.paths);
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
    const double coarse_volume = Forecast(c, m, band, coarse).volume;
    CHECK(coarse_volume < fine.volume);
    auto medium = mc;
    medium.time_step_seconds = 30;
    auto near_fine = mc;
    near_fine.time_step_seconds = 5;
    const auto medium_volume = Forecast(c, m, band, medium).volume;
    const auto near_fine_volume = Forecast(c, m, band, near_fine).volume;
    CHECK(std::abs(fine.volume - medium_volume) < std::abs(fine.volume - coarse_volume));
    CHECK(std::abs(fine.volume - near_fine_volume) < std::abs(fine.volume - medium_volume));
    CHECK(std::abs(fine.volume - near_fine_volume) < .1 * fine.volume);
    std::cout << "Monte Carlo turnover, 120/30/5/1 s: " << coarse_volume << ' ' << medium_volume << ' '
              << near_fine_volume << ' ' << fine.volume << '\n';
    // Independent estimates agree within four pooled standard errors.
    auto small = mc;
    small.paths = 32;
    ++small.seed;
    auto sample = Forecast(c, m, band, small);
    CHECK(std::abs(fine.total() - sample.total()) <
          4 * std::hypot(fine.stddev / std::sqrt(mc.paths), sample.stddev / std::sqrt(small.paths)));
}

void TradingClockAndAnchorIv() {
    using namespace std::chrono;
    te::MarketTime clock;
    clock.Configure({"Europe/Berlin", 60, 1380, 900, 900, true, 252, {}});
    const auto friday = sys_days{year{2026} / June / 12} + hours{20} + minutes{30};
    const auto start = static_cast<std::uint64_t>(duration_cast<nanoseconds>(friday.time_since_epoch()).count());
    constexpr double review_hours = 51;
    constexpr double holding_hours = review_hours + .25;
    te::HedgeForecastMarket market{100, 0, holding_hours * 3600, .01, 1, 1, &clock, start};
    auto contract = Contract(2000, 99.95);
    contract.option.expiry = 4. * 86400 / te::kSecondsPerYear;
    const auto entry = te::PriceDeltaGamma(contract.right, contract.option);
    contract.delta = entry.delta;
    contract.gamma = entry.gamma;
    auto later = contract.option;
    later.expiry -= review_hours * 3600 / te::kSecondsPerYear;
    const auto at_review = te::PriceDeltaGamma(contract.right, later);
    te::HedgeBandPolicy policy;
    policy.hedge_band = .55;
    const auto open = te::DecideDeltaHedge(policy, contract.futures_per_delta, entry, 0, market.tick, market.cost_ticks);
    const auto order = te::DecideDeltaHedge(policy, contract.futures_per_delta, at_review, open.order,
                                           market.tick, market.cost_ticks).order;
    CHECK(order != 0);
    auto effective = contract;
    effective.dynamics = te::FrozenSmileDynamics{
        {contract.option.vol * contract.option.vol * contract.option.expiry, 0, 0, 0, .2}, 0, 0};
    for (auto method : kForecastMethods) {
        const te::HedgeCostSettings cfg{true, method, 16, 3600, 42};
        const auto standard = Forecast(contract, market, .55, cfg);
        const auto modeled = Forecast(effective, market, .55, cfg);
        CHECK(standard.volume == std::abs(order) && standard.closing == std::abs(open.order + order));
        CHECK(modeled.volume == standard.volume && modeled.total() == standard.total());
    }
}

void HeldInventory() {
    const te::HedgeForecastMarket market{100, .3, 3600, .01, 1, 2};
    for (auto method : kForecastMethods) {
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

void ReachableLiquidation() {
    constexpr double day = 86400;
    constexpr int reference_paths = 16384;
    const te::HedgeForecastMarket market{100, .6, day, .01, 1, 1};
    const te::HedgeCostSettings mc{true, te::HedgeCostMethod::MonteCarlo, 4096, 600, 42};
    auto ref_settings = mc;
    ref_settings.seed = 867;
    ref_settings.paths = reference_paths;
    auto c = Contract(1);
    c.option.vol = .1;
    c.option.expiry = 2 * day / te::kSecondsPerYear;
    // With a half-lot band, the last review alone determines the vanilla
    // inventory: one lot precisely on the hedged side of delta = +/-0.5.
    const double last_review = (day - mc.time_step_seconds) / te::kSecondsPerYear;
    const double remaining = c.option.expiry - last_review;
    const double sigma = market.rv * std::sqrt(last_review);
    const double normal_threshold = (.5 * market.rv * market.rv * last_review -
                                     .5 * c.option.vol * c.option.vol * remaining) / sigma;
    const double call_liquidation = .5 * std::erfc(normal_threshold / std::sqrt(2.));
    for (auto right : {te::OptionRight::Call, te::OptionRight::Put}) {
        c.right = right;
        const auto greeks = te::PriceGreeks(right, c.option);
        c.delta = greeks.delta;
        c.gamma = greeks.gamma;
        const auto ref = StepHedge(c, market, .5, ref_settings, [&](double f, double years) {
            auto spec = c.option;
            spec.forward = f;
            spec.expiry -= years;
            return te::PriceGreeks(right, spec).delta;
        });
        const double exact = right == te::OptionRight::Call ? call_liquidation : 1 - call_liquidation;
        CHECK(std::abs(ref.closing.Mean(reference_paths) - exact) <=
              5 * std::sqrt(exact * (1 - exact) / reference_paths));
        for (auto method : kForecastMethods) {
            auto cfg = mc;
            cfg.method = method;
            const int samples = method == te::HedgeCostMethod::MonteCarlo ? cfg.paths : 256;
            const double tolerance = MeanTolerance(ref.closing, reference_paths, samples);
            const auto priced = Forecast(c, market, .5, cfg);
            CHECK(priced.initial == (right == te::OptionRight::Call ? 1 : 0));
            CHECK(priced.closing >= 0 && priced.closing <= 1);
            CHECK(std::abs(priced.closing - ref.closing.Mean(reference_paths)) <= tolerance);
            if (method == te::HedgeCostMethod::Analytical) {
                const double sign = static_cast<int>(right);
                CHECK(std::abs(priced.closing - exact) < 1e-12);
                CHECK(priced.volume == priced.count);
                CHECK(std::abs(priced.count - ref.count.Mean(reference_paths)) <=
                      MeanTolerance(ref.count, reference_paths, reference_paths));
                const auto dynamic = Forecast(c, market, 0, cfg);
                CHECK(dynamic.closing == priced.closing && dynamic.rebalance == priced.rebalance);
                auto short_option = c;
                short_option.futures_per_delta = -1;
                const auto mirrored = Forecast(short_option, market, .5, cfg);
                CHECK(mirrored.initial == priced.initial && mirrored.rebalance == priced.rebalance &&
                      mirrored.closing == priced.closing);

                // The first review starts from executed inventory, while later
                // reviews and liquidation depend only on the price process.
                auto held = c;
                held.starting_position = -sign;
                held.delta = .5 * sign;
                auto single = market;
                single.holding_seconds = cfg.time_step_seconds + 1;
                const auto from_hedged = Forecast(held, single, .5, cfg);
                held.starting_position = 0;
                const auto from_flat = Forecast(held, single, .5, cfg);
                CHECK(from_hedged.initial == 0 && from_flat.initial == 0);
                CHECK(from_hedged.closing == from_flat.closing && from_flat.count == from_flat.closing);
                CHECK(std::abs(from_hedged.count + from_flat.count - 1) < 1e-12);
            } else {
                CHECK(std::abs(priced.closing - exact) <= 5 * std::sqrt(exact * (1 - exact) / samples));
            }
            std::cout << "liquidation " << static_cast<int>(right) << ' ' << te::HedgeCostMethodName(method)
                      << " adjustment=" << priced.initial << " rebalance=" << priced.rebalance
                      << " closing=" << priced.closing << " reference=" << ref.closing.Mean(reference_paths)
                      << " exact=" << exact << " tolerance=" << tolerance << '\n';

            c.starting_position = right == te::OptionRight::Call ? -5 : 5;
            const auto outside = Forecast(c, market, 6, cfg);
            CHECK(outside.initial == 0 && outside.rebalance == 0 && outside.closing == 5);
            const auto adjusted = Forecast(c, market, .5, cfg);
            CHECK(adjusted.initial >= 4 && adjusted.initial <= 5 && adjusted.closing <= 1);
            c.starting_position = 0;
        }
    }

    // Flat SVI smile with positive beta. The effective call delta can exceed 1.
    c = Contract(1);
    c.dynamics = te::FrozenSmileDynamics{{.04, 0, 0, 0, .2}, 0, 2.5};
    const auto effective = [&](double f, double years) {
        auto spec = c.option;
        spec.forward = f;
        spec.expiry -= years;
        spec.vol = std::sqrt(.04 / c.option.expiry) + 2.5 * std::log(f / market.forward);
        const auto g = te::PriceGreeks(c.right, spec);
        return g.delta + g.vega * 2.5 / f;
    };
    c.delta = effective(100, 0);
    const auto ref = StepHedge(c, market, .5, ref_settings, effective);
    for (auto method : kForecastMethods) {
        auto cfg = mc;
        cfg.method = method;
        const int samples = method == te::HedgeCostMethod::MonteCarlo ? cfg.paths : 256;
        const double tolerance = MeanTolerance(ref.closing, reference_paths, samples);
        const auto priced = Forecast(c, market, .5, cfg);
        CHECK(priced.initial == 2 && priced.closing > 1);
        CHECK(std::abs(priced.closing - ref.closing.Mean(reference_paths)) <= tolerance);
        std::cout << "liquidation effective " << te::HedgeCostMethodName(method)
                  << " adjustment=" << priced.initial << " rebalance=" << priced.rebalance
                  << " closing=" << priced.closing << " reference=" << ref.closing.Mean(reference_paths)
                  << " tolerance=" << tolerance << '\n';
    }

    auto flat = market;
    flat.rv = 0;
    flat.cost_per_contract = 2;
    for (auto method : kForecastMethods) {
        auto cfg = mc;
        cfg.method = method;
        for (auto right : {te::OptionRight::Call, te::OptionRight::Put}) {
            auto balanced = Contract(12, 100 * std::exp(.5 * .2 * .2));
            balanced.right = right;
            balanced.delta = te::PriceGreeks(right, balanced.option).delta;
            balanced.starting_position = -6 * static_cast<int>(right);
            const auto priced = Forecast(balanced, flat, 3, cfg);
            CHECK(priced.initial == 0 && priced.rebalance == 0 && priced.closing == 12);
            const auto empty = Forecast(Contract(1), flat, 3, cfg);
            CHECK(empty.initial == 0 && empty.rebalance == 0 && empty.closing == 0);
        }
    }
}


void PortfolioHedgeForecast() {
    te::HedgeBandPolicy policy;
    policy.hedge_band = .5;
    auto c = Contract(1, 100 * std::exp(.5 * .2 * .2));
    c.delta = .5;
    auto p = c;
    p.right = te::OptionRight::Put;
    p.delta = -.5;
    p.futures_per_delta = 2; // Different option multiplier and FX against the same future.
    const std::array legs{c, p};
    const std::vector<std::vector<te::HedgeLegQuantity>> alternatives{
        {{0, 4}}, {{0, 4}, {1, 2}}, {{0, 4}, {1, 1}}, {},
    };
    const te::HedgeForecastMarket market{100, 0, 180, .01, 1, 2};
    for (auto method : kForecastMethods) {
        te::HedgeCostSettings settings;
        settings.method = method;
        settings.seed = 42;
        settings.paths = 2048;
        settings.time_step_seconds = 60;
        const auto at_zero = te::ForecastPortfolioHedges(legs, alternatives, 0, market, policy, settings);
        CHECK(at_zero[1] && at_zero[1]->initial == 0 && at_zero[1]->total() == 0);
        CHECK(at_zero[0] && at_zero[1] && -1 - (at_zero[1]->total() - at_zero[0]->total()) > 0);
        const auto result = te::ForecastPortfolioHedges(legs, alternatives, -2, market, policy, settings);
        auto one = c;
        one.futures_per_delta = 4;
        one.starting_position = -2;
        const auto oracle = te::ForecastHedges(std::span(&one, 1), market, policy, settings);
        CHECK(oracle[0] && result[0] && oracle[0]->total() == result[0]->total());
        CHECK(result[1] && result[1]->initial == 4 && result[1]->closing == 0);
        CHECK(result[2] && result[2]->initial == 2 && result[2]->closing == 2);
        CHECK(result[3] && result[3]->initial == 4 && result[3]->closing == 0);
        const auto balance = te::DecideDeltaHedge(policy, 1, {0, 4 * c.gamma + 4 * p.gamma}, 0, .01, 1);
        CHECK(balance.order == 0 && c.gamma + p.gamma > 0);

        auto stochastic = market;
        stochastic.rv = .3;
        const std::vector<std::vector<te::HedgeLegQuantity>> single{{{0, 4}}};
        const auto single_portfolio = te::ForecastPortfolioHedges(legs, single, -2, stochastic, policy, settings);
        const auto single_legacy = te::ForecastHedges(std::span(&one, 1), stochastic, policy, settings);
        CHECK(single_portfolio[0] && single_legacy[0] &&
              std::abs(single_portfolio[0]->total() - single_legacy[0]->total()) < 1e-12);
        auto invalid = legs;
        invalid[1].option.vol = NAN;
        const auto rejected = te::ForecastPortfolioHedges(invalid, alternatives, -2, market, policy, settings);
        CHECK(rejected[0] && !rejected[1] && !rejected[2] && rejected[3]);
        settings.enabled = false;
        const auto disabled = te::ForecastPortfolioHedges(invalid, alternatives, -2, market, policy, settings);
        CHECK(disabled[1] && disabled[1]->total() == 0);
    }
}


void PortfolioHedgeOnTwoReviews() {
    constexpr int step = 12'000;
    const te::HedgeForecastMarket market{100, .5, 3 * step, .01, 1, 2};
    te::HedgeBandPolicy policy;
    policy.hedge_band = .5;
    auto c = Contract(1);
    c.option = {100, 100, .2, .01, 1};
    auto p = c;
    p.right = te::OptionRight::Put;
    c.delta = te::PriceDeltaGamma(c.right, c.option).delta;
    p.delta = te::PriceDeltaGamma(p.right, p.option).delta;
    p.futures_per_delta = 2;
    const std::array legs{c, p};
    const std::vector<std::vector<te::HedgeLegQuantity>> alternatives{{{0, 50}, {1, 10}}};
    te::HedgeCostSettings cfg;
    cfg.method = te::HedgeCostMethod::MonteCarlo;
    cfg.seed = 42;
    cfg.paths = 1;
    cfg.time_step_seconds = step;
    constexpr double actual = -5;
    const auto forecast = te::ForecastPortfolioHedges(legs, alternatives, actual, market, policy, cfg);
    CHECK(forecast[0]);
    if (!forecast[0]) return;

    const auto threshold_order = [](double delta, double position) {
        const double residual = delta + position;
        return std::abs(residual) > .5 ? std::llround(-residual) : 0;
    };
    const auto opening_order = threshold_order(50 * c.delta + 20 * p.delta, actual);
    double position = actual + opening_order;
    double log_move = 0, volume = 0;
    int count = 0;
    const double sigma = market.rv * std::sqrt(step / te::kSecondsPerYear);
    std::mt19937_64 rng(cfg.seed);
    std::normal_distribution<double> normal;
    for (int review : {1, 2}) {
        log_move += -.5 * sigma * sigma + sigma * normal(rng);
        const te::Black76 spec{100 * std::exp(log_move), 100, .2, .01 - review * step / te::kSecondsPerYear, 1};
        const double delta = 50 * te::PriceDeltaGamma(c.right, spec).delta +
                             20 * te::PriceDeltaGamma(p.right, spec).delta;
        const auto order = threshold_order(delta, position);
        position += order;
        volume += std::abs(order);
        count += order != 0;
    }
    CHECK(forecast[0]->initial == 2 * std::abs(opening_order));
    CHECK(forecast[0]->volume == volume && forecast[0]->count == count);
    CHECK(forecast[0]->rebalance == 2 * volume && forecast[0]->closing == 2 * std::abs(position));
}

void PortfolioDeterministicMonteCarlo() {
    auto call = Contract(1);
    call.delta = .8;
    auto put = call;
    put.right = te::OptionRight::Put;
    put.delta = -.2;
    const std::array legs{call, put};
    const std::vector<std::vector<te::HedgeLegQuantity>> positions{{{0, 3}, {1, 1}}};
    const te::HedgeForecastMarket market{100, .30, 59, .01, 1, 2};
    const te::HedgeCostSettings settings{true, te::HedgeCostMethod::MonteCarlo, 64, 60, 42};
    te::HedgeBandPolicy policy;
    policy.hedge_band = .5;
    const auto forecasts = te::ForecastPortfolioHedges(legs, positions, 1, market, policy, settings,
                                                      te::HedgeForecastDetail::Full);
    CHECK(forecasts.front());
    if (!forecasts.front()) return;
    const auto& result = *forecasts.front();
    // Delta 3*0.8 - 0.2 = 2.2 plus one actual future requires selling three lots.
    // Liquidation buys the resulting two short lots. The schedule has no reviews.
    CHECK(result.initial == 6 && result.rebalance == 0 && result.closing == 4 && result.total() == 10);
    CHECK(result.stddev == 0);
    CHECK(result.p50 == 10 && result.p90 == 10 && result.p95 == 10);
}

void EmptyPortfolioMonteCarloIsIndependentOfAlternatives() {
    const std::array legs{Contract(1, 99), Contract(1, 101)};
    const te::HedgeForecastMarket market{100, .30, 59, .01, 1, 2};
    const te::HedgeCostSettings settings{true, te::HedgeCostMethod::MonteCarlo, 64, 60, 42};
    std::vector<std::vector<te::HedgeLegQuantity>> alternatives{{}, {{0, 1}}};

    const auto check_empty = [&] {
        const auto results = te::ForecastPortfolioHedges(legs, alternatives, 1, market, {}, settings,
                                                         te::HedgeForecastDetail::Full);
        CHECK(results.front());
        if (!results.front()) return;
        const auto& empty = *results.front();
        // Flattening the one existing futures lot costs 2 in every path.
        CHECK(empty.initial == 2 && empty.total() == 2);
        CHECK(empty.stddev == 0 && empty.p50 == 2 && empty.p90 == 2 && empty.p95 == 2);
    };
    check_empty();
    alternatives.push_back({{0, 1}, {1, 1}});
    check_empty();
}

} // namespace
int main() {
    CandidateBlocksMatchSerial();
    Edges();
    AnalyticalSplitsCellsAtHedgeBoundary();
    AnalyticalFindsInteriorNoTradeInterval();
    FullResidualPercentageAllowsZeroTurnover();
    NearFullResidualPercentagePreservesTurnover();
    EffectiveGreeksFindInteriorNoTradeInterval();
    FixedBandPreservesTransitionMass();
    CostsOnlySkipsZeroTariffTurnover();
    AnalyticalIsIndependentOfSampling();
    DecisionAndLimits();
    PathsAndDistribution();
    DiscreteReviewGrid();
    Convergence();
    HeldInventory();
    TradingClockAndAnchorIv();
    ReachableLiquidation();
    PortfolioHedgeForecast();
    PortfolioHedgeOnTwoReviews();
    PortfolioDeterministicMonteCarlo();
    EmptyPortfolioMonteCarloIsIndependentOfAlternatives();
    return failures != 0;
}
