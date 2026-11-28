#include "strategy/vol_misprice.hpp"

#include "book/book.hpp"

#include <algorithm>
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

double PremiumAt(te::OptionRight right, double strike, double vol) {
    const te::Black76 spec{.forward = 100, .strike = strike, .vol = vol, .expiry = 1, .discount = 1};
    return te::PriceGreeks(right, spec).price;
}

void TestEachStrikeBidAskMidVol() {
    te::VolMisprice strategy = MakeStrategy();
    strategy.expiry_date = 20260615;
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
    te::Market market;
    market.chain = te::BuildChain(legs);
    market.time_ns = 1;
    (void)strategy.OnTick(market, {});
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
    te::Market wide_market;
    wide_market.chain = te::BuildChain(wide_legs);
    wide_market.time_ns = 1;
    (void)strategy.OnTick(wide_market, {});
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
    te::Market bad_market;
    bad_market.chain = te::BuildChain(bad_legs);
    bad_market.time_ns = 1;
    (void)strategy.OnTick(bad_market, {});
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
    te::VolMisprice strategy = MakeStrategy();
    strategy.expiry_date = 20260615;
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
    te::Market market;
    market.chain = te::BuildChain(legs);
    market.time_ns = 1;
    (void)strategy.OnTick(market, {});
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
    TestEachStrikeBidAskMidVol();
    TestObservationNoise();
    TestMissingBookKeepsPosition();
    if (g_failures != 0) {
        std::cerr << g_failures << " check(s) failed\n";
        return 1;
    }
    std::cout << "ok\n";
    return 0;
}
