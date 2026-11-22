#include "book/book.hpp"

#include <algorithm>

namespace te {
namespace {

[[nodiscard]] bool PriceLess(const transport::BusPrice& a, const transport::BusPrice& b) noexcept {
    return a.whole < b.whole || (a.whole == b.whole && a.frac < b.frac);
}

[[nodiscard]] Book* FindBook(std::vector<Book>& books, const std::string& id) {
    for (Book& book : books) {
        if (book.component_id == id) {
            return &book;
        }
    }
    return nullptr;
}

[[nodiscard]] const Book* FindBook(const std::vector<Book>& books, const std::string& id) {
    for (const Book& book : books) {
        if (book.component_id == id) {
            return &book;
        }
    }
    return nullptr;
}

Book& EnsureBook(std::vector<Book>& books, const std::string& id) {
    if (Book* found = FindBook(books, id)) {
        return *found;
    }
    books.push_back(Book{.component_id = id, .bids = {}, .asks = {}});
    return books.back();
}

void SortSide(std::vector<Level>& levels, bool higher_first) {
    std::sort(levels.begin(), levels.end(), [&](const Level& a, const Level& b) {
        return higher_first ? PriceLess(b.price, a.price) : PriceLess(a.price, b.price);
    });
}

void ApplySide(std::vector<Level>& levels, const std::vector<transport::BusBookLevel>& patch,
               bool replace, bool higher_first) {
    if (replace) {
        levels.clear();
        levels.reserve(patch.size());
        for (const transport::BusBookLevel& level : patch) {
            if (level.qty == 0) {
                continue;
            }
            levels.push_back(Level{.price = level.price, .qty = level.qty});
        }
        SortSide(levels, higher_first);
        return;
    }

    for (const transport::BusBookLevel& level : patch) {
        const auto it = std::find_if(levels.begin(), levels.end(), [&](const Level& have) {
            return have.price == level.price;
        });
        if (level.qty == 0) {
            if (it != levels.end()) {
                levels.erase(it);
            }
            continue;
        }
        if (it != levels.end()) {
            it->qty = level.qty;
            continue;
        }
        levels.push_back(Level{.price = level.price, .qty = level.qty});
    }
    SortSide(levels, higher_first);
}

void ApplyUpdate(Book& book, const transport::BusBookUpdate& update) {
    const bool replace = update.kind != transport::BusBookPatchKind::Diff;
    ApplySide(book.bids, update.bids, replace, true);
    ApplySide(book.asks, update.asks, replace, false);
}

SlotBooks& EnsureSlot(std::vector<SlotBooks>& slots, std::uint32_t slot_id) {
    for (SlotBooks& slot : slots) {
        if (slot.slot_id == slot_id) {
            return slot;
        }
    }
    slots.push_back(SlotBooks{.slot_id = slot_id, .books = {}});
    return slots.back();
}

}  // namespace

void Books::Apply(const transport::BusTick& tick) {
    const std::uint32_t n_shared =
        std::min(tick.n_books, static_cast<std::uint32_t>(tick.books.size()));

    for (const transport::BusSlotTick& slot_tick : tick.slots) {
        SlotBooks& slot = EnsureSlot(slots_, slot_tick.slot_id);
        // Shared keyframe only. Later ticks leave n_books at 0.
        if (n_shared > 0) {
            for (std::uint32_t i = 0; i < n_shared; ++i) {
                const transport::BusBookUpdate& update = tick.books[i];
                if (update.component_id.empty()) {
                    continue;
                }
                ApplyUpdate(EnsureBook(slot.books, update.component_id), update);
            }
        }
        const std::uint32_t n_books =
            std::min(slot_tick.n_books, static_cast<std::uint32_t>(slot_tick.books.size()));
        for (std::uint32_t i = 0; i < n_books; ++i) {
            const transport::BusBookUpdate& update = slot_tick.books[i];
            if (update.component_id.empty()) {
                continue;
            }
            ApplyUpdate(EnsureBook(slot.books, update.component_id), update);
        }
    }
}

const Book* Books::Find(std::uint32_t slot_id, const std::string& component_id) const {
    for (const SlotBooks& slot : slots_) {
        if (slot.slot_id != slot_id) {
            continue;
        }
        return FindBook(slot.books, component_id);
    }
    return nullptr;
}

}  // namespace te
