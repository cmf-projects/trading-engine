#include "book/book.hpp"

#include <algorithm>
#include <utility>

namespace te {
namespace {

[[nodiscard]] bool PriceLess(const transport::BusPrice& a, const transport::BusPrice& b) noexcept {
    return a.whole < b.whole || (a.whole == b.whole && a.frac < b.frac);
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

    bool added = false;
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
        added = true;
    }
    if (added) {
        SortSide(levels, higher_first);
    }
}

// Mirror backtest-engine population::DiffSide. A diff larger than one
// book side forces a full replacement of both sides even without a restart.
bool FitsDiff(const std::vector<Level>& before, const std::vector<transport::BusBookLevel>& after) {
    constexpr std::size_t limit = 64;  // population::kMaxLevelsPerSide
    std::size_t changes = before.size() + after.size();
    if (changes <= limit) return true;
    for (const auto& level : after) {
        const auto old = std::ranges::find(before, level.price, &Level::price);
        if (old != before.end()) changes -= old->qty == level.qty ? 2 : 1;
    }
    return changes <= limit;
}

void ApplyUpdate(Book& book, const transport::BusBookUpdate& update, std::uint64_t pop_ts_ns) {
    const bool replace = update.kind != transport::BusBookPatchKind::Diff;
    const bool reseed = std::exchange(book.reseed_pending, false) && replace &&
        FitsDiff(book.bids, update.bids) && FitsDiff(book.asks, update.asks);
    const auto update_side = [&](auto& levels, const auto& patch, auto& time, auto& last_update, bool bid) {
        const auto old = levels.empty() ? std::nullopt : std::optional(levels.front().price);
        const auto old_qty = old ? levels.front().qty : 0;
        ApplySide(levels, patch, replace, bid);
        if (levels.empty()) {
            time.reset();
            last_update.reset();
        } else if ((reseed || (update.source_ts_ns && update.source_ts_ns == time)) &&
                   old == levels.front().price && old_qty == levels.front().qty) {
            // Neither a reseed nor a repeat of the same source creates a new touch.
            return;
        } else if (replace || !old || *old != levels.front().price ||
                   std::ranges::any_of(patch, [&](const auto& row) { return row.price == *old; })) {
            time = update.source_ts_ns.value_or(pop_ts_ns);
            last_update = pop_ts_ns;
        }
    };
    update_side(book.bids, update.bids, book.bid_time_ns, book.bid_update_ns, true);
    update_side(book.asks, update.asks, book.ask_time_ns, book.ask_update_ns, false);
}

}  // namespace

SlotBooks& Books::EnsureSlot(std::uint32_t slot_id) {
    const auto [it, created] = slot_positions_.try_emplace(slot_id, slots_.size());
    if (created) {
        try {
            slots_.emplace_back().slot_id = slot_id;
        } catch (...) {
            slot_positions_.erase(it);
            throw;
        }
    }
    return slots_[it->second];
}

Book* Books::EnsureBook(SlotBooks& slot, const std::string& id) {
    const auto found = slot.book_positions_.find(id);
    if (found != slot.book_positions_.end()) {
        return &slot.books[found->second];
    }
    if (slot.prepared) {
        return nullptr;
    }
    if (slot.books.empty()) {
        slot.books.reserve(64);
        slot.book_positions_.reserve(64);
    }
    slot.books.push_back(Book{.component_id = id, .bids = {}, .asks = {}});
    try {
        slot.book_positions_.emplace(id, slot.books.size() - 1);
    } catch (...) {
        slot.books.pop_back();
        throw;
    }
    return &slot.books.back();
}

