#pragma once

// Checks and small loops shared by the gamma scalping sources. Included by the
// .cc files only, not part of the strategy interface.

#include <algorithm>
#include <cmath>
#include <concepts>
#include <cstddef>
#include <optional>
#include <span>
#include <vector>

namespace te {

// Every argument is finite.
template <std::same_as<double>... T>
[[nodiscard]] inline bool Finite(T... value) noexcept {
    return (std::isfinite(value) && ...);
}

// Every argument is finite and above zero.
template <std::same_as<double>... T>
[[nodiscard]] inline bool Pos(T... value) noexcept {
    return ((std::isfinite(value) && value > 0.0) && ...);
}

// Every argument is finite and not below zero.
template <std::same_as<double>... T>
[[nodiscard]] inline bool NonNeg(T... value) noexcept {
    return ((std::isfinite(value) && value >= 0.0) && ...);
}

[[nodiscard]] inline std::optional<double> IfFinite(double value) noexcept {
    return Finite(value) ? std::optional<double>(value) : std::nullopt;
}

[[nodiscard]] inline std::optional<double> IfPos(double value) noexcept {
    return Pos(value) ? std::optional<double>(value) : std::nullopt;
}

[[nodiscard]] inline std::optional<double> IfNonNeg(double value) noexcept {
    return NonNeg(value) ? std::optional<double>(value) : std::nullopt;
}

// value into slot when it passes the check; the slot is otherwise left as it is.
// Use these to fill a field: assigning the optional returned by IfFinite and
// the like to memory goes through a temporary and stalls on store forwarding.
inline void SetIfFinite(std::optional<double>& slot, double value) noexcept {
    if (Finite(value)) {
        slot = value;
    }
}

inline void SetIfPos(std::optional<double>& slot, double value) noexcept {
    if (Pos(value)) {
        slot = value;
    }
}

inline void SetIfNonNeg(std::optional<double>& slot, double value) noexcept {
    if (NonNeg(value)) {
        slot = value;
    }
}

// a * b * c into out. False when the product does not fit.
[[nodiscard]] inline bool CheckedProduct(std::size_t& out, std::size_t a, std::size_t b, std::size_t c = 1) noexcept {
    std::size_t ab = 0;
    return !__builtin_mul_overflow(a, b, &ab) && !__builtin_mul_overflow(ab, c, &out);
}

// quantity is a whole number of steps, at least one.
[[nodiscard]] inline bool OnStep(double quantity, double step) noexcept {
    const double ticks = quantity / step;
    if (!Pos(quantity, step) || !Finite(ticks)) {
        return false;
    }
    const double nearest = std::round(ticks);
    return nearest >= 1.0 && std::abs(ticks - nearest) <= 1e-8 * std::max(1.0, std::abs(ticks));
}

// A position below this size is flat.
inline constexpr double kFlatQty = 1e-9;

// Books a signed fill into a position: quantity, average entry price, and the
// PnL realized by the part of the fill that closes the position.
inline void ApplyInventory(double& qty, double& avg, double& realized, double signed_qty, double price,
                           double multiplier = 1.0) noexcept {
    if (!Finite(signed_qty, price) || std::abs(signed_qty) < kFlatQty || !(multiplier > 0.0)) {
        return;
    }
    const double next = qty + signed_qty;
    if (std::abs(qty) < kFlatQty || qty * signed_qty > 0.0) {
        avg = std::abs(next) < kFlatQty ? 0.0 : (avg * qty + price * signed_qty) / next;
        qty = next;
        return;
    }
    realized += std::min(std::abs(qty), std::abs(signed_qty)) * (price - avg) * (qty > 0.0 ? 1.0 : -1.0) * multiplier;
    if (std::abs(next) < kFlatQty) {
        qty = 0;
        avg = 0;
        return;
    }
    if (qty * next < 0.0) {
        avg = price;
    }
    qty = next;
}

// Appends value unless the list is full or already holds it.
template <typename T, std::size_t N>
void AddUnique(T (&items)[N], int& count, T value) noexcept {
    if (count < static_cast<int>(N) && std::find(items, items + count, value) == items + count) {
        items[count++] = value;
    }
}

// make(value) for every input, in order. Empty results are left out.
template <typename T, typename Make>
[[nodiscard]] std::vector<T> KeepValid(std::span<const double> values, Make make) {
    std::vector<T> out;
    out.reserve(values.size());
    for (const double value : values) {
        if (const std::optional<T> made = make(value)) {
            out.push_back(*made);
        }
    }
    return out;
}

// Strikes of rows ordered by value(i), ascending unless descending is set.
// A row whose value is empty or not finite is left out. Ties keep the input
// order.
template <typename Rows, typename Value>
[[nodiscard]] std::vector<double> RankStrikes(const Rows& rows, bool descending, Value value) {
    struct Item {
        std::size_t index = 0;
        double strike = 0;
        double key = 0;
    };
    std::vector<Item> kept;
    kept.reserve(rows.size());
    for (std::size_t i = 0; i < rows.size(); ++i) {
        const std::optional<double> found = value(i);
        if (found && std::isfinite(*found)) {
            kept.push_back(Item{i, rows[i].strike, descending ? -*found : *found});
        }
    }
    std::sort(kept.begin(), kept.end(), [](const Item& a, const Item& b) {
        return a.key != b.key ? a.key < b.key : a.index < b.index;
    });
    std::vector<double> order;
    order.reserve(kept.size());
    for (const Item& item : kept) {
        order.push_back(item.strike);
    }
    return order;
}

}  // namespace te
