#pragma once

// Turn a strategy target into IOC orders at the touch, and apply the
// venue's later fill/cancel reports back onto the position.
// A buy lifts the best ask. A sell hits the best bid. The future size is
// the nearest whole contract.

#include "book/book.hpp"
#include "strategy/strategy.hpp"

#include <cmath>
#include <cstdint>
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
};

struct LiveOrder {
    bool option = false;
    int sign = 0;
    std::uint64_t leaves = 0;
    double decision_mid = NAN;
    std::uint64_t decision_time_ns = 0;
};

void OrdersForTarget(const Target& want, const Position& have, const Book* option, const Book* future,
                     std::vector<TouchOrder>& out);

// Fill moves the position and shrinks leaves. Cancel drops the remainder.
// time_ns is the strategy clock on the tick delivering the execution.
void ApplyOwnTrade(const transport::BusTrade& trade, LiveOrder& order, Position& position,
                   std::uint64_t time_ns);

struct PendingOrders {
    Position accounted;
    bool option = false;
    bool option_sell = false;
    bool future = false;
};

[[nodiscard]] PendingOrders SummarizePendingOrders(const Position& filled,
    const std::unordered_map<std::uint64_t, LiveOrder>& live);

[[nodiscard]] Position SeenPosition(const Position& filled,
                                    const std::unordered_map<std::uint64_t, LiveOrder>& live);

}  // namespace te
