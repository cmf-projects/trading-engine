#include "strategy/gamma_scalping/black76.hpp"
#include "strategy/gamma_scalping/smile.hpp"

#include <cmath>
#include <iostream>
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

te::Black76Greeks Base() {
    te::Black76Greeks g;
    g.delta = 0.5;
    g.gamma = 0.02;
    g.vega = 20;
    g.vanna = 0.1;
    g.volga = 5;
    return g;
}

void TestFlatSmileGreeks() {
    te::Black76Greeks g = Base();
    CHECK(te::ApplyStickyMoneyness(g, 100, 0, 0));
    CHECK(g.div_df == 0);
    CHECK(g.d2iv_df2 == 0);
    CHECK(Near(g.delta_effective, 0.5, 1e-15));
    CHECK(Near(g.gamma_effective, 0.02, 1e-15));
    CHECK(g.delta == 0.5);
    CHECK(g.gamma == 0.02);
}

void TestSlopedSmileGreeks() {
    te::Black76Greeks g = Base();
    CHECK(te::ApplyStickyMoneyness(g, 100, -0.2, 0));
    CHECK(Near(g.div_df, 0.002, 1e-15));
    CHECK(Near(g.d2iv_df2, -0.00002, 1e-15));
    CHECK(Near(g.delta_effective, 0.54, 1e-12));
    CHECK(Near(g.gamma_effective, 0.02002, 1e-12));
}

void TestCurvedSmileGreeks() {
    te::Black76Greeks g = Base();
    CHECK(te::ApplyStickyMoneyness(g, 100, -0.2, 0.5));
    CHECK(Near(g.div_df, 0.002, 1e-15));
    CHECK(Near(g.d2iv_df2, 0.00003, 1e-15));
    CHECK(Near(g.delta_effective, 0.54, 1e-12));
    CHECK(Near(g.gamma_effective, 0.02102, 1e-12));
}

void TestKeepsNegativeGamma() {
    te::Black76Greeks g = Base();
    g.gamma = -0.05;
    CHECK(te::ApplyStickyMoneyness(g, 100, 0, 0));
    CHECK(Near(g.gamma_effective, -0.05, 1e-15));
    CHECK(!te::ApplyStickyMoneyness(g, 0, 0, 0));
    CHECK(Near(g.gamma_effective, -0.05, 1e-15));
}

double SmilePrice(te::OptionRight right, const te::VolSmile& smile, double forward, double strike,
                  double expiry) {
    const double k = std::log(strike / forward);
    const te::Black76 spec{
        .forward = forward,
        .strike = strike,
        .vol = *smile.iv(k),
        .expiry = expiry,
        .discount = 1,
    };
    return te::PriceGreeks(right, spec).price;
}

void TestNumericalStickyMoneyness(te::OptionRight right) {
    const std::vector<double> strikes = {80, 90, 100, 110, 120};
    const std::vector<double> iv = {0.30, 0.22, 0.18, 0.24, 0.35};
    te::CubicSplineSmile smile;
    te::SmileFit fit;
    fit.forward = 100;
    fit.expiry = 0.25;
    fit.strikes = strikes;
    fit.iv = iv;
    CHECK(smile.fit(fit));
    constexpr double kForward = 100;
    constexpr double kStrike = 100;
    constexpr double kExpiry = 0.25;
    const std::optional<te::Black76Greeks> analytic =
        te::GreeksOnSmile(right, kForward, kStrike, kExpiry, 1, smile);
    CHECK(analytic);
    double first_delta = 0;
    double first_gamma = 0;
    double last_delta = 0;
    double last_gamma = 0;
    const double steps[] = {1.0, 0.25, 0.05};
    for (const double h : steps) {
        const double up = SmilePrice(right, smile, kForward + h, kStrike, kExpiry);
        const double mid = SmilePrice(right, smile, kForward, kStrike, kExpiry);
        const double dn = SmilePrice(right, smile, kForward - h, kStrike, kExpiry);
        const double delta = (up - dn) / (2.0 * h);
        const double gamma = (up - 2.0 * mid + dn) / (h * h);
        last_delta = std::abs(delta - analytic->delta_effective);
        last_gamma = std::abs(gamma - analytic->gamma_effective);
        if (h == steps[0]) {
            first_delta = last_delta;
            first_gamma = last_gamma;
        }
    }
    CHECK(last_delta < first_delta);
    CHECK(last_gamma < first_gamma);
    CHECK(last_delta < 1e-4);
    CHECK(last_gamma < 1e-3);
    CHECK(!te::GreeksOnSmile(right, kForward, 50, kExpiry, 1, smile));
}

}  // namespace

int main() {
    TestFlatSmileGreeks();
    TestSlopedSmileGreeks();
    TestCurvedSmileGreeks();
    TestKeepsNegativeGamma();
    TestNumericalStickyMoneyness(te::OptionRight::Call);
    TestNumericalStickyMoneyness(te::OptionRight::Put);
    if (g_failures != 0) {
        std::cerr << g_failures << " check(s) failed\n";
        return 1;
    }
    std::cout << "ok\n";
    return 0;
}
