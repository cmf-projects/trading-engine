#include "strategy/gamma_scalping/hedge_forecast.hpp"
#include "strategy/gamma_scalping/gamma_score.hpp"

#include "strategy/gamma_scalping/numeric.hpp"
#include "strategy/strategy.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <numbers>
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

bool NoFutureTrade(const HedgeContract& c, double position, const HedgeBandPolicy& policy) {
    if (c.dynamics)
        return false;
    // Black-76 delta stays between zero and the signed discount factor.
    // Over the remaining tenor the discount moves from its current value toward 1.
    const double limit = c.futures_per_delta * std::max(1., c.option.discount) * static_cast<int>(c.right);
    const double band = policy.UsesFixedHedgeBand() ? policy.hedge_band : .5;
    const auto can_trade = [band](double residual) {
        return std::abs(residual) > band && std::abs(residual) >= .5;
    };
    return Finite(limit, position + limit) && !can_trade(position) && !can_trade(position + limit);
}

// With a half-lot band and a unit-delta vanilla, each review sets the
// inventory to either zero or one signed lot. The Black–76 delta crosses
// half a lot at d1 = 0. Dynamic bands qualify if even their maximum is 0.5.
bool HasOneLotThreshold(const HedgeContract& c, const HedgeForecastMarket& m,
                        const HedgeBandPolicy& policy, double last_years) {
    if (c.dynamics || c.option.discount != 1 || std::abs(c.futures_per_delta) != 1)
        return false;
    if (policy.UsesFixedHedgeBand())
        return policy.hedge_band <= .5;
    if (policy.hedge_max_residual_pct && *policy.hedge_max_residual_pct <= 50)
        return true;
    if (m.cost_ticks == 0 || !(policy.hedge_multiple > 0))
        return true;
    // At each tenor the maximum across forward prices occurs at d1 = -IV*sqrt(T).
    const double iv = c.option.vol;
    const double min_stddev = iv * std::sqrt(c.option.expiry - last_years);
    const double max_variance = iv * iv * c.option.expiry;
    const double gamma_bound = std::exp(max_variance) /
                               (std::sqrt(2 * std::numbers::pi) * c.option.strike * min_stddev);
    return policy.hedge_multiple * (m.cost_ticks * m.tick) * gamma_bound <= .5;
}

double NormalCdf(double x) {
    return .5 * std::erfc(-x / std::numbers::sqrt2);
}

struct ThresholdReview {
    double years, inv_stddev, angle;
    struct QuadraturePoint { double inv_diff, inv_sum, weight; };
    std::array<QuadraturePoint, 8> quadrature;
};

std::vector<ThresholdReview> ThresholdReviews(double step, const HedgeForecastMarket& m) {
    // Pairs of nodes and weights for 8-point Gauss–Legendre integration.
    constexpr std::array nodes{-.9602898564975363, -.7966664774136267, -.5255324099163290, -.1834346424956498,
                                .1834346424956498,  .5255324099163290,  .7966664774136267,  .9602898564975363};
    constexpr std::array weights{.1012285362903763, .2223810344533745, .3137066458778873, .3626837833783620,
                                  .3626837833783620, .3137066458778873, .2223810344533745, .1012285362903763};
    std::vector<ThresholdReview> grid;
    for (double t = step; t < m.holding_seconds; t += step) {
        auto& review = grid.emplace_back();
        review.years = t / kSecondsPerYear;
        review.inv_stddev = 1 / (m.rv * std::sqrt(review.years));
        if (t == step)
            continue;
        // Brownian correlation between adjacent reviews is sqrt((t-step)/t).
        review.angle = std::atan2(std::sqrt(step), std::sqrt(t - step));
        for (std::size_t j = 0; j < nodes.size(); ++j) {
            const double half_theta = .25 * review.angle * (1 + nodes[j]);
            const double sine = std::sin(half_theta);
            const double cosine = std::cos(half_theta);
            review.quadrature[j] = {1 / (8 * sine * sine), 1 / (8 * cosine * cosine), weights[j]};
        }
    }
    return grid;
}

// Probability that consecutive standard normals fall on different sides of
// their thresholds. At correlation 1 it is the difference of the marginals.
// Integrating the derivative of the bivariate CDF with rho = cos(theta)
// accounts for the remaining probability without an endpoint singularity.
double CrossingProbability(const ThresholdReview& review, double a, double b, double marginal_difference) {
    // Beyond eight standard deviations, the joint correction is below 2e-15.
    if (std::max(std::abs(a), std::abs(b)) >= 8)
        return marginal_difference;
    const double diff = (a - b) * (a - b);
    const double sum = (a + b) * (a + b);
    double integral = 0;
    for (const auto& point : review.quadrature) {
        integral += point.weight * std::exp(-diff * point.inv_diff - sum * point.inv_sum);
    }
    return marginal_difference + review.angle * integral / (2 * std::numbers::pi);
}

