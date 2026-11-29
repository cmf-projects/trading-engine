#include "strategy/gamma_scalping/portfolio.hpp"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <iostream>
#include <new>
#include <vector>

namespace {

std::uint64_t g_allocs = 0;

}  // namespace

__attribute__((noinline)) void* operator new(std::size_t n) {
    ++g_allocs;
    if (void* ptr = std::malloc(n == 0 ? 1 : n)) {
        return ptr;
    }
    throw std::bad_alloc();
}

void* operator new[](std::size_t n) { return operator new(n); }

__attribute__((noinline)) void operator delete(void* ptr) noexcept { std::free(ptr); }

__attribute__((noinline)) void operator delete[](void* ptr) noexcept { std::free(ptr); }

__attribute__((noinline)) void operator delete(void* ptr, std::size_t) noexcept { operator delete(ptr); }

__attribute__((noinline)) void operator delete[](void* ptr, std::size_t) noexcept { operator delete[](ptr); }

namespace {

te::PortfolioLeg MakeLeg(int id) {
    te::PortfolioLeg leg;
    leg.instrument_id = id;
    leg.strike = 80.0 + (id % 40);
    leg.option_type = id % 2 == 0 ? 1 : -1;
    leg.delta = leg.option_type > 0 ? 0.15 + 0.01 * (id % 10) : -0.15 - 0.01 * (id % 10);
    leg.gamma = 0.01 + 0.001 * (id % 5);
    leg.theta = -4.0 - (id % 3);
    leg.vega = 8;
    leg.vanna = 0.05;
    leg.volga = 1;
    leg.delta_effective = leg.delta;
    leg.gamma_effective = leg.gamma;
    leg.effective_ok = true;
    leg.bid = 0.80;
    leg.ask = 0.90;
    leg.option_multiplier = 100;
    leg.quantity_step = 1;
    leg.hard_valid = true;
    leg.economic_pass = true;
    return leg;
}

te::PortfolioSpec MakeSpec() {
    te::PortfolioSpec spec;
    spec.forward = 100;
    spec.holding_seconds = 7.0 * 86400.0;
    spec.forecast_rv = 0.45;
    spec.forecast_valid = true;
    spec.threshold_multiplier = 5;
    spec.futures.forward = 100;
    spec.futures.bid = 99.96;
    spec.futures.ask = 100.04;
    spec.futures.multiplier = 50;
    spec.futures.fee_per_contract = 0.5;
    spec.futures.quotes_fresh = true;
    spec.lot = *te::MakeLotRules(1, 1);
    spec.band = *te::MakeDeltaThresholdBand(1e-3, 50);
    spec.expiration = 1;
    return spec;
}

double Micros(std::chrono::steady_clock::time_point start, std::chrono::steady_clock::time_point stop) {
    return std::chrono::duration<double, std::micro>(stop - start).count();
}

}  // namespace

