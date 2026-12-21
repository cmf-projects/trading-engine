#pragma once

// Visible book per slot, folded from Tick keyframes and diffs.
// The venue sends absolute quantities. qty 0 removes a price.
// Bids stay best-first (highest price). Asks stay best-first (lowest price).

#include "book/chain.hpp"
#include "transport/bus_messages.hpp"

#include <cmath>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace te {

struct Level {
    transport::BusPrice price;
    std::uint64_t qty = 0;
};

// price = (whole * ticks_per_unit + frac) * tick_size.
// ticks_per_unit is 1/tick_size and must land on an integer.
// Empty when the tick does not divide 1.
[[nodiscard]] inline std::optional<double> PriceToDouble(transport::BusPrice price, double tick_size) noexcept {
    if (!(tick_size > 0.0) || !std::isfinite(tick_size)) {
        return std::nullopt;
    }
    const auto ticks_per_unit = static_cast<long long>(std::llround(1.0 / tick_size));
    if (ticks_per_unit <= 0) {
        return std::nullopt;
    }
    const double unit = static_cast<double>(ticks_per_unit) * tick_size;
    if (std::abs(unit - 1.0) > 1e-9) {
        return std::nullopt;
    }
    const long long ticks = price.whole * ticks_per_unit + price.frac;
    return static_cast<double>(ticks) * tick_size;
}

struct Book {
    std::string component_id;
    std::vector<Level> bids;
    std::vector<Level> asks;
    // Source time of each best quote, or the delivery tick time for legacy patches.
    std::optional<std::uint64_t> bid_time_ns{};
    std::optional<std::uint64_t> ask_time_ns{};
    // Delivery ticks identify tradable updates, including impact and recovery
    // of the same source snapshot. A legacy book can use its quote times.
    std::optional<std::uint64_t> bid_update_ns{};
    std::optional<std::uint64_t> ask_update_ns{};
    bool reseed_pending = false;  // Preserve unchanged top times on a change-only feed after resume.

    [[nodiscard]] auto bid_update() const { return bid_update_ns ? bid_update_ns : bid_time_ns; }
    [[nodiscard]] auto ask_update() const { return ask_update_ns ? ask_update_ns : ask_time_ns; }
    [[nodiscard]] bool fresh(std::uint64_t now, std::uint64_t age) const {
        const auto recent = [&](const auto& ts) { return ts && *ts <= now && now - *ts <= age; };
        return recent(bid_time_ns) && recent(ask_time_ns);
    }
};

struct SlotBooks {
    std::uint32_t slot_id = 0;
    std::vector<Book> books;
    // After Prepare, the book vector does not grow. Chain pointers stay valid.
    bool prepared = false;
    Chain chain;

    [[nodiscard]] const Book* Find(const std::string& component_id) const;

    // Both operations touch this slot only. Rebind after dropping any books.
    void DropMany(const std::unordered_set<std::string>& component_ids);
    [[nodiscard]] Chain BoundChain(std::span<const LegDesc> legs, bool by_option_expiry,
                                   const HedgeFutureBinding* hedge) const;

private:
    friend class Books;
    // Offsets survive vector reallocations when a new instrument arrives.
    std::unordered_map<std::string, std::size_t> book_positions_;
};

class Books {
public:
    // Creates one empty book per component. Later Apply updates those books
    // and does not append, so pointers into them stay valid.
    void Prepare(std::uint32_t slot_id, std::span<const std::string> component_ids);

    // Groups the prepared books of this slot. Call once after Prepare.
    void Bind(std::uint32_t slot_id, std::span<const LegDesc> legs, bool by_option_expiry = false,
              const HedgeFutureBinding* hedge = nullptr);
    // Removes one book. The chain is stale until the next Bind.
    bool Drop(std::uint32_t slot_id, const std::string& component_id);
    // Removes these books from every slot. Rebind the chains before using them.
    void DropMany(const std::unordered_set<std::string>& component_ids);

    void DropMany(std::uint32_t slot_id, const std::unordered_set<std::string>& component_ids);

    // A resumed slot can already contain this exact boundary frame.
    void Apply(const transport::BusTick& tick, std::span<const std::uint32_t> already_applied = {});
    // References remain stable while subsequent frames retain the same slot set.
    [[nodiscard]] SlotBooks& At(std::uint32_t slot_id) { return slots_.at(slot_positions_.at(slot_id)); }

    [[nodiscard]] const Chain* chain(std::uint32_t slot_id) const;

    [[nodiscard]] const std::vector<SlotBooks>& slots() const noexcept { return slots_; }

    [[nodiscard]] const Book* Find(std::uint32_t slot_id, const std::string& component_id) const;

private:
    static Book* EnsureBook(SlotBooks&, const std::string& component_id);
    SlotBooks& EnsureSlot(std::uint32_t slot_id);
    std::vector<SlotBooks> slots_;
    std::unordered_map<std::uint32_t, std::size_t> slot_positions_;
};

// Prepared books of the slot. Pointers address those shells.
[[nodiscard]] Chain BindChain(const Books& books, std::uint32_t slot_id, std::span<const LegDesc> legs,
                              bool by_option_expiry = false, const HedgeFutureBinding* hedge = nullptr);

}  // namespace te
