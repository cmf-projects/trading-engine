#include "strategy/gamma_scalping/black76.hpp"

#include "strategy/gamma_scalping/numeric.hpp"

#include <algorithm>
#include <cmath>

namespace te {
namespace {

constexpr double kPi = 3.14159265358979323846;
constexpr double kMaxStdDev = 24;  // QuantLib: 300% * sqrt(60y)
constexpr double kPriceTol = 1e-12;
constexpr int kMaxNewton = 100;

[[nodiscard]] double Omega(OptionRight right) noexcept {
    return static_cast<double>(static_cast<int>(right));
}

[[nodiscard]] double NormPdf(double x) noexcept {
    return std::exp(-0.5 * x * x) / std::sqrt(2 * kPi);
}

[[nodiscard]] double NormCdf(double x) noexcept {
    return 0.5 * std::erfc(-x / std::sqrt(2.0));
}

struct Terms {
    double d1 = 0;
    double d2 = 0;
    double pdf = 0;
    double sqrt_t = 0;
    bool live = false;
};

[[nodiscard]] Terms MakeTerms(const Black76& spec) noexcept {
    Terms t;
    if (!(spec.forward > 0) || !(spec.strike > 0) || !(spec.vol > 0) || !(spec.expiry > 0) ||
        !(spec.discount > 0)) {
        return t;
    }
    t.sqrt_t = std::sqrt(spec.expiry);
    const double s = spec.vol * t.sqrt_t;
    const double log_m = std::log(spec.forward / spec.strike);
    t.d1 = log_m / s + 0.5 * s;
    t.d2 = t.d1 - s;
    t.pdf = NormPdf(t.d1);
    t.live = true;
    return t;
}

DeltaGamma ForwardDerivatives(OptionRight right, const Black76& spec, const Terms& t, double nd1) {
    const double delta = spec.discount * (right == OptionRight::Call ? nd1 : nd1 - 1);
    return {delta, spec.discount * t.pdf / (spec.forward * spec.vol * t.sqrt_t)};
}

[[nodiscard]] double Undiscounted(OptionRight right, double forward, double strike,
                                  double std_dev) noexcept {
    const double w = Omega(right);
    if (!(std_dev > 0)) {
        return std::max(w * (forward - strike), 0.0);
    }
    const double d1 = std::log(forward / strike) / std_dev + 0.5 * std_dev;
    const double d2 = d1 - std_dev;
    if (right == OptionRight::Call) {
        return forward * NormCdf(d1) - strike * NormCdf(d2);
    }
    return strike * NormCdf(-d2) - forward * NormCdf(-d1);
}

// QuantLib blackFormulaImpliedStdDevApproximation. Returns σ√T.
[[nodiscard]] double SeedStdDev(OptionRight right, double strike, double forward, double price,
                                double discount) noexcept {
    if (strike == forward) {
        return price / discount * std::sqrt(2 * kPi) / forward;
    }
    const double moneyness = Omega(right) * (forward - strike);
    double temp = price / discount - 0.5 * moneyness;
    double under = temp * temp - moneyness * moneyness / kPi;
    if (under < 0) {
        under = 0;
    }
    temp += std::sqrt(under);
    temp *= std::sqrt(2 * kPi);
    return temp / (forward + strike);
}

}  // namespace

DeltaGamma PriceDeltaGamma(OptionRight right, const Black76& spec) {
    const Terms t = MakeTerms(spec);
    if (t.live) return ForwardDerivatives(right, spec, t, NormCdf(t.d1));
    const auto at_boundary = PriceGreeks(right, spec);
    return {at_boundary.delta, at_boundary.gamma};
}

Black76Greeks PriceGreeks(OptionRight right, const Black76& spec) {
    Black76Greeks g;
    if (!(spec.forward > 0) || !(spec.strike > 0) || !(spec.discount > 0)) {
        return g;
    }
    const double w = Omega(right);
    if (!(spec.expiry > 0) || !(spec.vol > 0)) {
        const double intrinsic = std::max(w * (spec.forward - spec.strike), 0.0);
        g.price = spec.discount * intrinsic;
        g.delta = (intrinsic > 0) ? spec.discount * w : 0;
        return g;
    }

    const Terms t = MakeTerms(spec);
    const double nd1 = NormCdf(t.d1);
    const double nd2 = NormCdf(t.d2);
    const double df = spec.discount;
    if (right == OptionRight::Call) {
        g.price = df * (spec.forward * nd1 - spec.strike * nd2);
    } else {
        g.price = df * (spec.strike * NormCdf(-t.d2) - spec.forward * NormCdf(-t.d1));
    }
    const auto derivatives = ForwardDerivatives(right, spec, t, nd1);
    g.delta = derivatives.delta;
    g.gamma = derivatives.gamma;
    g.vega = df * spec.forward * t.pdf * t.sqrt_t;
    const double rate = -std::log(df) / spec.expiry;
    // ∂V/∂t with t calendar time: discount unwinds as +rV, the diffusion term decays.
    g.theta = -df * spec.forward * t.pdf * spec.vol / (2 * t.sqrt_t) + rate * g.price;
    g.vanna = -df * t.pdf * t.d2 / spec.vol;
    g.volga = g.vega * t.d1 * t.d2 / spec.vol;
    return g;
}

bool ApplyStickyMoneyness(Black76Greeks& g, double forward, double iv_dk, double iv_d2k) {
    return ApplySmileDynamics(g, forward, iv_dk, iv_d2k, 1, 0);
}

bool ApplySmileDynamics(Black76Greeks& g, double forward, double iv_dk, double iv_d2k, double alpha, double beta) {
    if (!Pos(forward) || !Finite(iv_dk, iv_d2k, g.delta, g.gamma, g.vega, g.vanna, g.volga)) {
        return false;
    }
    const double div_df = (beta - alpha * iv_dk) / forward;
    const double d2iv_df2 = (alpha * alpha * iv_d2k + alpha * iv_dk - beta) / (forward * forward);
    const double delta_effective = g.delta + g.vega * div_df;
    const double gamma_effective =
        g.gamma + 2.0 * g.vanna * div_df + g.volga * div_df * div_df + g.vega * d2iv_df2;
    if (!Finite(div_df, d2iv_df2, delta_effective, gamma_effective)) {
        return false;
    }
    g.div_df = div_df;
    g.d2iv_df2 = d2iv_df2;
    g.delta_effective = delta_effective;
    g.gamma_effective = gamma_effective;
    return true;
}

std::optional<double> ImpliedVol(OptionRight right, double forward, double strike, double expiry,
                                 double price, double discount) {
    if (!(forward > 0) || !(strike > 0) || !(expiry > 0) || !(discount > 0) || !(price >= 0)) {
        return std::nullopt;
    }

    const double other = price - Omega(right) * (forward - strike) * discount;
    if (other < -1e-10) {
        return std::nullopt;
    }
    OptionRight side = right;
    double premium = price;
    if (side == OptionRight::Put && strike > forward) {
        side = OptionRight::Call;
        premium = std::max(0.0, other);
    } else if (side == OptionRight::Call && strike < forward) {
        side = OptionRight::Put;
        premium = std::max(0.0, other);
    }

    const double target = premium / discount;
    auto residual = [&](double std_dev) {
        return Undiscounted(side, forward, strike, std_dev) - target;
    };
    auto slope = [&](double std_dev) {
        if (!(std_dev > 0)) {
            return 0.0;
        }
        const double d1 = std::log(forward / strike) / std_dev + 0.5 * std_dev;
        return forward * NormPdf(d1);
    };

    const double at_zero = residual(0);
    const double at_cap = residual(kMaxStdDev);
    if (at_zero > kPriceTol || at_cap < -kPriceTol) {
        return std::nullopt;
    }

    double guess = SeedStdDev(side, strike, forward, premium, discount);
    if (!(guess > 0)) {
        guess = 1e-4;
    }
    guess = std::clamp(guess, 1e-8, kMaxStdDev);

    double lo = 0;
    double hi = kMaxStdDev;
    double x = guess;
    for (int i = 0; i < kMaxNewton; ++i) {
        const double y = residual(x);
        if (std::abs(y) <= kPriceTol) {
            return x / std::sqrt(expiry);
        }
        if (y < 0) {
            lo = x;
        } else {
            hi = x;
        }
        const double dy = slope(x);
        double next = x;
        if (dy > 1e-14) {
            next = x - y / dy;
        }
        if (!(next > lo && next < hi)) {
            next = 0.5 * (lo + hi);
        }
        if (std::abs(next - x) <= 1e-14 * std::max(1.0, x)) {
            return next / std::sqrt(expiry);
        }
        x = next;
    }
    if (std::abs(residual(x)) <= 1e-8) {
        return x / std::sqrt(expiry);
    }
    return std::nullopt;
}

}  // namespace te
