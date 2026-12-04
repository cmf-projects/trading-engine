#pragma once

#include "book/book.hpp"
#include <string_view>

namespace te {
// Prices per quoted unit; mid exists only for a fresh executable two-sided touch.
struct OptionSpreadQuote {
    std::optional<double> bid, ask, mid;
    std::string_view status;
    bool operator==(const OptionSpreadQuote&) const = default;
};
OptionSpreadQuote OptionSpreadAt(const Book& book, double tick, std::uint64_t now, std::uint64_t max_age);

struct OptionRoundTrip {
    double entry = 0;
    double exit_estimate = 0;
    double fees = 0;
    double round_trip = 0;
};

// Fees are already money. The spread is in premium points.
[[nodiscard]] std::optional<OptionRoundTrip> MakeOptionRoundTrip(double quantity, double multiplier, double bid,
                                                                 double ask, double fees);

struct ExpectedOptionCost {
    double entry_spread, exit_spread, entry_commission, exit_commission, total;
};
// scale = contract multiplier * quote-currency to PnL-currency FX.
// Commission rates are per contract per leg, already in PnL currency.
std::optional<ExpectedOptionCost> EstimateOptionCost(const OptionSpreadQuote&, std::uint64_t qty, double scale,
                                                     double entry_rate, double exit_rate);

struct OptionFillCost {
    double opening_qty = 0, closing_qty = 0, commission = 0;
    std::optional<double> spread;
};
OptionFillCost MeasureOptionFill(double previous_position, int sign, std::uint64_t qty, double fill_price,
                                 double decision_mid, double scale, double entry_rate, double exit_rate);
} // namespace te
