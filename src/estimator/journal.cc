#include "estimator/journal.hpp"
#include "estimator/model.hpp"

#include <algorithm>
#include <cmath>
#include <deque>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <limits>
#include <locale>
#include <map>
#include <set>
#include <sstream>
#include <utility>

namespace te {
namespace {

constexpr std::uint64_t kSecond = 1'000'000'000;
using Status = std::expected<void, std::string>;

bool SafeText(const std::string& value) {
    return value.find_first_of("\t\r\n") == std::string::npos && value.find('\0') == std::string::npos;
}


std::string Json(const std::string& value) {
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

void Number(std::ostream& out, std::optional<double> value) {
    if (value && std::isfinite(*value)) out << *value;
}

std::optional<double> Age(std::uint64_t now, std::optional<std::uint64_t> stamp) {
    if (!stamp || *stamp > now) return {};
    return static_cast<double>(now - *stamp) / 1'000'000.0;
}

bool Nonnegative(std::optional<double> value) {
    return value && std::isfinite(*value) && *value >= 0;
}


struct Seen {
    EstimatorObservation observation;
    std::uint64_t id = 0, time = 0;
};

struct InstrumentState {
    EstimatorInstrument instrument;
    Seen latest;
    std::vector<IvEstimator> models;
    bool metadata_written = false;
};

struct Pending {
    std::uint64_t id, target;
    std::string option_id;
    double predicted, baseline;
};

}  // namespace


struct EstimatorJournal::Impl {
    EstimatorSettings settings;
    std::filesystem::path directory;
    std::ofstream instruments, observations, forecasts, scores;
    std::map<std::string, InstrumentState> states;
    std::map<std::uint64_t, std::vector<Pending>> pending;
    std::optional<std::uint64_t> last_sample, last_forecast;
    std::uint64_t observation_id = 0, forecast_id = 0;
    bool begun = false, finished = false;
    std::string failure;

