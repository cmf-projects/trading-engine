#include "consumer/orders.hpp"

#include <limits>

namespace te {
namespace {

void Push(std::vector<TouchOrder>& out, const Book* book, int diff,
          std::optional<std::uint64_t> entry_holding_ns = {}, bool entry_expiry_limited = false) {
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
    order.entry_holding_ns = entry_holding_ns;
    order.entry_expiry_limited = entry_expiry_limited;
    out.push_back(std::move(order));
}

}  // namespace

void OrdersForTarget(const Target& want, const Position& have, const Book* option, const Book* future,
                     std::vector<TouchOrder>& out) {
    Push(out, option, want.option - have.option, want.entry_holding_ns, want.entry_expiry_limited);
    Push(out, future, FuturesOrderQuantity(want.future - have.future));
}

TradeApplication ApplyOwnTrade(const transport::BusTrade& trade, LiveOrder& order, Position& position,
                               std::uint64_t time_ns) {
    if (trade.exec_type == transport::BusExecType::Fill) {
        if (trade.leaves >= order.leaves) {
            return TradeApplication::Ignored;
        }
        if (trade.qty != order.leaves - trade.leaves ||
            trade.qty > static_cast<std::uint64_t>(std::numeric_limits<int>::max())) {
            return TradeApplication::Invalid;
        }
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
                position.entry_holding_ns.reset();
                position.entry_expiry_limited = false;
            } else if (before <= 0) {
                position.first_long_fill_ns = time_ns;
                position.entry_holding_ns = order.entry_holding_ns;
                position.entry_expiry_limited = order.entry_expiry_limited;
            }
        } else {
            position.future += signed_qty;
        }
        order.leaves = trade.leaves;
        return TradeApplication::Applied;
    }
    if (trade.exec_type == transport::BusExecType::Cancel && order.leaves > 0) {
        order.leaves = 0;
        return TradeApplication::Applied;
    }
    return TradeApplication::Ignored;
}

PendingOrders SummarizePendingOrders(const Position& filled,
                                     const std::unordered_map<std::uint64_t, LiveOrder>& live) {
    PendingOrders summary{filled};
    for (const auto& [id, order] : live) {
        if (order.leaves == 0) {
            continue;
        }
        const double pending = order.sign * static_cast<double>(order.leaves);
        if (order.option) {
            summary.accounted.option += static_cast<int>(pending);
            summary.option = true;
            summary.option_sell |= order.sign < 0;
        } else {
            summary.accounted.future += pending;
            summary.future = true;
        }
    }
    return summary;
}

Position SeenPosition(const Position& filled, const std::unordered_map<std::uint64_t, LiveOrder>& live) {
    return SummarizePendingOrders(filled, live).accounted;
}

}  // namespace te
