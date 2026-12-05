#include "strategy/gamma_scalping/hedge_forecast.hpp"
#include "strategy/gamma_scalping/gamma_score.hpp"

#include <algorithm>
#include <chrono>
#include <iomanip>
#include <initializer_list>
#include <iostream>
#include <stdexcept>
#include <string_view>
#include <vector>

namespace {

constexpr auto kMethods = {te::HedgeCostMethod::Analytical, te::HedgeCostMethod::FastMonteCarlo,
                           te::HedgeCostMethod::MonteCarlo};

std::vector<te::HedgeContract> Contracts(int strikes) {
    std::vector<te::HedgeContract> contracts;
    for (int i = 0; i < strikes; ++i) {
        const double strike = strikes == 1 ? 100. : 90. + 20. * i / (strikes - 1);
        const auto right = i % 2 == 0 ? te::OptionRight::Call : te::OptionRight::Put;
        const te::Black76 option{100, strike, .20, 1, 1};
        const auto g = te::PriceDeltaGamma(right, option);
        contracts.push_back({option, right, 100, g.delta, g.gamma, {}});
    }
    return contracts;
}

double Percentile(std::span<const double> sorted, double quantile) {
    return sorted[static_cast<size_t>(std::ceil(quantile * sorted.size())) - 1];
}

void Benchmark(double holding_seconds, int repetitions, std::initializer_list<int> chain_sizes) {
    const te::HedgeForecastMarket market{100, .30, holding_seconds, .01, 1, .10};
    te::HedgeBandPolicy policy;
    policy.hedge_band = .55;
    std::cout << "strikes\tmethod\tp50_ms\tp95_ms\tp99_ms\ttotal_MAE\ttotal_relative_MAE_pct"
                 "\trebalance_MAE\tclosing_MAE\n";
    for (const int strikes : chain_sizes) {
        const auto contracts = Contracts(strikes);
        const auto reference = te::ForecastHedges(contracts, market, policy,
                                                 {true, te::HedgeCostMethod::MonteCarlo, 16384, 60, 867});
        for (const auto method : kMethods) {
            const te::HedgeCostSettings settings{true, method, 1000, 60, 42};
            const auto estimate = te::ForecastHedges(contracts, market, policy, settings);
            double absolute = 0, relative = 0, rebalance = 0, closing = 0;
            for (size_t i = 0; i < reference.size(); ++i) {
                const auto& expected = reference[i].value();
                const auto& priced = estimate[i].value();
                const double error = std::abs(priced.total() - expected.total());
                absolute += error;
                relative += error / expected.total();
                rebalance += std::abs(priced.rebalance - expected.rebalance);
                closing += std::abs(priced.closing - expected.closing);
            }
            std::vector<double> times;
            times.reserve(repetitions);
            for (int rep = 0; rep < repetitions; ++rep) {
                const auto begin = std::chrono::steady_clock::now();
                const auto result = te::ForecastHedges(contracts, market, policy, settings);
                times.push_back(std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - begin).count());
                if (!result.back())
                    throw std::runtime_error("unpriceable benchmark");
            }
            std::ranges::sort(times);
            std::cout << strikes << '\t' << te::HedgeCostMethodName(method) << '\t' << Percentile(times, .50)
                      << '\t' << Percentile(times, .95) << '\t' << Percentile(times, .99) << '\t'
                      << absolute / strikes << '\t' << relative * 100 / strikes << '\t' << rebalance / strikes
                      << '\t' << closing / strikes << std::endl;
        }
    }
}

void BenchmarkPortfolioGrid() {
    const te::HedgeCostSettings settings{true, te::HedgeCostMethod::Analytical, 1, 60, 42};
    te::HedgeBandPolicy policy;
    policy.hedge_band = .55;
    auto legs = Contracts(2);
    for (std::size_t i = 0; i < legs.size(); ++i) {
        auto& leg = legs[i];
        leg.option.strike = 100 + 2 * i;
        leg.futures_per_delta = 20;
        const auto greeks = te::PriceDeltaGamma(leg.right, leg.option);
        leg.delta = greeks.delta;
        leg.gamma = greeks.gamma;
    }
    const std::vector<std::vector<te::HedgeLegQuantity>> alternatives{{{0, 1}, {1, 1}}, {{0, 2}, {1, 1}}};
    std::cout << "reviews\twidth\tp50_ms\tbase_rebalance\tbase_closing\tcandidate_rebalance\tcandidate_closing\n";
    for (const int reviews : {60, 240}) {
        const te::HedgeForecastMarket market{100, .30, 60. * reviews + 1., .01, 1, .10};
        const auto predict = [&] { return te::ForecastPortfolioHedges(legs, alternatives, -2, market, policy, settings); };
        const auto reference = predict();
        if (!reference.front() || !reference.back()) throw std::runtime_error("unpriceable portfolio benchmark");
        std::vector<double> times;
        for (int rep = 0; rep < 11; ++rep) {
            const auto start = std::chrono::steady_clock::now();
            const auto forecasts = predict();
            times.push_back(std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count());
            if (!forecasts.front() || !forecasts.back()) throw std::runtime_error("unpriceable portfolio benchmark");
        }
        std::ranges::sort(times);
        std::cout << reviews << '\t' << reference.front()->analytical_grid_width << '\t' << Percentile(times, .50)
                  << '\t' << reference.front()->rebalance << '\t' << reference.front()->closing << '\t'
                  << reference.back()->rebalance << '\t' << reference.back()->closing << '\n';
    }
}

