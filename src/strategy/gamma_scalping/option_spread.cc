#include "strategy/gamma_scalping/option_spread.hpp"
#include "strategy/gamma_scalping/numeric.hpp"
#include <algorithm>
#include <numeric>

namespace te {
OptionSpreadQuote OptionSpreadAt(const Book& book, double tick, std::uint64_t now, std::uint64_t max_age) {
    const auto top = [&](const std::vector<Level>& side) -> std::optional<double> {
        if (side.empty() || !side.front().qty) {
            return {};
        }
        return PriceToDouble(side.front().price, tick);
    };
    OptionSpreadQuote q{top(book.bids), top(book.asks), {}, "ok"};
    if (!q.bid || !q.ask) {
        q.status = !q.bid && !q.ask ? "empty" : (!q.bid ? "missing_bid" : "missing_ask");
    } else if (!Pos(*q.bid, *q.ask) || *q.bid > *q.ask) {
        q.status = "invalid_quote";
    } else if (!book.fresh(now, max_age)) {
        q.status = "stale";
    } else {
        q.mid = std::midpoint(*q.bid, *q.ask);
    }
    return q;
}

std::optional<OptionRoundTrip> MakeOptionRoundTrip(double quantity, double multiplier, double bid, double ask,
                                                   double fees) {
    if (!Pos(quantity, multiplier, bid) || !Finite(ask) || !(ask >= bid) || !NonNeg(fees)) {
        return std::nullopt;
    }
    const double mid = std::midpoint(bid, ask);
    const double scale = quantity * multiplier;
    OptionRoundTrip cost;
    cost.entry = scale * (ask - mid);
    cost.exit_estimate = scale * (mid - bid);
    cost.fees = fees;
    cost.round_trip = cost.entry + cost.exit_estimate + fees;
    if (!NonNeg(cost.round_trip)) {
        return std::nullopt;
    }
    return cost;
}

std::optional<ExpectedOptionCost> EstimateOptionCost(const OptionSpreadQuote& q, std::uint64_t qty, double scale,
                                                     double entry_rate, double exit_rate) {
    if (q.status != "ok" || !q.mid || !q.bid || !q.ask || !NonNeg(entry_rate, exit_rate) ||
        *q.mid != std::midpoint(*q.bid, *q.ask)) {
        return {};
    }
    if (qty == 0 && Pos(scale, *q.bid) && Finite(*q.ask) && *q.ask >= *q.bid) {
        return ExpectedOptionCost{};
    }
    const double entry_fee = qty * entry_rate;
    const double exit_fee = qty * exit_rate;
    const auto cost = MakeOptionRoundTrip(static_cast<double>(qty), scale, *q.bid, *q.ask, entry_fee + exit_fee);
    if (!cost) {
        return {};
    }
    return ExpectedOptionCost{cost->entry, cost->exit_estimate, entry_fee, exit_fee, cost->round_trip};
}

OptionFillCost MeasureOptionFill(double pos, int sign, std::uint64_t qty, double price, double mid, double scale,
                                 double entry_rate, double exit_rate) {
    OptionFillCost c;
    c.closing_qty = std::min(static_cast<double>(qty), std::max(0., -sign * pos));
    c.opening_qty = static_cast<double>(qty) - c.closing_qty;
    c.commission = c.opening_qty * entry_rate + c.closing_qty * exit_rate;
    if (Pos(mid, scale) && NonNeg(price)) {
        c.spread = IfFinite(sign * (price - mid) * scale * static_cast<double>(qty));
    }
    return c;
}
} // namespace te
