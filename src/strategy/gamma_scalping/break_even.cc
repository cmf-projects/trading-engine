#include "strategy/gamma_scalping/break_even.hpp"

#include "strategy/gamma_scalping/numeric.hpp"

#include <cmath>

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
    return Pos(horizon.seconds, horizon.year_fraction, horizon.inv_year_fraction, expiry_years) &&
           horizon.year_fraction <= expiry_years;
}

[[nodiscard]] Gate Classify(const TotalBreakEvenMarket& market, const TotalBreakEvenModel& model) noexcept {
    if (!model.model_ok) {
        return Gate::Smile;
    }
    if (!market.quotes_ok || !Pos(market.forward, market.forward * market.forward) || !Finite(market.theta) ||
        !(market.theta < 0.0) || !NonNeg(market.option_round_trip, market.hedge_unit_cost) ||
        (model.break_even_rv && !Pos(*model.break_even_rv)) || !Finite(model.gamma)) {
        return Gate::Input;
    }
    return model.gamma > 0.0 ? Gate::Ok : Gate::Gamma;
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
    if (!Pos(critical)) {
        factors.numerical = true;
        return factors;
    }
    const double ratio = critical / threshold;
    const double retention = 1.0 - ratio;
    const double gamma_net = gamma * retention;
    if (!Finite(ratio, retention, gamma_net)) {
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
    if (!Pos(inv_sqrt)) {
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
        SetIfFinite(out.delta_threshold_multiplier, threshold / factors.critical);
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
    if (costs && !Pos(*costs)) {
        out.status = TotalBreakEvenStatus::InvalidInput;
        return;
    }
    WriteEconomics(out, factors, threshold);
    const auto finish = [&out](TotalBreakEvenStatus status, bool unstable) {
        out.status = status;
        out.unstable = unstable;
    };
    if (factors.numerical || (!factors.solvable && !factors.exceed)) {
        return finish(TotalBreakEvenStatus::NumericalError, true);
    }
    if (factors.exceed) {
        return finish(TotalBreakEvenStatus::HedgeCostsExceedGammaIncome, false);
    }

    double rv = 0;
    if (costs) {
        rv = *costs * factors.inv_sqrt_retention;
    } else {
        const double carry = abs_theta + market.option_round_trip * horizon.inv_year_fraction;
        const double inside = 2.0 * carry / (factors.gamma_net * forward_sq);
        if (!Pos(inside)) {
            return finish(TotalBreakEvenStatus::NumericalError, factors.unstable);
        }
        rv = std::sqrt(inside);
    }
    if (!Pos(rv)) {
        return finish(TotalBreakEvenStatus::NumericalError, true);
    }
    const double hedge_premium = costs ? rv - *costs : 0.0;
    const double total_premium = model.break_even_rv ? rv - *model.break_even_rv : 0.0;
    if (!Finite(hedge_premium, total_premium)) {
        return finish(TotalBreakEvenStatus::NumericalError, factors.unstable);
    }
    out.break_even_rv_total = rv;
    if (costs) {
        out.hedge_rv_cost_premium = hedge_premium;
    }
    if (model.break_even_rv) {
        out.total_rv_cost_premium = total_premium;
    }
    finish(TotalBreakEvenStatus::Valid, factors.unstable);
}

}  // namespace

bool FillTotalBreakEvenGrid(const TotalBreakEvenMarket& market, const TotalBreakEvenModel& model,
                            std::span<const HoldingHorizon> horizons,
                            std::span<const std::optional<double>> break_even_with_costs,
                            std::span<const double> delta_thresholds, double expiry_years,
                            std::span<TotalBreakEven> out) {
    std::size_t count = 0;
    if (break_even_with_costs.size() != horizons.size() ||
        !CheckedProduct(count, horizons.size(), delta_thresholds.size()) || out.size() != count) {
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
        const bool threshold_ok = Pos(threshold);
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
    if (rows.size() != totals.size()) {
        return {};
    }
    return RankStrikes(rows, false, [&](std::size_t i) {
        return totals[i].status == TotalBreakEvenStatus::Valid ? totals[i].break_even_rv_total : std::nullopt;
    });
}

}  // namespace te
