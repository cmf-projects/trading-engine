#include "strategy/gamma_scalping/smile_validator.hpp"

#include "strategy/gamma_scalping/numeric.hpp"

#include <algorithm>
#include <cmath>
#include <limits>
#include <vector>

namespace te {

void PriceViolations::Record(double error) {
    constexpr double numerical_tolerance = 1e-8;
    if (error > numerical_tolerance) {
        ++count;
        max_error = std::max(max_error, error);
    }
}

void PriceViolations::Merge(const PriceViolations& other) {
    count += other.count;
    max_error = std::max(max_error, other.max_error);
}

void SmileGridReport::Merge(const SmileGridReport& other) {
    bounds.Merge(other.bounds);
    vertical.Merge(other.vertical);
    butterfly.Merge(other.butterfly);
    invalid += other.invalid;
}

bool SmileGridReport::BlocksEntry(double material_error) const {
    return invalid > 0 || std::max({bounds.max_error, vertical.max_error, butterfly.max_error}) > material_error;
}

void SmileValidation::Merge(const SmileValidation& other) {
    nodes.Merge(other.nodes);
    spline.Merge(other.spline);
}

bool SmileValidation::BlocksEntry(double material_error) const {
    return nodes.BlocksEntry(material_error) || spline.BlocksEntry(material_error);
}

SmileGridReport ValidateCallPrices(std::span<const CallPrice> calls, double forward, double discount) {
    SmileGridReport report;
    if (!Pos(forward, discount) || !Finite(discount * forward) || calls.empty()) {
        ++report.invalid;
        return report;
    }
    std::size_t consecutive = 0;
    for (std::size_t i = 0; i < calls.size(); ++i) {
        const auto [k, price] = calls[i];
        if (!Pos(k) || !Finite(price) || (i > 0 && k <= calls[i - 1].strike)) {
            ++report.invalid;
            consecutive = 0;
            continue;
        }
        ++consecutive;
        const double lower = discount * std::max(forward - k, 0.0);
        report.bounds.Record(std::max(lower - price, price - discount * forward));
        if (consecutive >= 2) {
            const auto [left, left_price] = calls[i - 1];
            const double change = price - left_price;
            report.vertical.Record(std::max(change, -discount * (k - left) - change));
        }
        if (consecutive >= 3) {
            const auto [left, left_price] = calls[i - 2];
            const auto [middle, middle_price] = calls[i - 1];
            const double weight = (middle - left) / (k - left);
            report.butterfly.Record(middle_price - std::lerp(left_price, price, weight));
        }
    }
    return report;
}

SmileValidation ValidateSmile(const SmileFit& filtered, double discount) {
    SmileValidation report;
    const auto strikes = filtered.strikes;
    if (strikes.empty() || strikes.size() != filtered.iv.size() || !Pos(filtered.forward, filtered.expiry, discount)) {
        ++report.nodes.invalid;
        return report;
    }
    const auto call = [&](double k, double iv) -> CallPrice {
        if (!Pos(k, iv)) {
            return {k, std::numeric_limits<double>::quiet_NaN()};
        }
        const Black76 spec{.forward = filtered.forward, .strike = k, .vol = iv,
                           .expiry = filtered.expiry, .discount = discount};
        return {k, PriceGreeks(OptionRight::Call, spec).price};
    };
    std::vector<CallPrice> prices;
    prices.reserve(strikes.size());
    for (std::size_t i = 0; i < strikes.size(); ++i) {
        prices.push_back(call(strikes[i], filtered.iv[i]));
    }
    report.nodes = ValidateCallPrices(prices, filtered.forward, discount);
    if (strikes.size() == 1 || report.nodes.invalid) {
        return report;
    }

    CubicSplineSmile smile;
    if (!smile.fit(filtered)) {
        ++report.spline.invalid;
        return report;
    }
    prices.clear();
    constexpr int subdivisions = 4;
    prices.reserve(1 + subdivisions * (strikes.size() - 1));
    const auto sample = [&](double k) {
        const auto iv = smile.iv(std::log(k / filtered.forward));
        prices.push_back(call(k, iv.value_or(0.0)));
    };
    sample(strikes.front());
    for (std::size_t i = 1; i < strikes.size(); ++i) {
        for (int j = 1; j < subdivisions; ++j) {
            sample(std::lerp(strikes[i - 1], strikes[i], static_cast<double>(j) / subdivisions));
        }
        sample(strikes[i]);
    }
    report.spline = ValidateCallPrices(prices, filtered.forward, discount);
    return report;
}

}  // namespace te
