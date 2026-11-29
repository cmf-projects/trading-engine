#pragma once

// Smile risk of a long-gamma book. Expected PnL assumes IV does not move on
// its own. This module prices that separate move.
//
// IV is absolute: 0.01 is one vol point, not one percent of the level.
// Vega, vanna and volga are per unit of absolute IV. A parallel slide, a
// crush, and a level/skew/curvature shock are different scenarios.
//
// The Taylor split is a diagnostic. The risk figure is Black-76 repricing.
// Sticky-moneyness effective greeks already include the slide along the
// smile, so that slide is not added again as a vega term.
// Kalman P is uncertainty of the current IV estimate, not a VaR of the
// holding period. Nothing here sends an order or rewrites a fill.

#include "strategy/gamma_scalping/black76.hpp"

#include <cstdint>
#include <optional>
#include <span>
#include <vector>

namespace te {

inline constexpr int kVolRiskVersion = 1;

enum class SmileDynamics { StickyStrike, StickyMoneyness };

enum class IvShockKind { Factor, AbsoluteCrush, RelativeCrush };

enum class BookKind { Target, Actual, Projected };

enum class ScenarioStatus : std::uint8_t {
    Valid,
    InvalidInput,
    NonPositiveIv,
    OutsideDomain,
    Butterfly,
    RepriceError
};

enum class BreakEvenIvStatus : std::uint8_t { Found, NonPositivePnl, NoRoot, BeyondRange, Invalid };

enum class CovarianceStatus : std::uint8_t { Ok, Missing, Asymmetric, Negative, Numerical };

enum class HistoryStatus : std::uint8_t { Ok, Insufficient, LookAhead, Invalid };

struct TaylorParts {
    double delta_pnl = 0;
    double gamma_pnl = 0;
    double theta_pnl = 0;
    double vega_pnl = 0;
    double vanna_pnl = 0;
    double volga_pnl = 0;
    double futures_pnl = 0;
    double approximate = 0;
};

struct FactorShock {
    double level = 0;
    double skew = 0;
    double curvature = 0;
};

struct FactorExposure {
    double level_vega = 0;
    double skew_vega = 0;
    double curvature_vega = 0;
    double level_vanna = 0;
    double skew_vanna = 0;
    double curvature_vanna = 0;
    bool ok = false;
};

// Row-major 3x3. Not assumed positive semidefinite: volga may be negative.
struct FactorVolga {
    double m[9]{};
    bool ok = false;
};

struct BreakEvenIv {
    double linear = 0;
    double quadratic = 0;
    std::optional<double> exact;
    BreakEvenIvStatus linear_status = BreakEvenIvStatus::Invalid;
    BreakEvenIvStatus quadratic_status = BreakEvenIvStatus::Invalid;
    BreakEvenIvStatus exact_status = BreakEvenIvStatus::Invalid;
};

struct CovarianceRisk {
    double variance = 0;
    double standard_deviation = 0;
    CovarianceStatus status = CovarianceStatus::Missing;
};

struct RiskRatio {
    double stress_loss = 0;
    double adjusted_pnl = 0;
    std::optional<double> ratio;
    std::optional<double> coverage;
};

// Per contract, before the multiplier. Quantity may be zero.
struct VolLeg {
    int instrument_id = 0;
    double strike = 0;
    int option_type = 1;
    double quantity = 0;
    double multiplier = 1;
    double expiry = 0;
    double iv = 0;
    double delta = 0;
    double gamma = 0;
    double theta = 0;
    double vega = 0;
    double vanna = 0;
    double volga = 0;
    bool kalman_node = true;
    int state_index = -1;
};

// Linear smile IV(k) = level + slope * k + curve * k^2, k = ln(K/F).
// has_domain rejects a scenario moneyness outside [k_min, k_max].
struct SmileSlice {
    bool linear = false;
    double level = 0;
    double slope = 0;
    double curve = 0;
    double k_min = 0;
    double k_max = 0;
    bool has_domain = false;
};

struct ShockSpec {
    double price_fraction = 0;
    FactorShock factor{};
    double k_scale = 0.10;
    IvShockKind kind = IvShockKind::Factor;
    double crush = 0;
    SmileDynamics dynamics = SmileDynamics::StickyStrike;
    double time_shift = 0;
    double rate = 0;
    SmileSlice smile{};
    double futures_position = 0;
    double futures_multiplier = 1;
    double error_floor = 1;
    int scenario_id = 0;
};

struct ScenarioResult {
    int scenario_id = 0;
    double price_shock = 0;
    double level_shock = 0;
    double skew_shock = 0;
    double curvature_shock = 0;
    double relative_iv_shock = 0;
    SmileDynamics dynamics = SmileDynamics::StickyStrike;
    double time_shock = 0;
    double scenario_forward = 0;
    double delta_pnl = 0;
    double gamma_pnl = 0;
    double theta_pnl = 0;
    double vega_pnl = 0;
    double vanna_pnl = 0;
    double volga_pnl = 0;
    double futures_pnl = 0;
    double approximate_stress_pnl = 0;
    double exact_stress_pnl = 0;
    double incremental_volatility_pnl = 0;
    double approximation_error = 0;
    std::optional<double> relative_approximation_error;
    double scenario_portfolio_delta = 0;
    double scenario_portfolio_gamma = 0;
    double scenario_portfolio_vega = 0;
    double scenario_net_delta_in_futures = 0;
    double required_hedge_quantity = 0;
    double estimated_rehedge_cost = 0;
    bool is_valid = false;
    bool has_butterfly_arbitrage = false;
    bool interpolated_leg = false;
    ScenarioStatus status = ScenarioStatus::InvalidInput;
};

struct VolBook {
    double vega = 0;
    double vanna = 0;
    double volga = 0;
    double vega_pnl_per_vol_point = 0;
    double vanna_pnl_per_vol_point_per_price = 0;
    double volga_pnl_for_one_vol_point = 0;
    bool ok = false;
};

struct PortfolioRiskView {
    double expiration = 0;
    int underlying_instrument_id = 0;
    double snapshot_timestamp = 0;
    int portfolio_id = 0;
    BookKind book = BookKind::Target;
    SmileDynamics dynamics = SmileDynamics::StickyStrike;
    double forward = 0;
    double futures_position = 0;
    double futures_multiplier = 1;
    double conservative_pnl = 0;
    double expected_net_pnl = 0;
    double hedge_cost_per_contract = 0;
};

struct VolRiskLimits {
    std::optional<double> max_portfolio_vega;
    std::optional<double> max_abs_portfolio_vanna;
    std::optional<double> max_abs_portfolio_volga;
    std::optional<double> max_abs_skew_vega;
    std::optional<double> max_abs_curvature_vega;
    std::optional<double> max_volatility_stress_loss;
    std::optional<double> max_combined_stress_loss;
    std::optional<double> max_volatility_risk_ratio;
    std::optional<double> min_break_even_iv_drop;
    std::optional<double> max_iv_estimation_pnl_std;
    std::optional<double> max_scenario_net_delta;
    std::optional<double> max_scenario_hedge_quantity;
    double mandatory_level_shock = -0.03;
    bool enabled = false;
};

enum class VolRiskStatus : std::uint8_t { Valid, InvalidInput, MissingData, Numerical };

struct PortfolioVolatilityRiskResult {
    double expiration = 0;
    int underlying_instrument_id = 0;
    double snapshot_timestamp = 0;
    int portfolio_id = 0;
    BookKind book = BookKind::Target;
    SmileDynamics smile_dynamics = SmileDynamics::StickyStrike;
    double portfolio_vega = 0;
    double portfolio_vanna = 0;
    double portfolio_volga = 0;
    double vega_pnl_per_vol_point = 0;
    double level_vega = 0;
    double skew_vega = 0;
    double curvature_vega = 0;
    double level_vanna = 0;
    double skew_vanna = 0;
    double curvature_vanna = 0;
    FactorVolga factor_volga{};
    double portfolio_expected_net_pnl = 0;
    double portfolio_conservative_expected_pnl = 0;
    double break_even_iv_drop_linear = 0;
    double break_even_iv_drop_quadratic = 0;
    std::optional<double> break_even_iv_drop_exact;
    BreakEvenIvStatus break_even_status = BreakEvenIvStatus::Invalid;
    double volatility_stress_loss = 0;
    std::optional<double> volatility_risk_ratio;
    double volatility_risk_adjusted_pnl = 0;
    double iv_estimation_pnl_variance = 0;
    double iv_estimation_pnl_std = 0;
    double factor_pnl_variance = 0;
    double factor_pnl_std = 0;
    int historical_scenario_count = 0;
    std::vector<ScenarioResult> scenario_results;
    std::optional<double> worst_volatility_scenario;
    std::optional<double> worst_combined_scenario;
    double max_scenario_net_delta = 0;
    double max_scenario_hedge_quantity = 0;
    bool is_valid = false;
    bool is_risk_limit_satisfied = false;
    bool has_valid_break_even_iv_drop = false;
    bool has_valid_iv_covariance = false;
    bool has_sufficient_historical_data = false;
    bool interpolated_leg = false;
    VolRiskStatus status = VolRiskStatus::InvalidInput;
};

struct LocalFactors {
    double level = 0;
    double skew = 0;
    double curvature = 0;
    bool ok = false;
};

struct FactorChangeStats {
    double mean_level = 0;
    double mean_skew = 0;
    double mean_curvature = 0;
    double covariance[9]{};
    int count = 0;
    HistoryStatus status = HistoryStatus::Insufficient;
};

struct HistoricalVolSummary {
    double mean = 0;
    double median = 0;
    double standard_deviation = 0;
    double lower_quantile = 0;
    double minimum = 0;
    int count = 0;
    HistoryStatus status = HistoryStatus::Insufficient;
};

// Fixed observation spacing. A later stamp is kept. An earlier one is rejected.
class FactorTape {
public:
    bool Append(double time, const LocalFactors& factors);
    [[nodiscard]] int size() const noexcept { return static_cast<int>(times_.size()); }
    [[nodiscard]] FactorChangeStats Changes() const;
    [[nodiscard]] std::span<const LocalFactors> factors() const noexcept { return factors_; }

private:
    std::vector<double> times_;
    std::vector<LocalFactors> factors_;
};

[[nodiscard]] std::span<const double> DefaultLevelShocks();
[[nodiscard]] std::span<const double> DefaultRelativeCrushes();
[[nodiscard]] std::span<const double> DefaultPriceShocks();
[[nodiscard]] std::span<const double> DefaultSkewShocks();
[[nodiscard]] std::span<const double> DefaultCurvatureShocks();
[[nodiscard]] std::span<const double> DefaultFactorLevels();

[[nodiscard]] VolBook AggregateVol(std::span<const VolLeg> legs);

[[nodiscard]] TaylorParts TaylorMove(double delta, double gamma, double theta, double vega, double vanna, double volga,
                                    double d_forward, double d_iv, double dt_years, double futures_position,
                                    double futures_multiplier);

[[nodiscard]] double CrushedIv(double base_iv, double drop, IvShockKind kind);

[[nodiscard]] double MoneynessZ(double strike, double forward, double k_scale);

[[nodiscard]] double FactorDIv(double z, const FactorShock& shock);

[[nodiscard]] FactorExposure FactorExposures(std::span<const VolLeg> legs, double forward, double k_scale);

[[nodiscard]] double FactorVegaPnl(const FactorExposure& exposure, const FactorShock& shock);

[[nodiscard]] FactorVolga FactorVolgaMatrix(std::span<const VolLeg> legs, double forward, double k_scale);

[[nodiscard]] double FactorVolgaQuadratic(const FactorVolga& matrix, const FactorShock& shock);

[[nodiscard]] BreakEvenIv BreakEvenIvDrop(double conservative_pnl, double vega, double volga);

// P is row-major n*n. A material asymmetry or a materially negative quadratic
// form is an input error. A tiny negative form inside tolerance becomes zero.
[[nodiscard]] CovarianceRisk IvEstimationRisk(std::span<const double> vega, std::span<const double> covariance, int n,
                                              double symmetry_tolerance, double negative_tolerance);

[[nodiscard]] RiskRatio VolatilityRisk(double conservative_pnl, double exact_volatility_pnl);

[[nodiscard]] ScenarioResult RepriceShock(std::span<const VolLeg> legs, double forward, const ShockSpec& shock);

// Per-contract exact option pnl for a fixed shock. Portfolio pnl is the dot
// product with quantity, plus the futures term. Black-76 is not called again.
[[nodiscard]] std::vector<double> CacheInstrumentStress(std::span<const VolLeg> legs, double forward,
                                                       const ShockSpec& shock);

[[nodiscard]] double PortfolioFromCache(std::span<const VolLeg> legs, std::span<const double> per_contract,
                                        double futures_position, double futures_multiplier, double d_forward);

[[nodiscard]] LocalFactors FitSmileFactors(std::span<const double> log_moneyness, std::span<const double> iv,
                                          std::span<const double> weight, double k_scale, double max_weight);

[[nodiscard]] double FactorPnlVariance(const FactorExposure& exposure, const double covariance[9]);

[[nodiscard]] HistoricalVolSummary HistoricalSmilePnl(std::span<const VolLeg> legs, double forward,
                                                     std::span<const LocalFactors> changes, double k_scale);

// Research objective: conservative gamma income plus an independent smile
// shock, one number per scenario. The worst of them. Price stress is not added.
[[nodiscard]] std::optional<double> WorstSmileAdjustedPnl(double conservative_pnl,
                                                         std::span<const double> incremental_volatility_pnl);

// True when every enabled limit holds. A missing input fails a limit that needs it.
[[nodiscard]] bool VolLimitsPass(const PortfolioVolatilityRiskResult& risk, const VolRiskLimits& limits);

[[nodiscard]] PortfolioVolatilityRiskResult AssessBook(const PortfolioRiskView& view, std::span<const VolLeg> legs,
                                                      const ShockSpec& mandatory, const VolRiskLimits& limits,
                                                      std::span<const double> kalman_vega,
                                                      std::span<const double> kalman_covariance);

}  // namespace te
