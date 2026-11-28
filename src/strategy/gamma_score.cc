#include "strategy/gamma_score.hpp"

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

}  // namespace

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

}  // namespace te
