#include "strategy/gamma_scalping/break_even.hpp"

#include <algorithm>
#include <cmath>
#include <limits>

namespace te {
namespace {

enum class Gate { Ok, Smile, Input, Gamma };

struct Factors {
    double critical = 0;
    double ratio = 0;
    double retention = 0;
    double gamma_net = 0;
    double inv_sqrt_retention = 0;
    bool economics = false;
    bool solvable = false;
    bool exceed = false;
    bool unstable = false;
    bool numerical = false;
};

[[nodiscard]] bool HorizonOpen(const HoldingHorizon& horizon, double expiry_years) noexcept {
    return std::isfinite(horizon.seconds) && horizon.seconds > 0.0 && std::isfinite(horizon.year_fraction) &&
           horizon.year_fraction > 0.0 && std::isfinite(horizon.inv_year_fraction) &&
           horizon.inv_year_fraction > 0.0 && std::isfinite(expiry_years) && expiry_years > 0.0 &&
           horizon.year_fraction <= expiry_years;
}

[[nodiscard]] Gate Classify(const TotalBreakEvenMarket& market, const TotalBreakEvenModel& model) noexcept {
    if (!model.model_ok) {
        return Gate::Smile;
    }
    const double forward_sq = market.forward * market.forward;
    if (!market.quotes_ok || !std::isfinite(market.forward) || !(market.forward > 0.0) || !std::isfinite(forward_sq) ||
        !(forward_sq > 0.0) || !std::isfinite(market.theta) || !(market.theta < 0.0) ||
        !std::isfinite(market.option_round_trip) || market.option_round_trip < 0.0 ||
        !std::isfinite(market.hedge_unit_cost) || market.hedge_unit_cost < 0.0) {
        return Gate::Input;
    }
    if (model.break_even_rv && !(std::isfinite(*model.break_even_rv) && *model.break_even_rv > 0.0)) {
        return Gate::Input;
    }
    if (!std::isfinite(model.gamma)) {
        return Gate::Input;
    }
    if (!(model.gamma > 0.0)) {
        return Gate::Gamma;
    }
    return Gate::Ok;
}

[[nodiscard]] Factors MakeFactors(double gamma, double unit, double critical, double threshold) noexcept {
    Factors factors;
    if (unit == 0.0) {
        factors.critical = 0.0;
        factors.ratio = 0.0;
        factors.retention = 1.0;
        factors.gamma_net = gamma;
        factors.inv_sqrt_retention = 1.0;
        factors.economics = true;
        factors.solvable = true;
        return factors;
    }
    if (!std::isfinite(critical) || !(critical > 0.0)) {
        factors.numerical = true;
        return factors;
    }
    const double ratio = critical / threshold;
    const double retention = 1.0 - ratio;
    const double gamma_net = gamma * retention;
    if (!std::isfinite(ratio) || !std::isfinite(retention) || !std::isfinite(gamma_net)) {
        factors.numerical = true;
        factors.unstable = true;
        return factors;
    }
    factors.critical = critical;
    factors.ratio = ratio;
    factors.retention = retention;
    factors.gamma_net = gamma_net;
    factors.economics = true;
    if (!(threshold > critical) || !(retention > 0.0) || !(gamma_net > 0.0)) {
        factors.exceed = true;
        return factors;
    }
    const double inv_sqrt = 1.0 / std::sqrt(retention);
    if (!std::isfinite(inv_sqrt) || !(inv_sqrt > 0.0)) {
        factors.numerical = true;
        factors.unstable = true;
        return factors;
    }
    factors.inv_sqrt_retention = inv_sqrt;
    factors.solvable = true;
    factors.unstable = retention < kBreakEvenRetentionUnstable;
    return factors;
}

void WriteEconomics(TotalBreakEven& out, const Factors& factors, double threshold) noexcept {
    if (!factors.economics) {
        return;
    }
    out.critical_delta_threshold = factors.critical;
    out.hedge_cost_ratio = factors.ratio;
    out.gamma_retention_factor = factors.retention;
    out.gamma_net_of_hedge_costs = factors.gamma_net;
    if (factors.critical > 0.0) {
        const double multiplier = threshold / factors.critical;
        if (std::isfinite(multiplier)) {
            out.delta_threshold_multiplier = multiplier;
        }
    }
}

void FillCell(TotalBreakEven& out, Gate gate, const Factors& factors, const TotalBreakEvenMarket& market,
              const TotalBreakEvenModel& model, const HoldingHorizon& horizon,
              const std::optional<double>& costs, double threshold, bool threshold_ok, double expiry_years,
              double forward_sq, double abs_theta) noexcept {
    out = {};
    out.holding_seconds = horizon.seconds;
    out.delta_threshold = threshold;
    if (gate == Gate::Smile) {
        out.status = TotalBreakEvenStatus::InvalidSmile;
        return;
    }
    if (!HorizonOpen(horizon, expiry_years)) {
        out.status = TotalBreakEvenStatus::InvalidHoldingPeriod;
        return;
    }
    if (gate == Gate::Input) {
        out.status = TotalBreakEvenStatus::InvalidInput;
        return;
    }
    if (gate == Gate::Gamma) {
        out.status = TotalBreakEvenStatus::NonPositiveGamma;
        return;
    }
    if (!threshold_ok) {
        out.status = TotalBreakEvenStatus::InvalidInput;
        return;
    }
    if (costs && !(std::isfinite(*costs) && *costs > 0.0)) {
        out.status = TotalBreakEvenStatus::InvalidInput;
        return;
    }
    if (factors.numerical || (!factors.solvable && !factors.exceed)) {
        WriteEconomics(out, factors, threshold);
        out.status = TotalBreakEvenStatus::NumericalError;
        out.unstable = true;
        return;
    }
    if (factors.exceed) {
        WriteEconomics(out, factors, threshold);
        out.status = TotalBreakEvenStatus::HedgeCostsExceedGammaIncome;
        return;
    }

    double rv = 0;
    if (costs) {
        rv = *costs * factors.inv_sqrt_retention;
    } else {
        const double carry = abs_theta + market.option_round_trip * horizon.inv_year_fraction;
        const double inside = 2.0 * carry / (factors.gamma_net * forward_sq);
        if (!(inside > 0.0) || !std::isfinite(inside)) {
            WriteEconomics(out, factors, threshold);
            out.status = TotalBreakEvenStatus::NumericalError;
            out.unstable = factors.unstable;
            return;
        }
        rv = std::sqrt(inside);
    }
    if (!std::isfinite(rv) || !(rv > 0.0)) {
        WriteEconomics(out, factors, threshold);
        out.status = TotalBreakEvenStatus::NumericalError;
        out.unstable = true;
        return;
    }

    std::optional<double> hedge_premium;
    std::optional<double> total_premium;
    if (costs) {
        const double premium = rv - *costs;
        if (!std::isfinite(premium)) {
            WriteEconomics(out, factors, threshold);
            out.status = TotalBreakEvenStatus::NumericalError;
            out.unstable = factors.unstable;
            return;
        }
        hedge_premium = premium;
    }
    if (model.break_even_rv) {
        const double premium = rv - *model.break_even_rv;
        if (!std::isfinite(premium)) {
            WriteEconomics(out, factors, threshold);
            out.status = TotalBreakEvenStatus::NumericalError;
            out.unstable = factors.unstable;
            return;
        }
        total_premium = premium;
    }
    WriteEconomics(out, factors, threshold);
    out.break_even_rv_total = rv;
    out.hedge_rv_cost_premium = hedge_premium;
    out.total_rv_cost_premium = total_premium;
    out.status = TotalBreakEvenStatus::Valid;
    out.unstable = factors.unstable;
}

[[nodiscard]] bool ScenarioCount(std::size_t horizons, std::size_t thresholds, std::size_t& count) noexcept {
    constexpr std::size_t kMax = std::numeric_limits<std::size_t>::max();
    if (horizons != 0 && thresholds > kMax / horizons) {
        return false;
    }
    count = horizons * thresholds;
    return true;
}

}  // namespace

bool FillTotalBreakEvenGrid(const TotalBreakEvenMarket& market, const TotalBreakEvenModel& model,
                            std::span<const HoldingHorizon> horizons,
                            std::span<const std::optional<double>> break_even_with_costs,
                            std::span<const double> delta_thresholds, double expiry_years,
                            std::span<TotalBreakEven> out) {
    std::size_t count = 0;
    if (break_even_with_costs.size() != horizons.size() ||
        !ScenarioCount(horizons.size(), delta_thresholds.size(), count) || out.size() != count) {
        return false;
    }
    const Gate gate = Classify(market, model);
    const double forward_sq = gate == Gate::Ok ? market.forward * market.forward : 0.0;
    const double abs_theta = gate == Gate::Ok ? std::abs(market.theta) : 0.0;
    const double critical =
        gate == Gate::Ok ? 2.0 * market.hedge_unit_cost * model.gamma : 0.0;
    const std::size_t n_thresholds = delta_thresholds.size();
    for (std::size_t d = 0; d < n_thresholds; ++d) {
        const double threshold = delta_thresholds[d];
        const bool threshold_ok = std::isfinite(threshold) && threshold > 0.0;
        Factors factors;
        if (gate == Gate::Ok && threshold_ok) {
            factors = MakeFactors(model.gamma, market.hedge_unit_cost, critical, threshold);
        }
        for (std::size_t h = 0; h < horizons.size(); ++h) {
            FillCell(out[h * n_thresholds + d], gate, factors, market, model, horizons[h],
                     break_even_with_costs[h], threshold, threshold_ok, expiry_years, forward_sq, abs_theta);
        }
    }
    return true;
}

void FillTotalBreakEven(const TotalBreakEvenMarket& market, const TotalBreakEvenModel& model,
                        const std::optional<double>& break_even_with_costs, double delta_threshold,
                        const HoldingHorizon& horizon, double expiry_years, TotalBreakEven& out) {
    const HoldingHorizon one_horizon[] = {horizon};
    const std::optional<double> one_cost[] = {break_even_with_costs};
    const double one_threshold[] = {delta_threshold};
    if (!FillTotalBreakEvenGrid(market, model, one_horizon, one_cost, one_threshold, expiry_years,
                                std::span<TotalBreakEven>(&out, 1))) {
        out = {};
        out.holding_seconds = horizon.seconds;
        out.delta_threshold = delta_threshold;
        out.status = TotalBreakEvenStatus::InvalidInput;
    }
}

std::vector<double> RankTotalBreakEven(std::span<const StrikeAnalytics> rows,
                                       std::span<const TotalBreakEven> totals) {
    struct Item {
        std::size_t index = 0;
        double strike = 0;
        double rv = 0;
    };
    std::vector<double> order;
    if (rows.size() != totals.size()) {
        return order;
    }
    std::vector<Item> kept;
    kept.reserve(rows.size());
    for (std::size_t i = 0; i < rows.size(); ++i) {
        const TotalBreakEven& row = totals[i];
        if (row.status != TotalBreakEvenStatus::Valid || !row.break_even_rv_total ||
            !std::isfinite(*row.break_even_rv_total)) {
            continue;
        }
        kept.push_back(Item{i, rows[i].strike, *row.break_even_rv_total});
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
