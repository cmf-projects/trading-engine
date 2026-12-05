#pragma once

// Turn a strategy target into IOC orders at the touch, and apply the
// venue's later fill/cancel reports back onto the position.
// A buy lifts the best ask. A sell hits the best bid. The future size is
// the nearest whole contract.

#include "book/book.hpp"
#include "strategy/strategy.hpp"

#include <cmath>
#include <cstdint>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

namespace te {

struct TouchOrder {
    std::uint32_t slot_id = 0;
    bool option = false;
    double decision_mid = NAN;
    std::string component_id;
    transport::BusSide side = transport::BusSide::Unspecified;
    transport::BusPrice price;
    std::uint64_t qty = 0;
    std::optional<EntryHorizon> entry_horizon{};
    std::string_view reason{};
    std::uint64_t replacement_ns = 0;
};

struct LiveOrder {
    bool option = false;
    int sign = 0;
    std::uint64_t leaves = 0;
    double decision_mid = NAN;
    std::uint64_t decision_time_ns = 0;
    std::uint64_t last_trade_ns = 0;
    std::optional<EntryHorizon> entry_horizon{};
    std::string component_id{};
    std::uint32_t slot_id = 0;
    bool portfolio = false;
    std::string_view reason{};
    std::uint64_t replacement_ns = 0;
};

void OrdersForTarget(const Target& want, const Position& have, const Book* option, const Book* future,
                     std::vector<TouchOrder>& out);

enum class TradeApplication { Applied, Ignored, Invalid };

// The venue sends ordered, cumulative remaining quantities. A repeated or older
// Fill cannot reduce leaves again. Time is the clock of the delivering tick.
TradeApplication ApplyOwnTrade(const transport::BusTrade& trade, LiveOrder& order, Position& position,
                               std::uint64_t time_ns);

struct PendingOrders {
    Position accounted;
    bool option = false;
    bool option_sell = false;
    bool future = false;
    std::map<std::string, std::uint64_t, std::less<>> option_sell_leaves{};
};

[[nodiscard]] PendingOrders SummarizePendingOrders(const Position& filled,
    const std::unordered_map<std::uint64_t, LiveOrder>& live);

[[nodiscard]] Position SeenPosition(const Position& filled,
                                    const std::unordered_map<std::uint64_t, LiveOrder>& live);

}  // namespace te
