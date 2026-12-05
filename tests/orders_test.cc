#include "consumer/orders.hpp"

#include <iostream>
#include <unordered_map>

namespace {

int g_failures = 0;

void Check(bool cond, const char* expr, int line) {
    if (!cond) {
        std::cerr << "FAIL " << line << ": " << expr << "\n";
        ++g_failures;
    }
}

#define CHECK(cond) Check(static_cast<bool>(cond), #cond, __LINE__)

te::Book BookAt(std::string id, std::int64_t bid, std::int64_t ask) {
    te::Book book;
    book.component_id = std::move(id);
    book.bids.push_back(te::Level{.price = {.whole = bid}, .qty = 5});
    book.asks.push_back(te::Level{.price = {.whole = ask}, .qty = 5});
    return book;
}

void TestBuysOptionAtAskAndSellsFutureAtBid() {
    const te::Book option = BookAt("C100", 10, 11);
    const te::Book future = BookAt("FUT", 100, 101);
    const te::Target want{.option = 1, .future = -1.6};
    const te::Position have{};
    std::vector<te::TouchOrder> orders;
    te::OrdersForTarget(want, have, &option, &future, orders);
    CHECK(orders.size() == 2);
    CHECK(orders[0].component_id == "C100");
    CHECK(orders[0].side == transport::BusSide::Buy);
    CHECK(orders[0].price.whole == 11);
    CHECK(orders[0].qty == 1);
    CHECK(orders[1].component_id == "FUT");
    CHECK(orders[1].side == transport::BusSide::Sell);
    CHECK(orders[1].price.whole == 100);
    CHECK(orders[1].qty == 2);
}

void TestSkipsEmptyTouchAndTinyHedge() {
    te::Book option;
    option.component_id = "C100";
    option.bids.push_back(te::Level{.price = {.whole = 10}, .qty = 1});
    const te::Target want{.option = 1, .future = 0.4};
    std::vector<te::TouchOrder> orders;
    te::OrdersForTarget(want, {}, &option, nullptr, orders);
    CHECK(orders.empty());
}

void TestFillThenCancelRestoresSeenPosition() {
    te::Position filled{.option = 2};
    te::LiveOrder order{.option = true, .sign = -1, .leaves = 2};
    std::unordered_map<std::uint64_t, te::LiveOrder> live;
    live.emplace(7, order);
    live.emplace(8, te::LiveOrder{.sign = 1, .leaves = 2});
    auto pending = te::SummarizePendingOrders(filled, live);
    CHECK(pending.accounted.option == 0 && pending.accounted.future == 2);
    CHECK(pending.option && pending.option_sell && pending.future);

    transport::BusTrade fill;
    fill.client_order_id = 7;
    fill.exec_type = transport::BusExecType::Fill;
    fill.qty = 1;
    fill.leaves = 1;
    te::ApplyOwnTrade(fill, live.at(7), filled, 1);
    CHECK(filled.option == 1);
    CHECK(te::ApplyOwnTrade(fill, live.at(7), filled, 2) == te::TradeApplication::Ignored);
    auto incomplete = fill;
    incomplete.qty = 2;
    incomplete.leaves = 0;
    CHECK(te::ApplyOwnTrade(incomplete, live.at(7), filled, 2) == te::TradeApplication::Invalid);
    CHECK(filled.option == 1 && live.at(7).leaves == 1);
    pending = te::SummarizePendingOrders(filled, live);
    CHECK(pending.accounted.option == 0 && pending.option && pending.option_sell);

    transport::BusTrade cancel;
    cancel.client_order_id = 7;
    cancel.exec_type = transport::BusExecType::Cancel;
    te::ApplyOwnTrade(cancel, live.at(7), filled, 2);
    CHECK(live.at(7).leaves == 0);
    pending = te::SummarizePendingOrders(filled, live);
    CHECK(pending.accounted.option == 1 && !pending.option && !pending.option_sell);
    CHECK(pending.accounted.future == 2 && pending.future);
    CHECK(filled.option == 1);
}

void TestEqualPartialFillsAndLateReports() {
    te::Position position;
    te::LiveOrder order{.option = true, .sign = 1, .leaves = 3, .entry_horizon = te::EntryHorizon{8, 9}};
    transport::BusTrade fill{
        .client_order_id = 7, .exec_type = transport::BusExecType::Fill,
        .component_id = "C100", .price = {.whole = 11}, .qty = 1, .leaves = 2,
    };
    te::ApplyOwnTrade(fill, order, position, 1);
    const auto first = fill;
    te::ApplyOwnTrade(first, order, position, 2);
    CHECK(position.option == 1 && order.leaves == 2 && position.first_long_fill_ns == 1);

    --fill.leaves;  // Same price and quantity, distinct cumulative progress.
    te::ApplyOwnTrade(fill, order, position, 3);
    te::ApplyOwnTrade(first, order, position, 4);
    CHECK(position.option == 2 && order.leaves == 1 && position.first_long_fill_ns == 1);

    auto cancel = fill;
    cancel.exec_type = transport::BusExecType::Cancel;
    te::ApplyOwnTrade(cancel, order, position, 5);
    te::ApplyOwnTrade(fill, order, position, 6);
    CHECK(position.option == 2 && order.leaves == 0);
    te::LiveOrder other{.option = true, .sign = 1, .leaves = 1};
    fill.client_order_id = 8;
    fill.leaves = 0;
    te::ApplyOwnTrade(fill, other, position, 7);
    CHECK(position.option == 3 && other.leaves == 0);
    CHECK(position.first_long_fill_ns == 1 && position.entry_horizon &&
          position.entry_horizon->holding_ns == 8 && position.entry_horizon->close_deadline_ns == 9);

    te::LiveOrder close{.option = true, .sign = -1, .leaves = 3};
    fill.qty = 3;
    CHECK(te::ApplyOwnTrade(fill, close, position, 8) == te::TradeApplication::Applied);
    CHECK(position.option == 0 && !position.first_long_fill_ns && !position.entry_horizon);
}


void TestPortfolioOrdersByInstrument() {
    using enum te::TradeApplication;
    using transport::BusExecType;
    te::Position filled;
    std::unordered_map<std::uint64_t, te::LiveOrder> live{
        {1, {.option = true, .sign = 1, .leaves = 60, .entry_horizon = te::EntryHorizon{400, 500},
             .component_id = "A", .portfolio = true}},
    };
    transport::BusTrade fill{.client_order_id = 1, .exec_type = BusExecType::Fill, .component_id = "B",
                             .price = {.whole = 2}, .qty = 40, .leaves = 20};
    CHECK(te::ApplyOwnTrade(fill, live.at(1), filled, 10) == Invalid);
    CHECK(filled.option == 0 && live.at(1).leaves == 60);
    fill.component_id = "A";
    CHECK(te::ApplyOwnTrade(fill, live.at(1), filled, 10) == Applied);
    CHECK(te::ApplyOwnTrade(fill, live.at(1), filled, 11) == Ignored);
    CHECK(filled.option == 40 && filled.OptionQuantity("A") == 40);
    CHECK(te::SeenPosition(filled, live).OptionQuantity("A") == 60);
    auto cancel = fill;
    cancel.exec_type = BusExecType::Cancel;
    CHECK(te::ApplyOwnTrade(cancel, live.at(1), filled, 12) == Applied);
    CHECK(te::SeenPosition(filled, live).option == 40);
    CHECK(te::ApplyOwnTrade(fill, live.at(1), filled, 13) == Ignored);

    te::LiveOrder next{.option = true, .sign = 1, .leaves = 20, .component_id = "B", .portfolio = true};
    fill = {.client_order_id = 2, .exec_type = BusExecType::Fill, .component_id = "B",
            .price = {.whole = 2}, .qty = 20, .leaves = 0};
    CHECK(te::ApplyOwnTrade(fill, next, filled, 20) == Applied);
    CHECK(filled.option == 60 && filled.OptionQuantity("B") == 20);
    te::LiveOrder sell{.option = true, .sign = -1, .leaves = 40, .component_id = "A", .portfolio = true};
    fill = {.client_order_id = 3, .exec_type = BusExecType::Fill, .component_id = "A",
            .price = {.whole = 2}, .qty = 40, .leaves = 0};
    CHECK(te::ApplyOwnTrade(fill, sell, filled, 30) == Applied);
    CHECK(filled.option == 20 && filled.OptionQuantity("A") == 0 && filled.OptionQuantity("B") == 20);
    CHECK(filled.first_long_fill_ns == 10 && filled.entry_horizon && filled.entry_horizon->holding_ns == 400);
}

}  // namespace

int main() {
    TestBuysOptionAtAskAndSellsFutureAtBid();
    TestSkipsEmptyTouchAndTinyHedge();
    TestFillThenCancelRestoresSeenPosition();
    TestEqualPartialFillsAndLateReports();
    TestPortfolioOrdersByInstrument();
    if (g_failures != 0) {
        std::cerr << g_failures << " check(s) failed\n";
        return 1;
    }
    std::cout << "ok\n";
    return 0;
}
