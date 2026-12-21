#pragma once

#include "common/time.hpp"
#include "estimator/checkpoint.hpp"
#include "estimator/evaluator.hpp"
#include "estimator/settings.hpp"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <iomanip>
#include <limits>
#include <optional>
#include <set>
#include <ostream>
#include <sstream>
#include <string>

namespace te::journal_io {

inline bool SafeText(const std::string& value) {
    return value.find_first_of("\t\r\n") == std::string::npos && value.find('\0') == std::string::npos;
}

inline std::string Json(const std::string& value) {
    std::ostringstream out;
    out << '"';
    for (const unsigned char c : value) {
        if (c == '"' || c == '\\') out << '\\' << c;
        else if (c < 0x20) out << "\\u" << std::hex << std::setw(4) << std::setfill('0') << static_cast<unsigned>(c);
        else out << c;
    }
    out << '"';
    return out.str();
}

inline void Number(std::ostream& out, std::optional<double> value) {
    if (value && std::isfinite(*value)) out << *value;
}

inline std::size_t OutputCount(const EstimatorSettings& settings) {
    return settings.ensemble ? 1 : settings.models.size();
}

inline const std::string& OutputId(const EstimatorSettings& settings, std::size_t index) {
    return settings.ensemble ? settings.ensemble->id : settings.models[index].id;
}

template<class Parameters>
void WriteModels(std::ostream& out, const EstimatorSettings& settings, Parameters parameters) {
    out << "\"models\": [";
    if (settings.ensemble) {
        out << "\n    {\"id\": " << Json(settings.ensemble->id)
            << ", \"kind\": \"ensemble\", \"model_revision\": 1, \"aggregation\": \"weighted_mean\""
               ", \"availability\": \"require_all\", \"members\": [";
    }
    const char* separator = "";
    for (const auto& model : settings.models) {
        out << separator << "\n    {\"id\": " << Json(model.id) << ", \"kind\": " << Json(model.kind)
            << ", \"model_revision\": 1";
        if (settings.ensemble) out << ", \"weight\": " << settings.ensemble->weights.at(model.id);
        parameters(model);
        out << '}';
        separator = ",";
    }
    if (settings.ensemble) out << "\n    ]}";
    out << "\n  ]";
}

inline constexpr auto kMemberColumns =
    "forecast_id\tmember_id\tweight\trequest_ts_ns\tmodel_now_ts_ns\tlast_observation_ts_ns"
    "\tmodel_origin_ts_ns\tmodel_target_ts_ns\tmodel_status\tmodel_prediction\n";

// Only new requests produce diagnostics. Replayed pending forecasts already
// have their member rows in the segment where the ensemble ran.
inline bool WriteMembers(std::ostream& out, std::uint64_t id, const EnsembleSettings& ensemble,
                         const estimator::Evaluation& result) {
    if (result.members.size() != ensemble.weights.size()) return false;
    for (const auto& member : result.members) {
        const auto weight = ensemble.weights.find(member.id);
        if (weight == ensemble.weights.end()) return false;
        out << id << '\t' << member.id << '\t' << weight->second << '\t' << result.request << '\t' << member.now.ns;
        for (const auto stamp : {member.last, member.origin, member.target}) {
            out << '\t';
            if (stamp) out << stamp->ns;
        }
        out << '\t' << member.status << '\t';
        Number(out, member.value);
        out << '\n';
    }
    return true;
}

inline std::optional<double> Age(std::uint64_t now, std::optional<std::uint64_t> stamp) {
    if (!stamp || *stamp > now) return {};
    return static_cast<double>(now - *stamp) / 1'000'000.0;
}

template<class View>
class Bindings {
public:
    struct Entry {
        const View& model;
        estimator::ReadSourceTimes times;
    };

    bool Bind(const std::string& id, const View& model, estimator::ReadSourceTimes times) {
        if (id.empty() || !times || entries_.contains(id) || !models_.insert(&model).second) return false;
        entries_.emplace(id, Entry{model, std::move(times)});
        return true;
    }

