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
    std::optional<double> option_spread;
    std::optional<double> option_round_trip_cost;
    std::optional<double> gamma_exposure;
    std::optional<double> gamma_efficiency;
};

// One year in the Black-76 clock: 365 days of 86400 seconds.
inline constexpr double kSecondsPerYear = 365.0 * 24.0 * 60.0 * 60.0;

// H and 1/H are filled once, when the holding list changes.
struct HoldingHorizon {
    double seconds = 0;
    double year_fraction = 0;
    double inv_year_fraction = 0;
};

struct HorizonCost {
    double holding_seconds = 0;
    std::optional<double> break_even_rv_with_costs;
    std::optional<double> break_even_rv_effective_with_costs;
    std::optional<double> break_even_rv_cost_premium;
    std::optional<double> break_even_rv_effective_cost_premium;
};

// Empty when the quotes are missing or the book is crossed.
struct TradeCost {
    std::optional<double> spread;
    std::optional<double> round_trip;
};

[[nodiscard]] TradeCost MakeTradeCost(double bid, double ask, double fee, bool quotes_live);

// Empty when seconds is not a positive finite holding.
[[nodiscard]] std::optional<HoldingHorizon> MakeHoldingHorizon(double seconds);

// The eight default holdings, in seconds. The cost formula does not read this.
[[nodiscard]] std::span<const double> DefaultHoldingSeconds();

// theta_abs_min is the smallest |theta| that may sit in the denominator.
// effective_ok is false when the smile did not produce an effective gamma.
// Returns false when the classic score cannot be formed. The effective score
// stays empty in that case too.
bool FillGammaScores(StrikeAnalytics& row, double forward, double theta, double theta_abs_min,
                     bool effective_ok);

// Long-option diagnostics. Input gamma, annual theta and ask are per price unit.
// Exposure is per contract; score and efficiency use the same multiplier in both legs.
void FillLongGammaMetrics(StrikeAnalytics& row, double forward, double theta, double ask, double multiplier);

enum class GammaRankKind { Classic, Effective };

// Strikes in descending score. Ties keep the input order. Non-positive gamma
// of the chosen kind is left out.
[[nodiscard]] std::vector<double> RankLongGamma(std::span<const StrikeAnalytics> rows, GammaRankKind kind);

// Strikes in ascending break-even vol. Ties keep the input order. A missing
// break-even is left out.
[[nodiscard]] std::vector<double> RankBreakEven(std::span<const StrikeAnalytics> rows, GammaRankKind kind);

// Writes one horizon. Greeks are not recomputed. A horizon past expiry, or a
// missing cost, leaves the break-evens empty.
void FillCostBreakEven(const StrikeAnalytics& row, double forward, double theta, double expiry_years,
                       const TradeCost& cost, const HoldingHorizon& horizon, HorizonCost& out);

// Gamma, annual theta and round trip must use the same monetary scale.
[[nodiscard]] std::optional<double> BreakEvenWithCost(double gamma, double forward, double theta,
                                                      double round_trip, double holding_years);

// One horizon, same order as rows. Missing break-evens are left out.
[[nodiscard]] std::vector<double> RankCostBreakEven(std::span<const StrikeAnalytics> rows,
                                                    std::span<const HorizonCost> costs, GammaRankKind kind);

}  // namespace te
