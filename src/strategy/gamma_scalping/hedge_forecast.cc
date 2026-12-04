#include "strategy/gamma_scalping/hedge_forecast.hpp"
#include "strategy/gamma_scalping/gamma_score.hpp"

#include "strategy/gamma_scalping/numeric.hpp"
#include "strategy/strategy.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <limits>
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
        if (Finite(filled_futures)) {
            constexpr double cap = kMaxFuturesOrderQuantity;
            order = FuturesOrderQuantity(std::clamp(-filled_futures, -cap, cap));
        }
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

bool NoFutureTrade(const HedgeContract& c, double position, const HedgeBandPolicy& policy) {
    if (c.dynamics)
        return false;
    // Black-76 delta stays between zero and the signed discount factor.
    // Over the remaining tenor the discount moves from its current value toward 1.
    const double limit = c.futures_per_delta * std::max(1., c.option.discount) * static_cast<int>(c.right);
    if (!Finite(limit, position + limit) || std::abs(position) > kMaxFuturesOrderQuantity ||
        std::abs(position + limit) > kMaxFuturesOrderQuantity)
        return false;
    HedgeBandPolicy minimum;
    minimum.hedge_band = policy.UsesFixedHedgeBand() ? policy.hedge_band : .5;
    return DecideDeltaHedge(minimum, 1, {}, position, 0, 0).order == 0 &&
           DecideDeltaHedge(minimum, 1, {limit, 0}, position, 0, 0).order == 0;
}

struct ReviewPoint {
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
    if (!Pos(base))
        return {NAN, NAN};
    spec.vol = base + d.beta * log_return;
    if (!Pos(spec.vol)) {
        spec.vol = base;
        return PriceDeltaGamma(c.right, spec);
    }
    const double denom = 2 * spec.expiry * base;
    const double slope = d.smile.firstDerivative(k) / denom;
    const double curvature = d.smile.secondDerivative(k) / denom - slope * slope / base;
    auto g = PriceGreeks(c.right, spec);
    if (!ApplySmileDynamics(g, spec.forward, slope, curvature, d.alpha, d.beta)) {
        spec.vol = base;
        return PriceDeltaGamma(c.right, spec);
    }
    return {g.delta_effective, g.gamma_effective};
}

DeltaGamma ReviewGreeks(const HedgeContract& c, double log_strike, const ReviewPoint& point) {
    Black76 spec = c.option;
    spec.forward = point.forward;
    spec.expiry -= point.years;
    if (!Pos(spec.expiry, spec.forward))
        return {NAN, NAN};
    if (spec.discount != 1)
        spec.discount = std::pow(spec.discount, spec.expiry / c.option.expiry);
    return PathGreeks(c, spec, log_strike, point.log_return);
}

bool PricePath(const HedgeContract& c, const HedgeForecastMarket& m, const HedgeBandPolicy& policy,
               std::span<const ReviewPoint> path, bool collect_distribution, Simulation& sim, HedgeForecast& out) {
    double position = sim.opening;
    double count = 0, volume = 0;
    for (const auto& point : path) {
        const auto greeks = ReviewGreeks(c, sim.log_strike, point);
        if (!Finite(greeks.delta * c.futures_per_delta, greeks.gamma * c.futures_per_delta))
            return false;
        const int order = DecideDeltaHedge(policy, c.futures_per_delta, greeks, position,
                                          m.tick, m.cost_ticks).order;
        position += order;
        count += order != 0;
        volume += std::abs(order);
    }
    const double closing = std::abs(position) * m.cost_per_contract;
    const double total = out.initial + volume * m.cost_per_contract + closing;
    if (!Finite(total))
        return false;
    if (collect_distribution)
        sim.totals.push_back(total);
    out.count += count;
    out.volume += volume;
    out.closing += closing;
    return true;
}

// Each cell stores the joint mass of its log-forward and filled futures inventory.
struct InventoryMass {
    double position;
    double probability;
};

using PriceCell = std::vector<InventoryMass>;

void AddMass(PriceCell& cell, double position, double probability) {
    for (auto& state : cell) {
        if (state.position == position) {
            state.probability += probability;
            return;
        }
    }
    cell.push_back({position, probability});
}

// Integrate the normal increment over the destination cells. Fold the two
// extreme tails into the end cells. Correct for the variance added by binning.
constexpr int kStepRadius = 8;
constexpr double kCellWidth = .5;
constexpr double kTailStddev = 7;
const auto kGaussianCdf = [] {
    std::array<double, 2 * kStepRadius + 2> boundaries{};
    const double denominator = std::sqrt(2 * (1 - kCellWidth * kCellWidth / 12));
    for (int j = -kStepRadius; j < kStepRadius; ++j)
        boundaries[j + kStepRadius + 1] = .5 * std::erfc(-(j + .5) * kCellWidth / denominator);
    boundaries.back() = 1;
    return boundaries;
}();

