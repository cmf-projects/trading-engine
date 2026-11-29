#include "strategy/gamma_scalping/gamma_score.hpp"

#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <iostream>
#include <new>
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

}  // namespace

int main() {
    std::vector<te::HoldingHorizon> horizons;
    for (const double seconds : te::DefaultHoldingSeconds()) {
        horizons.push_back(*te::MakeHoldingHorizon(seconds));
    }
    const te::TradeCost cost = te::MakeTradeCost(2.90, 3.10, 0.01, true);
    std::vector<te::StrikeAnalytics> rows(kStrikes);
    for (int i = 0; i < kStrikes; ++i) {
        rows[static_cast<std::size_t>(i)].strike = 80.0 + i;
        rows[static_cast<std::size_t>(i)].gamma = 0.01 + 0.0002 * i;
        rows[static_cast<std::size_t>(i)].gamma_effective = 0.012 + 0.0002 * i;
        te::FillGammaScores(rows[static_cast<std::size_t>(i)], 100, -6, 1e-8, true);
        rows[static_cast<std::size_t>(i)].option_spread = cost.spread;
        rows[static_cast<std::size_t>(i)].option_round_trip_cost = cost.round_trip;
    }
    std::vector<te::HorizonCost> out(static_cast<std::size_t>(kStrikes) * horizons.size());
    g_allocs = 0;
    const auto start = std::chrono::steady_clock::now();
    for (int i = 0; i < kStrikes; ++i) {
        for (std::size_t h = 0; h < horizons.size(); ++h) {
            te::FillCostBreakEven(rows[static_cast<std::size_t>(i)], 100, -6, 0.2, cost, horizons[h],
                                  out[static_cast<std::size_t>(i) * horizons.size() + h]);
        }
    }
    const auto stop = std::chrono::steady_clock::now();
    const double us = std::chrono::duration<double, std::micro>(stop - start).count();
    std::cout << "50 strikes x 8 horizons us=" << us << " allocs=" << g_allocs << "\n";
    return 0;
}
