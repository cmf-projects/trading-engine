#include "strategy/gamma_scalping/smile.hpp"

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

template <typename Fn>
void Time(const char* name, Fn&& fn) {
    g_allocs = 0;
    const auto start = std::chrono::steady_clock::now();
    fn();
    const auto stop = std::chrono::steady_clock::now();
    const double us = std::chrono::duration<double, std::micro>(stop - start).count();
    std::cout << name << " us=" << us << " allocs=" << g_allocs << "\n";
}

}  // namespace

int main() {
    std::vector<double> strikes(kStrikes);
    std::vector<double> iv(kStrikes);
    for (int i = 0; i < kStrikes; ++i) {
        strikes[static_cast<std::size_t>(i)] = 80.0 + i;
        iv[static_cast<std::size_t>(i)] = 0.20 + 0.04 * std::abs(i - 25) / 25.0;
    }
    te::CubicSplineSmile smile;
    te::SmileFit fit;
    fit.forward = 100;
    fit.expiry = 0.25;
    fit.strikes = strikes;
    fit.iv = iv;
    smile.fit(fit);

    Time("one option", [&] { (void)te::GreeksOnSmile(te::OptionRight::Call, 100, 100, 0.25, 1, smile); });
    Time("50 strikes", [&] {
        for (const double strike : strikes) {
            (void)te::GreeksOnSmile(te::OptionRight::Call, 100, strike, 0.25, 1, smile);
        }
    });
    Time("iv, derivatives, greeks x50", [&] {
        for (const double strike : strikes) {
            const double k = std::log(strike / 100.0);
            (void)smile.iv(k);
            (void)smile.ivDerivative(k);
            (void)smile.ivSecondDerivative(k);
            (void)te::GreeksOnSmile(te::OptionRight::Put, 100, strike, 0.25, 1, smile);
        }
    });
    return 0;
}
