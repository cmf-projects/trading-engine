#include "strategy/gamma_scalping/svi.hpp"
#include <array>
#include <cmath>
#include <iostream>
#include <limits>
#include <vector>

namespace {
int failures = 0;
void Check(bool ok, const char* expr, int line) {
    if (!ok) {
        std::cerr << "FAIL " << line << ": " << expr << '\n';
        ++failures;
    }
}
#define CHECK(x) Check(static_cast<bool>(x), #x, __LINE__)

struct Slice {
    double t = 0.4;
    std::vector<double> strikes, iv, vars;
    Slice(te::RawSvi p, int n = 39) {
        for (int i = 0; i < n; ++i) {
            const double u = double(i) / (n - 1);
            const double k = -0.4 + 0.85 * (0.3 * u + 0.7 * u * u);
            strikes.push_back(100 * std::exp(k));
            iv.push_back(p.impliedVolatility(k, t));
            vars.push_back(1e-6);
        }
    }
    te::SmileFit data() const { return {100, t, strikes, iv, {}, vars}; }
};

constexpr te::RawSvi market{0.014, 0.085, -0.55, 0.03, 0.14};

void ShapeAndDerivatives() {
    Slice slice(market);
    te::RawSviSmile model;
    CHECK(model.fit(slice.data()));
    for (double k = -0.38; k < 0.44; k += 0.023) {
        const double v = model.iv(k).value_or(0);
        CHECK(std::abs(v - market.impliedVolatility(k, slice.t)) < 2e-5);
        const double h = 1e-5;
        const double left = market.totalVariance(k - h), right = market.totalVariance(k + h);
        CHECK(std::abs(market.firstDerivative(k) - (right - left) / (2 * h)) < 1e-8);
        CHECK(std::abs(market.secondDerivative(k) - (right + left - 2 * market.totalVariance(k)) / (h * h)) <
              1e-6);
        CHECK(std::abs(model.ivDerivative(k).value_or(0) -
                       (model.iv(k + h).value_or(0) - model.iv(k - h).value_or(0)) / (2 * h)) < 1e-7);
        CHECK(std::abs(model.ivSecondDerivative(k).value_or(0) -
                       (model.ivDerivative(k + h).value_or(0) - model.ivDerivative(k - h).value_or(0)) / (2 * h)) <
              1e-6);
    }
    CHECK(model.diagnostics.density.min_g >= 0);
    CHECK(!model.impliedVolatility(0, -1));
    CHECK(model.totalVariance(0) == model.variance(0));
    CHECK(model.firstDerivative(0) == model.varianceDerivative(0));
    CHECK(model.secondDerivative(0) == model.varianceSecondDerivative(0));
    CHECK(!model.secondDerivative(std::numeric_limits<double>::infinity()));
    CHECK(model.diagnostics.rmse_iv < 1e-5);
    CHECK(model.diagnostics.observations == slice.iv.size());
    slice.iv[10] += 1e-4;
    CHECK(model.fit(slice.data()) && model.diagnostics.warm_start);
    std::fill(slice.iv.begin(), slice.iv.end(), 0.3);
    CHECK(model.fit(slice.data()) && model.diagnostics.candidate->b == 0);
    CHECK(model.varianceDerivative(-1) == 0 && model.iv(2) == 0.3);
}

void WeightedNoise() {
    Slice noisy(market);
    for (std::size_t i = 0; i < noisy.iv.size(); ++i) {
        noisy.iv[i] += 0.0003 * std::sin(3.1 * i);
    }
    const std::size_t bad = 17;
    noisy.iv[bad] += 0.035;
    const double k = std::log(noisy.strikes[bad] / 100);
    te::RawSviSmile equal, weighted;
    CHECK(equal.fit(noisy.data()));
    noisy.vars[bad] = 0.01;
    CHECK(weighted.fit(noisy.data()));
    const auto error = [&](const auto& model) {
        return std::abs(model.iv(k).value_or(0) - market.impliedVolatility(k, noisy.t));
    };
    CHECK(error(weighted) < error(equal) / 4);
    CHECK(weighted.diagnostics.max_iv_error > 0.03);
    const auto n = noisy.iv.size();
    std::vector<double> covariance(n * n, 0);
    for (std::size_t i = 0; i < n; ++i) {
        covariance[i * n + i] = noisy.vars[i];
    }
    te::RawSviSmile full;
    CHECK(full.fit({100, noisy.t, noisy.strikes, noisy.iv, covariance}));
    CHECK(std::abs(full.iv(0).value_or(0) - weighted.iv(0).value_or(1)) < 1e-10);
    weighted.options.max_iv_error = 0.005;
    CHECK(!weighted.fit(noisy.data()) && weighted.diagnostics.reason == "fit_error");
    CHECK(!weighted.iv(k));
}

void Constraints() {
    const std::array<double, 5> knots{-0.5, -0.25, 0, 0.25, 0.5};
    for (const te::RawSvi bad : {te::RawSvi{-1, 0.1, 0, 0, 0.2},
                                 {1, -0.1, 0, 0, 0.2},
                                 {1, 0.1, 1, 0, 0.2},
                                 {1, 0.1, 0, 0, 0},
                                 {1, 1.5, 0.5, 0, 1},
                                 {1, 1.5, -0.5, 0, 1}}) {
        CHECK(!bad.admissible() && te::ValidateSvi(bad, knots, {}).violations);
    }
    const te::RawSvi butterfly{0.01862518, 0.25641819, -0.26834592, 0.18976379, 0.02165335};
    CHECK(butterfly.admissible());
    for (double k : knots) {
        CHECK(butterfly.durrleman(k) > 0);
    }
    auto check = te::ValidateSvi(butterfly, knots, {});
    CHECK(check.violations && check.min_g < -0.07 && check.min_k > 0.25 && check.min_k < 0.5);
    const te::RawSvi wing{0.008115, 0.686279, -0.246968, 0.233731, 0.050190};
    std::array<double, 5> narrow{-0.06, -0.03, 0, 0.03, 0.06};
    for (double k : narrow) {
        CHECK(wing.durrleman(k) > 0);
    }
    const auto beyond = te::ValidateSvi(wing, narrow, {});
    CHECK(beyond.violations && beyond.min_k > narrow.back());

    // An exact unconstrained fit to these quotes would reproduce negative g.
    Slice inconsistent(butterfly);
    te::RawSviSmile constrained;
    constrained.options.max_iv_error = 1e-7;
    CHECK(!constrained.fit(inconsistent.data()) && !constrained.iv(0.3));
    CHECK(constrained.diagnostics.candidate && constrained.diagnostics.density.violations == 0);
    // Compare the refined minimum to a much denser independent reference grid.
    double dense = 1;
    for (int j = 0; j <= 30000; ++j) {
        dense = std::min(dense, butterfly.durrleman(-1.5 + j * 0.0001));
    }
    CHECK(std::abs(dense - check.min_g) < 1e-6);
}

void FailedAttempts() {
    Slice slice(market);
    te::RawSviSmile model;
    CHECK(model.fit(slice.data()));
    auto data = slice.data();
    data.expiry = 0;
    CHECK(!model.fit(data) && !model.iv(0));
    data = slice.data();
    data.forward = std::numeric_limits<double>::infinity();
    CHECK(!model.fit(data));
    slice.vars[2] = -1;
    CHECK(!model.fit(slice.data()));
    slice.vars[2] = 0;
    slice.iv[1] = std::numeric_limits<double>::quiet_NaN();
    CHECK(!model.fit(slice.data()));
    Slice few(market, 4);
    CHECK(!model.fit(few.data()) && model.diagnostics.reason == "insufficient_observations");
    model.options.max_iterations = 0;
    Slice valid(market);
    CHECK(!model.fit(valid.data()) && model.diagnostics.reason == "optimizer_failed" && !model.iv(0));
    model.options.max_iterations = 120;
    CHECK(model.fit(valid.data()));
}
} // namespace

int main() {
    ShapeAndDerivatives();
    WeightedNoise();
    Constraints();
    FailedAttempts();
    return failures ? 1 : 0;
}
