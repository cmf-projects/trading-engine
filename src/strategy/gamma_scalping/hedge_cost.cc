#include "strategy/gamma_scalping/hedge_cost.hpp"

#include <cmath>
#include <limits>

namespace te {
namespace {

constexpr double kDefaultVols[] = {0.10, 0.20, 0.30, 0.40, 0.50, 0.75, 1.00};
constexpr double kDefaultThresholds[] = {0.01, 0.02, 0.05, 0.10, 0.20};

[[nodiscard]] bool FiniteNonNegative(double value) noexcept {
    return std::isfinite(value) && value >= 0.0;
}

[[nodiscard]] bool BandUsable(const DeltaThresholdScenario& band) noexcept {
    return std::isfinite(band.delta_threshold) && band.delta_threshold > 0.0 &&
           std::isfinite(band.inv_delta_threshold) && band.inv_delta_threshold > 0.0 &&
           std::isfinite(band.inv_delta_threshold_sq) && band.inv_delta_threshold_sq > 0.0;
}

[[nodiscard]] bool VolUsable(const RealizedVolScenario& vol) noexcept {
    return FiniteNonNegative(vol.realized_volatility) && FiniteNonNegative(vol.realized_volatility_sq);
}

[[nodiscard]] bool ForwardReady(const FuturesHedgeMarket& book) noexcept {
    return std::isfinite(book.forward) && book.forward > 0.0 && std::isfinite(book.forward_sq) &&
           book.forward_sq > 0.0;
}

[[nodiscard]] bool HorizonOpen(const HoldingHorizon& horizon, double expiry_years) noexcept {
    return std::isfinite(horizon.year_fraction) && horizon.year_fraction > 0.0 &&
           std::isfinite(expiry_years) && expiry_years > 0.0 && horizon.year_fraction <= expiry_years;
}

void WriteSide(bool ok, double gamma, double gamma_sq, double price_variance, const DeltaThresholdScenario& band,
               bool have_unit, double unit, std::optional<double>& price, std::optional<double>& count,
               std::optional<double>& cost) noexcept {
    if (!ok || !std::isfinite(gamma) || !FiniteNonNegative(gamma_sq)) {
        return;
    }
    if (gamma == 0.0) {
        count = 0.0;
        if (have_unit) {
            cost = 0.0;
        }
        return;
    }
    const double level = band.delta_threshold / std::abs(gamma);
    if (std::isfinite(level) && level > 0.0) {
        price = level;
    }
    const double hits = gamma_sq * price_variance * band.inv_delta_threshold_sq;
    if (!FiniteNonNegative(hits)) {
        return;
    }
    count = hits;
    if (!have_unit) {
        return;
    }
    const double expected = unit * gamma_sq * price_variance * band.inv_delta_threshold;
    if (FiniteNonNegative(expected)) {
        cost = expected;
    }
}

void Publish(HedgeCostEstimate& out, const OptionHedgeGamma& option, double price_variance, bool variance_ok,
             bool have_unit, double unit, const HoldingHorizon& horizon, const RealizedVolScenario& vol,
             const DeltaThresholdScenario& band) noexcept {
    out = {};
    out.holding_seconds = horizon.seconds;
    out.realized_volatility = vol.realized_volatility;
    out.delta_threshold = band.delta_threshold;
    if (!variance_ok || !BandUsable(band)) {
        return;
    }
    if (have_unit) {
        const double trade = band.delta_threshold * unit;
        if (std::isfinite(trade) && trade >= 0.0) {
            out.hedge_trade_cost = trade;
        }
    }
    WriteSide(option.classic_ok, option.gamma, option.gamma_sq, price_variance, band, have_unit, unit,
              out.hedge_price_threshold, out.expected_hedge_count, out.expected_hedge_cost);
    WriteSide(option.effective_ok, option.gamma_effective, option.gamma_effective_sq, price_variance, band,
              have_unit, unit, out.hedge_price_threshold_effective, out.expected_hedge_count_effective,
              out.expected_hedge_cost_effective);
}

[[nodiscard]] bool ScenarioCount(std::size_t horizons, std::size_t vols, std::size_t bands,
                                 std::size_t& count) noexcept {
    constexpr std::size_t kMax = std::numeric_limits<std::size_t>::max();
    if (vols != 0 && bands > kMax / vols) {
        return false;
    }
    const std::size_t per_horizon = vols * bands;
    if (horizons != 0 && per_horizon > kMax / horizons) {
        return false;
    }
    count = horizons * per_horizon;
    return true;
}

}  // namespace

std::optional<RealizedVolScenario> MakeVolScenario(double realized_volatility) {
    if (!FiniteNonNegative(realized_volatility)) {
        return std::nullopt;
    }
    const double sq = realized_volatility * realized_volatility;
    if (!std::isfinite(sq)) {
        return std::nullopt;
    }
    return RealizedVolScenario{realized_volatility, sq};
}

std::optional<DeltaThresholdScenario> MakeDeltaThreshold(double delta_threshold) {
    if (!std::isfinite(delta_threshold) || !(delta_threshold > 0.0)) {
        return std::nullopt;
    }
    const double inv = 1.0 / delta_threshold;
    const double inv_sq = inv * inv;
    if (!std::isfinite(inv) || !std::isfinite(inv_sq)) {
        return std::nullopt;
    }
    return DeltaThresholdScenario{delta_threshold, inv, inv_sq};
}

std::vector<RealizedVolScenario> MakeVolScenarios(std::span<const double> realized_volatilities) {
    std::vector<RealizedVolScenario> out;
    out.reserve(realized_volatilities.size());
    for (const double realized : realized_volatilities) {
        if (const std::optional<RealizedVolScenario> scenario = MakeVolScenario(realized)) {
            out.push_back(*scenario);
        }
    }
    return out;
}

std::vector<DeltaThresholdScenario> MakeDeltaThresholds(std::span<const double> delta_thresholds) {
    std::vector<DeltaThresholdScenario> out;
    out.reserve(delta_thresholds.size());
    for (const double threshold : delta_thresholds) {
        if (const std::optional<DeltaThresholdScenario> band = MakeDeltaThreshold(threshold)) {
            out.push_back(*band);
        }
    }
    return out;
}

std::span<const double> DefaultRealizedVolatilities() { return kDefaultVols; }

std::span<const double> DefaultDeltaThresholds() { return kDefaultThresholds; }

FuturesHedgeMarket MakeFuturesHedgeMarket(double forward, double bid, double ask, double fee, double slippage,
                                          bool quotes_live) {
    FuturesHedgeMarket book;
    if (std::isfinite(forward) && forward > 0.0) {
        const double sq = forward * forward;
        if (std::isfinite(sq)) {
            book.forward = forward;
            book.forward_sq = sq;
        }
    }
    if (!quotes_live || !std::isfinite(bid) || !(bid > 0.0) || !std::isfinite(ask) || !(ask >= bid) ||
        !FiniteNonNegative(fee) || !FiniteNonNegative(slippage)) {
        return book;
    }
    const double spread = ask - bid;
    const double unit = spread * 0.5 + fee + slippage;
    if (!std::isfinite(spread) || !FiniteNonNegative(unit)) {
        return book;
    }
    book.futures_spread = spread;
    book.hedge_unit_cost = unit;
    return book;
}

OptionHedgeGamma MakeOptionHedgeGamma(double gamma, double gamma_effective, bool effective_ok) {
    OptionHedgeGamma row;
    if (std::isfinite(gamma)) {
        const double sq = gamma * gamma;
        if (std::isfinite(sq)) {
            row.gamma = gamma;
            row.gamma_sq = sq;
            row.classic_ok = true;
        }
    }
    if (effective_ok && std::isfinite(gamma_effective)) {
        const double sq = gamma_effective * gamma_effective;
        if (std::isfinite(sq)) {
            row.gamma_effective = gamma_effective;
            row.gamma_effective_sq = sq;
            row.effective_ok = true;
        }
    }
    return row;
}

bool FillHedgeGrid(const OptionHedgeGamma& option, const FuturesHedgeMarket& book,
                   std::span<const HoldingHorizon> horizons, std::span<const RealizedVolScenario> vols,
                   std::span<const DeltaThresholdScenario> bands, double expiry_years,
                   std::span<HedgeCostEstimate> out) {
    std::size_t count = 0;
    if (!ScenarioCount(horizons.size(), vols.size(), bands.size(), count) || out.size() != count) {
        return false;
    }
    const bool forward_ok = ForwardReady(book);
    const bool have_unit = book.hedge_unit_cost.has_value() && FiniteNonNegative(*book.hedge_unit_cost);
    const double unit = have_unit ? *book.hedge_unit_cost : 0.0;

    std::size_t index = 0;
    for (const HoldingHorizon& horizon : horizons) {
        const bool horizon_ok = HorizonOpen(horizon, expiry_years);
        for (const RealizedVolScenario& vol : vols) {
            double price_variance = 0;
            bool variance_ok = false;
            if (horizon_ok && forward_ok && VolUsable(vol)) {
                price_variance = book.forward_sq * vol.realized_volatility_sq * horizon.year_fraction;
                variance_ok = FiniteNonNegative(price_variance);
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
