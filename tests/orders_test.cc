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
    te::Position filled;
    te::LiveOrder order{.option = true, .sign = 1, .leaves = 2};
    std::unordered_map<std::uint64_t, te::LiveOrder> live;
    live.emplace(7, order);
    CHECK(te::SeenPosition(filled, live).option == 2);

    transport::BusTrade fill;
    fill.client_order_id = 7;
    fill.exec_type = transport::BusExecType::Fill;
    fill.qty = 1;
    fill.leaves = 1;
    te::ApplyOwnTrade(fill, live.at(7), filled, 1);
    CHECK(filled.option == 1);
    CHECK(te::SeenPosition(filled, live).option == 2);

    transport::BusTrade cancel;
    cancel.client_order_id = 7;
    cancel.exec_type = transport::BusExecType::Cancel;
    te::ApplyOwnTrade(cancel, live.at(7), filled, 2);
    CHECK(live.at(7).leaves == 0);
    CHECK(filled.option == 1);
}

}  // namespace

int main() {
    TestBuysOptionAtAskAndSellsFutureAtBid();
    TestSkipsEmptyTouchAndTinyHedge();
    TestFillThenCancelRestoresSeenPosition();
    if (g_failures != 0) {
        std::cerr << g_failures << " check(s) failed\n";
        return 1;
    }
    std::cout << "ok\n";
    return 0;
}