    bool empty() const { return entries_.empty(); }
    std::size_t size() const { return entries_.size(); }
    bool contains(const std::string& id) const { return entries_.contains(id); }
    const Entry& at(const std::string& id) const { return entries_.at(id); }

private:
    std::map<std::string, Entry> entries_;
    std::set<const View*> models_;
};

inline std::optional<estimator::Timestamp> Stamp(std::optional<std::uint64_t> time) {
    if (!time) return {};
    return estimator::Timestamp{*time};
}

inline constexpr auto kEvaluationColumns =
    "\trequest_ts_ns\tlast_observation_ts_ns\tmodel_origin_ts_ns\tmodel_target_ts_ns"
    "\tobservation_age_ns\toption_quote_age_ns\tfuture_quote_age_ns"
    "\tmodel_status\tconsumer_status\tmodel_prediction\n";

inline void WriteEvaluation(std::ostream& out, const estimator::Evaluation& result,
                            const estimator::SourceTimes& source) {
    out << '\t' << result.request;
    for (const auto stamp : {result.last, result.origin, result.model_target}) {
        out << '\t';
        if (stamp) out << stamp->ns;
    }
    const auto age = [&](std::optional<estimator::Timestamp> stamp) {
        out << '\t';
        if (stamp && stamp->ns <= result.request) out << result.request - stamp->ns;
    };
    age(result.last);
    const bool match = result.last && source.observation == result.last;
    age(match ? source.option_quote : std::nullopt);
    age(match ? source.future_quote : std::nullopt);
    out << '\t' << result.model_status << '\t' << result.consumer_status << '\t';
    Number(out, result.value);
    out << '\n';
}

inline void WriteForecast(std::ostream& out, std::uint64_t id, const std::string& instrument,
                          const std::string& model, int horizon, std::uint64_t observation,
                          const estimator::Evaluation& result, const estimator::SourceTimes& times) {
    out << id << '\t' << instrument << '\t' << model << "\t1\t" << result.request << '\t'
        << result.target << '\t' << horizon << '\t' << observation << '\t';
    Number(out, result.Issued());
    out << '\t' << result.status;
    if (result.compute_time) out << '\t' << result.compute_time->count();
    WriteEvaluation(out, result, times);
}

// Only issued forecasts can be outstanding. Their timestamps and statuses
// follow from Evaluator's acceptance checks. Never query the model on replay.
struct Issued {
    std::string instrument;
    std::uint64_t observation, time, target;
    double predicted;
    estimator::SourceTimes times;
    std::optional<estimator::Duration> compute_time;

    void Write(checkpoint::Archive& archive, std::ostream& out, std::uint64_t id,
               const EstimatorSettings& settings, std::uint64_t last_sample) const {
        const auto horizon = std::ranges::find_if(settings.horizons_seconds, [&](int seconds) {
            return target - time == seconds * kNanosecondsPerSecond;
        });
        archive.Require(time <= last_sample && target > last_sample && predicted >= 0 &&
                        horizon != settings.horizons_seconds.end(), "invalid pending forecast");
        const estimator::Timestamp origin{time};
        archive.Require(times.observation <= origin && times.option_quote <= origin && times.future_quote <= origin,
                        "pending forecast has future source data");
        const estimator::Evaluation result{time, target, origin, origin, estimator::Timestamp{target},
                                           predicted, "ok", "accepted", "ok", compute_time};
        WriteForecast(out, id, instrument, OutputId(settings, 0), *horizon, observation, result, times);
    }
};

inline void CheckpointTimes(checkpoint::Archive& archive, estimator::SourceTimes& times) {
    archive.Field("source_observation", times.observation);
    archive.Field("source_option", times.option_quote);
    archive.Field("source_future", times.future_quote);
}

inline void CheckpointClock(checkpoint::Archive& archive, const EstimatorSettings& settings,
                            std::optional<std::uint64_t>& sample, estimator::Evaluator& evaluator,
                            std::uint64_t& observation, std::uint64_t& forecast) {
    archive.Require(OutputCount(settings) == 1 && (!archive.Loading() || !sample),
                    "expected one bound model and a fresh journal on restore");
    archive.Field("last_sample_ns", sample);
    evaluator.Checkpoint(archive, sample, settings.forecast_seconds);
    archive.Field("observation_id", observation);
    archive.Field("forecast_id", forecast);
    archive.Require(sample && observation < std::numeric_limits<std::uint64_t>::max() &&
                    forecast < std::numeric_limits<std::uint64_t>::max(), "invalid journal counters");
}

inline void WriteFactTime(std::ostream& out, const std::optional<estimator::Fact>& fact) {
    out << '\t';
    if (fact) out << fact->time;
    out << '\t';
    if (fact) out << fact->available;
    out << '\n';
}

}  // namespace te::journal_io
