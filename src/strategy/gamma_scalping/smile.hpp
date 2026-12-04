#pragma once

// Volatility smile in log-moneyness k = ln(K/F) and total variance w = iv^2 * T.
// Vol is absolute (0.20 is 20%). CubicSplineSmile interpolates knots; RawSviSmile uses
// Kalman marginal variances to weight a constrained total-variance fit.

#include "strategy/gamma_scalping/black76.hpp"

#include <cstddef>
#include <optional>
#include <span>
#include <vector>

namespace te {

struct SmileFit {
    double forward = 0;
    // Time to expiry in years.
    double expiry = 0;
    std::span<const double> strikes;
    // Filtered IV, one per strike, absolute vol.
    std::span<const double> iv;
    // Row-major Kalman covariance, N*N. Empty if the caller has none.
    std::span<const double> covariance;
    // Compact alternative to the covariance matrix for independent scalar filters.
    std::span<const double> iv_variances{};
};

class VolSmile {
public:
    virtual ~VolSmile() = default;

    // False leaves the previous fit cleared. Points are sorted by log-moneyness.
    virtual bool fit(const SmileFit& in) = 0;

    [[nodiscard]] virtual std::optional<double> variance(double k) const = 0;
    [[nodiscard]] virtual std::optional<double> varianceDerivative(double k) const = 0;
    [[nodiscard]] virtual std::optional<double> varianceSecondDerivative(double k) const = 0;
    [[nodiscard]] virtual std::optional<double> iv(double k) const = 0;
    [[nodiscard]] virtual std::optional<double> ivDerivative(double k) const = 0;
    [[nodiscard]] virtual std::optional<double> ivSecondDerivative(double k) const = 0;
};

// Black-76 greeks at the smile IV, plus effective delta and
// gamma. Empty when the smile has no quote at ln(K/F) or the inputs are not
// usable. The default alpha=1 and beta=0 give sticky moneyness.
[[nodiscard]] std::optional<Black76Greeks> GreeksOnSmile(OptionRight right, double forward, double strike,
                                                         double expiry, double discount, const VolSmile& smile,
                                                         double alpha = 1, double beta = 0);

// Natural cubic spline. No extrapolation past the outer strikes. IV is empty
// when total variance is not strictly positive.
class CubicSplineSmile final : public VolSmile {
public:
    bool fit(const SmileFit& in) override;

    [[nodiscard]] std::optional<double> variance(double k) const override;
    [[nodiscard]] std::optional<double> varianceDerivative(double k) const override;
    [[nodiscard]] std::optional<double> varianceSecondDerivative(double k) const override;
    [[nodiscard]] std::optional<double> iv(double k) const override;
    [[nodiscard]] std::optional<double> ivDerivative(double k) const override;
    [[nodiscard]] std::optional<double> ivSecondDerivative(double k) const override;

private:
    struct Eval {
        double value = 0;
        double first = 0;
        double second = 0;
    };

    void Clear() noexcept;
    [[nodiscard]] std::optional<Eval> At(double k) const;

    std::vector<double> k_;
    std::vector<double> w_;
    std::vector<double> second_;
    double expiry_ = 0;
    bool ready_ = false;
};

}  // namespace te
