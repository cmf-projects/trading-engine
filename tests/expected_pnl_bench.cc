#include "strategy/gamma_scalping/expected_pnl.hpp"

#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <iostream>
#include <new>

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

void operator delete(void* ptr, std::size_t) noexcept { operator delete(ptr); }

void operator delete[](void* ptr, std::size_t) noexcept { operator delete[](ptr); }

int main() {
    const std::span<const double> horizons = te::DefaultHoldingSeconds();
    const std::span<const double> multipliers = te::DefaultHedgeMultipliers();
    const std::span<const double> scenarios = te::DefaultPnLScenarioMultipliers();
    constexpr int kStrikes = 50;
    constexpr int kSizes = 10;
    constexpr int kModels = 3;
    const double sizes[kSizes] = {1, 2, 3, 5, 8, 10, 15, 20, 50, 100};
    if (horizons.size() != 8 || multipliers.size() != 6 || scenarios.size() != 7) {
        std::cerr << "scenario grid changed\n";
        return 1;
    }

    auto prepare = [&](int strike, double horizon, double threshold_multiplier, double size, int model, int greeks,
                       te::ExpectedPnLInput& in) {
        const double quantity = sizes[static_cast<std::size_t>(size)];
        const double rv = 0.25 + 0.05 * model;
        in = {};
        in.instrument_id = strike;
        in.strike = 80.0 + strike;
        in.option_type = 1;
        in.greeks_model = greeks == 0 ? te::DeltaHedgeModel::Standard : te::DeltaHedgeModel::StickyMoneyness;
        in.forecast_model = static_cast<te::VolModel>(model);
        in.holding_seconds = horizon;
        in.forecast_horizon_seconds = horizon;
        in.option_quantity = quantity;
        in.threshold_multiplier = threshold_multiplier;
        in.delta_threshold = 0.05 * threshold_multiplier;
        in.forward = 100;
        const double gamma_scale = greeks == 0 ? 1.0 : 1.4;
        in.position_gamma = 0.4 * quantity * gamma_scale;
        in.position_theta = -8.0 * quantity;
        in.gamma_in_futures = in.position_gamma / 50.0;
        in.option_round_trip = 2.0 * quantity;
        in.hedge_cost_per_contract = 2.5;
        in.hedge_unit_cost = 0.05;
        in.initial_hedge_cost = 2.5;
        in.estimated_final_hedge_cost = 2.5;
        in.forecast_rv = rv;
        in.forecast_valid = true;
        in.expiry_years = 2;
        in.quotes_fresh = true;
    };

    te::ExpectedPnLInput one_in;
    prepare(0, horizons[0], multipliers[0], 0, 0, 0, one_in);
    te::ExpectedPnLResult one;
    const auto one_start = std::chrono::steady_clock::now();
    te::FillExpectedPnL(one_in, one);
    const auto one_stop = std::chrono::steady_clock::now();

    double chain_sink = 0;
    const auto chain_start = std::chrono::steady_clock::now();
    for (int strike = 0; strike < kStrikes; ++strike) {
        te::ExpectedPnLInput in;
        prepare(strike, horizons[0], multipliers[0], 0, 0, 0, in);
        te::ExpectedPnLResult row;
        te::FillExpectedPnL(in, row);
        chain_sink += row.expected_net_pnl;
    }
    const auto chain_stop = std::chrono::steady_clock::now();

    g_allocs = 0;
    double grid_sink = 0;
    std::uint64_t grid_n = 0;
    const auto grid_start = std::chrono::steady_clock::now();
    for (int strike = 0; strike < kStrikes; ++strike) {
        for (const double horizon : horizons) {
            for (const double threshold_multiplier : multipliers) {
                for (int size = 0; size < kSizes; ++size) {
                    for (int model = 0; model < kModels; ++model) {
                        for (int greeks = 0; greeks < 2; ++greeks) {
                            te::ExpectedPnLInput in;
                            prepare(strike, horizon, threshold_multiplier, size, model, greeks, in);
                            te::ExpectedPnLResult row;
                            te::FillExpectedPnL(in, row);
                            if (row.is_valid) {
                                grid_sink += row.expected_net_pnl;
                                ++grid_n;
                            }
                        }
                    }
                }
            }
        }
    }
    const auto grid_stop = std::chrono::steady_clock::now();
    const std::uint64_t grid_allocs = g_allocs;

    g_allocs = 0;
    double scenario_sink = 0;
    std::uint64_t scenario_n = 0;
    te::ExpectedPnLResult scenario_rows[7];
    const auto scenario_start = std::chrono::steady_clock::now();
    for (int strike = 0; strike < kStrikes; ++strike) {
        for (const double horizon : horizons) {
            for (const double threshold_multiplier : multipliers) {
                for (int size = 0; size < kSizes; ++size) {
                    for (int model = 0; model < kModels; ++model) {
                        for (int greeks = 0; greeks < 2; ++greeks) {
                            te::ExpectedPnLInput in;
                            prepare(strike, horizon, threshold_multiplier, size, model, greeks, in);
                            if (!te::FillPnLScenarios(in, scenarios, scenario_rows)) {
                                std::cerr << "scenario grid rejected\n";
                                return 1;
                            }
                            for (const te::ExpectedPnLResult& row : scenario_rows) {
                                if (row.is_valid) {
                                    scenario_sink += row.expected_net_pnl;
                                    ++scenario_n;
                                }
                            }
                        }
                    }
                }
            }
        }
    }
    const auto scenario_stop = std::chrono::steady_clock::now();
    const auto us = [](auto start, auto stop) {
        return std::chrono::duration<double, std::micro>(stop - start).count();
    };
    std::cout << "one us=" << us(one_start, one_stop) << " chain50 us=" << us(chain_start, chain_stop)
              << " sink=" << chain_sink << "\ngrid 144000 us=" << us(grid_start, grid_stop) << " allocs=" << grid_allocs
              << " n=" << grid_n << " sink=" << grid_sink
              << "\nscenarios 1008000 us=" << us(scenario_start, scenario_stop) << " allocs=" << g_allocs
              << " n=" << scenario_n << " sink=" << scenario_sink << "\n";
    if (!one.is_valid || grid_allocs != 0 || g_allocs != 0 || grid_n != 144000 || scenario_n != 1008000) {
        return 1;
    }
    return 0;
}
