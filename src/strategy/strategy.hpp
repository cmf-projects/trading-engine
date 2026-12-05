#pragma once

// One strategy per slot. On each tick the slot passes the chain built from
// the flat books (spot, then expiries, each with one future and its strikes)
// and the position already held. The strategy returns the position it wants.
// The future target hedges the delta of confirmed option holdings.

#include "book/chain.hpp"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace te {

class WorkerTeam;

struct EntryHorizon {
    std::uint64_t holding_ns;          // Duration from the first long fill.
    std::uint64_t close_deadline_ns;   // Latest start of liquidation on the venue clock.
};

struct Position {
    int option = 0;
    double future = 0;
    std::optional<std::uint64_t> first_long_fill_ns{};
    // A reduction has left some of this option position open.
    bool option_partially_closed = false;
    // Forecast horizon of the IOC that opened this long position.
    std::optional<EntryHorizon> entry_horizon{};

    // Held quantities in portfolio mode. option is the total across these legs.
    std::map<std::string, int, std::less<>> option_legs{};
    [[nodiscard]] int OptionQuantity(std::string_view id) const {
        const auto leg = option_legs.find(id);
        return leg == option_legs.end() ? 0 : leg->second;
    }

    [[nodiscard]] std::uint64_t LimitCloseDeadline(std::uint64_t current_deadline_ns) const {
        return entry_horizon ? std::min(current_deadline_ns, entry_horizon->close_deadline_ns) : current_deadline_ns;
    }
};

struct OptionOrderTarget {
    const Book* book;
    double decision_mid;
    int quantity;  // Signed IOC quantity at this tick's touch.
    std::optional<EntryHorizon> entry_horizon{};
    std::string_view reason{};
    std::uint64_t replacement_ns = 0;
};

struct Target {
    int option = 0;
    double future = 0;
    // Books are borrowed from Market::chain for this tick.
    ChainQuote quote{};
    std::optional<EntryHorizon> entry_horizon{};
    std::vector<OptionOrderTarget> option_orders{};
};

inline constexpr int kMaxFuturesOrderQuantity = 1'000'000'000;

// IOC quantity from a futures target. Shared with hypothetical hedge trades.
inline int FuturesOrderQuantity(double difference) {
    if (!std::isfinite(difference) || std::abs(difference) >= kMaxFuturesOrderQuantity + .5) return 0;
    return static_cast<int>(std::llround(difference));
}

struct Market {
    // Borrowed for the synchronous strategy and diagnostic calls on this tick.
    const Chain& chain;
    // Venue clock of this tick. Realized vol samples the futures mid on it.
    std::uint64_t time_ns = 0;
    bool option_order_pending = false;
    bool full_diagnostics = true;
    Position filled{};
    bool future_order_pending = false;
    bool option_sell_pending = false;
    // Fills plus live IOC leaves, used to size orders. Without live order
    // bookkeeping the strategy uses the position passed to OnTick.
    std::optional<Position> accounted_position{};
    // Outstanding sells reserve confirmed inventory. Buy leaves do not release it.
    std::map<std::string, std::uint64_t, std::less<>> option_sell_leaves{};
    const WorkerTeam* workers = nullptr;
};

class Strategy {
public:
    virtual ~Strategy() = default;

    [[nodiscard]] virtual Target OnTick(const Market& market, Position filled) = 0;
};

}  // namespace te
