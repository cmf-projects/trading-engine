#pragma once

// Realized variance and a forecast of it for the underlying future. The
// forecast does not know strikes, the smile, or the hedge. One forecast is
// reused for the whole option chain.
//
// Variance is the sum of squared log returns of the mid, not the last trade,
// and the mean return is not removed. A missing quote is not a zero return
// and does not bridge the gap. Year length is the Black-76 clock.
//
// Rolling variance and EWMA update in amortized constant time. HAR is fit
// off the quote path with a QR solve, not with an explicit inverse of X'X.
// A positive variance edge is not an order. Flat forecasts keep today's
// variance across the holding period. A horizon that crosses a close without
// an overnight model is incomplete.

#include "strategy/gamma_scalping/gamma_score.hpp"

#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <vector>

namespace te {

inline constexpr int kVolModelVersion = 1;

enum class VolModel { Rolling, Ewma, Har };

enum class VolStatus {
    Valid,
    InvalidInput,
    InsufficientData,
    StaleQuote,
    Gap,
    IncompleteOvernight,
    NegativeForecast,
    DegenerateRegression,
    NumericalError,
};

enum class QuoteState { Open, Halt };

enum class SampleKind { Price, Missing, SessionClosed, SessionBreak, Halt };

struct FuturesQuote {
    double timestamp = 0;
    double bid = 0;
    double ask = 0;
    double bid_quantity = 0;
    double ask_quantity = 0;
    bool has_size = false;
    QuoteState state = QuoteState::Open;
};

struct PriceSample {
    double timestamp = 0;
    std::optional<double> mid;
    SampleKind kind = SampleKind::Missing;
};

struct TradingSession {
    double open = 0;
    double close = 0;
};

// Empty means the caller has no session boundaries: nothing is marked closed.
class TradingCalendar {
public:
    // False when the session is empty, inverted, or overlaps the previous one.
    bool Add(double open, double close);
    [[nodiscard]] bool empty() const noexcept { return sessions_.empty(); }
    [[nodiscard]] bool IsOpen(double time) const;
    [[nodiscard]] bool IsBetweenSessions(double time) const;
    // True when [time, time + horizon] is not inside a single session.
    [[nodiscard]] bool CrossesClose(double time, double horizon) const;

private:
    std::vector<TradingSession> sessions_;
};

class PriceSampler {
public:
    // False when the book is crossed, the bid is not positive, or time goes backwards.
    bool Push(const FuturesQuote& quote);
    // Uses only quotes at or before time. A quote older than max_age is missing.
    [[nodiscard]] PriceSample At(double time, double max_age, const TradingCalendar* calendar = nullptr) const;
    [[nodiscard]] std::size_t size() const noexcept { return quotes_.size(); }

private:
    std::vector<FuturesQuote> quotes_;
};

struct LogReturnPoint {
    double timestamp = 0;
    double value = 0;
};

// Empty unless both mids are finite and positive. Uses log1p.
[[nodiscard]] std::optional<double> LogReturn(double earlier_mid, double later_mid);

// A missing sample breaks the chain. The next price does not connect across it.
void CollectReturns(std::span<const PriceSample> samples, std::vector<LogReturnPoint>& out);

[[nodiscard]] double SumSquares(std::span<const double> values);

struct ScaledVariance {
    double realized = 0;
    double annualized = 0;
    double volatility = 0;
};

// Uniform grid only: volatility = sqrt(sum_of_squares * year / (n * dt)).
[[nodiscard]] std::optional<ScaledVariance> AnnualizeUniform(double sum_of_squares, int count, double interval_seconds,
                                                            double seconds_per_year);

// Count window, or a time window that drops every expired return.
class RollingVariance {
public:
    void ConfigureCount(int count);
    // Same count window, with storage growing as observations arrive.
    void ConfigureGrowingCount(int count);
    // Count windows only. Preserve the ring position to keep the summation order.
    struct CountState {
        std::vector<double> squares;
        std::size_t next;
    };
    [[nodiscard]] CountState SnapshotCount() const;
    [[nodiscard]] bool RestoreCount(const CountState&);
    void ConfigureTime(double window_seconds, double interval_seconds, int capacity);
    void Push(double timestamp, double log_return);
    [[nodiscard]] double sum_squares() const;
    [[nodiscard]] double DirectSum() const;
    [[nodiscard]] int count() const noexcept { return static_cast<int>(size_); }
    [[nodiscard]] int expected_count() const noexcept { return expected_; }
    [[nodiscard]] double coverage() const;
    [[nodiscard]] bool is_valid(double min_coverage = 1.0) const;

private:
    [[nodiscard]] std::size_t Oldest() const noexcept;
    void PopOldest();

