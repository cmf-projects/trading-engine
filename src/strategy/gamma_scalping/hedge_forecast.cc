#include "strategy/gamma_scalping/hedge_forecast.hpp"

#include "strategy/gamma_scalping/discrete_hedge.hpp"
#include "strategy/gamma_scalping/numeric.hpp"
#include "strategy/strategy.hpp"

#include <algorithm>
#include <chrono>
#include <random>

namespace te {

double HedgeBandPolicy::Band(double gamma, double delta, double tick, double cost_ticks) const {
    if (UsesFixedHedgeBand())
        return hedge_band;
    double band = 0.5;
    if (std::abs(gamma) > 0 && tick > 0 && cost_ticks > 0 && hedge_multiple > 0)
        band = hedge_multiple * cost_ticks * std::abs(gamma) * tick;
    if (hedge_max_residual_pct)
        band = std::min(band, std::abs(delta) * (*hedge_max_residual_pct / 100));
    return std::max(0.5, band);
}

HedgeDecision DecideDeltaHedge(const HedgeBandPolicy& policy, double futures_per_delta, DeltaGamma greeks,
                               double filled_futures, double tick, double cost_ticks, HedgeAction action) {
    const double delta = futures_per_delta * greeks.delta;
    const double gamma = futures_per_delta * greeks.gamma;
    const double residual = delta + filled_futures;
    const double band = policy.Band(gamma, delta, tick, cost_ticks);
    int order = 0;
    if (action == HedgeAction::Flatten) {
        order = FuturesOrderQuantity(-filled_futures);
    } else if (Finite(residual, gamma) && std::abs(residual) > band) {
        order = FuturesOrderQuantity(-residual);
    }
    return {band, residual, order};
}

namespace {
using Clock = std::chrono::steady_clock;
double Micros(Clock::time_point start) {
    return std::chrono::duration<double, std::micro>(Clock::now() - start).count();
}

struct Initial {
    double position;
    int adjustment;
    double band, residual;
};

Initial Opening(const HedgeContract& c, const HedgeForecastMarket& m, const HedgeBandPolicy& policy) {
    const double starting = c.starting_position.value_or(0);
    const auto hedge = DecideDeltaHedge(policy, c.futures_per_delta, {c.delta, c.gamma},
                                        starting, m.tick, m.cost_ticks);
    return {starting + hedge.order, hedge.order, hedge.band, hedge.residual + hedge.order};
}

bool Analytical(const HedgeContract& c, const Initial& open, const HedgeForecastMarket& m,
                int step_seconds, HedgeForecast& out) {
    const double variance = m.rv * m.rv * (m.holding_seconds / kSecondsPerYear);
    const double delta = c.futures_per_delta * c.delta;
    const auto end = EstimateBrownianFinal(delta, c.futures_per_delta * c.gamma,
                                            m.forward, variance, m.cost_per_contract);
    if (!end.ok)
        return false;

    const double reviews = std::ceil(m.holding_seconds / step_seconds) - 1;
    const double opening_size = std::abs(open.position);
    out.closing = opening_size * m.cost_per_contract;
    out.few_expected_rebalances = true;
    if (reviews == 0 || end.delta_move_std == 0)
        return true;

    // Freeze the band and gamma. Black-76 delta is bounded by the discount factor.
    // The effective delta includes smile sensitivity, so that bound does not apply.
    double min_delta = -INFINITY, max_delta = INFINITY;
    double max_inventory = INFINITY, max_trade = INFINITY;
    if (!c.dynamics) {
        const double limit = c.futures_per_delta * std::max(1., c.option.discount) *
                             (c.right == OptionRight::Call ? 1 : -1);
        min_delta = std::min(0., limit);
        max_delta = std::max(0., limit);
        const double min_position = -std::round(max_delta);
        const double max_position = -std::round(min_delta);
        max_inventory = std::max({opening_size, std::abs(min_position), std::abs(max_position)});
        max_trade = std::max(open.position, max_position) - std::min(open.position, min_position);
    }

    const double threshold = std::max(.5, open.band);
    const auto can_trade = [&](double residual) {
        return std::abs(residual) > open.band && std::abs(residual) >= threshold;
    };
    const bool can_buy = can_trade(std::min(0., min_delta + open.position));
    const bool can_sell = can_trade(std::max(0., max_delta + open.position));
    if ((!can_buy && !can_sell) || max_trade == 0)
        return true;

    // Discrete reviews overshoot the continuous Brownian boundary on average.
    // The correction keeps the reset interval positive even near a half lot.
    const double sd = end.delta_move_std;
    constexpr double kBrownianOvershoot = .5826;
    const double overshoot = kBrownianOvershoot * sd * std::sqrt(step_seconds / m.holding_seconds);
    const double boundary = threshold + overshoot;
    const double lot = std::min(max_trade, std::round(boundary));
    const double cycle_variance = lot * ((2 * threshold - lot) + 2 * overshoot);
    const double first_variance = (boundary - open.residual) * (boundary + open.residual);
    const auto hit_probability = [sd](double distance) {
        return std::erfc(std::max(0., distance) / (std::sqrt(2.) * sd));
    };
    const double buy = can_buy ? hit_probability(boundary + open.residual) : 0;
    const double sell = can_sell ? hit_probability(boundary - open.residual) : 0;
    const double first_hit = buy + sell - buy * sell;
    // Approximate a renewal process with a different distance to the first trade.
    const double max_after_buy = -std::round(min_delta);
    const double min_after_sell = -std::round(max_delta);
    const bool may_repeat = c.dynamics ||
        (can_buy && (can_trade(min_delta + max_after_buy) || can_trade(max_delta + max_after_buy))) ||
        (can_sell && (can_trade(min_delta + min_after_sell) || can_trade(max_delta + min_after_sell)));
    out.count = may_repeat
        ? std::min(reviews, std::max(first_hit, 1 + (sd * sd - first_variance) / cycle_variance))
        : first_hit;
    out.volume = out.count * lot;
    out.few_expected_rebalances = out.count < 1;
    out.rebalance = out.volume * m.cost_per_contract;
    // Liquidation inventory is bounded by reachable targets and by turnover from the opening position.
    const double closing_size = std::clamp(end.expected_absolute_position,
        std::max(0., opening_size - out.volume), std::min(max_inventory, opening_size + out.volume));
    out.closing = closing_size * m.cost_per_contract;
    return NonNeg(out.count, out.volume, out.total());
}

struct PathPoint {
    double forward, log_return, years;
};

struct Simulation {
    double opening = 0;
    double log_strike = 0;
    std::vector<double> totals;
};

DeltaGamma PathGreeks(const HedgeContract& c, Black76 spec, double log_strike, double log_return) {
    if (!c.dynamics)
        return PriceDeltaGamma(c.right, spec);
    // The training forecast evaluates anchored total variance at the new tenor.
    const auto& d = *c.dynamics;
    const double k = log_strike - d.alpha * log_return;
    const double base = d.smile.impliedVolatility(k, spec.expiry);
    spec.vol = base + d.beta * log_return;
    if (!Pos(base, spec.vol))
        return {NAN, NAN};
    const double denom = 2 * spec.expiry * base;
    const double slope = d.smile.firstDerivative(k) / denom;
    const double curvature = d.smile.secondDerivative(k) / denom - slope * slope / base;
    auto g = PriceGreeks(c.right, spec);
    if (!ApplySmileDynamics(g, spec.forward, slope, curvature, d.alpha, d.beta))
        return {NAN, NAN};
    return {g.delta_effective, g.gamma_effective};
}

bool PricePath(const HedgeContract& c, const HedgeForecastMarket& m, const HedgeBandPolicy& policy,
               std::span<const PathPoint> path, Simulation& sim, HedgeForecast& out) {
    double position = sim.opening;
    double count = 0, volume = 0;
    for (const auto& point : path) {
        Black76 spec = c.option;
        spec.forward = point.forward;
        spec.expiry -= point.years;
        if (!(spec.expiry > 0) || !Pos(spec.forward))
            return false;
        if (spec.discount != 1)
            spec.discount = std::pow(spec.discount, spec.expiry / c.option.expiry);

        const auto hedge = PathGreeks(c, spec, sim.log_strike, point.log_return);
        const double delta = hedge.delta * c.futures_per_delta;
        const double gamma = hedge.gamma * c.futures_per_delta;
        if (!Finite(delta, gamma))
            return false;
        const int order = DecideDeltaHedge(policy, c.futures_per_delta, hedge, position,
                                          m.tick, m.cost_ticks).order;
        position += order;
        count += order != 0;
        volume += std::abs(order);
    }
    const auto unwind = DecideDeltaHedge(policy, 0, {}, position, m.tick, m.cost_ticks, HedgeAction::Flatten);
    const double closing = std::abs(unwind.order) * m.cost_per_contract;
    const double total = out.initial + volume * m.cost_per_contract + closing;
    if (!Finite(total))
        return false;
    sim.totals.push_back(total);
    out.count += count;
    out.volume += volume;
    out.closing += closing;
    return true;
}

double Quantile(std::span<const double> sorted, double q) {
    const double i = (sorted.size() - 1) * q;
    return std::lerp(sorted[static_cast<size_t>(i)], sorted[static_cast<size_t>(std::ceil(i))],
                     i - std::floor(i));
}

} // namespace

std::vector<std::optional<HedgeForecast>> ForecastHedges(std::span<const HedgeContract> contracts,
                                                         const HedgeForecastMarket& m,
                                                         const HedgeBandPolicy& policy,
                                                         const HedgeCostSettings& cfg) {
    std::vector<std::optional<HedgeForecast>> result(contracts.size());
    if (contracts.empty() || !cfg.enabled || !Pos(m.forward, m.holding_seconds, m.tick) ||
        !NonNeg(m.rv, m.cost_ticks, m.cost_per_contract) || cfg.time_step_seconds < 1)
        return result;
    const bool mc = cfg.method == HedgeCostMethod::MonteCarlo;
    std::vector<Simulation> sims(mc ? contracts.size() : 0);
    for (size_t i = 0; i < contracts.size(); ++i) {
        const auto start = Clock::now();
        const auto& c = contracts[i];
        if (c.futures_per_delta == 0 || !Pos(c.option.strike, c.option.expiry, c.option.discount, c.option.vol) ||
            !Finite(c.delta * c.futures_per_delta, c.gamma * c.futures_per_delta, c.starting_position.value_or(0)) ||
            m.holding_seconds > c.option.expiry * kSecondsPerYear)
            continue;
        const auto open = Opening(c, m, policy);
        auto& out = result[i].emplace();
        out.initial = std::abs(open.adjustment) * m.cost_per_contract;
        if (mc) {
            sims[i].opening = open.position;
            sims[i].log_strike = std::log(c.option.strike / m.forward);
        } else if (!Analytical(c, open, m, cfg.time_step_seconds, out)) {
            result[i].reset();
            continue;
        }
        out.elapsed_us = Micros(start);
    }
    if (!mc || std::ranges::none_of(result, [](const auto& r) { return r.has_value(); }))
        return result;

    if (cfg.paths < 1)
        return std::vector<std::optional<HedgeForecast>>(contracts.size());
    const int paths = m.rv == 0 ? 1 : cfg.paths;
    std::mt19937_64 rng(cfg.seed);
    std::normal_distribution<double> normal;
    const double dt = cfg.time_step_seconds / kSecondsPerYear;
    const double diffusion = m.rv * std::sqrt(dt);
    const double drift = -0.5 * diffusion * diffusion;
    std::vector<PathPoint> path;
    double path_us = 0;
    for (int p = 0; p < paths; ++p) {
        const auto start = Clock::now();
        path.clear();
        double r = 0;
        // At liquidation only the existing futures are closed. No round trip
        // is made at that instant, including for a final fractional time step.
        for (double t = cfg.time_step_seconds; t < m.holding_seconds; t += cfg.time_step_seconds) {
            r += drift + diffusion * normal(rng);
            path.push_back({m.forward * std::exp(r), r, t / kSecondsPerYear});
        }
        path_us += Micros(start);
        for (size_t i = 0; i < contracts.size(); ++i) {
            if (!result[i])
                continue;
            const auto priced = Clock::now();
            if (!PricePath(contracts[i], m, policy, path, sims[i], *result[i]))
                result[i].reset();
            else
                result[i]->elapsed_us += Micros(priced);
        }
    }
    for (size_t i = 0; i < contracts.size(); ++i) {
        if (!result[i])
            continue;
        const auto start = Clock::now();
        auto& out = *result[i];
        out.count /= paths;
        out.volume /= paths;
        out.closing /= paths;
        out.rebalance = out.volume * m.cost_per_contract;
        auto& totals = sims[i].totals;
        double sum_sq = 0;
        for (double total : totals)
            sum_sq += std::pow(total - out.total(), 2);
        out.stddev = std::sqrt(sum_sq / paths);
        std::sort(totals.begin(), totals.end());
        out.p50 = Quantile(totals, .50);
        out.p90 = Quantile(totals, .90);
        out.p95 = Quantile(totals, .95);
        out.elapsed_us += Micros(start) + path_us / contracts.size();
        if (!Finite(out.total(), out.stddev))
            result[i].reset();
    }
    return result;
}

} // namespace te
