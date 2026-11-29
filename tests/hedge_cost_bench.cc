#include "strategy/gamma_scalping/hedge_cost.hpp"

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
    const std::vector<te::RealizedVolScenario> vols = te::MakeVolScenarios(te::DefaultRealizedVolatilities());
    const std::vector<te::DeltaThresholdScenario> bands = te::MakeDeltaThresholds(te::DefaultDeltaThresholds());
    if (horizons.size() != 8 || vols.size() != 7 || bands.size() != 5) {
        std::cerr << "scenario grid changed\n";
        return 1;
    }
    const te::FuturesHedgeMarket book = te::MakeFuturesHedgeMarket(100, 99.96, 100.04, 0.005, 0.005, true);
    std::vector<te::OptionHedgeGamma> options(kStrikes);
    for (int i = 0; i < kStrikes; ++i) {
        options[static_cast<std::size_t>(i)] =
            te::MakeOptionHedgeGamma(0.01 + 0.0002 * i, 0.012 + 0.0002 * i, true);
    }
    const std::size_t per_strike = horizons.size() * vols.size() * bands.size();
    std::vector<te::HedgeCostEstimate> out(per_strike);
    g_allocs = 0;
    double sink = 0;
    std::uint64_t filled = 0;
    const auto start = std::chrono::steady_clock::now();
    for (const te::OptionHedgeGamma& option : options) {
        if (!te::FillHedgeGrid(option, book, horizons, vols, bands, 0.25, out)) {
            std::cerr << "grid rejected\n";
            return 1;
        }
        for (const te::HedgeCostEstimate& row : out) {
            if (row.expected_hedge_cost) {
                sink += *row.expected_hedge_cost;
                ++filled;
            }
            if (row.expected_hedge_cost_effective) {
                sink += *row.expected_hedge_cost_effective;
                ++filled;
            }
        }
    }
    const auto stop = std::chrono::steady_clock::now();
    const double us = std::chrono::duration<double, std::micro>(stop - start).count();
    std::cout << "50 strikes x 8 horizons x 7 rv x 5 thresholds us=" << us << " allocs=" << g_allocs
              << " estimates=" << filled << " sink=" << sink << "\n";
    if (g_allocs != 0 || filled != 28000 || !(sink > 0.0)) {
        return 1;
    }
    return 0;
}