bool PriceAnalytical(const HedgeContract& c, const HedgeForecastMarket& market, const HedgeBandPolicy& policy,
                     int step, double opening, double log_strike, HedgeForecast& out) {
    const double diffusion = market.rv * std::sqrt(step / kSecondsPerYear);
    const double drift = -.5 * diffusion * diffusion;
    const double width = kCellWidth * diffusion;
    if (!Finite(drift))
        return false;
    const int jump = width > 0 ? kStepRadius : 0;
    const double reviews = std::ceil(market.holding_seconds / step) - 1;
    const double cells_per_side = jump == 0 ? 0 : std::ceil(kTailStddev * std::sqrt(reviews) / kCellWidth);
    if (cells_per_side >= std::numeric_limits<int>::max() / 2)
        return false;
    const int extent = static_cast<int>(cells_per_side);
    std::vector<PriceCell> current(2 * extent + 1), next(current.size());
    current[extent].push_back({opening, 1});
    int previous_radius = 0;
    double log_mean = 0;
    for (double t = step; t < market.holding_seconds; t += step) {
        log_mean += drift;
        const int radius = jump == 0 ? 0 : std::min(previous_radius + jump,
            static_cast<int>(std::ceil(kTailStddev * std::sqrt(t / step) / kCellWidth)));
        // Propagate the distribution of inventory from the previous review to
        // this review, then apply the same order rule as the live engine.
        for (int i = -radius; i <= radius; ++i) {
            const double log_return = log_mean + i * width;
            const auto greeks = ReviewGreeks(c, log_strike,
                                            {market.forward * std::exp(log_return), log_return, t / kSecondsPerYear});
            if (!Finite(greeks.delta * c.futures_per_delta, greeks.gamma * c.futures_per_delta))
                return false;

            auto& incoming = next[i + extent];
            for (int j = std::max(-previous_radius, i - jump); j <= std::min(previous_radius, i + jump); ++j) {
                // Fold forward levels outside the retained range into its edge cells.
                const int low = i == -radius ? -jump : i - j;
                const int high = i == radius ? jump : i - j;
                const double weight = jump == 0 ? 1 : kGaussianCdf[high + jump + 1] - kGaussianCdf[low + jump];
                for (const auto& state : current[j + extent]) {
                    const double mass = weight * state.probability;
                    if (mass > 0)
                        AddMass(incoming, state.position, mass);
                }
            }
            // Different starting inventories can land at the same target.
            // Merge them after charging the corresponding turnover.
            size_t distinct = 0;
            for (const auto state : incoming) {
                const int order = DecideDeltaHedge(policy, c.futures_per_delta, greeks, state.position,
                                                  market.tick, market.cost_ticks).order;
                out.count += state.probability * (order != 0);
                out.volume += state.probability * std::abs(order);
                const double position = state.position + order;
                const auto end = incoming.begin() + distinct;
                const auto found = std::find_if(incoming.begin(), end, [position](const auto& merged) {
                    return merged.position == position;
                });
                if (found == end)
                    incoming[distinct++] = {position, state.probability};
                else
                    found->probability += state.probability;
            }
            incoming.resize(distinct);
        }
        for (int i = -previous_radius; i <= previous_radius; ++i)
            current[i + extent].clear();
        current.swap(next);
        previous_radius = radius;
    }

    for (int i = -previous_radius; i <= previous_radius; ++i) {
        for (const auto& state : current[i + extent])
            out.closing += state.probability * std::abs(state.position);
    }
    out.closing *= market.cost_per_contract;
    out.rebalance = out.volume * market.cost_per_contract;
    out.few_expected_rebalances = out.count < 1;
    return Finite(out.total());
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
    const bool analytical = cfg.method == HedgeCostMethod::Analytical;
    if (mc && cfg.paths < 1)
        return result;

    std::vector<Simulation> sims(analytical ? 0 : contracts.size());
    std::vector<size_t> active;
    for (size_t i = 0; i < contracts.size(); ++i) {
        const auto start = Clock::now();
        const auto& c = contracts[i];
        const double starting = c.starting_position.value_or(0);
        if (c.futures_per_delta == 0 || !Pos(c.option.strike, c.option.expiry, c.option.discount, c.option.vol) ||
            !Finite(c.delta * c.futures_per_delta, c.gamma * c.futures_per_delta, starting) ||
            starting != std::trunc(starting) || m.holding_seconds > c.option.expiry * kSecondsPerYear)
            continue;

        const auto open = DecideDeltaHedge(policy, c.futures_per_delta, {c.delta, c.gamma},
                                           starting, m.tick, m.cost_ticks);
        const double opening = starting + open.order;
        auto& out = result[i].emplace();
        out.initial = std::abs(open.order) * m.cost_per_contract;
        if (m.holding_seconds <= cfg.time_step_seconds || NoFutureTrade(c, opening, policy)) {
            out.closing = std::abs(opening) * m.cost_per_contract;
            out.few_expected_rebalances = true;
            if (mc) {
                out.stddev = 0;
                out.p50 = out.p90 = out.p95 = out.total();
            }
        } else {
            const double log_strike = std::log(c.option.strike / m.forward);
            if (analytical) {
                if (!PriceAnalytical(c, m, policy, cfg.time_step_seconds, opening, log_strike, out)) {
                    result[i].reset();
                    continue;
                }
            } else {
                sims[i].opening = opening;
                sims[i].log_strike = log_strike;
                active.push_back(i);
            }
        }
        out.elapsed_us = Micros(start);
        if (!Finite(out.total()))
            result[i].reset();
    }
    if (active.empty())
        return result;

    // Fast Monte Carlo estimates the mean with antithetic shocks.
    // The full Monte Carlo method retains the configured sample and cost distribution.
    const double reviews = std::ceil(m.holding_seconds / cfg.time_step_seconds) - 1;
    constexpr double kPairReviewBudget = 256 * 144;
    const int pairs = static_cast<int>(std::clamp(kPairReviewBudget / reviews, 32., 256.));
    const int batches = m.rv == 0 ? 1 : mc ? cfg.paths : pairs;
    const int paths_per_batch = !mc && m.rv > 0 ? 2 : 1;
    const double paths = static_cast<double>(batches) * paths_per_batch;
    std::mt19937_64 rng(cfg.seed);
    std::normal_distribution<double> normal;
    const double dt = cfg.time_step_seconds / kSecondsPerYear;
    const double diffusion = m.rv * std::sqrt(dt);
    const double drift = -0.5 * diffusion * diffusion;
    std::array<std::vector<ReviewPoint>, 2> scenarios;
    double path_us = 0;
    for (int p = 0; p < batches; ++p) {
        const auto start = Clock::now();
        for (auto& path : scenarios)
            path.clear();
        double log_return = 0, opposite = 0;
        // At liquidation only the outstanding futures position is closed.
        for (double t = cfg.time_step_seconds; t < m.holding_seconds; t += cfg.time_step_seconds) {
            const double shock = diffusion * normal(rng);
            log_return += drift + shock;
            scenarios[0].push_back({m.forward * std::exp(log_return), log_return, t / kSecondsPerYear});
            if (paths_per_batch == 2) {
                opposite += drift - shock;
                scenarios[1].push_back({m.forward * std::exp(opposite), opposite, t / kSecondsPerYear});
            }
        }
        path_us += Micros(start);
        for (size_t i : active) {
            if (!result[i])
                continue;
            const auto priced = Clock::now();
            for (int j = 0; j < paths_per_batch; ++j) {
                if (!PricePath(contracts[i], m, policy, scenarios[j], mc, sims[i], *result[i])) {
                    result[i].reset();
                    break;
                }
            }
            if (result[i])
                result[i]->elapsed_us += Micros(priced);
        }
    }
    for (size_t i : active) {
        if (!result[i])
            continue;
        const auto start = Clock::now();
        auto& out = *result[i];
        out.count /= paths;
        out.volume /= paths;
        out.closing /= paths;
        out.rebalance = out.volume * m.cost_per_contract;
        out.few_expected_rebalances = out.count < 1;
        if (mc) {
            auto& totals = sims[i].totals;
            double sum_sq = 0;
            for (double total : totals)
                sum_sq += std::pow(total - out.total(), 2);
            out.stddev = std::sqrt(sum_sq / paths);
            std::sort(totals.begin(), totals.end());
            out.p50 = Quantile(totals, .50);
            out.p90 = Quantile(totals, .90);
            out.p95 = Quantile(totals, .95);
        }
        out.elapsed_us += Micros(start) + path_us / active.size();
        if (!Finite(out.total()) || (mc && !Finite(out.stddev)))
            result[i].reset();
    }
    return result;
}

} // namespace te