void PriceOneLot(const HedgeContract& c, const HedgeForecastMarket& m, double opening,
                 std::span<const ThresholdReview> grid, HedgeForecast& out) {
    const int right = static_cast<int>(c.right);
    const double iv_variance = c.option.vol * c.option.vol;
    const double intercept = std::log(c.option.strike / m.forward) - .5 * iv_variance * c.option.expiry;
    const double slope = .5 * iv_variance + .5 * m.rv * m.rv;
    const auto threshold = [&](const ThresholdReview& review) {
        return right * (intercept + slope * review.years) * review.inv_stddev;
    };
    const bool opened_hedge = opening != 0;
    double previous = threshold(grid.front());
    double probability = NormalCdf(-previous);
    double trades = opened_hedge ? NormalCdf(previous) : probability;
    for (const auto& review : grid.subspan(1)) {
        const double next = threshold(review);
        const double next_probability = NormalCdf(-next);
        trades += CrossingProbability(review, previous, next, std::abs(probability - next_probability));
        previous = next;
        probability = next_probability;
    }
    out.count = out.volume = trades;
    out.rebalance = trades * m.cost_per_contract;
    out.closing = probability * m.cost_per_contract;
    out.few_expected_rebalances = trades < 1;
}

struct PathPoint {
    double forward, log_return, years;
};

struct Moments {
    double mean = 0, m2 = 0;

    void Add(double sample, int n) {
        const double delta = sample - mean;
        mean += delta / n;
        m2 += delta * (sample - mean);
    }

    bool WithinCostTolerance(int n) const {
        // In one-way trade costs: 0.10 lots plus 2% of the estimated cost.
        return 1.96 * std::sqrt(m2 / (n * (n - 1.))) <= .10 + .02 * mean;
    }
};

struct Simulation {
    double opening = 0;
    double log_strike = 0;
    int batches = 0, traded_batches = 0;
    Moments turnover, liquidation;
    std::vector<double> totals;
};