    std::vector<double> squares_;
    std::vector<double> times_;
    std::vector<double> suffix_sums_;
    std::size_t next_ = 0;
    std::size_t size_ = 0;
    std::size_t front_size_ = 0;
    double back_sum_ = 0;
    int expected_ = 0;
    double window_seconds_ = 0;
};

[[nodiscard]] double EwmaLambda(double interval_seconds, double half_life_seconds);

[[nodiscard]] double EwmaStep(double previous_variance, double log_return, double lambda);

// Average variance as the fast estimate decays toward the slow estimate.
[[nodiscard]] double AverageMeanRevertingVariance(double fast, double slow, double horizon_seconds,
                                                   double half_life_seconds);

enum class GapPolicy { Hold, Reinitialize };

class EwmaVolatility {
public:
    void Configure(double half_life_seconds, double interval_seconds, int min_observations,
                   GapPolicy gaps = GapPolicy::Reinitialize);
    void Update(double log_return);
    void OnGap();
    // New half-life. The variance already accumulated stays.
    void Retune(double half_life_seconds, double interval_seconds);
    struct State {
        double variance = 0;
        double warmup_sum = 0;
        int count = 0;
        bool ready = false;
    };
    void Restore(const State& state);
    [[nodiscard]] State Snapshot() const;
    [[nodiscard]] bool ready() const noexcept { return ready_; }
    [[nodiscard]] int count() const noexcept { return count_; }
    [[nodiscard]] double lambda() const noexcept { return lambda_; }
    [[nodiscard]] std::optional<double> sample_variance() const;
    [[nodiscard]] std::optional<double> annualized_variance(double seconds_per_year) const;

private:
    double variance_ = 0;
    double lambda_ = 0;
    double half_life_ = 0;
    double interval_ = 0;
    double warmup_sum_ = 0;
    int count_ = 0;
    int min_count_ = 0;
    GapPolicy gaps_ = GapPolicy::Reinitialize;
    bool ready_ = false;
};

struct HarModel {
    std::vector<double> beta;
    bool ready = false;
};

// features is row-major, rows * feature_count, without the intercept column.
// Empty when the design is rank-deficient or the fit is not finite.
[[nodiscard]] std::optional<HarModel> FitHar(std::span<const double> target, std::span<const double> features,
                                             int rows, int feature_count);

// Empty when the forecast variance is negative or the model is not ready.
[[nodiscard]] std::optional<double> PredictHar(const HarModel& model, std::span<const double> features);

// Completed sessions only. The open session must not be included.
struct HarSessionFeatures {
    double daily = 0;
    double weekly = 0;
    double monthly = 0;
};

[[nodiscard]] std::optional<HarSessionFeatures> HarFeaturesFromSessions(std::span<const double> completed_session_variance);

[[nodiscard]] double OvernightVariance(double previous_close_mid, double next_open_mid);

struct VolForecast {
    VolModel model = VolModel::Rolling;
    int model_version = kVolModelVersion;
    double forecast_timestamp = 0;
    double forecast_horizon = 0;
    double sampling_interval = 0;
    std::optional<double> forecast_integrated_variance;
    std::optional<double> forecast_annualized_variance;
    std::optional<double> forecast_annualized_volatility;
    int observation_count = 0;
    double data_coverage = 0;
    bool includes_overnight_risk = false;
    bool is_warmup_complete = false;
    bool is_valid = false;
    VolStatus status = VolStatus::InvalidInput;
};

// Flat forecast: today's annualized variance is held over the horizon.
// expiry <= 0 means the caller did not pass an expiry.
[[nodiscard]] VolForecast MakeVolatilityForecast(VolModel model, double timestamp, double horizon_seconds,
                                                 double sampling_interval, double annualized_variance, int observations,
                                                 double coverage, bool warmup_complete, double seconds_per_year,
                                                 const TradingCalendar* calendar = nullptr, double expiry = 0);

struct VolatilityEdge {
    double volatility_edge = 0;
    double variance_edge = 0;
    double volatility_ratio = 0;
    double variance_ratio = 0;
};

// Empty when the horizons differ or a break-even is not positive.
// A positive edge is not an instruction to open a position.
[[nodiscard]] std::optional<VolatilityEdge> CompareVolatility(double forecast_rv, double break_even_rv,
                                                              double forecast_horizon, double break_even_horizon);

struct VolScore {
    int used = 0;
    int skipped_nonpositive = 0;
    double abs_variance = 0;
    double square_variance = 0;
    double abs_volatility = 0;
    double square_volatility = 0;
    double bias_sum = 0;
    double qlike_sum = 0;
    int qlike_used = 0;
};

struct VolScoreSummary {
    std::optional<double> mae_variance;
    std::optional<double> rmse_variance;
    std::optional<double> mae_volatility;
    std::optional<double> rmse_volatility;
    std::optional<double> bias;
    std::optional<double> qlike;
    int used = 0;
    int skipped_nonpositive = 0;
};

// QLIKE is skipped unless both variances are strictly positive. No epsilon is inserted.
void AddForecastScore(VolScore& score, double forecast_variance, double actual_variance);

[[nodiscard]] VolScoreSummary SummarizeForecastScore(const VolScore& score);

// True when the training target (origin, origin + horizon] runs into the test period.
[[nodiscard]] bool TargetOverlapsTest(double origin, double horizon, double test_start);

struct SignaturePoint {
    double sampling_seconds = 0;
    double realized_variance = 0;
    std::optional<double> annualized_volatility;
    double coverage = 0;
    int observations = 0;
};

// Same [start, end] for every interval. Does not choose the smallest volatility.
[[nodiscard]] std::vector<SignaturePoint> VolatilitySignature(const PriceSampler& sampler, double start, double end,
                                                              std::span<const double> intervals, double max_quote_age,
                                                              double seconds_per_year,
                                                              const TradingCalendar* calendar = nullptr);

[[nodiscard]] std::span<const double> DefaultSamplingSeconds();

// Five minutes through 22 sessions. session_seconds scales the last three windows.
[[nodiscard]] std::vector<double> DefaultRollingWindowSeconds(double session_seconds);

[[nodiscard]] std::vector<double> DefaultHalfLifeSeconds(double session_seconds);

inline constexpr double kDefaultSessionSeconds = 8.0 * 3600.0;

}  // namespace te
