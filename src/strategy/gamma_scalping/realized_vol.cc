#include "strategy/gamma_scalping/realized_vol.hpp"

#include <Eigen/Dense>

#include "strategy/gamma_scalping/numeric.hpp"

#include <algorithm>
#include <cmath>
#include <stdexcept>

namespace te {
namespace {

constexpr double kDefaultSamples[] = {1.0, 5.0, 10.0, 30.0, 60.0, 300.0};

[[nodiscard]] bool UsableBook(const FuturesQuote& quote) noexcept {
    return Finite(quote.timestamp, quote.ask) && Pos(quote.bid) && quote.ask >= quote.bid;
}

[[nodiscard]] double Mid(const FuturesQuote& quote) noexcept { return 0.5 * (quote.bid + quote.ask); }

}  // namespace

bool TradingCalendar::Add(double open, double close) {
    if (!Finite(open, close) || !(close > open)) {
        return false;
    }
    if (!sessions_.empty() && !(open >= sessions_.back().close)) {
        return false;
    }
    sessions_.push_back(TradingSession{open, close});
    return true;
}

bool TradingCalendar::IsOpen(double time) const {
    if (!Finite(time)) {
        return false;
    }
    if (sessions_.empty()) {
        return true;
    }
    for (const TradingSession& session : sessions_) {
        if (time >= session.open && time < session.close) {
            return true;
        }
    }
    return false;
}

bool TradingCalendar::IsBetweenSessions(double time) const {
    if (sessions_.size() < 2 || !Finite(time)) {
        return false;
    }
    for (std::size_t i = 0; i + 1 < sessions_.size(); ++i) {
        if (time >= sessions_[i].close && time < sessions_[i + 1].open) {
            return true;
        }
    }
    return false;
}

bool TradingCalendar::CrossesClose(double time, double horizon) const {
    if (sessions_.empty() || !Finite(time) || !(horizon > 0.0)) {
        return false;
    }
    const double end = time + horizon;
    for (const TradingSession& session : sessions_) {
        if (time >= session.open && time < session.close && end <= session.close) {
            return false;
        }
    }
    return true;
}

bool PriceSampler::Push(const FuturesQuote& quote) {
    if (!UsableBook(quote)) {
        return false;
    }
    if (!quotes_.empty() && !(quote.timestamp > quotes_.back().timestamp)) {
        return false;
    }
    quotes_.push_back(quote);
    return true;
}

PriceSample PriceSampler::At(double time, double max_age, const TradingCalendar* calendar) const {
    PriceSample sample;
    sample.timestamp = time;
    if (!Finite(time) || !NonNeg(max_age)) {
        sample.kind = SampleKind::Missing;
        return sample;
    }
    if (calendar != nullptr && !calendar->empty() && !calendar->IsOpen(time)) {
        sample.kind = calendar->IsBetweenSessions(time) ? SampleKind::SessionBreak : SampleKind::SessionClosed;
        return sample;
    }
    const auto later = std::upper_bound(quotes_.begin(), quotes_.end(), time,
                                         [](double stamp, const FuturesQuote& quote) { return stamp < quote.timestamp; });
    if (later == quotes_.begin()) {
        sample.kind = SampleKind::Missing;
        return sample;
    }
    const FuturesQuote& quote = *std::prev(later);
    if (quote.state == QuoteState::Halt) {
        sample.kind = SampleKind::Halt;
        return sample;
    }
    if (time - quote.timestamp > max_age) {
        sample.kind = SampleKind::Missing;
        return sample;
    }
    sample.mid = Mid(quote);
    sample.kind = SampleKind::Price;
    return sample;
}

std::optional<double> LogReturn(double earlier_mid, double later_mid) {
    if (!Pos(earlier_mid, later_mid)) {
        return std::nullopt;
    }
    return IfFinite(std::log1p((later_mid - earlier_mid) / earlier_mid));
}

void CollectReturns(std::span<const PriceSample> samples, std::vector<LogReturnPoint>& out) {
    out.clear();
    bool have_previous = false;
    double previous = 0;
    for (const PriceSample& sample : samples) {
        if (!sample.mid || !Pos(*sample.mid)) {
            have_previous = false;
            continue;
        }
        if (have_previous) {
            if (const std::optional<double> value = LogReturn(previous, *sample.mid)) {
                out.push_back(LogReturnPoint{sample.timestamp, *value});
            }
        }
        previous = *sample.mid;
        have_previous = true;
    }
}

double SumSquares(std::span<const double> values) {
    double sum = 0;
    for (const double value : values) {
        sum += value * value;
    }
    return sum;
}

std::optional<ScaledVariance> AnnualizeUniform(double sum_of_squares, int count, double interval_seconds,
                                               double seconds_per_year) {
    if (!NonNeg(sum_of_squares) || count < 1 || !Pos(interval_seconds, seconds_per_year)) {
        return std::nullopt;
    }
    const double annualized = sum_of_squares * seconds_per_year / (static_cast<double>(count) * interval_seconds);
    if (!NonNeg(annualized)) {
        return std::nullopt;
    }
    return ScaledVariance{sum_of_squares, annualized, std::sqrt(annualized)};
}

std::size_t RollingVariance::Oldest() const noexcept {
    return (next_ + squares_.size() - size_) % squares_.size();
}

void RollingVariance::PopOldest() {
    // Removing by subtraction can leave a residue or erase a smaller live square.
    // Transfer the back to the front only when the front is empty. Each square
    // enters this reverse pass at most once.
    if (front_size_ == 0) {
        std::size_t index = next_;
        double sum = 0;
        for (std::size_t i = 0; i < size_; ++i) {
            index = index == 0 ? squares_.size() - 1 : index - 1;
            sum += squares_[index];
            suffix_sums_[i] = sum;
        }
        front_size_ = size_;
        back_sum_ = 0;
    }
    --front_size_;
    --size_;
}

void RollingVariance::ConfigureCount(int count) {
    ConfigureGrowingCount(count);
    squares_.resize(static_cast<std::size_t>(expected_));
    suffix_sums_.resize(squares_.size());
}

void RollingVariance::ConfigureGrowingCount(int count) {
    squares_.clear();
    times_.clear();
    suffix_sums_.clear();
    next_ = 0;
    size_ = 0;
    front_size_ = 0;
    back_sum_ = 0;
    expected_ = count > 0 ? count : 0;
    window_seconds_ = 0;
}

RollingVariance::CountState RollingVariance::SnapshotCount() const {
    if (window_seconds_ != 0) throw std::logic_error("expected a count window");
    return {{squares_.begin(), squares_.begin() + size_}, next_};
}

bool RollingVariance::RestoreCount(const CountState& state) {
    const auto capacity = static_cast<std::size_t>(expected_);
    const auto size = state.squares.size();
    if (window_seconds_ != 0 || size > capacity || state.next >= capacity ||
        (size < capacity && state.next != size) ||
        !std::ranges::all_of(state.squares, [](double value) { return NonNeg(value); })) return false;

    if (squares_.size() < capacity) {
        squares_.resize(size);
        suffix_sums_.resize(size);
    }
    std::ranges::copy(state.squares, squares_.begin());
    size_ = size;
    next_ = state.next;
    // In a count window PopOldest transfers a full ring at index zero.
    // The remaining front is [next, capacity), accumulated in reverse order.
    const auto split = next_ == 0 ? size_ : next_;
    front_size_ = size_ - split;
    double sum = 0;
    for (std::size_t i = 0; i < front_size_; ++i) {
        sum += squares_[size_ - 1 - i];
        suffix_sums_[i] = sum;
    }
    back_sum_ = 0;
    for (std::size_t i = 0; i < split; ++i) back_sum_ += squares_[i];
    return true;
}

void RollingVariance::ConfigureTime(double window_seconds, double interval_seconds, int capacity) {
    ConfigureCount(capacity);
    window_seconds_ = window_seconds;
    if (window_seconds > 0.0 && interval_seconds > 0.0) {
        times_.resize(squares_.size());
        expected_ = std::max(1, static_cast<int>(std::llround(window_seconds / interval_seconds)));
    }
}

void RollingVariance::Push(double timestamp, double log_return) {
    if (!Finite(timestamp, log_return)) return;
    if (window_seconds_ == 0 && count() < expected_ && size_ == squares_.size()) {
        // Before the first wrap, the logical cursor follows the last observed square.
        squares_.push_back(log_return * log_return);
        suffix_sums_.push_back(0);
        back_sum_ += squares_.back();
        ++size_;
        next_ = count() == expected_ ? 0 : size_;
        return;
    }
    if (squares_.empty()) return;
    if (size_ == squares_.size()) {
        PopOldest();
    }
    if (!times_.empty()) {
        while (size_ > 0 && timestamp - times_[Oldest()] > window_seconds_) {
            PopOldest();
        }
        times_[next_] = timestamp;
    }
    const double square = log_return * log_return;
    squares_[next_] = square;
    back_sum_ += square;
    next_ = (next_ + 1) % squares_.size();
    ++size_;
}

double RollingVariance::sum_squares() const {
    return front_size_ == 0 ? back_sum_ : suffix_sums_[front_size_ - 1] + back_sum_;
}

double RollingVariance::DirectSum() const {
    double sum = 0;
    if (squares_.empty() || size_ == 0) {
        return 0;
    }
    std::size_t index = Oldest();
    for (std::size_t i = 0; i < size_; ++i) {
        sum += squares_[index];
        index = (index + 1) % squares_.size();
    }
    return sum;
}

double RollingVariance::coverage() const {
    if (expected_ <= 0) {
        return 0;
    }
    return std::min(1.0, static_cast<double>(size_) / static_cast<double>(expected_));
}

bool RollingVariance::is_valid(double min_coverage) const {
    return size_ > 0 && coverage() + 1e-12 >= min_coverage && sum_squares() >= 0.0;
}

double EwmaLambda(double interval_seconds, double half_life_seconds) {
    if (!Pos(interval_seconds, half_life_seconds)) {
        return 0;
    }
    const double lambda = std::exp(-std::log(2.0) * interval_seconds / half_life_seconds);
    return Pos(lambda) && lambda < 1.0 ? lambda : 0;
}

double EwmaStep(double previous_variance, double log_return, double lambda) {
    return lambda * previous_variance + (1.0 - lambda) * log_return * log_return;
}

double AverageMeanRevertingVariance(double fast, double slow, double horizon_seconds, double half_life_seconds) {
    const double decay = std::log(2.0) * horizon_seconds / half_life_seconds;
    const double fast_weight = decay == 0 ? 1 : -std::expm1(-decay) / decay;
    return std::lerp(slow, fast, fast_weight);
}

void EwmaVolatility::Configure(double half_life_seconds, double interval_seconds, int min_observations, GapPolicy gaps) {
    half_life_ = half_life_seconds;
    interval_ = interval_seconds;
    lambda_ = EwmaLambda(interval_seconds, half_life_seconds);
    min_count_ = min_observations > 0 ? min_observations : 1;
    gaps_ = gaps;
    variance_ = 0;
    warmup_sum_ = 0;
    count_ = 0;
    ready_ = false;
}

void EwmaVolatility::Update(double log_return) {
    if (!Finite(log_return) || !(lambda_ > 0.0)) {
        return;
    }
    const double square = log_return * log_return;
    if (!ready_) {
        warmup_sum_ += square;
        ++count_;
        if (count_ >= min_count_) {
            variance_ = warmup_sum_ / static_cast<double>(count_);
            ready_ = true;
        }
        return;
    }
    variance_ = EwmaStep(variance_, log_return, lambda_);
    ++count_;
}

void EwmaVolatility::Retune(double half_life_seconds, double interval_seconds) {
    half_life_ = half_life_seconds;
    interval_ = interval_seconds;
    lambda_ = EwmaLambda(interval_seconds, half_life_seconds);
}

void EwmaVolatility::Restore(const State& state) {
    variance_ = state.variance;
    warmup_sum_ = state.warmup_sum;
    count_ = state.count;
    ready_ = state.ready;
}

EwmaVolatility::State EwmaVolatility::Snapshot() const {
    return State{variance_, warmup_sum_, count_, ready_};
}

void EwmaVolatility::OnGap() {
    if (gaps_ == GapPolicy::Hold) {
        return;
    }
    ready_ = false;
    count_ = 0;
    warmup_sum_ = 0;
    variance_ = 0;
}

std::optional<double> EwmaVolatility::sample_variance() const {
    return ready_ ? IfNonNeg(variance_) : std::nullopt;
}

std::optional<double> EwmaVolatility::annualized_variance(double seconds_per_year) const {
    const std::optional<double> sample = sample_variance();
    if (!sample || !(interval_ > 0.0) || !(seconds_per_year > 0.0)) {
        return std::nullopt;
    }
    return IfNonNeg(*sample * seconds_per_year / interval_);
}

std::optional<HarModel> FitHar(std::span<const double> target, std::span<const double> features, int rows,
                               int feature_count) {
    if (rows < 1 || feature_count < 1 || target.size() != static_cast<std::size_t>(rows) ||
        features.size() != static_cast<std::size_t>(rows) * static_cast<std::size_t>(feature_count)) {
        return std::nullopt;
    }
    const int columns = feature_count + 1;
    if (rows < columns) {
        return std::nullopt;
    }
    Eigen::MatrixXd design(rows, columns);
    Eigen::VectorXd observed(rows);
    for (int row = 0; row < rows; ++row) {
        if (!Finite(target[static_cast<std::size_t>(row)])) {
            return std::nullopt;
        }
        observed[row] = target[static_cast<std::size_t>(row)];
        design(row, 0) = 1.0;
        for (int column = 0; column < feature_count; ++column) {
            const double value = features[static_cast<std::size_t>(row * feature_count + column)];
            if (!Finite(value)) {
                return std::nullopt;
            }
            design(row, column + 1) = value;
        }
    }
    Eigen::ColPivHouseholderQR<Eigen::MatrixXd> decomposition(design);
    decomposition.setThreshold(1e-10);
    if (decomposition.rank() < columns) {
        return std::nullopt;
    }
    const Eigen::VectorXd beta = decomposition.solve(observed);
    HarModel model;
    model.beta.resize(static_cast<std::size_t>(columns));
    for (int i = 0; i < columns; ++i) {
        if (!Finite(beta[i])) {
            return std::nullopt;
        }
        model.beta[static_cast<std::size_t>(i)] = beta[i];
    }
    model.ready = true;
    return model;
}

std::optional<double> PredictHar(const HarModel& model, std::span<const double> features) {
    if (!model.ready || model.beta.size() != features.size() + 1) {
        return std::nullopt;
    }
    double forecast = model.beta[0];
    for (std::size_t i = 0; i < features.size(); ++i) {
        if (!Finite(features[i])) {
            return std::nullopt;
        }
        forecast += model.beta[i + 1] * features[i];
    }
    return IfNonNeg(forecast);
}

std::optional<HarSessionFeatures> HarFeaturesFromSessions(std::span<const double> completed_session_variance) {
    if (completed_session_variance.size() < 22) {
        return std::nullopt;
    }
    for (const double value : completed_session_variance) {
        if (!NonNeg(value)) {
            return std::nullopt;
        }
    }
    const std::size_t n = completed_session_variance.size();
    HarSessionFeatures features;
    features.daily = completed_session_variance[n - 1];
    double week = 0;
    double month = 0;
    for (std::size_t i = 0; i < 22; ++i) {
        const double value = completed_session_variance[n - 1 - i];
        month += value;
        if (i < 5) {
            week += value;
        }
    }
    features.weekly = week / 5.0;
    features.monthly = month / 22.0;
    return features;
}

double OvernightVariance(double previous_close_mid, double next_open_mid) {
    const std::optional<double> value = LogReturn(previous_close_mid, next_open_mid);
    return value ? *value * *value : 0;
}

VolForecast MakeVolatilityForecast(VolModel model, double timestamp, double horizon_seconds, double sampling_interval,
                                   double annualized_variance, int observations, double coverage, bool warmup_complete,
                                   double seconds_per_year, const TradingCalendar* calendar, double expiry) {
    VolForecast forecast;
    forecast.model = model;
    forecast.forecast_timestamp = timestamp;
    forecast.forecast_horizon = horizon_seconds;
    forecast.sampling_interval = sampling_interval;
    forecast.observation_count = observations;
    forecast.data_coverage = coverage;
    forecast.is_warmup_complete = warmup_complete;
    if (!Finite(timestamp, coverage) || !Pos(horizon_seconds, sampling_interval, seconds_per_year) ||
        (expiry > 0.0 && timestamp + horizon_seconds > expiry)) {
        forecast.status = VolStatus::InvalidInput;
        return forecast;
    }
    if (calendar != nullptr && calendar->CrossesClose(timestamp, horizon_seconds)) {
        forecast.includes_overnight_risk = true;
        forecast.status = VolStatus::IncompleteOvernight;
        return forecast;
    }
    if (!warmup_complete || observations < 1 || !(coverage > 0.0)) {
        forecast.status = VolStatus::InsufficientData;
        return forecast;
    }
    if (!NonNeg(annualized_variance)) {
        forecast.status = annualized_variance < 0.0 ? VolStatus::NegativeForecast : VolStatus::NumericalError;
        return forecast;
    }
    const double year_fraction = horizon_seconds / seconds_per_year;
    const double integrated = annualized_variance * year_fraction;
    if (!NonNeg(integrated)) {
        forecast.status = VolStatus::NumericalError;
        return forecast;
    }
    forecast.forecast_annualized_variance = annualized_variance;
    forecast.forecast_integrated_variance = integrated;
    forecast.forecast_annualized_volatility = std::sqrt(annualized_variance);
    forecast.is_valid = true;
    forecast.status = VolStatus::Valid;
    return forecast;
}

std::optional<VolatilityEdge> CompareVolatility(double forecast_rv, double break_even_rv, double forecast_horizon,
                                                double break_even_horizon) {
    if (!NonNeg(forecast_rv) || !Pos(break_even_rv, forecast_horizon) || !Finite(break_even_horizon)) {
        return std::nullopt;
    }
    const double scale = std::max(forecast_horizon, break_even_horizon);
    if (std::abs(forecast_horizon - break_even_horizon) > 1e-9 * std::max(1.0, scale)) {
        return std::nullopt;
    }
    VolatilityEdge edge;
    edge.volatility_edge = forecast_rv - break_even_rv;
    edge.variance_edge = forecast_rv * forecast_rv - break_even_rv * break_even_rv;
    edge.volatility_ratio = forecast_rv / break_even_rv;
    edge.variance_ratio = (forecast_rv * forecast_rv) / (break_even_rv * break_even_rv);
    return edge;
}

void AddForecastScore(VolScore& score, double forecast_variance, double actual_variance) {
    if (!NonNeg(forecast_variance, actual_variance)) {
        ++score.skipped_nonpositive;
        return;
    }
    const double gap = forecast_variance - actual_variance;
    score.abs_variance += std::abs(gap);
    score.square_variance += gap * gap;
    score.bias_sum += gap;
    const double forecast_vol = std::sqrt(forecast_variance);
    const double actual_vol = std::sqrt(actual_variance);
    score.abs_volatility += std::abs(forecast_vol - actual_vol);
    score.square_volatility += (forecast_vol - actual_vol) * (forecast_vol - actual_vol);
    ++score.used;
    if (forecast_variance > 0.0 && actual_variance > 0.0) {
        const double ratio = actual_variance / forecast_variance;
        score.qlike_sum += ratio - std::log(ratio) - 1.0;
        ++score.qlike_used;
    } else {
        ++score.skipped_nonpositive;
    }
}

VolScoreSummary SummarizeForecastScore(const VolScore& score) {
    VolScoreSummary summary;
    summary.used = score.used;
    summary.skipped_nonpositive = score.skipped_nonpositive;
    if (score.used < 1) {
        return summary;
    }
    const double n = static_cast<double>(score.used);
    summary.mae_variance = score.abs_variance / n;
    summary.rmse_variance = std::sqrt(score.square_variance / n);
    summary.mae_volatility = score.abs_volatility / n;
    summary.rmse_volatility = std::sqrt(score.square_volatility / n);
    summary.bias = score.bias_sum / n;
    if (score.qlike_used > 0) {
        summary.qlike = score.qlike_sum / static_cast<double>(score.qlike_used);
    }
    return summary;
}

bool TargetOverlapsTest(double origin, double horizon, double test_start) {
    return Finite(origin, test_start) && Pos(horizon) && origin + horizon > test_start;
}

std::vector<SignaturePoint> VolatilitySignature(const PriceSampler& sampler, double start, double end,
                                                std::span<const double> intervals, double max_quote_age,
                                                double seconds_per_year, const TradingCalendar* calendar) {
    std::vector<SignaturePoint> points;
    if (!Finite(start, end) || !(end > start) || !(max_quote_age >= 0.0)) {
        return points;
    }
    points.reserve(intervals.size());
    std::vector<PriceSample> samples;
    std::vector<LogReturnPoint> returns;
    for (const double interval : intervals) {
        SignaturePoint point;
        point.sampling_seconds = interval;
        if (!Pos(interval)) {
            points.push_back(point);
            continue;
        }
        samples.clear();
        const int steps = static_cast<int>(std::floor((end - start) / interval + 1e-9));
        for (int i = 0; i <= steps; ++i) {
            samples.push_back(sampler.At(start + interval * i, max_quote_age, calendar));
        }
        int priced = 0;
        for (const PriceSample& sample : samples) {
            if (sample.mid) {
                ++priced;
            }
        }
        point.observations = priced;
        point.coverage = samples.empty() ? 0.0 : static_cast<double>(priced) / static_cast<double>(samples.size());
        CollectReturns(samples, returns);
        for (const LogReturnPoint& point_return : returns) {
            point.realized_variance += point_return.value * point_return.value;
        }
        if (priced == static_cast<int>(samples.size()) && !returns.empty()) {
            if (const std::optional<ScaledVariance> scaled = AnnualizeUniform(
                    point.realized_variance, static_cast<int>(returns.size()), interval, seconds_per_year)) {
                point.annualized_volatility = scaled->volatility;
            }
        }
        points.push_back(point);
    }
    return points;
}

std::span<const double> DefaultSamplingSeconds() { return kDefaultSamples; }

std::vector<double> DefaultRollingWindowSeconds(double session_seconds) {
    std::vector<double> windows = {5.0 * 60.0, 15.0 * 60.0, 30.0 * 60.0, 3600.0, 4.0 * 3600.0};
    if (Pos(session_seconds)) {
        windows.push_back(session_seconds);
        windows.push_back(5.0 * session_seconds);
        windows.push_back(22.0 * session_seconds);
    }
    return windows;
}

std::vector<double> DefaultHalfLifeSeconds(double session_seconds) {
    std::vector<double> lives = {5.0 * 60.0, 15.0 * 60.0, 3600.0, 4.0 * 3600.0};
    if (Pos(session_seconds)) {
        lives.push_back(session_seconds);
    }
    return lives;
}

}  // namespace te
