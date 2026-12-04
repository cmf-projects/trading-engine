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

namespace {
CallPrice Reprice(double strike, double iv, const SmileFit& data, double discount) {
    if (!Pos(strike, iv)) {
        return {strike, std::numeric_limits<double>::quiet_NaN()};
    }
    const Black76 spec{
        .forward = data.forward, .strike = strike, .vol = iv, .expiry = data.expiry, .discount = discount};
    return {strike, PriceGreeks(OptionRight::Call, spec).price};
}
} // namespace

SmileGridReport ValidateSmileNodes(const SmileFit& data, double discount) {
    if (data.strikes.size() != data.iv.size() || !Pos(data.forward, data.expiry, discount)) {
        SmileGridReport invalid;
        ++invalid.invalid;
        return invalid;
    }
    std::vector<CallPrice> prices;
    prices.reserve(data.strikes.size());
    for (std::size_t i = 0; i < data.strikes.size(); ++i) {
        prices.push_back(Reprice(data.strikes[i], data.iv[i], data, discount));
    }
    return ValidateCallPrices(prices, data.forward, discount);
}

SmileValidation ValidateSmile(const SmileFit& filtered, double discount) {
    SmileValidation report;
    const auto strikes = filtered.strikes;
    report.nodes = ValidateSmileNodes(filtered, discount);
    if (strikes.size() == 1 || report.nodes.invalid) {
        return report;
    }

    CubicSplineSmile smile;
    if (!smile.fit(filtered)) {
        ++report.spline.invalid;
        return report;
    }
    std::vector<CallPrice> prices;
    constexpr int subdivisions = 4;
    prices.reserve(1 + subdivisions * (strikes.size() - 1));
    const auto sample = [&](double k) {
        const auto iv = smile.iv(std::log(k / filtered.forward));
        prices.push_back(Reprice(k, iv.value_or(0.0), filtered, discount));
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
