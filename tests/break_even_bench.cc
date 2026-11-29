#include "strategy/gamma_scalping/break_even.hpp"
#include "strategy/gamma_scalping/hedge_cost.hpp"

#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <iostream>
#include <new>
#include <optional>
#include <vector>

namespace {

std::uint64_t g_allocs = 0;

}  // namespace

void* operator new(std::size_t n) {
    ++g_allocs;
    if (void* ptr = std::malloc(n == 0 ? 1 : n)) {
        return ptr;
    }
    throw std::bad_alloc();
}

void* operator new[](std::size_t n) { return operator new(n); }

void operator delete(void* ptr) noexcept { std::free(ptr); }

void operator delete[](void* ptr) noexcept { std::free(ptr); }

void operator delete(void* ptr, std::size_t) noexcept { std::free(ptr); }

void operator delete[](void* ptr, std::size_t) noexcept { std::free(ptr); }

namespace {

constexpr int kStrikes = 50;

double WithCosts(double bare, double round_trip, double gamma, double forward, double inv_year) {
    const double inside = bare * bare + 2.0 * round_trip * inv_year / (gamma * forward * forward);
    return std::sqrt(inside);
}

}  // namespace

int main() {
    std::vector<te::HoldingHorizon> horizons;
    for (const double seconds : te::DefaultHoldingSeconds()) {
        horizons.push_back(*te::MakeHoldingHorizon(seconds));
    }
    const std::span<const double> thresholds = te::DefaultDeltaThresholds();
    if (horizons.size() != 8 || thresholds.size() != 5) {
        std::cerr << "scenario grid changed\n";
        return 1;
    }
    te::TotalBreakEvenMarket market;
    market.forward = 100;
    market.theta = -6;
    market.option_round_trip = 0.22;
    market.hedge_unit_cost = 0.05;
    market.quotes_ok = true;

    struct Prepared {
        te::TotalBreakEvenModel classic;
        te::TotalBreakEvenModel effective;
        std::vector<std::optional<double>> classic_costs;
        std::vector<std::optional<double>> effective_costs;
    };
    std::vector<Prepared> prepared(kStrikes);
    for (int i = 0; i < kStrikes; ++i) {
        Prepared& item = prepared[static_cast<std::size_t>(i)];
        item.classic.gamma = 0.01 + 0.0002 * i;
        item.effective.gamma = 0.012 + 0.0002 * i;
        item.classic.break_even_rv =
            std::sqrt(2.0 * 6.0 / (item.classic.gamma * market.forward * market.forward));
        item.effective.break_even_rv =
            std::sqrt(2.0 * 6.0 / (item.effective.gamma * market.forward * market.forward));
        item.classic_costs.resize(horizons.size());
        item.effective_costs.resize(horizons.size());
        for (std::size_t h = 0; h < horizons.size(); ++h) {
            item.classic_costs[h] = WithCosts(*item.classic.break_even_rv, market.option_round_trip,
                                              item.classic.gamma, market.forward, horizons[h].inv_year_fraction);
            item.effective_costs[h] =
                WithCosts(*item.effective.break_even_rv, market.option_round_trip, item.effective.gamma,
                          market.forward, horizons[h].inv_year_fraction);
        }
    }
    std::vector<te::TotalBreakEven> out(horizons.size() * thresholds.size());
    g_allocs = 0;
    double sink = 0;
    std::uint64_t filled = 0;
    const auto start = std::chrono::steady_clock::now();
    for (const Prepared& item : prepared) {
        if (!te::FillTotalBreakEvenGrid(market, item.classic, horizons, item.classic_costs, thresholds, 0.25,
                                        out)) {
            std::cerr << "grid rejected\n";
            return 1;
        }
        for (const te::TotalBreakEven& row : out) {
            if (row.status == te::TotalBreakEvenStatus::Valid && row.break_even_rv_total) {
                sink += *row.break_even_rv_total;
                ++filled;
            }
        }
        if (!te::FillTotalBreakEvenGrid(market, item.effective, horizons, item.effective_costs, thresholds, 0.25,
                                        out)) {
            std::cerr << "grid rejected\n";
            return 1;
        }
        for (const te::TotalBreakEven& row : out) {
            if (row.status == te::TotalBreakEvenStatus::Valid && row.break_even_rv_total) {
                sink += *row.break_even_rv_total;
                ++filled;
            }
        }
    }
    const auto stop = std::chrono::steady_clock::now();
    const double us = std::chrono::duration<double, std::micro>(stop - start).count();
    std::cout << "50 strikes x 8 horizons x 5 thresholds x 2 models us=" << us << " allocs=" << g_allocs
              << " estimates=" << filled << " sink=" << sink << "\n";
    if (g_allocs != 0 || filled != 4000 || !(sink > 0.0)) {
        return 1;
    }
    return 0;
}
