#pragma once

// Black-76 on a futures forward. Greeks follow the closed forms (Haug):
// delta and gamma are with respect to the forward, vega and volga with
// respect to volatility, theta is calendar decay (time to expiry shrinks).
// discount is e^{-rT}; pass 1 when the premium is futures-style.
//
// Implied vol follows QuantLib's blackFormulaImpliedStdDev: an analytic seed
// (Brenner-Subrahmanyam at the money, Corrado-Miller otherwise), then a
// safeguarded Newton solve for the total standard deviation σ√T on [0, 24].

#include <optional>

namespace te {

enum class OptionRight : int { Put = -1, Call = 1 };

struct Black76 {
    double forward = 0;
    double strike = 0;
    double vol = 0;
    double expiry = 0;
    double discount = 1;
};

struct Black76Greeks {
    double price = 0;
    double delta = 0;
    double gamma = 0;
    double vega = 0;
    double theta = 0;
    double vanna = 0;
    double volga = 0;
};

[[nodiscard]] Black76Greeks PriceGreeks(OptionRight right, const Black76& spec);

// Market price is the premium, already multiplied by discount. Empty when no
// non-negative volatility reproduces it (below intrinsic, or above the wing).
[[nodiscard]] std::optional<double> ImpliedVol(OptionRight right, double forward, double strike,
                                               double expiry, double price, double discount = 1);

}  // namespace te
