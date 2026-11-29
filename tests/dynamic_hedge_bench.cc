#include "strategy/gamma_scalping/break_even.hpp"
#include "strategy/gamma_scalping/dynamic_hedge.hpp"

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
    const std::vector<te::HedgeMultiplier> multipliers = te::MakeHedgeMultipliers(te::DefaultHedgeMultipliers());
    const std::optional<te::DeltaThresholdBand> band = te::MakeDeltaThresholdBand(1e-6, 10);
    if (multipliers.size() != 6 || !band || te::DefaultHoldingSeconds().size() != 8) {
        std::cerr << "scenario grid changed\n";
        return 1;
    }
    std::vector<te::HoldingHorizon> horizons;
    for (const double seconds : te::DefaultHoldingSeconds()) {
        horizons.push_back(*te::MakeHoldingHorizon(seconds));
    }
    double classic_gamma[kStrikes];
    double effective_gamma[kStrikes];
    double classic_critical[kStrikes];
    double effective_critical[kStrikes];
    for (int i = 0; i < kStrikes; ++i) {
        classic_gamma[i] = 0.01 + 0.0002 * i;
        effective_gamma[i] = 0.012 + 0.0002 * i;
        classic_critical[i] = 2.0 * 0.05 * classic_gamma[i];
        effective_critical[i] = 2.0 * 0.05 * effective_gamma[i];
    }
    std::vector<te::DynamicHedge> out(multipliers.size());
    g_allocs = 0;
    double sink = 0;
    std::uint64_t filled = 0;
    const auto start = std::chrono::steady_clock::now();
    for (int i = 0; i < kStrikes; ++i) {
        te::DynamicHedgeView view;
        view.forward = 100;
        view.hedge_position = -0.15;
        view.hedge_unit_cost = 0.05;
        view.quotes_fresh = true;
        view.model_ok = true;
        const te::DeltaHedgeModel models[] = {te::DeltaHedgeModel::Standard, te::DeltaHedgeModel::StickyMoneyness};
        const double gammas[] = {classic_gamma[i], effective_gamma[i]};
        const double criticals[] = {classic_critical[i], effective_critical[i]};
        const double deltas[] = {0.20, 0.18};
        for (int model = 0; model < 2; ++model) {
            view.model = models[model];
            view.gamma = gammas[model];
            view.delta = deltas[model];
            view.critical_delta_threshold = criticals[model];
            if (!te::FillDynamicHedgeGrid(view, *band, multipliers, out)) {
                std::cerr << "grid rejected\n";
                return 1;
            }
            for (const te::DynamicHedge& row : out) {
                if (row.status == te::DynamicHedgeStatus::Valid) {
                    sink += row.dynamic_delta_threshold + row.residual_delta_rms;
                    ++filled;
                }
            }
        }
    }
    const auto stop = std::chrono::steady_clock::now();
    const double us = std::chrono::duration<double, std::micro>(stop - start).count();
    std::cout << "50 strikes x 6 multipliers x 2 models us=" << us << " allocs=" << g_allocs
              << " estimates=" << filled << " sink=" << sink << "\n";

    te::TotalBreakEvenMarket market;
    market.forward = 100;
    market.theta = -6;
    market.option_round_trip = 0.22;
    market.hedge_unit_cost = 0.05;
    market.quotes_ok = true;
    std::uint64_t break_evens = 0;
    double break_even_sink = 0;
    const auto break_even_start = std::chrono::steady_clock::now();
    for (int i = 0; i < kStrikes; ++i) {
        te::DynamicHedgeView view;
        view.forward = 100;
        view.hedge_unit_cost = 0.05;
        view.quotes_fresh = true;
        view.model_ok = true;
        const double gammas[] = {classic_gamma[i], effective_gamma[i]};
        const double criticals[] = {classic_critical[i], effective_critical[i]};
        for (int model = 0; model < 2; ++model) {
            view.model = model == 0 ? te::DeltaHedgeModel::Standard : te::DeltaHedgeModel::StickyMoneyness;
            view.gamma = gammas[model];
            view.critical_delta_threshold = criticals[model];
            if (!te::FillDynamicHedgeGrid(view, *band, multipliers, out)) {
                return 1;
            }
            te::TotalBreakEvenModel priced;
            priced.gamma = gammas[model];
            priced.model_ok = true;
            for (const te::DynamicHedge& row : out) {
                for (const te::HoldingHorizon& horizon : horizons) {
                    te::TotalBreakEven result;
                    te::FillTotalBreakEven(market, priced, std::nullopt, row.dynamic_delta_threshold, horizon, 0.25,
                                           result);
                    if (result.status == te::TotalBreakEvenStatus::Valid && result.break_even_rv_total) {
                        break_even_sink += *result.break_even_rv_total;
                        ++break_evens;
                    }
                }
            }
        }
    }
    const auto break_even_stop = std::chrono::steady_clock::now();
    const double break_even_us =
        std::chrono::duration<double, std::micro>(break_even_stop - break_even_start).count();
    std::cout << "break-even horizons us=" << break_even_us << " allocs=" << g_allocs
              << " estimates=" << break_evens << " sink=" << break_even_sink << "\n";
    if (g_allocs != 0 || filled != 600 || break_evens != 4800 || !(sink > 0.0) || !(break_even_sink > 0.0)) {
        return 1;
    }
    return 0;
}
