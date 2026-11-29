#include "strategy/gamma_scalping/gamma_score.hpp"

#include <algorithm>
#include <cmath>

namespace te {
namespace {

[[nodiscard]] bool UsableTheta(double theta, double theta_abs_min) noexcept {
    return std::isfinite(theta) && std::isfinite(theta_abs_min) && theta_abs_min >= 0.0 && theta < 0.0 &&
           std::abs(theta) > theta_abs_min;
}

[[nodiscard]] std::optional<double> Score(double forward, double gamma, double theta, double theta_abs_min) {
    if (!(forward > 0.0) || !std::isfinite(forward) || !std::isfinite(gamma) ||
        !UsableTheta(theta, theta_abs_min)) {
        return std::nullopt;
    }
    const double score = gamma * forward * forward / std::abs(theta);
    if (!std::isfinite(score)) {
        return std::nullopt;
    }
    return score;
}

[[nodiscard]] std::optional<double> BreakEven(const std::optional<double>& score) {
    if (!score || !std::isfinite(*score) || !(*score > 0.0)) {
        return std::nullopt;
    }
    const double rv = std::sqrt(2.0 / *score);
    if (!std::isfinite(rv) || !(rv > 0.0)) {
        return std::nullopt;
    }
    return rv;
}

[[nodiscard]] std::optional<double> BreakEvenWithCost(const std::optional<double>& bare, double gamma,
                                                      double forward, double theta, double round_trip,
                                                      double inv_year) {
    if (!(gamma > 0.0) || !(forward > 0.0) || !std::isfinite(forward) || !std::isfinite(gamma) ||
        !std::isfinite(theta) || !(theta < 0.0) || !std::isfinite(round_trip) || !(round_trip >= 0.0) ||
        !std::isfinite(inv_year) || !(inv_year > 0.0)) {
        return std::nullopt;
    }
    const double extra = 2.0 * round_trip * inv_year / (gamma * forward * forward);
    double inside = 0;
    if (bare && std::isfinite(*bare) && *bare > 0.0) {
        inside = *bare * *bare + extra;
    } else {
        inside = 2.0 * (std::abs(theta) + round_trip * inv_year) / (gamma * forward * forward);
    }
    if (!(inside > 0.0) || !std::isfinite(inside)) {
        return std::nullopt;
    }
    const double rv = std::sqrt(inside);
    if (!std::isfinite(rv)) {
        return std::nullopt;
    }
    return rv;
}

}  // namespace

TradeCost MakeTradeCost(double bid, double ask, double fee, bool quotes_live) {
    TradeCost cost;
    if (!quotes_live || !std::isfinite(bid) || !std::isfinite(ask) || !(bid >= 0.0) || !(ask >= bid) ||
        !std::isfinite(fee) || !(fee >= 0.0)) {
        return cost;
    }
    cost.spread = ask - bid;
    cost.round_trip = *cost.spread + 2.0 * fee;
    if (!std::isfinite(*cost.spread) || !std::isfinite(*cost.round_trip)) {
        return {};
    }
    return cost;
}

std::optional<HoldingHorizon> MakeHoldingHorizon(double seconds) {
    if (!std::isfinite(seconds) || !(seconds > 0.0)) {
        return std::nullopt;
    }
    HoldingHorizon horizon;
    horizon.seconds = seconds;
    horizon.year_fraction = seconds / kSecondsPerYear;
    if (!(horizon.year_fraction > 0.0) || !std::isfinite(horizon.year_fraction)) {
        return std::nullopt;
    }
    horizon.inv_year_fraction = 1.0 / horizon.year_fraction;
    return horizon;
}

std::span<const double> DefaultHoldingSeconds() {
    static constexpr double kSeconds[] = {
        3600.0,     4.0 * 3600.0, 12.0 * 3600.0, 86400.0, 3.0 * 86400.0,
        7.0 * 86400.0, 14.0 * 86400.0, 30.0 * 86400.0,
    };
    return kSeconds;
}

bool FillGammaScores(StrikeAnalytics& row, double forward, double theta, double theta_abs_min,
                     bool effective_ok) {
    row.gamma_score = Score(forward, row.gamma, theta, theta_abs_min);
    if (effective_ok) {
        row.gamma_effective_score = Score(forward, row.gamma_effective, theta, theta_abs_min);
    } else {
        row.gamma_effective_score = std::nullopt;
    }
    row.break_even_rv = BreakEven(row.gamma_score);
    row.break_even_rv_effective = BreakEven(row.gamma_effective_score);
    return row.gamma_score.has_value();
}

void FillCostBreakEven(const StrikeAnalytics& row, double forward, double theta, double expiry_years,
                       const TradeCost& cost, const HoldingHorizon& horizon, HorizonCost& out) {
    out = {};
    out.holding_seconds = horizon.seconds;
    if (!cost.round_trip || !(horizon.year_fraction > 0.0) || !std::isfinite(expiry_years) ||
        !(expiry_years > 0.0) || horizon.year_fraction > expiry_years) {
        return;
    }
    out.break_even_rv_with_costs = BreakEvenWithCost(row.break_even_rv, row.gamma, forward, theta,
                                                     *cost.round_trip, horizon.inv_year_fraction);
    out.break_even_rv_effective_with_costs =
        BreakEvenWithCost(row.break_even_rv_effective, row.gamma_effective, forward, theta, *cost.round_trip,
                          horizon.inv_year_fraction);
    if (out.break_even_rv_with_costs && row.break_even_rv) {
        out.break_even_rv_cost_premium = *out.break_even_rv_with_costs - *row.break_even_rv;
    }
    if (out.break_even_rv_effective_with_costs && row.break_even_rv_effective) {
        out.break_even_rv_effective_cost_premium =
            *out.break_even_rv_effective_with_costs - *row.break_even_rv_effective;
    }
}

std::vector<double> RankLongGamma(std::span<const StrikeAnalytics> rows, GammaRankKind kind) {
    struct Item {
        std::size_t index = 0;
        double strike = 0;
        double score = 0;
    };
    std::vector<Item> kept;
    kept.reserve(rows.size());
    for (std::size_t i = 0; i < rows.size(); ++i) {
        const StrikeAnalytics& row = rows[i];
        const double gamma = kind == GammaRankKind::Classic ? row.gamma : row.gamma_effective;
        const std::optional<double> score =
            kind == GammaRankKind::Classic ? row.gamma_score : row.gamma_effective_score;
        if (!(gamma > 0.0) || !score || !std::isfinite(*score)) {
            continue;
        }
        kept.push_back(Item{i, row.strike, *score});
    }
    std::stable_sort(kept.begin(), kept.end(), [](const Item& a, const Item& b) {
        if (a.score != b.score) {
            return a.score > b.score;
        }
        return a.index < b.index;
    });
    std::vector<double> order;
    order.reserve(kept.size());
    for (const Item& item : kept) {
        order.push_back(item.strike);
    }
    return order;
}

std::vector<double> RankBreakEven(std::span<const StrikeAnalytics> rows, GammaRankKind kind) {
    struct Item {
        std::size_t index = 0;
        double strike = 0;
        double rv = 0;
    };
    std::vector<Item> kept;
    kept.reserve(rows.size());
    for (std::size_t i = 0; i < rows.size(); ++i) {
        const StrikeAnalytics& row = rows[i];
        const std::optional<double> rv =
            kind == GammaRankKind::Classic ? row.break_even_rv : row.break_even_rv_effective;
        if (!rv || !std::isfinite(*rv)) {
            continue;
        }
        kept.push_back(Item{i, row.strike, *rv});
    }
    std::stable_sort(kept.begin(), kept.end(), [](const Item& a, const Item& b) {
        if (a.rv != b.rv) {
            return a.rv < b.rv;
        }
        return a.index < b.index;
    });
    std::vector<double> order;
    order.reserve(kept.size());
    for (const Item& item : kept) {
        order.push_back(item.strike);
    }
    return order;
}

std::vector<double> RankCostBreakEven(std::span<const StrikeAnalytics> rows, std::span<const HorizonCost> costs,
                                      GammaRankKind kind) {
    struct Item {
        std::size_t index = 0;
        double strike = 0;
        double rv = 0;
    };
    std::vector<double> order;
    if (rows.size() != costs.size()) {
        return order;
    }
    std::vector<Item> kept;
    kept.reserve(rows.size());
    for (std::size_t i = 0; i < rows.size(); ++i) {
        const std::optional<double> rv = kind == GammaRankKind::Classic
                                             ? costs[i].break_even_rv_with_costs
                                             : costs[i].break_even_rv_effective_with_costs;
        if (!rv || !std::isfinite(*rv)) {
            continue;
        }
        kept.push_back(Item{i, rows[i].strike, *rv});
    }
    std::stable_sort(kept.begin(), kept.end(), [](const Item& a, const Item& b) {
        if (a.rv != b.rv) {
            return a.rv < b.rv;
        }
        return a.index < b.index;
    });
    order.reserve(kept.size());
    for (const Item& item : kept) {
        order.push_back(item.strike);
    }
    return order;
}

}  // namespace te
