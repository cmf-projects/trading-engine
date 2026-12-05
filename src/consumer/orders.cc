#include "consumer/orders.hpp"

#include <limits>

namespace te {
namespace {

void Push(std::vector<TouchOrder>& out, const Book* book, int diff,
          std::optional<EntryHorizon> entry_horizon = {}) {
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
    order.entry_horizon = entry_horizon;
    out.push_back(std::move(order));
}

}  // namespace

void OrdersForTarget(const Target& want, const Position& have, const Book* option, const Book* future,
                     std::vector<TouchOrder>& out) {
    Push(out, option, want.option - have.option, want.entry_horizon);
    for (const auto& leg : want.option_orders) {
        const auto size = out.size();
        Push(out, leg.book, leg.quantity, leg.entry_horizon);
        if (out.size() != size) {
            out.back().option = true;
            out.back().decision_mid = leg.decision_mid;
            out.back().reason = leg.reason;
            out.back().replacement_ns = leg.replacement_ns;
        }
    }
    Push(out, future, FuturesOrderQuantity(want.future - have.future));
}

TradeApplication ApplyOwnTrade(const transport::BusTrade& trade, LiveOrder& order, Position& position,
                               std::uint64_t time_ns) {
    if (!order.component_id.empty() && trade.component_id != order.component_id) {
        return TradeApplication::Invalid;
    }
    if (trade.exec_type == transport::BusExecType::Fill) {
        if (trade.leaves >= order.leaves) {
            return TradeApplication::Ignored;
        }
        if (trade.qty != order.leaves - trade.leaves ||
            trade.qty > static_cast<std::uint64_t>(std::numeric_limits<int>::max())) {
            return TradeApplication::Invalid;
        }
        const int signed_qty = order.sign * static_cast<int>(trade.qty);
        if (order.option && order.portfolio) {
            const int before = position.OptionQuantity(order.component_id);
            const auto after = static_cast<std::int64_t>(before) + signed_qty;
            const auto total = static_cast<std::int64_t>(position.option) + signed_qty;
            if (after < 0 || total < 0 || total > std::numeric_limits<int>::max()) {
                return TradeApplication::Invalid;
            }
            if (after == 0) {
                position.option_legs.erase(order.component_id);
            } else {
                position.option_legs.insert_or_assign(order.component_id, static_cast<int>(after));
            }
            position.option = static_cast<int>(total);
            if (signed_qty > 0 && !position.first_long_fill_ns) {
                position.first_long_fill_ns = time_ns;
                position.entry_horizon = order.entry_horizon;
            }
        } else if (order.option) {
            const int before = position.option;
            position.option += signed_qty;
            if (before == 0 || position.option == 0 || (before > 0) != (position.option > 0)) {
                position.option_partially_closed = false;
            } else if ((before > 0) != (signed_qty > 0) && signed_qty != 0) {
                position.option_partially_closed = true;
            }
            if (position.option <= 0) {
                position.first_long_fill_ns.reset();
                position.entry_horizon.reset();
            } else if (before <= 0) {
                position.first_long_fill_ns = time_ns;
                position.entry_horizon = order.entry_horizon;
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
            if (order.portfolio) {
                summary.accounted.option_legs[order.component_id] += static_cast<int>(pending);
                if (order.sign < 0) {
                    summary.option_sell_leaves[order.component_id] += order.leaves;
                }
            }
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
