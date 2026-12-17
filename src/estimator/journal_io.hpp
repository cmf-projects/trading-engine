#pragma once

#include "estimator/evaluator.hpp"

#include <cmath>
#include <cstdint>
#include <iomanip>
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

inline void WriteFactTime(std::ostream& out, const std::optional<estimator::Fact>& fact) {
    out << '\t';
    if (fact) out << fact->time;
    out << '\t';
    if (fact) out << fact->available;
    out << '\n';
}

}  // namespace te::journal_io