    Status Fail(std::string message) {
        if (failure.empty()) failure = std::move(message);
        return std::unexpected(failure);
    }
    Status Check() {
        if (!failure.empty()) return std::unexpected(failure);
        if (!instruments || !observations || !forecasts || !scores)
            return Fail("cannot write estimator journal in " + directory.string());
        return {};
    }
    std::string ObservationStatus(const EstimatorObservation& row, std::uint64_t now) const {
        if (row.status != "ok") return row.status;
        if (row.instrument.expiry_ns && now >= row.instrument.expiry_ns) return "expired";
        if (row.valid_until_ns && now >= row.valid_until_ns) return "session_closed";
        if (!Nonnegative(row.iv_bid) || !Nonnegative(row.iv_mid) || !Nonnegative(row.iv_ask) ||
            *row.iv_bid > *row.iv_mid || *row.iv_mid > *row.iv_ask)
            return "invalid_iv";
        const auto max_age = static_cast<std::uint64_t>(settings.max_quote_age_seconds) * kSecond;
        if (!row.option_quote_ns || !row.underlying_quote_ns || *row.option_quote_ns > now ||
            *row.underlying_quote_ns > now) return "missing_quote_time";
        if (now - *row.option_quote_ns > max_age || now - *row.underlying_quote_ns > max_age)
            return "stale_quote";
        return "ok";
    }
    void WriteObservation(const Seen& seen) {
        const auto& row = seen.observation;
        observations << seen.id << '\t' << seen.time << '\t' << row.instrument.option_id << '\t' << row.instrument.underlying_id << '\t';
        for (const auto value : {row.option_bid, row.option_ask, row.forward_mid, row.time_to_expiry,
                                 row.iv_bid, row.iv_mid, row.iv_ask}) {
            Number(observations, value);
            observations << '\t';
        }
        Number(observations, Age(seen.time, row.option_quote_ns));
        observations << '\t';
        Number(observations, Age(seen.time, row.underlying_quote_ns));
        observations << '\t' << row.valid_until_ns << '\t' << row.status << '\n';
    }
    void WriteScore(std::uint64_t id, const Seen* actual, std::optional<double> predicted,
                    std::optional<double> baseline, const std::string& status) {
        scores << id << '\t';
        if (actual) scores << actual->id;
        scores << '\t';
        const auto value = actual && status == "scored" ? actual->observation.iv_mid : std::nullopt;
        Number(scores, value);
        scores << '\t';
        if (value && predicted) scores << *predicted - *value;
        scores << '\t';
        if (value && predicted) scores << std::abs(*predicted - *value);
        scores << '\t';
        Number(scores, baseline);
        scores << '\t';
        if (value && baseline) scores << std::abs(*baseline - *value);
        scores << '\t' << status << '\n';
    }
    void Settle(std::uint64_t now, bool inclusive) {
        auto end = inclusive ? pending.upper_bound(now) : pending.lower_bound(now);
        for (auto it = pending.begin(); it != end; ++it) {
            for (const auto& forecast : it->second) {
                const auto& state = states.at(forecast.option_id);
                const auto& latest = state.latest;
                const auto max_age = static_cast<std::uint64_t>(settings.max_quote_age_seconds) * kSecond;
                std::string status = "missing_target_quote";
                if (state.instrument.expiry_ns && forecast.target >= state.instrument.expiry_ns) {
                    status = "expired_before_target";
                } else if (latest.observation.valid_until_ns && forecast.target >= latest.observation.valid_until_ns) {
                    status = "session_closed";
                } else if (latest.id && latest.time <= forecast.target && forecast.target - latest.time <= max_age &&
                           latest.observation.status == "ok" &&
                           ObservationStatus(latest.observation, forecast.target) == "ok") {
                    status = "scored";
                }
                WriteScore(forecast.id, latest.id && latest.time <= forecast.target ? &latest : nullptr,
                           forecast.predicted, forecast.baseline, status);
            }
        }
        pending.erase(pending.begin(), end);
    }
    void WriteInstrument(InstrumentState& state) {
        if (state.metadata_written) return;
        const auto& instrument = state.instrument;
        instruments << instrument.option_id << '\t' << instrument.symbol << '\t' << instrument.underlying_id
                    << '\t' << instrument.expiry << '\t' << instrument.strike << '\t' << instrument.right
                    << '\t' << instrument.expiry_ns << '\n';
        state.metadata_written = true;
    }
    Status Ingest(std::uint64_t now, EstimatorObservation row) {
        auto& instrument = row.instrument;
        auto [it, inserted] = states.try_emplace(instrument.option_id);
        auto& state = it->second;
        if (inserted) {
            state.instrument = instrument;
            for (const auto& config : settings.models) state.models.emplace_back(config);
        } else if (state.instrument.symbol != instrument.symbol ||
                   (!state.instrument.underlying_id.empty() && !instrument.underlying_id.empty() &&
                    state.instrument.underlying_id != instrument.underlying_id) ||
                   state.instrument.expiry != instrument.expiry || state.instrument.strike != instrument.strike ||
                   state.instrument.right != instrument.right || state.instrument.expiry_ns != instrument.expiry_ns) {
            return Fail("estimator instrument metadata changed: " + instrument.option_id);
        }
        if (state.instrument.underlying_id.empty()) state.instrument.underlying_id = instrument.underlying_id;
        if (instrument.underlying_id.empty()) instrument.underlying_id = state.instrument.underlying_id;
        if (!state.instrument.underlying_id.empty()) WriteInstrument(state);
        row.status = ObservationStatus(row, now);
        state.latest = Seen{.observation = std::move(row), .id = ++observation_id, .time = now};
        WriteObservation(state.latest);
        for (auto& model : state.models) {
            if (state.latest.observation.status == "ok") {
                if (!model.Observe(now, *state.latest.observation.iv_mid))
                    return Fail("estimator rejected observation: " + state.instrument.option_id);
            } else model.Reset();
        }
        return {};
    }
    Status Predict(std::uint64_t now) {
        for (const auto& [id, state] : states) {
            const auto& origin = state.latest;
            if (origin.time != now || origin.observation.status == "missing_instrument" ||
                (state.instrument.expiry_ns && now >= state.instrument.expiry_ns)) continue;
            for (const auto& model : state.models) {
                for (const int horizon : settings.horizons_seconds) {
                    const auto delta = static_cast<std::uint64_t>(horizon) * kSecond;
                    if (now > std::numeric_limits<std::uint64_t>::max() - delta)
                        return Fail("estimator forecast timestamp overflow");
                    const auto target = now + delta;
                    auto prediction = model.Forecast();
                    std::string status = prediction ? "ok" : "warmup";
                    if (origin.observation.status != "ok") status = "invalid_observation";
                    else if (state.instrument.expiry_ns && target >= state.instrument.expiry_ns) status = "expired_before_target";
                    if (status != "ok") prediction.reset();
                    const auto next_id = ++forecast_id;
                    forecasts << next_id << '\t' << id << '\t' << model.settings().id << "\t1\t" << now << '\t'
                              << target << '\t' << horizon << '\t' << origin.id << '\t';
                    Number(forecasts, prediction);
                    forecasts << '\t' << status << '\n';
                    const auto baseline = origin.observation.status == "ok" ? origin.observation.iv_mid : std::nullopt;
                    if (prediction) {
                        pending[target].push_back(Pending{next_id, target, id, *prediction, *baseline});
                    } else {
                        WriteScore(next_id, nullptr, {}, baseline,
                                   status == "warmup" ? "model_not_ready" : status);
                    }
                }
            }
        }
        return {};
    }
};

EstimatorJournal::EstimatorJournal() : impl_(std::make_unique<Impl>()) {}
EstimatorJournal::~EstimatorJournal() = default;

Status EstimatorJournal::Begin(const std::string& directory, const EstimatorSettings& settings, const std::string& provenance) {
    auto& out = *impl_;
    if (out.begun) return out.Fail("estimator journal already begun");
    if (auto status = ValidateEstimatorSettings(settings); !status) return status;
    out.directory = directory;
    out.settings = settings;
    try {
        std::filesystem::create_directories(out.directory);
        for (const auto* name : {"instruments.tsv", "observations.tsv", "forecasts.tsv", "scores.tsv", "manifest.json"}) {
            if (std::filesystem::exists(out.directory / name))
                return out.Fail("estimator journal already exists: " + (out.directory / name).string());
        }
        for (const auto& [name, stream] : {std::pair{"instruments.tsv", &out.instruments},
                                          {"observations.tsv", &out.observations},
                                          {"forecasts.tsv", &out.forecasts}, {"scores.tsv", &out.scores}}) {
            stream->open(out.directory / name, std::ios::out);
            stream->imbue(std::locale::classic());
            *stream << std::setprecision(17);
        }
        if (auto status = out.Check(); !status) return status;
        out.instruments << "option_id\tsymbol\tunderlying_id\texpiry\tstrike\tright\texpiry_ns\n";
        out.observations << "observation_id\tts_ns\toption_id\tunderlying_id\toption_bid\toption_ask\tforward_mid\ttime_to_expiry"
                            "\tiv_bid\tiv_mid\tiv_ask\toption_quote_age_ms\tunderlying_quote_age_ms\tvalid_until_ns\tstatus\n";
        out.forecasts << "forecast_id\toption_id\testimator_id\tmodel_revision\torigin_ts_ns\ttarget_ts_ns"
                         "\thorizon_seconds\torigin_observation_id\tpredicted_iv\tstatus\n";
        out.scores << "forecast_id\ttarget_observation_id\tactual_iv\terror_iv\tabs_error_iv"
                      "\tbaseline_predicted_iv\tbaseline_abs_error_iv\tscore_status\n";
        std::ofstream manifest(out.directory / "manifest.json");
        manifest << "{\n  \"schema_version\": 1,\n  \"target\": \"same_option_future_iv\",\n"
                    "  \"forecast_shape\": \"flat_iv_level\",\n"
                    "  \"iv_units\": \"fraction\",\n  \"timestamp_units\": \"unix_nanoseconds\",\n"
                    "  \"horizon_clock\": \"calendar_seconds\",\n"
                    "  \"target_matching\": \"latest observation at or before target; sample and both quote ages bounded\",\n"
                    "  \"invalid_observation_policy\": \"reset model warmup; do not reuse previous valid quote\",\n"
                 << "  \"sample_seconds\": " << settings.sample_seconds << ",\n  \"forecast_seconds\": " << settings.forecast_seconds
                 << ",\n  \"max_quote_age_seconds\": " << settings.max_quote_age_seconds << ",\n  \"horizons_seconds\": [";
        for (std::size_t i = 0; i < settings.horizons_seconds.size(); ++i) {
            if (i) manifest << ", ";
            manifest << settings.horizons_seconds[i];
        }
        manifest << "],\n  \"models\": [";
        for (std::size_t i = 0; i < settings.models.size(); ++i) {
            if (i) manifest << ',';
            const auto& model = settings.models[i];
            manifest << "\n    {\"id\": " << Json(model.id) << ", \"kind\": " << Json(model.kind)
                     << ", \"model_revision\": 1, \"window_seconds\": " << model.window_seconds
                     << ", \"half_life_seconds\": " << model.half_life_seconds
                     << ", \"min_observations\": " << model.min_observations << '}';
        }
        manifest << "\n  ],\n  \"provenance\": " << Json(provenance) << "\n}\n";
        manifest.close();
        if (!manifest) return out.Fail("cannot write estimator manifest: " + (out.directory / "manifest.json").string());
        out.begun = true;
        return out.Check();
    } catch (const std::filesystem::filesystem_error& error) {
        return out.Fail("estimator journal: " + std::string(error.what()));
    }
}

Status EstimatorJournal::OnSample(std::uint64_t now_ns, std::span<const EstimatorObservation> observations) {
    auto& out = *impl_;
    if (!out.begun || out.finished) return out.Fail("estimator journal is not open");
    if (auto status = out.Check(); !status) return status;
    if (out.last_sample && now_ns <= *out.last_sample) return out.Fail("estimator sample timestamps must increase");
    std::map<std::string, EstimatorObservation> ordered;
    for (const auto& row : observations) {
        const auto& instrument = row.instrument;
        if (instrument.option_id.empty() || !SafeText(instrument.option_id) || !SafeText(instrument.symbol) ||
            !SafeText(instrument.underlying_id) || !SafeText(row.status) || row.status.empty() ||
            !std::isfinite(instrument.strike) || instrument.strike <= 0 || (instrument.right != 'C' && instrument.right != 'P'))
            return out.Fail("invalid estimator instrument metadata or observation status");
        if (!ordered.emplace(instrument.option_id, row).second)
            return out.Fail("duplicate estimator observation: " + instrument.option_id);
    }
    // Crossed targets must be scored before ingesting the later snapshot.
    out.Settle(now_ns, false);
    for (const auto& [id, state] : out.states) {
        if (!ordered.contains(id) && state.latest.observation.status != "missing_instrument") {
            EstimatorObservation missing;
            missing.instrument = state.instrument;
            missing.status = "missing_instrument";
            ordered.emplace(id, std::move(missing));
        }
    }
    for (auto& [id, row] : ordered) {
        if (auto status = out.Ingest(now_ns, std::move(row)); !status) return status;
    }
    out.Settle(now_ns, true);
    if (!out.last_forecast || now_ns - *out.last_forecast >= static_cast<std::uint64_t>(out.settings.forecast_seconds) * kSecond) {
        if (auto status = out.Predict(now_ns); !status) return status;
        out.last_forecast = now_ns;
    }
    out.last_sample = now_ns;
    return out.Check();
}

Status EstimatorJournal::Finish(std::uint64_t now_ns) {
    auto& out = *impl_;
    if (!out.begun) return out.Fail("estimator journal was not begun");
    if (out.finished) return out.failure.empty() ? Status{} : Status{std::unexpected(out.failure)};
    if (out.last_sample && now_ns < *out.last_sample) return out.Fail("estimator finish precedes last sample");
    out.Settle(now_ns, true);
    for (const auto& [target, forecasts] : out.pending) {
        for (const auto& forecast : forecasts)
            out.WriteScore(forecast.id, nullptr, forecast.predicted, forecast.baseline, "unfinished_horizon");
    }
    out.pending.clear();
    for (auto& [id, state] : out.states) out.WriteInstrument(state);
    for (auto* stream : {&out.instruments, &out.observations, &out.forecasts, &out.scores}) stream->close();
    out.finished = true;
    return out.Check();
}

}  // namespace te
