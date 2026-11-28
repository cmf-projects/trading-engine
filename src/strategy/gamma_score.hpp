#pragma once

// Gamma per unit of annual theta. Theta from Black-76 is already dPrice/dYear.
// A negative effective gamma is kept. Ranking for long gamma drops a strike
// whose gamma of that kind is not strictly positive. The Kalman strike order
// and the smile knots are not rearranged.

#include <cstddef>
#include <optional>
#include <span>
#include <vector>

namespace te {

struct StrikeAnalytics {
    double strike = 0;
    double gamma = 0;
    double gamma_effective = 0;
    std::optional<double> gamma_score;
    std::optional<double> gamma_effective_score;
    // Annual realized vol, as a fraction, that offsets theta. Empty when the
    // matching gamma score is missing or not positive.
    std::optional<double> break_even_rv;
    std::optional<double> break_even_rv_effective;
};

// theta_abs_min is the smallest |theta| that may sit in the denominator.
// effective_ok is false when the smile did not produce an effective gamma.
// Returns false when the classic score cannot be formed. The effective score
// stays empty in that case too.
bool FillGammaScores(StrikeAnalytics& row, double forward, double theta, double theta_abs_min,
                     bool effective_ok);

enum class GammaRankKind { Classic, Effective };

// Strikes in descending score. Ties keep the input order. Non-positive gamma
// of the chosen kind is left out.
[[nodiscard]] std::vector<double> RankLongGamma(std::span<const StrikeAnalytics> rows, GammaRankKind kind);

// Strikes in ascending break-even vol. Ties keep the input order. A missing
// break-even is left out.
[[nodiscard]] std::vector<double> RankBreakEven(std::span<const StrikeAnalytics> rows, GammaRankKind kind);

}  // namespace te
