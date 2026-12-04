#include "strategy/gamma_scalping/svi.hpp"

#include "strategy/gamma_scalping/numeric.hpp"
#include <Eigen/Cholesky>
#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <iterator>
#include <numeric>

namespace te {
namespace {

constexpr double nan = std::numeric_limits<double>::quiet_NaN();
using Vector = Eigen::Matrix<double, 5, 1>;
using Matrix = Eigen::Matrix<double, 5, 5>;

struct Observation {
    double k, w, iv, weight;
};

bool ValidGrid(const SviOptions& options) {
    return options.grid_points >= 3 && options.grid_points <= 100000 && NonNeg(options.epsilon);
}

std::vector<double> Grid(std::span<const double> knots, int points) {
    const double wing = std::max(1.0, knots.back() - knots.front());
    std::vector<double> grid;
    grid.reserve(points + 2 * knots.size());
    for (int i = 0; i < points; ++i) {
        grid.push_back(std::lerp(knots.front() - wing, knots.back() + wing, double(i) / (points - 1)));
    }
    for (std::size_t i = 0; i < knots.size(); ++i) {
        grid.push_back(knots[i]);
        if (i) {
            grid.push_back(std::midpoint(knots[i - 1], knots[i]));
        }
    }
    std::sort(grid.begin(), grid.end());
    grid.erase(std::unique(grid.begin(), grid.end()), grid.end());
    return grid;
}

SviDensityCheck CheckDensity(const RawSvi& p, std::span<const double> base, double epsilon) {
    SviDensityCheck result;
    if (!p.admissible() || base.empty()) {
        result.violations = 1;
        return result;
    }
    // Probe the bend even if its width is much smaller than a grid interval.
    constexpr std::array offsets{-8., -2., -1., -0.5, 0., 0.5, 1., 2., 8.};
    std::array<double, offsets.size()> probes;
    auto last = probes.begin();
    for (double z : offsets) {
        const double k = p.m + z * p.s;
        if (k > base.front() && k < base.back()) {
            *last++ = k;
        }
    }
    std::vector<double> grid;
    grid.reserve(base.size() + (last - probes.begin()));
    std::merge(base.begin(), base.end(), probes.begin(), last, std::back_inserter(grid));
    grid.erase(std::unique(grid.begin(), grid.end()), grid.end());
    const auto record = [&](double k, double g) {
        if (!Finite(g) || g < -epsilon) {
            ++result.violations;
        }
        if (Finite(g) && (!Finite(result.min_g) || g < result.min_g)) {
            result.min_g = g;
            result.min_k = k;
        }
    };
    std::vector<double> values;
    values.reserve(grid.size());
    for (double k : grid) {
        values.push_back(p.durrleman(k));
        record(k, values.back());
    }
    for (std::size_t i = 1; i + 1 < grid.size(); ++i) {
        if (!(values[i] <= values[i - 1] && values[i] <= values[i + 1]) ||
            (values[i] == values[i - 1] && values[i] == values[i + 1])) {
            continue;
        }
        double left = grid[i - 1], right = grid[i + 1];
        for (int j = 0; j < 32; ++j) {
            const double a = std::lerp(left, right, 1.0 / 3);
            const double b = std::lerp(left, right, 2.0 / 3);
            if (p.durrleman(a) < p.durrleman(b)) {
                right = b;
            } else {
                left = a;
            }
        }
        const double k = std::midpoint(left, right);
        record(k, p.durrleman(k));
    }
    return result;
}

double Loss(const RawSvi& p, std::span<const Observation> rows) {
    double loss = 0;
    for (const auto& row : rows) {
        const double residual = p.totalVariance(row.k) - row.w;
        loss += row.weight * residual * residual;
    }
    return loss;
}

// Damped Gauss-Newton with a feasibility test on every proposed update.
// Rejected steps increase the damping and leave the last feasible iterate intact.
bool Optimize(RawSvi& p, std::span<const Observation> rows, const std::vector<double>& grid,
              const SviOptions& options, int& iterations) {
    double lambda = 1e-3;
    double loss = Loss(p, rows);
    for (int i = 0; i < options.max_iterations; ++i) {
        ++iterations;
        Matrix h = Matrix::Zero();
        Vector grad = Vector::Zero();
        for (const auto& row : rows) {
            const double x = row.k - p.m, r = std::hypot(x, p.s);
            Vector jac;
            jac << 1, p.rho * x + r, p.b * x, -p.b * (p.rho + x / r), p.b * p.s / r;
            h.noalias() += row.weight * jac * jac.transpose();
            grad.noalias() += row.weight * (p.totalVariance(row.k) - row.w) * jac;
        }
        if (loss < 1e-26 || grad.lpNorm<Eigen::Infinity>() < 1e-13) {
            return true;
        }
        for (int j = 0; j < 5; ++j) {
            h(j, j) += lambda * std::max(h(j, j), 1e-14);
        }
        const Vector step = h.ldlt().solve(-grad);
        if (!step.allFinite()) {
            return false;
        }
        const RawSvi trial{p.a + step[0], p.b + step[1], p.rho + step[2], p.m + step[3], p.s + step[4]};
        const double next = trial.admissible() ? Loss(trial, rows) : nan;
        if (next < loss && CheckDensity(trial, grid, options.epsilon).violations == 0) {
            p = trial;
            if (loss - next <= 1e-11 * loss || step.norm() < 1e-11) {
                return true;
            }
            loss = next;
            lambda = std::max(1e-12, lambda / 3);
        } else {
            lambda *= 5;
            if (lambda > 1e18) {
                return false;
            }
        }
    }
    return false;
}

} // namespace

bool RawSvi::admissible() const {
    return Finite(a, b, rho, m, s) && b >= 0 && std::abs(rho) < 1 && s > 0 &&
           Pos(a + b * s * std::sqrt((1 - rho) * (1 + rho))) && b * (1 + rho) < 2 && b * (1 - rho) < 2;
}

double RawSvi::totalVariance(double k) const {
    const double x = k - m;
    return a + b * (rho * x + std::hypot(x, s));
}

double RawSvi::impliedVolatility(double k, double t) const {
    const double w = totalVariance(k);
    return Pos(w, t) ? std::sqrt(w / t) : nan;
}

double RawSvi::firstDerivative(double k) const {
    const double x = k - m;
    return b * (rho + x / std::hypot(x, s));
}

double RawSvi::secondDerivative(double k) const {
    if (!Finite(k)) {
        return nan;
    }
    const double r = std::hypot(k - m, s);
    return b * (s / r) * (s / r) / r;
}

double RawSvi::durrleman(double k) const {
    const double x = k - m, r = std::hypot(x, s);
    const double w = a + b * (rho * x + r);
    if (!Pos(w)) {
        return nan;
    }
    const double dw = b * (rho + x / r);
    const double term = 1 - k * dw / (2 * w);
    return term * term - dw * dw * 0.25 * (1 / w + 0.25) + 0.5 * b * (s / r) * (s / r) / r;
}

SviDensityCheck ValidateSvi(const RawSvi& p, std::span<const double> knots, const SviOptions& options) {
    if (!ValidGrid(options) || knots.empty() || !std::ranges::all_of(knots, [](double k) { return Finite(k); }) ||
        !std::ranges::is_sorted(knots)) {
        return {.violations = 1};
    }
    return CheckDensity(p, Grid(knots, options.grid_points), options.epsilon);
}

bool RawSviSmile::fit(const SmileFit& data) {
    return fit(data, {}, 0);
}

bool RawSviSmile::fit(const SmileFit& data, const SmileGridReport& raw, double price_tolerance) {
    const auto start = std::chrono::steady_clock::now();
    diagnostics = {};
    knots_.clear();
    t_ = data.expiry;
    calibrate(data);
    diagnostics.node_violations = raw.bounds.count + raw.vertical.count + raw.butterfly.count + raw.invalid;
    if (diagnostics.valid()) {
        if (raw.BlocksEntry(price_tolerance)) {
            diagnostics.reason = "filtered_call_prices";
        } else {
            warm_ = diagnostics.candidate;
        }
    }
    diagnostics.fit_us =
        std::chrono::duration<double, std::micro>(std::chrono::steady_clock::now() - start).count();
    return diagnostics.valid();
}

void RawSviSmile::calibrate(const SmileFit& data) {
    auto& d = diagnostics;
    d.reason = "invalid_input";
    const std::size_t n = data.strikes.size();
    if (!ValidGrid(options) || !Pos(t_, data.forward, discount, options.variance_floor, options.max_iv_error) ||
        data.iv.size() != n || (!data.iv_variances.empty() && data.iv_variances.size() != n) ||
        (!data.covariance.empty() &&
         (n == 0 || data.covariance.size() / n != n || data.covariance.size() % n != 0))) {
        return;
    }
    std::vector<Observation> rows;
    rows.reserve(n);
    double largest_weight = 0;
    for (std::size_t i = 0; i < n; ++i) {
        const double iv = data.iv[i];
        const double var = !data.iv_variances.empty() ? data.iv_variances[i]
                                                      : (data.covariance.empty() ? 0 : data.covariance[i * n + i]);
        if (!Pos(iv, data.strikes[i]) || !NonNeg(var)) {
            continue;
        }
        const double k = std::log(data.strikes[i] / data.forward), w = iv * iv * t_;
        const double slope = 2 * t_ * iv;
        const double variance = slope * slope * var;
        if (!Finite(k, variance) || !Pos(w)) {
            continue;
        }
        const double weight = 1 / std::max(variance, options.variance_floor);
        if (!Pos(weight)) {
            continue;
        }
        largest_weight = std::max(largest_weight, weight);
        rows.push_back({k, w, iv, weight});
        ++d.observations;
    }
    if (d.observations != n) {
        return;
    }
    if (n < 5) {
        d.reason = "insufficient_observations";
        return;
    }
    std::ranges::sort(rows, {}, &Observation::k);
    for (auto& row : rows) {
        if (!knots_.empty() && row.k <= knots_.back()) {
            return;
        }
        knots_.push_back(row.k);
        row.weight /= largest_weight;
    }
    const auto [lo, hi] = std::ranges::minmax_element(rows, {}, &Observation::w);
    const double span = knots_.back() - knots_.front();
    const auto grid = Grid(knots_, options.grid_points);
    RawSvi fit{lo->w, 0, 0, lo->k, std::max(0.001, span / 4)};
    if (hi->w - lo->w <= 1e-13 * lo->w) {
        d.optimizer = "flat";
    } else {
        const double b = std::min(0.5, (hi->w - lo->w) / span);
        const RawSvi cold{lo->w, b, 0, lo->k, fit.s};
        const auto feasible = [&](const RawSvi& p) {
            return CheckDensity(p, grid, options.epsilon).violations == 0;
        };
        if (warm_ && feasible(*warm_)) {
            fit = *warm_;
            d.warm_start = true;
        } else if (feasible(cold)) {
            fit = cold;
        }
        bool converged = Optimize(fit, rows, grid, options, d.iterations);
        if (!converged && d.warm_start && feasible(cold)) {
            fit = cold;
            converged = Optimize(fit, rows, grid, options, d.iterations);
        }
        d.optimizer = converged ? "converged" : "no_convergence";
    }
    d.candidate = fit;
    d.density = CheckDensity(fit, grid, options.epsilon);
    double sq_iv = 0, sq_w = 0;
    d.max_iv_error = d.max_w_error = 0;
    for (const auto& row : rows) {
        const double ew = fit.totalVariance(row.k) - row.w, eiv = fit.impliedVolatility(row.k, t_) - row.iv;
        sq_iv += eiv * eiv;
        sq_w += ew * ew;
        d.max_iv_error = std::max(d.max_iv_error, std::abs(eiv));
        d.max_w_error = std::max(d.max_w_error, std::abs(ew));
    }
    d.rmse_iv = std::sqrt(sq_iv / n);
    d.rmse_w = std::sqrt(sq_w / n);
    std::vector<CallPrice> prices;
    prices.reserve(grid.size());
    for (double k : grid) {
        const double strike = data.forward * std::exp(k);
        const double vol = fit.impliedVolatility(k, t_);
        if (!prices.empty() && strike == prices.back().strike) {
            continue;
        }
        prices.push_back(
            {strike, Pos(strike, vol)
                         ? PriceGreeks(OptionRight::Call, {data.forward, strike, vol, t_, discount}).price
                         : nan});
    }
    d.prices = ValidateCallPrices(prices, data.forward, discount);
    if (d.optimizer == "no_convergence") {
        d.reason = "optimizer_failed";
    } else if (d.density.violations) {
        d.reason = "density_violation";
    } else if (d.prices.BlocksEntry(0)) {
        d.reason = "call_price_violation";
    } else if (!Finite(d.rmse_iv, d.rmse_w) || d.max_iv_error > options.max_iv_error) {
        d.reason = "fit_error";
    } else {
        d.reason = "ok";
    }
}

SviDensityCheck RawSviSmile::validate() const {
    return diagnostics.candidate ? ValidateSvi(*diagnostics.candidate, knots_, options)
                                 : SviDensityCheck{.violations = 1};
}

std::optional<double> RawSviSmile::variance(double k) const {
    return diagnostics.valid() ? IfPos(diagnostics.candidate->totalVariance(k)) : std::nullopt;
}
std::optional<double> RawSviSmile::varianceDerivative(double k) const {
    return diagnostics.valid() ? IfFinite(diagnostics.candidate->firstDerivative(k)) : std::nullopt;
}
std::optional<double> RawSviSmile::varianceSecondDerivative(double k) const {
    return diagnostics.valid() ? IfFinite(diagnostics.candidate->secondDerivative(k)) : std::nullopt;
}
std::optional<double> RawSviSmile::iv(double k) const {
    return impliedVolatility(k, t_);
}
std::optional<double> RawSviSmile::impliedVolatility(double k, double t) const {
    return diagnostics.valid() ? IfPos(diagnostics.candidate->impliedVolatility(k, t)) : std::nullopt;
}
std::optional<double> RawSviSmile::ivDerivative(double k) const {
    const auto v = iv(k), dw = varianceDerivative(k);
    return v && dw ? IfFinite(*dw / (2 * t_ * *v)) : std::nullopt;
}
std::optional<double> RawSviSmile::ivSecondDerivative(double k) const {
    const auto v = iv(k), dv = ivDerivative(k), d2w = varianceSecondDerivative(k);
    return v && dv && d2w ? IfFinite((*d2w / (2 * t_) - *dv * *dv) / *v) : std::nullopt;
}

} // namespace te
