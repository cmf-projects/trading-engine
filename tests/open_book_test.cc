#include "strategy/gamma_scalping/gamma_score.hpp"
#include "strategy/gamma_scalping/open_book.hpp"

#include <cmath>
#include <fstream>
#include <iostream>
#include <iterator>
#include <string>

namespace {

int g_failures = 0;

void Check(bool cond, const char* expr, int line) {
    if (!cond) {
        std::cerr << "FAIL " << line << ": " << expr << "\n";
        ++g_failures;
    }
}

#define CHECK(cond) Check(static_cast<bool>(cond), #cond, __LINE__)

te::OpenConfig Config() {
    te::OpenConfig config;
    config.lot = *te::MakeLotRules(1, 1);
    config.opening_delta_limit = 0.5;
    config.active_delta_limit = 0.5;
    config.open_timeout_s = 10;
    config.min_rv_margin = 0.01;
    config.cancel_supported = true;
    config.fill_dump.clear();
    return config;
}

te::OpenIntent Book(double qty, double delta) {
    te::OpenIntent intent;
    intent.valid = true;
    intent.conservative_pnl = 100;
    intent.conservative_rv = 0.40;
    intent.break_even_rv = 0.30;
    intent.risk_ok = true;
    intent.forecast_fresh = true;
    intent.forecast_time_ns = 1'000;
    intent.future_bid = 99;
    intent.future_ask = 101;
    te::OpenLeg leg;
    leg.instrument_id = 1;
    leg.component_id = "C100";
    leg.target_qty = qty;
    leg.delta_in_futures = delta;
    leg.ask_qty = 10;
    leg.ask_price = 3;
    leg.bid_price = 2.8;
    leg.quote_time_ns = 1'000;
    intent.legs.push_back(leg);
    return intent;
}

te::OpenReport Fill(std::uint64_t id, std::uint64_t qty, std::uint64_t leaves, std::uint64_t key) {
    te::OpenReport report;
    report.order_id = id;
    report.kind = te::OpenReportKind::Fill;
    report.qty = qty;
    report.leaves = leaves;
    report.price = 3;
    report.fee = 0.25;
    report.exec_key = key;
    report.time_ns = 2'000;
    return report;
}

const te::OpenCommand* FutureOrder(const te::OpenStep& step) {
    for (const te::OpenCommand& order : step.orders) {
        if (!order.option && !order.cancel) {
            return &order;
        }
    }
    return nullptr;
}

void TestFullOpen() {
    te::OpenBook book(Config());
    const te::OpenStep entered = book.TryEnter(Book(2, 0), 1'000);
    CHECK(entered.state == te::OpenState::Opening);
    CHECK(entered.orders.size() == 1);
    CHECK(entered.orders[0].qty == 2);
    CHECK(entered.orders[0].sign == 1);
    CHECK(book.pending_qty(1) == 2);
    CHECK(book.actual_qty(1) == 0);
    const te::OpenStep again = book.OnMarket({});
    CHECK(again.orders.empty());
    const te::OpenStep done = book.OnReport(Fill(entered.orders[0].client_order_id, 2, 0, 1));
    CHECK(done.state == te::OpenState::Active);
    CHECK(book.actual_qty(1) == 2);
    CHECK(book.pending_qty(1) == 0);
    CHECK(book.opened_at_ns() == 2'000);
    CHECK(book.fills().size() == 1);
    CHECK(book.fills()[0].fee == 0.25);
}

void TestPartialDelayAndOrder() {
    te::OpenConfig config = Config();
    te::OpenBook book(config);
    te::OpenIntent intent = Book(2, 0);
    te::OpenLeg second = intent.legs[0];
    second.instrument_id = 2;
    second.component_id = "P100";
    intent.legs.push_back(second);
    const te::OpenStep entered = book.TryEnter(intent, 1'000);
    CHECK(entered.orders.size() == 2);
    const std::uint64_t first = entered.orders[0].client_order_id;
    const std::uint64_t second_id = entered.orders[1].client_order_id;
    te::OpenMarket market;
    market.time_ns = 1'500;
    CHECK(book.OnMarket(market).orders.empty());
    te::OpenReport late = Fill(second_id, 1, 1, 7);
    late.time_ns = 5'000;
    const te::OpenStep partial = book.OnReport(late);
    CHECK(partial.state == te::OpenState::Opening);
    CHECK(book.actual_qty(2) == 1);
    CHECK(book.pending_qty(2) == 1);
    CHECK(book.actual_qty(1) == 0);
    const te::OpenStep rest = book.OnReport(Fill(first, 2, 0, 8));
    CHECK(rest.state == te::OpenState::Opening);
    CHECK(book.actual_qty(1) == 2);
    const te::OpenStep tail = book.OnReport(Fill(second_id, 1, 0, 9));
    CHECK(tail.state == te::OpenState::Active);
    CHECK(book.actual_qty(2) == 2);
}

void TestDuplicateFillAndNoResend() {
    te::OpenBook book(Config());
    const te::OpenStep entered = book.TryEnter(Book(2, 0), 1'000);
    const te::OpenReport fill = Fill(entered.orders[0].client_order_id, 1, 1, 3);
    CHECK(book.OnReport(fill).state == te::OpenState::Opening);
    CHECK(book.actual_qty(1) == 1);
    CHECK(book.OnReport(fill).orders.empty());
    CHECK(book.actual_qty(1) == 1);
    CHECK(book.fills().size() == 1);
    CHECK(book.OnMarket({}).orders.empty());
    CHECK(book.pending_qty(1) == 1);
}

void TestHedgePartialAndPendingFuture() {
    te::OpenBook book(Config());
    const te::OpenStep entered = book.TryEnter(Book(4, 1), 1'000);
    const te::OpenStep hedged = book.OnReport(Fill(entered.orders[0].client_order_id, 2, 2, 1));
    CHECK(hedged.state == te::OpenState::Opening);
    const te::OpenCommand* hedge = FutureOrder(hedged);
    CHECK(hedge != nullptr);
    CHECK(hedge->sign == -1);
    CHECK(hedge->qty == 2);
    CHECK(book.actual_qty(1) == 2);
    CHECK(book.pending_future() == -2);
    CHECK(book.OnMarket({}).orders.empty());
    te::OpenReport future_fill = Fill(hedge->client_order_id, 2, 0, 2);
    future_fill.price = 99;
    CHECK(book.OnReport(future_fill).state == te::OpenState::Opening);
    CHECK(book.actual_future() == -2);
    CHECK(std::abs(book.actual_net_delta()) < 0.2);
}

void TestDeteriorationTimeoutCancelRejectAndLateFill() {
    te::OpenConfig config = Config();
    config.open_timeout_s = 10;
    te::OpenBook book(config);
    const te::OpenStep entered = book.TryEnter(Book(4, 0), 1'000'000'000ULL);
    CHECK(entered.orders.size() == 1);
    const std::uint64_t id = entered.orders[0].client_order_id;
    te::OpenReport reject;
    reject.order_id = id;
    reject.kind = te::OpenReportKind::Reject;
    reject.exec_key = 1;
    reject.time_ns = 1'000'000'000ULL;
    const te::OpenStep rejected = book.OnReport(reject);
    CHECK(book.actual_qty(1) == 0);
    CHECK(book.pending_qty(1) == 4);
    CHECK(rejected.state == te::OpenState::Opening);
    CHECK(rejected.orders.size() == 1);
    CHECK(rejected.orders[0].qty == 4);

    te::OpenMarket bad;
    bad.time_ns = 2'000'000'000ULL;
    bad.economics_ok = false;
    const te::OpenStep aborted = book.OnMarket(bad);
    CHECK(aborted.state == te::OpenState::Aborting);
    CHECK(aborted.abort == te::AbortCause::Economics);
    CHECK(!aborted.orders.empty());
    CHECK(aborted.orders[0].cancel);
    const std::uint64_t live = aborted.orders[0].client_order_id;
    te::OpenReport late = Fill(live, 2, 0, 9);
    late.time_ns = 2'000'000'000ULL;
    const te::OpenStep after = book.OnReport(late);
    CHECK(book.actual_qty(1) == 2);
    bool selling = false;
    for (const te::OpenCommand& order : after.orders) {
        if (order.option && order.sign < 0) {
            selling = true;
            CHECK(order.qty == 2);
        }
    }
    CHECK(selling);

    te::OpenBook timed(config);
    CHECK(timed.TryEnter(Book(2, 0), 0).state == te::OpenState::Opening);
    te::OpenMarket later;
    later.time_ns = 11ULL * 1000000000ULL;
    const te::OpenStep timeout = timed.OnMarket(later);
    CHECK(timeout.state == te::OpenState::Aborting);
    CHECK(timeout.abort == te::AbortCause::Timeout);
}

void TestActiveAfterHedge() {
    te::OpenBook book(Config());
    const te::OpenStep entered = book.TryEnter(Book(2, 1), 1'000);
    const te::OpenStep hedged = book.OnReport(Fill(entered.orders[0].client_order_id, 2, 0, 1));
    CHECK(hedged.state == te::OpenState::Hedging);
    const te::OpenCommand* hedge = FutureOrder(hedged);
    CHECK(hedge != nullptr);
    te::OpenReport future_fill = Fill(hedge->client_order_id, hedge->qty, 0, 2);
    const te::OpenStep active = book.OnReport(future_fill);
    CHECK(active.state == te::OpenState::Active);
    CHECK(book.TryEnter(Book(2, 0), 3'000).block == te::EntryBlock::NotIdle);
}

void TestEntryBlocksAndFrozenTarget() {
    te::OpenBook book(Config());
    te::OpenIntent weak = Book(2, 0);
    weak.conservative_pnl = 0;
    CHECK(book.TryEnter(weak, 1'000).block == te::EntryBlock::Pnl);
    weak.conservative_pnl = 100;
    weak.conservative_rv = 0.30;
    CHECK(book.TryEnter(weak, 1'000).block == te::EntryBlock::RvEdge);
    weak.conservative_rv = 0.40;
    weak.risk_ok = false;
    CHECK(book.TryEnter(weak, 1'000).block == te::EntryBlock::Risk);
    weak.risk_ok = true;
    weak.legs[0].ask_qty = 1;
    CHECK(book.TryEnter(weak, 1'000).block == te::EntryBlock::Liquidity);
    CHECK(book.state() == te::OpenState::Idle);
    const te::OpenStep entered = book.TryEnter(Book(2, 0), 1'000);
    CHECK(entered.block == te::EntryBlock::Ok);
    te::OpenIntent other = Book(9, 0);
    CHECK(book.TryEnter(other, 1'100).block == te::EntryBlock::NotIdle);
    CHECK(book.target_qty(1) == 2);
}

bool Near(double left, double right) { return std::abs(left - right) <= 1e-8; }

te::OpenConfig LiveConfig() {
    te::OpenConfig config = Config();
    config.threshold_multiplier = 1;
    return config;
}

te::OpenIntent LiveIntent(double qty, double delta, double gamma = 10) {
    te::OpenIntent intent = Book(qty, delta);
    intent.expected_pnl = 12;
    intent.entry_iv = 0.20;
    intent.future_bid = 100;
    intent.future_ask = 100.2;
    intent.legs[0].gamma_in_futures = gamma;
    intent.legs[0].bid_price = 3;
    intent.legs[0].ask_price = 3;
    return intent;
}

te::OpenMarket LiveMarket(std::uint64_t time_ns) {
    te::OpenMarket market;
    market.time_ns = time_ns;
    market.future_bid = 100;
    market.future_ask = 100.2;
    market.option_bid = 3;
    market.option_ask = 3;
    market.quotes_ok = true;
    market.risk_ok = true;
    market.economics_ok = true;
    market.liquidity_ok = true;
    market.forecast_fresh = true;
    return market;
}

te::OpenStep Enter(te::OpenBook& book, const te::OpenIntent& intent, double price = 3, double fee = 0) {
    const te::OpenStep entered = book.TryEnter(intent, 1'000);
    CHECK(entered.orders.size() == 1);
    te::OpenReport fill = Fill(entered.orders[0].client_order_id, entered.orders[0].qty, 0, 11);
    fill.price = price;
    fill.fee = fee;
    fill.time_ns = 2'000;
    return book.OnReport(fill);
}

te::OpenStep FillOrder(te::OpenBook& book, const te::OpenCommand& order, double price, std::uint64_t key, std::uint64_t qty = 0,
                       std::uint64_t leaves = 0, std::uint64_t time_ns = 8'000) {
    te::OpenReport fill = Fill(order.client_order_id, qty == 0 ? order.qty : qty, leaves, key);
    fill.price = price;
    fill.fee = 0;
    fill.time_ns = time_ns;
    return book.OnReport(fill);
}

const te::OpenCommand* OptionSell(const te::OpenStep& step) {
    for (const te::OpenCommand& order : step.orders) {
        if (order.option && order.sign < 0 && !order.cancel) {
            return &order;
        }
    }
    return nullptr;
}

void TestFuturesUpAndDown() {
    te::OpenBook up(LiveConfig());
    CHECK(Enter(up, LiveIntent(1, 0)).state == te::OpenState::Active);
    te::OpenMarket rose = LiveMarket(3'000);
    rose.has_delta = true;
    rose.delta_instrument = 1;
    rose.delta_in_futures = 3;
    const te::OpenStep sold = up.OnMarket(rose);
    const te::OpenCommand* sell = FutureOrder(sold);
    CHECK(sell != nullptr);
    CHECK(sell->sign == -1);
    CHECK(sell->qty == 3);
    CHECK(sell->price == 100);

    te::OpenBook down(LiveConfig());
    CHECK(Enter(down, LiveIntent(1, 0)).state == te::OpenState::Active);
    te::OpenMarket fell = LiveMarket(3'000);
    fell.has_delta = true;
    fell.delta_instrument = 1;
    fell.delta_in_futures = -3;
    const te::OpenStep bought = down.OnMarket(fell);
    const te::OpenCommand* buy = FutureOrder(bought);
    CHECK(buy != nullptr);
    CHECK(buy->sign == 1);
    CHECK(buy->qty == 3);
    CHECK(buy->price == 100.2);
}

void TestThresholdRoundingAndNoSecondOrder() {
    te::OpenConfig config = LiveConfig();
    config.futures_slippage = 0.05;
    config.futures_fee_per_contract = 1;
    config.futures_multiplier = 10;
    te::OpenBook book(config);
    CHECK(Enter(book, LiveIntent(1, 0)).state == te::OpenState::Active);
    // unit = 0.1 + 0.05 + 1/10 = 0.25; threshold = 2 * 1 * 0.25 * 10 = 5
    te::OpenMarket below = LiveMarket(3'000);
    below.has_delta = true;
    below.delta_instrument = 1;
    below.delta_in_futures = 4.9;
    CHECK(book.OnMarket(below).orders.empty());
    CHECK(Near(book.delta_threshold(), 5));

    te::OpenMarket cross = below;
    cross.time_ns = 4'000;
    cross.delta_in_futures = 2.4;
    CHECK(book.OnMarket(cross).orders.empty());

    cross.delta_in_futures = 5.4;
    const te::OpenStep crossed = book.OnMarket(cross);
    const te::OpenCommand* hedge = FutureOrder(crossed);
    CHECK(hedge != nullptr);
    CHECK(hedge->sign == -1);
    CHECK(hedge->qty == 5);
    CHECK(book.OnMarket(cross).orders.empty());
    CHECK(book.pending_future() == -5);

    te::OpenConfig floored = LiveConfig();
    floored.min_delta_threshold = 3;
    te::OpenBook wide(floored);
    CHECK(Enter(wide, LiveIntent(1, 0)).state == te::OpenState::Active);
    te::OpenMarket mid = LiveMarket(3'000);
    mid.has_delta = true;
    mid.delta_instrument = 1;
    mid.delta_in_futures = 2.5;
    CHECK(wide.OnMarket(mid).orders.empty());
    CHECK(Near(wide.delta_threshold(), 3));
    mid.delta_in_futures = 3.4;
    const te::OpenStep rounded_step = wide.OnMarket(mid);
    const te::OpenCommand* rounded = FutureOrder(rounded_step);
    CHECK(rounded != nullptr);
    CHECK(rounded->qty == 3);
}

void TestFuturesPnlBuySellReverse() {
    te::OpenBook book(LiveConfig());
    CHECK(Enter(book, LiveIntent(1, 0)).state == te::OpenState::Active);
    te::OpenMarket market = LiveMarket(3'000);
    market.has_delta = true;
    market.delta_instrument = 1;
    market.delta_in_futures = 3;
    const te::OpenStep sold = book.OnMarket(market);
    const te::OpenCommand* sell = FutureOrder(sold);
    CHECK(sell != nullptr);
    CHECK(FillOrder(book, *sell, 100, 21).state == te::OpenState::Active);
    CHECK(book.actual_future() == -3);
    CHECK(Near(book.pnl().realized_futures, 0));
    CHECK(Near(book.pnl().unrealized_futures, -0.3));

    market.time_ns = 4'000;
    market.delta_in_futures = -1;
    const te::OpenStep bought = book.OnMarket(market);
    const te::OpenCommand* buy = FutureOrder(bought);
    CHECK(buy != nullptr);
    CHECK(buy->sign == 1);
    CHECK(buy->qty == 4);
    CHECK(FillOrder(book, *buy, 100.2, 22).state == te::OpenState::Active);
    CHECK(book.actual_future() == 1);
    CHECK(Near(book.pnl().realized_futures, -0.6));
    CHECK(Near(book.pnl().unrealized_futures, -0.1));

    market.time_ns = 5'000;
    market.delta_in_futures = 4;
    const te::OpenStep resold = book.OnMarket(market);
    const te::OpenCommand* resell = FutureOrder(resold);
    CHECK(resell != nullptr);
    CHECK(resell->sign == -1);
    CHECK(resell->qty == 5);
    CHECK(FillOrder(book, *resell, 100, 23).state == te::OpenState::Active);
    CHECK(book.actual_future() == -4);
    CHECK(Near(book.pnl().realized_futures, -0.8));
    CHECK(Near(book.pnl().unrealized_futures, -0.4));
    CHECK(book.pnl().hedge_count == 3);
    CHECK(Near(book.pnl().hedge_turnover, 12));
    const te::BookPnl pnl = book.pnl();
    CHECK(Near(pnl.net, pnl.realized_option + pnl.unrealized_option + pnl.realized_futures + pnl.unrealized_futures - pnl.fees));
}

void TestNoDoubleCountedCosts() {
    te::OpenConfig config = LiveConfig();
    config.close_fee_per_contract = 0.1;
    te::OpenBook book(config);
    te::OpenIntent intent = LiveIntent(1, 0);
    intent.legs[0].bid_price = 2.8;
    intent.legs[0].ask_price = 3.2;
    CHECK(Enter(book, intent, 3.2, 0.25).state == te::OpenState::Active);
    const te::BookPnl pnl = book.pnl();
    CHECK(Near(pnl.unrealized_option, -0.2));
    CHECK(Near(pnl.fees, 0.25));
    CHECK(Near(pnl.net, -0.45));
    CHECK(Near(pnl.liquidation, -0.75));
    CHECK(pnl.liquidation < pnl.net);
}

void TestDecomposition() {
    te::OpenBook book(LiveConfig());
    te::OpenIntent intent = LiveIntent(1, 0);
    intent.legs[0].theta = -te::kSecondsPerYear;
    intent.legs[0].vega = 100;
    CHECK(Enter(book, intent).state == te::OpenState::Active);

    te::OpenMarket base = LiveMarket(3'000);
    base.forward = 100;
    base.iv = 0.20;
    base.has_delta = true;
    base.delta_instrument = 1;
    base.delta_in_futures = 0.5;
    CHECK(book.OnMarket(base).orders.empty());
    CHECK(book.parts().delta == 0);

    te::OpenMarket moved = base;
    moved.time_ns = 3'000;
    moved.forward = 101;
    moved.option_bid = 8.5;
    moved.option_ask = 8.5;
    CHECK(book.OnMarket(moved).orders.empty());
    CHECK(Near(book.parts().delta, 0.5));
    CHECK(Near(book.parts().gamma, 5));
    CHECK(Near(book.parts().unexplained, 0));

    te::OpenMarket later = moved;
    later.time_ns = 3'000 + 1'000'000'000ULL;
    later.option_bid = 7.5;
    later.option_ask = 7.5;
    CHECK(book.OnMarket(later).orders.empty());
    CHECK(Near(book.parts().theta, -1));

    te::OpenMarket vol = later;
    vol.time_ns = later.time_ns;
    vol.iv = 0.21;
    vol.option_bid = 8.5;
    vol.option_ask = 8.5;
    CHECK(book.OnMarket(vol).orders.empty());
    CHECK(Near(book.parts().vega, 1));
    CHECK(Near(book.parts().vanna, 0));
    CHECK(Near(book.parts().volga, 0));

    te::OpenMarket gap = vol;
    gap.time_ns = vol.time_ns;
    gap.forward = 102;
    CHECK(book.OnMarket(gap).orders.empty());
    CHECK(Near(book.parts().unexplained, -5.5));

    te::OpenBook vanna_book(LiveConfig());
    te::OpenIntent vanna_intent = LiveIntent(1, 0, 0);
    vanna_intent.legs[0].vanna = 200;
    CHECK(Enter(vanna_book, vanna_intent).state == te::OpenState::Active);
    te::OpenMarket vanna_base = LiveMarket(3'000);
    vanna_base.forward = 100;
    vanna_base.iv = 0.20;
    CHECK(vanna_book.OnMarket(vanna_base).orders.empty());
    te::OpenMarket vanna_move = vanna_base;
    vanna_move.time_ns = 3'000;
    vanna_move.forward = 101;
    vanna_move.iv = 0.21;
    vanna_move.option_bid = 5;
    vanna_move.option_ask = 5;
    CHECK(vanna_book.OnMarket(vanna_move).orders.empty());
    CHECK(Near(vanna_book.parts().vanna, 2));
    CHECK(Near(vanna_book.parts().unexplained, 0));

    te::OpenBook volga_book(LiveConfig());
    te::OpenIntent volga_intent = LiveIntent(1, 0, 0);
    volga_intent.legs[0].volga = 1000;
    CHECK(Enter(volga_book, volga_intent).state == te::OpenState::Active);
    te::OpenMarket volga_base = LiveMarket(3'000);
    volga_base.forward = 100;
    volga_base.iv = 0.20;
    CHECK(volga_book.OnMarket(volga_base).orders.empty());
    te::OpenMarket volga_move = volga_base;
    volga_move.time_ns = 3'000;
    volga_move.iv = 0.22;
    volga_move.option_bid = 3.2;
    volga_move.option_ask = 3.2;
    CHECK(volga_book.OnMarket(volga_move).orders.empty());
    CHECK(Near(volga_book.parts().volga, 0.2));
    CHECK(Near(volga_book.parts().unexplained, 0));
}

void TestFuturesComponent() {
    te::OpenBook book(LiveConfig());
    CHECK(Enter(book, LiveIntent(1, 0)).state == te::OpenState::Active);
    te::OpenMarket base = LiveMarket(3'000);
    base.forward = 100;
    base.has_delta = true;
    base.delta_instrument = 1;
    base.delta_in_futures = 3;
    const te::OpenStep armed = book.OnMarket(base);
    const te::OpenCommand* sell = FutureOrder(armed);
    CHECK(sell != nullptr);
    CHECK(FillOrder(book, *sell, 100.1, 31, 0, 0, 3'500).state == te::OpenState::Active);

    te::OpenMarket moved = base;
    moved.time_ns = 4'000;
    moved.forward = 101;
    moved.future_bid = 101;
    moved.future_ask = 101.2;
    moved.option_bid = 11;
    moved.option_ask = 11;
    CHECK(book.OnMarket(moved).orders.empty());
    CHECK(Near(book.parts().futures, -3));
    CHECK(Near(book.parts().delta, 3));
    CHECK(Near(book.parts().gamma, 5));
    CHECK(Near(book.parts().unexplained, 0));
}

te::OpenBook ActiveBook(te::OpenConfig config) {
    te::OpenBook book(config);
    CHECK(Enter(book, LiveIntent(1, 0)).state == te::OpenState::Active);
    return book;
}

void TestExitConditions() {
    const std::uint64_t later = 2'000 + 10'000'000'000ULL;

    te::OpenConfig horizon = LiveConfig();
    horizon.exit_horizon = true;
    horizon.horizon_s = 10;
    te::OpenBook horizon_book = ActiveBook(horizon);
    te::OpenMarket early = LiveMarket(3'000);
    CHECK(horizon_book.OnMarket(early).state == te::OpenState::Active);
    te::OpenMarket due = LiveMarket(later);
    due.forward = 100;
    due.iv = 0.25;
    due.realized_rv = 0.33;
    const te::OpenStep closing = horizon_book.OnMarket(due);
    CHECK(closing.state == te::OpenState::Closing);
    CHECK(closing.close == te::CloseReason::Horizon);
    const te::OpenCommand* sell = OptionSell(closing);
    CHECK(sell != nullptr);
    CHECK(sell->qty == 1);
    const te::OpenStep done = FillOrder(horizon_book, *sell, 3, 41, 0, 0, later + 1);
    CHECK(done.state == te::OpenState::Idle);
    CHECK(horizon_book.actual_qty(1) == 0);
    CHECK(horizon_book.actual_future() == 0);
    CHECK(horizon_book.pending_qty(1) == 0);
    CHECK(horizon_book.closed().set);
    CHECK(horizon_book.closed().reason == te::CloseReason::Horizon);
    CHECK(Near(horizon_book.closed().entry_expected_pnl, 12));
    CHECK(Near(horizon_book.closed().entry_conservative_pnl, 100));
    CHECK(Near(horizon_book.closed().net_pnl, 0));
    CHECK(Near(horizon_book.closed().forecast_rv, 0.40));
    CHECK(Near(horizon_book.closed().realized_rv, 0.33));
    CHECK(Near(horizon_book.closed().iv_change, 0.05));
    CHECK(horizon_book.closed().instruments.size() == 1);
    CHECK(horizon_book.closed().instruments[0] == 1);
    CHECK(Near(horizon_book.closed().quantities[0], 1));
    CHECK(horizon_book.closed().hold_s > 0);

    te::OpenConfig remain = LiveConfig();
    remain.exit_remaining = true;
    remain.min_remaining_edge = 0;
    te::OpenBook remain_book = ActiveBook(remain);
    te::OpenMarket hold = LiveMarket(3'000);
    hold.has_hold = true;
    hold.remaining_pnl = -10;
    hold.has_immediate = true;
    hold.immediate_pnl = 0;
    const te::OpenStep remain_step = remain_book.OnMarket(hold);
    CHECK(remain_step.state == te::OpenState::Closing);
    CHECK(remain_step.close == te::CloseReason::Remaining);

    te::OpenConfig stop = LiveConfig();
    stop.exit_stop = true;
    stop.stop_loss = 1;
    stop.confirm_s = 5;
    te::OpenBook stop_book = ActiveBook(stop);
    te::OpenMarket loss = LiveMarket(3'000);
    loss.option_bid = 1;
    loss.option_ask = 1;
    CHECK(stop_book.OnMarket(loss).state == te::OpenState::Active);
    te::OpenMarket recovered = LiveMarket(4'000);
    CHECK(stop_book.OnMarket(recovered).state == te::OpenState::Active);
    CHECK(stop_book.OnMarket(loss).state == te::OpenState::Active);
    loss.time_ns = 3'000 + 5'000'000'000ULL;
    const te::OpenStep stopped = stop_book.OnMarket(loss);
    CHECK(stopped.state == te::OpenState::Closing);
    CHECK(stopped.close == te::CloseReason::StopLoss);

    te::OpenConfig take = LiveConfig();
    take.exit_take = true;
    take.take_profit = 1;
    te::OpenBook take_book = ActiveBook(take);
    te::OpenMarket rich = LiveMarket(3'000);
    rich.option_bid = 5;
    rich.option_ask = 5;
    const te::OpenStep taken = take_book.OnMarket(rich);
    CHECK(taken.state == te::OpenState::Closing);
    CHECK(taken.close == te::CloseReason::TakeProfit);

    te::OpenConfig draw = LiveConfig();
    draw.exit_drawdown = true;
    draw.max_drawdown = 1;
    te::OpenBook draw_book = ActiveBook(draw);
    CHECK(draw_book.OnMarket(rich).state == te::OpenState::Active);
    te::OpenMarket back = LiveMarket(4'000);
    const te::OpenStep drawn = draw_book.OnMarket(back);
    CHECK(drawn.state == te::OpenState::Closing);
    CHECK(drawn.close == te::CloseReason::Drawdown);
    CHECK(draw_book.pnl().max_drawdown >= 1);

    te::OpenConfig risk = LiveConfig();
    risk.exit_risk = true;
    risk.confirm_s = 100;
    te::OpenBook risk_book = ActiveBook(risk);
    te::OpenMarket broken = LiveMarket(3'000);
    broken.risk_ok = false;
    const te::OpenStep aborted = risk_book.OnMarket(broken);
    CHECK(aborted.state == te::OpenState::Aborting);
    CHECK(aborted.abort == te::AbortCause::Risk);
    CHECK(aborted.close == te::CloseReason::Risk);

    te::OpenConfig expiry = LiveConfig();
    expiry.exit_expiry = true;
    expiry.min_time_to_expiry_s = 60;
    expiry.confirm_s = 100;
    te::OpenBook expiry_book = ActiveBook(expiry);
    te::OpenMarket soon = LiveMarket(3'000);
    soon.time_to_expiry_s = 10;
    const te::OpenStep expired = expiry_book.OnMarket(soon);
    CHECK(expired.state == te::OpenState::Closing);
    CHECK(expired.close == te::CloseReason::Expiry);

    te::OpenConfig session = LiveConfig();
    session.exit_session = true;
    session.allow_overnight = true;
    te::OpenBook overnight(session);
    CHECK(Enter(overnight, LiveIntent(1, 0)).state == te::OpenState::Active);
    te::OpenMarket ending = LiveMarket(3'000);
    ending.session_ending = true;
    CHECK(overnight.OnMarket(ending).state == te::OpenState::Active);
    session.allow_overnight = false;
    te::OpenBook flat_session(session);
    CHECK(Enter(flat_session, LiveIntent(1, 0)).state == te::OpenState::Active);
    const te::OpenStep session_step = flat_session.OnMarket(ending);
    CHECK(session_step.state == te::OpenState::Closing);
    CHECK(session_step.close == te::CloseReason::Session);

    te::OpenConfig stale = LiveConfig();
    stale.exit_stale = true;
    stale.max_stale_s = 1;
    stale.confirm_s = 100;
    te::OpenBook stale_book = ActiveBook(stale);
    te::OpenMarket quiet = LiveMarket(3'000);
    quiet.quotes_ok = false;
    CHECK(stale_book.OnMarket(quiet).state == te::OpenState::Active);
    quiet.time_ns = 3'000 - 1;
    CHECK(stale_book.OnMarket(quiet).state == te::OpenState::Active);
    quiet.time_ns = 3'000 + 1'000'000'001ULL;
    const te::OpenStep blind = stale_book.OnMarket(quiet);
    CHECK(blind.state == te::OpenState::Aborting);
    CHECK(blind.close == te::CloseReason::StaleData);
}

void TestPartialClose() {
    te::OpenConfig config = LiveConfig();
    config.exit_horizon = true;
    config.horizon_s = 10;
    te::OpenBook book(config);
    CHECK(Enter(book, LiveIntent(2, 0)).state == te::OpenState::Active);
    const te::OpenStep closing = book.OnMarket(LiveMarket(2'000 + 10'000'000'000ULL));
    CHECK(closing.state == te::OpenState::Closing);
    const te::OpenCommand* sell = OptionSell(closing);
    CHECK(sell != nullptr);
    CHECK(sell->qty == 2);
    const te::OpenStep partial = FillOrder(book, *sell, 3, 51, 1, 1);
    CHECK(partial.state == te::OpenState::Closing);
    CHECK(book.actual_qty(1) == 1);
    CHECK(book.pending_qty(1) == 1);
    CHECK(!partial.orders.empty() || book.state() == te::OpenState::Closing);
    const te::OpenStep idle = FillOrder(book, *sell, 3, 52, 1, 0);
    CHECK(idle.state == te::OpenState::Idle);
    CHECK(book.actual_qty(1) == 0);
    CHECK(book.actual_future() == 0);
    CHECK(book.pending_qty(1) == 0);
    CHECK(book.closed().set);
}

void TestHedgeWhileClosing() {
    te::OpenConfig config = LiveConfig();
    config.exit_horizon = true;
    config.horizon_s = 10;
    te::OpenBook book(config);
    const te::OpenStep hedging = Enter(book, LiveIntent(1, 1));
    CHECK(hedging.state == te::OpenState::Hedging);
    const te::OpenCommand* open_hedge = FutureOrder(hedging);
    CHECK(open_hedge != nullptr);
    CHECK(open_hedge->qty == 1);
    CHECK(FillOrder(book, *open_hedge, 100, 61, 0, 0, 2'000).state == te::OpenState::Active);

    te::OpenMarket due = LiveMarket(2'000 + 10'000'000'000ULL);
    due.has_delta = true;
    due.delta_instrument = 1;
    due.delta_in_futures = 4;
    const te::OpenStep closing = book.OnMarket(due);
    CHECK(closing.state == te::OpenState::Closing);
    const te::OpenCommand* sell = OptionSell(closing);
    const te::OpenCommand* extra = FutureOrder(closing);
    CHECK(sell != nullptr);
    CHECK(sell->qty == 1);
    CHECK(extra != nullptr);
    CHECK(extra->sign == -1);
    CHECK(extra->qty == 3);
    for (const te::OpenCommand& order : closing.orders) {
        CHECK(!(!order.option && !order.cancel && order.sign > 0));
    }

    const te::OpenStep option_done = FillOrder(book, *sell, 3, 62, 0, 0, due.time_ns + 1);
    CHECK(option_done.state == te::OpenState::Closing);
    CHECK(book.actual_qty(1) == 0);
    CHECK(book.actual_future() == -1);
    CHECK(FutureOrder(option_done) == nullptr);

    const te::OpenStep covered = FillOrder(book, *extra, 100, 63, 0, 0, due.time_ns + 2);
    CHECK(book.actual_future() == -4);
    const te::OpenCommand* flatten = FutureOrder(covered);
    CHECK(flatten != nullptr);
    CHECK(flatten->sign == 1);
    CHECK(flatten->qty == 4);
    const te::OpenStep idle = FillOrder(book, *flatten, 100.2, 64, 0, 0, due.time_ns + 3);
    CHECK(idle.state == te::OpenState::Idle);
    CHECK(book.actual_qty(1) == 0);
    CHECK(book.actual_future() == 0);
    CHECK(book.pending_future() == 0);
    CHECK(book.closed().set);
}

void TestCancelWrongWayHedge() {
    te::OpenConfig config = LiveConfig();
    config.exit_horizon = true;
    config.horizon_s = 10;
    config.critical_delta_limit = 8;
    te::OpenBook book(config);
    CHECK(Enter(book, LiveIntent(1, 0)).state == te::OpenState::Active);
    te::OpenMarket arm = LiveMarket(3'000);
    arm.has_delta = true;
    arm.delta_instrument = 1;
    arm.delta_in_futures = 3;
    const te::OpenStep armed = book.OnMarket(arm);
    const te::OpenCommand* hedge = FutureOrder(armed);
    CHECK(hedge != nullptr);
    CHECK(hedge->sign == -1);
    const std::uint64_t hedge_id = hedge->client_order_id;

    te::OpenMarket due = arm;
    due.time_ns = 2'000 + 10'000'000'000ULL;
    const te::OpenStep closing = book.OnMarket(due);
    CHECK(closing.state == te::OpenState::Closing);
    CHECK(FutureOrder(closing) == nullptr);

    te::OpenMarket stressed = due;
    stressed.time_ns = due.time_ns + 1;
    stressed.delta_in_futures = -10;
    const te::OpenStep cancel = book.OnMarket(stressed);
    bool cancelled = false;
    bool replacement = false;
    for (const te::OpenCommand& order : cancel.orders) {
        cancelled = cancelled || (order.cancel && order.client_order_id == hedge_id);
        replacement = replacement || (!order.option && !order.cancel);
    }
    CHECK(cancelled);
    CHECK(!replacement);
    CHECK(cancel.state == te::OpenState::Closing);

    te::OpenReport late = Fill(hedge_id, 1, 2, 71);
    late.price = 100;
    late.fee = 0;
    late.time_ns = stressed.time_ns + 1;
    CHECK(book.OnReport(late).state == te::OpenState::Closing);
    CHECK(book.actual_future() == -1);
    CHECK(book.OnReport(late).state == te::OpenState::Closing);
    CHECK(book.actual_future() == -1);
}

void TestEmergencyClose() {
    te::OpenConfig config = LiveConfig();
    config.exit_risk = true;
    config.critical_delta_limit = 8;
    te::OpenBook book(config);
    CHECK(Enter(book, LiveIntent(1, 0), 3, 0.25).state == te::OpenState::Active);
    te::OpenMarket market = LiveMarket(3'000);
    market.has_delta = true;
    market.delta_instrument = 1;
    market.delta_in_futures = 3;
    const te::OpenStep armed = book.OnMarket(market);
    const te::OpenCommand* hedge = FutureOrder(armed);
    CHECK(hedge != nullptr);
    const std::uint64_t hedge_id = hedge->client_order_id;

    market.time_ns = 4'000;
    market.risk_ok = false;
    const te::OpenStep abort = book.OnMarket(market);
    CHECK(abort.state == te::OpenState::Aborting);
    CHECK(abort.close == te::CloseReason::Risk);
    bool cancel = false;
    const te::OpenCommand* sell = nullptr;
    for (const te::OpenCommand& order : abort.orders) {
        cancel = cancel || (order.cancel && order.client_order_id == hedge_id);
        if (order.option && order.sign < 0 && !order.cancel) {
            sell = &order;
        }
    }
    CHECK(cancel);
    CHECK(sell != nullptr);

    te::OpenReport late = Fill(hedge_id, 1, 2, 61);
    late.price = 100;
    late.fee = 0.1;
    late.time_ns = 5'000;
    CHECK(book.OnReport(late).state == te::OpenState::Aborting);
    CHECK(book.actual_future() == -1);
    CHECK(book.OnReport(late).state == te::OpenState::Aborting);
    CHECK(book.actual_future() == -1);
    te::OpenReport rest = Fill(hedge_id, 2, 0, 66);
    rest.price = 100;
    rest.fee = 0;
    rest.time_ns = 5'500;
    CHECK(book.OnReport(rest).state == te::OpenState::Aborting);
    CHECK(book.actual_future() == -3);

    const te::OpenStep sold = FillOrder(book, *sell, 3, 62, 0, 0, 6'000);
    CHECK(book.actual_qty(1) == 0);
    const te::OpenCommand* cover = FutureOrder(sold);
    CHECK(cover != nullptr);
    CHECK(cover->sign == 1);
    CHECK(cover->qty == 3);
    const te::OpenStep idle = FillOrder(book, *cover, 100.2, 63, 0, 0, 7'000);
    CHECK(idle.state == te::OpenState::Idle);
    CHECK(book.actual_qty(1) == 0);
    CHECK(book.actual_future() == 0);
    CHECK(book.pending_future() == 0);
    CHECK(book.pending_qty(1) == 0);
    CHECK(book.closed().set);
    CHECK(book.closed().reason == te::CloseReason::Risk);
    CHECK(Near(book.closed().fees, 0.35));
    CHECK(book.closed().hedge_count == 3);
    CHECK(book.TryEnter(LiveIntent(1, 0), 9'000).state == te::OpenState::Opening);
}

void TestVenueTrade() {
    te::OpenBook book(Config());
    const te::OpenStep entered = book.TryEnter(Book(1, 0), 1'000);
    transport::BusTrade trade;
    trade.client_order_id = entered.orders[0].client_order_id;
    trade.exec_type = transport::BusExecType::Fill;
    trade.qty = 1;
    trade.leaves = 0;
    trade.price.whole = 3;
    const te::OpenStep done = book.OnVenueTrade(trade, 2'000, 0.01, 0.1);
    CHECK(done.state == te::OpenState::Active);
    CHECK(book.fills()[0].price == 3);
    CHECK(book.fills()[0].fee == 0.1);
    CHECK(book.OnVenueTrade(trade, 3'000, 0.01, 0.1).state == te::OpenState::Active);
    CHECK(book.actual_qty(1) == 1);
}

}  // namespace

void TestFillDump() {
    te::OpenConfig config = Config();
    config.exit_horizon = true;
    config.horizon_s = 10;
    config.fill_dump = "/tmp/te-open-fills.tsv";
    te::OpenBook book(config);
    const te::OpenStep entered = book.TryEnter(Book(1, 0), 1'000);
    te::OpenReport buy = Fill(entered.orders[0].client_order_id, 1, 0, 81);
    buy.price = 3;
    buy.time_ns = 2'000;
    CHECK(book.OnReport(buy).state == te::OpenState::Active);
    te::OpenMarket due;
    due.time_ns = 2'000 + 10'000'000'000ULL;
    const te::OpenStep closing = book.OnMarket(due);
    CHECK(closing.state == te::OpenState::Closing);
    const te::OpenCommand* sell = nullptr;
    for (const te::OpenCommand& order : closing.orders) {
        if (order.option && order.sign < 0 && !order.cancel) {
            sell = &order;
        }
    }
    CHECK(sell != nullptr);
    te::OpenReport sold = Fill(sell->client_order_id, sell->qty, 0, 82);
    sold.price = 2.8;
    sold.time_ns = due.time_ns + 1;
    sold.fee = 0.1;
    CHECK(book.OnReport(sold).state == te::OpenState::Idle);
    std::ifstream in(config.fill_dump);
    const std::string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    CHECK(text.find("kind\ttime_ns\tinstrument\tsign\tqty\tprice\tfee\trealized\tnet\n") != std::string::npos);
    CHECK(text.find("fill\t2000\t1\t1\t1\t3\t") != std::string::npos);
    CHECK(text.find("fill\t" + std::to_string(due.time_ns + 1) + "\t1\t-1\t1\t") != std::string::npos);
    CHECK(text.find("mark\t") != std::string::npos);
}

int main() {
    TestFullOpen();
    TestPartialDelayAndOrder();
    TestDuplicateFillAndNoResend();
    TestHedgePartialAndPendingFuture();
    TestDeteriorationTimeoutCancelRejectAndLateFill();
    TestActiveAfterHedge();
    TestEntryBlocksAndFrozenTarget();
    TestVenueTrade();
    TestFuturesUpAndDown();
    TestThresholdRoundingAndNoSecondOrder();
    TestFuturesPnlBuySellReverse();
    TestNoDoubleCountedCosts();
    TestDecomposition();
    TestFuturesComponent();
    TestExitConditions();
    TestPartialClose();
    TestHedgeWhileClosing();
    TestCancelWrongWayHedge();
    TestEmergencyClose();
    TestFillDump();
    if (g_failures != 0) {
        std::cerr << g_failures << " check(s) failed\n";
        return 1;
    }
    std::cout << "ok\n";
    return 0;
}
