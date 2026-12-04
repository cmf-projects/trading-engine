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

double FuturesHedgeTarget(double delta, double position, double band) {
    return std::abs(delta + position) > band ? -delta : position;
}

namespace {
using Clock = std::chrono::steady_clock;
double Micros(Clock::time_point start) {
    return std::chrono::duration<double, std::micro>(Clock::now() - start).count();
}

struct Initial {
    double position;
    int adjustment;
    double band, gamma;
};

Initial Opening(const HedgeContract& c, const HedgeForecastMarket& m, const HedgeBandPolicy& policy) {
    const double delta = c.futures_per_delta * c.delta;
    const double gamma = c.futures_per_delta * c.gamma;
    const double band = policy.Band(gamma, delta, m.tick, m.cost_ticks);
    const double starting = c.starting_position.value_or(0);
    const double target = c.starting_position ? FuturesHedgeTarget(delta, starting, band) : -delta;
    const int adjustment = FuturesOrderQuantity(target - starting);
    return {starting + adjustment, adjustment, band, gamma};
}

bool Analytical(const Initial& open, const HedgeForecastMarket& m, HedgeForecast& out) {
    const double variance = m.rv * m.rv * (m.holding_seconds / kSecondsPerYear);
    const auto end = EstimateBrownianFinal(open.position, open.gamma, m.forward, variance, m.cost_per_contract);
    if (!end.ok)
        return false;
    // Half a contract is the first executable boundary. An actual hit
    // trades an integer lot; the expectation across paths stays fractional.
    const double band = std::max(0.5, open.band);
    out.count = std::pow(end.delta_move_std / band, 2);
    out.volume = out.count * std::max(1., std::round(band));
    out.few_expected_rebalances = out.count < 1;
    out.rebalance = out.volume * m.cost_per_contract;
    // The change in absolute inventory cannot exceed all intervening trades.
    out.closing = std::min(end.estimated_cost, std::abs(open.position) * m.cost_per_contract + out.rebalance);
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
        const double band = policy.Band(gamma, delta, m.tick, m.cost_ticks);
        const int order = FuturesOrderQuantity(FuturesHedgeTarget(delta, position, band) - position);
        position += order;
        count += order != 0;
        volume += std::abs(order);
    }
    const double closing = std::abs(position) * m.cost_per_contract;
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
        !NonNeg(m.rv, m.cost_ticks, m.cost_per_contract))
        return result;
    const bool mc = cfg.method == HedgeCostMethod::MonteCarlo;
    std::vector<Simulation> sims(mc ? contracts.size() : 0);
    for (size_t i = 0; i < contracts.size(); ++i) {
        const auto start = Clock::now();
        const auto& c = contracts[i];
        if (!Pos(c.futures_per_delta, c.option.strike, c.option.expiry, c.option.discount, c.option.vol) ||
            !Finite(c.delta * c.futures_per_delta, c.gamma * c.futures_per_delta, c.starting_position.value_or(0)) ||
            m.holding_seconds > c.option.expiry * kSecondsPerYear)
            continue;
        const auto open = Opening(c, m, policy);
        auto& out = result[i].emplace();
        out.initial = std::abs(open.adjustment) * m.cost_per_contract;
        if (mc) {
            sims[i].opening = open.position;
            sims[i].log_strike = std::log(c.option.strike / m.forward);
        } else if (!Analytical(open, m, out)) {
            result[i].reset();
            continue;
        }
        out.elapsed_us = Micros(start);
    }
    if (!mc || std::ranges::none_of(result, [](const auto& r) { return r.has_value(); }))
        return result;

    if (cfg.paths < 1 || cfg.time_step_seconds < 1)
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
