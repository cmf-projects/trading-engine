#include "strategy/gamma_scalping/smile_dynamics.hpp"
#include "strategy/gamma_scalping/numeric.hpp"
#include <Eigen/Cholesky>
#include <Eigen/LU>
#include <algorithm>
#include <chrono>

namespace te {
namespace {
using Clock = std::chrono::steady_clock;
double Micros(Clock::time_point start) {
    return std::chrono::duration<double, std::micro>(Clock::now() - start).count();
}
bool Ready(const DynamicsState& s, const DynamicsOptions& d) {
    return s.observations >= d.min_observations &&
           s.covariance.diagonal().maxCoeff() <= d.max_standard_error * d.max_standard_error;
}

std::string_view Evaluate(DynamicsSlice& slice, const SmileSettings& settings, std::uint64_t time,
                          const RawSvi* smile, const SmileFit& data, std::span<const std::uint64_t> stamps,
                          std::uint64_t source_lag_ns) {
    const auto& opt = settings.dynamics;
    auto& prev = slice.previous;
    auto& state = slice.state;
    auto& diag = slice.last;
    const auto n = data.iv.size();
    if (!smile || !smile->admissible() || !Pos(data.expiry, data.forward) || data.strikes.size() != n ||
        stamps.size() != n || (!data.covariance.empty() && data.covariance.size() != n * n) ||
        (!data.iv_variances.empty() && data.iv_variances.size() != n)) {
        prev.reset();
        return "invalid_smile";
    }
    const DynamicsSlice::Anchor current{*smile, data.forward, data.expiry, time};
    if (!prev) {
        prev = current;
        return "initial";
    }
    if (time <= prev->time) {
        return "duplicate_time";
    }
    if (time - prev->time > static_cast<std::uint64_t>(opt.max_gap_ns)) {
        prev = current;
        return "gap";
    }
    const double r = std::log(data.forward / prev->forward);
    if (std::abs(r) < opt.min_return) {
        return "small_move";
    }
    // A source quote becomes visible when the slot clock reaches source + lag.
    // Compare against both visibility cutoffs without overflowing that sum.
    // Gaps and quote age still use the unshifted decision clock.
    std::vector<std::size_t> indices;
    for (std::size_t i = 0; i < n; ++i) {
        if ((prev->time < source_lag_ns || stamps[i] > prev->time - source_lag_ns) &&
            time >= source_lag_ns && stamps[i] <= time - source_lag_ns &&
            time - stamps[i] <= static_cast<std::uint64_t>(settings.svi_max_quote_age_ns) &&
            Pos(data.iv[i], data.strikes[i])) {
            indices.push_back(i);
        }
    }
    if (indices.size() < static_cast<std::size_t>(opt.min_strikes)) {
        return "too_few_new_quotes";
    }
    Eigen::MatrixXd x(indices.size(), 2);
    Eigen::VectorXd y(indices.size());
    Eigen::Vector3d errors = Eigen::Vector3d::Zero();
    for (std::size_t j = 0; j < indices.size(); ++j) {
        const auto i = indices[j];
        const double k = std::log(data.strikes[i] / prev->forward);
        const auto vol = [&](double z) { return prev->smile.impliedVolatility(z, prev->expiry); };
        const double base = vol(k);
        const double slope = prev->smile.firstDerivative(k) / (2 * prev->expiry * base);
        const auto [alpha, beta] = std::pair{state.coefficients[0], state.coefficients[1]};
        const Eigen::Vector3d predictions{vol(k - alpha * r) + beta * r, base, vol(k - r)};
        if (!predictions.allFinite() || !Finite(slope)) {
            prev = current;
            return "invalid_prediction";
        }
        errors.array() += (predictions.array() - data.iv[i]).square();
        x.row(j) << -slope * r, r;
        y[j] = data.iv[i] - base;
    }
    prev = current;
    errors = (errors / indices.size()).cwiseSqrt();
    diag.scored = indices.size();
    diag.prediction_rmse = errors[0];
    diag.strike_rmse = errors[1];
    diag.moneyness_rmse = errors[2];
    if (opt.mode == "frozen") {
        return "frozen";
    }
    if (data.covariance.empty()) {
        for (std::size_t j = 0; j < indices.size(); ++j) {
            const double var = data.iv_variances.empty() ? opt.variance_floor : data.iv_variances[indices[j]];
            if (!NonNeg(var)) {
                return "invalid_covariance";
            }
            const double sd = std::sqrt(std::max(var, opt.variance_floor));
            x.row(j) /= sd;
            y[j] /= sd;
        }
    } else {
        Eigen::MatrixXd cov(indices.size(), indices.size());
        for (std::size_t j = 0; j < indices.size(); ++j) {
            for (std::size_t l = 0; l < indices.size(); ++l) {
                cov(j, l) = data.covariance[indices[j] * n + indices[l]];
            }
        }
        if (!cov.allFinite() || !cov.isApprox(cov.transpose()) || cov.diagonal().minCoeff() < 0) {
            return "invalid_covariance";
        }
        cov.diagonal().array() += opt.variance_floor;
        Eigen::LLT<Eigen::MatrixXd> chol(cov);
        if (chol.info() != Eigen::Success) {
            return "invalid_covariance";
        }
        chol.matrixL().solveInPlace(x);
        chol.matrixL().solveInPlace(y);
    }
    const Eigen::Matrix2d info = x.transpose() * x;
    const double largest = (info.trace() + std::hypot(info(0, 0) - info(1, 1), 2 * info(0, 1))) / 2;
    if (!(largest > 0 && info.determinant() >= largest * largest / opt.max_condition)) {
        return "ill_conditioned";
    }
    const Eigen::Matrix2d precision = opt.forgetting_factor * state.covariance.inverse() + info;
    Eigen::LLT<Eigen::Matrix2d> chol(precision);
    if (chol.info() != Eigen::Success) {
        return "invalid_precision";
    }
    const Eigen::Vector2d coeff = state.coefficients + chol.solve(x.transpose() * (y - x * state.coefficients));
    const Eigen::Matrix2d cov = chol.solve(Eigen::Matrix2d::Identity());
    if (!coeff.allFinite() || !cov.allFinite() || cov.diagonal().minCoeff() <= 0) {
        return "invalid_update";
    }
    state.coefficients << std::clamp(coeff[0], opt.alpha_min, opt.alpha_max),
        std::clamp(coeff[1], opt.beta_min, opt.beta_max);
    state.covariance = .5 * (cov + cov.transpose());
    state.observations += indices.size();
    state.trained = Ready(state, opt);
    return "updated";
}
} // namespace
void SmileDynamicsModel::Initialize(const SmileSettings& s, std::uint64_t source_lag_ns) {
    ValidateSmileSettings(s);
    settings_ = s;
    source_lag_ns_ = source_lag_ns;
    slices_.clear();
    if (s.dynamics.mode == "frozen" || s.dynamics.mode == "adaptive") {
        for (auto& [date, state] : LoadDynamics(s.dynamics)) {
            state.trained = state.trained && Ready(state, s.dynamics);
            slices_[date].state = state;
        }
    }
}
void SmileDynamicsModel::ForgetSnapshot(int date) {
    if (auto it = slices_.find(date); it != slices_.end()) {
        it->second.previous.reset();
    }
}
void SmileDynamicsModel::Save() const {
    if (settings_.dynamics.mode == "train" || settings_.dynamics.mode == "adaptive") {
        SaveDynamics(settings_.dynamics, slices_);
    }
}
void SmileDynamicsModel::Observe(int date, std::uint64_t now, const RawSvi* smile, const SmileFit& data,
                                 std::span<const std::uint64_t> stamps) {
    const auto& d = settings_.dynamics;
    if (d.mode == "disabled") {
        return;
    }
    const auto start = Clock::now();
    auto [it, created] = slices_.try_emplace(date);
    auto& slice = it->second;
    if (created) {
        slice.state.coefficients << d.initial_alpha, d.initial_beta;
        slice.state.covariance *= d.prior_variance;
    }
    const auto skipped = slice.last.skipped;
    slice.last = {};
    slice.last.status = Evaluate(slice, settings_, now, smile, data, stamps, source_lag_ns_);
    slice.last.skipped = skipped + (slice.last.status != "updated" && slice.last.status != "frozen");
    slice.last.elapsed_us = Micros(start);
}

double SelectedGreeks::delta() const {
    return mode == "effective" ? value->delta_effective : value->delta;
}
double SelectedGreeks::gamma() const {
    return mode == "effective" ? value->gamma_effective : value->gamma;
}

SelectedGreeks SmileDynamicsModel::Greeks(int date, OptionRight right, Black76 market,
                                          const RawSviSmile* smile) const {
    const auto start = Clock::now();
    SelectedGreeks out;
    const auto& mode = settings_.greeks_mode;
    out.fallback = "none";
    if (!Pos(market.forward, market.strike, market.expiry, market.discount)) {
        out.fallback = "invalid_contract";
    } else {
        if (mode != "market" && smile && smile->diagnostics.valid()) {
            auto it = slices_.find(date);
            if (mode == "effective" && it != slices_.end() && it->second.state.trained) {
                const auto& p = it->second.state.coefficients;
                out.value = GreeksOnSmile(right, market.forward, market.strike, market.expiry, market.discount,
                                          *smile, p[0], p[1]);
                if (out.value) {
                    out.mode = "effective";
                } else {
                    out.fallback = "invalid_derivative";
                }
            } else if (mode == "effective") {
                out.fallback = "untrained";
            }
            if (!out.value) {
                auto iv = smile->iv(std::log(market.strike / market.forward));
                if (iv) {
                    auto spec = market;
                    spec.vol = *iv;
                    out.value = PriceGreeks(right, spec);
                    out.mode = "svi";
                }
            }
        }
        if (!out.value) {
            if (mode != "market") {
                out.fallback = "invalid_smile";
            }
            if (Pos(market.vol)) {
                out.value = PriceGreeks(right, market);
                out.mode = "market";
            } else {
                out.fallback = "missing_market_iv";
            }
        }
    }
    out.elapsed_us = Micros(start);
    return out;
}
} // namespace te