int main() {
    const te::PortfolioSpec spec = MakeSpec();
    te::PortfolioLimits limits;
    limits.max_quantity_per_instrument = 2;
    limits.option_premium_budget = 1e9;
    te::OptimizerConfig config;
    config.run_pairs = false;
    config.run_exhaustive = false;
    config.run_multistart = false;
    config.run_local = false;
    config.max_iterations = 8;
    config.unguided_quantity_cap = 2;

    const int sizes[] = {10, 20, 50, 100};
    bool price_clean = true;
    for (const int n : sizes) {
        std::vector<te::PortfolioLeg> legs;
        legs.reserve(static_cast<std::size_t>(n));
        for (int i = 0; i < n; ++i) {
            legs.push_back(MakeLeg(i + 1));
        }
        std::vector<double> quantities(static_cast<std::size_t>(n), 0.0);
        quantities[0] = 1;
        if (n > 1) {
            quantities[1] = 1;
        }

        g_allocs = 0;
        const auto agg_start = std::chrono::steady_clock::now();
        const te::PortfolioTotals totals = te::SumTotals(legs, quantities);
        const auto agg_stop = std::chrono::steady_clock::now();
        const std::uint64_t agg_allocs = g_allocs;

        g_allocs = 0;
        const auto price_start = std::chrono::steady_clock::now();
        const te::PortfolioSnapshot priced = te::PricePortfolio(legs, quantities, spec, limits, false);
        const auto price_stop = std::chrono::steady_clock::now();
        const std::uint64_t price_allocs = g_allocs;

        g_allocs = 0;
        te::PortfolioTotals moving;
        const auto inc_start = std::chrono::steady_clock::now();
        te::ApplyQuantityChange(moving, legs[0], 0, 1);
        if (n > 1) {
            te::ApplyQuantityChange(moving, legs[1], 0, 1);
        }
        const auto inc_stop = std::chrono::steady_clock::now();
        const std::uint64_t inc_allocs = g_allocs;
        if (!priced.priced || !te::TotalsClose(moving, totals, 1e-8) || agg_allocs != 0 || price_allocs != 0 ||
            inc_allocs != 0) {
            price_clean = false;
        }

        std::vector<double> q(static_cast<std::size_t>(n), 0.0);
        g_allocs = 0;
        const auto single_start = std::chrono::steady_clock::now();
        const te::SearchOutcome single = te::SearchSingle(legs, spec, limits, config, q);
        const auto single_stop = std::chrono::steady_clock::now();
        const std::uint64_t single_allocs = g_allocs;

        std::fill(q.begin(), q.end(), 0.0);
        g_allocs = 0;
        const auto pair_start = std::chrono::steady_clock::now();
        const te::SearchOutcome pairs = te::SearchPairs(legs, spec, limits, config, q);
        const auto pair_stop = std::chrono::steady_clock::now();
        const std::uint64_t pair_allocs = g_allocs;

        std::fill(q.begin(), q.end(), 0.0);
        g_allocs = 0;
        const auto greedy_start = std::chrono::steady_clock::now();
        const te::SearchOutcome greedy = te::SearchGreedy(legs, spec, limits, config, q);
        const auto greedy_stop = std::chrono::steady_clock::now();
        const std::uint64_t greedy_allocs = g_allocs;

        g_allocs = 0;
        const auto local_start = std::chrono::steady_clock::now();
        const te::SearchOutcome local = te::SearchLocal(legs, spec, limits, config, q);
        const auto local_stop = std::chrono::steady_clock::now();
        const std::uint64_t local_allocs = g_allocs;

        std::cout << "n=" << n << " agg_us=" << Micros(agg_start, agg_stop) << " price_us=" << Micros(price_start, price_stop)
                  << " inc_us=" << Micros(inc_start, inc_stop) << "\n  single_us=" << Micros(single_start, single_stop)
                  << " evals=" << single.evaluations << " allocs=" << single_allocs
                  << " pair_us=" << Micros(pair_start, pair_stop) << " evals=" << pairs.evaluations
                  << " allocs=" << pair_allocs << "\n  greedy_us=" << Micros(greedy_start, greedy_stop)
                  << " evals=" << greedy.evaluations << " allocs=" << greedy_allocs
                  << " local_us=" << Micros(local_start, local_stop) << " evals=" << local.evaluations
                  << " allocs=" << local_allocs << "\n";
    }

    std::vector<te::PortfolioLeg> sample;
    for (int i = 0; i < 20; ++i) {
        sample.push_back(MakeLeg(100 + i));
    }
    std::vector<double> sample_us;
    sample_us.reserve(31);
    for (int run = 0; run < 31; ++run) {
        std::vector<double> q(sample.size(), 0.0);
        const auto start = std::chrono::steady_clock::now();
        (void)te::SearchGreedy(sample, spec, limits, config, q);
        sample_us.push_back(Micros(start, std::chrono::steady_clock::now()));
    }
    std::sort(sample_us.begin(), sample_us.end());
    std::cout << "greedy20_us p50=" << sample_us[15] << " p95=" << sample_us[29] << " p99=" << sample_us[30] << "\n";
    if (!price_clean || sample_us[15] <= 0.0) {
        return 1;
    }
    return 0;
}
