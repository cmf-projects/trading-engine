#include "strategy/gamma_scalping/dynamic_hedge.hpp"

#include <algorithm>
#include <cmath>

namespace te {
namespace {

constexpr double kDefaultMultipliers[] = {1.5, 2.0, 3.0, 5.0, 10.0, 20.0};

// Lets a net delta that landed on the boundary survive a rounding error.
constexpr double kTriggerSlack = 1e-12;

[[nodiscard]] bool BandUsable(const DeltaThresholdBand& band) noexcept {
    return std::isfinite(band.min_delta_threshold) && band.min_delta_threshold > 0.0 &&
           std::isfinite(band.max_delta_threshold) && band.max_delta_threshold >= band.min_delta_threshold;
}

[[nodiscard]] bool MultiplierUsable(const HedgeMultiplier& multiplier) noexcept {
    return std::isfinite(multiplier.multiplier) && multiplier.multiplier >= 1.0 &&
           std::isfinite(multiplier.inv_multiplier) && multiplier.inv_multiplier > 0.0 &&
           !(multiplier.inv_multiplier > 1.0);
}

[[nodiscard]] bool NeedsHedge(double net_delta, double threshold) noexcept {
    const double slack = kTriggerSlack * std::max(1.0, threshold);
    return std::abs(net_delta) + slack >= threshold;
}

enum class Prep { Ok, Smile, Input };

[[nodiscard]] Prep Classify(const DynamicHedgeView& view, const DeltaThresholdBand& band) noexcept {
    if (view.model == DeltaHedgeModel::StickyMoneyness && !view.model_ok) {
        return Prep::Smile;
    }
    if (!std::isfinite(view.forward) || !(view.forward > 0.0) || !std::isfinite(view.gamma) ||
        !std::isfinite(view.delta) || !std::isfinite(view.hedge_position) || !std::isfinite(view.hedge_unit_cost) ||
        view.hedge_unit_cost < 0.0 || !BandUsable(band)) {
        return Prep::Input;
    }
    if (view.critical_delta_threshold &&
        !(std::isfinite(*view.critical_delta_threshold) && *view.critical_delta_threshold >= 0.0)) {
        return Prep::Input;
    }
    return Prep::Ok;
}

void ClearSignal(DynamicHedge& out) noexcept {
    out.should_hedge = false;
    out.target_hedge_trade = 0.0;
    out.estimated_hedge_trade_cost = 0.0;
}

void ApplyOne(DynamicHedge& out, const DynamicHedgeView& view, const DeltaThresholdBand& band,
              const HedgeMultiplier& multiplier, double abs_gamma, double critical) noexcept {
    out = {};
    out.threshold_multiplier = multiplier.multiplier;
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
    double dynamic = raw;
    if (raw < band.min_delta_threshold) {
        dynamic = band.min_delta_threshold;
        out.is_min_threshold_applied = true;
    } else if (raw > band.max_delta_threshold) {
        dynamic = band.max_delta_threshold;
        out.is_max_threshold_applied = true;
    }
    if (!std::isfinite(dynamic) || !(dynamic > 0.0)) {
        out.status = DynamicHedgeStatus::NumericalError;
        return;
    }

    out.critical_delta_threshold = critical;
    out.raw_delta_threshold = raw;
    out.dynamic_delta_threshold = dynamic;
    out.max_residual_delta = dynamic;
    out.residual_delta_rms = dynamic / std::sqrt(6.0);
    if (!std::isfinite(out.residual_delta_rms)) {
        out.status = DynamicHedgeStatus::NumericalError;
        return;
    }
    if (critical > 0.0) {
        const double actual = dynamic / critical;
        if (!std::isfinite(actual) || !(actual > 0.0)) {
            out.status = DynamicHedgeStatus::NumericalError;
            return;
        }
        out.actual_threshold_multiplier = actual;
        out.is_below_critical_threshold = !(dynamic > critical);
    }

    const bool long_gamma = view.gamma > 0.0;
    if (view.gamma != 0.0) {
        const double price = dynamic / abs_gamma;
        const double relative = price / view.forward;
        const double bps = relative * 10000.0;
        if (!std::isfinite(price) || !(price > 0.0) || !std::isfinite(relative) || !std::isfinite(bps)) {
            out.status = DynamicHedgeStatus::NumericalError;
            ClearSignal(out);
            return;
        }
        out.hedge_price_threshold = price;
        out.hedge_relative_price_threshold = relative;
        out.hedge_price_threshold_bps = bps;
    }
    if (long_gamma) {
        double ratio = 0.0;
        double retention = 0.0;
        if (view.hedge_unit_cost == 0.0) {
            ratio = 0.0;
            retention = 1.0;
        } else if (!out.is_min_threshold_applied && !out.is_max_threshold_applied) {
            ratio = multiplier.inv_multiplier;
            retention = 1.0 - multiplier.inv_multiplier;
        } else {
            ratio = critical / dynamic;
            retention = 1.0 - ratio;
        }
        if (!std::isfinite(ratio) || !std::isfinite(retention)) {
            out.status = DynamicHedgeStatus::NumericalError;
            ClearSignal(out);
            return;
        }
        out.hedge_cost_ratio = ratio;
        out.gamma_retention_factor = retention;
    }

    const double net = view.delta + view.hedge_position;
    if (!std::isfinite(net)) {
        out.status = DynamicHedgeStatus::NumericalError;
        ClearSignal(out);
        return;
    }
    out.net_delta = net;
    if (!view.quotes_fresh) {
        out.status = DynamicHedgeStatus::StaleMarketData;
        ClearSignal(out);
        return;
    }
    out.status = DynamicHedgeStatus::Valid;
    if (NeedsHedge(net, dynamic)) {
        out.should_hedge = true;
        out.target_hedge_trade = -net;
        const double cost = std::abs(out.target_hedge_trade) * view.hedge_unit_cost;
        if (!std::isfinite(cost) || cost < 0.0) {
            out.status = DynamicHedgeStatus::NumericalError;
            ClearSignal(out);
            return;
        }
        out.estimated_hedge_trade_cost = cost;
    }
}

}  // namespace

std::optional<HedgeMultiplier> MakeHedgeMultiplier(double multiplier) {
    if (!std::isfinite(multiplier) || !(multiplier >= 1.0)) {
        return std::nullopt;
    }
    const double inv = 1.0 / multiplier;
    if (!std::isfinite(inv) || !(inv > 0.0) || inv > 1.0) {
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
    double critical = 0.0;
    if (prep == Prep::Ok) {
        critical = view.critical_delta_threshold ? *view.critical_delta_threshold
                                                 : 2.0 * view.hedge_unit_cost * abs_gamma;
    }
    for (std::size_t i = 0; i < multipliers.size(); ++i) {
        DynamicHedge& row = out[i];
        if (prep == Prep::Smile) {
            row = {};
            row.threshold_multiplier = multipliers[i].multiplier;
            row.status = DynamicHedgeStatus::InvalidSmile;
            continue;
        }
        if (prep == Prep::Input) {
            row = {};
            row.threshold_multiplier = multipliers[i].multiplier;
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
        out.threshold_multiplier = multiplier.multiplier;
        out.status = DynamicHedgeStatus::InvalidInput;
    }
}

}  // namespace te
