#pragma once

#include "strategy/gamma_scalping/smile.hpp"

#include <cstdint>
#include <span>

namespace te {

// All departures are expressed in call premium units, including the vertical
// spread and the excess of the middle price over the butterfly chord.
struct PriceViolations {
    std::uint64_t count = 0;
    double max_error = 0;

    void Record(double error);
    void Merge(const PriceViolations& other);
};

struct SmileGridReport {
    PriceViolations bounds;
    PriceViolations vertical;
    PriceViolations butterfly;
    std::uint64_t invalid = 0;

    void Merge(const SmileGridReport& other);
    [[nodiscard]] bool BlocksEntry(double material_error) const;
};

struct SmileValidation {
    SmileGridReport nodes;
    SmileGridReport spline;

    void Merge(const SmileValidation& other);
    [[nodiscard]] bool BlocksEntry(double material_error) const;
};

struct CallPrice {
    double strike;
    double price;
};

// One expiry, strictly increasing strikes. A single knot permits the bounds
// check only. Each pair permits a vertical check and each triple a butterfly.
[[nodiscard]] SmileGridReport ValidateCallPrices(std::span<const CallPrice> calls, double forward,
                                                 double discount);

[[nodiscard]] SmileGridReport ValidateSmileNodes(const SmileFit& data, double discount);

// Reprice filtered IVs, then independently reprice the natural spline at its
// knots and at the three interior quarter points of every strike interval.
[[nodiscard]] SmileValidation ValidateSmile(const SmileFit& filtered, double discount);

}  // namespace te
