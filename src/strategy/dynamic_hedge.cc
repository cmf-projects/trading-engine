#include "strategy/dynamic_hedge.hpp"

#include <algorithm>
#include <cmath>

namespace te {
namespace {

constexpr double kDefaultMultipliers[] = {1.25, 1.5, 2.0, 3.0, 5.0, 10.0, 20.0};

// Lets a residual that landed on the boundary survive a rounding error.
constexpr double kTriggerSlack = 1e-12;

[[nodiscard]] bool BandUsable(const DeltaThresholdBand& band) noexcept {
    return std::isfinite(band.min_delta_threshold) && band.min_delta_threshold > 0.0 &&
           std::isfinite(band.max_delta_threshold) && band.max_delta_threshold >= band.min_delta_threshold;
}

[[nodiscard]] bool MultiplierUsable(const HedgeMultiplier& multiplier) noexcept {
    return std::isfinite(multiplier.multiplier) && multiplier.multiplier > 1.0 &&
           std::isfinite(multiplier.inv_multiplier) && multiplier.inv_multiplier > 0.0 &&
           multiplier.inv_multiplier < 1.0;
}

[[nodiscard]] bool NeedsHedge(double residual, double applied) noexcept {
    const double slack = kTriggerSlack * std::max(1.0, applied);
    return std::abs(residual) + slack >= applied;
}

enum class Prep { Ok, Smile, Input };

[[nodiscard]] Prep Classify(const DynamicHedgeView& view, const DeltaThresholdBand& band) noexcept {
    if (view.model == DeltaHedgeModel::StickyMoneyness && !view.model_ok) {
        return Prep::Smile;
    }
    if (!std::isfinite(view.gamma) || !std::isfinite(view.delta) || !std::isfinite(view.futures_position) ||
        !std::isfinite(view.hedge_unit_cost) || view.hedge_unit_cost < 0.0 || !BandUsable(band)) {
        return Prep::Input;
    }
    if (view.break_even_rv_with_costs &&
        !(std::isfinite(*view.break_even_rv_with_costs) && *view.break_even_rv_with_costs > 0.0)) {
        return Prep::Input;
    }
    return Prep::Ok;
}

void ClearSignal(DynamicHedge& out) noexcept {
    out.hedge_required = false;
    out.hedge_quantity = 0.0;
}

void ApplyOne(DynamicHedge& out, const DynamicHedgeView& view, const DeltaThresholdBand& band,
              const HedgeMultiplier& multiplier, double abs_gamma, double critical) noexcept {
    out = {};
    out.hedge_threshold_multiplier = multiplier.multiplier;
    if (!MultiplierUsable(multiplier)) {
        out.status = DynamicHedgeStatus::InvalidInput;
        return;
    }
    if (!std::isfinite(critical) || critical < 0.0) {
        out.status = DynamicHedgeStatus::NumericalError;
        return;
    }

    const double raw = multiplier.multiplier * critical;
    if (!std::isfinite(raw) || raw < 0.0) {
        out.status = DynamicHedgeStatus::NumericalError;
        return;
    }
    double applied = raw;
    if (raw < band.min_delta_threshold) {
        applied = band.min_delta_threshold;
        out.min_threshold_applied = true;
    } else if (raw > band.max_delta_threshold) {
        applied = band.max_delta_threshold;
        out.max_threshold_applied = true;
    }
    if (!std::isfinite(applied) || !(applied > 0.0)) {
        out.status = DynamicHedgeStatus::NumericalError;
        return;
    }

    out.critical_delta_threshold = critical;
    out.raw_delta_threshold = raw;
    out.applied_delta_threshold = applied;

    const bool long_gamma = view.gamma > 0.0;
    const bool zero_gamma = view.gamma == 0.0;
    if (!zero_gamma) {
        const double price = applied / abs_gamma;
        if (!std::isfinite(price) || !(price > 0.0)) {
            out.status = DynamicHedgeStatus::NumericalError;
            ClearSignal(out);
            return;
        }
        out.hedge_price_threshold = price;
    }
    if (long_gamma) {
        double ratio = 0.0;
        double retention = 0.0;
        if (view.hedge_unit_cost == 0.0) {
            ratio = 0.0;
            retention = 1.0;
        } else if (!out.min_threshold_applied && !out.max_threshold_applied) {
            ratio = multiplier.inv_multiplier;
            retention = 1.0 - multiplier.inv_multiplier;
        } else {
            ratio = critical / applied;
            retention = 1.0 - ratio;
        }
        if (!std::isfinite(ratio) || !std::isfinite(retention)) {
            out.status = DynamicHedgeStatus::NumericalError;
            ClearSignal(out);
            return;
        }
        out.hedge_cost_ratio = ratio;
        out.gamma_retention_factor = retention;
        if (retention > 0.0 && view.break_even_rv_with_costs) {
            const double rv = *view.break_even_rv_with_costs / std::sqrt(retention);
            if (std::isfinite(rv) && rv > 0.0) {
                out.break_even_rv_total = rv;
            }
        }
    }

    const double residual = view.delta + view.futures_position;
    if (!std::isfinite(residual)) {
        out.status = DynamicHedgeStatus::NumericalError;
        ClearSignal(out);
        return;
    }
    out.residual_delta = residual;

    const bool conflict = out.max_threshold_applied && !(applied > critical);
    if (!view.quotes_fresh) {
        out.status = DynamicHedgeStatus::StaleMarketData;
        ClearSignal(out);
        return;
    }
    if (conflict) {
        out.status = DynamicHedgeStatus::RiskCostConflict;
    } else {
        out.status = DynamicHedgeStatus::Valid;
    }
    if (NeedsHedge(residual, applied)) {
        out.hedge_required = true;
        out.hedge_quantity = -residual;
    }
}

}  // namespace

std::optional<HedgeMultiplier> MakeHedgeMultiplier(double multiplier) {
    if (!std::isfinite(multiplier) || !(multiplier > 1.0)) {
        return std::nullopt;
    }
    const double inv = 1.0 / multiplier;
    if (!std::isfinite(inv) || !(inv > 0.0) || !(inv < 1.0)) {
        return std::nullopt;
    }
    return HedgeMultiplier{multiplier, inv};
}

std::vector<HedgeMultiplier> MakeHedgeMultipliers(std::span<const double> multipliers) {
    std::vector<HedgeMultiplier> out;
    out.reserve(multipliers.size());
    for (const double multiplier : multipliers) {
        if (const std::optional<HedgeMultiplier> scenario = MakeHedgeMultiplier(multiplier)) {
            out.push_back(*scenario);
        }
    }
    return out;
}

std::span<const double> DefaultHedgeMultipliers() { return kDefaultMultipliers; }

std::optional<DeltaThresholdBand> MakeDeltaThresholdBand(double min_delta_threshold, double max_delta_threshold) {
    DeltaThresholdBand band;
    band.min_delta_threshold = min_delta_threshold;
    band.max_delta_threshold = max_delta_threshold;
    if (!BandUsable(band)) {
        return std::nullopt;
    }
    return band;
}

bool FillDynamicHedgeGrid(const DynamicHedgeView& view, const DeltaThresholdBand& band,
                          std::span<const HedgeMultiplier> multipliers, std::span<DynamicHedge> out) {
    if (out.size() != multipliers.size()) {
        return false;
    }
    const Prep prep = Classify(view, band);
    const double abs_gamma = std::abs(view.gamma);
    const double critical = prep == Prep::Ok ? 2.0 * view.hedge_unit_cost * abs_gamma : 0.0;
    for (std::size_t i = 0; i < multipliers.size(); ++i) {
        DynamicHedge& row = out[i];
        if (prep == Prep::Smile) {
            row = {};
            row.hedge_threshold_multiplier = multipliers[i].multiplier;
            row.status = DynamicHedgeStatus::InvalidSmile;
            continue;
        }
        if (prep == Prep::Input) {
            row = {};
            row.hedge_threshold_multiplier = multipliers[i].multiplier;
            row.status = DynamicHedgeStatus::InvalidInput;
            continue;
        }
        ApplyOne(row, view, band, multipliers[i], abs_gamma, critical);
    }
    return true;
}

void FillDynamicHedge(const DynamicHedgeView& view, const DeltaThresholdBand& band,
                      const HedgeMultiplier& multiplier, DynamicHedge& out) {
    const HedgeMultiplier one[] = {multiplier};
    if (!FillDynamicHedgeGrid(view, band, one, std::span<DynamicHedge>(&out, 1))) {
        out = {};
        out.hedge_threshold_multiplier = multiplier.multiplier;
        out.status = DynamicHedgeStatus::InvalidInput;
    }
}

}  // namespace te
