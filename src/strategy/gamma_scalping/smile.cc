#include "strategy/gamma_scalping/smile.hpp"

#include "strategy/gamma_scalping/numeric.hpp"

#include <algorithm>
#include <cmath>
#include <vector>

namespace te {
namespace {

struct Knot {
    double k = 0;
    double w = 0;
};

// One member of an evaluation, empty when the evaluation is.
[[nodiscard]] std::optional<double> Field(const auto& at, auto member) {
    return at ? std::optional<double>((*at).*member) : std::nullopt;
}

}  // namespace

void CubicSplineSmile::Clear() noexcept {
    k_.clear();
    w_.clear();
    second_.clear();
    expiry_ = 0;
    ready_ = false;
}

bool CubicSplineSmile::fit(const SmileFit& in) {
    Clear();
    const std::size_t n = in.strikes.size();
    if (n < 2 || in.iv.size() != n || !Pos(in.forward, in.expiry) ||
        (!in.covariance.empty() && in.covariance.size() != n * n)) {
        return false;
    }
    std::vector<Knot> knots(n);
    for (std::size_t i = 0; i < n; ++i) {
        if (!Pos(in.strikes[i], in.iv[i])) {
            return false;
        }
        knots[i].k = std::log(in.strikes[i] / in.forward);
        knots[i].w = in.iv[i] * in.iv[i] * in.expiry;
        if (!Finite(knots[i].k) || !(knots[i].w > 0.0)) {
            return false;
        }
    }
    std::sort(knots.begin(), knots.end(), [](const Knot& a, const Knot& b) { return a.k < b.k; });
    for (std::size_t i = 1; i < n; ++i) {
        if (!(knots[i].k - knots[i - 1].k > 1e-12)) {
            return false;
        }
    }

    k_.resize(n);
    w_.resize(n);
    second_.assign(n, 0.0);
    for (std::size_t i = 0; i < n; ++i) {
        k_[i] = knots[i].k;
        w_[i] = knots[i].w;
    }

    // Natural cubic: second derivative is zero at the outer knots.
    // h_{i-1} M_{i-1} + 2(h_{i-1}+h_i) M_i + h_i M_{i+1} = 6 (slope_i - slope_{i-1}).
    // Thomas algorithm. second_ holds the right-hand side until the back substitution.
    if (n > 2) {
        std::vector<double> diag(n, 0.0);
        for (std::size_t i = 1; i + 1 < n; ++i) {
            const double h_prev = k_[i] - k_[i - 1];
            const double h_next = k_[i + 1] - k_[i];
            const double slope_prev = (w_[i] - w_[i - 1]) / h_prev;
            const double slope_next = (w_[i + 1] - w_[i]) / h_next;
            diag[i] = 2.0 * (h_prev + h_next);
            second_[i] = 6.0 * (slope_next - slope_prev);
        }
        for (std::size_t i = 2; i + 1 < n; ++i) {
            const double h_prev = k_[i] - k_[i - 1];
            const double scale = h_prev / diag[i - 1];
            diag[i] -= scale * h_prev;
            second_[i] -= scale * second_[i - 1];
        }
        for (std::size_t i = n - 2; i > 0; --i) {
            second_[i] = (second_[i] - (k_[i + 1] - k_[i]) * second_[i + 1]) / diag[i];
        }
    }
    expiry_ = in.expiry;
    ready_ = true;
    return true;
}

std::optional<CubicSplineSmile::Eval> CubicSplineSmile::At(double k) const {
    if (!ready_ || !std::isfinite(k) || k < k_.front() || k > k_.back()) {
        return std::nullopt;
    }
    const auto upper = std::lower_bound(k_.begin(), k_.end(), k);
    const std::size_t seg =
        upper == k_.begin() ? 0 : std::min(static_cast<std::size_t>(upper - k_.begin() - 1), k_.size() - 2);
    const double left = k_[seg];
    const double right = k_[seg + 1];
    const double h = right - left;
    const double a = right - k;
    const double b = k - left;
    Eval out;
    out.value = (second_[seg] * a * a * a + second_[seg + 1] * b * b * b) / (6.0 * h) +
                (w_[seg] / h - second_[seg] * h / 6.0) * a +
                (w_[seg + 1] / h - second_[seg + 1] * h / 6.0) * b;
    out.first = (-second_[seg] * a * a + second_[seg + 1] * b * b) / (2.0 * h) - w_[seg] / h +
                second_[seg] * h / 6.0 + w_[seg + 1] / h - second_[seg + 1] * h / 6.0;
    out.second = second_[seg] * a / h + second_[seg + 1] * b / h;
    return out;
}

std::optional<double> CubicSplineSmile::variance(double k) const { return Field(At(k), &Eval::value); }

std::optional<double> CubicSplineSmile::varianceDerivative(double k) const { return Field(At(k), &Eval::first); }

std::optional<double> CubicSplineSmile::varianceSecondDerivative(double k) const { return Field(At(k), &Eval::second); }

std::optional<double> CubicSplineSmile::iv(double k) const {
    const std::optional<Eval> at = At(k);
    if (!at || !(at->value > 0.0) || !(expiry_ > 0.0)) {
        return std::nullopt;
    }
    return std::sqrt(at->value / expiry_);
}

std::optional<double> CubicSplineSmile::ivDerivative(double k) const {
    const std::optional<Eval> at = At(k);
    if (!at || !(at->value > 0.0) || !(expiry_ > 0.0)) {
        return std::nullopt;
    }
    const double s = std::sqrt(at->value / expiry_);
    return at->first / (2.0 * expiry_ * s);
}

std::optional<Black76Greeks> GreeksOnSmile(OptionRight right, double forward, double strike, double expiry,
                                           double discount, const VolSmile& smile, double alpha, double beta) {
    if (!Pos(forward, strike, expiry, discount)) {
        return std::nullopt;
    }
    const double k = std::log(strike / forward);
    const std::optional<double> iv = smile.iv(k);
    const std::optional<double> iv_dk = smile.ivDerivative(k);
    const std::optional<double> iv_d2k = smile.ivSecondDerivative(k);
    if (!iv || !iv_dk || !iv_d2k || !Pos(*iv)) {
        return std::nullopt;
    }
    Black76Greeks greeks = PriceGreeks(
        right, {.forward = forward, .strike = strike, .vol = *iv, .expiry = expiry, .discount = discount});
    if (!ApplySmileDynamics(greeks, forward, *iv_dk, *iv_d2k, alpha, beta)) {
        return std::nullopt;
    }
    return greeks;
}

std::optional<double> CubicSplineSmile::ivSecondDerivative(double k) const {
    const std::optional<Eval> at = At(k);
    if (!at || !(at->value > 0.0) || !(expiry_ > 0.0)) {
        return std::nullopt;
    }
    const double s = std::sqrt(at->value / expiry_);
    const double s3 = s * s * s;
    return at->second / (2.0 * expiry_ * s) - (at->first * at->first) / (4.0 * expiry_ * expiry_ * s3);
}

}  // namespace te