void Books::Apply(const transport::BusTick& tick, std::span<const std::uint32_t> already_applied) {
    const std::uint32_t n_shared =
        std::min(tick.n_books, static_cast<std::uint32_t>(tick.books.size()));

    for (const transport::BusSlotTick& slot_tick : tick.slots) {
        if (std::ranges::contains(already_applied, slot_tick.slot_id)) continue;
        SlotBooks& slot = EnsureSlot(slot_tick.slot_id);
        // Shared keyframe only. Later ticks leave n_books at 0.
        if (n_shared > 0) {
            for (std::uint32_t i = 0; i < n_shared; ++i) {
                const transport::BusBookUpdate& update = tick.books[i];
                if (update.component_id.empty()) {
                    continue;
                }
                Book* book = EnsureBook(slot, update.component_id);
                if (book == nullptr) {
                    continue;
                }
                ApplyUpdate(*book, update, tick.pop_ts_ns);
            }
        }
        const std::uint32_t n_books =
            std::min(slot_tick.n_books, static_cast<std::uint32_t>(slot_tick.books.size()));
        for (std::uint32_t i = 0; i < n_books; ++i) {
            const transport::BusBookUpdate& update = slot_tick.books[i];
            if (update.component_id.empty()) {
                continue;
            }
            Book* book = EnsureBook(slot, update.component_id);
            if (book == nullptr) {
                continue;
            }
            ApplyUpdate(*book, update, tick.pop_ts_ns);
        }
    }
}

void Books::Prepare(std::uint32_t slot_id, std::span<const std::string> component_ids) {
    SlotBooks& slot = EnsureSlot(slot_id);
    slot.prepared = false;
    slot.books.clear();
    slot.book_positions_.clear();
    slot.books.reserve(component_ids.size());
    slot.book_positions_.reserve(component_ids.size());
    for (const std::string& id : component_ids) {
        if (!id.empty()) {
            EnsureBook(slot, id);
        }
    }
    slot.prepared = true;
}

bool Books::Drop(std::uint32_t slot_id, const std::string& component_id) {
    for (SlotBooks& slot : slots_) {
        if (slot.slot_id != slot_id) {
            continue;
        }
        const auto found = slot.book_positions_.find(component_id);
        if (found == slot.book_positions_.end()) {
            return false;
        }
        const auto index = found->second;
        slot.book_positions_.erase(found);
        slot.books.erase(slot.books.begin() + index);
        for (std::size_t i = index; i < slot.books.size(); ++i) {
            slot.book_positions_.at(slot.books[i].component_id) = i;
        }
        return true;
    }
    return false;
}

void SlotBooks::DropMany(const std::unordered_set<std::string>& component_ids) {
    if (component_ids.empty()) return;
    const auto removed = std::erase_if(books, [&](const Book& book) {
        if (!component_ids.contains(book.component_id)) return false;
        book_positions_.erase(book.component_id);
        return true;
    });
    if (removed != 0) {
        for (std::size_t i = 0; i < books.size(); ++i) {
            book_positions_.at(books[i].component_id) = i;
        }
    }
}

void Books::DropMany(const std::unordered_set<std::string>& component_ids) {
    for (SlotBooks& slot : slots_) slot.DropMany(component_ids);
}

void Books::DropMany(std::uint32_t slot_id, const std::unordered_set<std::string>& component_ids) {
    for (SlotBooks& slot : slots_) {
        if (slot.slot_id == slot_id) {
            slot.DropMany(component_ids);
            return;
        }
    }
}

void Books::Bind(std::uint32_t slot_id, std::span<const LegDesc> legs, bool by_option_expiry,
                 const HedgeFutureBinding* hedge) {
    for (SlotBooks& slot : slots_) {
        if (slot.slot_id == slot_id) {
            slot.chain = slot.BoundChain(legs, by_option_expiry, hedge);
            return;
        }
    }
}

const Chain* Books::chain(std::uint32_t slot_id) const {
    for (const SlotBooks& slot : slots_) {
        if (slot.slot_id == slot_id) {
            return &slot.chain;
        }
    }
    return nullptr;
}

const Book* SlotBooks::Find(const std::string& component_id) const {
    const auto found = book_positions_.find(component_id);
    return found == book_positions_.end() ? nullptr : &books[found->second];
}

const Book* Books::Find(std::uint32_t slot_id, const std::string& component_id) const {
    for (const SlotBooks& slot : slots_) {
        if (slot.slot_id != slot_id) {
            continue;
        }
        return slot.Find(component_id);
    }
    return nullptr;
}

}  // namespace te