struct ObservedDelta {
    double elapsed, option_delta;
};

te::HedgeForecast ReplayGrid(std::span<const ObservedDelta> observations, int step,
                             const te::HedgeForecastMarket& market, const te::HedgeBandPolicy& policy) {
    te::HedgeForecast result;
    double position = 0;
    const auto reviews = te::HedgeReviewTimes(market, step);
    auto review = reviews.begin();
    bool initial = true;
    for (const auto& [elapsed, delta] : observations) {
        if (!initial && (review == reviews.end() || elapsed < *review))
            continue;
        while (review != reviews.end() && *review <= elapsed) {
            ++review;
        }
        const int order = te::DecideDeltaHedge(policy, 1, {delta, 0}, position, market.tick, market.cost_ticks).order;
        if (initial) {
            result.initial = std::abs(order) * market.cost_per_contract;
            initial = false;
        } else {
            result.volume += std::abs(order);
        }
        position += order;
    }
    const int close = te::DecideDeltaHedge(policy, 0, {}, position, market.tick, market.cost_ticks,
                                           te::HedgeAction::Flatten).order;
    result.closing = std::abs(close) * market.cost_per_contract;
    result.rebalance = result.volume * market.cost_per_contract;
    return result;
}

// Compare forecasts from identical entry snapshots supplied by the replay script.
void ReplayForecasts(const te::Config* cfg = nullptr) {
    std::cout << "episode\tstep_seconds\tmethod\trebalance_lots\tinitial_lots\tclosing_lots\tstatus\tp90\tp95\n";
    te::MarketTime clock;
    if (cfg) {
        clock.Configure(cfg->market_time);
    }
    std::string episode;
    double strike, iv, tenor, scale, band;
    char side;
    te::HedgeForecastMarket market;
    size_t count;
    while (std::cin >> episode) {
        if (!(std::cin >> side >> strike >> iv >> tenor >> scale >> band >> market.forward >> market.rv
                       >> market.holding_seconds >> market.tick >> market.cost_ticks >> count) ||
            (side != 'C' && side != 'P')) {
            throw std::runtime_error("invalid replay snapshot");
        }
        market.cost_per_contract = 1;
        auto historical_market = market;
        if (cfg) {
            if (!(std::cin >> market.time_ns >> historical_market.time_ns >> historical_market.holding_seconds)) {
                throw std::runtime_error("missing replay clock");
            }
            market.clock = historical_market.clock = &clock;
        }
        std::vector<ObservedDelta> observations(count);
        for (auto& [elapsed, delta] : observations) {
            if (!(std::cin >> elapsed >> delta))
                throw std::runtime_error("incomplete replay observations");
        }
        const auto right = side == 'C' ? te::OptionRight::Call : te::OptionRight::Put;
        const te::Black76 option{market.forward, strike, iv, tenor, 1};
        const auto g = te::PriceDeltaGamma(right, option);
        const te::HedgeContract contract{option, right, scale, g.delta, g.gamma, {}};
        te::HedgeBandPolicy policy;
        policy.hedge_band = band;
        if (cfg) {
            policy.hedge_max_residual_delta = cfg->hedge_max_residual_delta;
        }
        const bool after_expiry = market.holding_seconds > tenor * te::kSecondsPerYear;
        for (const int step : {600, 120, 60, 30, 10}) {
            const auto write = [&](std::string_view method, const te::HedgeForecast* out, std::string_view status) {
                std::cout << episode << '\t' << step << '\t' << method << '\t';
                if (out) {
                    std::cout << out->volume << '\t' << out->initial << '\t' << out->closing;
                } else {
                    std::cout << "nan\tnan\tnan";
                }
                std::cout << '\t' << status << '\t' << (out ? out->p90 : NAN) << '\t' << (out ? out->p95 : NAN) << '\n';
            };
            if (after_expiry) {
                write("historical_grid", nullptr, "after_expiry");
            } else if (observations.empty()) {
                write("historical_grid", nullptr, "missing_observations");
            } else {
                const auto historical = ReplayGrid(observations, step, historical_market, policy);
                write("historical_grid", &historical, "ok");
            }
            for (const auto method : kMethods) {
                const auto priced = te::ForecastHedges(std::span(&contract, 1), market, policy,
                                                      {true, method, 4096, step, 42});
                const auto& out = priced.front();
                const auto status = out ? "ok" : after_expiry ? "after_expiry" : "unpriceable_forecast";
                write(te::HedgeCostMethodName(method), out ? &*out : nullptr, status);
            }
        }
    }
    if (!std::cin.eof())
        throw std::runtime_error("invalid replay snapshot");
}

}  // namespace

int main(int argc, char** argv) {
    std::cout << std::setprecision(10);
    if (argc == 2 && std::string_view(argv[1]) == "--replay")
        ReplayForecasts();
    else if (argc == 3 && std::string_view(argv[1]) == "--replay") {
        const auto cfg = te::LoadConfig(argv[2]);
        ReplayForecasts(&cfg);
    } else if (argc == 2 && std::string_view(argv[1]) == "--portfolio-grid")
        BenchmarkPortfolioGrid();
    else if (argc == 2 && std::string_view(argv[1]) == "--long")
        Benchmark(72. * 3600, 11, {1});
    else
        Benchmark(3600, 101, {30, 40, 50});
}
