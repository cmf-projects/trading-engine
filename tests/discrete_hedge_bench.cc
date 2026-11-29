#include "strategy/gamma_scalping/discrete_hedge.hpp"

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
constexpr int kSizes = 10;

}  // namespace

int main() {
    const std::vector<te::HedgeMultiplier> multipliers = te::MakeHedgeMultipliers(te::DefaultHedgeMultipliers());
    const std::optional<te::DeltaThresholdBand> band = te::MakeDeltaThresholdBand(0.01, 100);
    const std::optional<te::LotRules> lots = te::MakeLotRules(1, 1);
    if (multipliers.size() != 6 || !band || !lots) {
        std::cerr << "scenario grid changed\n";
        return 1;
    }
    const double sizes[kSizes] = {1, 2, 5, 10, 20, 50, 100, -1, 8, 3};
    te::FuturesBook book;
    book.forward = 100;
    book.multiplier = 100;
    book.quotes_fresh = true;
    te::FuturesTradeCost cost;
    cost.unit_cost = 0.05;
    cost.cost_per_contract = 5;
    g_allocs = 0;
    double sink = 0;
    std::uint64_t filled = 0;
    const auto start = std::chrono::steady_clock::now();
    for (int strike = 0; strike < kStrikes; ++strike) {
        const double delta = 0.30 + 0.002 * strike;
        const double gamma = 0.01 + 0.0001 * strike;
        for (const double size : sizes) {
            te::PositionExposure position;
            position.delta = size * 100.0 * delta;
            position.gamma = std::abs(size) * 100.0 * gamma;
            position.delta_effective = size * 100.0 * (delta + 0.02);
            position.gamma_effective = std::abs(size) * 100.0 * (gamma + 0.002);
            position.effective_ok = true;
            const te::DeltaHedgeModel models[] = {te::DeltaHedgeModel::Standard,
                                                  te::DeltaHedgeModel::StickyMoneyness};
            for (const te::DeltaHedgeModel model : models) {
                for (const te::HedgeMultiplier& multiplier : multipliers) {
                    te::DiscreteHedge hedge;
                    te::FillDiscreteHedge(model, position, 0, book, cost, multiplier, *band, *lots, hedge);
                    if (hedge.status == te::DiscreteHedgeStatus::Valid) {
                        sink += hedge.dynamic_delta_threshold + hedge.executable_hedge_trade;
                        ++filled;
                    }
                }
            }
        }
    }
    const auto stop = std::chrono::steady_clock::now();
    const double us = std::chrono::duration<double, std::micro>(stop - start).count();
    std::cout << "50 strikes x 6 multipliers x 10 sizes x 2 models us=" << us << " allocs=" << g_allocs
              << " estimates=" << filled << " sink=" << sink << "\n";
    if (g_allocs != 0 || filled != 6000 || !(sink != 0.0)) {
        return 1;
    }
    return 0;
}
