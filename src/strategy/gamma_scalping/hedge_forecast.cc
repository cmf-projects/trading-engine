#include "strategy/gamma_scalping/hedge_forecast.hpp"
#include "strategy/gamma_scalping/gamma_score.hpp"

#include "parallel/worker_team.hpp"
#include "strategy/gamma_scalping/numeric.hpp"
#include "strategy/strategy.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <limits>
#include <map>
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
using PriceCell = std::map<double, double>;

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

// Nearby inventories share dyadic samples. Limit the retained values even
// when a loose interval enclosure requires many subdivisions.
template <typename Cache, typename Key, typename Compute>
auto BoundaryValue(Cache& cache, Key key, const Compute& compute) {
    if (const auto found = cache.find(key); found != cache.end())
        return found->second;
    auto value = compute();
    if (cache.size() < 8'192)
        cache.emplace(key, value);
    return value;
}

template <typename SampleAt, typename ConstantOrder>
bool FindOrderBoundaries(double left, double right, DeltaGamma left_greeks, DeltaGamma right_greeks,
                         int before, int after, const SampleAt& sample_at, const ConstantOrder& constant,
                         std::vector<OrderBoundary>& boundaries, int depth, int& remaining_nodes) {
    if (remaining_nodes == 0)
        return false;
    --remaining_nodes;
    if (before == after && constant(left, right, left_greeks, right_greeks, before))
        return true;
    const double middle = std::midpoint(left, right);
    if (depth == 0) {
        if (before != after)
            boundaries.push_back({middle, after});
        return true;
    }
    const auto [greeks, order] = sample_at(middle);
    return FindOrderBoundaries(left, middle, left_greeks, greeks, before, order, sample_at, constant,
                               boundaries, depth - 1, remaining_nodes) &&
           FindOrderBoundaries(middle, right, greeks, right_greeks, order, after, sample_at, constant,
                               boundaries, depth - 1, remaining_nodes);
}

bool InsideFullDeltaCap(double position, double max_abs_delta, const HedgeBandPolicy& policy) {
    // With zero inventory the residual is the same delta used by the percentage cap.
    // Check the dynamic band separately, with the lower bound on gamma.
    return position == 0 && !policy.UsesFixedHedgeBand() && policy.hedge_max_residual_pct == 100 &&
           (!policy.hedge_max_residual_delta || max_abs_delta <= std::max(.5, *policy.hedge_max_residual_delta));
}

bool OutsidePercentageCap(double position, double min_residual, const HedgeBandPolicy& policy) {
    // At zero inventory, a cap below 100% of |delta| is strictly below
    // |residual| whenever the half-lot floor is also below |residual|.
    return position == 0 && min_residual > .5 && !policy.UsesFixedHedgeBand() &&
           policy.hedge_max_residual_pct && *policy.hedge_max_residual_pct < 100;
}

// For vanilla Black–76, delta is monotone in forward and gamma peaks at d1 = -IV*sqrt(T).
// Bound the trigger over the whole interval before accepting equal endpoint orders.
bool ConstantVanillaOrder(double position, double scale, DeltaGamma a, DeltaGamma b, double max_gamma,
                          const HedgeBandPolicy& policy, const HedgeForecastMarket& market, int order) {
    const auto smallest_abs = [](double x, double y) {
        return std::signbit(x) != std::signbit(y) ? 0. : std::min(std::abs(x), std::abs(y));
    };
    const double delta_a = scale * a.delta, delta_b = scale * b.delta;
    const double a_residual = position + delta_a, b_residual = position + delta_b;
    const double min_residual = smallest_abs(a_residual, b_residual);
    const double max_residual = std::max(std::abs(a_residual), std::abs(b_residual));
    if (order == 0) {
        const double band_delta = InsideFullDeltaCap(position, max_residual, policy)
            ? max_residual : smallest_abs(delta_a, delta_b);
        const double min_band = policy.Band(std::abs(scale) * std::min(a.gamma, b.gamma),
                                           band_delta, market.tick, market.cost_ticks);
        return max_residual <= min_band || max_residual < .5 || min_residual >= kMaxFuturesOrderQuantity + .5;
    }
    const double max_band = policy.Band(std::abs(scale) * max_gamma,
                                       std::max(std::abs(delta_a), std::abs(delta_b)), market.tick, market.cost_ticks);
    return min_residual > max_band || OutsidePercentageCap(position, min_residual, policy);
}

struct Range {
    double low, high;
};

Range Between(double a, double b) { return {std::min(a, b), std::max(a, b)}; }
Range operator+(Range a, Range b) { return {a.low + b.low, a.high + b.high}; }
Range operator+(Range a, double b) { return a + Range{b, b}; }
Range operator-(Range a, Range b) { return {a.low - b.high, a.high - b.low}; }
Range operator*(Range a, double b) { return Between(a.low * b, a.high * b); }
Range operator*(Range a, Range b) {
    const auto [low, high] = std::minmax({a.low * b.low, a.low * b.high, a.high * b.low, a.high * b.high});
    return {low, high};
}
Range operator/(Range a, Range positive) { return a * Range{1 / positive.high, 1 / positive.low}; }
Range Abs(Range a) {
    const double largest = std::max(std::abs(a.low), std::abs(a.high));
    return {a.low <= 0 && a.high >= 0 ? 0. : std::min(std::abs(a.low), std::abs(a.high)), largest};
}

struct GreekBounds {
    Range delta, gamma;
};

// Enclose the effective greeks over a whole log-forward interval. SVI slope
// is monotone, and its curvature extremum lies at the smile centre.
std::optional<GreekBounds> BoundEffectiveGreeks(const HedgeContract& c, double forward, double log_strike,
                                               double remaining, double discount, Range log_return) {
    const auto& d = *c.dynamics;
    const auto& smile = d.smile;
    const Range k = log_return * -d.alpha + log_strike;
    const auto distance = Abs(k + -smile.m);
    const Range radius{std::hypot(distance.low, smile.s), std::hypot(distance.high, smile.s)};
    const Range variance = ((k + -smile.m) * smile.rho + radius) * smile.b + smile.a;
    if (!Pos(variance.low, radius.low))
        return {};
    const Range base{std::sqrt(variance.low / c.option.expiry), std::sqrt(variance.high / c.option.expiry)};
    Range vol = base + log_return * d.beta;
    const bool effective = vol.high > 0;
    if (!effective)
        vol = base;
    if (!Pos(vol.low))
        return {}; // The interval may straddle the fallback to anchor IV.

    const double sqrt_t = std::sqrt(remaining);
    const Range stddev = vol * sqrt_t;
    const Range f{forward * std::exp(log_return.low), forward * std::exp(log_return.high)};
    if (!Pos(f.low, stddev.low, vol.low))
        return {};
    const Range d1 = (log_return + -log_strike) / stddev + stddev * .5;
    const Range d2 = d1 - stddev;
    const Range z = Abs(d1);
    const auto pdf = [](double x) { return std::exp(-.5 * x * x) / std::sqrt(2 * std::numbers::pi); };
    const Range density{discount * pdf(z.high), discount * pdf(z.low)};
    const double put = c.right == OptionRight::Put ? 1 : 0;
    Range delta{discount * (NormalCdf(d1.low) - put), discount * (NormalCdf(d1.high) - put)};
    Range gamma = density / (f * stddev);
    if (effective) {
        const Range denom = base * (2 * c.option.expiry);
        const Range slope = Between(smile.firstDerivative(k.low), smile.firstDerivative(k.high)) / denom;
        const auto curvature_at = [&](double r) {
            return smile.b * (smile.s / r) * (smile.s / r) / r;
        };
        const Range slope_abs = Abs(slope);
        const Range curvature = Between(curvature_at(radius.low), curvature_at(radius.high)) / denom
            - (slope_abs * slope_abs) / base;
        const Range iv_change = slope * -d.alpha + d.beta;
        const Range iv_second = curvature * (d.alpha * d.alpha) - iv_change;
        // Substitute the Black–76 vega, vanna, and volga into ApplySmileDynamics.
        const Range change_abs = Abs(iv_change);
        delta = delta + density * iv_change * sqrt_t;
        gamma = gamma + density * ((d2 * iv_change * -2 + d1 * d2 * (change_abs * change_abs) * sqrt_t) / vol
                                  + iv_second * sqrt_t) / f;
    }
    if (!Finite(delta.low, delta.high, gamma.low, gamma.high))
        return {};
    return GreekBounds{delta, gamma};
}

bool ConstantEffectiveOrder(const GreekBounds& bounds, double position, double scale,
                            const HedgeBandPolicy& policy, const HedgeForecastMarket& market, int order) {
    const Range delta = bounds.delta * scale;
    const Range abs_delta = Abs(delta);
    const Range abs_gamma = Abs(bounds.gamma * scale);
    const Range residual = delta + position;
    const Range abs_residual = Abs(residual);
    if (order == 0) {
        const double band_delta = InsideFullDeltaCap(position, abs_delta.high, policy)
            ? abs_delta.high : abs_delta.low;
        const double band = policy.Band(abs_gamma.low, band_delta, market.tick, market.cost_ticks);
        return abs_residual.high <= band || abs_residual.high < .5 ||
               abs_residual.low >= kMaxFuturesOrderQuantity + .5;
    }
    const double band = policy.Band(abs_gamma.high, abs_delta.high, market.tick, market.cost_ticks);
    return (abs_residual.low > band || OutsidePercentageCap(position, abs_residual.low, policy)) &&
           FuturesOrderQuantity(-residual.low) == order &&
           FuturesOrderQuantity(-residual.high) == order;
}

using SourceWeights = std::array<double, 2 * kStepRadius + 1>;

struct IncomingMass {
    double total = 0;
    SourceWeights source{};
};
using IncomingCell = std::map<double, IncomingMass>;

double WeightedMass(const SourceWeights& weights, const SourceWeights& source, int sources) {
    return std::inner_product(weights.begin(), weights.begin() + sources, source.begin(), 0.);
}

// With a fixed band, a vanilla delta crossing a half-integer changes the
// destination inventory for every trading source position at once. Use prefix
// sums to move both tails of the inventory distribution in one operation.
template <typename DeltaAt, typename WeightsBelow>
bool PriceFixedCell(double left_delta, double right_delta, double band, const IncomingCell& incoming,
                    int sources, const DeltaAt& delta_at, const WeightsBelow& weights_below,
                    PriceCell& priced, HedgeForecast& out) {
    const auto [low, high] = std::minmax(left_delta, right_delta);
    constexpr double cap = kMaxFuturesOrderQuantity + .5;
    if (!Finite(low, high) || high - low > 8192 || high <= low ||
        std::max(std::abs(low + incoming.begin()->first), std::abs(high + incoming.rbegin()->first)) >= cap ||
        std::max(std::abs(low), std::abs(high)) >= cap) {
        return false;
    }

    std::map<double, double> offsets;
    const bool increasing = left_delta < right_delta;
    const auto offset_for = [&](double delta) {
        if (delta <= low)
            return increasing ? -.5 : .5;
        if (delta >= high)
            return increasing ? .5 : -.5;
        auto [at, inserted] = offsets.try_emplace(delta);
        if (inserted) {
            double a = -.5, b = .5;
            for (int depth = 0; depth < 22; ++depth) {
                const double mid = std::midpoint(a, b);
                if ((delta_at(mid) < delta) == increasing)
                    a = mid;
                else
                    b = mid;
            }
            at->second = std::midpoint(a, b);
        }
        return at->second;
    };

    struct Moments {
        SourceWeights mass{}, inventory{};
    };
    std::vector<Moments> prefix(1);
    prefix.reserve(incoming.size() + 1);
    std::vector<double> positions;
    positions.reserve(incoming.size());
    std::vector<double> boundaries{low, high};
    for (double d = std::floor(low + .5) + .5; d < high; d += 1)
        boundaries.push_back(d);
    for (const auto& [position, mass] : incoming) {
        positions.push_back(position);
        Moments sums = prefix.back();
        for (int j = 0; j < sources; ++j) {
            sums.mass[j] += mass.source[j];
            sums.inventory[j] += mass.source[j] * position;
        }
        prefix.push_back(sums);
        const double from = -position - band, to = -position + band;
        if (low < from && from < high)
            boundaries.push_back(from);
        if (low < to && to < high)
            boundaries.push_back(to);

        if (to > low && from < high) {
            const auto [a, b] = std::minmax({offset_for(from), offset_for(to)});
            const auto& before = weights_below(a);
            const auto& after = weights_below(b);
            const double retained = WeightedMass(after, mass.source, sources) -
                                    WeightedMass(before, mass.source, sources);
            if (retained > 0)
                priced[position] += retained;
        }
    }
    std::ranges::sort(boundaries);
    const auto unique = std::ranges::unique(boundaries);
    boundaries.erase(unique.begin(), unique.end());
    const auto& total = prefix.back();
    for (std::size_t i = 1; i < boundaries.size(); ++i) {
        const double mid = std::midpoint(boundaries[i - 1], boundaries[i]);
        const double inventory = -std::round(mid);
        const auto below = std::ranges::lower_bound(positions, -mid - band) - positions.begin();
        const auto above = std::ranges::upper_bound(positions, -mid + band) - positions.begin();
        if (below == 0 && above == std::ssize(positions))
            continue;
        const auto [a, b] = std::minmax({offset_for(boundaries[i - 1]), offset_for(boundaries[i])});
        const auto& before = weights_below(a);
        const auto& after = weights_below(b);
        double trades = 0, volume = 0;
        for (int j = 0; j < sources; ++j) {
            const double weight = after[j] - before[j];
            const double low_mass = prefix[below].mass[j];
            const double high_mass = total.mass[j] - prefix[above].mass[j];
            trades += weight * (low_mass + high_mass);
            volume += weight * (inventory * (low_mass - high_mass) - prefix[below].inventory[j] +
                                (total.inventory[j] - prefix[above].inventory[j]));
        }
        if (trades > 0) {
            priced[inventory] += trades;
            out.count += trades;
            out.volume += std::max(trades, volume);
        }
    }
    return true;
}

std::optional<GreekBounds> BoundContractGreeks(const HedgeContract& contract, double forward,
                                                double log_strike, double years, Range moves) {
    const double remaining = contract.option.expiry - years;
    auto discount = contract.option.discount;
    if (discount != 1) discount = std::pow(discount, remaining / contract.option.expiry);
    if (contract.dynamics) {
        return BoundEffectiveGreeks(contract, forward, log_strike, remaining, discount, moves);
    }
    const auto at = [&](double move) {
        return ReviewGreeks(contract, log_strike, {forward * std::exp(move), move, years});
    };
    const auto left = at(moves.low);
    const auto right = at(moves.high);
    auto gamma = Between(left.gamma, right.gamma);
    // At fixed IV Black-76 delta is monotone and gamma has one maximum.
    const double peak = log_strike - 1.5 * contract.option.vol * contract.option.vol * remaining;
    if (moves.low < peak && peak < moves.high) gamma.high = std::max(gamma.high, at(peak).gamma);
    if (!Finite(left.delta, right.delta, gamma.low, gamma.high)) return {};
    return GreekBounds{Between(left.delta, right.delta), gamma};
}

bool PriceAnalytical(const HedgeContract& c, const HedgeForecastMarket& market, const HedgeBandPolicy& policy,
                     std::span<const double> reviews, double diffusion, double opening, double log_strike,
                     HedgeForecast& out, std::span<const HedgeContract> additional = {}) {
    const bool portfolio = !additional.empty();
    const double scale = portfolio ? 1 : c.futures_per_delta;
    const bool monotone_delta = !c.dynamics && std::ranges::all_of(additional, [&](const auto& leg) {
        return !leg.dynamics && std::signbit(leg.futures_per_delta) == std::signbit(c.futures_per_delta);
    });
    std::vector<double> additional_strikes;
    for (const auto& leg : additional) additional_strikes.push_back(std::log(leg.option.strike / market.forward));
    const double drift = -.5 * diffusion * diffusion;
    const double width = kCellWidth * diffusion;
    if (!Finite(drift))
        return false;
    const int jump = width > 0 ? kStepRadius : 0;
    const double cells_per_side = jump == 0 ? 0 : std::ceil(kTailStddev * std::sqrt(reviews.size()) / kCellWidth);
    if (cells_per_side >= std::numeric_limits<int>::max() / 2)
        return false;
    const int extent = static_cast<int>(cells_per_side);
    out.analytical_grid_width = 2 * extent + 1;
    std::vector<PriceCell> current(2 * extent + 1), next(current.size());
    IncomingCell incoming;
    std::vector<OrderBoundary> boundaries;
    current[extent].emplace(opening, 1);
    const auto book_trade = [&](PriceCell& cell, double position, int order, double mass) {
        if (mass > 0) {
            out.count += mass * (order != 0);
            out.volume += mass * std::abs(order);
            cell[position + order] += mass;
        }
    };
    int previous_radius = 0;
    double log_mean = 0;
    bool valid = true;
    std::size_t review_number = 0;
    for (double years : reviews) {
        log_mean += drift;
        const bool first = ++review_number == 1;
        const double remaining = c.option.expiry - years;
        const double discount = c.dynamics && c.option.discount != 1
            ? std::pow(c.option.discount, remaining / c.option.expiry) : c.option.discount;
        const double gamma_peak = jump > 0 && !portfolio && !c.dynamics && !policy.UsesFixedHedgeBand()
            ? (log_strike - 1.5 * c.option.vol * c.option.vol * remaining - log_mean) / width
            : NAN;
        const int radius = jump == 0 ? 0 :
            static_cast<int>(std::ceil(kTailStddev * std::sqrt(review_number) / kCellWidth));
        const auto greeks_at = [&](double grid_point) {
            const double log_return = log_mean + grid_point * width;
            const ReviewPoint point{market.forward * std::exp(log_return), log_return, years};
            auto greeks = ReviewGreeks(c, log_strike, point);
            if (portfolio) {
                greeks.delta *= c.futures_per_delta;
                greeks.gamma *= c.futures_per_delta;
                for (std::size_t j = 0; j < additional.size(); ++j) {
                    const auto& leg = additional[j];
                    const auto next = ReviewGreeks(leg, additional_strikes[j], point);
                    greeks.delta += leg.futures_per_delta * next.delta;
                    greeks.gamma += leg.futures_per_delta * next.gamma;
                }
            }
            valid &= Finite(greeks.delta * scale, greeks.gamma * scale);
            return greeks;
        };
        const double peak_gamma = std::abs(gamma_peak) <= radius + .5 ? greeks_at(gamma_peak).gamma : 0.;
        auto left = greeks_at(-radius - .5);
        double review_mass = 0;
        for (int i = -radius; i <= radius; ++i) {
            const auto center = greeks_at(i);
            const auto right = jump == 0 ? center : greeks_at(i + .5);
            if (!valid)
                return false;
            const int first_source = first ? 0 : std::max(-previous_radius, i - jump);
            const int last_source = first ? 0 : std::min(previous_radius, i + jump);
            // The first review starts at the known forward. Subsequent reviews
            // start from cell centres and use the binning variance correction.
            const auto lower_cdf = [&](int j) {
                if (i == -radius || (!first && i == j - jump))
                    return 0.;
                if (first)
                    return NormalCdf((i - .5) * kCellWidth);
                return kGaussianCdf[i - j + jump];
            };
            const auto upper_cdf = [&](int j) {
                if (i == radius || (!first && i == j + jump))
                    return 1.;
                if (first)
                    return NormalCdf((i + .5) * kCellWidth);
                return kGaussianCdf[i - j + jump + 1];
            };
            incoming.clear();
            for (int j = first_source; j <= last_source; ++j) {
                const double weight = upper_cdf(j) - lower_cdf(j);
                if (weight <= 0) continue;
                for (const auto& [position, probability] : current[j + extent]) {
                    if (weight * probability > 0) {
                        auto& mass = incoming[position];
                        mass.source[j - first_source] = probability;
                        mass.total += weight * probability;
                    }
                }
            }
            if (incoming.empty()) {
                left = right;
                continue;
            }
            auto& priced = next[i + extent];
            // Every integer inventory shares its rounding thresholds with
            // neighbouring inventories. Reuse greeks and CDFs on the dyadic grid.
            std::map<double, DeltaGamma> samples;
            std::map<std::pair<double, double>, std::optional<GreekBounds>> effective_bounds;
            const auto bound_effective = [&](double a, double b) {
                return BoundaryValue(effective_bounds, std::pair{a, b}, [&] {
                    const Range moves{log_mean + (i + a) * width, log_mean + (i + b) * width};
                    if (!portfolio) {
                        return BoundEffectiveGreeks(c, market.forward, log_strike, remaining, discount, moves);
                    }
                    const auto first = BoundContractGreeks(c, market.forward, log_strike, years, moves);
                    if (!first) return std::optional<GreekBounds>{};
                    GreekBounds total{first->delta * c.futures_per_delta, first->gamma * c.futures_per_delta};
                    for (std::size_t j = 0; j < additional.size(); ++j) {
                        const auto& leg = additional[j];
                        const auto bounds = BoundContractGreeks(leg, market.forward, additional_strikes[j], years, moves);
                        if (!bounds) return std::optional<GreekBounds>{};
                        total.delta = total.delta + bounds->delta * leg.futures_per_delta;
                        total.gamma = total.gamma + bounds->gamma * leg.futures_per_delta;
                    }
                    return std::optional{total};
                });
            };
            std::map<double, SourceWeights> boundary_weights;
            const auto weights_below = [&](double offset) {
                return BoundaryValue(boundary_weights, offset, [&] {
                    SourceWeights weights{};
                    const double sigma = first ? 1. : kBinnedStddev;
                    for (int j = first_source; j <= last_source; ++j) {
                        if (offset == -.5)
                            continue;
                        const double cdf = offset == .5 ? upper_cdf(j)
                            : NormalCdf((i - j + offset) * kCellWidth / sigma);
                        weights[j - first_source] = cdf - lower_cdf(j);
                    }
                    return weights;
                });
            };
            const auto sample = [&](double offset) {
                return BoundaryValue(samples, offset, [&] { return greeks_at(i + offset); });
            };
            const int sources = last_source - first_source + 1;
            const double band = std::max(.5, policy.Band(0, 0, market.tick, market.cost_ticks));
            const bool fixed_cell_priced = monotone_delta && policy.UsesFixedHedgeBand() && incoming.size() >= 16 &&
                PriceFixedCell(scale * left.delta, scale * right.delta, band, incoming, sources,
                               [&](double offset) { return scale * sample(offset).delta; },
                               weights_below, priced, out);
            if (!fixed_cell_priced) {
                // Bound the work of a loose interval enclosure while retaining
                // full depth for narrow crossings. Reject an unresolved forecast.
                int remaining_nodes = 1 << 20;
                for (const auto& [position, mass] : incoming) {
                    const auto order_for = [&](DeltaGamma greeks) {
                        return DecideDeltaHedge(policy, scale, greeks, position, market.tick, market.cost_ticks).order;
                    };
                    const int middle_order = order_for(center);
                    if (jump == 0) {
                        book_trade(priced, position, middle_order, mass.total);
                        continue;
                    }
                    const int left_order = order_for(left);
                    const int right_order = order_for(right);
                    const auto sample_at = [&](double offset) {
                        const auto greeks = sample(offset);
                        return std::pair{greeks, order_for(greeks)};
                    };
                    // Refine any interval that may cross an order threshold
                    // down to 2^-23 of a cell on the first review and 2^-14 later.
                    const int depth = first ? 22 : 13;
                    const auto constant = [&](double a, double b, DeltaGamma ga, DeltaGamma gb, int order) {
                        if (portfolio || c.dynamics) {
                            const auto bounds = bound_effective(a, b);
                            return bounds && ConstantEffectiveOrder(*bounds, position, scale, policy, market, order);
                        }
                        const double max_gamma = i + a <= gamma_peak && gamma_peak <= i + b
                            ? peak_gamma : std::max(ga.gamma, gb.gamma);
                        return ConstantVanillaOrder(position, scale, ga, gb, max_gamma, policy, market, order);
                    };
                    boundaries.clear();
                    if (!FindOrderBoundaries(-.5, 0., left, center, left_order, middle_order, sample_at, constant,
                                             boundaries, depth, remaining_nodes) ||
                        !FindOrderBoundaries(0., .5, center, right, middle_order, right_order, sample_at, constant,
                                             boundaries, depth, remaining_nodes) || !valid)
                        return false;
                    double allocated = 0;
                    int order = left_order;
                    for (const auto& [offset, next_order] : boundaries) {
                        const double below = std::clamp(WeightedMass(weights_below(offset), mass.source, sources),
                                                        allocated, mass.total);
                        book_trade(priced, position, order, below - allocated);
                        allocated = below;
                        order = next_order;
                    }
                    book_trade(priced, position, order, mass.total - allocated);
                }
            }
            for (const auto& [position, probability] : priced)
                review_mass += probability;
            left = right;
        }
        // Check the joint distribution before propagating it into another review.
        if (!valid || !(std::abs(review_mass - 1) <= 1e-10))
            return false;
        for (int i = -previous_radius; i <= previous_radius; ++i)
            current[i + extent].clear();
        current.swap(next);
        previous_radius = radius;
    }

    for (int i = -previous_radius; i <= previous_radius; ++i) {
        for (const auto& [position, probability] : current[i + extent])
            out.closing += probability * std::abs(position);
    }
    out.closing *= market.cost_per_contract;
    out.rebalance = out.volume * market.cost_per_contract;
    out.few_expected_rebalances = out.count < 1;
    return Finite(out.total());
}

// Keep the shortcut in a well-conditioned vanilla domain. The log envelope
// allows 64 standard deviations per review and also covers analytical tails.
bool CanSkipFreeHedge(const HedgeContract& c, const HedgeForecastMarket& m, double last_years,
                      std::size_t reviews, double diffusion, double log_strike) {
    if (c.dynamics)
        return false;
    const double stddev = c.option.vol * std::sqrt(c.option.expiry - last_years);
    const double log_range = reviews * (64 * diffusion + .5 * diffusion * diffusion);
    const double log_forward = std::log(m.forward);
    const double log_discount = std::log(std::max(1., c.option.discount));
    const double log_scale = std::log(std::abs(c.futures_per_delta));
    return stddev >= 1e-100 && c.option.vol * std::sqrt(c.option.expiry) <= 24 &&
           std::abs(log_forward) + log_range < 300 && std::abs(log_strike) + log_range < 300 &&
           log_discount + std::max(0., log_scale) - (log_forward - log_range) - std::log(stddev) < 600 &&
           log_discount + log_scale < 600;
}

void NoteDeterministicCosts(HedgeForecast& forecast) {
    forecast.stddev = 0;
    forecast.p50 = forecast.p90 = forecast.p95 = forecast.total();
}

double Quantile(std::span<const double> sorted, double q) {
    const double i = (sorted.size() - 1) * q;
    return std::lerp(sorted[static_cast<size_t>(i)], sorted[static_cast<size_t>(std::ceil(i))],
                     i - std::floor(i));
}

// Independent blocks start from the same seed. Each candidate therefore sees
// the same path prefix and reduction order as in a single unsplit forecast.
void ForecastBlock(std::span<const HedgeContract> contracts, std::span<std::optional<HedgeForecast>> result,
                   const HedgeForecastMarket& m, const HedgeBandPolicy& policy, const HedgeCostSettings& cfg,
                   HedgeForecastDetail detail, const std::vector<double>& years, double diffusion) {
    const bool mc = cfg.method == HedgeCostMethod::MonteCarlo;
    const bool analytical = cfg.method == HedgeCostMethod::Analytical;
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
        if (detail == HedgeForecastDetail::CostsOnly && m.cost_per_contract == 0 && !years.empty() &&
            CanSkipFreeHedge(c, m, last_years, years.size(), diffusion, log_strike)) {
            out.elapsed_us = Micros(start);
            continue;
        }
        if (years.empty() || NoFutureTrade(c, opening, policy)) {
            out.closing = std::abs(opening) * m.cost_per_contract;
            out.few_expected_rebalances = true;
            if (mc) NoteDeterministicCosts(out);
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
        return;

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
}

} // namespace

std::vector<std::optional<HedgeForecast>> ForecastHedges(std::span<const HedgeContract> contracts,
                                                         const HedgeForecastMarket& m,
                                                         const HedgeBandPolicy& policy,
                                                         const HedgeCostSettings& cfg,
                                                         HedgeForecastDetail detail) {
    std::vector<std::optional<HedgeForecast>> result(contracts.size());
    if (contracts.empty() || !cfg.enabled || !Pos(m.forward, m.holding_seconds, m.tick) ||
        !NonNeg(m.rv, m.cost_ticks, m.cost_per_contract) || cfg.time_step_seconds < 1)
        return result;
    const bool mc = cfg.method == HedgeCostMethod::MonteCarlo;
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
    const auto blocks = m.workers ? std::min(contracts.size(), m.workers->Size()) : 1;
    if (blocks == 1) {
        ForecastBlock(contracts, result, m, policy, cfg, detail, years, diffusion);
    } else {
        m.workers->ForEach(blocks, [&](std::size_t i) {
            const auto first = i * contracts.size() / blocks;
            const auto end = (i + 1) * contracts.size() / blocks;
            ForecastBlock(contracts.subspan(first, end - first), std::span(result).subspan(first, end - first),
                          m, policy, cfg, detail, years, diffusion);
        });
    }
    return result;
}

namespace {

DeltaGamma SumGreeks(std::span<const DeltaGamma> units, std::span<const HedgeLegQuantity> legs) {
    DeltaGamma result{};
    for (const auto [leg, qty] : legs) {
        result.delta += units[leg].delta * qty;
        result.gamma += units[leg].gamma * qty;
    }
    return result;
}

struct PortfolioSimulation {
    double opening = 0;
    double position = 0;
    double path_turnover = 0;
    double pair_turnover = 0;
    double pair_closing = 0;
    int traded_pairs = 0;
    Moments turnover, liquidation;
    std::vector<double> totals;
};

} // namespace

std::vector<std::optional<HedgeForecast>> ForecastPortfolioHedges(
    std::span<const HedgeContract> legs, std::span<const std::vector<HedgeLegQuantity>> alternatives,
    double starting, const HedgeForecastMarket& market, const HedgeBandPolicy& policy,
    const HedgeCostSettings& cfg, HedgeForecastDetail detail) {
    std::vector<std::optional<HedgeForecast>> results(alternatives.size());
    if (!cfg.enabled) {
        std::ranges::fill(results, HedgeForecast{});
        return results;
    }
    if (!Pos(market.forward, market.holding_seconds, market.tick) ||
        !NonNeg(market.rv, market.cost_ticks, market.cost_per_contract) ||
        !Finite(starting) || starting != std::trunc(starting) || cfg.time_step_seconds < 1 ||
        (cfg.method == HedgeCostMethod::MonteCarlo && cfg.paths < 1)) {
        return results;
    }
    const bool analytical = cfg.method == HedgeCostMethod::Analytical;
    const bool paired_fast = cfg.method == HedgeCostMethod::FastMonteCarlo &&
                             alternatives.size() > 1 && !alternatives.front().empty();
    const bool independent = !paired_fast && std::ranges::all_of(alternatives, [](const auto& alternative) {
        return alternative.size() <= 1;
    });
    if (analytical || independent) {
        // A single-leg analytical forecast keeps its exact threshold cases and
        // shortcuts, independent of the other alternatives in the batch.
        std::vector<HedgeContract> single;
        std::vector<std::size_t> indices;
        for (std::size_t i = 0; i < alternatives.size(); ++i) {
            const auto& alternative = alternatives[i];
            if (alternative.empty()) {
                const double cost = std::abs(starting) * market.cost_per_contract;
                if (!Finite(cost)) continue;
                auto& out = results[i].emplace();
                out.initial = cost;
                out.few_expected_rebalances = true;
                if (cfg.method == HedgeCostMethod::MonteCarlo) NoteDeterministicCosts(out);
            } else if (alternative.size() == 1) {
                const auto [leg, quantity] = alternative.front();
                if (leg >= legs.size() || quantity <= 0) continue;
                auto contract = legs[leg];
                contract.futures_per_delta *= quantity;
                contract.starting_position = starting;
                single.push_back(contract);
                indices.push_back(i);
            }
        }
        const auto forecasts = ForecastHedges(single, market, policy, cfg, detail);
        for (std::size_t j = 0; j < indices.size(); ++j) results[indices[j]] = forecasts[j];
        if (independent) return results;
    }
    const auto start = Clock::now();
    auto years = HedgeReviewTimes(market, cfg.time_step_seconds);
    for (auto& year : years) year /= kSecondsPerYear;
    const double annual = market.clock ? market.clock->AnnualTradingSeconds() : kSecondsPerYear;
    const double diffusion = market.rv * std::sqrt(cfg.time_step_seconds / annual);
    if (!Finite(diffusion * diffusion)) return results;

    std::vector<DeltaGamma> units;
    std::vector<bool> valid;
    for (const auto& leg : legs) {
        units.push_back({leg.futures_per_delta * leg.delta, leg.futures_per_delta * leg.gamma});
        valid.push_back(leg.futures_per_delta != 0 && Pos(leg.option.strike, leg.option.expiry,
                        leg.option.discount, leg.option.vol) && Finite(units.back().delta, units.back().gamma) &&
                        market.holding_seconds <= leg.option.expiry * kSecondsPerYear);
    }
    std::vector<PortfolioSimulation> simulations(alternatives.size());
    std::vector<std::size_t> active;
    for (std::size_t i = 0; i < alternatives.size(); ++i) {
        const auto& legs_in_position = alternatives[i];
        if (analytical && legs_in_position.size() <= 1) continue;
        if (!std::ranges::all_of(legs_in_position, [&](auto leg) {
                return leg.leg < valid.size() && valid[leg.leg] && leg.quantity > 0;
            })) continue;
        auto& out = results[i].emplace();
        const auto exposure = SumGreeks(units, legs_in_position);
        if (!Finite(exposure.delta, exposure.gamma)) {
            results[i].reset();
            continue;
        }
        const int order = DecideDeltaHedge(policy, 1, exposure, starting, market.tick, market.cost_ticks,
            legs_in_position.empty() ? HedgeAction::Flatten : HedgeAction::Rebalance).order;
        out.initial = std::abs(order) * market.cost_per_contract;
        auto& sim = simulations[i];
        sim.opening = starting + order;
        if (years.empty() || legs_in_position.empty()) {
            out.closing = std::abs(sim.opening) * market.cost_per_contract;
            out.few_expected_rebalances = true;
            if (!Finite(out.total())) {
                results[i].reset();
            } else if (cfg.method == HedgeCostMethod::MonteCarlo) {
                NoteDeterministicCosts(out);
            }
        } else {
            active.push_back(i);
        }
    }
    if (active.empty()) return results;
    if (analytical) {
        // All legs see the same forward in each grid cell. The transition
        // applies one rounded order to their combined delta and gamma.
        std::vector<HedgeContract> weighted;
        for (const auto i : active) {
            weighted.clear();
            for (const auto [leg, qty] : alternatives[i]) {
                auto& contract = weighted.emplace_back(legs[leg]);
                contract.futures_per_delta *= qty;
                contract.starting_position = starting;
            }
            const auto& first = weighted.front();
            if (!PriceAnalytical(first, market, policy, years, diffusion, simulations[i].opening,
                                 std::log(first.option.strike / market.forward), *results[i],
                                 std::span(weighted).subspan(1))) {
                results[i].reset();
            }
        }
    } else {
        const bool mc = cfg.method == HedgeCostMethod::MonteCarlo;
        constexpr int min_pairs = 32, max_pairs = 256;
        const int max_batches = market.rv == 0 ? 1 : mc ? cfg.paths :
            std::clamp(static_cast<int>(max_pairs * 144. / years.size()), min_pairs, max_pairs);
        const int paths = !mc && market.rv > 0 ? 2 : 1;
        const double drift = -.5 * diffusion * diffusion;
        std::mt19937_64 rng(cfg.seed);
        std::normal_distribution<double> normal;
        std::vector<double> shocks(years.size()), log_strikes;
        for (const auto& leg : legs) log_strikes.push_back(std::log(leg.option.strike / market.forward));
        int batches = 0;
        while (batches < max_batches && !active.empty()) {
            ++batches;
            for (auto& shock : shocks) shock = diffusion * normal(rng);
            for (const auto i : active) {
                simulations[i].pair_turnover = 0;
                simulations[i].pair_closing = 0;
            }
            for (int path = 0; path < paths; ++path) {
                for (const auto i : active) {
                    simulations[i].position = simulations[i].opening;
                    simulations[i].path_turnover = 0;
                }
                double move = 0;
                for (std::size_t review = 0; review < years.size(); ++review) {
                    move += drift + (path == 0 ? shocks[review] : -shocks[review]);
                    const ReviewPoint point{market.forward * std::exp(move), move, years[review]};
                    for (std::size_t j = 0; j < legs.size(); ++j) {
                        if (!valid[j]) continue;
                        const auto g = ReviewGreeks(legs[j], log_strikes[j], point);
                        units[j] = {legs[j].futures_per_delta * g.delta, legs[j].futures_per_delta * g.gamma};
                    }
                    std::erase_if(active, [&](auto i) {
                        const auto exposure = SumGreeks(units, alternatives[i]);
                        if (!Finite(exposure.delta, exposure.gamma)) {
                            results[i].reset();
                            return true;
                        }
                        auto& sim = simulations[i];
                        const int order = DecideDeltaHedge(policy, 1, exposure, sim.position,
                                                           market.tick, market.cost_ticks).order;
                        sim.position += order;
                        sim.path_turnover += std::abs(order);
                        results[i]->count += order != 0;
                        return false;
                    });
                }
                for (const auto i : active) {
                    auto& sim = simulations[i];
                    sim.pair_turnover += sim.path_turnover;
                    sim.pair_closing += std::abs(sim.position);
                    if (mc && detail == HedgeForecastDetail::Full) {
                        sim.totals.push_back(results[i]->initial +
                            (sim.path_turnover + std::abs(sim.position)) * market.cost_per_contract);
                    }
                }
            }
            for (const auto i : active) {
                auto& sim = simulations[i];
                sim.turnover.Add(sim.pair_turnover / paths, batches);
                sim.liquidation.Add(sim.pair_closing / paths, batches);
                sim.traded_pairs += sim.pair_turnover > 0;
            }
            // Stop at a common prefix so estimated cost differences use paired paths.
            if (!mc && batches % min_pairs == 0 && std::ranges::all_of(active, [&](auto i) {
                    const auto& sim = simulations[i];
                    return sim.traded_pairs >= 8 && sim.turnover.WithinCostTolerance(batches) &&
                           sim.liquidation.WithinCostTolerance(batches);
                })) break;
        }
        for (const auto i : active) {
            auto& out = *results[i];
            auto& sim = simulations[i];
            out.count /= static_cast<double>(batches) * paths;
            out.volume = sim.turnover.mean;
            out.rebalance = out.volume * market.cost_per_contract;
            out.closing = sim.liquidation.mean * market.cost_per_contract;
            out.few_expected_rebalances = out.count < 1;
            if (!sim.totals.empty()) {
                double squared = 0;
                for (double total : sim.totals) squared += std::pow(total - out.total(), 2);
                out.stddev = std::sqrt(squared / sim.totals.size());
                std::ranges::sort(sim.totals);
                out.p50 = Quantile(sim.totals, .50);
                out.p90 = Quantile(sim.totals, .90);
                out.p95 = Quantile(sim.totals, .95);
            }
        }
    }
    for (auto& out : results) {
        if (out && !Finite(out->total())) out.reset();
        if (out) out->elapsed_us = Micros(start) / results.size();
    }
    return results;
}

} // namespace te
