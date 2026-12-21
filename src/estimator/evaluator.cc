#include "estimator/evaluator.hpp"

#include "common/time.hpp"
#include "estimator/checkpoint.hpp"
#include "estimator/journal.hpp"
#include "estimator/rv_journal.hpp"

#include <cmath>
#include <utility>

namespace te::estimator {
namespace {

std::string_view Name(ForecastError error) {
    using enum ForecastError;
    switch (error) {
        case Warmup: return "warmup";
        case MissingData: return "missing_data";
        case Stale: return "stale";
        case UnsupportedHorizon: return "unsupported_horizon";
        case UnsupportedOrigin: return "unsupported_origin";
        case NumericalError: return "numerical_error";
        case OutsideTrainingScope: return "outside_training_scope";
        case PreTrainingCutoff: return "pre_training_cutoff";
        case MissingCoefficients: return "missing_coefficients";
    }
    return "unknown_error";
}

template<class Prediction>
std::pair<std::string_view, std::optional<double>> Scalar(const ForecastResult<Prediction>& result) {
    if (!result.prediction) return {Name(result.prediction.error()), {}};
    double value;
    if constexpr (std::same_as<Prediction, IvPrediction>) value = result.prediction->iv;
    else value = result.prediction->variance;
    return {std::isfinite(value) && value >= 0 ? "ok" : "numerical_error", value};
}

template<class Prediction>
Evaluation Check(std::uint64_t request, std::uint64_t target, ForecastResult<Prediction> result,
                 std::string_view restriction) {
    const auto [model_status, value] = Scalar(result);
    // A held or out-of-sync state cannot be scored against another interval.
    if (restriction.empty() && value && (result.now.ns != request || result.last_observation != Timestamp{request} ||
        result.origin != Timestamp{request} || result.target != Timestamp{target}))
        restriction = "interval_mismatch";
    Evaluation evaluation{request, target, result.last_observation, result.origin, result.target, value, model_status,
                          !restriction.empty() ? restriction : model_status == "ok" ? "accepted" : "model_refusal",
                          restriction.empty() ? model_status : restriction, {}};
    evaluation.members.reserve(result.members.size());
    for (auto& [id, member] : result.members) {
        const auto [status, prediction] = Scalar(member);
        evaluation.members.push_back({std::move(id), member.now, member.last_observation, member.origin,
                                      member.target, status, prediction});
    }
    return evaluation;
}

}  // namespace

void Evaluator::Checkpoint(checkpoint::Archive& archive, std::optional<std::uint64_t> last_sample,
                           int forecast_seconds) {
    archive.Field("last_request_ns", request_);
    archive.Require(request_.has_value() == last_sample.has_value() &&
        (!request_ || (*request_ <= *last_sample && *last_sample <= archive.Time() &&
                       *last_sample - *request_ < forecast_seconds * kNanosecondsPerSecond)),
        "invalid journal request time");
}

void RvTargets::Pending::Checkpoint(checkpoint::Archive& archive) {
    archive.Field("id", id);
    archive.Field("interval_variance", interval_variance);
    archive.Field("predicted", predicted);
}

void RvTargets::Checkpoint(checkpoint::Archive& archive) {
    if (archive.Loading() && !archive.Has("rv_targets_version")) {
        long double variance = 0;
        archive.Field("variance", variance);
        archive.Require(variance >= 0, "invalid RV target variance");
        archive.Require(archive.ArraySize("pending") == 0,
                        "legacy RV checkpoint with open forecasts lacks interval sums; replay from the start");
        pending_.clear();
        return;
    }
    archive.Match("rv_targets_version", 2);
    archive.Field("pending", pending_);
    for (const auto& [target, forecasts] : pending_) {
        archive.Require(target > archive.Time() && !forecasts.empty(), "invalid pending RV target");
        for (const auto& forecast : forecasts)
            archive.Require(forecast.interval_variance >= 0 && forecast.predicted >= 0,
                            "invalid pending RV forecast");
    }
}

bool Evaluator::Due(std::uint64_t now, int forecast_seconds) {
    if (request_ && (now <= *request_ || now - *request_ < forecast_seconds * kNanosecondsPerSecond)) return false;
    request_ = now;
    return true;
}

Evaluation Evaluator::Request(const IvView& model, int seconds, const EstimatorObservation& row) const {
    const auto now = request_.value();
    const auto target = now + seconds * kNanosecondsPerSecond;
    std::string_view restriction;
    if (row.status != "ok") restriction = "invalid_observation";
    else if (row.instrument.expiry_ns && target >= row.instrument.expiry_ns) restriction = "expired_before_target";
    return Check(now, target, model.Forecast(std::chrono::seconds{seconds}), restriction);
}

Evaluation Evaluator::Request(const RvView& model, int seconds, const te::RvObservation& row,
                              const EstimatorModelSettings& settings, bool valid, bool has_return) const {
    return Request(model, seconds, row, std::span(&settings, 1), valid, has_return);
}

Evaluation Evaluator::Request(const RvView& model, int seconds, const te::RvObservation& row,
                              std::span<const EstimatorModelSettings> models, bool valid, bool has_return) const {
    const auto now = request_.value();
    const auto target = now + seconds * kNanosecondsPerSecond;
    // Keep legacy coverage statuses, including the first price after a gap.
    std::string_view restriction;
    if (target >= row.last_trade_ns) restriction = "expired_before_target";
    else if (target >= row.valid_until_ns) restriction = "session_closed_before_target";
    else if (!valid) restriction = "invalid_observation";
    else if (!has_return) restriction = "warmup";
    for (const auto& settings : models) {
        if (!settings.training) continue;
        if (settings.training->future_id != row.future_id) {
            restriction = "outside_training_scope";
            break;
        }
        if (now < settings.training->until_ns) restriction = "pre_training_cutoff";
    }
    const auto start = std::chrono::steady_clock::now();
    auto result = model.Forecast(std::chrono::seconds{seconds});
    const auto elapsed = std::chrono::steady_clock::now() - start;
    auto evaluation = Check(now, target, std::move(result), restriction);
    evaluation.compute_time = std::chrono::duration_cast<Duration>(elapsed);
    return evaluation;
}

std::expected<Fact, std::string_view> Evaluator::MatchIv(
    const EstimatorObservation& row, std::uint64_t observation_id, std::uint64_t time,
    std::uint64_t target, std::uint64_t available, int max_quote_age_seconds) {
    if (row.instrument.expiry_ns && target >= row.instrument.expiry_ns)
        return std::unexpected("expired_before_target");
    if (row.valid_until_ns && target >= row.valid_until_ns) return std::unexpected("session_closed");
    const auto max_age = max_quote_age_seconds * kNanosecondsPerSecond;
    const auto fresh = [&](std::optional<std::uint64_t> quote) {
        return quote && *quote <= time && target - *quote <= max_age;
    };
    if (!observation_id || time > target || available < target || row.status != "ok" ||
        !row.iv_mid || !fresh(row.option_quote_ns) || !fresh(row.underlying_quote_ns))
        return std::unexpected("missing_target_quote");
    return Fact{observation_id, time, available, *row.iv_mid};
}

}  // namespace te::estimator
