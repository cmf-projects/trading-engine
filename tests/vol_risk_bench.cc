#include "strategy/gamma_scalping/vol_risk.hpp"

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

te::VolLeg MakeLeg(int id) {
    te::VolLeg leg;
    leg.instrument_id = id;
    leg.strike = 80.0 + (id % 40);
    leg.option_type = id % 2 == 0 ? 1 : -1;
    leg.quantity = 1;
    leg.multiplier = 100;
    leg.expiry = 0.25;
    leg.iv = 0.22 + 0.001 * (id % 7);
    leg.delta = leg.option_type > 0 ? 0.4 : -0.4;
    leg.gamma = 0.02;
    leg.theta = -6;
    leg.vega = 15;
    leg.vanna = 0.1;
    leg.volga = 2;
    return leg;
}

double Micros(auto start, auto stop) {
    return std::chrono::duration<double, std::micro>(stop - start).count();
}

}  // namespace

int main() {
    const int sizes[] = {10, 20, 50, 100};
    const int scenarios[] = {10, 50, 100};
    bool clean = true;
    for (const int n : sizes) {
        std::vector<te::VolLeg> legs;
        for (int i = 0; i < n; ++i) {
            legs.push_back(MakeLeg(i + 1));
        }
        g_allocs = 0;
        const auto factor_start = std::chrono::steady_clock::now();
        const te::FactorExposure exposure = te::FactorExposures(legs, 100, 0.10);
        const auto factor_stop = std::chrono::steady_clock::now();
        const te::TaylorParts taylor = te::TaylorMove(exposure.level_vega, 40, -10, exposure.level_vega, 0, 10, 1, -0.01, 0, 0, 50);
        const auto taylor_stop = std::chrono::steady_clock::now();
        te::ShockSpec shock;
        shock.factor.level = -0.01;
        const auto exact_start = std::chrono::steady_clock::now();
        const te::ScenarioResult exact = te::RepriceShock(legs, 100, shock);
        const auto exact_stop = std::chrono::steady_clock::now();
        g_allocs = 0;
        const auto cache_start = std::chrono::steady_clock::now();
        const std::vector<double> cached = te::CacheInstrumentStress(legs, 100, shock);
        const auto cache_stop = std::chrono::steady_clock::now();
        const std::uint64_t cache_allocs = g_allocs;
        g_allocs = 0;
        const auto dot_start = std::chrono::steady_clock::now();
        const double summed = te::PortfolioFromCache(legs, cached, 0, 50, 0);
        const auto dot_stop = std::chrono::steady_clock::now();
        const double vega[] = {1000, 2000};
        const double cov[] = {1e-4, 1e-5, 1e-5, 4e-4};
        const auto cov_start = std::chrono::steady_clock::now();
        const te::CovarianceRisk risk = te::IvEstimationRisk(vega, cov, 2, 1e-12, 1e-8);
        const auto cov_stop = std::chrono::steady_clock::now();
        if (!exposure.ok || !exact.is_valid || cached.size() != legs.size() || risk.status != te::CovarianceStatus::Ok ||
            std::abs(summed - exact.exact_stress_pnl) > 1e-6 || g_allocs != 0) {
            clean = false;
        }
        std::cout << "n=" << n << " factor_us=" << Micros(factor_start, factor_stop)
                  << " taylor_us=" << Micros(factor_stop, taylor_stop) << " reprice_us=" << Micros(exact_start, exact_stop)
                  << " cache_us=" << Micros(cache_start, cache_stop) << " cache_allocs=" << cache_allocs
                  << " dot_us=" << Micros(dot_start, dot_stop) << " cov_us=" << Micros(cov_start, cov_stop)
                  << " sink=" << taylor.approximate << "\n";
        (void)scenarios;
    }
    std::vector<te::VolLeg> book;
    for (int i = 0; i < 20; ++i) {
        book.push_back(MakeLeg(i + 1));
    }
    te::ShockSpec shock;
    shock.factor.level = -0.02;
    std::vector<double> samples;
    for (const int count : scenarios) {
        const auto start = std::chrono::steady_clock::now();
        double sink = 0;
        for (int s = 0; s < count; ++s) {
            shock.scenario_id = s;
            sink += te::RepriceShock(book, 100, shock).exact_stress_pnl;
        }
        samples.push_back(Micros(start, std::chrono::steady_clock::now()));
        std::cout << "scenarios=" << count << " us=" << samples.back() << " sink=" << sink << "\n";
    }
    std::vector<te::LocalFactors> history(1000);
    for (int i = 0; i < 1000; ++i) {
        history[static_cast<std::size_t>(i)].ok = true;
        history[static_cast<std::size_t>(i)].level = -0.001 * ((i % 5) - 2);
    }
    te::VolLeg one = MakeLeg(1);
    const auto hist_start = std::chrono::steady_clock::now();
    const te::HistoricalVolSummary summary = te::HistoricalSmilePnl(std::span<const te::VolLeg>(&one, 1), 100, history, 0.10);
    const auto hist_stop = std::chrono::steady_clock::now();
    std::cout << "history_1000_us=" << Micros(hist_start, hist_stop) << " count=" << summary.count << "\n";
    std::vector<double> latency;
    latency.reserve(31);
    for (int run = 0; run < 31; ++run) {
        const auto start = std::chrono::steady_clock::now();
        (void)te::RepriceShock(book, 100, shock);
        latency.push_back(Micros(start, std::chrono::steady_clock::now()));
    }
    std::sort(latency.begin(), latency.end());
    std::cout << "reprice20_us p50=" << latency[15] << " p95=" << latency[29] << " p99=" << latency[30] << "\n";
    if (!clean || summary.status != te::HistoryStatus::Ok) {
        return 1;
    }
    return 0;
}