struct HedgePath {
    double count = 0, volume = 0, closing_lots = 0;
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

std::optional<HedgePath> PricePath(const HedgeContract& c, const HedgeForecastMarket& m,
                                   const HedgeBandPolicy& policy, std::span<const PathPoint> path,
                                   const Simulation& sim) {
    double position = sim.opening;
    HedgePath result;
    for (const auto& point : path) {
        Black76 spec = c.option;
        spec.forward = point.forward;
        spec.expiry -= point.years;
        if (!(spec.expiry > 0) || !Pos(spec.forward))
            return std::nullopt;
        if (spec.discount != 1)
            spec.discount = std::pow(spec.discount, spec.expiry / c.option.expiry);

        const auto hedge = PathGreeks(c, spec, sim.log_strike, point.log_return);
        const double delta = hedge.delta * c.futures_per_delta;
        const double gamma = hedge.gamma * c.futures_per_delta;
        if (!Finite(delta, gamma))
            return std::nullopt;
        const int order = DecideDeltaHedge(policy, c.futures_per_delta, hedge, position,
                                          m.tick, m.cost_ticks).order;
        position += order;
        result.count += order != 0;
        result.volume += std::abs(order);
    }
    result.closing_lots = std::abs(position);
    return result;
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
    if (mc && cfg.paths < 1)
        return result;

    const double step = cfg.time_step_seconds;
    const double dt = step / kSecondsPerYear;
    const double diffusion = m.rv * std::sqrt(dt);
    const double reviews = std::ceil(m.holding_seconds / step) - 1;
    const double last_years = reviews * step / kSecondsPerYear;
    std::vector<ThresholdReview> threshold_grid;
    std::vector<Simulation> sims(contracts.size());
    std::vector<size_t> active;
    for (size_t i = 0; i < contracts.size(); ++i) {
        const auto start = Clock::now();
        const auto& c = contracts[i];
        const double starting = c.starting_position;
        if (c.futures_per_delta == 0 || !Pos(c.option.strike, c.option.expiry, c.option.discount, c.option.vol) ||
            !Finite(c.delta * c.futures_per_delta, c.gamma * c.futures_per_delta, starting) ||
            starting != std::trunc(starting) || m.holding_seconds > c.option.expiry * kSecondsPerYear)
            continue;

        const auto open = DecideDeltaHedge(policy, c.futures_per_delta, {c.delta, c.gamma},
                                           starting, m.tick, m.cost_ticks);
        const double opening = starting + open.order;
        const double log_strike = std::log(c.option.strike / m.forward);
        auto& out = result[i].emplace();
        out.initial = std::abs(open.order) * m.cost_per_contract;
        if (m.holding_seconds <= cfg.time_step_seconds || NoFutureTrade(c, opening, policy)) {
            out.closing = std::abs(opening) * m.cost_per_contract;
            out.few_expected_rebalances = true;
            if (mc) {
                out.stddev = 0;
                out.p50 = out.p90 = out.p95 = out.total();
            }
        } else if (!mc && diffusion > 0 && Finite(1 / diffusion, log_strike, m.rv * m.rv * last_years,
                                                  c.option.vol * c.option.vol * c.option.expiry) &&
                   (opening == 0 || opening == -std::copysign(1., c.futures_per_delta) * static_cast<int>(c.right)) &&
                   HasOneLotThreshold(c, m, policy, last_years)) {
            if (threshold_grid.empty())
                threshold_grid = ThresholdReviews(step, m);
            PriceOneLot(c, m, opening, threshold_grid, out);
        } else {
            sims[i].opening = opening;
            sims[i].log_strike = log_strike;
            active.push_back(i);
        }
        out.elapsed_us = Micros(start);
        if (!Finite(out.total()))
            result[i].reset();
    }
    if (active.empty())
        return result;

    // Analytical fallback samples antithetic pairs and stops each candidate
    // independently once both random cost components meet the tolerance.
    constexpr int kMinPairs = 32, kMaxPairs = 256;
    constexpr double kPairReviewBudget = kMaxPairs * 144;
    const int pairs = std::clamp(static_cast<int>(kPairReviewBudget / reviews), kMinPairs, kMaxPairs);
    const int batches = m.rv == 0 ? 1 : mc ? cfg.paths : pairs;
    const int paths_per_batch = !mc && m.rv > 0 ? 2 : 1;
    const double drift = -.5 * diffusion * diffusion;
    std::mt19937_64 rng(cfg.seed);
    std::normal_distribution<double> normal;
    std::array<std::vector<PathPoint>, 2> scenarios;
    for (int p = 0; p < batches && !active.empty(); ++p) {
        const auto start = Clock::now();
        for (auto& path : scenarios)
            path.clear();
        double log_return = 0, opposite = 0;
        // At liquidation only the outstanding futures position is closed.
        for (double t = step; t < m.holding_seconds; t += step) {
            const double shock = diffusion * normal(rng);
            log_return += drift + shock;
            scenarios[0].push_back({m.forward * std::exp(log_return), log_return, t / kSecondsPerYear});
            if (paths_per_batch == 2) {
                opposite += drift - shock;
                scenarios[1].push_back({m.forward * std::exp(opposite), opposite, t / kSecondsPerYear});
            }
        }
        const double shared_us = Micros(start) / active.size();
        std::erase_if(active, [&](std::size_t i) {
            if (!result[i])
                return true;
            const auto priced = Clock::now();
            auto& out = *result[i];
            auto& sim = sims[i];
            double batch_volume = 0, batch_closing_lots = 0;
            for (int j = 0; j < paths_per_batch; ++j) {
                const auto path = PricePath(contracts[i], m, policy, scenarios[j], sim);
                if (!path) {
                    result[i].reset();
                    return true;
                }
                const double closing = path->closing_lots * m.cost_per_contract;
                const double total = out.initial + path->volume * m.cost_per_contract + closing;
                if (!Finite(total)) {
                    result[i].reset();
                    return true;
                }
                out.count += path->count;
                out.volume += path->volume;
                out.closing += closing;
                batch_volume += path->volume;
                batch_closing_lots += path->closing_lots;
                if (mc)
                    sim.totals.push_back(total);
            }
            ++sim.batches;
            if (!mc) {
                sim.traded_batches += batch_volume > 0;
                sim.turnover.Add(batch_volume / paths_per_batch, sim.batches);
                sim.liquidation.Add(batch_closing_lots / paths_per_batch, sim.batches);
            }
            out.elapsed_us += Micros(priced) + shared_us;

            // An all-zero or very sparse sample cannot establish that crossing is rare.
            const bool precise = !mc && sim.traded_batches >= 8 && sim.batches % kMinPairs == 0 &&
                sim.turnover.WithinCostTolerance(sim.batches) && sim.liquidation.WithinCostTolerance(sim.batches);
            if (!precise && sim.batches != batches)
                return false;

            const auto finished = Clock::now();
            const double paths = static_cast<double>(sim.batches) * paths_per_batch;
            out.count /= paths;
            out.volume /= paths;
            out.rebalance = out.volume * m.cost_per_contract;
            out.closing /= paths;
            out.few_expected_rebalances = out.count < 1;
            if (mc) {
                auto& totals = sim.totals;
                double sum_sq = 0;
                for (double total : totals)
                    sum_sq += std::pow(total - out.total(), 2);
                out.stddev = std::sqrt(sum_sq / paths);
                std::sort(totals.begin(), totals.end());
                out.p50 = Quantile(totals, .50);
                out.p90 = Quantile(totals, .90);
                out.p95 = Quantile(totals, .95);
            }
            out.elapsed_us += Micros(finished);
            if (!Finite(out.total()) || (mc && !Finite(out.stddev)))
                result[i].reset();
            return true;
        });
    }
    return result;
}

} // namespace te
