#include "strategy/gamma_scalping/realized_vol.hpp"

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

void operator delete(void* ptr, std::size_t) noexcept { operator delete(ptr); }

void operator delete[](void* ptr, std::size_t) noexcept { operator delete[](ptr); }

int main() {
    constexpr int kReturns = 20000;
    const std::vector<double> windows = te::DefaultRollingWindowSeconds(te::kDefaultSessionSeconds);
    const std::vector<double> lives = te::DefaultHalfLifeSeconds(te::kDefaultSessionSeconds);
    if (te::DefaultSamplingSeconds().size() != 6 || windows.size() != 8 || lives.size() != 5 ||
        te::DefaultHoldingSeconds().size() != 8) {
        std::cerr << "scenario grid changed\n";
        return 1;
    }
    std::vector<te::RollingVariance> rolling(windows.size());
    for (std::size_t i = 0; i < windows.size(); ++i) {
        const int capacity = static_cast<int>(windows[i] / 60.0) + 2;
        rolling[i].ConfigureTime(windows[i], 60.0, capacity);
    }
    std::vector<te::EwmaVolatility> ewma(lives.size());
    for (std::size_t i = 0; i < lives.size(); ++i) {
        ewma[i].Configure(lives[i], 60.0, 5);
    }
    const std::size_t bytes = windows.size() * sizeof(double) * 2 *
                                  static_cast<std::size_t>(windows.back() / 60.0 + 2) +
                              lives.size() * sizeof(double);
    g_allocs = 0;
    double sink = 0;
    const auto update_start = std::chrono::steady_clock::now();
    for (int i = 0; i < kReturns; ++i) {
        const double value = (i % 2 == 0 ? 0.0004 : -0.0003);
        const double time = 60.0 * i;
        for (te::RollingVariance& window : rolling) {
            window.Push(time, value);
        }
        for (te::EwmaVolatility& model : ewma) {
            model.Update(value);
        }
        sink += rolling[0].sum_squares();
    }
    const auto update_stop = std::chrono::steady_clock::now();
    const double update_us = std::chrono::duration<double, std::micro>(update_stop - update_start).count();
    const std::uint64_t update_allocs = g_allocs;

    const auto forecast_start = std::chrono::steady_clock::now();
    for (int i = 0; i < 1000; ++i) {
        for (const double horizon : te::DefaultHoldingSeconds()) {
            const te::VolForecast forecast = te::MakeVolatilityForecast(
                te::VolModel::Rolling, 60.0 * kReturns, horizon, 60.0, 0.04, rolling[3].count(), rolling[3].coverage(),
                rolling[3].is_valid(0.5), te::kSecondsPerYear);
            if (forecast.forecast_annualized_volatility) {
                sink += *forecast.forecast_annualized_volatility;
            }
        }
    }
    const auto forecast_stop = std::chrono::steady_clock::now();
    const double forecast_us = std::chrono::duration<double, std::micro>(forecast_stop - forecast_start).count();

    constexpr int kRows = 256;
    std::vector<double> target(kRows);
    std::vector<double> features3(static_cast<std::size_t>(kRows) * 3);
    std::vector<double> features7(static_cast<std::size_t>(kRows) * 7);
    for (int row = 0; row < kRows; ++row) {
        target[static_cast<std::size_t>(row)] = 0.0001 + 0.01 * row;
        for (int column = 0; column < 3; ++column) {
            features3[static_cast<std::size_t>(row * 3 + column)] = ((row + column) % 7) * 0.0001 + 0.0002;
        }
        for (int column = 0; column < 7; ++column) {
            features7[static_cast<std::size_t>(row * 7 + column)] = ((row + 3 * column) % 11) * 0.0001 + 0.0003;
        }
    }
    const auto fit_start = std::chrono::steady_clock::now();
    const std::optional<te::HarModel> small = te::FitHar(target, features3, kRows, 3);
    const std::optional<te::HarModel> wide = te::FitHar(target, features7, kRows, 7);
    const auto fit_stop = std::chrono::steady_clock::now();
    const double fit_us = std::chrono::duration<double, std::micro>(fit_stop - fit_start).count();
    if (small && wide) {
        const double probe[] = {0.0002, 0.0003, 0.0004};
        if (const std::optional<double> predicted = te::PredictHar(*small, probe)) {
            sink += *predicted;
        }
    }
    std::cout << "updates=" << kReturns << " x 8 rolling x 5 ewma us=" << update_us << " allocs=" << update_allocs
              << "\nforecast 1000 x 8 horizons us=" << forecast_us << "\nhar fit p=3 and p=7 us=" << fit_us
              << "\nring bytes=" << bytes << " sink=" << sink << "\n";
    if (update_allocs != 0 || !small || !wide || !(sink > 0.0)) {
        return 1;
    }
    return 0;
}
