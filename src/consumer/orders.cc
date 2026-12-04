#include "consumer/orders.hpp"

namespace te {
namespace {

void Push(std::vector<TouchOrder>& out, const Book* book, int diff) {
    if (book == nullptr || diff == 0) {
        return;
    }
    const bool buy = diff > 0;
    const std::vector<Level>& touch = buy ? book->asks : book->bids;
    if (touch.empty() || touch.front().qty == 0) {
        return;
    }
    TouchOrder order;
    order.component_id = book->component_id;
    order.side = buy ? transport::BusSide::Buy : transport::BusSide::Sell;
    order.price = touch.front().price;
    order.qty = static_cast<std::uint64_t>(diff > 0 ? diff : -diff);
    out.push_back(std::move(order));
}

}  // namespace

void OrdersForTarget(const Target& want, const Position& have, const Book* option, const Book* future,
                     std::vector<TouchOrder>& out) {
    Push(out, option, want.option - have.option);
    Push(out, future, FuturesOrderQuantity(want.future - have.future));
}

void ApplyOwnTrade(const transport::BusTrade& trade, LiveOrder& order, Position& position,
                   std::uint64_t time_ns) {
    if (trade.exec_type == transport::BusExecType::Fill) {
        const int signed_qty = order.sign * static_cast<int>(trade.qty);
        if (order.option) {
            const int before = position.option;
            position.option += signed_qty;
            if (before == 0 || position.option == 0 || (before > 0) != (position.option > 0)) {
                position.option_partially_closed = false;
            } else if ((before > 0) != (signed_qty > 0) && signed_qty != 0) {
                position.option_partially_closed = true;
            }
            if (position.option <= 0) {
                position.first_long_fill_ns.reset();
            } else if (before <= 0) {
                position.first_long_fill_ns = time_ns;
            }
        } else {
            position.future += signed_qty;
        }
        order.leaves = trade.leaves;
        return;
    }
    if (trade.exec_type == transport::BusExecType::Cancel) {
        order.leaves = 0;
    }
}

Position SeenPosition(const Position& filled, const std::unordered_map<std::uint64_t, LiveOrder>& live) {
    Position seen = filled;
    for (const auto& [id, order] : live) {
        (void)id;
        const double pending = static_cast<double>(order.sign) * static_cast<double>(order.leaves);
        if (order.option) {
            seen.option += static_cast<int>(pending);
        } else {
            seen.future += pending;
        }
    }
    return seen;
}

}  // namespace te
