#include "strategy/gamma_scalping/vector_filter.hpp"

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

te::VectorFilter MakeChain() {
    te::VectorFilter strategy;
    strategy.state_x.assign(kStrikes, 0.25);
    strategy.state_p.assign(kStrikes * kStrikes, 0.0);
    strategy.obs_q.assign(kStrikes * kStrikes, 0.0);
    for (int i = 0; i < kStrikes; ++i) {
        strategy.state_p[static_cast<std::size_t>(i * kStrikes + i)] = 0.0004;
        strategy.obs_q[static_cast<std::size_t>(i * kStrikes + i)] = 1e-6;
        if (i + 1 < kStrikes) {
            strategy.state_p[static_cast<std::size_t>(i * kStrikes + i + 1)] = 0.00005;
            strategy.state_p[static_cast<std::size_t>((i + 1) * kStrikes + i)] = 0.00005;
            strategy.obs_q[static_cast<std::size_t>(i * kStrikes + i + 1)] = 5e-7;
            strategy.obs_q[static_cast<std::size_t>((i + 1) * kStrikes + i)] = 5e-7;
        }
    }
    strategy.correct(0, 0.26, 0.0001);
    strategy.state_x.assign(kStrikes, 0.25);
    strategy.state_p.assign(kStrikes * kStrikes, 0.0);
    strategy.obs_q.assign(kStrikes * kStrikes, 0.0);
    for (int i = 0; i < kStrikes; ++i) {
        strategy.state_p[static_cast<std::size_t>(i * kStrikes + i)] = 0.0004;
        strategy.obs_q[static_cast<std::size_t>(i * kStrikes + i)] = 1e-6;
        if (i + 1 < kStrikes) {
            strategy.state_p[static_cast<std::size_t>(i * kStrikes + i + 1)] = 0.00005;
            strategy.state_p[static_cast<std::size_t>((i + 1) * kStrikes + i)] = 0.00005;
            strategy.obs_q[static_cast<std::size_t>(i * kStrikes + i + 1)] = 5e-7;
            strategy.obs_q[static_cast<std::size_t>((i + 1) * kStrikes + i)] = 5e-7;
        }
    }
    return strategy;
}

template <typename Fn>
void Time(const char* name, Fn&& fn) {
    g_allocs = 0;
    const auto start = std::chrono::steady_clock::now();
    fn();
    const auto stop = std::chrono::steady_clock::now();
    const double us =
        std::chrono::duration<double, std::micro>(stop - start).count();
    std::cout << name << " us=" << us << " allocs=" << g_allocs << "\n";
}

}  // namespace

int main() {
    te::VectorFilter one = MakeChain();
    Time("correct one", [&] { one.correct(3, 0.27, 0.0001); });

    te::VectorFilter all = MakeChain();
    Time("correct 50", [&] {
        for (int i = 0; i < kStrikes; ++i) {
            all.correct(static_cast<std::size_t>(i), 0.25 + 0.001 * i, 0.0001);
        }
    });

    te::VectorFilter cycle = MakeChain();
    Time("predict+correct 50", [&] {
        cycle.predict();
        for (int i = 0; i < kStrikes; ++i) {
            cycle.correct(static_cast<std::size_t>(i), 0.25 + 0.001 * i, 0.0001);
        }
    });
    return 0;
}
