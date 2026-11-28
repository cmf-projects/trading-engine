#include "strategy/dynamic_hedge.hpp"

#include <chrono>
#include <cmath>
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
    const std::vector<te::HedgeMultiplier> multipliers = te::MakeHedgeMultipliers(te::DefaultHedgeMultipliers());
    const std::optional<te::DeltaThresholdBand> band = te::MakeDeltaThresholdBand(1e-6, 10);
    if (multipliers.size() != 7 || !band) {
        std::cerr << "scenario grid changed\n";
        return 1;
    }
    double classic_gamma[kStrikes];
    double effective_gamma[kStrikes];
    for (int i = 0; i < kStrikes; ++i) {
        classic_gamma[i] = 0.01 + 0.0002 * i;
        effective_gamma[i] = 0.012 + 0.0002 * i;
    }
    std::vector<te::DynamicHedge> out(multipliers.size());
    g_allocs = 0;
    double sink = 0;
    std::uint64_t filled = 0;
    const auto start = std::chrono::steady_clock::now();
    for (int i = 0; i < kStrikes; ++i) {
        te::DynamicHedgeView view;
        view.delta = 0.20;
        view.futures_position = -0.15;
        view.hedge_unit_cost = 0.05;
        view.break_even_rv_with_costs = 0.40;
        view.quotes_fresh = true;
        view.model_ok = true;
        const te::DeltaHedgeModel models[] = {te::DeltaHedgeModel::Standard, te::DeltaHedgeModel::StickyMoneyness};
        const double gammas[] = {classic_gamma[i], effective_gamma[i]};
        const double deltas[] = {0.20, 0.18};
        for (int model = 0; model < 2; ++model) {
            view.model = models[model];
            view.gamma = gammas[model];
            view.delta = deltas[model];
            if (!te::FillDynamicHedgeGrid(view, *band, multipliers, out)) {
                std::cerr << "grid rejected\n";
                return 1;
            }
            for (const te::DynamicHedge& row : out) {
                if (row.status == te::DynamicHedgeStatus::Valid) {
                    sink += row.applied_delta_threshold;
                    if (row.break_even_rv_total) {
                        sink += *row.break_even_rv_total;
                    }
                    ++filled;
                }
            }
        }
    }
    const auto stop = std::chrono::steady_clock::now();
    const double us = std::chrono::duration<double, std::micro>(stop - start).count();
    std::cout << "50 strikes x 7 multipliers x 2 models us=" << us << " allocs=" << g_allocs
              << " estimates=" << filled << " sink=" << sink << "\n";
    if (g_allocs != 0 || filled != 700 || !(sink > 0.0)) {
        return 1;
    }
    return 0;
}
