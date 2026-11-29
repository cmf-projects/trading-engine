#include "strategy/gamma_scalping/dynamic_hedge.hpp"

#include "strategy/gamma_scalping/numeric.hpp"

#include <algorithm>
#include <cmath>

namespace te {
namespace {

constexpr double kDefaultMultipliers[] = {1.5, 2.0, 3.0, 5.0, 10.0, 20.0};

// Lets a net delta that landed on the boundary survive a rounding error.
constexpr double kTriggerSlack = 1e-12;

[[nodiscard]] bool BandUsable(const DeltaThresholdBand& band) noexcept {
    return Pos(band.min_delta_threshold) && Finite(band.max_delta_threshold) &&
           band.max_delta_threshold >= band.min_delta_threshold;
}

[[nodiscard]] bool MultiplierUsable(const HedgeMultiplier& multiplier) noexcept {
    return Finite(multiplier.multiplier) && multiplier.multiplier >= 1.0 && Pos(multiplier.inv_multiplier) &&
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
    if (!Pos(view.forward) || !Finite(view.gamma, view.delta, view.hedge_position) ||
        !NonNeg(view.hedge_unit_cost) || !BandUsable(band) ||
        (view.critical_delta_threshold && !NonNeg(*view.critical_delta_threshold))) {
        return Prep::Input;
    }
    return Prep::Ok;
}

void ApplyOne(DynamicHedge& out, const DynamicHedgeView& view, const DeltaThresholdBand& band,
              const HedgeMultiplier& multiplier, double abs_gamma, double critical) noexcept {
    out = {};
    out.threshold_multiplier = multiplier.multiplier;
    // A row that stops early carries no hedge signal.
    const auto stop = [&out](DynamicHedgeStatus status) {
        out.status = status;
        out.should_hedge = false;
        out.target_hedge_trade = 0.0;
        out.estimated_hedge_trade_cost = 0.0;
    };
    if (!MultiplierUsable(multiplier)) {
        return stop(DynamicHedgeStatus::InvalidInput);
    }
    const double raw = multiplier.multiplier * critical;
    if (!NonNeg(critical, raw)) {
        return stop(DynamicHedgeStatus::NumericalError);
    }
    double dynamic = raw;
    if (raw < band.min_delta_threshold) {
        dynamic = band.min_delta_threshold;
        out.is_min_threshold_applied = true;
    } else if (raw > band.max_delta_threshold) {
        dynamic = band.max_delta_threshold;
        out.is_max_threshold_applied = true;
    }
    if (!Pos(dynamic)) {
        return stop(DynamicHedgeStatus::NumericalError);
    }

    out.critical_delta_threshold = critical;
    out.raw_delta_threshold = raw;
    out.dynamic_delta_threshold = dynamic;
    out.max_residual_delta = dynamic;
    out.residual_delta_rms = dynamic / std::sqrt(6.0);
    if (!Finite(out.residual_delta_rms)) {
        return stop(DynamicHedgeStatus::NumericalError);
    }
    if (critical > 0.0) {
        const double actual = dynamic / critical;
        if (!Pos(actual)) {
            return stop(DynamicHedgeStatus::NumericalError);
        }
        out.actual_threshold_multiplier = actual;
        out.is_below_critical_threshold = !(dynamic > critical);
    }

    if (view.gamma != 0.0) {
        const double price = dynamic / abs_gamma;
        const double relative = price / view.forward;
        const double bps = relative * 10000.0;
        if (!Pos(price) || !Finite(relative, bps)) {
            return stop(DynamicHedgeStatus::NumericalError);
        }
        out.hedge_price_threshold = price;
        out.hedge_relative_price_threshold = relative;
        out.hedge_price_threshold_bps = bps;
    }
    if (view.gamma > 0.0) {
        double ratio = 0.0;
        if (view.hedge_unit_cost == 0.0) {
            ratio = 0.0;
        } else if (!out.is_min_threshold_applied && !out.is_max_threshold_applied) {
            ratio = multiplier.inv_multiplier;
        } else {
            ratio = critical / dynamic;
        }
        const double retention = 1.0 - ratio;
        if (!Finite(ratio, retention)) {
            return stop(DynamicHedgeStatus::NumericalError);
        }
        out.hedge_cost_ratio = ratio;
        out.gamma_retention_factor = retention;
    }

    const double net = view.delta + view.hedge_position;
    if (!Finite(net)) {
        return stop(DynamicHedgeStatus::NumericalError);
    }
    out.net_delta = net;
    if (!view.quotes_fresh) {
        return stop(DynamicHedgeStatus::StaleMarketData);
    }
    out.status = DynamicHedgeStatus::Valid;
    if (NeedsHedge(net, dynamic)) {
        const double cost = std::abs(net) * view.hedge_unit_cost;
        if (!NonNeg(cost)) {
            return stop(DynamicHedgeStatus::NumericalError);
        }
        out.should_hedge = true;
        out.target_hedge_trade = -net;
        out.estimated_hedge_trade_cost = cost;
    }
}

}  // namespace

std::optional<HedgeMultiplier> MakeHedgeMultiplier(double multiplier) {
    const HedgeMultiplier made{multiplier, 1.0 / multiplier};
    return MultiplierUsable(made) ? std::optional<HedgeMultiplier>(made) : std::nullopt;
}

std::vector<HedgeMultiplier> MakeHedgeMultipliers(std::span<const double> multipliers) {
    return KeepValid<HedgeMultiplier>(multipliers, MakeHedgeMultiplier);
}

std::span<const double> DefaultHedgeMultipliers() { return kDefaultMultipliers; }

std::optional<DeltaThresholdBand> MakeDeltaThresholdBand(double min_delta_threshold, double max_delta_threshold) {
    const DeltaThresholdBand band{min_delta_threshold, max_delta_threshold};
    return BandUsable(band) ? std::optional<DeltaThresholdBand>(band) : std::nullopt;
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
        if (prep != Prep::Ok) {
            row = {};
            row.threshold_multiplier = multipliers[i].multiplier;
            row.status = prep == Prep::Smile ? DynamicHedgeStatus::InvalidSmile : DynamicHedgeStatus::InvalidInput;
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
