#include "strategy/gamma_scalping/open_book.hpp"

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

int main() {
    te::OpenConfig config;
    config.fill_dump.clear();
    config.lot = *te::MakeLotRules(1, 1);
    config.opening_delta_limit = 1e9;
    config.active_delta_limit = 1e9;
    config.open_timeout_s = 1e9;
    te::OpenIntent intent;
    intent.valid = true;
    intent.conservative_pnl = 10;
    intent.conservative_rv = 0.4;
    intent.break_even_rv = 0.2;
    intent.risk_ok = true;
    intent.forecast_fresh = true;
    intent.future_bid = 99;
    intent.future_ask = 101;
    te::OpenLeg leg;
    leg.instrument_id = 1;
    leg.target_qty = 10000;
    leg.delta_in_futures = 0;
    leg.ask_qty = 10000;
    leg.ask_price = 1;
    leg.bid_price = 0.9;
    intent.legs.push_back(leg);

    te::OpenBook book(config);
    const te::OpenStep entered = book.TryEnter(intent, 1);
    if (entered.orders.size() != 1) {
        return 1;
    }
    const std::uint64_t id = entered.orders[0].client_order_id;
    te::OpenMarket market;
    market.time_ns = 2;
    g_allocs = 0;
    const auto market_start = std::chrono::steady_clock::now();
    for (int i = 0; i < 10000; ++i) {
        market.time_ns = static_cast<std::uint64_t>(i + 2);
        (void)book.OnMarket(market);
    }
    const auto market_stop = std::chrono::steady_clock::now();
    const std::uint64_t market_allocs = g_allocs;

    g_allocs = 0;
    const auto fill_start = std::chrono::steady_clock::now();
    for (int i = 0; i < 10000; ++i) {
        te::OpenReport report;
        report.order_id = id;
        report.kind = te::OpenReportKind::Fill;
        report.qty = 1;
        report.leaves = static_cast<std::uint64_t>(9999 - i);
        report.price = 1;
        report.exec_key = static_cast<std::uint64_t>(i + 1);
        report.time_ns = static_cast<std::uint64_t>(i + 3);
        (void)book.OnReport(report);
    }
    const auto fill_stop = std::chrono::steady_clock::now();
    const auto us = [](auto start, auto stop) {
        return std::chrono::duration<double, std::micro>(stop - start).count();
    };
    std::cout << "market_10000_us=" << us(market_start, market_stop) << " allocs=" << market_allocs
              << "\nfill_10000_us=" << us(fill_start, fill_stop) << " allocs=" << g_allocs
              << " actual=" << book.actual_qty(1) << " state=" << static_cast<int>(book.state()) << "\n";
    if (book.actual_qty(1) != 10000 || book.state() != te::OpenState::Active) {
        return 1;
    }

    g_allocs = 0;
    market.future_bid = 99;
    market.future_ask = 101;
    market.forward = 100;
    const auto active_start = std::chrono::steady_clock::now();
    for (int i = 0; i < 10000; ++i) {
        market.time_ns = 20'000 + static_cast<std::uint64_t>(i);
        market.forward = 100.0 + static_cast<double>(i % 2) * 0.01;
        (void)book.OnMarket(market);
    }
    const auto active_stop = std::chrono::steady_clock::now();
    const std::uint64_t active_allocs = g_allocs;
    if (book.state() != te::OpenState::Active) {
        return 1;
    }

    te::OpenConfig hedged = config;
    hedged.threshold_multiplier = 1;
    te::OpenLeg& hedge_leg = intent.legs[0];
    hedge_leg.target_qty = 1;
    hedge_leg.ask_qty = 1;
    hedge_leg.gamma_in_futures = 10;
    te::OpenBook live(hedged);
    const te::OpenStep live_enter = live.TryEnter(intent, 1);
    if (live_enter.orders.size() != 1) {
        return 1;
    }
    te::OpenReport opened;
    opened.order_id = live_enter.orders[0].client_order_id;
    opened.kind = te::OpenReportKind::Fill;
    opened.qty = 1;
    opened.leaves = 0;
    opened.price = 1;
    opened.exec_key = 1;
    opened.time_ns = 2;
    if (live.OnReport(opened).state != te::OpenState::Active) {
        return 1;
    }
    te::OpenMarket kick = market;
    kick.time_ns = 30'000;
    kick.forward = 100;
    kick.has_delta = true;
    kick.delta_instrument = 1;
    kick.delta_in_futures = 10000;
    const te::OpenStep hedge = live.OnMarket(kick);
    if (hedge.orders.size() != 1 || hedge.orders[0].option || hedge.orders[0].qty != 10000) {
        return 1;
    }
    g_allocs = 0;
    const auto hedge_start = std::chrono::steady_clock::now();
    for (int i = 0; i < 10000; ++i) {
        te::OpenReport report;
        report.order_id = hedge.orders[0].client_order_id;
        report.kind = te::OpenReportKind::Fill;
        report.qty = 1;
        report.leaves = static_cast<std::uint64_t>(9999 - i);
        report.price = 99;
        report.exec_key = static_cast<std::uint64_t>(i + 2);
        report.time_ns = 30'001 + static_cast<std::uint64_t>(i);
        (void)live.OnReport(report);
    }
    const auto hedge_stop = std::chrono::steady_clock::now();
    std::cout << "active_market_10000_us=" << us(active_start, active_stop) << " allocs=" << active_allocs
              << "\nactive_fill_10000_us=" << us(hedge_start, hedge_stop) << " allocs=" << g_allocs
              << " future=" << live.actual_future() << " state=" << static_cast<int>(live.state()) << "\n";
    if (live.actual_future() != -10000 || live.state() != te::OpenState::Active) {
        return 1;
    }
    return 0;
}
