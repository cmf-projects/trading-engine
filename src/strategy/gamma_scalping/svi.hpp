#pragma once

#include "strategy/gamma_scalping/smile_validator.hpp"

#include <limits>
#include <string_view>

namespace te {

struct SviOptions {
    int grid_points = 500;
    int max_iterations = 120;
    double variance_floor = 1e-12; // in squared total-variance units
    double epsilon = 1e-9;
    double max_iv_error = 0.05;
};

struct RawSvi {
    double a = 0, b = 0, rho = 0, m = 0, s = 0;

    [[nodiscard]] bool admissible() const;
    [[nodiscard]] double totalVariance(double k) const;
    [[nodiscard]] double impliedVolatility(double k, double t) const;
    [[nodiscard]] double firstDerivative(double k) const;
    [[nodiscard]] double secondDerivative(double k) const;
    [[nodiscard]] double durrleman(double k) const;
};

struct SviDensityCheck {
    double min_g = std::numeric_limits<double>::quiet_NaN();
    double min_k = std::numeric_limits<double>::quiet_NaN();
    std::size_t violations = 0;
};

// k contains market log-strikes in ascending order.
[[nodiscard]] SviDensityCheck ValidateSvi(const RawSvi& p, std::span<const double> k, const SviOptions& options);

struct SviDiagnostics {
    std::string_view reason = "not_fitted";
    std::string_view optimizer = "not_started";
    std::optional<RawSvi> candidate;
    std::size_t observations = 0;
    bool warm_start = false;
    int iterations = 0;
    double rmse_iv = std::numeric_limits<double>::quiet_NaN();
    double rmse_w = std::numeric_limits<double>::quiet_NaN();
    double max_iv_error = std::numeric_limits<double>::quiet_NaN();
    double max_w_error = std::numeric_limits<double>::quiet_NaN();
    SviDensityCheck density;
    SmileGridReport prices;
    std::size_t node_violations = 0;
    double fit_us = 0;

    [[nodiscard]] bool valid() const { return reason == "ok"; }
};

// Own one instance per expiry. Only a successful current fit can be evaluated;
// the last successful parameters are separately retained as an optimizer seed.
class RawSviSmile final : public VolSmile {
public:
    SviOptions options;
    double discount = 1;
    SviDiagnostics diagnostics;
    bool fit(const SmileFit& data) override;
    bool fit(const SmileFit& data, const SmileGridReport& filtered_prices, double price_tolerance);
    [[nodiscard]] std::optional<double> totalVariance(double k) const { return variance(k); }
    [[nodiscard]] std::optional<double> firstDerivative(double k) const { return varianceDerivative(k); }
    [[nodiscard]] std::optional<double> secondDerivative(double k) const { return varianceSecondDerivative(k); }
    [[nodiscard]] std::optional<double> impliedVolatility(double k, double t) const;
    [[nodiscard]] SviDensityCheck validate() const;
    [[nodiscard]] std::optional<double> variance(double k) const override;
    [[nodiscard]] std::optional<double> varianceDerivative(double k) const override;
    [[nodiscard]] std::optional<double> varianceSecondDerivative(double k) const override;
    [[nodiscard]] std::optional<double> iv(double k) const override;
    [[nodiscard]] std::optional<double> ivDerivative(double k) const override;
    [[nodiscard]] std::optional<double> ivSecondDerivative(double k) const override;

private:
    void calibrate(const SmileFit& data);
    std::optional<RawSvi> warm_;
    std::vector<double> knots_;
    double t_ = 0;
};

} // namespace te
