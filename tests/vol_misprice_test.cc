#include "strategy/vol_misprice.hpp"

#include "book/book.hpp"

#include <cmath>
#include <iostream>

namespace {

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

te::Market MakeMarket(const te::Book& future, const te::Book& option, double future_tick = kTick) {
    const te::Leg legs[] = {
        {&future, future_tick, te::LegKind::Future, 20260615, 0},
        {&option, kTick, te::LegKind::Call, 20260615, 100},
    };
    te::Market market;
    market.chain = te::BuildChain(legs);
    return market;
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
    const double r = 0.20 / std::sqrt(strategy.bars_per_year);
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
        te::Market market = MakeMarket(future, option, 1e-6);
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
    te::Market market = MakeMarket(future, option);
    market.chain.spot = &spot;
    market.chain.spot_tick = kTick;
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
    te::Market market = MakeMarket(future, option);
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
    te::Market market = MakeMarket(future, option);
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
    te::Market market = MakeMarket(future, option);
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
    te::Market market = MakeMarket(future, option);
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
    CHECK(Near(target.future, -delta, 1e-9));
}

void TestFuturePositionStays() {
    te::VolMisprice strategy = MakeStrategy();
    const std::uint64_t now = WarmRv(strategy);
    strategy.filter.level = 0.206;
    const te::Book future = MakeBook(100, 100);
    const te::Book option = MakeBook(Premium(0.205), Premium(0.207));
    te::Market market = MakeMarket(future, option);
    market.time_ns = now;
    const te::Position position{.option = 1, .future = -0.4};
    const te::Target target = strategy.OnTick(market, position);
    CHECK(target.option == 1);
    CHECK(Near(target.future, -0.4, 1e-15));
}

void TestGapAccumulates() {
    te::VolMisprice strategy = MakeStrategy();
    const std::uint64_t now = WarmRv(strategy);
    const double before = strategy.fair_vol;
    const te::Book future = MakeBook(100, 100);
    te::Book option;
    option.bids.push_back({Grid(1), 1});
    te::Market market = MakeMarket(future, option);
    market.time_ns = now + 5 * strategy.bar_ns;
    (void)strategy.OnTick(market, {});
    CHECK(strategy.fair_vol > 0.0);
    CHECK(strategy.fair_vol < before);
}

void TestMissingBookKeepsPosition() {
    te::VolMisprice strategy = MakeStrategy();
    const std::uint64_t now = WarmRv(strategy);
    const te::Book future = MakeBook(100, 100);
    te::Book option;
    option.bids.push_back({Grid(1), 1});
    te::Market market = MakeMarket(future, option);
    market.time_ns = now;
    const te::Position position{.option = 1, .future = -0.4};
    const te::Target target = strategy.OnTick(market, position);
    CHECK(!strategy.quoted());
    CHECK(target.option == 1);
    CHECK(Near(target.future, -0.4, 1e-15));
    CHECK(Near(strategy.filter.level, 0.20, 1e-4));
}

}  // namespace

int main() {
    TestRichTightBookSells();
    TestWideBookDoesNotTrade();
    TestGapInsideBandExits();
    TestHoldsBetweenThresholds();
    TestDeltaHedge();
    TestFuturePositionStays();
    TestGapAccumulates();
    TestMissingBookKeepsPosition();
    if (g_failures != 0) {
        std::cerr << g_failures << " check(s) failed\n";
        return 1;
    }
    std::cout << "ok\n";
    return 0;
}
