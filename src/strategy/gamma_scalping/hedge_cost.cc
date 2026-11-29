#include "strategy/gamma_scalping/hedge_cost.hpp"

#include "strategy/gamma_scalping/numeric.hpp"

#include <cmath>

namespace te {
namespace {

constexpr double kDefaultVols[] = {0.10, 0.20, 0.30, 0.40, 0.50, 0.75, 1.00};
constexpr double kDefaultThresholds[] = {0.01, 0.02, 0.05, 0.10, 0.20};

void WriteSide(bool ok, double gamma, double gamma_sq, double price_variance, const DeltaThresholdScenario& band,
               bool have_unit, double unit, std::optional<double>& price, std::optional<double>& count,
               std::optional<double>& cost) noexcept {
    if (!ok || !Finite(gamma) || !NonNeg(gamma_sq)) {
        return;
    }
    if (gamma == 0.0) {
        count = 0.0;
        if (have_unit) {
            cost = 0.0;
        }
        return;
    }
    SetIfPos(price, band.delta_threshold / std::abs(gamma));
    const double hits = gamma_sq * price_variance * band.inv_delta_threshold_sq;
    if (!NonNeg(hits)) {
        return;
    }
    count = hits;
    if (have_unit) {
        SetIfNonNeg(cost, unit * gamma_sq * price_variance * band.inv_delta_threshold);
    }
}

void Publish(HedgeCostEstimate& out, const OptionHedgeGamma& option, double price_variance, bool variance_ok,
             bool have_unit, double unit, const HoldingHorizon& horizon, const RealizedVolScenario& vol,
             const DeltaThresholdScenario& band) noexcept {
    out = {};
    out.holding_seconds = horizon.seconds;
    out.realized_volatility = vol.realized_volatility;
    out.delta_threshold = band.delta_threshold;
    if (!variance_ok || !Pos(band.delta_threshold, band.inv_delta_threshold, band.inv_delta_threshold_sq)) {
        return;
    }
    if (have_unit) {
        SetIfNonNeg(out.hedge_trade_cost, band.delta_threshold * unit);
    }
    WriteSide(option.classic_ok, option.gamma, option.gamma_sq, price_variance, band, have_unit, unit,
              out.hedge_price_threshold, out.expected_hedge_count, out.expected_hedge_cost);
    WriteSide(option.effective_ok, option.gamma_effective, option.gamma_effective_sq, price_variance, band,
              have_unit, unit, out.hedge_price_threshold_effective, out.expected_hedge_count_effective,
              out.expected_hedge_cost_effective);
}

}  // namespace

std::optional<RealizedVolScenario> MakeVolScenario(double realized_volatility) {
    const double sq = realized_volatility * realized_volatility;
    if (!NonNeg(realized_volatility) || !Finite(sq)) {
        return std::nullopt;
    }
    return RealizedVolScenario{realized_volatility, sq};
}

std::optional<DeltaThresholdScenario> MakeDeltaThreshold(double delta_threshold) {
    const double inv = 1.0 / delta_threshold;
    const double inv_sq = inv * inv;
    if (!Pos(delta_threshold) || !Finite(inv, inv_sq)) {
        return std::nullopt;
    }
    return DeltaThresholdScenario{delta_threshold, inv, inv_sq};
}

std::vector<RealizedVolScenario> MakeVolScenarios(std::span<const double> realized_volatilities) {
    return KeepValid<RealizedVolScenario>(realized_volatilities, MakeVolScenario);
}

std::vector<DeltaThresholdScenario> MakeDeltaThresholds(std::span<const double> delta_thresholds) {
    return KeepValid<DeltaThresholdScenario>(delta_thresholds, MakeDeltaThreshold);
}

std::span<const double> DefaultRealizedVolatilities() { return kDefaultVols; }

std::span<const double> DefaultDeltaThresholds() { return kDefaultThresholds; }

FuturesHedgeMarket MakeFuturesHedgeMarket(double forward, double bid, double ask, double fee, double slippage,
                                          bool quotes_live) {
    FuturesHedgeMarket book;
    if (Pos(forward) && Finite(forward * forward)) {
        book.forward = forward;
        book.forward_sq = forward * forward;
    }
    if (!quotes_live || !Pos(bid) || !Finite(ask) || !(ask >= bid) || !NonNeg(fee, slippage)) {
        return book;
    }
    const double spread = ask - bid;
    const double unit = spread * 0.5 + fee + slippage;
    if (!Finite(spread) || !NonNeg(unit)) {
        return book;
    }
    book.futures_spread = spread;
    book.hedge_unit_cost = unit;
    return book;
}

OptionHedgeGamma MakeOptionHedgeGamma(double gamma, double gamma_effective, bool effective_ok) {
    OptionHedgeGamma row;
    if (Finite(gamma, gamma * gamma)) {
        row.gamma = gamma;
        row.gamma_sq = gamma * gamma;
        row.classic_ok = true;
    }
    if (effective_ok && Finite(gamma_effective, gamma_effective * gamma_effective)) {
        row.gamma_effective = gamma_effective;
        row.gamma_effective_sq = gamma_effective * gamma_effective;
        row.effective_ok = true;
    }
    return row;
}

bool FillHedgeGrid(const OptionHedgeGamma& option, const FuturesHedgeMarket& book,
                   std::span<const HoldingHorizon> horizons, std::span<const RealizedVolScenario> vols,
                   std::span<const DeltaThresholdScenario> bands, double expiry_years,
                   std::span<HedgeCostEstimate> out) {
    std::size_t count = 0;
    if (!CheckedProduct(count, vols.size(), bands.size(), horizons.size()) || out.size() != count) {
        return false;
    }
    const bool forward_ok = Pos(book.forward, book.forward_sq);
    const bool have_unit = book.hedge_unit_cost.has_value() && NonNeg(*book.hedge_unit_cost);
    const double unit = have_unit ? *book.hedge_unit_cost : 0.0;

    std::size_t index = 0;
    for (const HoldingHorizon& horizon : horizons) {
        const bool horizon_ok =
            Pos(horizon.year_fraction, expiry_years) && horizon.year_fraction <= expiry_years;
        for (const RealizedVolScenario& vol : vols) {
            double price_variance = 0;
            bool variance_ok = false;
            if (horizon_ok && forward_ok && NonNeg(vol.realized_volatility, vol.realized_volatility_sq)) {
                price_variance = book.forward_sq * vol.realized_volatility_sq * horizon.year_fraction;
                variance_ok = NonNeg(price_variance);
            }
            for (const DeltaThresholdScenario& band : bands) {
                Publish(out[index], option, price_variance, variance_ok, have_unit, unit, horizon, vol, band);
                ++index;
            }
        }
    }
    return true;
}

void FillHedgeCost(const OptionHedgeGamma& option, const FuturesHedgeMarket& book, const HoldingHorizon& horizon,
                   const RealizedVolScenario& vol, const DeltaThresholdScenario& band, double expiry_years,
                   HedgeCostEstimate& out) {
    const HoldingHorizon one_horizon[] = {horizon};
    const RealizedVolScenario one_vol[] = {vol};
    const DeltaThresholdScenario one_band[] = {band};
    if (!FillHedgeGrid(option, book, one_horizon, one_vol, one_band, expiry_years,
                       std::span<HedgeCostEstimate>(&out, 1))) {
        out = {};
        out.holding_seconds = horizon.seconds;
        out.realized_volatility = vol.realized_volatility;
        out.delta_threshold = band.delta_threshold;
    }
}

}  // namespace te
