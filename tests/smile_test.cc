#include "strategy/gamma_scalping/smile.hpp"
#include "strategy/gamma_scalping/smile_validator.hpp"

#include <cmath>
#include <iostream>
#include <limits>
#include <vector>

namespace {

int g_failures = 0;

void Check(bool cond, const char* expr, int line) {
    if (!cond) {
        std::cerr << "FAIL " << line << ": " << expr << "\n";
        ++g_failures;
    }
}

#define CHECK(cond) Check(static_cast<bool>(cond), #cond, __LINE__)

bool Near(double got, double want, double tol) { return std::abs(got - want) <= tol; }

te::SmileFit FitOf(double forward, double expiry, const std::vector<double>& strikes,
                   const std::vector<double>& iv, const std::vector<double>& covariance = {}) {
    te::SmileFit in;
    in.forward = forward;
    in.expiry = expiry;
    in.strikes = strikes;
    in.iv = iv;
    in.covariance = covariance;
    return in;
}

void TestFlatSmile() {
    const std::vector<double> strikes = {80, 90, 100, 110, 120};
    const std::vector<double> iv(5, 0.20);
    te::CubicSplineSmile smile;
    te::VolSmile& model = smile;
    CHECK(model.fit(FitOf(100, 0.25, strikes, iv)));
    const double ks[] = {std::log(80.0 / 100.0), std::log(95.0 / 100.0), 0.0, std::log(115.0 / 100.0),
                         std::log(120.0 / 100.0)};
    for (const double k : ks) {
        CHECK(model.variance(k) && Near(*model.variance(k), 0.01, 1e-12));
        CHECK(model.varianceDerivative(k) && Near(*model.varianceDerivative(k), 0.0, 1e-10));
        CHECK(model.varianceSecondDerivative(k) && Near(*model.varianceSecondDerivative(k), 0.0, 1e-9));
        CHECK(model.iv(k) && Near(*model.iv(k), 0.20, 1e-12));
        CHECK(model.ivDerivative(k) && Near(*model.ivDerivative(k), 0.0, 1e-10));
        CHECK(model.ivSecondDerivative(k) && Near(*model.ivSecondDerivative(k), 0.0, 1e-8));
    }
}

void TestPassesThroughKnotsAndDerivatives() {
    const std::vector<double> strikes = {80, 90, 100, 110, 120};
    const std::vector<double> iv = {0.30, 0.22, 0.18, 0.24, 0.35};
    te::CubicSplineSmile smile;
    CHECK(smile.fit(FitOf(100, 0.25, strikes, iv)));
    for (std::size_t i = 0; i < strikes.size(); ++i) {
        const double k = std::log(strikes[i] / 100.0);
        const double w = iv[i] * iv[i] * 0.25;
        CHECK(smile.variance(k) && Near(*smile.variance(k), w, 1e-10));
        CHECK(smile.iv(k) && Near(*smile.iv(k), iv[i], 1e-8));
    }
    const double knot = 0.0;
    constexpr double eps = 1e-5;
    const double w_left = *smile.variance(knot - eps);
    const double w_at = *smile.variance(knot);
    const double w_right = *smile.variance(knot + eps);
    const double slope_left = (w_at - w_left) / eps;
    const double slope_right = (w_right - w_at) / eps;
    const double at = *smile.varianceDerivative(knot);
    CHECK(Near(slope_left, slope_right, 1e-4));
    CHECK(Near(slope_left, at, 1e-4));
    CHECK(Near(slope_right, at, 1e-4));
    const double second_left =
        (*smile.varianceDerivative(knot) - *smile.varianceDerivative(knot - eps)) / eps;
    const double second_right =
        (*smile.varianceDerivative(knot + eps) - *smile.varianceDerivative(knot)) / eps;
    const double at2 = *smile.varianceSecondDerivative(knot);
    CHECK(Near(second_left, second_right, 1e-3));
    CHECK(Near(second_left, at2, 1e-3));
    CHECK(Near(second_right, at2, 1e-3));

    const double k = std::log(105.0 / 100.0);
    const double num_w =
        (*smile.variance(k + eps) - *smile.variance(k - eps)) / (2.0 * eps);
    const double num_w2 =
        (*smile.variance(k + eps) - 2.0 * *smile.variance(k) + *smile.variance(k - eps)) / (eps * eps);
    CHECK(Near(*smile.varianceDerivative(k), num_w, 1e-4));
    CHECK(Near(*smile.varianceSecondDerivative(k), num_w2, 5e-3));
    const double num_iv = (*smile.iv(k + eps) - *smile.iv(k - eps)) / (2.0 * eps);
    const double num_iv2 =
        (*smile.iv(k + eps) - 2.0 * *smile.iv(k) + *smile.iv(k - eps)) / (eps * eps);
    CHECK(Near(*smile.ivDerivative(k), num_iv, 1e-4));
    CHECK(Near(*smile.ivSecondDerivative(k), num_iv2, 5e-3));
}

void TestRejectsBadInputAndOutsideRange() {
    const std::vector<double> strikes = {80, 90, 100};
    const std::vector<double> iv = {0.2, 0.2, 0.2};
    te::CubicSplineSmile smile;
    CHECK(!smile.fit(FitOf(0, 0.25, strikes, iv)));
    CHECK(!smile.fit(FitOf(100, 0, strikes, iv)));
    CHECK(!smile.fit(FitOf(100, 0.25, {100}, {0.2})));
    CHECK(!smile.fit(FitOf(100, 0.25, strikes, {0.2, 0.2})));
    CHECK(!smile.fit(FitOf(100, 0.25, {80, 80, 100}, iv)));
    CHECK(!smile.fit(FitOf(100, 0.25, strikes, {0.2, 0.0, 0.2})));
    CHECK(!smile.fit(FitOf(100, 0.25, strikes, {0.2, -0.1, 0.2})));
    CHECK(!smile.fit(FitOf(100, 0.25, strikes, iv, {1.0})));
    CHECK(!smile.variance(0));

    CHECK(smile.fit(FitOf(100, 0.25, strikes, iv)));
    CHECK(!smile.variance(std::log(70.0 / 100.0)));
    CHECK(!smile.iv(std::log(130.0 / 100.0)));
    CHECK(!smile.ivDerivative(std::numeric_limits<double>::quiet_NaN()));
}

void TestNonPositiveVarianceSkipsIv() {
    const std::vector<double> strikes = {100.0 * std::exp(0.0), 100.0 * std::exp(0.2),
                                         100.0 * std::exp(0.4), 100.0 * std::exp(0.6)};
    const std::vector<double> iv = {0.50, 0.02, 0.50, 0.02};
    te::CubicSplineSmile smile;
    CHECK(smile.fit(FitOf(100, 1.0, strikes, iv)));
    bool saw_non_positive = false;
    for (int i = 1; i < 60; ++i) {
        const double k = 0.01 * i;
        const std::optional<double> w = smile.variance(k);
        CHECK(w);
        if (*w <= 0.0) {
            saw_non_positive = true;
            CHECK(!smile.iv(k));
            CHECK(!smile.ivDerivative(k));
            CHECK(!smile.ivSecondDerivative(k));
        }
    }
    CHECK(saw_non_positive);
}

void TestCallPriceValidation() {
    const te::CallPrice butterfly[] = {{90, 15}, {100, 12}, {110, 5}};
    auto report = te::ValidateCallPrices(butterfly, 100, 1);
    CHECK(report.butterfly.count == 1 && Near(report.butterfly.max_error, 2, 1e-12));
    CHECK(report.vertical.count == 0 && report.bounds.count == 0);
    CHECK(report.BlocksEntry(1) && !report.BlocksEntry(2));

    // Unequal intervals and non-unit discount. A slope equal to -D is admissible.
    const te::CallPrice linear[] = {{90, 15}, {95, 11}, {110, 0}};
    CHECK(!te::ValidateCallPrices(linear, 100, 0.8).BlocksEntry(0));
    const te::CallPrice unequal[] = {{90, 15}, {95, 14}, {110, 5}};
    report = te::ValidateCallPrices(unequal, 100, 1);
    CHECK(report.butterfly.count == 1 && Near(report.butterfly.max_error, 1.5, 1e-12));
    const te::CallPrice bad_vertical[] = {{90, 16}, {95, 11}, {110, 12}};
    report = te::ValidateCallPrices(bad_vertical, 100, 0.8);
    CHECK(report.vertical.count == 2 && Near(report.vertical.max_error, 1, 1e-12));
    const te::CallPrice bad_bounds[] = {{90, 7}, {110, 81}};
    report = te::ValidateCallPrices(bad_bounds, 100, 0.8);
    CHECK(report.bounds.count == 2 && Near(report.bounds.max_error, 1, 1e-12));

    const te::CallPrice near[] = {{100, 1}, {101, 1 + 1e-9}};
    CHECK(!te::ValidateCallPrices(near, 100, 1).BlocksEntry(0));
    const te::CallPrice invalid[] = {{100, 2}, {100, 1}};
    CHECK(te::ValidateCallPrices(invalid, 100, 1).invalid > 0);
}

void TestValidationBetweenKnots() {
    const std::vector<double> k = {90, 100, 110};
    std::vector<double> iv;
    for (double strike : k) {
        // Collinear call prices (15, 10, 5) pass all nodal constraints.
        iv.push_back(te::ImpliedVol(te::OptionRight::Call, 100, strike, 1, (120 - strike) / 2).value());
    }
    auto report = te::ValidateSmile(FitOf(100, 1, k, iv), 1);
    CHECK(!report.nodes.BlocksEntry(0));
    CHECK(report.spline.butterfly.count > 0 && report.BlocksEntry(1e-4));
    report = te::ValidateSmile(FitOf(100, 1, k, {0.2, 0.2, 0.2}), 0.97);
    CHECK(!report.BlocksEntry(0));
    report = te::ValidateSmile(FitOf(100, 1, k, {0.2, 0, 0.2}), 1);
    CHECK(report.nodes.invalid > 0 && report.BlocksEntry(1));
    report = te::ValidateSmile(FitOf(100, 1, {80, 100, 120, 140}, {0.50, 0.02, 0.50, 0.02}), 1);
    CHECK(report.spline.invalid > 0 && report.BlocksEntry(100));
}

}  // namespace

int main() {
    TestCallPriceValidation();
    TestValidationBetweenKnots();
    TestFlatSmile();
    TestPassesThroughKnotsAndDerivatives();
    TestRejectsBadInputAndOutsideRange();
    TestNonPositiveVarianceSkipsIv();
    if (g_failures != 0) {
        std::cerr << g_failures << " check(s) failed\n";
        return 1;
    }
    std::cout << "ok\n";
    return 0;
}
