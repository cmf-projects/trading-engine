#include "strategy/gamma_scalping/gamma_score.hpp"

#include "strategy/gamma_scalping/numeric.hpp"

#include <cmath>

namespace te {
namespace {

[[nodiscard]] bool UsableTheta(double theta, double theta_abs_min) noexcept {
    return Finite(theta) && NonNeg(theta_abs_min) && theta < 0.0 && std::abs(theta) > theta_abs_min;
}

[[nodiscard]] std::optional<double> Score(double forward, double gamma, double theta, double theta_abs_min) {
    if (!Pos(forward) || !Finite(gamma) || !UsableTheta(theta, theta_abs_min)) {
        return std::nullopt;
    }
    return IfFinite(gamma * forward * forward / std::abs(theta));
}

[[nodiscard]] std::optional<double> BreakEven(const std::optional<double>& score) {
    if (!score || !Pos(*score)) {
        return std::nullopt;
    }
    return IfPos(std::sqrt(2.0 / *score));
}

[[nodiscard]] std::optional<double> BreakEvenWithCost(const std::optional<double>& bare, double gamma,
                                                      double forward, double theta, double round_trip,
                                                      double inv_year) {
    if (!Pos(gamma, forward, inv_year) || !NonNeg(round_trip) || !Finite(theta) || !(theta < 0.0)) {
        return std::nullopt;
    }
    const double extra = 2.0 * round_trip * inv_year / (gamma * forward * forward);
    const double inside = bare && Pos(*bare)
                              ? *bare * *bare + extra
                              : 2.0 * (std::abs(theta) + round_trip * inv_year) / (gamma * forward * forward);
    if (!Pos(inside)) {
        return std::nullopt;
    }
    return IfFinite(std::sqrt(inside));
}

}  // namespace

TradeCost MakeTradeCost(double bid, double ask, double fee, bool quotes_live) {
    TradeCost cost;
    if (!quotes_live || !NonNeg(bid, fee) || !Finite(ask) || !(ask >= bid)) {
        return cost;
    }
    cost.spread = ask - bid;
    cost.round_trip = *cost.spread + 2.0 * fee;
    if (!Finite(*cost.spread, *cost.round_trip)) {
        return {};
    }
    return cost;
}

std::optional<HoldingHorizon> MakeHoldingHorizon(double seconds) {
    if (!Pos(seconds)) {
        return std::nullopt;
    }
    HoldingHorizon horizon;
    horizon.seconds = seconds;
    horizon.year_fraction = seconds / kSecondsPerYear;
    if (!Pos(horizon.year_fraction)) {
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
    row.gamma_effective_score =
        effective_ok ? Score(forward, row.gamma_effective, theta, theta_abs_min) : std::nullopt;
    row.break_even_rv = BreakEven(row.gamma_score);
    row.break_even_rv_effective = BreakEven(row.gamma_effective_score);
    return row.gamma_score.has_value();
}

void FillLongGammaMetrics(StrikeAnalytics& row, double forward, double theta, double ask, double multiplier) {
    row.gamma_exposure.reset();
    row.gamma_efficiency.reset();
    row.gamma_score.reset();
    row.break_even_rv.reset();
    if (!Pos(forward, multiplier) || !NonNeg(row.gamma)) {
        return;
    }
    const long double exposure = static_cast<long double>(row.gamma) * forward * forward;
    row.gamma_exposure = IfFinite(static_cast<double>(exposure * multiplier));
    // M cancels from all ratios. Keep intermediate products outside double range.
    if (Pos(ask)) {
        row.gamma_efficiency = IfFinite(static_cast<double>(exposure / ask));
    }
    if (!Finite(theta)) {
        return;
    }
    const double decay = std::abs(theta);
    if (decay > 0) {
        row.gamma_score = IfFinite(static_cast<double>(exposure / decay));
    }
    if (exposure > 0) {
        row.break_even_rv = IfFinite(static_cast<double>(std::sqrt(2.L * decay / exposure)));
    }
}

void FillCostBreakEven(const StrikeAnalytics& row, double forward, double theta, double expiry_years,
                       const TradeCost& cost, const HoldingHorizon& horizon, HorizonCost& out) {
    out = {};
    out.holding_seconds = horizon.seconds;
    if (!cost.round_trip || !(horizon.year_fraction > 0.0) || !Pos(expiry_years) ||
        horizon.year_fraction > expiry_years) {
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
    const bool classic = kind == GammaRankKind::Classic;
    return RankStrikes(rows, true, [&](std::size_t i) {
        const StrikeAnalytics& row = rows[i];
        const std::optional<double>& score = classic ? row.gamma_score : row.gamma_effective_score;
        return (classic ? row.gamma : row.gamma_effective) > 0.0 ? score : std::nullopt;
    });
}

std::vector<double> RankBreakEven(std::span<const StrikeAnalytics> rows, GammaRankKind kind) {
    return RankStrikes(rows, false, [&](std::size_t i) {
        return kind == GammaRankKind::Classic ? rows[i].break_even_rv : rows[i].break_even_rv_effective;
    });
}

std::vector<double> RankCostBreakEven(std::span<const StrikeAnalytics> rows, std::span<const HorizonCost> costs,
                                      GammaRankKind kind) {
    if (rows.size() != costs.size()) {
        return {};
    }
    return RankStrikes(rows, false, [&](std::size_t i) {
        return kind == GammaRankKind::Classic ? costs[i].break_even_rv_with_costs
                                              : costs[i].break_even_rv_effective_with_costs;
    });
}

}  // namespace te
