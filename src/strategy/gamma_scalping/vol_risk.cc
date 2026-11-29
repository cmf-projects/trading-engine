#include "strategy/gamma_scalping/vol_risk.hpp"

#include <Eigen/Dense>

#include <algorithm>
#include <cmath>
#include <limits>
#include <numeric>

namespace te {
namespace {

constexpr double kShocks[] = {-0.10, -0.05, -0.03, -0.02, -0.01, 0.0, 0.01, 0.02, 0.03, 0.05, 0.10};
constexpr double kCrush[] = {0.05, 0.10, 0.20, 0.30, 0.50};
constexpr double kPrices[] = {-0.10, -0.05, -0.03, -0.01, 0.0, 0.01, 0.03, 0.05, 0.10};
constexpr double kSkew[] = {-0.03, -0.01, 0.0, 0.01, 0.03};
constexpr double kCurv[] = {-0.03, -0.01, 0.0, 0.01, 0.03};
constexpr double kLevels[] = {-0.05, -0.03, -0.01, 0.0, 0.01, 0.03, 0.05};

[[nodiscard]] bool Finite(double value) noexcept { return std::isfinite(value); }

[[nodiscard]] double Discount(double rate, double expiry) noexcept {
    if (!Finite(rate) || !Finite(expiry)) {
        return 0;
    }
    return std::exp(-rate * expiry);
}

[[nodiscard]] double SmileIv(const SmileSlice& smile, double k) noexcept {
    return smile.level + smile.slope * k + smile.curve * k * k;
}

[[nodiscard]] bool Inside(const SmileSlice& smile, double k) noexcept {
    if (!smile.has_domain) {
        return true;
    }
    return k >= smile.k_min && k <= smile.k_max;
}

struct Mark {
    double price = 0;
    double delta = 0;
    double gamma = 0;
    double vega = 0;
    bool ok = false;
};

[[nodiscard]] Mark MarkOption(int option_type, double forward, double strike, double expiry, double iv, double rate) {
    Mark mark;
    if (!(iv > 0.0) || !(forward > 0.0) || !(strike > 0.0) || !(expiry > 0.0)) {
        return mark;
    }
    Black76 spec;
    spec.forward = forward;
    spec.strike = strike;
    spec.vol = iv;
    spec.expiry = expiry;
    spec.discount = Discount(rate, expiry);
    if (!(spec.discount > 0.0)) {
        return mark;
    }
    const Black76Greeks greeks = PriceGreeks(option_type > 0 ? OptionRight::Call : OptionRight::Put, spec);
    if (!Finite(greeks.price)) {
        return mark;
    }
    mark.price = greeks.price;
    mark.delta = greeks.delta;
    mark.gamma = greeks.gamma;
    mark.vega = greeks.vega;
    mark.ok = true;
    return mark;
}

[[nodiscard]] double SolveAnalyticDrop(double pnl, double vega, double volga, BreakEvenIvStatus& status) {
    status = BreakEvenIvStatus::Invalid;
    if (!Finite(pnl) || !Finite(vega) || !Finite(volga)) {
        return 0;
    }
    if (!(pnl > 0.0)) {
        status = BreakEvenIvStatus::NonPositivePnl;
        return 0;
    }
    const double quad = 0.5 * volga;
    if (std::abs(quad) <= 1e-12) {
        if (!(vega > 0.0)) {
            status = BreakEvenIvStatus::NoRoot;
            return 0;
        }
        status = BreakEvenIvStatus::Found;
        return pnl / vega;
    }
    const double disc = vega * vega - 2.0 * volga * pnl;
    if (!Finite(disc) || disc < 0.0) {
        status = BreakEvenIvStatus::NoRoot;
        return 0;
    }
    const double root = std::sqrt(disc);
    const double left = (vega - root) / volga;
    const double right = (vega + root) / volga;
    double best = 0;
    bool found = false;
    for (const double candidate : {left, right}) {
        if (candidate > 1e-12 && (!found || candidate < best)) {
            best = candidate;
            found = true;
        }
    }
    status = found ? BreakEvenIvStatus::Found : BreakEvenIvStatus::NoRoot;
    return found ? best : 0.0;
}

}  // namespace

std::span<const double> DefaultLevelShocks() { return kShocks; }

std::span<const double> DefaultRelativeCrushes() { return kCrush; }

std::span<const double> DefaultPriceShocks() { return kPrices; }

std::span<const double> DefaultSkewShocks() { return kSkew; }

std::span<const double> DefaultCurvatureShocks() { return kCurv; }

std::span<const double> DefaultFactorLevels() { return kLevels; }

VolBook AggregateVol(std::span<const VolLeg> legs) {
    VolBook book;
    for (const VolLeg& leg : legs) {
        if (!Finite(leg.quantity) || !Finite(leg.multiplier) || !(leg.multiplier > 0.0) || !Finite(leg.vega) ||
            !Finite(leg.vanna) || !Finite(leg.volga)) {
            return {};
        }
        const double scale = leg.quantity * leg.multiplier;
        book.vega += scale * leg.vega;
        book.vanna += scale * leg.vanna;
        book.volga += scale * leg.volga;
    }
    if (!Finite(book.vega) || !Finite(book.vanna) || !Finite(book.volga)) {
        return {};
    }
    book.vega_pnl_per_vol_point = book.vega * 0.01;
    book.vanna_pnl_per_vol_point_per_price = book.vanna * 0.01;
    book.volga_pnl_for_one_vol_point = 0.5 * book.volga * 0.01 * 0.01;
    book.ok = true;
    return book;
}

TaylorParts TaylorMove(double delta, double gamma, double theta, double vega, double vanna, double volga,
                       double d_forward, double d_iv, double dt_years, double futures_position,
                       double futures_multiplier) {
    TaylorParts parts;
    if (!Finite(delta) || !Finite(gamma) || !Finite(theta) || !Finite(vega) || !Finite(vanna) || !Finite(volga) ||
        !Finite(d_forward) || !Finite(d_iv) || !Finite(dt_years) || !Finite(futures_position) ||
        !Finite(futures_multiplier)) {
        return parts;
    }
    parts.delta_pnl = delta * d_forward;
    parts.gamma_pnl = 0.5 * gamma * d_forward * d_forward;
    parts.theta_pnl = theta * dt_years;
    parts.vega_pnl = vega * d_iv;
    parts.vanna_pnl = vanna * d_forward * d_iv;
    parts.volga_pnl = 0.5 * volga * d_iv * d_iv;
    parts.futures_pnl = futures_position * futures_multiplier * d_forward;
    parts.approximate = parts.delta_pnl + parts.gamma_pnl + parts.theta_pnl + parts.vega_pnl + parts.vanna_pnl +
                        parts.volga_pnl + parts.futures_pnl;
    return parts;
}

double CrushedIv(double base_iv, double drop, IvShockKind kind) {
    if (!Finite(base_iv) || !Finite(drop)) {
        return std::numeric_limits<double>::quiet_NaN();
    }
    if (kind == IvShockKind::RelativeCrush) {
        return base_iv * (1.0 - drop);
    }
    return base_iv - drop;
}

double MoneynessZ(double strike, double forward, double k_scale) {
    if (!(strike > 0.0) || !(forward > 0.0) || !(k_scale > 0.0)) {
        return std::numeric_limits<double>::quiet_NaN();
    }
    return std::log(strike / forward) / k_scale;
}

double FactorDIv(double z, const FactorShock& shock) {
    if (!Finite(z) || !Finite(shock.level) || !Finite(shock.skew) || !Finite(shock.curvature)) {
        return std::numeric_limits<double>::quiet_NaN();
    }
    return shock.level + shock.skew * z + shock.curvature * z * z;
}

FactorExposure FactorExposures(std::span<const VolLeg> legs, double forward, double k_scale) {
    FactorExposure exposure;
    if (!(forward > 0.0) || !(k_scale > 0.0)) {
        return exposure;
    }
    for (const VolLeg& leg : legs) {
        const double z = MoneynessZ(leg.strike, forward, k_scale);
        if (!Finite(z) || !Finite(leg.quantity) || !Finite(leg.multiplier) || !Finite(leg.vega) || !Finite(leg.vanna)) {
            return {};
        }
        const double scale = leg.quantity * leg.multiplier;
        const double money_vega = scale * leg.vega;
        const double money_vanna = scale * leg.vanna;
        exposure.level_vega += money_vega;
        exposure.skew_vega += money_vega * z;
        exposure.curvature_vega += money_vega * z * z;
        exposure.level_vanna += money_vanna;
        exposure.skew_vanna += money_vanna * z;
        exposure.curvature_vanna += money_vanna * z * z;
    }
    exposure.ok = Finite(exposure.level_vega) && Finite(exposure.skew_vega) && Finite(exposure.curvature_vega);
    return exposure;
}

double FactorVegaPnl(const FactorExposure& exposure, const FactorShock& shock) {
    if (!exposure.ok) {
        return std::numeric_limits<double>::quiet_NaN();
    }
    return exposure.level_vega * shock.level + exposure.skew_vega * shock.skew + exposure.curvature_vega * shock.curvature;
}

FactorVolga FactorVolgaMatrix(std::span<const VolLeg> legs, double forward, double k_scale) {
    FactorVolga matrix;
    if (!(forward > 0.0) || !(k_scale > 0.0)) {
        return matrix;
    }
    for (const VolLeg& leg : legs) {
        const double z = MoneynessZ(leg.strike, forward, k_scale);
        if (!Finite(z) || !Finite(leg.quantity) || !Finite(leg.multiplier) || !Finite(leg.volga)) {
            return {};
        }
        const double b0 = 1.0;
        const double b1 = z;
        const double b2 = z * z;
        const double basis[] = {b0, b1, b2};
        const double weight = leg.quantity * leg.multiplier * leg.volga;
        for (int row = 0; row < 3; ++row) {
            for (int col = 0; col < 3; ++col) {
                matrix.m[row * 3 + col] += weight * basis[row] * basis[col];
            }
        }
    }
    matrix.ok = true;
    for (const double value : matrix.m) {
        if (!Finite(value)) {
            return {};
        }
    }
    return matrix;
}

double FactorVolgaQuadratic(const FactorVolga& matrix, const FactorShock& shock) {
    if (!matrix.ok) {
        return std::numeric_limits<double>::quiet_NaN();
    }
    const double u[] = {shock.level, shock.skew, shock.curvature};
    double acc = 0;
    for (int row = 0; row < 3; ++row) {
        double dot = 0;
        for (int col = 0; col < 3; ++col) {
            dot += matrix.m[row * 3 + col] * u[col];
        }
        acc += u[row] * dot;
    }
    return 0.5 * acc;
}

BreakEvenIv BreakEvenIvDrop(double conservative_pnl, double vega, double volga) {
    BreakEvenIv out;
    out.linear = SolveAnalyticDrop(conservative_pnl, vega, 0.0, out.linear_status);
    out.quadratic = SolveAnalyticDrop(conservative_pnl, vega, volga, out.quadratic_status);
    if (out.quadratic_status != BreakEvenIvStatus::Found && out.linear_status != BreakEvenIvStatus::Found) {
        out.exact_status = out.quadratic_status;
        return out;
    }
    const auto pnl_at = [conservative_pnl, vega, volga](double drop) {
        return conservative_pnl - vega * drop + 0.5 * volga * drop * drop;
    };
    const double hi = 1.0;
    if (!(pnl_at(0.0) > 0.0)) {
        out.exact_status = BreakEvenIvStatus::NonPositivePnl;
        return out;
    }
    if (pnl_at(hi) > 0.0) {
        out.exact_status = BreakEvenIvStatus::BeyondRange;
        return out;
    }
    double lo = 0.0;
    double right = hi;
    for (int i = 0; i < 60; ++i) {
        const double mid = 0.5 * (lo + right);
        if (pnl_at(mid) > 0.0) {
            lo = mid;
        } else {
            right = mid;
        }
    }
    out.exact = right;
    out.exact_status = BreakEvenIvStatus::Found;
    return out;
}

CovarianceRisk IvEstimationRisk(std::span<const double> vega, std::span<const double> covariance, int n,
                                double symmetry_tolerance, double negative_tolerance) {
    CovarianceRisk risk;
    if (n <= 0 || static_cast<int>(vega.size()) != n || static_cast<int>(covariance.size()) != n * n ||
        !(symmetry_tolerance >= 0.0) || !(negative_tolerance >= 0.0)) {
        risk.status = CovarianceStatus::Missing;
        return risk;
    }
    for (const double value : vega) {
        if (!Finite(value)) {
            risk.status = CovarianceStatus::Numerical;
            return risk;
        }
    }
    for (int row = 0; row < n; ++row) {
        for (int col = row + 1; col < n; ++col) {
            const double left = covariance[static_cast<std::size_t>(row * n + col)];
            const double right = covariance[static_cast<std::size_t>(col * n + row)];
            if (!Finite(left) || !Finite(right)) {
                risk.status = CovarianceStatus::Numerical;
                return risk;
            }
            const double scale = std::max(1.0, std::max(std::abs(left), std::abs(right)));
            if (std::abs(left - right) > symmetry_tolerance * scale) {
                risk.status = CovarianceStatus::Asymmetric;
                return risk;
            }
        }
    }
    double quad = 0;
    for (int row = 0; row < n; ++row) {
        double dot = 0;
        for (int col = 0; col < n; ++col) {
            dot += covariance[static_cast<std::size_t>(row * n + col)] * vega[static_cast<std::size_t>(col)];
        }
        quad += vega[static_cast<std::size_t>(row)] * dot;
    }
    if (!Finite(quad)) {
        risk.status = CovarianceStatus::Numerical;
        return risk;
    }
    if (quad < -negative_tolerance) {
        risk.status = CovarianceStatus::Negative;
        return risk;
    }
    if (quad < 0.0) {
        quad = 0.0;
    }
    risk.variance = quad;
    risk.standard_deviation = std::sqrt(quad);
    risk.status = CovarianceStatus::Ok;
    return risk;
}

RiskRatio VolatilityRisk(double conservative_pnl, double exact_volatility_pnl) {
    RiskRatio ratio;
    if (!Finite(conservative_pnl) || !Finite(exact_volatility_pnl)) {
        return ratio;
    }
    ratio.stress_loss = std::max(0.0, -exact_volatility_pnl);
    ratio.adjusted_pnl = conservative_pnl + exact_volatility_pnl;
    if (conservative_pnl > 0.0 && ratio.stress_loss > 0.0) {
        ratio.ratio = ratio.stress_loss / conservative_pnl;
        ratio.coverage = conservative_pnl / ratio.stress_loss;
    }
    return ratio;
}

ScenarioResult RepriceShock(std::span<const VolLeg> legs, double forward, const ShockSpec& shock) {
    ScenarioResult result;
    result.scenario_id = shock.scenario_id;
    result.price_shock = shock.price_fraction;
    result.level_shock = shock.factor.level;
    result.skew_shock = shock.factor.skew;
    result.curvature_shock = shock.factor.curvature;
    result.relative_iv_shock = shock.kind == IvShockKind::RelativeCrush ? shock.crush : 0.0;
    result.dynamics = shock.dynamics;
    result.time_shock = shock.time_shift;
    if (!(forward > 0.0) || !(shock.k_scale > 0.0) || !(shock.futures_multiplier > 0.0)) {
        result.status = ScenarioStatus::InvalidInput;
        return result;
    }
    const double scenario_forward = forward * (1.0 + shock.price_fraction);
    const double d_forward = scenario_forward - forward;
    if (!(scenario_forward > 0.0)) {
        result.status = ScenarioStatus::InvalidInput;
        return result;
    }
    result.scenario_forward = scenario_forward;
    TaylorParts sum;
    double exact_option = 0;
    double baseline_option = 0;
    double shocked_option = 0;
    double scenario_delta = 0;
    double scenario_gamma = 0;
    double scenario_vega = 0;
    bool butterfly_inputs = true;
    std::vector<double> call_strike;
    std::vector<double> call_price;
    for (const VolLeg& leg : legs) {
        if (!(leg.quantity > 0.0)) {
            continue;
        }
        if (!leg.kalman_node) {
            result.interpolated_leg = true;
        }
        const double expiry = leg.expiry + shock.time_shift;
        if (!(expiry > 0.0) || !(leg.strike > 0.0) || !(leg.iv > 0.0) || !(leg.multiplier > 0.0)) {
            result.status = ScenarioStatus::InvalidInput;
            return result;
        }
        const double k0 = std::log(leg.strike / forward);
        const double k1 = std::log(leg.strike / scenario_forward);
        if (shock.dynamics == SmileDynamics::StickyMoneyness && shock.smile.has_domain && !Inside(shock.smile, k1)) {
            result.status = ScenarioStatus::OutsideDomain;
            return result;
        }
        double slid = leg.iv;
        if (shock.dynamics == SmileDynamics::StickyMoneyness) {
            if (!shock.smile.linear) {
                result.status = ScenarioStatus::OutsideDomain;
                return result;
            }
            slid = SmileIv(shock.smile, k1);
        }
        const double z = shock.dynamics == SmileDynamics::StickyMoneyness ? k1 / shock.k_scale : k0 / shock.k_scale;
        double scenario_iv = slid;
        if (shock.kind == IvShockKind::Factor) {
            scenario_iv = slid + FactorDIv(z, shock.factor);
        } else {
            scenario_iv = CrushedIv(slid, shock.crush, shock.kind);
        }
        if (!Finite(scenario_iv)) {
            result.status = ScenarioStatus::RepriceError;
            return result;
        }
        if (!(scenario_iv > 0.0)) {
            result.status = ScenarioStatus::NonPositiveIv;
            return result;
        }
        const Mark base = MarkOption(leg.option_type, forward, leg.strike, leg.expiry, leg.iv, shock.rate);
        const Mark scenario = MarkOption(leg.option_type, scenario_forward, leg.strike, expiry, scenario_iv, shock.rate);
        const Mark unshocked = MarkOption(leg.option_type, scenario_forward, leg.strike, expiry, slid, shock.rate);
        if (!base.ok || !scenario.ok || !unshocked.ok) {
            result.status = ScenarioStatus::RepriceError;
            return result;
        }
        const double scale = leg.quantity * leg.multiplier;
        const double d_iv = scenario_iv - leg.iv;
        const TaylorParts part = TaylorMove(scale * leg.delta, scale * leg.gamma, scale * leg.theta, scale * leg.vega,
                                            scale * leg.vanna, scale * leg.volga, d_forward, d_iv, shock.time_shift, 0,
                                            shock.futures_multiplier);
        sum.delta_pnl += part.delta_pnl;
        sum.gamma_pnl += part.gamma_pnl;
        sum.theta_pnl += part.theta_pnl;
        sum.vega_pnl += part.vega_pnl;
        sum.vanna_pnl += part.vanna_pnl;
        sum.volga_pnl += part.volga_pnl;
        exact_option += scale * (scenario.price - base.price);
        baseline_option += scale * unshocked.price;
        shocked_option += scale * scenario.price;
        scenario_delta += scale * scenario.delta;
        scenario_gamma += scale * scenario.gamma;
        scenario_vega += scale * scenario.vega;
        if (leg.option_type > 0) {
            call_strike.push_back(leg.strike);
            call_price.push_back(scenario.price);
        } else {
            butterfly_inputs = false;
        }
    }
    if (butterfly_inputs && call_strike.size() >= 3) {
        std::vector<int> order(call_strike.size());
        std::iota(order.begin(), order.end(), 0);
        std::sort(order.begin(), order.end(), [&](int left, int right) { return call_strike[static_cast<std::size_t>(left)] < call_strike[static_cast<std::size_t>(right)]; });
        for (std::size_t i = 1; i + 1 < order.size(); ++i) {
            const double k0 = call_strike[static_cast<std::size_t>(order[i - 1])];
            const double k1 = call_strike[static_cast<std::size_t>(order[i])];
            const double k2 = call_strike[static_cast<std::size_t>(order[i + 1])];
            const double p0 = call_price[static_cast<std::size_t>(order[i - 1])];
            const double p1 = call_price[static_cast<std::size_t>(order[i])];
            const double p2 = call_price[static_cast<std::size_t>(order[i + 1])];
            const double w = (k1 - k0) / (k2 - k0);
            if (p1 > (1.0 - w) * p0 + w * p2 + 1e-8) {
                result.has_butterfly_arbitrage = true;
            }
        }
    }
    result.delta_pnl = sum.delta_pnl;
    result.gamma_pnl = sum.gamma_pnl;
    result.theta_pnl = sum.theta_pnl;
    result.vega_pnl = sum.vega_pnl;
    result.vanna_pnl = sum.vanna_pnl;
    result.volga_pnl = sum.volga_pnl;
    result.futures_pnl = shock.futures_position * shock.futures_multiplier * d_forward;
    result.approximate_stress_pnl = sum.delta_pnl + sum.gamma_pnl + sum.theta_pnl + sum.vega_pnl + sum.vanna_pnl +
                                    sum.volga_pnl + result.futures_pnl;
    result.exact_stress_pnl = exact_option + result.futures_pnl;
    result.incremental_volatility_pnl = shocked_option - baseline_option;
    result.approximation_error = result.approximate_stress_pnl - result.exact_stress_pnl;
    if (std::abs(result.exact_stress_pnl) > shock.error_floor) {
        result.relative_approximation_error = result.approximation_error / result.exact_stress_pnl;
    }
    result.scenario_portfolio_delta = scenario_delta;
    result.scenario_portfolio_gamma = scenario_gamma;
    result.scenario_portfolio_vega = scenario_vega;
    result.scenario_net_delta_in_futures = scenario_delta / shock.futures_multiplier + shock.futures_position;
    result.required_hedge_quantity = -result.scenario_net_delta_in_futures;
    result.is_valid = !result.has_butterfly_arbitrage;
    result.status = result.has_butterfly_arbitrage ? ScenarioStatus::Butterfly : ScenarioStatus::Valid;
    return result;
}

std::vector<double> CacheInstrumentStress(std::span<const VolLeg> legs, double forward, const ShockSpec& shock) {
    std::vector<double> cached(legs.size(), std::numeric_limits<double>::quiet_NaN());
    for (std::size_t i = 0; i < legs.size(); ++i) {
        VolLeg one = legs[i];
        one.quantity = 1;
        const ScenarioResult priced = RepriceShock(std::span<const VolLeg>(&one, 1), forward, shock);
        if (!priced.is_valid && priced.status != ScenarioStatus::Butterfly) {
            return {};
        }
        cached[i] = priced.exact_stress_pnl;
    }
    return cached;
}

double PortfolioFromCache(std::span<const VolLeg> legs, std::span<const double> per_contract, double futures_position,
                          double futures_multiplier, double d_forward) {
    if (legs.size() != per_contract.size() || !Finite(d_forward) || !Finite(futures_multiplier)) {
        return std::numeric_limits<double>::quiet_NaN();
    }
    double sum = futures_position * futures_multiplier * d_forward;
    for (std::size_t i = 0; i < legs.size(); ++i) {
        if (!Finite(per_contract[i]) || !Finite(legs[i].quantity)) {
            return std::numeric_limits<double>::quiet_NaN();
        }
        sum += legs[i].quantity * per_contract[i];
    }
    return sum;
}

LocalFactors FitSmileFactors(std::span<const double> log_moneyness, std::span<const double> iv,
                            std::span<const double> weight, double k_scale, double max_weight) {
    LocalFactors factors;
    const int n = static_cast<int>(log_moneyness.size());
    if (n < 3 || iv.size() != log_moneyness.size() || !(k_scale > 0.0) || !(max_weight > 0.0)) {
        return factors;
    }
    if (!weight.empty() && weight.size() != log_moneyness.size()) {
        return factors;
    }
    Eigen::MatrixXd design(n, 3);
    Eigen::VectorXd observed(n);
    for (int row = 0; row < n; ++row) {
        const double k = log_moneyness[static_cast<std::size_t>(row)];
        const double value = iv[static_cast<std::size_t>(row)];
        if (!Finite(k) || !Finite(value)) {
            return factors;
        }
        double scale = 1;
        if (!weight.empty()) {
            const double raw = weight[static_cast<std::size_t>(row)];
            if (!Finite(raw) || raw < 0.0) {
                return factors;
            }
            scale = std::sqrt(std::min(raw, max_weight));
        }
        const double z = k / k_scale;
        design(row, 0) = scale;
        design(row, 1) = scale * z;
        design(row, 2) = scale * z * z;
        observed[row] = scale * value;
    }
    Eigen::ColPivHouseholderQR<Eigen::MatrixXd> decomposition(design);
    decomposition.setThreshold(1e-10);
    if (decomposition.rank() < 3) {
        return factors;
    }
    const Eigen::VectorXd beta = decomposition.solve(observed);
    if (!Finite(beta[0]) || !Finite(beta[1]) || !Finite(beta[2])) {
        return factors;
    }
    factors.level = beta[0];
    factors.skew = beta[1];
    factors.curvature = beta[2];
    factors.ok = true;
    return factors;
}

double FactorPnlVariance(const FactorExposure& exposure, const double covariance[9]) {
    if (!exposure.ok || covariance == nullptr) {
        return std::numeric_limits<double>::quiet_NaN();
    }
    const double e[] = {exposure.level_vega, exposure.skew_vega, exposure.curvature_vega};
    double acc = 0;
    for (int row = 0; row < 3; ++row) {
        double dot = 0;
        for (int col = 0; col < 3; ++col) {
            const double value = covariance[row * 3 + col];
            if (!Finite(value)) {
                return std::numeric_limits<double>::quiet_NaN();
            }
            dot += value * e[col];
        }
        acc += e[row] * dot;
    }
    return acc;
}

bool FactorTape::Append(double time, const LocalFactors& factors) {
    if (!Finite(time) || !factors.ok) {
        return false;
    }
    if (!times_.empty() && time < times_.back()) {
        return false;
    }
    times_.push_back(time);
    factors_.push_back(factors);
    return true;
}

FactorChangeStats FactorTape::Changes() const {
    FactorChangeStats stats;
    if (factors_.size() < 3) {
        stats.status = HistoryStatus::Insufficient;
        return stats;
    }
    const int n = static_cast<int>(factors_.size()) - 1;
    double sum_l = 0;
    double sum_s = 0;
    double sum_c = 0;
    std::vector<double> dl(static_cast<std::size_t>(n));
    std::vector<double> ds(static_cast<std::size_t>(n));
    std::vector<double> dc(static_cast<std::size_t>(n));
    for (int i = 0; i < n; ++i) {
        dl[static_cast<std::size_t>(i)] = factors_[static_cast<std::size_t>(i + 1)].level - factors_[static_cast<std::size_t>(i)].level;
        ds[static_cast<std::size_t>(i)] = factors_[static_cast<std::size_t>(i + 1)].skew - factors_[static_cast<std::size_t>(i)].skew;
        dc[static_cast<std::size_t>(i)] = factors_[static_cast<std::size_t>(i + 1)].curvature - factors_[static_cast<std::size_t>(i)].curvature;
        sum_l += dl[static_cast<std::size_t>(i)];
        sum_s += ds[static_cast<std::size_t>(i)];
        sum_c += dc[static_cast<std::size_t>(i)];
    }
    stats.count = n;
    stats.mean_level = sum_l / n;
    stats.mean_skew = sum_s / n;
    stats.mean_curvature = sum_c / n;
    if (n < 2) {
        stats.status = HistoryStatus::Insufficient;
        return stats;
    }
    const double denom = static_cast<double>(n - 1);
    for (int i = 0; i < n; ++i) {
        const double l = dl[static_cast<std::size_t>(i)] - stats.mean_level;
        const double s = ds[static_cast<std::size_t>(i)] - stats.mean_skew;
        const double c = dc[static_cast<std::size_t>(i)] - stats.mean_curvature;
        const double d[] = {l, s, c};
        for (int row = 0; row < 3; ++row) {
            for (int col = 0; col < 3; ++col) {
                stats.covariance[row * 3 + col] += d[row] * d[col] / denom;
            }
        }
    }
    stats.status = HistoryStatus::Ok;
    return stats;
}

HistoricalVolSummary HistoricalSmilePnl(std::span<const VolLeg> legs, double forward,
                                       std::span<const LocalFactors> changes, double k_scale) {
    HistoricalVolSummary summary;
    if (changes.size() < 2 || !(forward > 0.0) || !(k_scale > 0.0)) {
        summary.status = HistoryStatus::Insufficient;
        return summary;
    }
    std::vector<double> pnl;
    pnl.reserve(changes.size());
    for (const LocalFactors& change : changes) {
        if (!change.ok) {
            summary.status = HistoryStatus::Invalid;
            return summary;
        }
        ShockSpec shock;
        shock.k_scale = k_scale;
        shock.factor.level = change.level;
        shock.factor.skew = change.skew;
        shock.factor.curvature = change.curvature;
        shock.dynamics = SmileDynamics::StickyStrike;
        const ScenarioResult priced = RepriceShock(legs, forward, shock);
        if (!priced.is_valid) {
            summary.status = HistoryStatus::Invalid;
            return summary;
        }
        pnl.push_back(priced.exact_stress_pnl);
    }
    std::sort(pnl.begin(), pnl.end());
    double sum = 0;
    for (const double value : pnl) {
        sum += value;
    }
    const double mean = sum / static_cast<double>(pnl.size());
    double square = 0;
    for (const double value : pnl) {
        const double gap = value - mean;
        square += gap * gap;
    }
    summary.mean = mean;
    summary.median = pnl[pnl.size() / 2];
    summary.standard_deviation = std::sqrt(square / static_cast<double>(pnl.size() - 1));
    const std::size_t lower = static_cast<std::size_t>(0.05 * static_cast<double>(pnl.size() - 1));
    summary.lower_quantile = pnl[lower];
    summary.minimum = pnl.front();
    summary.count = static_cast<int>(pnl.size());
    summary.status = HistoryStatus::Ok;
    return summary;
}

std::optional<double> WorstSmileAdjustedPnl(double conservative_pnl, std::span<const double> incremental_volatility_pnl) {
    if (!Finite(conservative_pnl) || incremental_volatility_pnl.empty()) {
        return std::nullopt;
    }
    double worst = conservative_pnl + incremental_volatility_pnl[0];
    for (const double shock : incremental_volatility_pnl) {
        if (!Finite(shock)) {
            return std::nullopt;
        }
        worst = std::min(worst, conservative_pnl + shock);
    }
    return worst;
}

bool VolLimitsPass(const PortfolioVolatilityRiskResult& risk, const VolRiskLimits& limits) {
    if (!limits.enabled) {
        return true;
    }
    if (!risk.is_valid) {
        return false;
    }
    if (limits.max_portfolio_vega && risk.portfolio_vega > *limits.max_portfolio_vega) {
        return false;
    }
    if (limits.max_abs_portfolio_vanna && std::abs(risk.portfolio_vanna) > *limits.max_abs_portfolio_vanna) {
        return false;
    }
    if (limits.max_abs_portfolio_volga && std::abs(risk.portfolio_volga) > *limits.max_abs_portfolio_volga) {
        return false;
    }
    if (limits.max_abs_skew_vega && std::abs(risk.skew_vega) > *limits.max_abs_skew_vega) {
        return false;
    }
    if (limits.max_abs_curvature_vega && std::abs(risk.curvature_vega) > *limits.max_abs_curvature_vega) {
        return false;
    }
    if (limits.max_volatility_stress_loss &&
        (!risk.scenario_results.empty() ? risk.volatility_stress_loss > *limits.max_volatility_stress_loss
                                        : true)) {
        if (risk.scenario_results.empty() || !risk.scenario_results.front().is_valid) {
            return false;
        }
        if (risk.volatility_stress_loss > *limits.max_volatility_stress_loss) {
            return false;
        }
    }
    if (limits.max_volatility_risk_ratio) {
        if (!risk.volatility_risk_ratio || *risk.volatility_risk_ratio > *limits.max_volatility_risk_ratio) {
            return false;
        }
    }
    if (limits.min_break_even_iv_drop) {
        if (!risk.has_valid_break_even_iv_drop || !risk.break_even_iv_drop_exact ||
            *risk.break_even_iv_drop_exact < *limits.min_break_even_iv_drop) {
            return false;
        }
    }
    if (limits.max_iv_estimation_pnl_std) {
        if (!risk.has_valid_iv_covariance || risk.iv_estimation_pnl_std > *limits.max_iv_estimation_pnl_std) {
            return false;
        }
    }
    if (limits.max_scenario_net_delta && risk.max_scenario_net_delta > *limits.max_scenario_net_delta) {
        return false;
    }
    if (limits.max_scenario_hedge_quantity && risk.max_scenario_hedge_quantity > *limits.max_scenario_hedge_quantity) {
        return false;
    }
    return true;
}

PortfolioVolatilityRiskResult AssessBook(const PortfolioRiskView& view, std::span<const VolLeg> legs, const ShockSpec& mandatory,
                                        const VolRiskLimits& limits, std::span<const double> kalman_vega,
                                        std::span<const double> kalman_covariance) {
    PortfolioVolatilityRiskResult result;
    result.expiration = view.expiration;
    result.underlying_instrument_id = view.underlying_instrument_id;
    result.snapshot_timestamp = view.snapshot_timestamp;
    result.portfolio_id = view.portfolio_id;
    result.book = view.book;
    result.smile_dynamics = view.dynamics;
    result.portfolio_expected_net_pnl = view.expected_net_pnl;
    result.portfolio_conservative_expected_pnl = view.conservative_pnl;
    const VolBook book = AggregateVol(legs);
    if (!book.ok) {
        result.status = VolRiskStatus::InvalidInput;
        return result;
    }
    result.portfolio_vega = book.vega;
    result.portfolio_vanna = book.vanna;
    result.portfolio_volga = book.volga;
    result.vega_pnl_per_vol_point = book.vega_pnl_per_vol_point;
    const FactorExposure exposure = FactorExposures(legs, view.forward, mandatory.k_scale);
    if (exposure.ok) {
        result.level_vega = exposure.level_vega;
        result.skew_vega = exposure.skew_vega;
        result.curvature_vega = exposure.curvature_vega;
        result.level_vanna = exposure.level_vanna;
        result.skew_vanna = exposure.skew_vanna;
        result.curvature_vanna = exposure.curvature_vanna;
    }
    result.factor_volga = FactorVolgaMatrix(legs, view.forward, mandatory.k_scale);
    const BreakEvenIv drop = BreakEvenIvDrop(view.conservative_pnl, book.vega, book.volga);
    result.break_even_iv_drop_linear = drop.linear;
    result.break_even_iv_drop_quadratic = drop.quadratic;
    result.break_even_iv_drop_exact = drop.exact;
    result.break_even_status = drop.exact_status;
    result.has_valid_break_even_iv_drop = drop.exact_status == BreakEvenIvStatus::Found;
    const ScenarioResult scenario = RepriceShock(legs, view.forward, mandatory);
    result.scenario_results.push_back(scenario);
    if (scenario.is_valid) {
        const RiskRatio ratio = VolatilityRisk(view.conservative_pnl, scenario.incremental_volatility_pnl);
        result.volatility_stress_loss = ratio.stress_loss;
        result.volatility_risk_ratio = ratio.ratio;
        result.volatility_risk_adjusted_pnl = ratio.adjusted_pnl;
        result.worst_volatility_scenario = scenario.incremental_volatility_pnl;
        result.worst_combined_scenario = scenario.exact_stress_pnl;
        result.max_scenario_net_delta = std::abs(scenario.scenario_net_delta_in_futures);
        result.max_scenario_hedge_quantity = std::abs(scenario.required_hedge_quantity);
    }
    if (!kalman_vega.empty() && !kalman_covariance.empty()) {
        const int n = static_cast<int>(kalman_vega.size());
        const CovarianceRisk cov = IvEstimationRisk(kalman_vega, kalman_covariance, n, 1e-8, 1e-8);
        result.has_valid_iv_covariance = cov.status == CovarianceStatus::Ok;
        result.iv_estimation_pnl_variance = cov.variance;
        result.iv_estimation_pnl_std = cov.standard_deviation;
    }
    for (const VolLeg& leg : legs) {
        if (leg.quantity > 0.0 && !leg.kalman_node) {
            result.interpolated_leg = true;
        }
    }
    result.is_valid = book.ok && (scenario.is_valid || legs.empty());
    result.status = result.is_valid ? VolRiskStatus::Valid : VolRiskStatus::MissingData;
    result.is_risk_limit_satisfied = VolLimitsPass(result, limits);
    return result;
}

}  // namespace te
