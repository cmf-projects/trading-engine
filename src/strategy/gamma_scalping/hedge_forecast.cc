#include "strategy/gamma_scalping/hedge_forecast.hpp"
#include "strategy/gamma_scalping/gamma_score.hpp"

#include "strategy/gamma_scalping/numeric.hpp"
#include "strategy/strategy.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <limits>
#include <numbers>
#include <numeric>
#include <random>

namespace te {

std::optional<double> HedgeBandPolicy::ResidualLimit(double delta) const {
    auto limit = hedge_max_residual_delta;
    if (!UsesFixedHedgeBand() && hedge_max_residual_pct) {
        const double relative = std::abs(delta) * (*hedge_max_residual_pct / 100);
        limit = limit ? std::min(*limit, relative) : relative;
    }
    return limit;
}

double HedgeBandPolicy::Band(double gamma, double delta, double tick, double cost_ticks) const {
    double band = hedge_band;
    if (!UsesFixedHedgeBand()) {
        band = .5;
        if (std::abs(gamma) > 0 && tick > 0 && cost_ticks > 0 && hedge_multiple > 0) {
            band = std::max(band, hedge_multiple * cost_ticks * std::abs(gamma) * tick);
        }
    }
    if (const auto limit = ResidualLimit(delta)) {
        band = std::min(band, std::max(.5, *limit));
    }
    return band;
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

// Reviews are equally spaced in trading time. The option still decays in
// calendar time during a closure. There is no assumed overnight jump.
std::vector<double> HedgeReviewTimes(const HedgeForecastMarket& market, double step) {
    if (!Pos(step, market.holding_seconds)) {
        return {};
    }
    const auto intervals = market.clock
        ? market.clock->TradingIntervals(market.time_ns, market.holding_seconds)
        : std::vector<TradingInterval>{{0, market.holding_seconds}};
    std::vector<double> times;
    double accumulated = 0;
    double next = step;
    for (const auto& interval : intervals) {
        const double end = accumulated + interval.close - interval.open;
        for (; next < end; next += step) {
            times.push_back(interval.open + next - accumulated);
        }
        accumulated = end;
    }
    return times;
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
    minimum.hedge_max_residual_delta = policy.hedge_max_residual_delta;
    return DecideDeltaHedge(minimum, 1, {}, position, 0, 0).order == 0 &&
           DecideDeltaHedge(minimum, 1, {limit, 0}, position, 0, 0).order == 0;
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
    double years, variance, inv_stddev, angle;
    struct QuadraturePoint { double inv_diff, inv_sum, weight; };
    std::array<QuadraturePoint, 8> quadrature;
};

std::vector<ThresholdReview> ThresholdReviews(std::span<const double> years, double step_variance) {
    // Pairs of nodes and weights for 8-point Gauss–Legendre integration.
    constexpr std::array nodes{-.9602898564975363, -.7966664774136267, -.5255324099163290, -.1834346424956498,
                                .1834346424956498,  .5255324099163290,  .7966664774136267,  .9602898564975363};
    constexpr std::array weights{.1012285362903763, .2223810344533745, .3137066458778873, .3626837833783620,
                                  .3626837833783620, .3137066458778873, .2223810344533745, .1012285362903763};
    std::vector<ThresholdReview> grid;
    grid.reserve(years.size());
    for (double year : years) {
        auto& review = grid.emplace_back();
        review.years = year;
        review.variance = step_variance * grid.size();
        review.inv_stddev = 1 / std::sqrt(review.variance);
        if (grid.size() == 1)
            continue;
        review.angle = std::atan2(1., std::sqrt(static_cast<double>(grid.size() - 1)));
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
    const auto threshold = [&](const ThresholdReview& review) {
        return right * (intercept + .5 * (iv_variance * review.years + review.variance)) * review.inv_stddev;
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

struct ReviewPoint {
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
    // The SVI slice describes the anchor IV. Only the pricing tenor decays.
    const auto& d = *c.dynamics;
    const double k = log_strike - d.alpha * log_return;
    const double base = d.smile.impliedVolatility(k, c.option.expiry);
    if (!Pos(base))
        return {NAN, NAN};
    spec.vol = base + d.beta * log_return;
    if (!Pos(spec.vol)) {
        spec.vol = base;
        return PriceDeltaGamma(c.right, spec);
    }
    const double denom = 2 * c.option.expiry * base;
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

std::optional<HedgePath> PricePath(const HedgeContract& c, const HedgeForecastMarket& m,
                                   const HedgeBandPolicy& policy, std::span<const ReviewPoint> path,
                                   const Simulation& sim) {
    double position = sim.opening;
    HedgePath result;
    for (const auto& point : path) {
        const auto hedge = ReviewGreeks(c, sim.log_strike, point);
        if (!Finite(hedge.delta * c.futures_per_delta, hedge.gamma * c.futures_per_delta))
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
const double kBinnedStddev = std::sqrt(1 - kCellWidth * kCellWidth / 12);
const auto kGaussianCdf = [] {
    std::array<double, 2 * kStepRadius + 2> boundaries{};
    for (int j = -kStepRadius; j < kStepRadius; ++j)
        boundaries[j + kStepRadius + 1] = NormalCdf((j + .5) * kCellWidth / kBinnedStddev);
    boundaries.back() = 1;
    return boundaries;
}();

struct OrderBoundary {
    double cell_offset;
    int next_order;
};

// Only refine halves whose endpoints imply different orders. Subdivision also
// handles cells containing several rounding thresholds.
template <typename OrderAt>
void FindOrderBoundaries(double left, double right, int before, int after, const OrderAt& order_at,
                         std::vector<OrderBoundary>& boundaries, int depth) {
    if (before == after)
        return;
    const double middle = std::midpoint(left, right);
    if (depth == 0) {
        boundaries.push_back({middle, after});
        return;
    }
    const int order = order_at(middle);
    FindOrderBoundaries(left, middle, before, order, order_at, boundaries, depth - 1);
    FindOrderBoundaries(middle, right, order, after, order_at, boundaries, depth - 1);
}

bool PriceAnalytical(const HedgeContract& c, const HedgeForecastMarket& market, const HedgeBandPolicy& policy,
                     std::span<const double> reviews, double diffusion, double opening, double log_strike,
                     HedgeForecast& out) {
    const double drift = -.5 * diffusion * diffusion;
    const double width = kCellWidth * diffusion;
    if (!Finite(drift))
        return false;
    const int jump = width > 0 ? kStepRadius : 0;
    const double cells_per_side = jump == 0 ? 0 : std::ceil(kTailStddev * std::sqrt(reviews.size()) / kCellWidth);
    if (cells_per_side >= std::numeric_limits<int>::max() / 2)
        return false;
    const int extent = static_cast<int>(cells_per_side);
    std::vector<PriceCell> current(2 * extent + 1), next(current.size());
    PriceCell incoming;
    std::vector<OrderBoundary> boundaries;
    current[extent].push_back({opening, 1});
    const auto book_trade = [&](PriceCell& cell, double position, int order, double mass) {
        if (mass > 0) {
            out.count += mass * (order != 0);
            out.volume += mass * std::abs(order);
            AddMass(cell, position + order, mass);
        }
    };
    int previous_radius = 0;
    double log_mean = 0;
    bool valid = true;
    std::size_t review_number = 0;
    for (double years : reviews) {
        log_mean += drift;
        const bool first = ++review_number == 1;
        // When d1 barely moves across later cells, interpolate the already
        // evaluated vanilla greeks instead of repricing at every bisection.
        const bool interpolate = !first && !c.dynamics &&
            width <= .02 * c.option.vol * std::sqrt(c.option.expiry - years);
        const int radius = jump == 0 ? 0 :
            static_cast<int>(std::ceil(kTailStddev * std::sqrt(review_number) / kCellWidth));
        const auto greeks_at = [&](double grid_point) {
            const double log_return = log_mean + grid_point * width;
            const auto greeks = ReviewGreeks(c, log_strike,
                {market.forward * std::exp(log_return), log_return, years});
            valid &= Finite(greeks.delta * c.futures_per_delta, greeks.gamma * c.futures_per_delta);
            return greeks;
        };
        auto left = greeks_at(-radius - .5);
        for (int i = -radius; i <= radius; ++i) {
            const auto center = greeks_at(i);
            const auto right = jump == 0 ? center : greeks_at(i + .5);
            const int first_source = first ? 0 : std::max(-previous_radius, i - jump);
            const int last_source = first ? 0 : std::min(previous_radius, i + jump);
            // The first review starts at the known forward. Subsequent reviews
            // start from cell centres and use the binning variance correction.
            const auto lower_cdf = [&](int j) {
                if (i == -radius)
                    return 0.;
                if (first)
                    return NormalCdf((i - .5) * kCellWidth);
                return kGaussianCdf[i - j + jump];
            };
            incoming.clear();
            for (int j = first_source; j <= last_source; ++j) {
                const double upper = i == radius ? 1. : first
                    ? NormalCdf((i + .5) * kCellWidth) : kGaussianCdf[i - j + jump + 1];
                const double weight = upper - lower_cdf(j);
                for (const auto& state : current[j + extent]) {
                    const double mass = weight * state.probability;
                    if (mass > 0)
                        AddMass(incoming, state.position, mass);
                }
            }
            auto& priced = next[i + extent];
            for (const auto& [position, probability] : incoming) {
                const auto order_for = [&](DeltaGamma greeks) {
                    return DecideDeltaHedge(policy, c.futures_per_delta, greeks, position,
                                           market.tick, market.cost_ticks).order;
                };
                const int middle_order = order_for(center);
                const int left_order = jump == 0 ? middle_order : order_for(left);
                const int right_order = jump == 0 ? middle_order : order_for(right);
                if (left_order == middle_order && middle_order == right_order) {
                    book_trade(priced, position, middle_order, probability);
                    continue;
                }
                const auto order_at = [&](double offset) {
                    if (!interpolate)
                        return order_for(greeks_at(i + offset));
                    const auto& edge = offset < 0 ? left : right;
                    const double fraction = 2 * std::abs(offset);
                    return order_for({std::lerp(center.delta, edge.delta, fraction),
                                      std::lerp(center.gamma, edge.gamma, fraction)});
                };
                boundaries.clear();
                // Later transitions already approximate the source by its cell centre.
                const int depth = first ? 22 : 13;
                FindOrderBoundaries(-.5, 0., left_order, middle_order, order_at, boundaries, depth);
                FindOrderBoundaries(0., .5, middle_order, right_order, order_at, boundaries, depth);
                double allocated = 0;
                int order = left_order;
                for (const auto& [offset, next_order] : boundaries) {
                    double below = 0;
                    for (int j = first_source; j <= last_source; ++j) {
                        const auto& source = current[j + extent];
                        const auto state = std::ranges::find(source, position, &InventoryMass::position);
                        if (state != source.end()) {
                            const double sigma = first ? 1. : kBinnedStddev;
                            const double cdf = NormalCdf((i - j + offset) * kCellWidth / sigma);
                            below += (cdf - lower_cdf(j)) * state->probability;
                        }
                    }
                    below = std::clamp(below, allocated, probability);
                    book_trade(priced, position, order, below - allocated);
                    allocated = below;
                    order = next_order;
                }
                book_trade(priced, position, order, probability - allocated);
            }
            left = right;
        }
        if (!valid)
            return false;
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

    if (!std::ranges::any_of(contracts, [&](const HedgeContract& c) {
            return Pos(c.option.expiry) && m.holding_seconds <= c.option.expiry * kSecondsPerYear;
        })) {
        return result;
    }
    const double step = cfg.time_step_seconds;
    const double annual_seconds = m.clock ? m.clock->AnnualTradingSeconds() : kSecondsPerYear;
    const double diffusion = m.rv * std::sqrt(step / annual_seconds);
    if (!Finite(diffusion * diffusion))
        return result;
    auto years = HedgeReviewTimes(m, step);
    for (double& time : years) {
        time /= kSecondsPerYear;
    }
    const double last_years = years.empty() ? 0 : years.back();
    std::vector<ThresholdReview> threshold_grid;
    std::vector<Simulation> sims(analytical ? 0 : contracts.size());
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
        if (years.empty() || NoFutureTrade(c, opening, policy)) {
            out.closing = std::abs(opening) * m.cost_per_contract;
            out.few_expected_rebalances = true;
            if (mc) {
                out.stddev = 0;
                out.p50 = out.p90 = out.p95 = out.total();
            }
        } else if (analytical && diffusion > 0 && Finite(1 / diffusion, log_strike, diffusion * diffusion * years.size(),
                                                  c.option.vol * c.option.vol * c.option.expiry) &&
                   (opening == 0 || opening == -std::copysign(1., c.futures_per_delta) * static_cast<int>(c.right)) &&
                   HasOneLotThreshold(c, m, policy, last_years)) {
            if (threshold_grid.empty())
                threshold_grid = ThresholdReviews(years, diffusion * diffusion);
            PriceOneLot(c, m, opening, threshold_grid, out);
        } else if (analytical) {
            if (!PriceAnalytical(c, m, policy, years, diffusion, opening, log_strike, out)) {
                result[i].reset();
                continue;
            }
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

    // Fast Monte Carlo samples antithetic pairs and stops each candidate
    // independently once both random cost components meet the tolerance.
    constexpr int kMinPairs = 32, kMaxPairs = 256;
    constexpr double kPairReviewBudget = kMaxPairs * 144;
    const int pairs = std::clamp(static_cast<int>(kPairReviewBudget / years.size()), kMinPairs, kMaxPairs);
    const int batches = m.rv == 0 ? 1 : mc ? cfg.paths : pairs;
    const int paths_per_batch = !mc && m.rv > 0 ? 2 : 1;
    const double drift = -.5 * diffusion * diffusion;
    std::mt19937_64 rng(cfg.seed);
    std::normal_distribution<double> normal;
    std::array<std::vector<ReviewPoint>, 2> scenarios;
    for (int p = 0; p < batches && !active.empty(); ++p) {
        const auto start = Clock::now();
        for (auto& path : scenarios)
            path.clear();
        double log_return = 0, opposite = 0;
        // At liquidation only the outstanding futures position is closed.
        for (double tenor : years) {
            const double shock = diffusion * normal(rng);
            log_return += drift + shock;
            scenarios[0].push_back({m.forward * std::exp(log_return), log_return, tenor});
            if (paths_per_batch == 2) {
                opposite += drift - shock;
                scenarios[1].push_back({m.forward * std::exp(opposite), opposite, tenor});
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
