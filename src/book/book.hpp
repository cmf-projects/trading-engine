#pragma once

// Visible book per slot, folded from Tick keyframes and diffs.
// The venue sends absolute quantities. qty 0 removes a price.
// Bids stay best-first (highest price). Asks stay best-first (lowest price).

#include "transport/bus_messages.hpp"

#include <cstdint>
#include <string>
#include <vector>

namespace te {

struct Level {
    transport::BusPrice price;
    std::uint64_t qty = 0;
};

struct Book {
    std::string component_id;
    std::vector<Level> bids;
    std::vector<Level> asks;
};

struct SlotBooks {
    std::uint32_t slot_id = 0;
    std::vector<Book> books;
};

class Books {
public:
    void Apply(const transport::BusTick& tick);

    [[nodiscard]] const std::vector<SlotBooks>& slots() const noexcept { return slots_; }

    [[nodiscard]] const Book* Find(std::uint32_t slot_id, const std::string& component_id) const;

private:
    std::vector<SlotBooks> slots_;
};

}  // namespace te
