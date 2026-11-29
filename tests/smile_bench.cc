#include "strategy/gamma_scalping/smile.hpp"

#include <cmath>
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

void Sample(std::vector<double>& strikes, std::vector<double>& iv) {
    strikes.resize(kStrikes);
    iv.resize(kStrikes);
    for (int i = 0; i < kStrikes; ++i) {
        strikes[static_cast<std::size_t>(i)] = 80.0 + i;
        iv[static_cast<std::size_t>(i)] = 0.20 + 0.001 * (i - 25) * (i - 25) / 625.0;
    }
}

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
    std::vector<double> strikes;
    std::vector<double> iv;
    Sample(strikes, iv);
    te::CubicSplineSmile smile;
    te::SmileFit in;
    in.forward = 100;
    in.expiry = 0.25;
    in.strikes = strikes;
    in.iv = iv;
    Time("fit 50", [&] { smile.fit(in); });
    const double k = std::log(100.0 / 100.0);
    Time("iv", [&] { (void)smile.iv(k); });
    Time("iv derivatives", [&] {
        (void)smile.ivDerivative(k);
        (void)smile.ivSecondDerivative(k);
    });
    Time("iv and derivatives at 50 strikes", [&] {
        for (const double strike : strikes) {
            const double log_k = std::log(strike / 100.0);
            (void)smile.iv(log_k);
            (void)smile.ivDerivative(log_k);
            (void)smile.ivSecondDerivative(log_k);
        }
    });
    return 0;
}
