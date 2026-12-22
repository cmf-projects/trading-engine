#include "strategy/gamma_scalping/option_spread.hpp"
#include "strategy/gamma_scalping/vector_filter.hpp"
#include "strategy/gamma_scalping/vol_misprice.hpp"

#include "book/book.hpp"
#include "consumer/orders.hpp"

#include <Eigen/Dense>

#include <algorithm>
#include <cmath>
#include <iostream>
#include <limits>
#include <filesystem>
#include <unistd.h>

namespace {
constexpr auto kForecastMethods = {te::HedgeCostMethod::Analytical, te::HedgeCostMethod::FastMonteCarlo,
                                   te::HedgeCostMethod::MonteCarlo};

int g_failures = 0;

void Check(bool cond, const char* expr, int line) {
    if (!cond) {
        std::cerr << "FAIL " << line << ": " << expr << "\n";
        ++g_failures;
    }
}

#define CHECK(cond) Check(static_cast<bool>(cond), #cond, __LINE__)

bool Near(double got, double want, double tol) {
    return std::abs(got - want) <= tol;
}

te::VolMisprice MakeStrategy() {
    te::VolMisprice strategy;
    strategy.edge_in = 0.01;
    strategy.edge_out = 0.003;
    strategy.qty = 1;
    strategy.position_limit = 1;
    strategy.hedge_band = 0.2;
    strategy.right = te::OptionRight::Call;
    strategy.strike = 100;
    strategy.expiry = 1;
    strategy.discount = 1;
    strategy.Reset();
    return strategy;
}

double Premium(double vol) {
    const te::Black76 spec{.forward = 100, .strike = 100, .vol = vol, .expiry = 1, .discount = 1};
    return te::PriceGreeks(te::OptionRight::Call, spec).price;
}

constexpr double kTick = 0.0001;

transport::BusPrice Grid(double price) {
    constexpr long long kPerUnit = 10000;
    const long long ticks = std::llround(price / kTick);
    transport::BusPrice out;
    out.whole = ticks / kPerUnit;
    out.frac = ticks % kPerUnit;
    if (out.frac < 0) {
        out.frac += kPerUnit;
        --out.whole;
    }
    return out;
}

te::Book MakeBook(double bid, double ask) {
    te::Book book;
    book.bids.push_back({Grid(bid), 1});
    book.asks.push_back({Grid(ask), 1});
    return book;
}

te::Chain MakeChain(const te::Book& future, const te::Book& option, double future_tick = kTick) {
    const te::Leg legs[] = {
        {&future, future_tick, te::LegKind::Future, 20260615, 0},
        {&option, kTick, te::LegKind::Call, 20260615, 100},
    };
    return te::BuildChain(legs);
}

transport::BusPrice Fine(double price) {
    constexpr double kFine = 1e-6;
    constexpr long long kPerUnit = 1000000;
    const long long ticks = std::llround(price / kFine);
    transport::BusPrice out;
    out.whole = ticks / kPerUnit;
    out.frac = ticks % kPerUnit;
    if (out.frac < 0) {
        out.frac += kPerUnit;
        --out.whole;
    }
    return out;
}

// Minute log returns of the futures mid whose realized vol is 0.20.
// Returns the clock of the last sample. The futures mid is back at 100.
std::uint64_t WarmRv(te::VolMisprice& strategy) {
    const double r = 0.20 / std::sqrt(strategy.clock.AnnualTradingSeconds() / (strategy.bar_ns / 1e9));
    double mid = 100;
    te::Book option;
    option.bids.push_back({Grid(1), 1});
    std::uint64_t t = 0;
    const int returns = strategy.rv_bars + (strategy.rv_bars % 2);
    for (int i = 0; i < returns + 1; ++i) {
        t += strategy.bar_ns;
        if (i > 0) {
            mid *= std::exp((i % 2) == 0 ? -r : r);
        }
        te::Book future;
        future.bids.push_back({Fine(mid), 1});
        future.asks.push_back({Fine(mid), 1});
        auto market_chain = MakeChain(future, option, 1e-6);
        te::Market market{market_chain};
        market.time_ns = t;
        (void)strategy.OnTick(market, {});
    }
    return t;
}

void TestRichTightBookSells() {
    te::VolMisprice strategy = MakeStrategy();
    te::Strategy& slot = strategy;
    te::Book spot = MakeBook(100, 100);
    te::Book future = MakeBook(100, 100);
    te::Book option = MakeBook(Premium(0.219), Premium(0.221));
    option.asks.push_back({Grid(Premium(0.80)), 50});
    auto market_chain = MakeChain(future, option);
    te::Market market{market_chain};
    market_chain.spot = &spot;
    market_chain.spot_tick = kTick;
    market.time_ns = WarmRv(strategy);
    CHECK(Near(strategy.fair_vol, 0.20, 1e-4));
    const te::Target target = slot.OnTick(market, {});
    CHECK(strategy.quoted());
    CHECK(strategy.filter.level > 0.21);
    CHECK(target.option == -1);
    CHECK(Near(target.future, 0, 1e-12));
    CHECK(option.asks.size() == 2);
}

void TestWideBookDoesNotTrade() {
    te::VolMisprice strategy = MakeStrategy();
    const te::Book future = MakeBook(100, 100);
    const te::Book option = MakeBook(Premium(0.10), Premium(0.40));
    auto market_chain = MakeChain(future, option);
    te::Market market{market_chain};
    market.time_ns = WarmRv(strategy);
    const te::Target target = strategy.OnTick(market, {});
    CHECK(strategy.quoted());
    CHECK(strategy.filter.level < 0.205);
    CHECK(target.option == 0);
}

void TestGapInsideBandExits() {
    te::VolMisprice strategy = MakeStrategy();
    const std::uint64_t now = WarmRv(strategy);
    strategy.filter.level = 0.205;
    const te::Book future = MakeBook(100, 100);
    const te::Book option = MakeBook(Premium(0.200), Premium(0.202));
    auto market_chain = MakeChain(future, option);
    te::Market market{market_chain};
    market.time_ns = now;
    const te::Position position{.option = 1, .future = -0.5};
    const te::Target target = strategy.OnTick(market, position);
    CHECK(strategy.quoted());
    CHECK(std::abs(strategy.filter.level - strategy.fair_vol) <= strategy.edge_out);
    CHECK(target.option == 0);
}

void TestHoldsBetweenThresholds() {
    te::VolMisprice strategy = MakeStrategy();
    const std::uint64_t now = WarmRv(strategy);
    strategy.filter.level = 0.206;
    const te::Book future = MakeBook(100, 100);
    const te::Book option = MakeBook(Premium(0.205), Premium(0.207));
    auto market_chain = MakeChain(future, option);
    te::Market market{market_chain};
    market.time_ns = now;
    const te::Position position{.option = 1, .future = 0};
    const te::Target target = strategy.OnTick(market, position);
    CHECK(target.option == 1);
}

void TestDeltaHedge() {
    te::VolMisprice strategy = MakeStrategy();
    const std::uint64_t now = WarmRv(strategy);
    strategy.filter.level = 0.206;
    const te::Book future = MakeBook(100, 100);
    const te::Book option = MakeBook(Premium(0.205), Premium(0.207));
    auto market_chain = MakeChain(future, option);
    te::Market market{market_chain};
    market.time_ns = now;
    const te::Position position{.option = 1, .future = 0};
    const te::Target target = strategy.OnTick(market, position);
    const te::Black76 spec{
        .forward = 100,
        .strike = 100,
        .vol = strategy.filter.level,
        .expiry = 1,
        .discount = 1,
    };
    const double delta = te::PriceGreeks(te::OptionRight::Call, spec).delta;
    CHECK(std::abs(delta) > strategy.hedge_band);
    CHECK(target.future == std::round(-delta));
    CHECK(strategy.live_hedge_band == strategy.hedge_band);
}

void TestZeroBandFollowsGamma() {
    te::VolMisprice strategy = MakeStrategy();
    strategy.hedge_band = 0;
    strategy.hedge_cost_ticks = 1;
    strategy.hedge_multiple = 10'000;
    const std::uint64_t now = WarmRv(strategy);
    strategy.filter.level = 0.206;
    const te::Book future = MakeBook(100, 100);
    const te::Book option = MakeBook(Premium(0.205), Premium(0.207));
    auto market_chain = MakeChain(future, option);
    te::Market market{market_chain};
    market.time_ns = now;
    const te::Position held{.option = 100, .future = 0};
    const te::Target hedged = strategy.OnTick(market, held);
    CHECK(strategy.live_hedge_band > 0.5);
    const double delta = te::PriceGreeks(te::OptionRight::Call,
                                          {.forward = 100,
                                           .strike = 100,
                                           .vol = strategy.filter.level,
                                           .expiry = 1,
                                           .discount = 1})
                             .delta;
    CHECK(hedged.future == std::round(-100 * delta));

    te::Position matched = held;
    matched.future = hedged.future;
    const te::Target still = strategy.OnTick(market, matched);
    CHECK(Near(still.future, matched.future, 1e-9));

    te::Position late = matched;
    late.future += strategy.live_hedge_band + 1;
    const te::Target again = strategy.OnTick(market, late);
    CHECK(std::abs(again.future - late.future) > 1);

    strategy.hedge_max_residual_pct = 1.0;
    (void)strategy.OnTick(market, late);
    CHECK(Near(strategy.live_hedge_band, std::max(0.5, std::abs(delta)), 1e-6));

    strategy.hedge_max_residual_pct = 0.1;
    (void)strategy.OnTick(market, late);
    CHECK(strategy.live_hedge_band == 0.5);
}

void TestHedgeSpreadModes() {
    constexpr std::uint64_t kMinute = 60'000'000'000ULL;
    for (const auto mode : {te::HedgeSpreadMode::Current, te::HedgeSpreadMode::Median, te::HedgeSpreadMode::P90}) {
        te::VolMisprice strategy = MakeStrategy();
        strategy.hedge_band = 100;
        strategy.hedge_multiple = 10'000;
        strategy.hedge_spread_mode = mode;
        strategy.hedge_spread_window_days = 1;
        strategy.fair_vol = 0.2;
        strategy.bar_ns = 0;

        const te::Book option = MakeBook(Premium(0.205), Premium(0.207));
        const auto check_band = [&](std::uint64_t time, int width, double expected_ticks) {
            const double half_spread = 0.5 * width * kTick;
            const te::Book future = MakeBook(100 - half_spread, 100 + half_spread);
            auto market_chain = MakeChain(future, option);
            te::Market market{market_chain};
            market.time_ns = time;
            const te::Position held{.option = 100, .future = 0};
            (void)strategy.OnTick(market, held);
            const double gamma = te::PriceGreeks(te::OptionRight::Call,
                                                  {.forward = 100,
                                                   .strike = 100,
                                                   .vol = strategy.filter.level,
                                                   .expiry = 1,
                                                   .discount = 1})
                                     .gamma;
            CHECK(Near(strategy.live_hedge_band, 10'000 * expected_ticks * 100 * gamma * kTick, 1e-7));
        };

        check_band(kMinute, 2, 2);
        check_band(kMinute + 1, 10, 10);
        check_band(2 * kMinute, 4, mode == te::HedgeSpreadMode::Current ? 4 : 2);
        double expected_ticks = 8;
        if (mode == te::HedgeSpreadMode::Median) {
            expected_ticks = 3;
        } else if (mode == te::HedgeSpreadMode::P90) {
            expected_ticks = 4;
        }
        check_band(3 * kMinute, 8, expected_ticks);
        check_band(60 * kMinute, 6, 6);
        check_band((24 * 60 + 4) * kMinute, 12, 12);
    }
}

void TestFuturePositionStays() {
    te::VolMisprice strategy = MakeStrategy();
    const std::uint64_t now = WarmRv(strategy);
    strategy.filter.level = 0.206;
    const te::Book future = MakeBook(100, 100);
    const te::Book option = MakeBook(Premium(0.205), Premium(0.207));
    auto market_chain = MakeChain(future, option);
    te::Market market{market_chain};
    market.time_ns = now;
    const te::Position position{.option = 1, .future = -0.4};
    const te::Target target = strategy.OnTick(market, position);
    CHECK(target.option == 1);
    CHECK(Near(target.future, -0.4, 1e-15));
}

void TestKalmanUsesElapsedTimeAndNewOptionQuotes() {
    constexpr auto second = te::kNanosecondsPerSecond;
    for (bool svi : {false, true}) {
        auto actual = MakeStrategy();
        actual.use_svi = svi;
        actual.fair_vol = .35;
        auto future = MakeBook(100, 100);
        auto option = MakeBook(Premium(.195), Premium(.205));
        const auto chain = MakeChain(future, option);
        future.bid_time_ns = future.ask_time_ns = option.bid_time_ns = option.ask_time_ns = second;
        const te::Position held{.option = 1};
        (void)actual.OnTick({chain, second}, held);
        const double first = actual.filter.level;
        const double first_variance = actual.filter.variance;
        for (int duplicate = 0; duplicate < 8; ++duplicate) {
            (void)actual.OnTick({chain, second}, held);
        }
        CHECK(actual.filter.level == first && actual.filter.variance == first_variance);
        auto sparse = actual;
        future.bids.front().price = future.asks.front().price = Grid(100.01);
        future.bid_time_ns = future.ask_time_ns = 2 * second;
        (void)actual.OnTick({chain, 2 * second}, held);
        (void)actual.OnTick({chain, 3 * second}, held);
        (void)sparse.OnTick({chain, 3 * second}, held);
        CHECK(actual.filter.level == first && sparse.filter.level == first);
        CHECK(Near(actual.filter.variance, first_variance + 2 * actual.q * actual.q, 1e-15));
        CHECK(Near(actual.filter.variance, sparse.filter.variance, 1e-15));
        option.bid_time_ns = option.ask_time_ns = 4 * second;
        (void)actual.OnTick({chain, 4 * second}, held);
        CHECK(actual.filter.level != first);
    }
}

void TestKalmanObservationVarianceFloor() {
    constexpr auto second = te::kNanosecondsPerSecond;
    for (bool svi : {false, true}) {
        auto strategy = MakeStrategy();
        strategy.use_svi = svi;
        strategy.fair_vol = .35;
        strategy.q = .01;
        strategy.kalman_r_floor = .004;
        auto future = MakeBook(100, 100);
        auto option = MakeBook(Premium(.20), Premium(.20));
        future.bid_time_ns = future.ask_time_ns = 2 * second;
        option.bid_time_ns = option.ask_time_ns = second;
        const auto chain = MakeChain(future, option);
        (void)strategy.OnTick({chain, 2 * second}, {.option = 1});
        const double predicted_variance = 60 * strategy.q * strategy.q;
        const double observation_variance = strategy.kalman_r_floor + strategy.q * strategy.q;
        const double gain = predicted_variance / (predicted_variance + observation_variance);
        CHECK(Near(strategy.filter.level, .35 + gain * (.20 - .35), 3e-6));
        CHECK(Near(strategy.filter.variance, (1 - gain) * predicted_variance, 1e-15));
    }
}

void TestEntryResidualLimit() {
    auto strategy = MakeStrategy();
    strategy.entry.entry_mode = te::EntryMode::ExpectedPnl;
    strategy.entry.holding_seconds = 3600;
    strategy.fair_vol = .35;
    strategy.hedge_band = 10;
    auto future = MakeBook(100, 100);
    auto call = MakeBook(Premium(.20), Premium(.20));
    call.component_id = "OPTION";
    constexpr auto now = te::kNanosecondsPerSecond;
    future.bid_time_ns = future.ask_time_ns = call.bid_time_ns = call.ask_time_ns = now;
    const auto chain = MakeChain(future, call);
    te::Market market{chain, now};
    strategy.hedge_max_residual_delta = .4;
    CHECK(strategy.OnTick(market, {}).option == 0);
    CHECK(strategy.entry_decisions.at(&call).result == "initial_delta_limit");
    strategy.hedge_max_residual_delta = .5;
    CHECK(strategy.OnTick(market, {}).option == 1);
    CHECK(strategy.OnTick(market, {.option = 1}).future == -1);
    strategy.hedge_band = 0;
    strategy.hedge_max_residual_pct = 1;
    strategy.hedge_max_residual_delta.reset();
    CHECK(strategy.OnTick(market, {}).option == 1);
    strategy.hedge_max_residual_delta = .4;
    CHECK(strategy.OnTick(market, {}).option == 0);
    strategy.hedge_max_residual_delta = .5;
    CHECK(strategy.OnTick(market, {}).option == 1);
}

void TestEntryRelativeResidualLimit() {
    auto strategy = MakeStrategy();
    strategy.qty = strategy.position_limit = 20;
    strategy.entry.entry_mode = te::EntryMode::ExpectedPnl;
    strategy.entry.holding_seconds = 3600;
    strategy.entry.hedge_cost.enabled = false;
    strategy.entry.entry_max_residual_delta_pct = 5;
    strategy.fair_vol = .35;
    auto future = MakeBook(100, 100);
    auto call = MakeBook(Premium(.20), Premium(.20));
    call.component_id = "OPTION";
    call.asks.front().qty = 20;
    constexpr auto now = te::kNanosecondsPerSecond;
    future.bid_time_ns = future.ask_time_ns = call.bid_time_ns = call.ask_time_ns = now;
    const auto chain = MakeChain(future, call);
    te::Market market{chain, now};

    // Twenty calls imply about 10.80 futures lots. Ten lots of bid depth
    // leave more than 5%, whereas eleven lots meet the cap.
    future.bids.front().qty = 10;
    CHECK(strategy.OnTick(market, {}).option == 0);
    CHECK(strategy.entry_decisions.at(&call).result == "initial_delta_limit");
    future.bids.front().qty = 11;
    CHECK(strategy.OnTick(market, {}).option == 20);

    // This smaller exposure rounds well at the current quote, but its
    // allowed residual is narrower than half a futures lot.
    strategy.entry.option_multiplier = .47;
    CHECK(strategy.OnTick(market, {}).option == 20);
    strategy.entry.entry_require_hedge_resolution = true;
    CHECK(strategy.OnTick(market, {}).option == 0);
    CHECK(strategy.entry_decisions.at(&call).result == "initial_delta_limit");
    strategy.entry.option_multiplier = 1;
    CHECK(strategy.OnTick(market, {}).option == 20);

    strategy.entry.entry_allocation = te::EntryAllocation::Portfolio;
    strategy.entry.portfolio_min_entry_qty = 20;
    call.asks.front().qty = 19;
    CHECK(strategy.OnTick(market, {}).option_orders.empty());
    call.asks.front().qty = 20;
    future.bids.front().qty = 10;
    CHECK(strategy.OnTick(market, {}).option_orders.empty());
    future.bids.front().qty = 11;
    const auto open = strategy.OnTick(market, {});
    CHECK(open.option_orders.size() == 1);
    if (open.option_orders.empty()) return;
    CHECK(open.option_orders.front().quantity == 20);

    te::Position partial{.option = 19, .first_long_fill_ns = now,
                         .option_legs = {{"OPTION", 19}}};
    ++market.time_ns;
    market.option_order_pending = true;
    CHECK(strategy.OnTick(market, partial).option_orders.empty());
    market.option_order_pending = false;
    const auto unwind = strategy.OnTick(market, partial);
    CHECK(unwind.option_orders.size() == 1);
    if (unwind.option_orders.empty()) return;
    CHECK(unwind.option_orders.front().reason == "close_entry_below_minimum");
    CHECK(unwind.option_orders.front().quantity < 0);
}

void TestIvGapShortOnlyAndScheduledLiquidation() {
    auto strategy = MakeStrategy();
    strategy.qty = strategy.position_limit = 20;
    strategy.entry.iv_gap_short_only = true;
    strategy.entry.entry_max_residual_delta_pct = 5;
    strategy.fair_vol = .30;
    auto future = MakeBook(100, 100);
    auto call = MakeBook(Premium(.20), Premium(.20));
    call.component_id = "OPTION";
    constexpr auto now = te::kNanosecondsPerSecond;
    future.bid_time_ns = future.ask_time_ns = call.bid_time_ns = call.ask_time_ns = now;
    const auto chain = MakeChain(future, call);
    te::Market market{chain, now};
    future.asks.front().qty = 11;
    call.asks.front().qty = call.bids.front().qty = 20;
    CHECK(strategy.OnTick(market, {}).option == 0); // Low IV cannot open a long.

    strategy.fair_vol = .10;
    call.bids.front().qty = 19;
    CHECK(strategy.OnTick(market, {}).option == 0);
    call.bids.front().qty = 20;
    future.asks.front().qty = 10;
    CHECK(strategy.OnTick(market, {}).option == 0);
    future.asks.front().qty = 11;
    CHECK(strategy.OnTick(market, {}).option == -20);
    const te::Position short_partial{.option = -19, .future = 10};
    market.option_order_pending = true;
    CHECK(strategy.OnTick(market, short_partial).option == -19);
    market.option_order_pending = false;
    CHECK(strategy.OnTick(market, short_partial).option == 0);

    ++market.time_ns;
    strategy.entry.liquidate_from_ns = market.time_ns;
    const auto buy_back = strategy.OnTick(market, {.option = -20, .future = 11});
    CHECK(buy_back.option == 0);
    CHECK(buy_back.future == 11);
    future.asks.clear();
    CHECK(strategy.OnTick(market, {.future = 11}).future == 0);
    CHECK(strategy.OnTick(market, {}).option == 0);
}

void TestExpectedPnlEntryFilters() {
    auto future = MakeBook(100, 100);
    auto call = MakeBook(Premium(.20), Premium(.20));
    call.component_id = "OPTION";
    constexpr auto now = te::kNanosecondsPerSecond;
    future.bid_time_ns = future.ask_time_ns = call.bid_time_ns = call.ask_time_ns = now;
    const auto chain = MakeChain(future, call);
    for (auto allocation : {te::EntryAllocation::Single, te::EntryAllocation::Staged, te::EntryAllocation::Portfolio}) {
        auto strategy = MakeStrategy();
        strategy.entry.entry_mode = te::EntryMode::ExpectedPnl;
        strategy.entry.entry_allocation = allocation;
        strategy.entry.holding_seconds = 3600;
        strategy.entry.hedge_cost.enabled = false;
        strategy.entry.entry_pnl_buffer = 100;
        strategy.fair_vol = .35;
        te::Market market{chain, now};
        const auto buy = [&] {
            const auto target = strategy.OnTick(market, {});
            return target.option > 0 || !target.option_orders.empty();
        };

        CHECK(!buy());
        if (allocation == te::EntryAllocation::Portfolio) {
            CHECK(!strategy.portfolio_decisions.empty() &&
                  strategy.portfolio_decisions.front().result == "below_buffer" &&
                  strategy.portfolio_decisions.front().buffer == 100);
        } else {
            CHECK(strategy.entry_decisions.contains(&call) &&
                  strategy.entry_decisions.at(&call).result == "below_entry_buffer");
        }
        market.full_diagnostics = false;
        CHECK(!buy());

        strategy.entry.entry_pnl_buffer = 0;
        strategy.entry.entry_min_rv_iv_gap = .20;
        market.full_diagnostics = true;
        CHECK(!buy());
        if (allocation == te::EntryAllocation::Portfolio) {
            CHECK(!strategy.portfolio_decisions.empty() &&
                  strategy.portfolio_decisions.front().result == "below_entry_rv_iv_gap");
        } else {
            CHECK(strategy.entry_decisions.contains(&call) &&
                  strategy.entry_decisions.at(&call).result == "below_entry_rv_iv_gap");
        }
        market.full_diagnostics = false;
        CHECK(!buy());
        strategy.entry.entry_min_rv_iv_gap = .10;
        CHECK(buy());
    }
}

void TestGapDoesNotDiluteRv() {
    te::VolMisprice strategy = MakeStrategy();
    const std::uint64_t now = WarmRv(strategy);
    const double before = strategy.fair_vol;
    const te::Book future = MakeBook(100, 100);
    te::Book option;
    option.bids.push_back({Grid(1), 1});
    auto market_chain = MakeChain(future, option);
    te::Market market{market_chain};
    market.time_ns = now + 5 * strategy.bar_ns;
    (void)strategy.OnTick(market, {});
    CHECK(strategy.fair_vol > 0.0);
    CHECK(strategy.fair_vol == before);
}

void TestRollingRvEvictsOldReturns() {
    auto strategy = MakeStrategy();
    strategy.rv_bars = 2;
    strategy.rv_window_bars = 2;
    te::Book option;
    option.bids.push_back({Grid(1), 1});
    const double annual_scale = strategy.clock.AnnualTradingSeconds() / 60;
    const double jump = std::log(1.01);
    auto tick = [&](int bar, double mid) {
        auto future = MakeBook(mid, mid);
        const auto now = bar * strategy.bar_ns;
        future.bid_time_ns = future.ask_time_ns = now;
        const auto chain = MakeChain(future, option);
        (void)strategy.OnTick({chain, now}, {});
    };

    tick(1, 100);
    tick(2, 101);
    CHECK(strategy.fair_vol == 0);
    tick(3, 100);
    CHECK(Near(strategy.fair_vol, jump * std::sqrt(annual_scale), 1e-10));
    tick(4, 100);
    CHECK(Near(strategy.fair_vol, jump * std::sqrt(annual_scale / 2), 1e-10));
    tick(5, 100);
    CHECK(strategy.fair_vol == 0);

    // Thursday to Friday at midnight UTC. Consecutive minute samples belong
    // to different sessions, so the overnight jump must not evict a return.
    strategy.Reset();
    te::MarketTimeSettings settings;
    settings.weekdays_only = true;
    strategy.clock.Configure(settings);
    constexpr int midnight = 24 * 60;
    tick(midnight - 3, 100);
    tick(midnight - 2, 101);
    tick(midnight - 1, 100);
    const double before = strategy.fair_vol;
    CHECK(before > 0);
    tick(midnight, 120);
    CHECK(strategy.fair_vol == before);
    tick(midnight + 1, 120);
    CHECK(Near(strategy.fair_vol, before / std::sqrt(2.), 1e-10));
    tick(midnight + 2, 120);
    CHECK(strategy.fair_vol == 0);
}

void TestRollingRvAfterUnequalJumps() {
    auto rolling = MakeStrategy();
    rolling.rv_bars = 2;
    auto cumulative = rolling;
    rolling.rv_window_bars = 2;
    te::Book option;
    option.bids.push_back({Grid(1), 1});
    auto tick = [&](te::VolMisprice& strategy, int seconds, double mid) {
        auto future = MakeBook(mid, mid);
        const auto now = seconds * te::kNanosecondsPerSecond;
        future.bid_time_ns = future.ask_time_ns = option.bid_time_ns = option.ask_time_ns = now;
        const auto chain = MakeChain(future, option);
        return strategy.OnTick({chain, now}, {});
    };

    for (auto* strategy : {&rolling, &cumulative}) {
        tick(*strategy, 60, 100);
        tick(*strategy, 120, 101);
        tick(*strategy, 180, 101.125);
        tick(*strategy, 270, 101.125);
    }
    auto copy = rolling;
    option = MakeBook(Premium(.25), Premium(.25));
    const auto flat = tick(rolling, 330, 101.125);
    CHECK(rolling.fair_vol == 0);
    CHECK(!rolling.quoted() && flat.option == 0);
    const double annual = rolling.clock.AnnualTradingSeconds();
    const double a = *te::LogReturn(100, 101);
    const double b = *te::LogReturn(101, 101.125);
    tick(cumulative, 330, 101.125);
    CHECK(Near(cumulative.fair_vol, std::sqrt((a * a + b * b) * annual / 270), 1e-12));

    const auto live = tick(copy, 330, 101.1251);
    const double small = *te::LogReturn(101.125, 101.1251);
    CHECK(Near(copy.fair_vol, small * std::sqrt(annual / 150), 1e-12));
    CHECK(copy.quoted() && live.option == -1);
    copy.Reset();
    tick(copy, 390, 100);
    tick(copy, 450, 101);
    CHECK(copy.fair_vol == 0);
}

double PremiumAt(te::OptionRight right, double strike, double vol) {
    const te::Black76 spec{.forward = 100, .strike = strike, .vol = vol, .expiry = 1, .discount = 1};
    return te::PriceGreeks(right, spec).price;
}

void TestEachStrikeBidAskMidVol() {
    te::VectorFilter strategy;
    const te::Book future = MakeBook(100, 100);
    const te::Book call100 =
        MakeBook(PremiumAt(te::OptionRight::Call, 100, 0.19), PremiumAt(te::OptionRight::Call, 100, 0.21));
    const te::Book put100 =
        MakeBook(PremiumAt(te::OptionRight::Put, 100, 0.18), PremiumAt(te::OptionRight::Put, 100, 0.22));
    te::Book call110;
    call110.bids.push_back({Grid(PremiumAt(te::OptionRight::Call, 110, 0.25)), 1});
    const te::Leg legs[] = {
        {&future, kTick, te::LegKind::Future, 20260615, 0},
        {&call100, kTick, te::LegKind::Call, 20260615, 100},
        {&put100, kTick, te::LegKind::Put, 20260615, 100},
        {&call110, kTick, te::LegKind::Call, 20260615, 110},
    };
    auto market_chain = te::BuildChain(legs);
    strategy.Observe(&market_chain.expiries.front(), 100, 1);
    CHECK(strategy.strike_vols.size() == 2);
    CHECK(strategy.strike_vols[0].strike == 100);
    CHECK(strategy.strike_vols[0].call.bid && Near(*strategy.strike_vols[0].call.bid, 0.19, 1e-3));
    CHECK(strategy.strike_vols[0].call.ask && Near(*strategy.strike_vols[0].call.ask, 0.21, 1e-3));
    CHECK(strategy.strike_vols[0].call.mid && *strategy.strike_vols[0].call.mid > 0.19 &&
          *strategy.strike_vols[0].call.mid < 0.21);
    CHECK(strategy.strike_vols[0].put.bid && Near(*strategy.strike_vols[0].put.bid, 0.18, 1e-3));
    CHECK(strategy.strike_vols[0].put.ask && Near(*strategy.strike_vols[0].put.ask, 0.22, 1e-3));
    CHECK(strategy.strike_vols[0].put.mid);
    CHECK(strategy.strike_vols[1].strike == 110);
    CHECK(strategy.strike_vols[1].call.bid && Near(*strategy.strike_vols[1].call.bid, 0.25, 1e-3));
    CHECK(!strategy.strike_vols[1].call.ask);
    CHECK(!strategy.strike_vols[1].call.mid);
    CHECK(!strategy.strike_vols[1].put.bid);
    CHECK(!strategy.strike_vols[1].put.ask);
    CHECK(!strategy.strike_vols[1].put.mid);

    const double bid_px = PremiumAt(te::OptionRight::Call, 100, 0.10);
    const double ask_px = PremiumAt(te::OptionRight::Call, 100, 0.50);
    const double mid_px = 0.5 * (bid_px + ask_px);
    const te::Book wide = MakeBook(bid_px, ask_px);
    const te::Leg wide_legs[] = {
        {&future, kTick, te::LegKind::Future, 20260615, 0},
        {&wide, kTick, te::LegKind::Call, 20260615, 100},
    };
    auto wide_market_chain = te::BuildChain(wide_legs);
    strategy.Observe(&wide_market_chain.expiries.front(), 100, 1);
    const auto mid_vol = te::ImpliedVol(te::OptionRight::Call, 100, 100, 1, mid_px, 1);
    CHECK(strategy.strike_vols.size() == 1);
    CHECK(mid_vol && strategy.strike_vols[0].call.mid &&
          Near(*strategy.strike_vols[0].call.mid, *mid_vol, 1e-6));
    CHECK(strategy.strike_vols[0].call.bid && strategy.strike_vols[0].call.ask);
    const double averaged =
        0.5 * (*strategy.strike_vols[0].call.bid + *strategy.strike_vols[0].call.ask);
    CHECK(std::abs(*strategy.strike_vols[0].call.mid - averaged) > 1e-3);

    te::Book zero_bid;
    zero_bid.bids.push_back({Grid(0), 1});
    zero_bid.asks.push_back({Grid(PremiumAt(te::OptionRight::Call, 100, 0.20)), 1});
    te::Book below;
    below.bids.push_back({Grid(1), 1});
    below.asks.push_back({Grid(2), 1});
    const te::Leg bad_legs[] = {
        {&future, kTick, te::LegKind::Future, 20260615, 0},
        {&zero_bid, kTick, te::LegKind::Call, 20260615, 100},
        {&below, kTick, te::LegKind::Call, 20260615, 50},
    };
    auto bad_market_chain = te::BuildChain(bad_legs);
    strategy.Observe(&bad_market_chain.expiries.front(), 100, 1);
    CHECK(strategy.strike_vols.size() == 2);
    CHECK(strategy.strike_vols[0].strike == 50);
    CHECK(!strategy.strike_vols[0].call.bid);
    CHECK(!strategy.strike_vols[0].call.ask);
    CHECK(!strategy.strike_vols[0].call.mid);
    CHECK(strategy.strike_vols[1].strike == 100);
    CHECK(!strategy.strike_vols[1].call.bid);
    CHECK(!strategy.strike_vols[1].call.mid);
    CHECK(strategy.strike_vols[1].call.ask && *strategy.strike_vols[1].call.ask > 0.0);
}

void TestObservationNoise() {
    te::VectorFilter strategy;
    const te::Book future = MakeBook(100, 100);
    const te::Book call90 =
        MakeBook(PremiumAt(te::OptionRight::Call, 90, 0.28), PremiumAt(te::OptionRight::Call, 90, 0.32));
    const te::Book call100 =
        MakeBook(PremiumAt(te::OptionRight::Call, 100, 0.24), PremiumAt(te::OptionRight::Call, 100, 0.26));
    const te::Book call110 =
        MakeBook(PremiumAt(te::OptionRight::Call, 110, 0.26), PremiumAt(te::OptionRight::Call, 110, 0.34));
    const te::Book tight =
        MakeBook(PremiumAt(te::OptionRight::Call, 80, 0.20), PremiumAt(te::OptionRight::Call, 80, 0.20));
    const te::Book put70 =
        MakeBook(PremiumAt(te::OptionRight::Put, 70, 0.22), PremiumAt(te::OptionRight::Put, 70, 0.26));
    te::Book bid_only;
    bid_only.bids.push_back({Grid(PremiumAt(te::OptionRight::Call, 120, 0.30)), 1});
    const te::Leg legs[] = {
        {&future, kTick, te::LegKind::Future, 20260615, 0},
        {&put70, kTick, te::LegKind::Put, 20260615, 70},
        {&tight, kTick, te::LegKind::Call, 20260615, 80},
        {&call90, kTick, te::LegKind::Call, 20260615, 90},
        {&call100, kTick, te::LegKind::Call, 20260615, 100},
        {&call110, kTick, te::LegKind::Call, 20260615, 110},
        {&bid_only, kTick, te::LegKind::Call, 20260615, 120},
    };
    auto market_chain = te::BuildChain(legs);
    strategy.Observe(&market_chain.expiries.front(), 100, 1);
    CHECK(strategy.strike_vols.size() == 6);
    CHECK(strategy.obs_r.size() == 5);
    CHECK(strategy.strike_vols[0].r && strategy.strike_vols[0].put.r &&
          Near(*strategy.strike_vols[0].r, *strategy.strike_vols[0].put.r, 1e-15));
    CHECK(!strategy.strike_vols[0].call.r);
    CHECK(strategy.strike_vols[1].r && Near(*strategy.strike_vols[1].r, strategy.r_min, 1e-15));
    CHECK(strategy.strike_vols[2].r && Near(*strategy.strike_vols[2].r, 0.0004, 5e-4));
    CHECK(strategy.strike_vols[3].r && Near(*strategy.strike_vols[3].r, 0.0001, 5e-4));
    CHECK(strategy.strike_vols[4].r && Near(*strategy.strike_vols[4].r, 0.0016, 5e-4));
    CHECK(!strategy.strike_vols[5].r);
    CHECK(Near(strategy.obs_r[1], strategy.r_min, 1e-15));
    CHECK(Near(strategy.obs_r[2], 0.0004, 5e-4));
    CHECK(Near(strategy.obs_r[3], 0.0001, 5e-4));
    CHECK(Near(strategy.obs_r[4], 0.0016, 5e-4));
    for (std::size_t i = 0; i < strategy.obs_r.size(); ++i) {
        const te::QuoteVol& quote =
            strategy.strike_vols[i].call.r ? strategy.strike_vols[i].call : strategy.strike_vols[i].put;
        const double half = 0.5 * (*quote.ask - *quote.bid);
        CHECK(Near(strategy.obs_r[i], std::max(strategy.r_min, half * half), 1e-12));
    }
}

bool IsPsd(const std::vector<double>& a, std::size_t n) {
    std::vector<double> chol(n * n, 0.0);
    for (std::size_t i = 0; i < n; ++i) {
        for (std::size_t j = 0; j <= i; ++j) {
            double sum = a[i * n + j];
            for (std::size_t k = 0; k < j; ++k) {
                sum -= chol[i * n + k] * chol[j * n + k];
            }
            if (i == j) {
                if (sum < -1e-10) {
                    return false;
                }
                chol[i * n + j] = std::sqrt(std::max(0.0, sum));
            } else if (chol[j * n + j] > 1e-18) {
                chol[i * n + j] = sum / chol[j * n + j];
            } else if (std::abs(sum) > 1e-8) {
                return false;
            }
        }
    }
    return true;
}

void CheckNoiseInvariants(const std::vector<double>& got, std::size_t n, double q_std) {
    const double q2 = q_std * q_std;
    CHECK(got.size() == n * n);
    for (std::size_t i = 0; i < n; ++i) {
        CHECK(Near(got[i * n + i], q2, 1e-15));
        for (std::size_t j = 0; j < n; ++j) {
            CHECK(Near(got[i * n + j], got[j * n + i], 1e-15));
            CHECK(got[i * n + j] >= -1e-15);
            CHECK(got[i * n + j] <= q2 + 1e-12);
        }
    }
    CHECK(IsPsd(got, n));
}

void TestProcessNoiseFormula() {
    const double k3[] = {std::log(90.0 / 100.0), 0.0, std::log(110.0 / 100.0)};
    CHECK(Near(k3[0], -0.10536052, 1e-8));
    CHECK(Near(k3[1], 0.0, 1e-15));
    CHECK(Near(k3[2], 0.09531018, 1e-8));
    const std::vector<double> q3 = te::ProcessNoise(k3, 0.001, 0.1, 1.0);
    CheckNoiseInvariants(q3, 3, 0.001);
    const double q2 = 1e-6;
    const double denom = 2.0 * 0.1 * 0.1;
    auto coef = [&](int i, int j) {
        const double dk = k3[i] - k3[j];
        return std::exp(-(dk * dk) / denom);
    };
    CHECK(Near(q3[1] / q2, coef(0, 1), 1e-12));
    CHECK(Near(q3[2] / q2, coef(0, 2), 1e-12));
    CHECK(Near(q3[5] / q2, coef(1, 2), 1e-12));
    CHECK(Near(q3[1] / q2, 0.5740, 5e-5));
    CHECK(Near(q3[2] / q2, 0.1335, 5e-5));
    CHECK(Near(q3[5] / q2, 0.6350, 5e-5));

    const double k5[] = {-0.2, -0.1, 0.0, 0.1, 0.2};
    const std::vector<double> wide = te::ProcessNoise(k5, 0.002, 0.1, 1.0);
    CheckNoiseInvariants(wide, 5, 0.002);
    const double scale = 4e-6;
    const double step[] = {std::exp(-0.5), std::exp(-2.0), std::exp(-4.5), std::exp(-8.0)};
    for (int d = 1; d <= 4; ++d) {
        CHECK(Near(wide[d] / scale, step[d - 1], 1e-9));
    }
    CHECK(Near(wide[5 * 1 + 2] / scale, step[0], 1e-9));
    CHECK(Near(wide[5 * 2 + 4] / scale, step[1], 1e-9));

    const double k_narrow[] = {-0.1, 0.0, 0.1};
    const std::vector<double> apart = te::ProcessNoise(k_narrow, 0.001, 0.001, 1.0);
    CheckNoiseInvariants(apart, 3, 0.001);
    CHECK(apart[1] < 1e-12);
    CHECK(apart[2] < 1e-12);
    CHECK(apart[5] < 1e-12);

    const std::vector<double> locked = te::ProcessNoise(k_narrow, 0.001, 100.0, 1.0);
    CheckNoiseInvariants(locked, 3, 0.001);
    CHECK(Near(locked[1] / q2, 0.9999995, 1e-7));
    CHECK(Near(locked[2] / q2, 0.9999980, 1e-7));
    CHECK(Near(locked[5] / q2, 0.9999995, 1e-7));

    double shifted[3];
    for (int i = 0; i < 3; ++i) {
        shifted[i] = k3[i] - std::log(1.25);
    }
    const std::vector<double> moved = te::ProcessNoise(shifted, 0.001, 0.1, 1.0);
    for (std::size_t i = 0; i < q3.size(); ++i) {
        CHECK(Near(moved[i], q3[i], 1e-12));
    }
    const std::vector<double> doubled = te::ProcessNoise(k3, 0.002, 0.1, 1.0);
    for (std::size_t i = 0; i < q3.size(); ++i) {
        CHECK(Near(doubled[i], 4.0 * q3[i], 1e-12));
    }
    const std::vector<double> longer = te::ProcessNoise(k3, 0.001, 0.2, 1.0);
    const std::vector<double> two_dt = te::ProcessNoise(k3, 0.001, 0.1, 2.0);
    for (std::size_t i = 0; i < q3.size(); ++i) {
        CHECK(Near(two_dt[i], 2.0 * q3[i], 1e-12));
    }
    CHECK(longer[1] > q3[1]);
    CHECK(longer[2] > q3[2]);
    CHECK(longer[5] > q3[5]);
}

void TestProcessNoise() {
    te::VectorFilter strategy;
    const te::Book future = MakeBook(100, 100);
    te::Book books[5];
    te::Leg legs[6];
    legs[0] = {&future, kTick, te::LegKind::Future, 20260615, 0};
    for (int i = 0; i < 5; ++i) {
        const double strike = 100.0 * std::exp(0.01 * i);
        books[i] = MakeBook(PremiumAt(te::OptionRight::Call, strike, 0.20),
                            PremiumAt(te::OptionRight::Call, strike, 0.21));
        legs[i + 1] = {&books[i], kTick, te::LegKind::Call, 20260615, strike};
    }
    auto market_chain = te::BuildChain(legs);
    strategy.Observe(&market_chain.expiries.front(), 100, 1);
    constexpr int kN = 5;
    CHECK(strategy.obs_r.size() == kN);
    CHECK(strategy.obs_q.size() == kN * kN);
    CHECK(Near(strategy.obs_l, 0.04, 1e-12));
    const double q2 = strategy.q * strategy.q;
    CHECK(Near(strategy.obs_q[0], q2, 1e-15));
    const double near = q2 * std::exp(-0.0001 / (2.0 * 0.04 * 0.04));
    const double far = q2 * std::exp(-0.0016 / (2.0 * 0.04 * 0.04));
    CHECK(Near(strategy.obs_q[1], near, 1e-12));
    CHECK(Near(strategy.obs_q[kN], near, 1e-12));
    CHECK(Near(strategy.obs_q[4], far, 1e-12));
    CHECK(strategy.obs_q[1] > strategy.obs_q[4]);
}

void TestFilterInit() {
    te::VectorFilter strategy;
    const te::Book future = MakeBook(100, 100);
    const te::Book call90 =
        MakeBook(PremiumAt(te::OptionRight::Call, 90, 0.28), PremiumAt(te::OptionRight::Call, 90, 0.32));
    const te::Book call100 =
        MakeBook(PremiumAt(te::OptionRight::Call, 100, 0.24), PremiumAt(te::OptionRight::Call, 100, 0.26));
    const te::Book call110 =
        MakeBook(PremiumAt(te::OptionRight::Call, 110, 0.26), PremiumAt(te::OptionRight::Call, 110, 0.34));
    const te::Leg legs[] = {
        {&future, kTick, te::LegKind::Future, 20260615, 0},
        {&call90, kTick, te::LegKind::Call, 20260615, 90},
        {&call100, kTick, te::LegKind::Call, 20260615, 100},
        {&call110, kTick, te::LegKind::Call, 20260615, 110},
    };
    auto market_chain = te::BuildChain(legs);
    strategy.Observe(&market_chain.expiries.front(), 100, 1);
    constexpr std::size_t kN = 3;
    CHECK(strategy.state_x.size() == kN);
    CHECK(strategy.state_p.size() == kN * kN);
    CHECK(strategy.obs_r.size() == kN);
    CHECK(strategy.obs_q.size() == kN * kN);
    for (std::size_t i = 0; i < kN; ++i) {
        CHECK(strategy.strike_vols[i].call.mid);
        CHECK(Near(strategy.state_x[i], *strategy.strike_vols[i].call.mid, 1e-12));
        CHECK(Near(strategy.state_p[i * kN + i], strategy.obs_r[i], 1e-15));
        for (std::size_t j = 0; j < kN; ++j) {
            if (i != j) {
                CHECK(strategy.state_p[i * kN + j] == 0.0);
            }
        }
    }
    CHECK(Near(strategy.obs_r[0], 0.0004, 5e-4));
    CHECK(Near(strategy.obs_r[1], 0.0001, 5e-4));
    CHECK(Near(strategy.obs_r[2], 0.0016, 5e-4));
    strategy.state_x[0] = -1;
    strategy.Observe(&market_chain.expiries.front(), 100, 1);
    CHECK(strategy.state_x[0] == -1);
    const te::Leg fewer[] = {
        {&future, kTick, te::LegKind::Future, 20260615, 0},
        {&call90, kTick, te::LegKind::Call, 20260615, 90},
        {&call100, kTick, te::LegKind::Call, 20260615, 100},
    };
    market_chain = te::BuildChain(fewer);
    strategy.Observe(&market_chain.expiries.front(), 100, 1);
    CHECK(strategy.state_x.size() == 2);
    CHECK(strategy.state_x[0] > 0.0);
    CHECK(strategy.state_p.size() == 4);
}

void TestPredict() {
    te::VectorFilter strategy;
    strategy.state_x = {0.25, 0.30};
    strategy.state_p = {0.0004, 0.0, 0.0, 0.0001};
    strategy.obs_q = {0.000001, 0.0000005, 0.0000005, 0.000001};
    const std::vector<double> p0 = strategy.state_p;
    const std::vector<double> q = strategy.obs_q;
    strategy.predict();
    CHECK(strategy.state_x[0] == 0.25);
    CHECK(strategy.state_x[1] == 0.30);
    CHECK(Near(strategy.state_p[0], 0.000401, 1e-15));
    CHECK(Near(strategy.state_p[1], 0.0000005, 1e-15));
    CHECK(Near(strategy.state_p[2], 0.0000005, 1e-15));
    CHECK(Near(strategy.state_p[3], 0.000101, 1e-15));
    constexpr int kSteps = 4;
    for (int i = 1; i < kSteps; ++i) {
        strategy.predict();
    }
    CHECK(strategy.state_x[0] == 0.25);
    CHECK(strategy.state_x[1] == 0.30);
    for (std::size_t i = 0; i < p0.size(); ++i) {
        CHECK(Near(strategy.state_p[i], p0[i] + static_cast<double>(kSteps) * q[i], 1e-15));
        CHECK(Near(strategy.state_p[i], strategy.state_p[(i % 2) * 2 + i / 2], 1e-15));
    }
}

void TestCorrect() {
    te::VectorFilter strategy;
    strategy.state_x = {0.25, 0.30};
    strategy.state_p = {0.0004, 0.0001, 0.0001, 0.0002};
    strategy.correct(0, 0.27, 0.0001);
    CHECK(Near(strategy.state_x[0], 0.266, 1e-12));
    CHECK(Near(strategy.state_x[1], 0.304, 1e-12));
    CHECK(Near(strategy.state_p[0], 0.00008, 1e-12));
    CHECK(Near(strategy.state_p[1], 0.00002, 1e-12));
    CHECK(Near(strategy.state_p[2], 0.00002, 1e-12));
    CHECK(Near(strategy.state_p[3], 0.00018, 1e-12));
    CHECK(IsPsd(strategy.state_p, 2));

    te::VectorFilter apart;
    apart.state_x = {0.25, 0.30};
    apart.state_p = {0.0004, 0.0, 0.0, 0.0002};
    apart.correct(0, 0.27, 0.0001);
    CHECK(Near(apart.state_x[0], 0.266, 1e-12));
    CHECK(apart.state_x[1] == 0.30);
    CHECK(Near(apart.state_p[0], 0.00008, 1e-12));
    CHECK(apart.state_p[1] == 0.0);
    CHECK(apart.state_p[2] == 0.0);
    CHECK(apart.state_p[3] == 0.0002);

    te::VectorFilter flat;
    flat.state_x = {0.25, 0.30};
    flat.state_p = {0.0004, 0.0001, 0.0001, 0.0002};
    const std::vector<double> diag_before = {flat.state_p[0], flat.state_p[3]};
    flat.correct(0, 0.25, 0.0001);
    CHECK(flat.state_x[0] == 0.25);
    CHECK(flat.state_x[1] == 0.30);
    CHECK(Near(flat.state_p[0], 0.00008, 1e-12));
    CHECK(Near(flat.state_p[1], 0.00002, 1e-12));
    CHECK(Near(flat.state_p[3], 0.00018, 1e-12));
    CHECK(flat.state_p[0] <= diag_before[0]);
    CHECK(flat.state_p[3] <= diag_before[1]);

    te::VectorFilter loose = strategy;
    loose.state_x = {0.25, 0.30};
    loose.state_p = {0.0004, 0.0001, 0.0001, 0.0002};
    loose.correct(0, 0.27, 0.01);
    CHECK(std::abs(loose.state_x[0] - 0.25) < std::abs(0.266 - 0.25));

    te::VectorFilter junk;
    junk.state_x = {0.25, 0.30};
    junk.state_p = {0.0004, 0.0001, 0.0001, 0.0002};
    const auto x_before = junk.state_x;
    const auto p_before = junk.state_p;
    junk.correct(2, 0.27, 0.0001);
    junk.correct(0, std::numeric_limits<double>::quiet_NaN(), 0.0001);
    junk.correct(0, 0.0, 0.0001);
    junk.correct(0, -0.1, 0.0001);
    junk.correct(0, 0.27, 0.0);
    junk.correct(0, 0.27, -0.0001);
    CHECK(junk.state_x == x_before);
    CHECK(junk.state_p == p_before);
    junk.state_p[0] = -0.001;
    const auto bad_x = junk.state_x;
    const auto bad_p = junk.state_p;
    junk.correct(0, 0.27, 0.0001);
    CHECK(junk.state_x == bad_x);
    CHECK(junk.state_p == bad_p);

    te::VectorFilter serial;
    serial.state_x = {0.20, 0.25, 0.30};
    serial.state_p = {0.0004, 0.00005, 0.00002, 0.00005, 0.0003, 0.00004, 0.00002, 0.00004, 0.0002};
    const std::vector<double> obs = {0.22, 0.24, 0.33};
    const std::vector<double> noise = {0.0001, 0.0002, 0.00015};
    Eigen::Vector3d x = Eigen::Map<Eigen::Vector3d>(serial.state_x.data());
    Eigen::Matrix3d cov = Eigen::Map<Eigen::Matrix<double, 3, 3, Eigen::RowMajor>>(serial.state_p.data());
    Eigen::Vector3d z(obs[0], obs[1], obs[2]);
    Eigen::Matrix3d meas = Eigen::Matrix3d::Zero();
    meas.diagonal() << noise[0], noise[1], noise[2];
    const Eigen::Matrix3d gain = cov * (cov + meas).inverse();
    const Eigen::Vector3d batch_x = x + gain * (z - x);
    Eigen::Matrix3d batch_p = (Eigen::Matrix3d::Identity() - gain) * cov;
    batch_p = 0.5 * (batch_p + batch_p.transpose());
    for (std::size_t i = 0; i < obs.size(); ++i) {
        serial.correct(i, obs[i], noise[i]);
    }
    for (int i = 0; i < 3; ++i) {
        CHECK(Near(serial.state_x[static_cast<std::size_t>(i)], batch_x(i), 1e-9));
        for (int j = 0; j < 3; ++j) {
            CHECK(Near(serial.state_p[static_cast<std::size_t>(i * 3 + j)], batch_p(i, j), 1e-9));
        }
    }
}

void TestGammaPnlControl() {
    auto strategy = MakeStrategy();
    strategy.strike = 0;
    strategy.entry.entry_mode = te::EntryMode::ExpectedPnl;
    strategy.entry.holding_seconds = .1 * te::kSecondsPerYear;
    strategy.entry.hedge_cost.time_step_seconds = 18000;
    strategy.fair_vol = .30;
    auto future = MakeBook(100, 100);
    // At zero rates both specified theta/gamma ratios imply IV = sqrt(.05).
    // The two near-identical IVs produce the reference cash amounts to one cent.
    const double vol = std::sqrt(.05);
    auto a = MakeBook(Premium(vol - .00001), Premium(vol - .00001));
    const double put = PremiumAt(te::OptionRight::Put, 115, vol + .00001);
    auto b = MakeBook(put, put);
    const te::Leg legs[] = {{&future, kTick, te::LegKind::Future, 20260615, 0},
                            {&a, kTick, te::LegKind::Call, 20260615, 100},
                            {&b, kTick, te::LegKind::Put, 20260615, 115}};
    auto market_chain = te::BuildChain(legs, true);
    te::Market market{market_chain, 100};
    for (auto book : {&a, &b, &future}) book->bid_time_ns = book->ask_time_ns = 100;
    a.component_id = "A";
    b.component_id = "B";
    strategy.entry.option_multipliers["A"] = 1. / te::PriceGreeks(te::OptionRight::Call, {100,100,vol,1,1}).gamma;
    strategy.entry.option_multipliers["B"] = .6 / te::PriceGreeks(te::OptionRight::Put, {100,115,vol,1,1}).gamma;
    strategy.entry.option_exit_commissions = {{"A", 24}, {"B", 4}};
    CHECK(strategy.OnTick(market, {}).option == 1 && strategy.strike == 115 && strategy.right == te::OptionRight::Put);
    CHECK(strategy.entry_decisions.size() == 2);
    if (strategy.entry_decisions.size() != 2) return;
    const auto& call = strategy.entry_decisions.at(&a).pnl;
    const auto& chosen = strategy.entry_decisions.at(&b);
    CHECK(Near(call.gamma_pnl, 45, .005) && Near(-call.theta_pnl, 25, .005) && Near(call.net(), -4, .005));
    CHECK(Near(chosen.pnl.gamma_pnl, 27, .005) && Near(-chosen.pnl.theta_pnl, 15, .005) && Near(chosen.pnl.net(), 8, .005));
    auto rv = chosen.break_even_rv;
    a.asks.clear();
    for (double offset : {-.001, 0., .001}) {
        strategy.fair_vol = rv + offset;
        const auto target = strategy.OnTick(market, {});
        const double net = strategy.entry_decisions.at(&b).pnl.net();
        CHECK(offset == 0 ? Near(net, 0, 1e-12) : offset * net > 0);
        CHECK(target.option == (offset > 0 ? 1 : 0));
    }
}

void TestSplineHedgesWhenAllOptionsStale() {
    auto strategy = MakeStrategy();
    strategy.entry.entry_mode = te::EntryMode::ExpectedPnl;
    strategy.entry.holding_seconds = 3600;
    strategy.fair_vol = .30;
    strategy.svi_max_quote_age_ns = 10;
    auto future = MakeBook(100, 100);
    auto call = MakeBook(Premium(.2), Premium(.2));
    auto market_chain = MakeChain(future, call);
    te::Market market{market_chain};
    market.time_ns = 80;
    call.bid_time_ns = call.ask_time_ns = future.bid_time_ns = future.ask_time_ns = 80;
    // Observe the held call while its IV can still be measured.
    (void)strategy.OnTick(market, {.option = 2});
    market.time_ns = 100;
    future.bid_time_ns = future.ask_time_ns = 100;
    const auto outside = strategy.OnTick(market, {.option = 2, .future = 5});
    CHECK(outside.option == 2 && outside.future == -1);
    const auto inside = strategy.OnTick(market, {.option = 2, .future = -1});
    CHECK(inside.option == 2 && inside.future == -1);
}

void TestSplineCloseWithStaleFuture() {
    auto strategy = MakeStrategy();
    strategy.fair_vol = .2;
    strategy.qty = strategy.position_limit = 2;
    strategy.entry.holding_seconds = 3600;
    strategy.svi_max_quote_age_ns = 10;
    auto future = MakeBook(100, 100);
    auto call = MakeBook(Premium(.2), Premium(.2));
    call.component_id = "C100";
    call.asks.front().qty = 2;
    auto market_chain = MakeChain(future, call);
    te::Market market{market_chain};
    market.time_ns = 100;
    future.bid_time_ns = future.ask_time_ns = 1;
    call.bid_time_ns = call.ask_time_ns = 100;
    const te::Position held{.option = 2, .future = 5};
    auto legacy = strategy;
    CHECK(legacy.OnTick(market, held).option == 0);
    strategy.entry.entry_mode = te::EntryMode::ExpectedPnl;
    const auto close = strategy.OnTick(market, held);
    CHECK(close.option == 0 && close.future == 5);
    std::vector<te::TouchOrder> orders;
    te::OrdersForTarget(close, held, &call, &future, orders);
    CHECK(orders.size() == 1 && orders[0].component_id == "C100" &&
          orders[0].side == transport::BusSide::Sell && orders[0].qty == 2);

    strategy.fair_vol = .4;
    CHECK(strategy.OnTick(market, {}).option == 0);
    future.bid_time_ns = future.ask_time_ns = 100;
    CHECK(strategy.OnTick(market, {}).option == 2);

    // The last futures touch also prices the other fresh nodes for the reduction gate.
    future.bid_time_ns = future.ask_time_ns = 1;
    auto left = MakeBook(10.1, 10.1);
    auto right = MakeBook(5, 5);
    left.bid_time_ns = left.ask_time_ns = right.bid_time_ns = right.ask_time_ns = 100;
    const te::Leg legs[] = {{&future, kTick, te::LegKind::Future, 20260615, 0},
                            {&left, kTick, te::LegKind::Call, 20260615, 90},
                            {&call, kTick, te::LegKind::Call, 20260615, 100},
                            {&right, kTick, te::LegKind::Call, 20260615, 110}};
    market_chain = te::BuildChain(legs);
    strategy.fair_vol = .2;
    for (bool allow : {false, true}) {
        strategy.allow_reduce_on_invalid_smile = allow;
        const auto target = strategy.OnTick(market, held);
        CHECK(target.option == (allow ? 0 : 2) && target.future == 5);
    }
}

void TestExpiryRebind() {
    auto strategy = MakeStrategy();
    auto old_future = MakeBook(99, 101);
    auto new_future = MakeBook(199, 201);
    auto old_option = MakeBook(5, 6);
    auto new_option = MakeBook(3, 4);
    const te::Leg legs[] = {
        {&old_future, kTick, te::LegKind::Future, 20260615, 0},
        {&old_option, kTick, te::LegKind::Call, 20260615, 100},
        {&new_future, kTick, te::LegKind::Future, 20260915, 0},
        {&new_option, kTick, te::LegKind::Put, 20260915, 200},
    };
    const auto chain = te::BuildChain(legs);
    strategy.BindExpiry(chain, 20260615);
    CHECK(strategy.expiry_date == 20260615);
    strategy.strike = 100;
    strategy.fair_vol = 0.3;
    strategy.filter.level = 0.2;
    strategy.restricted_ticks = 7;

    // The first expiry drops from the feed while flat.
    const auto remaining = te::BuildChain(std::span(legs).subspan(2));
    strategy.BindExpiry(remaining, 20260616);
    CHECK(strategy.expiry_date == 20260915 && strategy.strike == 0);
    CHECK(strategy.fair_vol == 0 && strategy.filter.level == 0);
    CHECK(strategy.restricted_ticks == 7);
    const auto quote = te::FindQuote(remaining, strategy.expiry_date, 200, false);
    CHECK(quote.future == &new_future && quote.option == &new_option);
}

void TestFlattenHedgeAfterOptionFill() {
    for (int initial_future : {1, -1, -3, 2}) {
        auto strategy = MakeStrategy();
        strategy.entry.entry_mode = te::EntryMode::ExpectedPnl;
        strategy.entry.exit_mode = te::ExitMode::HoldVsClose;
        strategy.entry.holding_seconds = 30;
        strategy.fair_vol = .1;
        strategy.hedge_band = 3;
        strategy.svi_max_quote_age_ns = 10;
        auto future = MakeBook(99, 101);
        future.component_id = "FUT";
        future.bids.front().qty = future.asks.front().qty = 5;
        future.bid_time_ns = future.ask_time_ns = 100;
        auto call = MakeBook(Premium(.2), Premium(.2));
        call.component_id = "C100";
        call.bids.front().qty = 2;
        call.bid_time_ns = call.ask_time_ns = 100;
        auto market_chain = MakeChain(future, call);
        te::Market market{market_chain};
        market.time_ns = 100;
        te::Position filled{.option = 2, .future = static_cast<double>(initial_future), .first_long_fill_ns = 0};
        std::unordered_map<std::uint64_t, te::LiveOrder> live;
        std::vector<te::TouchOrder> orders;
        const auto tick = [&] {
            market.option_order_pending = live.contains(1) && live.at(1).leaves > 0;
            market.future_order_pending = live.contains(2) && live.at(2).leaves > 0;
            market.option_sell_pending = market.option_order_pending;
            const auto seen = te::SeenPosition(filled, live);
            market.accounted_position = seen;
            const auto target = strategy.OnTick(market, filled);
            orders.clear();
            te::OrdersForTarget(target, seen, &call, &future, orders);
            return target;
        };

        const auto close = tick();
        CHECK(close.option == 0 && close.future == initial_future);
        CHECK(strategy.exit_decision && strategy.exit_decision->reason == "close_pnl");
        CHECK(strategy.exit_decision && strategy.exit_decision->pnl &&
              strategy.exit_decision->pnl->futures_unwind_now == std::abs(initial_future));
        CHECK(orders.size() == 1 && orders[0].component_id == "C100" &&
              orders[0].side == transport::BusSide::Sell && orders[0].qty == 2);
        live[1] = {.option = true, .sign = -1, .leaves = 2};
        CHECK(tick().future == initial_future && orders.empty());
        transport::BusTrade fill{};
        fill.client_order_id = 1;
        fill.exec_type = transport::BusExecType::Fill;
        fill.qty = 1;
        fill.leaves = 1;
        te::ApplyOwnTrade(fill, live.at(1), filled, market.time_ns);
        CHECK(filled.option == 1 && tick().future == initial_future && orders.empty());
        fill.leaves = 0;
        te::ApplyOwnTrade(fill, live.at(1), filled, market.time_ns);
        CHECK(filled.option == 0 && filled.future == initial_future);

        market.time_ns = 120;
        CHECK(tick().future == initial_future && orders.empty());
        future.bid_time_ns = future.ask_time_ns = market.time_ns;
        const auto flatten = tick();
        CHECK(flatten.option == 0 && flatten.future == 0);
        const bool sell = initial_future > 0;
        const auto quantity = static_cast<std::uint64_t>(std::abs(initial_future));
        CHECK(orders.size() == 1 && orders[0].component_id == "FUT" && orders[0].qty == quantity &&
              orders[0].side == (sell ? transport::BusSide::Sell : transport::BusSide::Buy) &&
              Near(te::PriceToDouble(orders[0].price, kTick).value_or(0), sell ? 99 : 101, 1e-12));
        if (orders.size() != 1) continue;

        live[2] = {.option = false, .sign = sell ? -1 : 1, .leaves = quantity};
        ++market.time_ns;
        CHECK(tick().future == 0 && orders.empty() && strategy.hedge_residual == initial_future);
        fill.client_order_id = 2;
        if (quantity == 1) {
            fill.qty = 1;
            fill.leaves = 0;
            te::ApplyOwnTrade(fill, live.at(2), filled, market.time_ns);
            CHECK(tick().future == 0 && orders.empty() && strategy.hedge_residual == 0);
            continue;
        }
        fill.qty = 1;
        fill.leaves = quantity - 1;
        te::ApplyOwnTrade(fill, live.at(2), filled, market.time_ns);
        CHECK(filled.future == (sell ? 1 : -1) * static_cast<double>(quantity - 1) &&
              live.at(2).leaves == quantity - 1);
        ++market.time_ns;
        CHECK(te::SeenPosition(filled, live).future == 0);
        CHECK(tick().future == 0 && orders.empty());
        CHECK(strategy.hedge_residual == filled.future);
        fill.exec_type = transport::BusExecType::Cancel;
        te::ApplyOwnTrade(fill, live.at(2), filled, market.time_ns);
        CHECK(tick().future == 0 && orders.size() == 1 && orders.front().qty == quantity - 1);
    }
}

void TestProtectiveHedgeAfterPartialCloseFill() {
    auto strategy = MakeStrategy();
    strategy.entry.entry_mode = te::EntryMode::ExpectedPnl;
    strategy.entry.exit_mode = te::ExitMode::HoldVsClose;
    strategy.entry.holding_seconds = 30;
    strategy.fair_vol = .1;
    strategy.hedge_band = .55;
    strategy.svi_max_quote_age_ns = 10;
    auto future = MakeBook(99, 101);
    auto option = MakeBook(Premium(.2), Premium(.2));
    future.component_id = "FUT";
    option.component_id = "OPTION";
    const auto chain = MakeChain(future, option);
    te::Market market{chain, 100};
    future.bid_time_ns = future.ask_time_ns = option.bid_time_ns = option.ask_time_ns = market.time_ns;
    te::Position filled{.option = 6, .future = -3, .first_long_fill_ns = 0};
    std::unordered_map<std::uint64_t, te::LiveOrder> live{
        {1, {.option = true, .sign = -1, .leaves = 0}},
        {2, {.option = false, .sign = 1, .leaves = 0}},
    };
    auto& sale = live.at(1);
    auto& hedge = live.at(2);
    std::vector<te::TouchOrder> orders;
    const auto tick = [&] {
        const auto seen = te::SeenPosition(filled, live);
        market.accounted_position = seen;
        market.option_order_pending = market.option_sell_pending = sale.leaves > 0;
        market.future_order_pending = hedge.leaves > 0;
        const auto target = strategy.OnTick(market, filled);
        orders.clear();
        te::OrdersForTarget(target, seen, market.option_order_pending ? nullptr : &option,
                            market.future_order_pending ? nullptr : &future, orders);
        return target;
    };
    const auto initial = tick();
    CHECK(initial.option == 0 && initial.future == -3);

    sale.leaves = 6;
    ++market.time_ns;
    const auto delayed = tick();
    CHECK(delayed.option == 0 && delayed.future == -3 && orders.empty());
    const double before = strategy.hedge_residual;

    transport::BusTrade fill{};
    fill.exec_type = transport::BusExecType::Fill;
    fill.qty = 4;
    fill.leaves = 2;
    ++market.time_ns;
    te::ApplyOwnTrade(fill, sale, filled, market.time_ns);
    const auto protect = tick();
    CHECK(filled.option == 2 && market.accounted_position->option == 0);
    CHECK(protect.option == 0 && protect.future == -1);
    CHECK(Near(strategy.hedge_residual, before - 4 * strategy.hedge_greeks.delta(), 1e-12));
    CHECK(orders.size() == 1 && orders.front().side == transport::BusSide::Buy && orders.front().qty == 2);

    hedge.leaves = 2;
    fill.qty = 1;
    fill.leaves = 1;
    te::ApplyOwnTrade(fill, hedge, filled, market.time_ns);
    CHECK(tick().future == -1 && orders.empty());

    transport::BusTrade cancel{};
    cancel.exec_type = transport::BusExecType::Cancel;
    te::ApplyOwnTrade(cancel, sale, filled, market.time_ns);
    te::ApplyOwnTrade(cancel, hedge, filled, market.time_ns);
    strategy.fair_vol = .005;
    const auto retry = tick();
    CHECK(retry.option == 0 && retry.future == -1);

    sale.leaves = 2;
    hedge.leaves = 1;
    fill.qty = 2;
    fill.leaves = 0;
    te::ApplyOwnTrade(fill, sale, filled, market.time_ns);
    strategy.hedge_band = 10;
    CHECK(tick().future == -1 && orders.empty());
    fill.qty = 1;
    te::ApplyOwnTrade(fill, hedge, filled, market.time_ns);
    CHECK(filled.future == -1 && tick().future == 0);
    CHECK(orders.size() == 1 && orders.front().component_id == "FUT" && orders.front().qty == 1);
}

void TestGapFlipWaitsForFlatHedge() {
    auto strategy = MakeStrategy();
    strategy.qty = strategy.position_limit = 5;
    strategy.fair_vol = .20;
    auto future = MakeBook(100, 100);
    auto option = MakeBook(Premium(.30), Premium(.30));
    const auto chain = MakeChain(future, option);
    te::Market market{chain, 100};
    future.bid_time_ns = future.ask_time_ns = option.bid_time_ns = option.ask_time_ns = market.time_ns;
    const te::Position long_option{.option = 5, .future = -3};
    CHECK(strategy.OnTick(market, long_option).option == 0);
    const auto waiting = strategy.OnTick(market, {.future = -3});
    CHECK(waiting.option == 0 && waiting.future == 0);
    CHECK(strategy.OnTick(market, {}).option == -5);
}

void TestFlatOptionHedgeGates() {
    auto strategy = MakeStrategy();
    strategy.entry.entry_mode = te::EntryMode::ExpectedPnl;
    strategy.entry.holding_seconds = 3600;
    strategy.svi_max_quote_age_ns = 10;
    strategy.hedge_band = 1.5;
    auto future = MakeBook(99, 101);
    future.bid_time_ns = future.ask_time_ns = 1;
    const te::Book empty_call;
    auto market_chain = MakeChain(future, empty_call);
    te::Market market{market_chain};
    market.time_ns = 100;
    std::vector<te::TouchOrder> orders;
    for (double residual : {5., -5.}) {
        const te::Position flat{.future = residual};
        const auto stale = strategy.OnTick(market, flat);
        CHECK(stale.future == residual);
        te::OrdersForTarget(stale, flat, nullptr, &future, orders);
        CHECK(orders.empty());
    }
    future.bid_time_ns = future.ask_time_ns = market.time_ns;
    const te::Position inside{.future = 1};
    const auto keep = strategy.OnTick(market, inside);
    CHECK(keep.future == 0);
    te::OrdersForTarget(keep, inside, nullptr, &future, orders);
    CHECK(orders.size() == 1 && orders.front().qty == 1);
    market.option_order_pending = true;
    CHECK(strategy.OnTick(market, {.future = 2}).future == 2);
    market.option_order_pending = false;
    // The remaining futures can also be closed with no IV or warmed-up RV.
    CHECK(strategy.OnTick(market, {.future = 2}).future == 0);
}

void TestExitPnLArithmetic() {
    te::OptionExitPnL pnl{12, 8, 3, 4, 0, 5, 3, 4};
    CHECK(pnl.close_now() == -7 && pnl.hold() == -8 && pnl.advantage() == -1);
    CHECK(pnl.should_close(0) && !pnl.should_close(1));
    pnl.option_exit_now += 10;
    pnl.option_exit_at_end += 10;
    CHECK(pnl.close_now() == -17 && pnl.hold() == -18 && pnl.advantage() == -1);
    pnl.hedge_rebalance = 4;
    CHECK(pnl.advantage() == 0 && !pnl.should_close(0));
    pnl.hedge_rebalance = 2;
    CHECK(pnl.advantage() == 2 && !pnl.should_close(0));
}

void TestHoldVsCloseOverridesGap() {
    constexpr std::uint64_t fill_ns = 1'000'000'000'000ULL;
    for (double rv : {.19, .205}) {
        const bool close = rv < .2;
        auto strategy = MakeStrategy();
        strategy.fair_vol = rv;
        strategy.edge_in = .05;
        strategy.edge_out = .007;
        strategy.position_limit = 2;
        strategy.hedge_band = 5;
        strategy.entry.entry_mode = te::EntryMode::ExpectedPnl;
        strategy.entry.holding_seconds = 3600;
        strategy.entry.hedge_cost.enabled = false;
        strategy.entry.option_exit_commission = 1;
        auto future = MakeBook(99, 101);
        auto call = MakeBook(Premium(.2) - .0001, Premium(.2) + .0001);
        future.component_id = "FUT";
        call.component_id = "CALL";
        const auto chain = MakeChain(future, call);
        te::Market market{chain};
        market.time_ns = fill_ns + 2'000'000'000;
        future.bid_time_ns = future.ask_time_ns = call.bid_time_ns = call.ask_time_ns = market.time_ns;
        market.filled = {.option = 2, .future = -1, .first_long_fill_ns = fill_ns};
        auto legacy = strategy;
        CHECK(legacy.OnTick(market, market.filled).option == (close ? 2 : 0));

        strategy.entry.exit_mode = te::ExitMode::HoldVsClose;
        const auto initial = strategy;
        const auto tick = [&] {
            const auto target = strategy.OnTick(market, market.filled);
            std::vector<te::TouchOrder> orders;
            te::OrdersForTarget(target, market.filled, &call, &future, orders);
            return orders;
        };
        const auto orders = tick();
        CHECK(strategy.exit_decision && strategy.exit_decision->pnl);
        if (!strategy.exit_decision || !strategy.exit_decision->pnl) continue;
        const auto pnl = *strategy.exit_decision->pnl;
        CHECK(strategy.exit_decision->reason == (close ? "close_pnl" : "hold_pnl"));
        CHECK(pnl.futures_unwind_now == 0 && pnl.hedge_adjustment == 0 && pnl.futures_unwind_at_end == 0);
        CHECK(orders.size() == static_cast<unsigned>(close));
        if (!orders.empty()) {
            CHECK(orders[0].side == transport::BusSide::Sell && orders[0].qty == 2);
            CHECK(te::PriceToDouble(orders[0].price, kTick) == te::PriceToDouble(call.bids[0].price, kTick));
        }
        strategy = initial;
        strategy.entry.option_entry_commission = 50;
        strategy.entry.option_exit_commission = 4;
        CHECK(tick().size() == orders.size());
        const auto changed = *strategy.exit_decision->pnl;
        CHECK(Near(changed.advantage(), pnl.advantage(), 1e-12));
        CHECK(Near(changed.hold(), pnl.hold() - 6, 1e-12));
        CHECK(Near(changed.close_now(), pnl.close_now() - 6, 1e-12));
        if (close) {
            strategy = initial;
            strategy.entry.exit_pnl_buffer = -changed.advantage();
            CHECK(tick().empty());
        }
    }
}

void TestHoldVsCloseHedgeCosts() {
    for (auto right : {te::OptionRight::Call, te::OptionRight::Put}) {
        auto strategy = MakeStrategy();
        strategy.right = right;
        strategy.fair_vol = .3;
        strategy.hedge_band = .3;
        strategy.entry.entry_mode = te::EntryMode::ExpectedPnl;
        strategy.entry.exit_mode = te::ExitMode::HoldVsClose;
        strategy.entry.holding_seconds = 3600;
        strategy.entry.future_multiplier = 2;
        strategy.entry.future_fx_to_pnl = 2;
        strategy.entry.option_multipliers["OPTION"] = 16;
        strategy.entry.option_fx_overrides["OPTION"] = .5;
        strategy.entry.futures_fee_per_contract = .5;
        const double premium = Premium(.2);
        auto option = MakeBook(premium - .01, premium + .01);
        auto future = MakeBook(99.75, 100.25);
        option.component_id = "OPTION";
        future.component_id = "FUT";
        const te::Leg legs[] = {{&future, kTick, te::LegKind::Future, 20260615, 0},
                                {&option, kTick, right == te::OptionRight::Call ? te::LegKind::Call : te::LegKind::Put,
                                 20260615, 100}};
        constexpr std::uint64_t second = 1'000'000'000ULL;
        const auto chain = te::BuildChain(legs, true);
        te::Market market{chain, 3595 * second};
        option.bid_time_ns = option.ask_time_ns = future.bid_time_ns = future.ask_time_ns = market.time_ns;
        const double inventory = right == te::OptionRight::Call ? -2 : 2;
        market.filled = {.option = 2, .future = inventory, .first_long_fill_ns = 0};
        const auto initial = strategy;
        for (auto method : kForecastMethods) {
            strategy = initial;
            strategy.entry.hedge_cost.method = method;
            const auto target = strategy.OnTick(market, market.filled);
            CHECK(target.option == 2 && target.future == inventory);
            CHECK(strategy.exit_decision && strategy.exit_decision->pnl);
            if (!strategy.exit_decision || !strategy.exit_decision->pnl) continue;
            const auto& pnl = *strategy.exit_decision->pnl;
            CHECK(pnl.hedge_adjustment == 0 && pnl.hedge_rebalance == 0);
            CHECK(Near(pnl.option_exit_now, .16, 1e-12));
            CHECK(pnl.futures_unwind_now == 3 && Near(pnl.futures_unwind_at_end, 3, 1e-8));
        }
        strategy = initial;
        strategy.entry.hedge_cost.method = te::HedgeCostMethod::MonteCarlo;
        strategy.entry.hedge_cost.paths = 0;
        CHECK(strategy.OnTick(market, market.filled).option == 2);
        CHECK(strategy.exit_decision && strategy.exit_decision->reason == "invalid_hedge_forecast");
    }
}

void TestHoldVsCloseFillClock() {
    constexpr std::uint64_t second = 1'000'000'000ULL;
    constexpr std::uint64_t first = 10 * 3600 * second;
    for (bool svi : {false, true}) {
        auto strategy = MakeStrategy();
        strategy.use_svi = svi;
        strategy.entry.entry_mode = te::EntryMode::ExpectedPnl;
        strategy.entry.exit_mode = te::ExitMode::HoldVsClose;
        strategy.entry.holding_seconds = 3600;
        strategy.svi_max_quote_age_ns = 10 * second;
        auto future = MakeBook(99, 101);
        auto call = MakeBook(Premium(.2), Premium(.2));
        future.component_id = "FUT";
        call.component_id = "CALL";
        const auto chain = MakeChain(future, call);
        te::Market market{chain};
        te::Position filled{.future = -2};
        std::unordered_map<std::uint64_t, te::LiveOrder> live;
        const auto fill = [&](std::uint64_t at, std::uint64_t id, std::uint64_t qty, std::uint64_t leaves,
                              transport::BusExecType type = transport::BusExecType::Fill) {
            transport::BusTrade trade;
            trade.exec_type = type;
            trade.qty = qty;
            trade.leaves = leaves;
            auto& order = live.at(id);
            te::ApplyOwnTrade(trade, order, filled, at);
            if (!order.leaves) live.erase(id);
        };
        const auto tick = [&](std::uint64_t at) {
            market.time_ns = at;
            market.filled = filled;
            market.option_order_pending = std::ranges::any_of(live, [](const auto& item) {
                return item.second.option;
            });
            market.future_order_pending = std::ranges::any_of(live, [](const auto& item) {
                return !item.second.option;
            });
            const auto target = strategy.OnTick(market, filled);
            std::vector<te::TouchOrder> orders;
            te::OrdersForTarget(target, filled, &call, &future, orders);
            return orders;
        };

        live[1] = {.option = true, .sign = 1, .leaves = 3};
        fill(first, 1, 1, 2);
        fill(first + 300 * second, 1, 2, 0);
        CHECK(filled.first_long_fill_ns == first);
        const auto before = first + 3000 * second;
        call.bid_time_ns = call.ask_time_ns = before;
        CHECK(tick(before).empty());
        CHECK(strategy.exit_decision->remaining_seconds == 600);
        CHECK(strategy.exit_decision->reason == "missing_or_stale_future");
        const auto deadline = first + 3600 * second;
        CHECK(tick(deadline).empty());
        CHECK(strategy.exit_decision->reason == "missing_or_stale_bid");
        call.bid_time_ns = deadline;
        strategy.allow_reduce_on_invalid_smile = false;
        CHECK(tick(deadline).empty());
        CHECK(strategy.exit_decision->reason == "blocked_smile");
        strategy.allow_reduce_on_invalid_smile = true;
        auto orders = tick(deadline);
        CHECK(orders.size() == 1 && orders[0].component_id == "CALL" && orders[0].qty == 3 &&
              orders[0].side == transport::BusSide::Sell);
        CHECK(strategy.exit_decision->reason == "close_deadline" && strategy.exit_decision->deadline_ns == deadline);
        live[2] = {.option = true, .sign = -1, .leaves = 3};
        fill(deadline + second, 2, 1, 2);
        CHECK(tick(deadline + second).empty());
        CHECK(strategy.exit_decision->reason == "option_ioc_pending" && filled.first_long_fill_ns == first);
        fill(deadline + 2 * second, 2, 0, 0, transport::BusExecType::Cancel);
        orders = tick(deadline + 2 * second);
        CHECK(orders.size() == 1 && orders[0].qty == 2 && orders[0].component_id == "CALL");
        live[3] = {.option = true, .sign = -1, .leaves = 2};
        fill(deadline + 3 * second, 3, 2, 0);
        CHECK(!filled.first_long_fill_ns && tick(deadline + 3 * second).empty());
        future.bid_time_ns = future.ask_time_ns = deadline + 4 * second;
        orders = tick(deadline + 4 * second);
        CHECK(orders.size() == 1 && orders[0].component_id == "FUT" && orders[0].qty == 2 &&
              orders[0].side == transport::BusSide::Buy);
        live[4] = {.sign = 1, .leaves = 2};
        fill(deadline + 5 * second, 4, 1, 1);
        CHECK(tick(deadline + 5 * second).empty());
        fill(deadline + 6 * second, 4, 1, 0);
        live[5] = {.option = true, .sign = 1, .leaves = 1};
        fill(deadline + 7 * second, 5, 1, 0);
        CHECK(filled.first_long_fill_ns == deadline + 7 * second);
    }
}

void TestHoldVsCloseExpiryDeadline() {
    constexpr std::uint64_t second = te::kNanosecondsPerSecond;
    constexpr int date = 20260615;
    auto strategy = MakeStrategy();
    te::MarketTimeSettings times;
    times.option_expiry_minute = 960;
    times.option_last_trade_minute = 900;
    strategy.clock.Configure(times);
    strategy.entry.entry_mode = te::EntryMode::ExpectedPnl;
    strategy.entry.exit_mode = te::ExitMode::HoldVsClose;
    strategy.entry.holding_seconds = 3600;
    strategy.ioc_timing = te::IocTiming::ForFeed(-1, second);
    auto future = MakeBook(99, 101);
    auto call = MakeBook(Premium(.2), Premium(.2));
    call.asks.clear();
    const auto chain = MakeChain(future, call);
    te::Market market{chain};
    const auto cutoff = strategy.clock.LastTrade(date);
    market.filled = {.option = 1, .first_long_fill_ns = cutoff - 300 * second};
    market.time_ns = cutoff - 2 * second;
    call.bid_time_ns = market.time_ns;
    strategy.expiry = strategy.clock.Tenor(date, market.time_ns);
    CHECK(strategy.expiry > 0);
    const auto target = strategy.OnTick(market, market.filled);
    CHECK(target.option == 0 && strategy.exit_decision->deadline_ns == cutoff - 2 * second &&
          strategy.exit_decision->reason == "close_deadline");
    market.time_ns = cutoff;
    call.bid_time_ns = market.time_ns;
    strategy.expiry = strategy.clock.Tenor(date, market.time_ns);
    CHECK(strategy.OnTick(market, market.filled).option == 1 &&
          strategy.exit_decision->reason == "option_session_ended");
}

void TestEntryAndExitAroundLastTrade() {
    constexpr std::uint64_t ms = 1'000'000;
    constexpr auto second = te::kNanosecondsPerSecond;
    constexpr int date = 20260615;
    for (const auto step : {-1LL, 100'000'000LL}) {
        auto strategy = MakeStrategy();
        te::MarketTimeSettings times;
        times.timezone = "Europe/Berlin";
        times.option_expiry_minute = 960;
        times.option_last_trade_minute = 900;
        times.future_expiry_minute = 960;
        times.future_last_trade_minute = 901;
        strategy.clock.Configure(times);
        strategy.entry.entry_mode = te::EntryMode::ExpectedPnl;
        strategy.entry.exit_mode = te::ExitMode::HoldVsClose;
        strategy.entry.holding_seconds = 3600;
        strategy.fair_vol = .4;
        strategy.ioc_timing = te::IocTiming::ForFeed(step, 30 * ms);
        const auto cutoff = strategy.clock.LastTrade(date);
        const auto match_delay = strategy.ioc_timing.match_delay_ns;
        const auto deadline = strategy.ioc_timing.CloseDeadline(cutoff);
        CHECK(match_delay == (step < 0 ? 30 : 100) * ms);
        CHECK(deadline == cutoff - (step < 0 ? 60 : 200) * ms);
        CHECK(strategy.clock.CanTrade(date, true, deadline, match_delay));
        CHECK(!strategy.clock.CanTrade(date, true, cutoff - match_delay, match_delay));
        CHECK(strategy.clock.CanTrade(date, true, cutoff - 50 * ms, match_delay) == (step < 0));

        auto future = MakeBook(100, 100);
        const auto now = cutoff - 10 * second;
        const auto premium = te::PriceGreeks(te::OptionRight::Call,
            {100, 100, .2, strategy.clock.Tenor(date, now), 1}).price;
        auto call = MakeBook(premium, premium);
        call.component_id = "OPTION";
        const auto chain = MakeChain(future, call);
        const auto tick = [&](std::uint64_t time, te::Position filled) {
            future.bid_time_ns = future.ask_time_ns = call.bid_time_ns = call.ask_time_ns = time;
            strategy.expiry = strategy.clock.Tenor(date, time);
            return strategy.OnTick({chain, time}, filled);
        };
        CHECK(tick(now, {}).option == 1);
        CHECK(Near(strategy.entry_decisions.at(&call).holding_seconds,
                   (deadline - now - match_delay) / 1e9, 1e-12));
        CHECK(tick(deadline - match_delay, {}).option == 0);
        CHECK(tick(cutoff - 50 * ms, {}).option == 0);
        const te::Position held{.option = 1, .first_long_fill_ns = now + match_delay};
        CHECK(tick(deadline - 1, held).option == 1);
        const auto close = tick(deadline, held);
        CHECK(close.option == 0 && strategy.exit_decision->reason == "close_deadline");
        std::vector<te::TouchOrder> orders;
        te::OrdersForTarget(close, held, close.quote.option, close.quote.future, orders);
        CHECK(orders.size() == 1 && orders.front().side == transport::BusSide::Sell);
        CHECK(tick(cutoff - match_delay, held).option == 1 &&
              strategy.exit_decision->reason == "option_close_window_missed");
        for (const auto time : {cutoff, cutoff + 1}) {
            CHECK(tick(time, held).option == 1 && strategy.exit_decision->reason == "option_session_ended");
        }
    }

    constexpr std::int64_t step = 100 * ms;
    for (const auto& [future_date, future_minute] : {std::pair{date, 900}, {date, 901}, {20260616, 900}}) {
        auto strategy = MakeStrategy();
        te::MarketTimeSettings times;
        times.timezone = "Europe/Berlin";
        times.option_expiry_minute = 960;
        times.option_last_trade_minute = 900;
        times.future_expiry_minute = 960;
        times.future_last_trade_minute = future_minute;
        strategy.clock.Configure(times);
        strategy.entry.entry_mode = te::EntryMode::ExpectedPnl;
        strategy.entry.exit_mode = te::ExitMode::HoldVsClose;
        strategy.entry.holding_seconds = 3600;
        strategy.fair_vol = .4;
        strategy.ioc_timing = te::IocTiming::ForFeed(step, 30 * ms);
        const auto cutoff = strategy.clock.LastTrade(date);
        const bool shared_cutoff = future_date == date && future_minute == 900;
        const auto close_at = cutoff - (shared_cutoff ? 3 : 2) * step;
        const auto entry_at = cutoff - 4 * step;
        auto future = MakeBook(100, 100);
        const double premium = te::PriceGreeks(te::OptionRight::Call,
            {100, 100, .2, strategy.clock.Tenor(date, entry_at), 1}).price;
        auto call = MakeBook(premium, premium);
        future.component_id = future_date == date ? "FCEU_20260615" : "FCEU_20260616";
        call.component_id = "EUCO_20260615_C_100";
        const te::Leg legs[] = {
            {&future, kTick, te::LegKind::Future, future_date},
            {&call, kTick, te::LegKind::Call, date, 100},
        };
        const auto chain = te::BuildChain(legs, true);
        const auto tick = [&](std::uint64_t time, te::Position filled) {
            future.bid_time_ns = future.ask_time_ns = call.bid_time_ns = call.ask_time_ns = time;
            strategy.expiry = strategy.clock.Tenor(date, time);
            return strategy.OnTick({chain, time}, filled);
        };

        const auto first_fill = cutoff - 8'500 * ms;
        CHECK(tick(first_fill - step, {}).option == 1);
        CHECK(strategy.entry_decisions.contains(&call));
        if (strategy.entry_decisions.contains(&call)) {
            CHECK(strategy.entry_decisions.at(&call).horizon.holding_ns == close_at - first_fill);
        }
        CHECK(tick(entry_at, {}).option == (shared_cutoff ? 0 : 1));
        te::Position filled{.option = 1, .future = -1, .first_long_fill_ns = first_fill};
        CHECK(tick(close_at - step, filled).option == 1);
        CHECK(!strategy.clock.CanTrade(future_date, false, strategy.clock.LastTrade(future_date, false) - step, step));
        const auto execute = [&](std::uint64_t decision, bool option) {
            const auto target = tick(decision, filled);
            std::vector<te::TouchOrder> orders;
            te::OrdersForTarget(target, filled, target.quote.option, target.quote.future, orders);
            CHECK(orders.size() == 1);
            if (orders.size() != 1) return;
            const auto& order = orders.front();
            const auto leg = te::DescribeEncoded(order.component_id, kTick);
            CHECK(leg && leg->kind == (option ? te::LegKind::Call : te::LegKind::Future));
            if (!leg) return;
            const bool can_trade = strategy.clock.CanTrade(leg->expiry, option, decision, step);
            CHECK(can_trade);
            if (!can_trade) return;
            CHECK(decision + step < strategy.clock.LastTrade(leg->expiry, option));
            CHECK(order.side == (option ? transport::BusSide::Sell : transport::BusSide::Buy));
            te::LiveOrder live{.option = option, .sign = option ? -1 : 1, .leaves = order.qty};
            transport::BusTrade trade;
            trade.exec_type = transport::BusExecType::Fill;
            trade.qty = order.qty;
            CHECK(te::ApplyOwnTrade(trade, live, filled, decision + step) == te::TradeApplication::Applied);
        };
        execute(close_at, true);
        CHECK(filled.option == 0 && filled.future == -1);
        execute(close_at + step, false);
        CHECK(filled.option == 0 && filled.future == 0);
    }
}

void TestExpiredQuoteDoesNotReuseIv() {
    constexpr int date = 20260615;
    constexpr auto minute = 60 * te::kNanosecondsPerSecond;
    auto strategy = MakeStrategy();
    strategy.fair_vol = .40;
    te::MarketTimeSettings times;
    times.option_expiry_minute = 960;
    times.future_expiry_minute = 960;
    strategy.clock.Configure(times);
    const auto cutoff = strategy.clock.Expiry(date);
    const auto before = cutoff - minute;
    auto future = MakeBook(100, 100);
    future.bid_time_ns = future.ask_time_ns = before;
    const double tenor = strategy.clock.Tenor(date, before);
    const double premium = te::PriceGreeks(te::OptionRight::Call, {100, 100, .20, tenor, 1}).price;
    auto call = MakeBook(premium, premium);
    call.bid_time_ns = call.ask_time_ns = before;
    const auto chain = MakeChain(future, call);
    strategy.expiry = tenor;
    CHECK(strategy.OnTick({chain, before}, {}).option == 1);
    const auto greeks = strategy.GammaQuotes({chain, before});
    CHECK(greeks.size() == 1 && greeks[0].greeks.value && greeks[0].greeks.gamma() > 0);

    strategy.expiry = 0;
    const te::Position held{.option = 1};
    future.bid_time_ns = future.ask_time_ns = cutoff;
    CHECK(strategy.OnTick({chain, cutoff}, held).option == 1);
    CHECK(!strategy.quoted() && strategy.GammaQuotes({chain, cutoff}).empty());
}

void TestInitialHedgeAgainstOrder() {
    for (auto right : {te::OptionRight::Call, te::OptionRight::Put}) {
        const bool call = right == te::OptionRight::Call;
        // Six options at 20% IV give about +3.1 delta for the call and -3.1 for the put.
        const double strike = call ? 101.17 : 102.88;
        auto future = MakeBook(100, 100);
        future.component_id = "FUT";
        future.bids.front().qty = future.asks.front().qty = 3;
        const double premium = PremiumAt(right, strike, .20);
        auto option = MakeBook(premium, premium);
        option.component_id = "OPTION";
        option.asks.front().qty = 2;
        const te::Leg legs[] = {
            {&future, kTick, te::LegKind::Future, 20260615, 0},
            {&option, kTick, call ? te::LegKind::Call : te::LegKind::Put, 20260615, strike},
        };
        const auto chain = te::BuildChain(legs);
        te::Market market{chain, 100};
        future.bid_time_ns = future.ask_time_ns = option.bid_time_ns = option.ask_time_ns = market.time_ns;

        for (double band : {3., 3.25}) {
            for (auto method : kForecastMethods) {
                auto strategy = MakeStrategy();
                strategy.strike = strike;
                strategy.right = right;
                strategy.qty = strategy.position_limit = 2;
                strategy.fair_vol = .35;
                strategy.hedge_band = band;
                strategy.entry.entry_mode = te::EntryMode::ExpectedPnl;
                strategy.entry.holding_seconds = 30;
                strategy.entry.futures_fee_per_contract = 2;
                strategy.entry.hedge_cost = {true, method, 16, 60, 42};
                strategy.entry.option_multipliers[option.component_id] = 4;
                strategy.entry.option_fx_overrides[option.component_id] = 3;
                strategy.entry.future_multiplier = strategy.entry.future_fx_to_pnl = 2;
                (void)strategy.OnTick(market, {});
                const auto decision = strategy.entry_decisions.find(&option);
                CHECK(decision != strategy.entry_decisions.end() && decision->second.hedge);
                if (decision == strategy.entry_decisions.end() || !decision->second.hedge) continue;
                const double initial_cost = decision->second.hedge->initial;
                const int quantity = band == 3 ? 3 : 0;
                CHECK(initial_cost == quantity * strategy.entry.futures_fee_per_contract);

                for (auto entry : {te::EntryMode::ExpectedPnl, te::EntryMode::IvGap}) {
                    for (auto exit : {te::ExitMode::IvGap, te::ExitMode::HoldVsClose}) {
                        auto live = strategy;
                        live.entry.entry_mode = entry;
                        live.entry.exit_mode = exit;
                        const te::Position held{.option = live.qty};
                        const auto target = live.OnTick(market, held);
                        CHECK(target.future == (call ? -quantity : quantity));
                        CHECK(Near(live.hedge_residual, call ? 3.1 : -3.1, .001));

                        const te::Position filled{.option = live.qty, .future = call ? 1. : -1.};
                        const auto rebalance = live.OnTick(market, filled);
                        const te::HedgeContract contract{{100, strike, live.filter.level, 1, 1}, right,
                                                         6, live.hedge_greeks.delta(), live.hedge_greeks.gamma(),
                                                         {}, filled.future};
                        auto forecast = te::ForecastHedges(std::span(&contract, 1),
                            {100, .35, 30, kTick, 1, 2}, live, live.entry.hedge_cost);
                        CHECK(rebalance.future == (call ? -3 : 3));
                        CHECK(forecast.front() && forecast.front()->initial == 2 * std::abs(rebalance.future - filled.future));

                        live.hedge_band = 10;
                        const auto flatten = live.OnTick(market, {.future = rebalance.future});
                        CHECK(flatten.future == 0 && flatten.option == 0);
                    }
                }
            }
        }
    }
}

void TestForecastRebalanceAgainstOrder() {
    auto strategy = MakeStrategy();
    strategy.strike = 99.975;
    strategy.qty = strategy.position_limit = 6;
    strategy.fair_vol = .35;
    strategy.hedge_band = .55;
    constexpr auto right = te::OptionRight::Call;
    te::Black76 option{100, strategy.strike, .2, 120 / te::kSecondsPerYear, 1};
    strategy.expiry = option.expiry;
    const auto greeks = te::PriceGreeks(right, option);
    auto future = MakeBook(100, 100);
    future.component_id = "FUT";
    auto call = MakeBook(greeks.price, greeks.price);
    call.component_id = "CALL";
    const te::Leg legs[] = {{&future, kTick, te::LegKind::Future, 20260615, 0},
                            {&call, kTick, te::LegKind::Call, 20260615, strategy.strike}};
    const auto chain = te::BuildChain(legs);
    te::Market market{chain, 100};
    call.bid_time_ns = call.ask_time_ns = future.bid_time_ns = future.ask_time_ns = market.time_ns;
    const te::Position filled{.option = 6, .future = -4};
    CHECK(strategy.OnTick(market, filled).future == -4);

    const te::HedgeContract contract{option, right, strategy.entry.FuturesPerDelta(call.component_id, filled.option),
                                     greeks.delta, greeks.gamma, {}, filled.future};
    constexpr auto review_seconds = 60;
    market.time_ns += review_seconds * 1'000'000'000ULL;
    call.bid_time_ns = call.ask_time_ns = future.bid_time_ns = future.ask_time_ns = market.time_ns;
    option.expiry -= review_seconds / te::kSecondsPerYear;
    strategy.expiry = option.expiry;
    call.bids.front().price = call.asks.front().price = Grid(te::PriceGreeks(right, option).price);
    const auto review = strategy.OnTick(market, filled);
    CHECK(review.future == -5);
    std::vector<te::TouchOrder> orders;
    te::OrdersForTarget(review, filled, &call, &future, orders);
    CHECK(orders.size() == 1 && orders.front().side == transport::BusSide::Sell && orders.front().qty == 1);

    const auto unwind = strategy.OnTick(market, {.future = review.future});
    CHECK(unwind.future == 0);
    for (const auto method : kForecastMethods) {
        const auto out = te::ForecastHedges(std::span(&contract, 1), {100, 0, 90, kTick, 1, 2}, strategy,
                                            {true, method, 16, review_seconds, 42}).front();
        CHECK(out && out->initial == 0 && out->count == 1 && out->volume == 1 && out->closing == 10);
    }
}

void TestHedgePointValues() {
    for (auto right : {te::OptionRight::Call, te::OptionRight::Put}) {
        const int sign = static_cast<int>(right);
        constexpr double vol = .2;
        const double strike = 100 * std::exp(.5 * vol * vol - sign * .2533471031 * vol);
        const auto greeks = te::PriceDeltaGamma(right, {100, strike, vol, 1, 1});
        auto future = MakeBook(100, 100);
        future.component_id = "FUT";
        const double premium = PremiumAt(right, strike, vol);
        auto option = MakeBook(premium, premium);
        option.component_id = "SELECTED";
        option.asks.front().qty = 10;
        const te::Leg legs[] = {
            {&future, kTick, te::LegKind::Future, 20260615, 0},
            {&option, kTick, sign > 0 ? te::LegKind::Call : te::LegKind::Put, 20260615, strike},
        };
        const auto chain = te::BuildChain(legs);
        te::Market market{chain, 100};
        option.bid_time_ns = option.ask_time_ns = future.bid_time_ns = future.ask_time_ns = market.time_ns;

        for (auto mode : {te::EntryMode::IvGap, te::EntryMode::ExpectedPnl}) {
            for (int ratio : {1, 2}) {
                auto strategy = MakeStrategy();
                strategy.strike = 0;
                strategy.qty = strategy.position_limit = 10;
                strategy.fair_vol = .35;
                strategy.hedge_band = .55;
                strategy.entry.entry_mode = mode;
                strategy.entry.holding_seconds = 30;
                strategy.entry.option_multiplier = 2;
                strategy.entry.option_fx_to_pnl = 1;
                strategy.entry.future_multiplier = 2;
                strategy.entry.future_fx_to_pnl = 2;
                strategy.entry.option_multipliers["SELECTED"] = 4;
                strategy.entry.option_fx_overrides["SELECTED"] = ratio;
                strategy.entry.futures_fee_per_contract = .00001;
                CHECK(strategy.OnTick(market, {}).option == 10);

                te::Position filled{.option = 10};
                const auto target = strategy.OnTick(market, filled);
                std::vector<te::TouchOrder> orders;
                te::OrdersForTarget(target, filled, target.quote.option, target.quote.future, orders);
                const int qty = 6 * ratio;
                const double before = strategy.hedge_residual;
                CHECK(Near(before, sign * qty, .0001));
                CHECK(orders.size() == 1 && orders.front().component_id == "FUT");
                if (orders.size() != 1) continue;
                CHECK(orders.front().qty == static_cast<std::uint64_t>(qty) &&
                      orders.front().side == (sign > 0 ? transport::BusSide::Sell : transport::BusSide::Buy));

                te::Position partial;
                std::unordered_map<std::uint64_t, te::LiveOrder> live{
                    {1, {.option = true, .sign = 1, .leaves = 10}},
                };
                market.option_order_pending = true;
                std::vector<te::TouchOrder> partial_orders;
                const auto collect = [&] {
                    partial_orders.clear();
                    market.accounted_position = te::SeenPosition(partial, live);
                    const auto want = strategy.OnTick(market, partial);
                    te::OrdersForTarget(want, *market.accounted_position, want.quote.option, want.quote.future,
                                        partial_orders);
                };

                collect();
                CHECK(partial_orders.empty() && strategy.hedge_residual == 0);

                transport::BusTrade first_fill{};
                first_fill.exec_type = transport::BusExecType::Fill;
                first_fill.qty = 5;
                first_fill.leaves = 5;
                te::ApplyOwnTrade(first_fill, live.at(1), partial, market.time_ns);
                const auto hedge_qty = static_cast<std::uint64_t>(qty / 2);
                collect();
                CHECK(partial_orders.size() == 1 && partial_orders.front().component_id == "FUT" &&
                      partial_orders.front().side == orders.front().side && partial_orders.front().qty == hedge_qty);
                CHECK(Near(strategy.hedge_residual, sign * qty / 2., .0001));

                auto dynamic = strategy;
                dynamic.hedge_band = 0;
                dynamic.hedge_cost_ticks = 1;
                dynamic.hedge_multiple = 1.6 / (10 * greeks.gamma * kTick);
                dynamic.hedge_max_residual_pct = 40;
                (void)dynamic.OnTick(market, partial);
                CHECK(Near(dynamic.live_hedge_band, .8 * ratio, .0001));

                live[2] = {.option = false, .sign = -sign, .leaves = hedge_qty};
                transport::BusTrade hedge_fill{};
                hedge_fill.exec_type = transport::BusExecType::Fill;
                hedge_fill.qty = 2;
                hedge_fill.leaves = hedge_qty - 2;
                te::ApplyOwnTrade(hedge_fill, live.at(2), partial, market.time_ns);
                market.future_order_pending = true;
                collect();
                CHECK(partial_orders.empty() && Near(strategy.hedge_residual, sign * (qty / 2. - 2), .0001));

                transport::BusTrade hedge_rest{};
                hedge_rest.exec_type = transport::BusExecType::Fill;
                hedge_rest.qty = hedge_qty - 2;
                te::ApplyOwnTrade(hedge_rest, live.at(2), partial, market.time_ns);
                live.erase(2);
                market.future_order_pending = false;

                // A second Fill needs the incremental hedge. Cancelling the same
                // leaves instead leaves the first hedge sufficient.
                auto second_fill = first_fill;
                second_fill.leaves = 0;
                const auto first_position = partial;
                const auto opening_order = live.at(1);
                te::ApplyOwnTrade(second_fill, live.at(1), partial, market.time_ns);
                market.option_order_pending = false;
                collect();
                CHECK(partial_orders.size() == 1 && partial_orders.front().component_id == "FUT" &&
                      partial_orders.front().side == orders.front().side && partial_orders.front().qty == hedge_qty);

                partial = first_position;
                live.at(1) = opening_order;
                transport::BusTrade cancel{};
                cancel.exec_type = transport::BusExecType::Cancel;
                te::ApplyOwnTrade(cancel, live.at(1), partial, market.time_ns);
                collect();
                CHECK(std::ranges::none_of(partial_orders, [](const te::TouchOrder& order) {
                    return order.component_id == "FUT";
                }));
                CHECK(Near(strategy.hedge_residual, 0, .0001));
                market.accounted_position.reset();

                // Forecast the same entry independently of the already-filled strategy tick.
                if (mode == te::EntryMode::ExpectedPnl) {
                    (void)strategy.OnTick(market, {});
                    const auto decision = strategy.entry_decisions.find(&option);
                    CHECK(decision != strategy.entry_decisions.end() && decision->second.hedge &&
                          Near(decision->second.hedge->initial, qty * strategy.entry.futures_fee_per_contract, 1e-12));
                }

                te::LiveOrder order{.option = false, .sign = -sign, .leaves = orders.front().qty};
                transport::BusTrade fill{};
                fill.exec_type = transport::BusExecType::Fill;
                fill.qty = orders.front().qty;
                te::ApplyOwnTrade(fill, order, filled, market.time_ns);
                const auto hedged = strategy.OnTick(market, filled);
                CHECK(filled.future == -sign * qty && hedged.future == filled.future);
                CHECK(Near(strategy.hedge_residual, 0, .0001));
                std::cout << "point values " << sign << ' ' << (mode == te::EntryMode::ExpectedPnl)
                          << ' ' << ratio << " order=" << -sign * qty << " residual=" << strategy.hedge_residual
                          << '\n';

                strategy.hedge_band = 0;
                strategy.hedge_cost_ticks = 1;
                strategy.hedge_multiple = 1.6 / (10 * greeks.gamma * kTick);
                strategy.hedge_max_residual_pct = 40;
                (void)strategy.OnTick(market, filled);
                CHECK(Near(strategy.live_hedge_band, 1.6 * ratio, .0001));
            }
        }
    }
}

void TestExpectedPnlEntry() {
    auto strategy = MakeStrategy();
    strategy.strike = 0;
    strategy.entry.entry_mode = te::EntryMode::ExpectedPnl;
    strategy.entry.holding_seconds = .1 * te::kSecondsPerYear;
    strategy.entry.hedge_cost.time_step_seconds = 18000;
    strategy.qty = 5;
    strategy.position_limit = 2;
    strategy.edge_in = .08;
    strategy.fair_vol = .30;
    auto future = MakeBook(100, 100);
    auto a = MakeBook(Premium(.18), Premium(.18));
    const double premium = PremiumAt(te::OptionRight::Put, 115, .25);
    auto b = MakeBook(premium - .002, premium + .002);
    a.component_id = "call100";
    b.component_id = "put115";
    strategy.entry.option_multipliers[b.component_id] = 5;
    strategy.entry.option_fx_overrides[b.component_id] = 2;
    const te::Leg legs[] = {{&future, kTick, te::LegKind::Future, 20260615, 0},
                            {&a, kTick, te::LegKind::Call, 20260615, 100},
                            {&b, kTick, te::LegKind::Put, 20260615, 115}};
    future.component_id = "future";
    auto market_chain = te::BuildChain(legs, true);
    te::Market market{market_chain, 100};
    for (auto* book : {&a, &b, &future}) {
        book->bid_time_ns = book->ask_time_ns = market.time_ns;
        book->asks.front().qty = 2;
    }
    strategy.svi_max_quote_age_ns = 10;
    const auto initial = strategy;
    const auto enter = [&] {
        const auto target = strategy.OnTick(market, {});
        const auto quote = te::FindQuote(market.chain, 20260615, strategy.strike, strategy.right == te::OptionRight::Call);
        std::vector<te::TouchOrder> orders;
        te::OrdersForTarget(target, {}, quote.option, quote.future, orders);
        return orders;
    };
    auto buys = enter();
    CHECK(buys.size() == 1 && buys[0].side == transport::BusSide::Buy && buys[0].component_id == "put115" &&
          buys[0].qty == 2 && buys[0].price.whole == b.asks[0].price.whole && buys[0].price.frac == b.asks[0].price.frac);
    const auto first = strategy.entry_decisions;
    CHECK(first.contains(&a) && first.contains(&b));
    if (!first.contains(&a) || !first.contains(&b)) return;
    CHECK(first.at(&b).result == "selected" && first.at(&a).pnl.net() > 0);
    CHECK(first.at(&b).pnl.net() > first.at(&a).pnl.net());
    CHECK(std::abs(strategy.filter.level - strategy.fair_vol) < strategy.edge_in);
    CHECK(strategy.strike == 115 && strategy.right == te::OptionRight::Put);
    const auto held = strategy;
    for (auto method : kForecastMethods) {
        strategy = initial;
        strategy.entry.hedge_cost = {false, method, 100, 18000, 42};
        strategy.entry.futures_fee_per_contract = .12;
        CHECK(enter().size() == 1 && strategy.strike == 115);
        strategy.entry.hedge_cost.enabled = true;
        CHECK(enter().size() == 1 && strategy.strike == 100);
        for (const auto& [book, d] : strategy.entry_decisions) {
            CHECK(d.hedge && Near(d.expected_net_pnl, d.pnl.net() - d.hedge->total(), 1e-12));
        }

        strategy.hedge_band = 1.5;
        CHECK(enter().size() == 1 && strategy.strike == 100);
        const auto& inside = strategy.entry_decisions.at(&a);
        CHECK(inside.result == "selected" && inside.hedge);
        if (inside.hedge) {
            CHECK(inside.hedge->initial == 0);
            CHECK(inside.hedge->rebalance > 0 && inside.hedge->closing > 0);
            CHECK(Near(inside.expected_net_pnl, inside.pnl.net() - inside.hedge->rebalance - inside.hedge->closing,
                       1e-12));
        }
    }
    strategy = initial;
    strategy.entry.option_exit_commissions["call100"] = 2;
    buys = enter();
    CHECK(buys.size() == 1 && buys[0].component_id == "put115" && strategy.entry_decisions.at(&a).pnl.net() < 0);
    for (auto method : kForecastMethods) {
        auto full = initial;
        full.entry.option_exit_commissions["call100"] = 2;
        full.entry.hedge_cost = {true, method, 100, 18000, 42};
        auto brief = full;
        const auto with_logs = full.OnTick(market, {});
        auto brief_market = market;
        brief_market.full_diagnostics = false;
        const auto without_logs = brief.OnTick(brief_market, {});
        CHECK(with_logs.option == 2 && with_logs.quote.option == &b);
        CHECK(without_logs.option == with_logs.option && without_logs.quote.option == with_logs.quote.option);
        CHECK(full.entry_decisions.contains(&a) && full.entry_decisions.at(&a).hedge);
        CHECK(!brief.entry_decisions.contains(&a));
    }
    strategy = initial;
    strategy.entry.option_exit_commissions["put115"] = 3;
    buys = enter();
    CHECK(buys.size() == 1 && buys[0].component_id == "call100");
    CHECK(Near(first.at(&b).pnl.net() - strategy.entry_decisions.at(&b).pnl.net(), 6, 1e-10));
    strategy = initial;
    strategy.entry.option_exit_commissions["call100"] = first.at(&a).pnl.gross() / strategy.EntryQuantity();
    strategy.entry.option_exit_commissions["put115"] = 5;
    CHECK(enter().empty() && strategy.entry_decisions.at(&a).pnl.net() == 0);
    strategy.entry.option_exit_commissions["call100"] = 5;
    CHECK(enter().empty());

    strategy = initial;
    b.asks.front().qty = 1;
    CHECK(enter().size() == 1 && strategy.strike == 100);
    b.asks.front().qty = 2;
    strategy = initial;
    b.bid_time_ns = 89;
    CHECK(enter().size() == 1 && strategy.strike == 100);
    b.bid_time_ns = 100;
    future.ask_time_ns = 89;
    CHECK(enter().empty());
    future.ask_time_ns = 100;
    strategy = initial;
    strategy.expiry = .09;
    CHECK(enter().empty());
    strategy = initial;
    strategy.fair_vol = 0;
    CHECK(enter().empty());
    strategy = initial;
    strategy.use_svi = true;  // two strikes cannot fit the SVI slice
    CHECK(enter().empty() && strategy.restricted_ticks == 1);
    strategy = initial;
    a.asks.clear();
    b.bids.clear();
    CHECK(enter().empty());
    a = MakeBook(Premium(.18), Premium(.18));
    b = MakeBook(premium, premium);
    a.component_id = "call100";
    b.component_id = "put115";
    for (auto* book : {&a, &b}) book->ask_time_ns = book->bid_time_ns = 100;

    strategy = held;
    market.option_order_pending = true;
    te::Position filled{.option = 1};
    const auto waiting = strategy.OnTick(market, filled);
    CHECK(waiting.option == 1 && waiting.future == std::round(-10 * strategy.hedge_greeks.delta()) &&
          waiting.future > 0 && strategy.strike == 115 && strategy.entry_decisions.empty());
    CHECK(strategy.OnTick(market, {}).option == 0 && strategy.entry_decisions.empty());
    market.option_order_pending = false;
    strategy.fair_vol = .10;
    CHECK(strategy.OnTick(market, filled).option == 0 && strategy.strike == 115);
    strategy.use_svi = true;
    for (bool allow : {false, true}) {
        strategy.allow_reduce_on_invalid_smile = allow;
        const auto target = strategy.OnTick(market, filled);
        CHECK(target.option == (allow ? 0 : 1) && target.future > 0);
    }

    // Same strike, matched call and put premiums at F=K and zero interest.
    strategy = initial;
    a = b = MakeBook(Premium(.20), Premium(.20));
    a.component_id = "call100";
    b.component_id = "put100";
    for (auto* book : {&a, &b}) {
        book->bid_time_ns = book->ask_time_ns = 100;
        book->asks.front().qty = 2;
    }
    auto tied = legs[2];
    tied.strike = 100;
    const te::Leg tie_legs[] = {legs[0], tied, legs[1]};
    market_chain = te::BuildChain(tie_legs, true);
    CHECK(enter().size() == 1 && strategy.right == te::OptionRight::Call);
}

void TestFlatScanPicksRicherStrike() {
    te::VolMisprice strategy = MakeStrategy();
    const std::uint64_t now = WarmRv(strategy);
    const te::Book future = MakeBook(100, 100);
    const te::Book calm =
        MakeBook(PremiumAt(te::OptionRight::Call, 100, 0.199), PremiumAt(te::OptionRight::Call, 100, 0.201));
    const te::Book rich =
        MakeBook(PremiumAt(te::OptionRight::Call, 110, 0.249), PremiumAt(te::OptionRight::Call, 110, 0.251));
    const te::Leg legs[] = {
        {&future, kTick, te::LegKind::Future, 20260615, 0},
        {&calm, kTick, te::LegKind::Call, 20260615, 100},
        {&rich, kTick, te::LegKind::Call, 20260615, 110},
    };
    auto market_chain = te::BuildChain(legs);
    te::Market market{market_chain};
    market.time_ns = now;
    const te::Target target = strategy.OnTick(market, {});
    CHECK(strategy.quoted());
    CHECK(Near(strategy.strike, 110, 1e-9));
    CHECK(strategy.right == te::OptionRight::Call);
    CHECK(target.option == -1);
    CHECK(strategy.filter.level - strategy.fair_vol >= strategy.edge_in);
}

void TestOpenPositionDoesNotSwitchStrike() {
    te::VolMisprice strategy = MakeStrategy();
    const std::uint64_t now = WarmRv(strategy);
    strategy.filter.level = 0.206;
    const te::Book future = MakeBook(100, 100);
    const te::Book held =
        MakeBook(PremiumAt(te::OptionRight::Call, 100, 0.205), PremiumAt(te::OptionRight::Call, 100, 0.207));
    const te::Book rich =
        MakeBook(PremiumAt(te::OptionRight::Call, 110, 0.249), PremiumAt(te::OptionRight::Call, 110, 0.251));
    const te::Leg legs[] = {
        {&future, kTick, te::LegKind::Future, 20260615, 0},
        {&held, kTick, te::LegKind::Call, 20260615, 100},
        {&rich, kTick, te::LegKind::Call, 20260615, 110},
    };
    auto market_chain = te::BuildChain(legs);
    te::Market market{market_chain};
    market.time_ns = now;
    const te::Position position{.option = 1, .future = 0};
    const te::Target target = strategy.OnTick(market, position);
    CHECK(Near(strategy.strike, 100, 1e-9));
    CHECK(target.option == 1);
}

void TestSmileRestrictsNewExposure(bool allow_reduce) {
    auto strategy = MakeStrategy();
    strategy.allow_reduce_on_invalid_smile = allow_reduce;
    strategy.qty = strategy.position_limit = 2;
    const auto now = WarmRv(strategy);
    const auto future = MakeBook(100, 100);
    auto left = MakeBook(15, 15);
    auto middle = MakeBook(12, 12);
    const auto right = MakeBook(5, 5);
    const te::Leg legs[] = {{&future, kTick, te::LegKind::Future, 20260615, 0},
                            {&left, kTick, te::LegKind::Call, 20260615, 90},
                            {&middle, kTick, te::LegKind::Call, 20260615, 100},
                            {&right, kTick, te::LegKind::Call, 20260615, 110}};
    auto market_chain = te::BuildChain(legs);
    te::Market market{market_chain};
    market.time_ns = now;
    CHECK(strategy.OnTick(market, {}).option == 0);
    CHECK(strategy.strike == 100 && strategy.restricted_ticks == 1 && strategy.blocked_option_targets == 1);
    CHECK(strategy.validation_totals.nodes.butterfly.count == 1);
    const auto close = strategy.OnTick(market, {.option = 1});
    CHECK(close.option == (allow_reduce ? 0 : 1) && close.future < -0.5);
    CHECK(strategy.OnTick(market, {.option = -1}).option == -1);  // no short increase
    // Normal exit and hedge with a bad wing and no reversal signal.
    left = MakeBook(10.1, 10.1);
    middle = MakeBook(Premium(0.20), Premium(0.20));
    market.time_ns += te::kNanosecondsPerSecond;
    const auto exit = strategy.OnTick(market, {.option = -1});
    CHECK(exit.option == (allow_reduce ? 0 : -1) && exit.future > 0.5 && strategy.restricted_ticks == 4);
    CHECK(strategy.blocked_option_targets == (allow_reduce ? 2u : 4u));

    // Only the interpolated curve fails for nearly collinear nodes.
    left = MakeBook(15, 15);
    middle = MakeBook(9.999, 9.999);
    market.time_ns += te::kNanosecondsPerSecond;
    const auto violations = strategy.validation_totals.nodes.butterfly.count;
    CHECK(strategy.OnTick(market, {}).option == 0);
    CHECK(strategy.validation_totals.nodes.butterfly.count == violations);
    CHECK(strategy.validation_totals.spline.butterfly.count > 0);
    strategy.qty = 1;
    CHECK(strategy.OnTick(market, {.option = -2}).option == (allow_reduce ? -1 : -2));
    strategy.qty = 2;
    // A fresh valid slice permits new risk immediately.
    auto single_chain = MakeChain(future, middle);
    te::Market single{single_chain, market.time_ns};
    CHECK(strategy.OnTick(single, {}).option == -2);
    CHECK(strategy.OnTick(single, {.option = 1}).option == 0);
    strategy.Reset();
    CHECK(strategy.restricted_ticks == 0 && strategy.validation_totals.spline.butterfly.count == 0);
}

void TestPutSmileRestrictsEntries() {
    auto strategy = MakeStrategy();
    const auto now = WarmRv(strategy);
    const auto future = MakeBook(100, 100);
    const auto call = [](double strike) {
        const double price = PremiumAt(te::OptionRight::Call, strike, 0.2);
        return MakeBook(price, price);
    };
    const auto left = call(90), middle = call(100), right = call(110);
    const auto put = MakeBook(18, 18);
    const te::Leg legs[] = {{&future, kTick, te::LegKind::Future, 20260615, 0},
                            {&left, kTick, te::LegKind::Call, 20260615, 90},
                            {&middle, kTick, te::LegKind::Call, 20260615, 100},
                            {&put, kTick, te::LegKind::Put, 20260615, 100},
                            {&right, kTick, te::LegKind::Call, 20260615, 110}};
    auto market_chain = te::BuildChain(legs);
    te::Market market{market_chain};
    market.time_ns = now;
    CHECK(strategy.OnTick(market, {}).option == 0);
    CHECK(strategy.right == te::OptionRight::Put);
    CHECK(strategy.blocked_option_targets == 1 && strategy.validation_totals.nodes.butterfly.count > 0);
    strategy.fair_vol = 0.8;
    CHECK(strategy.OnTick(market, {.option = -1}).option == 0);
}

void TestGammaDuringWarmup() {
    auto strategy = MakeStrategy();
    const auto now = static_cast<std::uint64_t>(te::CalendarDays(20260309)) * 86400'000'000'000ULL;
    auto future = MakeBook(100, 100), call = MakeBook(2, 4), put = MakeBook(1, 3);
    for (auto* book : {&future, &call, &put}) {
        book->bid_time_ns = book->ask_time_ns = now;
    }
    const te::Leg legs[] = {{&future, kTick, te::LegKind::Future, 20260615, 0},
                            {&call, kTick, te::LegKind::Call, 20260612, 100},
                            {&put, kTick, te::LegKind::Put, 20260612, 100}};
    auto market_chain = te::BuildChain(legs);
    te::Market market{market_chain, now};
    CHECK(market.chain.expiries.front().expiry == 20260615);
    CHECK(strategy.OnTick(market, {}).option == 0);
    const double trading_iv = strategy.filter.level;
    const auto quotes = strategy.GammaQuotes(market);
    CHECK(quotes.size() == 2 && strategy.filter.level == trading_iv);
    for (const auto& q : quotes) {
        CHECK(q.expiry == 20260612 && q.greeks.mode == "market");
        CHECK(q.ask == (q.right == te::OptionRight::Call ? 4. : 3.));
        const double mid = q.right == te::OptionRight::Call ? 3. : 2.;
        CHECK(q.greeks.value && Near(q.greeks.value->price, mid, 1e-8));
    }
    put.ask_time_ns.reset();
    CHECK(strategy.GammaQuotes(market).size() == 1);
}
void TestEntryWithOnlySmileIv() {
    constexpr int date = 20260612;
    const auto now = static_cast<std::uint64_t>(te::CalendarDays(20260309)) * 86400'000'000'000ULL;
    const double expiry = (te::CalendarDays(date) - te::CalendarDays(20260309)) / 365.;
    auto future = MakeBook(100, 100);
    future.bid_time_ns = future.ask_time_ns = now;
    auto put = MakeBook(9.9999, 10.0001);  // K-F = 10; bid has no implied volatility.
    put.component_id = "P110";
    put.asks.front().qty = 2;
    put.bid_time_ns = put.ask_time_ns = now;
    std::vector<te::Leg> legs{{&future, kTick, te::LegKind::Future, date, 0},
                              {&put, kTick, te::LegKind::Put, date, 110}};
    std::array<te::Book, 9> calls;
    const te::RawSvi shape{.007, .015, -.3, .02, .14};
    for (int j = 0; j < 9; ++j) {
        const double k = -.16 + .04 * j, strike = 100 * std::exp(k);
        const double price = te::PriceGreeks(te::OptionRight::Call,
            {100, strike, shape.impliedVolatility(k, expiry), expiry, 1}).price;
        calls[j] = MakeBook(price, price);  // contributes to SVI, only one lot offered
        calls[j].ask_time_ns = calls[j].bid_time_ns = now;
        legs.push_back({&calls[j], kTick, te::LegKind::Call, date, strike});
    }
    auto market_chain = te::BuildChain(legs, true);
    const te::Market market{market_chain, now};
    for (const std::string mode : {"market", "svi", "effective"}) {
        auto strategy = MakeStrategy();
        te::SmileSettings settings;
        settings.approximation = "svi";
        settings.greeks_mode = mode;
        if (mode == "effective") settings.dynamics.mode = "train";
        strategy.InitializeSmile(settings);
        strategy.expiry_date = date;
        strategy.expiry = expiry;
        strategy.entry.entry_mode = te::EntryMode::ExpectedPnl;
        strategy.entry.holding_seconds = 86400;
        strategy.fair_vol = .4;
        strategy.qty = strategy.position_limit = 2;
        const auto open = strategy.OnTick(market, {});
        CHECK(strategy.svi_expiries.at(date).smile.diagnostics.valid());
        if (mode == "market") {
            CHECK(open.option == 0 && !strategy.entry_decisions.contains(&put));
            continue;
        }
        const auto quote = te::FindQuote(market.chain, date, strategy.strike, strategy.right == te::OptionRight::Call);
        std::vector<te::TouchOrder> orders;
        te::OrdersForTarget(open, {}, quote.option, quote.future, orders);
        CHECK(open.option == 2 && open.future == 0 && strategy.strike == 110 && strategy.right == te::OptionRight::Put);
        CHECK(orders.size() == 1 && orders.front().component_id == "P110" &&
              orders.front().side == transport::BusSide::Buy && orders.front().qty == 2 &&
              Near(te::PriceToDouble(orders.front().price, kTick).value_or(0), 10.0001, 1e-12));
        if (mode == "svi") {
            auto simulated = strategy;
            simulated.entry.option_multiplier = 200;
            simulated.entry.future_multiplier = 2;
            simulated.entry.future_fx_to_pnl = 2;
            simulated.entry.futures_fee_per_contract = .01;
            simulated.entry.hedge_cost = {true, te::HedgeCostMethod::MonteCarlo, 64, 900, 77};
            (void)simulated.OnTick(market, {});
            auto svi = simulated.entry_decisions.at(&put);
            CHECK(svi.hedge && svi.hedge->volume > 0);
            const auto svi_live = simulated.OnTick(market, {.option = 2});
            CHECK(svi.hedge && Near(svi.hedge->initial, .01 * std::abs(svi_live.future), 1e-12));

            char checkpoint[] = "/tmp/te-forecast-dynamics-XXXXXX";
            const int fd = mkstemp(checkpoint);
            CHECK(fd >= 0);
            if (fd < 0) return;
            close(fd);
            settings.dynamics.model_path = checkpoint;
            settings.greeks_mode = "effective";
            settings.dynamics.mode = "frozen";
            te::DynamicsSlice trained;
            trained.state.coefficients << .7, -.3;
            trained.state.trained = true;
            trained.state.observations = 900;
            te::SaveDynamics(settings.dynamics, {{date, trained}});
            simulated.InitializeSmile(settings);
            std::filesystem::remove(checkpoint);
            (void)simulated.OnTick(market, {});
            const auto eff = simulated.entry_decisions.at(&put);
            CHECK(eff.hedge && svi.hedge && eff.hedge->volume != svi.hedge->volume);
            CHECK(Near(svi.pnl.gamma_pnl, eff.pnl.gamma_pnl, 1e-8));
            CHECK(simulated.dynamics.slices().at(date).state.observations == 900);
            const auto& fit = simulated.svi_expiries.at(date).smile;
            const auto greeks = simulated.dynamics.Greeks(date, te::OptionRight::Put,
                {100, 110, NAN, expiry, 1}, &fit);
            CHECK(greeks.mode == "effective");
            CHECK(eff.hedge && Near(eff.hedge->initial, .01 * std::abs(std::round(100 * greeks.delta())), 1e-12));
            const auto eff_live = simulated.OnTick(market, {.option = 2});
            CHECK(eff.hedge && Near(eff.hedge->initial, .01 * std::abs(eff_live.future), 1e-12));
            // The option contribution uses Black-76 gamma and theta at the
            // selected IV. Only the futures forecast and live hedge use smile dynamics.
            CHECK(greeks.value && std::abs(greeks.value->gamma - greeks.gamma()) > 1e-5);
            if (!greeks.value) return;
            for (bool forecast_cost : {false, true}) {
                auto portfolio = simulated;
                portfolio.entry.entry_allocation = te::EntryAllocation::Portfolio;
                portfolio.entry.hedge_cost.enabled = forecast_cost;
                portfolio.entry.hedge_cost.time_step_seconds = 100000;
                (void)portfolio.OnTick(market, {});
                const auto row = std::ranges::find_if(portfolio.portfolio_decisions,
                    [&](const auto& candidate) { return candidate.buy == &put && candidate.buy_qty == 2; });
                CHECK(row != portfolio.portfolio_decisions.end());
                if (row == portfolio.portfolio_decisions.end()) continue;
                const double risk = portfolio.clock.TradingSeconds(now, row->holding_seconds) /
                                    portfolio.clock.AnnualTradingSeconds();
                const double expected = 400 * (.5 * greeks.value->gamma * 100 * 100 * .4 * .4 * risk +
                    greeks.value->theta * row->holding_seconds / te::kSecondsPerYear - .0001);
                if (!Near(row->option_pnl, expected, 1e-8)) {
                    std::cerr << "portfolio option PnL=" << row->option_pnl << " standard=" << expected
                              << " hedge_forecast=" << forecast_cost << '\n';
                }
                CHECK(Near(row->option_pnl, expected, 1e-8));
                const double forecast_hedge = row->hedge_after;
                const auto live = portfolio.OnTick(market, {.option = 2, .option_legs = {{"P110", 2}}});
                const double wanted = -std::round(100 * greeks.delta());
                CHECK(live.future == wanted);
                CHECK(wanted != -std::round(100 * greeks.value->delta));
                CHECK(Near(forecast_hedge, forecast_cost ? .02 * std::abs(wanted) : 0., 1e-12));
            }
            simulated.entry.hedge_cost.method = te::HedgeCostMethod::Analytical;
            (void)simulated.OnTick(market, {});
            const auto& analytical = simulated.entry_decisions.at(&put).hedge;
            CHECK(analytical && eff.hedge && analytical->initial == eff.hedge->initial);
            CHECK(analytical && analytical->count > 0);
        }
        const auto decision = strategy.entry_decisions.find(&put);
        CHECK(decision != strategy.entry_decisions.end() && decision->second.result == "selected" &&
              Near(decision->second.pnl.net(), .09086, .00002));
        const te::Position position{.option = 2, .future = 5};
        const auto held = strategy.OnTick(market, position);
        CHECK(held.option == 2 && held.future == 2);
        // Once this side has a measurable IV, the normal option exit signal resumes.
        auto recovered = strategy;
        const auto original = put;
        const double premium = te::PriceGreeks(te::OptionRight::Put, {100, 110, .4, expiry, 1}).price;
        put.bids.front().price = put.asks.front().price = Grid(premium);
        CHECK(recovered.OnTick(market, position).option == 0);
        put = original;
        strategy.svi_options.max_iterations = 0;
        const auto no_iv = strategy.OnTick(market, position);
        CHECK(!strategy.svi_expiries.at(date).smile.diagnostics.valid());
        CHECK(no_iv.option == 2 && no_iv.future == 5);
        CHECK(strategy.OnTick(market, {}).option == 0);
    }
}

void TestSviStream() {
    auto strategy = MakeStrategy();
    strategy.use_svi = true;
    strategy.svi_max_quote_age_ns = 100;
    strategy.expiry_date = 20260612;
    strategy.fair_vol = 0.16;
    te::Chain market_chain;
    te::Market market{market_chain};
    market.time_ns = static_cast<std::uint64_t>(te::CalendarDays(20260309)) * 86400'000'000'000ULL;
    auto stamp = [&](te::Book& b) { b.bid_time_ns = b.ask_time_ns = market.time_ns; };
    auto future = MakeBook(100, 100);
    stamp(future);
    std::array<te::Book, 18> calls;
    std::vector<te::Leg> legs = {{&future, kTick, te::LegKind::Future, 20260615, 0}};
    for (int maturity = 0; maturity < 2; ++maturity) {
        const int date = maturity == 0 ? 20260612 : 20260615;
        const double t = (te::CalendarDays(date) - te::CalendarDays(20260309)) / 365.0;
        if (maturity == 0) {
            strategy.expiry = t;
        }
        te::RawSvi shape{0.007 + 0.01 * maturity, 0.015, -0.3, 0.02, 0.14};
        for (int j = 0; j < 9; ++j) {
            const double k = -0.16 + 0.04 * j, strike = 100 * std::exp(k);
            const double px =
                te::PriceGreeks(te::OptionRight::Call, {100, strike, shape.impliedVolatility(k, t), t, 1}).price;
            auto& book = calls[maturity * 9 + j];
            book = MakeBook(px, px);
            stamp(book);
            legs.push_back({&book, kTick, te::LegKind::Call, date, strike});
        }
    }
    // SVI uses the call at ATM. Give the held put a distinct, observable Kalman IV.
    const double put_price = te::PriceGreeks(te::OptionRight::Put, {100, 100, 0.19, strategy.expiry, 1}).price;
    auto atm_put = MakeBook(put_price, put_price);
    stamp(atm_put);
    legs.push_back({&atm_put, kTick, te::LegKind::Put, 20260612, 100});
    market_chain = te::BuildChain(legs, true);
    CHECK(market.chain.expiries.size() == 2);
    CHECK(strategy.OnTick(market, {}).option == -1);
    const auto& first = strategy.svi_expiries.at(20260612).smile;
    const auto& second = strategy.svi_expiries.at(20260615).smile;
    CHECK(first.iv(0) && second.iv(0) && *second.iv(0) - *first.iv(0) > 0.05);
    ++market.time_ns;
    (void)strategy.OnTick(market, {});
    CHECK(first.diagnostics.warm_start && second.diagnostics.warm_start);

    strategy.strike = 100;
    strategy.right = te::OptionRight::Put;
    strategy.hedge_band = 0;
    strategy.hedge_multiple = 1e6;
    strategy.hedge_cost_ticks = 1;
    const te::Position held{.option = 2, .future = 1000};
    const auto check_hedge = [&](bool use_fit) {
        const auto target = strategy.OnTick(market, held);
        const double iv = use_fit ? first.iv(0).value_or(0) : strategy.filter.level;
        const auto greeks = te::PriceGreeks(te::OptionRight::Put, {100, 100, iv, strategy.expiry, 1});
        CHECK(target.future == std::round(-2 * greeks.delta));
        CHECK(Near(strategy.live_hedge_band, strategy.hedge_multiple * 2 * greeks.gamma * kTick, 1e-9));
        return target;
    };
    const auto kalman = check_hedge(false);
    const double kalman_delta = strategy.hedge_greeks.delta();
    te::SmileSettings settings;
    settings.approximation = "svi";
    settings.greeks_mode = "svi";
    strategy.dynamics.Initialize(settings);
    const auto svi = check_hedge(true);
    const auto quotes = strategy.GammaQuotes(market);
    CHECK(quotes.size() == 19); // all 18 calls and the put; both expirations
    for (const auto& q : quotes) {
        CHECK(q.greeks.mode == "svi" && q.greeks.value && q.ask > 0);
        const auto& smile = q.expiry == 20260612 ? first : second;
        CHECK(Near(q.iv, smile.iv(std::log(q.strike / 100)).value_or(0), 1e-12));
        if (q.book == &atm_put) {
            CHECK(q.right == te::OptionRight::Put && Near(q.ask, put_price, .000051));
        }
    }
    CHECK(std::abs(strategy.hedge_greeks.delta() - kalman_delta) > 1e-6);
    CHECK(svi.option == kalman.option);

    auto pnl_strategy = strategy;
    pnl_strategy.entry.entry_mode = te::EntryMode::ExpectedPnl;
    pnl_strategy.entry.holding_seconds = 3600;
    pnl_strategy.fair_vol = .4;
    CHECK(pnl_strategy.OnTick(market, {}).option == 1);
    const auto fit_iv = pnl_strategy.svi_expiries.at(20260612).smile.iv(0);
    const auto& decisions = pnl_strategy.entry_decisions;
    CHECK(decisions.contains(&atm_put) && !decisions.contains(&calls[9]) && fit_iv);
    if (decisions.contains(&atm_put) && fit_iv) {
        const auto g = te::PriceGreeks(te::OptionRight::Put, {100, 100, *fit_iv, strategy.expiry, 1});
        CHECK(Near(decisions.at(&atm_put).pnl.gamma_pnl, .5 * g.gamma * 10000 * .16 * 3600 / te::kSecondsPerYear, 1e-10));
    }

    strategy.svi_options.max_iterations = 0;
    check_hedge(false);  // Invalid SVI falls back to the held put's Kalman IV.
    strategy.hedge_band = 0.2;
    CHECK(strategy.OnTick(market, {}).option == 0);
    CHECK(first.diagnostics.reason == "optimizer_failed" && !first.iv(0));
    auto exit = strategy.OnTick(market, {.option = 2, .future = 4});
    CHECK(exit.option == 0 && exit.future < 0);
    strategy.svi_options.max_iterations = 120;
    CHECK(strategy.OnTick(market, {}).option == -1 && first.iv(0));

    market.time_ns += 200;
    stamp(future);
    for (int j = 0; j < 4; ++j) {
        stamp(calls[j]);
    }
    for (int j = 9; j < 18; ++j) {
        stamp(calls[j]);
    }
    calls[0].asks.clear();
    CHECK(strategy.OnTick(market, {}).option == 0);
    CHECK(first.diagnostics.observations == 3 && first.diagnostics.reason == "insufficient_observations");
    const auto partial = strategy.GammaQuotes(market);
    CHECK(partial.size() == 12);
    for (const auto& q : partial) {
        CHECK(q.greeks.mode == (q.expiry == 20260612 ? "market" : "svi"));
    }
    CHECK(!first.iv(0) && second.iv(0));
    for (int j = 1; j < 9; ++j) {
        stamp(calls[j]);
    }
    CHECK(strategy.OnTick(market, {}).option == -1 && first.diagnostics.observations == 8);
    future.bid_time_ns.reset();
    CHECK(strategy.OnTick(market, {}).option == 0 && !first.iv(0) && !second.iv(0));
}

void TestMissingBookKeepsPosition() {
    te::VolMisprice strategy = MakeStrategy();
    const std::uint64_t now = WarmRv(strategy);
    const te::Book future = MakeBook(100, 100);
    te::Book option;
    option.bids.push_back({Grid(1), 1});
    auto market_chain = MakeChain(future, option);
    te::Market market{market_chain};
    market.time_ns = now;
    const te::Position position{.option = 1, .future = -0.4};
    const te::Target target = strategy.OnTick(market, position);
    CHECK(!strategy.quoted());
    CHECK(target.option == 1);
    CHECK(Near(target.future, -0.4, 1e-15));
    CHECK(Near(strategy.filter.level, 0.20, 1e-4));
}

void TestIocUsesTheSelectedMaturity() {
    const auto make_chain = [](const te::Book& future, const te::Book& earlier, const te::Book& later,
                               bool reverse) {
        te::Leg legs[] = {
            {&future, kTick, te::LegKind::Future, 20260619, 0},
            {&earlier, kTick, te::LegKind::Call, 20260617, 100},
            {&later, kTick, te::LegKind::Call, 20260618, 100},
        };
        if (reverse) {
            std::swap(legs[1], legs[2]);
        }
        return te::BuildChain(legs);
    };
    for (bool reverse : {false, true}) {
        te::Book future = MakeBook(100, 100);
        auto earlier = MakeBook(6, 6);
        earlier.component_id = "call-17";
        earlier.asks.clear();
        auto later = MakeBook(12, 12);
        later.component_id = "call-18";
        auto strategy = MakeStrategy();
        strategy.strike = 0;
        strategy.fair_vol = .2;
        strategy.expiry_date = 20260619;
        const auto chain = make_chain(future, earlier, later, reverse);
        const auto target = strategy.OnTick({chain}, {});
        std::vector<te::TouchOrder> orders;
        te::OrdersForTarget(target, {}, target.quote.option, target.quote.future, orders);
        CHECK(target.quote.option_expiry == 20260618);
        CHECK(orders.size() == 1 && orders[0].component_id == "call-18" &&
              orders[0].side == transport::BusSide::Sell && orders[0].price == Grid(12));

        // Rebuild the chain over fresh Book objects. With both maturities quoted,
        // the held option's close uses the replacement book of the same component.
        auto moved_earlier = MakeBook(6, 6);
        moved_earlier.component_id = "call-17";
        const double mid = te::PriceGreeks(te::OptionRight::Call, {100, 100, .2, 1 - 1.0 / 365, 1}).price;
        auto moved_later = MakeBook(mid, mid);
        moved_later.component_id = "call-18";
        const auto rebuilt = make_chain(future, moved_earlier, moved_later, !reverse);
        const te::Position held{.option = -1, .future = .54};
        const auto close = strategy.OnTick({rebuilt, te::kNanosecondsPerSecond, false, true, held}, held);
        CHECK(close.quote.option == &moved_later && close.option == 0);
        CHECK(strategy.validation_totals.nodes.invalid == 0);
    }
}

void TestGapReversalDrainsBothLegsBeforeReentry() {
    for (const int sign : {-1, 1}) {
        auto strategy = MakeStrategy();
        strategy.qty = strategy.position_limit = 4;
        strategy.fair_vol = .20;
        auto future = MakeBook(100, 100);
        auto option = MakeBook(Premium(.24), Premium(.24));
        future.component_id = "future";
        future.bid_time_ns = future.ask_time_ns = 0;
        option.component_id = "option";
        const auto chain = MakeChain(future, option);
        te::Market market{chain};
        const auto quote_vol = [&](double vol) {
            const auto price = Grid(Premium(vol));
            option.bids.front().price = option.asks.front().price = price;
            strategy.filter.level = vol;
            strategy.filter.variance = 0;
        };
        const double opposite = .20 + sign * .04;
        const double original = .20 - sign * .04;
        quote_vol(original);
        CHECK(strategy.OnTick(market, {}).option == 4 * sign);

        te::Position filled{.option = 4 * sign, .future = -2.0 * sign};
        quote_vol(opposite);
        const auto close = strategy.OnTick(market, filled);
        CHECK(close.option == 0 && close.quote.option == &option);

        te::LiveOrder option_ioc{.option = true, .sign = -sign, .leaves = 4};
        transport::BusTrade report;
        report.exec_type = transport::BusExecType::Fill;
        report.qty = 1;
        report.leaves = 3;
        te::ApplyOwnTrade(report, option_ioc, filled, market.time_ns);
        market.option_order_pending = true;
        market.accounted_position = te::Position{.option = 0, .future = filled.future};
        CHECK(strategy.OnTick(market, filled).option == 0);

        report.exec_type = transport::BusExecType::Cancel;
        te::ApplyOwnTrade(report, option_ioc, filled, market.time_ns);
        market.option_order_pending = false;
        market.accounted_position.reset();
        quote_vol(original);
        CHECK(strategy.OnTick(market, filled).option == 0);

        option_ioc.leaves = 3;
        report.exec_type = transport::BusExecType::Fill;
        report.qty = 3;
        report.leaves = 0;
        te::ApplyOwnTrade(report, option_ioc, filled, market.time_ns);
        quote_vol(opposite);
        const auto flatten = strategy.OnTick(market, filled);
        CHECK(flatten.option == 0 && flatten.future == 0);

        market.future_order_pending = true;
        market.accounted_position = te::Position{};
        CHECK(strategy.OnTick(market, filled).option == 0);
        filled.future = 0;
        CHECK(strategy.OnTick(market, filled).option == 0);

        market.future_order_pending = false;
        market.accounted_position.reset();
        quote_vol(.20);
        CHECK(strategy.OnTick(market, filled).option == 0);
        quote_vol(opposite);
        CHECK(strategy.OnTick(market, filled).option == -4 * sign);
    }
}

void TestPendingGapExitKeepsItsContract() {
    const auto option = [](double strike, double iv, std::string id) {
        const double mid = te::PriceGreeks(te::OptionRight::Call, {100, strike, iv, 1, 1}).price;
        auto book = MakeBook(mid, mid);
        book.component_id = std::move(id);
        return book;
    };
    for (const int executed : {0, 1, 2}) {
        auto strategy = MakeStrategy();
        strategy.fair_vol = .2;
        strategy.expiry_date = 20260615;
        strategy.qty = strategy.position_limit = 2;
        auto future = MakeBook(100, 100);
        future.component_id = "future";
        auto current = option(100, .15, "call-100");
        auto alternate = option(105, .2, "call-105");
        alternate.asks.clear();
        const te::Leg legs[] = {
            {&future, kTick, te::LegKind::Future, 20260615, 0},
            {&current, kTick, te::LegKind::Call, 20260615, 100},
            {&alternate, kTick, te::LegKind::Call, 20260615, 105},
        };
        const auto chain = te::BuildChain(legs);
        CHECK(strategy.OnTick({chain}, {}).option == 2 && strategy.strike == 100);
        current = option(100, .2, "call-100");
        alternate = option(105, .15, "call-105");
        std::uint64_t time_ns = 0;
        te::Position filled{.option = 2};
        std::unordered_map<std::uint64_t, te::LiveOrder> live{
            {1, {.option = true, .sign = -1, .leaves = 2}},
            {2, {.option = false, .sign = -1, .leaves = 1}},
        };
        const auto tick = [&] {
            time_ns += te::kNanosecondsPerSecond;
            te::Market market{chain, time_ns};
            market.option_order_pending = live.contains(1);
            market.future_order_pending = live.contains(2);
            const auto target = strategy.OnTick(market, filled);
            std::vector<te::TouchOrder> orders;
            te::OrdersForTarget(target, filled, target.quote.option, target.quote.future, orders);
            return orders;
        };
        CHECK(tick().empty() && strategy.strike == 100);
        if (executed > 0) {
            transport::BusTrade fill;
            fill.exec_type = transport::BusExecType::Fill;
            fill.qty = executed;
            fill.leaves = 2 - executed;
            te::ApplyOwnTrade(fill, live.at(1), filled, 100);
            if (executed < 2) {
                CHECK(tick().empty() && strategy.strike == 100);
            }
        }
        if (executed < 2) {
            transport::BusTrade cancel;
            cancel.exec_type = transport::BusExecType::Cancel;
            te::ApplyOwnTrade(cancel, live.at(1), filled, 101);
        }
        live.erase(1);
        if (executed == 2) {
            CHECK(tick().empty() && strategy.strike == 100);
            live.erase(2);  // The unfilled futures IOC was cancelled.
        }
        const auto orders = tick();
        const auto first = std::ranges::find_if(orders, [](const auto& order) { return order.component_id != "future"; });
        CHECK(first != orders.end());
        if (first != orders.end()) {
            CHECK(first->component_id == (executed == 2 ? "call-105" : "call-100"));
            CHECK(first->qty == static_cast<unsigned>(executed == 2 ? 2 : 2 - executed));
            CHECK(first->side == (executed == 2 ? transport::BusSide::Buy : transport::BusSide::Sell));
        }
    }
}

void TestStagedLongEntry() {
    auto strategy = MakeStrategy();
    strategy.strike = 0;
    strategy.qty = strategy.position_limit = 100;
    strategy.entry.entry_mode = te::EntryMode::ExpectedPnl;
    strategy.entry.exit_mode = te::ExitMode::HoldVsClose;
    strategy.entry.entry_allocation = te::EntryAllocation::Staged;
    strategy.entry.holding_seconds = 3600;
    strategy.entry.hedge_cost.enabled = false;
    strategy.fair_vol = .30;
    const double premium = Premium(.2);
    auto future = MakeBook(100, 100);
    auto option = MakeBook(premium, premium);
    option.asks.front().qty = 20;
    const auto chain = MakeChain(future, option);
    te::Market market{chain, 100};
    te::Position filled;
    const auto refresh = [&](double ask) {
        future.bid_time_ns = future.ask_time_ns = option.bid_time_ns = option.ask_time_ns = ++market.time_ns;
        option.asks.front().price = Grid(ask);
    };
    refresh(premium);
    const auto open = strategy.OnTick(market, filled);
    CHECK(open.option == 20 && open.quote.option == &option && open.entry_horizon);
    if (!open.entry_horizon) return;
    te::LiveOrder buy{.option = true, .sign = 1, .leaves = 20, .entry_horizon = open.entry_horizon};
    transport::BusTrade fill;
    fill.exec_type = transport::BusExecType::Fill;
    fill.qty = 10;
    fill.leaves = 10;
    CHECK(te::ApplyOwnTrade(fill, buy, filled, market.time_ns) == te::TradeApplication::Applied);
    const auto first_fill = filled.first_long_fill_ns;
    market.option_order_pending = true;
    auto accounted = filled;
    accounted.option += 10;
    market.accounted_position = accounted;
    CHECK(strategy.OnTick(market, filled).option == 20);
    fill.exec_type = transport::BusExecType::Cancel;
    CHECK(te::ApplyOwnTrade(fill, buy, filled, market.time_ns) == te::TradeApplication::Applied);
    market.option_order_pending = false;
    market.accounted_position.reset();
    CHECK(strategy.OnTick(market, filled).option == 10);
    refresh(premium + kTick);
    CHECK(strategy.OnTick(market, filled).option == 10);

    auto closing = strategy;
    closing.fair_vol = .10;
    refresh(premium);
    CHECK(closing.OnTick(market, filled).option == 0);
    closing.fair_vol = .30;
    refresh(premium);
    CHECK(closing.OnTick(market, filled).option == 10);
    auto near_deadline = strategy;
    near_deadline.ioc_timing.match_delay_ns = 2;
    market.time_ns = *first_fill + open.entry_horizon->holding_ns - 3;
    refresh(premium);
    CHECK(near_deadline.OnTick(market, filled).option == 10);
    market.time_ns = *first_fill + 10;

    for (int expected : {30, 50, 70, 90, 100}) {
        refresh(premium);
        const auto target = strategy.OnTick(market, filled);
        CHECK(target.option == expected && target.quote.option == &option);
        CHECK(!target.entry_horizon);
        const auto qty = static_cast<std::uint64_t>(expected - filled.option);
        te::LiveOrder slice{.option = true, .sign = 1, .leaves = qty};
        fill.exec_type = transport::BusExecType::Fill;
        fill.qty = qty;
        fill.leaves = 0;
        CHECK(te::ApplyOwnTrade(fill, slice, filled, market.time_ns) == te::TradeApplication::Applied);
        CHECK(filled.first_long_fill_ns == first_fill);
    }
    refresh(premium);
    CHECK(strategy.OnTick(market, filled).option == 100);
}


void TestSameSourceEntryRetries() {
    for (const auto allocation : {te::EntryAllocation::Staged, te::EntryAllocation::Portfolio}) {
        auto strategy = MakeStrategy();
        strategy.strike = 0;
        strategy.qty = strategy.position_limit = 10;
        strategy.entry.entry_mode = te::EntryMode::ExpectedPnl;
        strategy.entry.exit_mode = te::ExitMode::HoldVsClose;
        strategy.entry.entry_allocation = allocation;
        strategy.entry.holding_seconds = 3600;
        strategy.entry.hedge_cost.enabled = false;
        strategy.hedge_band = 100;
        strategy.fair_vol = .30;
        strategy.svi_max_quote_age_ns = 15;

        const auto price = Grid(Premium(.2));
        te::Books books;
        transport::BusTick tick;
        tick.pop_ts_ns = 100;
        auto& slot = tick.slots.emplace_back();
        slot.slot_id = 1;
        slot.n_books = 1;
        slot.books = {{.component_id = "C", .kind = transport::BusBookPatchKind::Keyframe,
                       .bids = {{price, 2}}, .asks = {{price, 2}}, .source_ts_ns = 90}};
        books.Apply(tick);
        auto future = MakeBook(100, 100);
        const auto chain = MakeChain(future, *books.Find(1, "C"));
        te::Position filled;
        const auto buy = [&] {
            future.bid_time_ns = future.ask_time_ns = tick.pop_ts_ns;
            const auto target = strategy.OnTick(te::Market{chain, tick.pop_ts_ns}, filled);
            if (allocation == te::EntryAllocation::Staged) return target.option - filled.option;
            CHECK(target.option_orders.size() <= 1);
            return target.option_orders.empty() ? 0 : target.option_orders.front().quantity;
        };
        CHECK(buy() == 2);
        filled.option = 1;
        filled.option_legs["C"] = 1;
        filled.first_long_fill_ns = tick.pop_ts_ns;
        const auto update_ask = [&](std::uint64_t now, transport::BusPrice ask, std::uint64_t qty) {
            tick.pop_ts_ns = now;
            slot.books = {{.component_id = "C", .kind = transport::BusBookPatchKind::Diff,
                           .bids = {}, .asks = {{ask, qty}}, .source_ts_ns = 90}};
            books.Apply(tick);
            return buy();
        };
        CHECK(update_ask(101, Grid(Premium(.2) + kTick), 5) == 0);  // Depth only.
        CHECK(update_ask(102, price, 1) == 1);  // Impact after a partial fill.
        ++tick.pop_ts_ns;
        CHECK(buy() == 0);
        CHECK(update_ask(104, price, 2) == 2);  // Recovery after a canceled retry.
        CHECK(update_ask(106, price, 3) == 0);  // The source has aged out.
    }
}

void TestPortfolioRebalance() {
    auto strategy = MakeStrategy();
    strategy.strike = 0;
    strategy.entry.entry_mode = te::EntryMode::ExpectedPnl;
    strategy.entry.exit_mode = te::ExitMode::HoldVsClose;
    strategy.entry.entry_allocation = te::EntryAllocation::Portfolio;
    strategy.entry.portfolio_management = te::PortfolioManagement::Rebalance;
    strategy.entry.holding_seconds = 3600;
    strategy.entry.hedge_cost.enabled = false;
    strategy.fair_vol = .50;
    strategy.hedge_band = 100;
    strategy.expiry_date = 20260615;
    strategy.ioc_timing = te::IocTiming::ForFeed(100'000'000, 30'000'000);
    constexpr auto put = te::OptionRight::Put;
    auto future = MakeBook(100, 100);
    auto a = MakeBook(Premium(.20), Premium(.20));
    auto b = MakeBook(PremiumAt(put, 100, .13), PremiumAt(put, 100, .13));
    future.component_id = "FUT";
    a.component_id = "A";
    b.component_id = "B";
    const te::Leg legs[] = {{&future, kTick, te::LegKind::Future, 20260615, 0},
                            {&a, kTick, te::LegKind::Call, 20260615, 100},
                            {&b, kTick, te::LegKind::Put, 20260615, 100}};
    const auto chain = te::BuildChain(legs, true);
    const auto deadline = strategy.CloseDeadline(20260615, 20260615);
    constexpr auto hour = 3'600 * te::kNanosecondsPerSecond;
    te::Market market{chain, deadline - 2 * hour};
    const auto refresh = [&] {
        for (auto* book : {&future, &a, &b}) book->bid_time_ns = book->ask_time_ns = market.time_ns;
    };
    refresh();
    te::Position held{.option = 1, .first_long_fill_ns = market.time_ns - 2 * hour,
                      .entry_horizon = te::EntryHorizon{hour, deadline}, .option_legs = {{"A", 1}}};
    const auto is_order = [&](const te::Target& target, const te::Book& book, int qty, std::string_view reason) {
        CHECK(target.option_orders.size() == 1);
        if (target.option_orders.size() != 1) {
            std::cerr << "expected portfolio action " << reason << " for " << book.component_id << '\n';
            return;
        }
        const auto& order = target.option_orders.front();
        if (order.book != &book || order.quantity != qty || order.reason != reason) {
            std::cerr << "expected " << reason << ' ' << book.component_id
                      << ", received " << order.reason << ' ' << order.book->component_id << '\n';
        }
        CHECK(order.book == &book && order.quantity == qty && order.reason == reason);
    };

    auto free_limit = strategy;
    free_limit.qty = free_limit.position_limit = 2;
    is_order(free_limit.OnTick(market, held), b, 1, "buy");
    auto no_replacement = strategy;
    no_replacement.entry.portfolio_allow_replacement = false;
    CHECK(no_replacement.OnTick(market, held).option_orders.empty());
    auto trial = strategy;
    is_order(trial.OnTick(market, held), a, -1, "replacement_sell");
    const auto candidate = std::ranges::find(trial.portfolio_decisions, "replacement_sell",
                                             &te::VolMisprice::PortfolioDecision::result);
    if (candidate == trial.portfolio_decisions.end()) return;
    const double replacement_gain = candidate->improvement;
    CHECK(replacement_gain > 0);
    auto buffered = strategy;
    buffered.entry.exit_pnl_buffer = replacement_gain;
    CHECK(buffered.OnTick(market, held).option_orders.empty());
    auto charged = strategy;
    charged.entry.option_entry_commission = replacement_gain * .6;
    charged.entry.option_exit_commission = replacement_gain * .6;
    CHECK(charged.OnTick(market, held).option_orders.empty());

    // A canceled sale keeps A in the limit and consumes only its bid.
    ++market.time_ns;
    CHECK(trial.OnTick(market, held).option_orders.empty());
    auto recovered = trial;
    a.bids.front().qty = 2;
    a.bid_update_ns = market.time_ns;
    is_order(recovered.OnTick(market, held), a, -1, "replacement_sell");
    a.bid_update_ns.reset();
    a.bids.front().qty = 1;
    ++market.time_ns;
    refresh();
    is_order(trial.OnTick(market, held), a, -1, "replacement_sell");

    te::LiveOrder sell{.option = true, .sign = -1, .leaves = 1, .component_id = "A", .portfolio = true};
    transport::BusTrade fill{.exec_type = transport::BusExecType::Fill, .component_id = "A", .price = {}, .qty = 1};
    auto sold = held;
    CHECK(te::ApplyOwnTrade(fill, sell, sold, ++market.time_ns) == te::TradeApplication::Applied);
    CHECK(te::ApplyOwnTrade(fill, sell, sold, market.time_ns) == te::TradeApplication::Ignored);
    auto worse_ask = trial;
    refresh();
    is_order(trial.OnTick(market, sold), b, 1, "replacement_buy");

    // The replacement bid has filled, but the ask has widened since the sale.
    b.asks.front().price = Grid(PremiumAt(put, 100, .30));
    CHECK(worse_ask.OnTick(market, sold).option_orders.empty());

    auto sell_only = strategy;
    sell_only.qty = sell_only.position_limit = 2;
    sell_only.entry.portfolio_allow_replacement = false;
    const double variance_years = sell_only.clock.TradingSeconds(market.time_ns, 3600) /
                                  sell_only.clock.AnnualTradingSeconds();
    sell_only.fair_vol = .165 * std::sqrt((3600 / te::kSecondsPerYear) / variance_years);
    te::Position two = held;
    two.option = 2;
    two.option_legs["B"] = 1;
    b.asks.front().price = b.bids.front().price;
    is_order(sell_only.OnTick(market, two), a, -1, "sell");
    auto iv_gap = strategy;
    iv_gap.entry.portfolio_management = te::PortfolioManagement::Episode;
    iv_gap.entry.exit_mode = te::ExitMode::IvGap;
    iv_gap.qty = iv_gap.position_limit = 2;
    iv_gap.fair_vol = .18;
    auto accumulating = held;
    accumulating.first_long_fill_ns = market.time_ns - 1;
    is_order(iv_gap.OnTick(market, accumulating), a, -1, "close_iv_gap");
    // A fresh, attractive ask arrives while the exit is still working.
    iv_gap.fair_vol = .50;
    ++market.time_ns;
    refresh();
    is_order(iv_gap.OnTick(market, accumulating), a, -1, "close_iv_gap");

    market.time_ns = deadline;
    refresh();
    const auto mandatory = strategy.OnTick(market, two);
    CHECK(mandatory.option_orders.size() == 2);
    CHECK(std::ranges::all_of(mandatory.option_orders, [](const auto& order) {
        return order.quantity < 0 && order.reason == "close_deadline";
    }));
}

void TestPortfolioRollingExit() {
    auto strategy = MakeStrategy();
    constexpr auto date = 20260615;
    constexpr auto hour = 3'600 * te::kNanosecondsPerSecond;
    strategy.strike = 0;
    strategy.expiry_date = date;
    strategy.entry.entry_mode = te::EntryMode::ExpectedPnl;
    strategy.entry.entry_allocation = te::EntryAllocation::Portfolio;
    strategy.entry.exit_mode = te::ExitMode::HoldVsClose;
    strategy.entry.holding_seconds = 3600;
    strategy.entry.hedge_cost.enabled = false;
    strategy.fair_vol = .50;
    auto future = MakeBook(100, 100);
    auto option = MakeBook(Premium(.20), Premium(.20));
    option.component_id = "A";
    const te::Leg legs[] = {
        {&future, kTick, te::LegKind::Future, date, 0},
        {&option, kTick, te::LegKind::Call, date, 100},
    };
    const auto chain = te::BuildChain(legs, true);
    const auto cutoff = strategy.CloseDeadline(date, date);
    const auto now = cutoff - 3 * hour;
    const auto refresh = [&](auto time) {
        future.bid_time_ns = future.ask_time_ns = option.bid_time_ns = option.ask_time_ns = time;
        return te::Market{chain, time};
    };
    const te::Position held{.option = 1, .first_long_fill_ns = now - 2 * hour,
        .entry_horizon = te::EntryHorizon{hour, cutoff}, .option_legs = {{"A", 1}}};
    const auto closed_for = [&](const te::Target& result, std::string_view reason) {
        return result.option_orders.size() == 1 && result.option_orders.front().quantity == -1 &&
               result.option_orders.front().reason == reason;
    };
    auto fixed = strategy;
    CHECK(closed_for(fixed.OnTick(refresh(now), held), "close_deadline"));

    strategy.entry.portfolio_rolling_exit = true;
    CHECK(strategy.OnTick(refresh(now), held).option_orders.empty());
    CHECK(strategy.exit_decision && strategy.exit_decision->reason == "hold_pnl" &&
          strategy.exit_decision->remaining_seconds == 3600);
    auto scheduled = strategy;
    scheduled.entry.portfolio_liquidate_from_ns = now + hour / 2;
    CHECK(scheduled.OnTick(refresh(now + 1), held).option_orders.empty());
    CHECK(scheduled.exit_decision && scheduled.exit_decision->remaining_seconds < 1800);
    CHECK(closed_for(scheduled.OnTick(refresh(now + hour / 2), held), "close_replay_end"));

    strategy.fair_vol = .05;
    CHECK(closed_for(strategy.OnTick(refresh(now + 1), held), "close_pnl"));
}

void TestPortfolioAdaptiveExit() {
    auto strategy = MakeStrategy();
    constexpr auto date = 20260619;
    constexpr auto hour = 3'600 * te::kNanosecondsPerSecond;
    constexpr auto minute = hour / 60;
    strategy.strike = 0;
    strategy.expiry_date = date;
    strategy.entry.entry_mode = te::EntryMode::ExpectedPnl;
    strategy.entry.entry_allocation = te::EntryAllocation::Portfolio;
    strategy.entry.exit_mode = te::ExitMode::HoldVsClose;
    strategy.entry.portfolio_adaptive_exit = true;
    strategy.entry.holding_seconds = 3600;
    strategy.entry.hedge_cost.enabled = false;
    te::MarketTimeSettings clock;
    clock.open_minute = 9 * 60;
    clock.close_minute = 17 * 60;
    clock.weekdays_only = true;
    strategy.clock.Configure(clock);
    const auto deadline = strategy.CloseDeadline(date, date);
    const auto now = strategy.clock.Expiry(20260615) + 14 * hour;
    auto future = MakeBook(100, 100);
    auto option = MakeBook(Premium(.20), Premium(.20));
    option.component_id = "A";
    const te::Leg legs[] = {
        {&future, kTick, te::LegKind::Future, date, 0},
        {&option, kTick, te::LegKind::Call, date, 100},
    };
    const auto chain = te::BuildChain(legs, true);
    const auto refresh = [&](auto time) {
        future.bid_time_ns = future.ask_time_ns = option.bid_time_ns = option.ask_time_ns = time;
        return te::Market{chain, time};
    };
    const te::Position held{.option = 1, .first_long_fill_ns = now - 2 * hour,
        .entry_horizon = te::EntryHorizon{hour, deadline}, .option_legs = {{"A", 1}}};
    auto quiet = strategy;
    auto warming = strategy;
    CHECK(warming.OnTick(refresh(now), held).option_orders.empty());
    CHECK(warming.exit_decision && warming.exit_decision->reason == "hold_forecast_unavailable");

    // After 60 flat returns only the slow EWMA still remembers the two unequal jumps.
    auto settled = strategy;
    double slow = 0;
    const double weight = -std::expm1(-std::log(2.) * 60 / (24 * 3600));
    double previous = 100;
    for (int i = 63; i >= 0; --i) {
        const double mid = i >= 62 ? 100 : i == 61 ? 101 : 101.125;
        future.bids.front().price = future.asks.front().price = Grid(mid);
        (void)settled.OnTick(refresh(now - i * minute), {});
        const double r = *te::LogReturn(previous, mid);
        slow = std::lerp(slow, r * r / 60, weight);
        previous = mid;
    }
    (void)settled.OnTick(refresh(now + 1), held);
    CHECK(settled.exit_decision && settled.exit_decision->forecast_rv);
    if (settled.exit_decision && settled.exit_decision->forecast_rv) {
        const auto& decision = *settled.exit_decision;
        const double horizon = settled.clock.TradingSeconds(now + 1, decision.remaining_seconds);
        const double rate = te::AverageMeanRevertingVariance(0, slow, horizon, 4 * 3600);
        const double expected = std::sqrt(rate * settled.clock.AnnualTradingSeconds());
        CHECK(Near(*decision.forecast_rv, expected, 1e-15 * expected));
    }

    for (int i = 60; i >= 0; --i) {
        const double mid = i % 2 == 0 ? 100 : 100.2;
        future.bids.front().price = future.asks.front().price = Grid(mid);
        (void)strategy.OnTick(refresh(now - i * minute), {});
        future.bids.front().price = future.asks.front().price = Grid(i % 2 == 0 ? 100 : 100.002);
        (void)quiet.OnTick(refresh(now - i * minute), {});
    }

    auto margin = strategy;
    margin.entry.hedge_cost.enabled = true;
    margin.entry.hedge_cost.time_step_seconds = 86400;
    margin.entry.adaptive_exit_hedge_step_seconds = 1800;
    margin.entry.adaptive_exit_min_gain = .01;
    auto no_error = margin;
    no_error.entry.adaptive_exit_error_multiplier = 0;
    CHECK(no_error.OnTick(refresh(now + 1), held).option_orders.empty());
    CHECK(no_error.exit_decision && no_error.exit_decision->reason == "hold_pnl" &&
          no_error.exit_decision->forecast_error_cost == 0);
    const auto early_close = margin.OnTick(refresh(now + 1), held);
    CHECK(early_close.option_orders.size() == 1 && early_close.option_orders.front().reason == "close_pnl");
    CHECK(margin.exit_decision && margin.exit_decision->pnl && margin.exit_decision->forecast_error_cost ==
          margin.exit_decision->pnl->gamma_pnl);

    auto calibrated = MakeStrategy();
    calibrated.strike = 0;
    calibrated.expiry_date = date;
    calibrated.clock.Configure(clock);
    calibrated.entry = margin.entry;
    calibrated.entry.adaptive_exit_error_multiplier = .01;
    for (int i = 120; i >= 0; --i) {
        const double mid = i > 60 && i % 2 == 1 ? 100.2 : 100;
        future.bids.front().price = future.asks.front().price = Grid(mid);
        (void)calibrated.OnTick(refresh(now - i * minute), {});
    }
    (void)calibrated.OnTick(refresh(now + 1), held);
    CHECK(calibrated.exit_decision && calibrated.exit_decision->pnl &&
          calibrated.exit_decision->forecast_error_cost && calibrated.exit_decision->forecast_rv);
    if (calibrated.exit_decision && calibrated.exit_decision->pnl &&
        calibrated.exit_decision->forecast_error_cost && calibrated.exit_decision->forecast_rv) {
        const auto& decision = *calibrated.exit_decision;
        const double rate_at_issuance = std::pow(std::log(100.2 / 100), 2) / 60;
        const double rate_at_exit = std::pow(*decision.forecast_rv, 2) / calibrated.clock.AnnualTradingSeconds();
        const double haircut_at_first_maturity = .01 * rate_at_issuance / rate_at_exit;
        CHECK(haircut_at_first_maturity > 0 && haircut_at_first_maturity < 1);
        CHECK(std::abs(*decision.forecast_error_cost - haircut_at_first_maturity * decision.pnl->gamma_pnl) < 1e-10);
    }

    auto high_floor = strategy;
    high_floor.entry = no_error.entry;
    high_floor.entry.adaptive_exit_min_gain = 1e9;
    const auto floor_close = high_floor.OnTick(refresh(now + 1), held);
    CHECK(floor_close.option_orders.size() == 1 && floor_close.option_orders.front().reason == "close_pnl");
    CHECK(high_floor.exit_decision && high_floor.exit_decision->pnl &&
          high_floor.exit_decision->pnl->advantage() > 0);

    auto gated = strategy;
    gated.entry = no_error.entry;
    gated.entry.holding_seconds = 24 * 3600;
    gated.entry.portfolio_adaptive_entry = true;
    const auto purchase = gated.OnTick(refresh(now + 1), {});
    CHECK(purchase.option_orders.size() == 1 && gated.adaptive_entry_stats.checked == 1 &&
          gated.adaptive_entry_stats.rejected == 0);
    const auto accepted = std::ranges::find(gated.portfolio_decisions, "buy", &te::VolMisprice::PortfolioDecision::result);
    CHECK(accepted != gated.portfolio_decisions.end());
    if (accepted != gated.portfolio_decisions.end()) {
        CHECK(accepted->adaptive_entry_gain > .01 && accepted->adaptive_entry_seconds > 0);
        auto with_commission = strategy;
        with_commission.entry = gated.entry;
        with_commission.entry.option_entry_commission = accepted->adaptive_entry_gain;
        auto original_entry = with_commission;
        original_entry.entry.portfolio_adaptive_entry = false;
        auto iv_entry = original_entry;
        auto delta_entry = original_entry;
        CHECK(original_entry.OnTick(refresh(now + 1), {}).option_orders.size() == 1);
        CHECK(with_commission.OnTick(refresh(now + 1), {}).option_orders.empty());
        CHECK(with_commission.adaptive_entry_stats.checked == 1 && with_commission.adaptive_entry_stats.rejected == 1);
        CHECK(with_commission.portfolio_status == "below_adaptive_entry_gain");

        iv_entry.entry.adaptive_iv_forecast = true;
        delta_entry.entry.adaptive_delta_risk_sigma = 1;
        CHECK(iv_entry.OnTick(refresh(now + 1), {}).option_orders.empty());
        CHECK(delta_entry.OnTick(refresh(now + 1), {}).option_orders.empty());
        CHECK(iv_entry.adaptive_entry_stats.checked == 1 && iv_entry.adaptive_entry_stats.rejected == 1);
        CHECK(delta_entry.adaptive_entry_stats.checked == 1 && delta_entry.adaptive_entry_stats.rejected == 1);
    }

    auto fixed = strategy;
    fixed.entry.portfolio_adaptive_exit = false;
    const auto market = refresh(now + 1);
    const auto fixed_entry = fixed.OnTick(market, {});
    const auto adaptive_entry = strategy.OnTick(market, {});
    CHECK(fixed_entry.option_orders.size() == 1 && adaptive_entry.option_orders.size() == 1);
    if (fixed_entry.option_orders.size() == 1 && adaptive_entry.option_orders.size() == 1) {
        const auto& a = fixed_entry.option_orders.front();
        const auto& b = adaptive_entry.option_orders.front();
        CHECK(a.book == b.book && a.quantity == b.quantity && a.entry_horizon && b.entry_horizon &&
              a.entry_horizon->holding_ns == b.entry_horizon->holding_ns);
    }

    auto scheduled = strategy;
    scheduled.entry.portfolio_liquidate_from_ns = now + hour / 2;
    CHECK(scheduled.OnTick(refresh(now + 2), held).option_orders.empty());
    CHECK(scheduled.exit_decision && scheduled.exit_decision->remaining_seconds > 1700 &&
          scheduled.exit_decision->remaining_seconds <= 1800);

    CHECK(strategy.OnTick(refresh(now + 2), held).option_orders.empty());
    CHECK(strategy.exit_decision && strategy.exit_decision->reason == "hold_pnl" &&
          strategy.exit_decision->remaining_seconds > 3 * 3600 && strategy.exit_decision->forecast_rv);
    CHECK(strategy.OnTick(refresh(now + 3), held).option_orders.empty() && !strategy.exit_decision);
    auto stale = refresh(now + 4);
    option.ask_time_ns.reset();
    CHECK(strategy.OnTick(stale, held).option_orders.empty());
    CHECK(strategy.OnTick(refresh(now + 5), held).option_orders.empty() && strategy.exit_decision);
    auto hedged = held;
    hedged.future = 1;
    CHECK(strategy.OnTick(refresh(now + 6), hedged).option_orders.empty() && strategy.exit_decision);
    auto pending = refresh(now + 7);
    pending.future_order_pending = true;
    CHECK(strategy.OnTick(pending, hedged).option_orders.empty() && strategy.exit_decision);

    const auto must_close = scheduled.OnTick(refresh(now + hour / 2), held);
    CHECK(must_close.option_orders.size() == 1 &&
          must_close.option_orders.front().reason == "close_replay_end");
    const auto economic_close = quiet.OnTick(refresh(now + 1), held);
    CHECK(economic_close.option_orders.size() == 1 && economic_close.option_orders.front().reason == "close_pnl");
}

void TestAdaptivePortfolioOptionSession() {
    auto strategy = MakeStrategy();
    strategy.strike = 0;
    strategy.expiry_date = 20260619;
    strategy.entry.entry_mode = te::EntryMode::ExpectedPnl;
    strategy.entry.entry_allocation = te::EntryAllocation::Portfolio;
    strategy.entry.exit_mode = te::ExitMode::HoldVsClose;
    strategy.entry.portfolio_adaptive_exit = true;
    strategy.entry.holding_seconds = 3600;
    strategy.entry.hedge_cost.enabled = false;
    strategy.ioc_timing = te::IocTiming::ForFeed(1'000'000'000, 1'000'000'000);
    te::MarketTimeSettings hours;
    hours.open_minute = 9 * 60;
    hours.close_minute = 17 * 60;
    hours.option_open_minute = 10 * 60;
    hours.option_close_minute = 15 * 60;
    hours.weekdays_only = true;
    hours.sessions_per_year = 252;
    hours.closed_dates = {20260615};
    strategy.clock.Configure(hours);

    constexpr auto second = te::kNanosecondsPerSecond;
    constexpr auto hour = 3600 * second;
    constexpr auto minute = hour / 60;
    const auto friday_close = strategy.clock.Expiry(20260612) + 15 * hour;
    const auto tuesday_open = strategy.clock.Expiry(20260616) + 10 * hour;
    const auto now = friday_close - 30 * minute;
    auto future = MakeBook(100, 100);
    auto option = MakeBook(Premium(.20), Premium(.20));
    option.component_id = "A";
    const te::Leg legs[] = {
        {&future, kTick, te::LegKind::Future, strategy.expiry_date, 0},
        {&option, kTick, te::LegKind::Call, strategy.expiry_date, 100},
    };
    const auto chain = te::BuildChain(legs, true);
    const auto refresh = [&](auto time) {
        future.bid_time_ns = future.ask_time_ns = option.bid_time_ns = option.ask_time_ns = time;
        return te::Market{chain, time};
    };
    const te::Position held{.option = 1, .first_long_fill_ns = now - 2 * hour,
        .entry_horizon = te::EntryHorizon{hour, strategy.CloseDeadline(strategy.expiry_date, strategy.expiry_date)},
        .option_legs = {{"A", 1}}};
    for (int i = 60; i > 0; --i) {
        future.bids.front().price = future.asks.front().price = Grid(i % 2 == 0 ? 100 : 100.5);
        (void)strategy.OnTick(refresh(now - i * minute), {});
    }
    future.bids.front().price = future.asks.front().price = Grid(100);

    auto same_day = strategy;
    same_day.entry.portfolio_liquidate_from_ns = friday_close + hour;
    auto gated = same_day;
    gated.entry.portfolio_adaptive_entry = true;
    const auto purchase = gated.OnTick(refresh(now), {});
    CHECK(purchase.option_orders.size() == 1 && gated.adaptive_entry_stats.checked == 1);
    const auto accepted = std::ranges::find(gated.portfolio_decisions, "buy",
                                             &te::VolMisprice::PortfolioDecision::result);
    CHECK(accepted != gated.portfolio_decisions.end());
    if (accepted != gated.portfolio_decisions.end()) CHECK(accepted->adaptive_entry_seconds == 1798);

    CHECK(same_day.OnTick(refresh(now), held).option_orders.empty());
    CHECK(same_day.exit_decision && same_day.exit_decision->reason == "hold_pnl" &&
          same_day.exit_decision->remaining_seconds == 1798);

    CHECK(strategy.OnTick(refresh(now), held).option_orders.empty());
    const auto& exit = strategy.exit_decision;
    CHECK(exit && exit->reason == "hold_pnl" && exit->pnl && exit->forecast_rv &&
          exit->remaining_seconds == double(tuesday_open + hour - now) / second);
    if (exit && exit->pnl && exit->forecast_rv) {
        const auto quotes = strategy.GammaQuotes({chain, now});
        CHECK(quotes.size() == 1 && quotes.front().greeks.value);
        const double variance = std::pow(*exit->forecast_rv, 2) * (4.5 * 3600) /
                                strategy.clock.AnnualTradingSeconds();
        if (quotes.size() == 1 && quotes.front().greeks.value) {
            const auto& quote = quotes.front();
            const auto greeks = te::PriceGreeks(quote.right,
                {quote.forward, quote.strike, quote.iv, strategy.expiry, strategy.discount});
            CHECK(Near(exit->pnl->gamma_pnl, .5 * greeks.gamma * 100 * 100 * variance, 1e-9));
            CHECK(Near(exit->pnl->theta_cost,
                       std::abs(greeks.theta) * exit->remaining_seconds / te::kSecondsPerYear, 1e-9));
        }
    }

    // Even apparently fresh books cannot trigger an option order during the futures-only session.
    const auto after_option_close = friday_close + 2 * minute;
    auto hedged = held;
    hedged.future = -3;
    const auto rebalance = strategy.OnTick(refresh(after_option_close), hedged);
    CHECK(rebalance.option_orders.empty() && !strategy.exit_decision);
    CHECK(rebalance.future > hedged.future);
    CHECK(gated.OnTick(refresh(after_option_close), {}).option_orders.empty());
}

void TestAdaptivePortfolioIvAndDeltaRisk() {
    auto strategy = MakeStrategy();
    strategy.expiry_date = 20260619;
    strategy.entry.entry_mode = te::EntryMode::ExpectedPnl;
    strategy.entry.entry_allocation = te::EntryAllocation::Portfolio;
    strategy.entry.exit_mode = te::ExitMode::HoldVsClose;
    strategy.entry.portfolio_adaptive_exit = true;
    strategy.entry.adaptive_exit_min_gain = .01;
    strategy.entry.adaptive_exit_error_multiplier = 0;
    strategy.entry.adaptive_iv_forecast = true;
    strategy.entry.holding_seconds = 3600;

    const auto second = te::kNanosecondsPerSecond;
    const auto minute = 60 * second;
    const auto start = strategy.clock.Expiry(20260615) + 12 * 3600 * second;
    auto future = MakeBook(100, 100);
    auto option = MakeBook(Premium(.3), Premium(.3));
    option.component_id = "A";
    const te::Leg legs[] = {
        {&future, kTick, te::LegKind::Future, strategy.expiry_date, 0},
        {&option, kTick, te::LegKind::Call, strategy.expiry_date, 100},
    };
    const auto chain = te::BuildChain(legs, true);
    const auto refresh = [&](auto time) {
        future.bid_time_ns = future.ask_time_ns = option.bid_time_ns = option.ask_time_ns = time;
        return te::Market{chain, time};
    };
    for (int i = 0; i <= 120; ++i) {
        future.bids.front().price = future.asks.front().price = Grid(i % 2 == 0 ? 100 : 100.3);
        (void)strategy.OnTick(refresh(start + i * minute), {});
    }
    const auto now = start + 121 * minute;
    const te::Position held{.option = 1, .first_long_fill_ns = now - minute, .option_legs = {{"A", 1}}};

    auto falling_iv = strategy;
    auto rising_iv = strategy;
    auto delta_only = strategy;
    delta_only.entry.adaptive_iv_forecast = false;
    delta_only.entry.adaptive_delta_risk_sigma = 1;
    auto combined = strategy;
    combined.entry.adaptive_delta_risk_sigma = 1;

    option.bids.front().price = option.asks.front().price = Grid(Premium(.15));
    (void)falling_iv.OnTick(refresh(now), held);
    (void)combined.OnTick(refresh(now), held);
    (void)delta_only.OnTick(refresh(now), held);
    option.bids.front().price = option.asks.front().price = Grid(Premium(.45));
    (void)rising_iv.OnTick(refresh(now), held);

    CHECK(falling_iv.exit_decision && falling_iv.exit_decision->pnl && falling_iv.exit_decision->pnl->iv_pnl > 0);
    CHECK(rising_iv.exit_decision && rising_iv.exit_decision->pnl && rising_iv.exit_decision->pnl->iv_pnl < 0);
    CHECK(delta_only.exit_decision && delta_only.exit_decision->pnl &&
          delta_only.exit_decision->pnl->iv_pnl == 0 && delta_only.exit_decision->delta_risk_cost > 0);
    CHECK(combined.exit_decision && combined.exit_decision->pnl && combined.exit_decision->forecast_rv);
    if (combined.exit_decision && combined.exit_decision->pnl && combined.exit_decision->forecast_rv) {
        const auto& score = *combined.exit_decision;
        const double years = combined.clock.TradingSeconds(now, score.remaining_seconds) /
                             combined.clock.AnnualTradingSeconds();
        CHECK(score.pnl->iv_pnl > 0 && std::abs(score.post_hedge_delta) > 0);
        CHECK(Near(score.delta_risk_cost,
                   std::abs(score.post_hedge_delta) * 100 * *score.forecast_rv * std::sqrt(years), 1e-9));
        CHECK(Near(score.ConservativeGain(), score.pnl->advantage() - score.delta_risk_cost, 1e-9));
    }
}

void TestAdaptivePortfolioMissingIv() {
    auto strategy = MakeStrategy();
    constexpr int date = 20260615;
    strategy.expiry_date = date;
    strategy.entry.entry_mode = te::EntryMode::ExpectedPnl;
    strategy.entry.entry_allocation = te::EntryAllocation::Portfolio;
    strategy.entry.exit_mode = te::ExitMode::HoldVsClose;
    strategy.entry.portfolio_adaptive_exit = true;
    strategy.entry.hedge_cost.enabled = true;
    strategy.entry.adaptive_exit_min_gain = .0001;
    strategy.entry.adaptive_exit_error_multiplier = 0;
    strategy.entry.adaptive_iv_forecast = true;
    strategy.entry.holding_seconds = 3600;
    te::SmileSettings settings;
    settings.approximation = "svi";
    settings.greeks_mode = "svi";
    strategy.InitializeSmile(settings);
    te::MarketTimeSettings clock;
    clock.open_minute = 9 * 60;
    clock.close_minute = 17 * 60;
    strategy.clock.Configure(clock);

    te::Book future, put;
    std::array<te::Book, 9> calls;
    std::vector<te::Leg> legs{{&future, kTick, te::LegKind::Future, date, 0},
                              {&put, kTick, te::LegKind::Put, date, 104}};
    for (int i = 0; i < 9; ++i) legs.push_back({&calls[i], kTick, te::LegKind::Call, date, 84. + 4 * i});
    const auto chain = te::BuildChain(legs, true);
    constexpr auto minute = 60 * te::kNanosecondsPerSecond;
    const auto start = strategy.clock.Expiry(20260309) + 12 * 60 * minute;
    const auto next_session_hour = strategy.clock.Expiry(20260310) + 10 * 60 * minute;
    const auto refresh = [&](int i, bool gap = false) {
        const auto now = start + i * minute;
        const double f = i < 80 && i % 2 != 0 ? 100.2 : 100;
        strategy.expiry = strategy.clock.Tenor(date, now);
        // After warmup lower IV so that a working reversion forecast has positive PnL.
        const te::RawSvi shape{i < 80 ? .007 : .0065, .015, -.3, .02, .14};
        const auto price = [&](te::OptionRight side, double k) {
            const double iv = shape.impliedVolatility(std::log(k / f), strategy.expiry);
            return te::PriceGreeks(side, {f, k, iv, strategy.expiry, 1}).price;
        };
        future = MakeBook(f, f);
        for (int j = 0; j < 9; ++j) {
            const double px = price(te::OptionRight::Call, 84 + 4 * j);
            calls[j] = MakeBook(px, px);
            calls[j].component_id = "C" + std::to_string(j);
            calls[j].bid_time_ns = calls[j].ask_time_ns = now;
        }
        // Keep the put mid and the preferred OTM call for SVI. Only the put bid
        // falls below intrinsic, so the two-sided IV filter rejects the quote.
        const double mid = price(te::OptionRight::Put, 104);
        put = gap ? MakeBook(3.99, 2 * mid - 3.99) : MakeBook(mid, mid);
        put.component_id = "P";
        future.bid_time_ns = future.ask_time_ns = put.bid_time_ns = put.ask_time_ns = now;
        return te::Market{chain, now};
    };
    for (int i = 0; i < 80; ++i) (void)strategy.OnTick(refresh(i), {});

    const te::Position held{.option = 1, .future = 1, .first_long_fill_ns = start + 79 * minute,
                            .option_legs = {{"P", 1}}};
    const auto check_hold = [&](const te::VolMisprice& slot, const te::Market& market, bool expect_iv_pnl) {
        CHECK(slot.exit_decision);
        if (!slot.exit_decision) return;
        const auto& d = *slot.exit_decision;
        CHECK(slot.portfolio_status == "hold" && d.reason == "hold_pnl");
        CHECK(d.forecast_rv && std::isfinite(*d.forecast_rv) && *d.forecast_rv > 0);
        CHECK(d.remaining_seconds == (next_session_hour - market.time_ns) / te::kNanosecondsPerSecond);
        CHECK(d.forecast_error_cost == 0 && std::isfinite(d.ConservativeGain()));
        CHECK(slot.entry.adaptive_exit_min_gain && d.ConservativeGain() > *slot.entry.adaptive_exit_min_gain);
        CHECK(d.pnl && (expect_iv_pnl ? d.pnl->iv_pnl > 0 : d.pnl->iv_pnl == 0));
    };
    const auto review = [&](te::VolMisprice& slot, const te::Market& market, bool gap) {
        const auto restricted = slot.restricted_ticks;
        const auto target = slot.OnTick(market, held);
        CHECK(target.option_orders.empty() && target.future == held.future);
        CHECK(slot.restricted_ticks == restricted && std::isfinite(slot.fair_vol) && slot.fair_vol > 0);
        const auto touch = te::OptionSpreadAt(put, kTick, market.time_ns, slot.svi_max_quote_age_ns);
        CHECK(touch.mid && Near(*touch.mid, 6.091, 1e-12));
        CHECK(touch.bid && te::ImpliedVol(te::OptionRight::Put, 100, 104, slot.expiry, *touch.bid).has_value() == !gap);
        const auto& filter = slot.svi_expiries.at(date).filters.at({104, te::OptionRight::Put});
        CHECK(filter.bid_time == market.time_ns && filter.usable == !gap && std::isfinite(filter.level));
        const auto quotes = slot.GammaQuotes(market);
        const auto q = std::ranges::find(quotes, &put, &te::GammaQuote::book);
        CHECK(q != quotes.end() && q->greeks.mode == "svi" && q->greeks.value && std::isfinite(q->iv));
        if (q != quotes.end() && q->greeks.value) {
            CHECK(std::isfinite(q->greeks.value->theta) && std::isfinite(q->greeks.value->vega) &&
                  q->greeks.value->vega > 0);
            CHECK(slot.hedge_greeks.value && slot.hedge_greeks.fallback == "none" &&
                  Near(slot.hedge_greeks.delta(), q->greeks.delta(), 1e-12) &&
                  Near(slot.hedge_greeks.gamma(), q->greeks.gamma(), 1e-12));
        }
        check_hold(slot, market, !gap);
    };
    review(strategy, refresh(80), false);
    const auto missing = refresh(81, true);
    const auto before_gap = strategy;
    auto control = before_gap;
    control.entry.adaptive_iv_forecast = false;
    review(strategy, missing, true);
    review(control, missing, true);
    const auto& gap = strategy.exit_decision;
    const auto& baseline = control.exit_decision;
    if (gap && gap->pnl && baseline && baseline->pnl) {
        CHECK(gap->forecast_rv == baseline->forecast_rv);
        CHECK(Near(gap->ConservativeGain(), baseline->ConservativeGain(), 1e-12));
        CHECK(Near(gap->pnl->option_exit_now, 2.101, 1e-12));
        CHECK(gap->pnl->option_exit_at_end == gap->pnl->option_exit_now);
    }

    auto higher_floor = before_gap;
    higher_floor.entry.adaptive_exit_min_gain = .22;
    const auto sale = higher_floor.OnTick(missing, held);
    CHECK(higher_floor.exit_decision && higher_floor.exit_decision->reason == "close_pnl" &&
          higher_floor.exit_decision->ConservativeGain() <= .22);
    CHECK(sale.option_orders.size() == 1 && sale.option_orders.front().book == &put &&
          sale.option_orders.front().quantity == -1 && sale.option_orders.front().reason == "close_pnl");

    // The call at the same strike keeps its own IV forecast. Both legs still contribute risk.
    const te::Position call{.option = 1, .first_long_fill_ns = held.first_long_fill_ns, .option_legs = {{"C5", 1}}};
    const te::Position pair{.option = 2, .first_long_fill_ns = held.first_long_fill_ns,
                            .option_legs = {{"C5", 1}, {"P", 1}}};
    auto call_only = before_gap;
    auto both = before_gap;
    both.qty = both.position_limit = 2;
    CHECK(call_only.OnTick(missing, call).option_orders.empty());
    CHECK(both.OnTick(missing, pair).option_orders.empty());
    check_hold(call_only, missing, true);
    check_hold(both, missing, true);
    if (call_only.exit_decision && call_only.exit_decision->pnl && both.exit_decision && both.exit_decision->pnl &&
        baseline && baseline->pnl) {
        const auto& c = *call_only.exit_decision->pnl;
        const auto& p = *baseline->pnl;
        const auto& total = *both.exit_decision->pnl;
        CHECK(Near(total.iv_pnl, c.iv_pnl, 1e-12));
        CHECK(Near(total.gamma_pnl, c.gamma_pnl + p.gamma_pnl, 1e-12));
        CHECK(Near(total.theta_cost, c.theta_cost + p.theta_cost, 1e-12));
        CHECK(Near(total.option_exit_now, c.option_exit_now + p.option_exit_now, 1e-12));
        CHECK(Near(total.option_exit_at_end, c.option_exit_at_end + p.option_exit_at_end, 1e-12));
    }

    const auto unavailable = [&](te::VolMisprice& slot) {
        CHECK(slot.OnTick(missing, held).option_orders.empty());
        CHECK(slot.exit_decision && slot.exit_decision->reason == "hold_forecast_unavailable" &&
              !slot.exit_decision->pnl);
    };
    auto no_greeks = before_gap;
    settings.greeks_mode = "market";
    no_greeks.InitializeSmile(settings);
    unavailable(no_greeks);
    auto no_mid = before_gap;
    put.ask_time_ns.reset();
    unavailable(no_mid);

    // Narrow the put spread enough to pass ordinary entry checks while its bid still has no IV.
    auto entry = before_gap;
    put.ask_time_ns = missing.time_ns;
    put.asks.front().price = Grid(4.01);
    (void)entry.OnTick(missing, {});
    const auto buy = std::ranges::find(entry.portfolio_decisions, &put, &te::VolMisprice::PortfolioDecision::buy);
    CHECK(buy != entry.portfolio_decisions.end() && buy->improvement > buy->buffer &&
          buy->result == "below_adaptive_entry_gain" && std::isnan(buy->adaptive_entry_gain));

    review(strategy, refresh(82), false);
}

void TestPortfolioExitOnInvalidSmile() {
    auto strategy = MakeStrategy();
    strategy.strike = 0;
    strategy.expiry_date = 20260615;
    strategy.entry.entry_mode = te::EntryMode::ExpectedPnl;
    strategy.entry.entry_allocation = te::EntryAllocation::Portfolio;
    strategy.entry.holding_seconds = 3600;
    strategy.entry.hedge_cost.enabled = false;
    strategy.allow_reduce_on_invalid_smile = false;
    strategy.hedge_band = 100;
    strategy.ioc_timing = te::IocTiming::ForFeed(100'000'000, 30'000'000);
    auto future = MakeBook(100, 100);
    auto held_option = MakeBook(Premium(.20), Premium(.20));
    held_option.component_id = "A";
    auto bad_option = MakeBook(20, 20);
    bad_option.component_id = "B";
    const std::array<te::Leg, 3> legs{{
        {&future, kTick, te::LegKind::Future, 20260615, 0},
        {&held_option, kTick, te::LegKind::Call, 20260615, 100},
        {&bad_option, kTick, te::LegKind::Call, 20260615, 105},
    }};
    const auto chain = te::BuildChain(legs, true);
    const auto deadline = strategy.CloseDeadline(20260615, 20260615);
    constexpr auto hour = 3'600 * te::kNanosecondsPerSecond;
    const auto refresh = [&](std::uint64_t now, bool invalid) {
        for (auto* book : {&future, &held_option, &bad_option}) book->bid_time_ns = book->ask_time_ns = now;
        if (!invalid) bad_option.ask_time_ns.reset();
    };
    const auto is_sale = [&](const te::Target& target, std::string_view reason) {
        return target.option_orders.size() == 1 && target.option_orders.front().book == &held_option &&
               target.option_orders.front().quantity == -1 && target.option_orders.front().reason == reason;
    };

    for (const auto exit : {te::ExitMode::IvGap, te::ExitMode::HoldVsClose}) {
        for (bool signal_persists : {false, true}) {
            auto episode = strategy;
            episode.entry.exit_mode = exit;
            episode.fair_vol = .05;
            const auto now = deadline - 2 * hour;
            const te::Position filled{.option = 1, .first_long_fill_ns = now - 1,
                .entry_horizon = te::EntryHorizon{hour, deadline}, .option_legs = {{"A", 1}}};
            refresh(now, true);
            CHECK(episode.OnTick({chain, now}, filled).option_orders.empty());
            CHECK(episode.restricted_ticks == 1);
            if (!signal_persists) episode.fair_vol = .50;
            refresh(now + 1, false);
            const auto result = episode.OnTick({chain, now + 1}, filled);
            CHECK(episode.restricted_ticks == 1);
            if (signal_persists) {
                CHECK(is_sale(result, exit == te::ExitMode::IvGap ? "close_iv_gap" : "close_pnl"));
            } else {
                if (!result.option_orders.empty()) {
                    std::cerr << "stale voluntary exit reason=" << result.option_orders.front().reason << '\n';
                }
                CHECK(result.option_orders.empty());
            }
        }
        auto episode = strategy;
        episode.entry.exit_mode = exit;
        episode.fair_vol = .50;
        const te::Position filled{.option = 1, .first_long_fill_ns = deadline - hour,
            .entry_horizon = te::EntryHorizon{hour, deadline}, .option_legs = {{"A", 1}}};
        refresh(deadline, true);
        CHECK(episode.OnTick({chain, deadline}, filled).option_orders.empty());
        refresh(deadline + 1, false);
        CHECK(is_sale(episode.OnTick({chain, deadline + 1}, filled), "close_deadline"));
    }
}

}  // namespace

int main() {
    TestRichTightBookSells();
    TestWideBookDoesNotTrade();
    TestGapInsideBandExits();
    TestHoldsBetweenThresholds();
    TestDeltaHedge();
    TestZeroBandFollowsGamma();
    TestHedgeSpreadModes();
    TestFuturePositionStays();
    TestGapDoesNotDiluteRv();
    TestRollingRvEvictsOldReturns();
    TestRollingRvAfterUnequalJumps();
    TestKalmanUsesElapsedTimeAndNewOptionQuotes();
    TestKalmanObservationVarianceFloor();
    TestEntryResidualLimit();
    TestEntryRelativeResidualLimit();
    TestIvGapShortOnlyAndScheduledLiquidation();
    TestEachStrikeBidAskMidVol();
    TestObservationNoise();
    TestProcessNoiseFormula();
    TestProcessNoise();
    TestFilterInit();
    TestPredict();
    TestCorrect();
    TestGammaPnlControl();
    TestSplineHedgesWhenAllOptionsStale();
    TestSplineCloseWithStaleFuture();
    TestExpiryRebind();
    TestFlattenHedgeAfterOptionFill();
    TestProtectiveHedgeAfterPartialCloseFill();
    TestFlatOptionHedgeGates();
    TestGapFlipWaitsForFlatHedge();
    TestExitPnLArithmetic();
    TestHoldVsCloseOverridesGap();
    TestHoldVsCloseHedgeCosts();
    TestHoldVsCloseFillClock();
    TestHoldVsCloseExpiryDeadline();
    TestEntryAndExitAroundLastTrade();
    TestExpiredQuoteDoesNotReuseIv();
    TestInitialHedgeAgainstOrder();
    TestForecastRebalanceAgainstOrder();
    TestHedgePointValues();
    TestExpectedPnlEntry();
    TestExpectedPnlEntryFilters();
    TestStagedLongEntry();
    TestSameSourceEntryRetries();
    TestPortfolioRebalance();
    TestPortfolioRollingExit();
    TestPortfolioAdaptiveExit();
    TestAdaptivePortfolioOptionSession();
    TestAdaptivePortfolioIvAndDeltaRisk();
    TestAdaptivePortfolioMissingIv();
    TestPortfolioExitOnInvalidSmile();
    TestFlatScanPicksRicherStrike();
    TestOpenPositionDoesNotSwitchStrike();
    TestIocUsesTheSelectedMaturity();
    TestPendingGapExitKeepsItsContract();
    TestGapReversalDrainsBothLegsBeforeReentry();
    TestMissingBookKeepsPosition();
    TestSmileRestrictsNewExposure(true);
    TestSmileRestrictsNewExposure(false);
    TestPutSmileRestrictsEntries();
    TestGammaDuringWarmup();
    TestEntryWithOnlySmileIv();
    TestSviStream();
    if (g_failures != 0) {
        std::cerr << g_failures << " check(s) failed\n";
        return 1;
    }
    std::cout << "ok\n";
    return 0;
}
