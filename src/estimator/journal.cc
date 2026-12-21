#include "estimator/journal.hpp"
#include "estimator/journal_io.hpp"
#include "estimator/model.hpp"

#include <algorithm>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <limits>
#include <locale>
#include <map>
#include <ranges>
#include <utility>

namespace te {
namespace {

constexpr std::uint64_t kSecond = 1'000'000'000;
using Status = std::expected<void, std::string>;

using journal_io::Age;
using journal_io::Json;
using journal_io::Number;
using journal_io::SafeText;

bool Nonnegative(std::optional<double> value) {
    return value && std::isfinite(*value) && *value >= 0;
}

bool ValidMetadata(const EstimatorObservation& row) {
    const auto& instrument = row.instrument;
    return !instrument.option_id.empty() && SafeText(instrument.option_id) && SafeText(instrument.symbol) &&
           SafeText(instrument.underlying_id) && std::isfinite(instrument.strike) && instrument.strike > 0 &&
           (instrument.right == 'C' || instrument.right == 'P') && !row.status.empty() && SafeText(row.status);
}

struct Seen {
    EstimatorObservation observation;
    std::uint64_t id = 0, time = 0;

    void Checkpoint(checkpoint::Archive& archive) {
        archive.Field("id", id);
        archive.Field("time", time);
        auto& row = observation;
        auto& instrument = row.instrument;
        archive.Field("option_id", instrument.option_id);
        archive.Field("symbol", instrument.symbol);
        archive.Field("underlying_id", instrument.underlying_id);
        archive.Field("expiry", instrument.expiry);
        archive.Field("strike", instrument.strike);
        archive.Field("right", instrument.right);
        archive.Field("expiry_ns", instrument.expiry_ns);
        archive.Field("option_bid", row.option_bid);
        archive.Field("option_ask", row.option_ask);
        archive.Field("forward_mid", row.forward_mid);
        archive.Field("time_to_expiry", row.time_to_expiry);
        archive.Field("iv_bid", row.iv_bid);
        archive.Field("iv_mid", row.iv_mid);
        archive.Field("iv_ask", row.iv_ask);
        archive.Field("option_quote_ns", row.option_quote_ns);
        archive.Field("underlying_quote_ns", row.underlying_quote_ns);
        archive.Field("valid_until_ns", row.valid_until_ns);
        archive.Field("status", row.status);
        archive.Require(id && time <= archive.Time() && ValidMetadata(row), "invalid IV observation");
    }
};

struct Origin {
    Seen seen;
    estimator::SourceTimes times;
    std::size_t references = 0;

    void Checkpoint(checkpoint::Archive& archive) {
        archive.Field("seen", seen);
        journal_io::CheckpointTimes(archive, times);
    }
};

struct InstrumentState {
    EstimatorInstrument instrument;
    Seen latest;
    std::vector<std::unique_ptr<estimator::IvView>> models;
    bool metadata_written = false;

    void Checkpoint(checkpoint::Archive& archive) {
        archive.Field("latest", latest);
        if (archive.Loading()) instrument = latest.observation.instrument;
    }
};

struct Pending {
    std::uint64_t id, target, origin_id;
    std::string option_id;
    double predicted, baseline;

    void Checkpoint(checkpoint::Archive& archive) {
        archive.Field("forecast_id", id);
        archive.Field("origin_id", origin_id);
        archive.Field("predicted", predicted);
        // Target, option and baseline are recovered from the bucket and origin.
    }
};

}  // namespace


struct EstimatorJournal::Impl {
    EstimatorSettings settings;
    std::filesystem::path directory;
    std::ofstream instruments, observations, forecasts, scores, members;
    std::map<std::string, InstrumentState> states;
    std::map<std::uint64_t, std::vector<Pending>> pending;
    std::map<std::uint64_t, Origin> origins;
    journal_io::Bindings<estimator::IvView> bound;
    estimator::Evaluator evaluator;
    std::optional<std::uint64_t> last_sample;
    estimator::Timestamp clock{};
    std::uint64_t observation_id = 0, forecast_id = 0;
    bool begun = false, finished = false;
    std::string failure;

    Status Fail(std::string message) {
        if (failure.empty()) failure = std::move(message);
        return std::unexpected(failure);
    }
    Status Check() {
        if (!failure.empty()) return std::unexpected(failure);
        if (!instruments || !observations || !forecasts || !scores || !members)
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
    void WriteScore(std::uint64_t id, std::string_view status, std::optional<double> baseline,
                    const Seen* candidate = nullptr, std::optional<estimator::Fact> fact = {},
                    std::optional<double> predicted = {}, std::uint64_t origin_id = 0) {
        scores << id << '\t';
        if (candidate) scores << candidate->id;
        scores << '\t';
        if (fact) scores << fact->value;
        scores << '\t';
        if (fact) scores << fact->Error(*predicted);
        scores << '\t';
        if (fact) scores << std::abs(fact->Error(*predicted));
        scores << '\t';
        Number(scores, baseline);
        scores << '\t';
        if (fact) scores << std::abs(fact->Error(*baseline));
        scores << '\t' << status << '\t';
        if (fact) scores << (fact->observation_id == origin_id);
        journal_io::WriteFactTime(scores, fact);
    }
    void Settle(std::uint64_t now, bool inclusive) {
        auto end = inclusive ? pending.upper_bound(now) : pending.lower_bound(now);
        for (auto it = pending.begin(); it != end; ++it) {
            for (const auto& forecast : it->second) {
                const auto& latest = states.at(forecast.option_id).latest;
                const auto match = estimator::Evaluator::MatchIv(latest.observation, latest.id, latest.time,
                    forecast.target, now, settings.max_quote_age_seconds);
                const auto* candidate = latest.id && latest.time <= forecast.target ? &latest : nullptr;
                if (match) WriteScore(forecast.id, "scored", forecast.baseline, candidate, *match,
                                      forecast.predicted, forecast.origin_id);
                else WriteScore(forecast.id, match.error(), forecast.baseline, candidate);
                if (!bound.empty() && --origins.at(forecast.origin_id).references == 0)
                    origins.erase(forecast.origin_id);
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
            if (bound.empty()) {
                if (settings.ensemble) return Fail("IV ensemble requires a bound estimator");
                for (const auto& config : settings.models)
                    state.models.push_back(estimator::MakeIvEstimator(config, [this] { return clock; }));
            } else if (!bound.contains(instrument.option_id)) {
                return Fail("unbound IV instrument: " + instrument.option_id);
            }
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
            const auto& sample = state.latest.observation;
            if (sample.status == "ok") {
                if (!model->Observe({clock, sample.iv_mid, estimator::Timestamp{*sample.option_quote_ns},
                                     estimator::Timestamp{*sample.underlying_quote_ns}}))
                    return Fail("estimator rejected observation: " + state.instrument.option_id);
            } else {
                const auto reason = sample.status == "stale_quote" ? estimator::GapReason::StaleQuote
                                                                    : estimator::GapReason::MissingData;
                model->OnGap({reason, {last_sample.value_or(now)}, clock});
            }
        }
        return {};
    }
    Status Predict(std::uint64_t now) {
        for (const auto& [id, state] : states) {
            const auto& origin = state.latest;
            if (origin.time != now || origin.observation.status == "missing_instrument" ||
                (state.instrument.expiry_ns && now >= state.instrument.expiry_ns)) continue;
            const auto& row = origin.observation;
            const auto* external = bound.empty() ? nullptr : &bound.at(id);
            const auto times = external ? external->times() : estimator::SourceTimes{
                clock, journal_io::Stamp(row.option_quote_ns), journal_io::Stamp(row.underlying_quote_ns)};
            for (std::size_t i = 0; i < journal_io::OutputCount(settings); ++i) {
                const auto& model = external ? external->model : *state.models[i];
                for (const int horizon : settings.horizons_seconds) {
                    const auto delta = static_cast<std::uint64_t>(horizon) * kSecond;
                    if (now > std::numeric_limits<std::uint64_t>::max() - delta)
                        return Fail("estimator forecast timestamp overflow");
                    const auto evaluation = evaluator.Request(model, horizon, row);
                    const auto prediction = evaluation.Issued();
                    const auto next_id = ++forecast_id;
                    if (settings.ensemble && !journal_io::WriteMembers(members, next_id, *settings.ensemble, evaluation))
                        return Fail("invalid IV ensemble diagnostics");
                    journal_io::WriteForecast(forecasts, next_id, id, journal_io::OutputId(settings, i),
                                              horizon, origin.id, evaluation, times);
                    const auto baseline = row.status == "ok" ? row.iv_mid : std::nullopt;
                    if (prediction) {
                        pending[evaluation.target].push_back({next_id, evaluation.target, origin.id, id, *prediction, *baseline});
                        if (external) ++origins.try_emplace(origin.id, origin, times).first->second.references;
                    } else {
                        WriteScore(next_id, evaluation.ScoreStatus(), baseline);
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
    if (settings.target != "iv") return out.Fail("IV journal requires estimator target iv");
    if (auto status = ValidateEstimatorSettings(settings); !status) return status;
    if (settings.ensemble && settings.ensemble->weights.size() != settings.models.size())
        return out.Fail("IV journal requires only selected ensemble models");
    out.directory = directory;
    out.settings = settings;
    try {
        std::filesystem::create_directories(out.directory);
        for (const auto* name : {"instruments.tsv", "observations.tsv", "forecasts.tsv", "scores.tsv", "members.tsv", "manifest.json"}) {
            if (std::filesystem::exists(std::filesystem::symlink_status(out.directory / name)))
                return out.Fail("estimator journal already exists: " + (out.directory / name).string());
        }
        for (const auto& [name, stream] : {std::pair{"instruments.tsv", &out.instruments},
                                          {"observations.tsv", &out.observations},
                                          {"forecasts.tsv", &out.forecasts}, {"scores.tsv", &out.scores},
                                          {"members.tsv", &out.members}}) {
            if (stream == &out.members && !settings.ensemble) continue;
            stream->open(out.directory / name, std::ios::out);
            stream->imbue(std::locale::classic());
            *stream << std::setprecision(17);
        }
        if (auto status = out.Check(); !status) return status;
        if (settings.ensemble) out.members << journal_io::kMemberColumns;
        out.instruments << "option_id\tsymbol\tunderlying_id\texpiry\tstrike\tright\texpiry_ns\n";
        out.observations << "observation_id\tts_ns\toption_id\tunderlying_id\toption_bid\toption_ask\tforward_mid\ttime_to_expiry"
                            "\tiv_bid\tiv_mid\tiv_ask\toption_quote_age_ms\tunderlying_quote_age_ms\tvalid_until_ns\tstatus\n";
        out.forecasts << "forecast_id\toption_id\testimator_id\tmodel_revision\torigin_ts_ns\ttarget_ts_ns"
                         "\thorizon_seconds\torigin_observation_id\tpredicted_iv\tstatus" << journal_io::kEvaluationColumns;
        out.scores << "forecast_id\ttarget_observation_id\tactual_iv\terror_iv\tabs_error_iv"
                      "\tbaseline_predicted_iv\tbaseline_abs_error_iv\tscore_status\treused_origin\tfact_ts_ns\tfact_available_ts_ns\n";
        std::ofstream manifest(out.directory / "manifest.json");
        manifest.imbue(std::locale::classic());
        manifest << std::setprecision(17);
        const bool has_mean_reversion = std::ranges::any_of(settings.models, [](const auto& model) {
            return model.kind == "mean_reversion";
        });
        manifest << "{\n  \"schema_version\": 1,\n  \"target\": \"same_option_future_iv\",\n"
                 << "  \"forecast_shape\": "
                 << Json(has_mean_reversion ? "horizon_dependent_iv_level" : "flat_iv_level") << ",\n"
                 << "  \"iv_units\": \"fraction\",\n  \"timestamp_units\": \"unix_nanoseconds\",\n"
                    "  \"horizon_clock\": \"calendar_seconds\",\n"
                    "  \"target_matching\": \"latest observation at or before target; sample and both quote ages bounded\",\n"
                    "  \"invalid_observation_policy\": \"reset model warmup; do not reuse previous valid quote\",\n"
                 << "  \"sample_seconds\": " << settings.sample_seconds << ",\n  \"forecast_seconds\": " << settings.forecast_seconds
                 << ",\n  \"max_quote_age_seconds\": " << settings.max_quote_age_seconds << ",\n  \"horizons_seconds\": [";
        for (std::size_t i = 0; i < settings.horizons_seconds.size(); ++i) {
            if (i) manifest << ", ";
            manifest << settings.horizons_seconds[i];
        }
        manifest << "],\n  ";
        journal_io::WriteModels(manifest, settings, [&](const auto& model) {
            manifest << ", \"gap_state\": \"reset\", \"window_seconds\": " << model.window_seconds
                     << ", \"half_life_seconds\": " << model.half_life_seconds
                     << ", \"min_observations\": " << model.min_observations;
            if (model.kind == "mean_reversion")
                manifest << ", \"reversion_half_life_seconds\": " << model.reversion_half_life_seconds;
        });
        manifest << ",\n  \"provenance\": " << Json(provenance) << "\n}\n";
        manifest.close();
        if (!manifest) return out.Fail("cannot write estimator manifest: " + (out.directory / "manifest.json").string());
        out.begun = true;
        return out.Check();
    } catch (const std::filesystem::filesystem_error& error) {
        return out.Fail("estimator journal: " + std::string(error.what()));
    }
}

Status EstimatorJournal::Bind(const std::string& id, const estimator::IvView& model,
                              estimator::ReadSourceTimes times) {
    auto& out = *impl_;
    if (!out.begun || out.finished || journal_io::OutputCount(out.settings) != 1 ||
        (out.bound.empty() && !out.states.empty()) ||
        !out.bound.Bind(id, model, std::move(times)))
        return out.Fail("invalid IV journal binding: " + id);
    return {};
}

std::optional<std::uint64_t> EstimatorJournal::LastSample() const { return impl_->last_sample; }

const EstimatorInstrument& EstimatorJournal::Instrument(const std::string& id) const {
    return impl_->states.at(id).instrument;
}

void EstimatorJournal::Checkpoint(checkpoint::Archive& archive) {
    auto& out = *impl_;
    archive.Require(out.begun && !out.finished && out.Check(), "IV journal is not open");
    journal_io::CheckpointClock(archive, out.settings, out.last_sample, out.evaluator,
                                out.observation_id, out.forecast_id);
    archive.Field("options", out.states);
    archive.Require(out.states.size() == out.bound.size(), "incompatible IV journal bindings");
    for (const auto& [id, state] : out.states) {
        archive.Require(out.bound.contains(id) && state.instrument.option_id == id &&
                        state.latest.time <= *out.last_sample && state.latest.id <= out.observation_id &&
                        out.ObservationStatus(state.latest.observation, state.latest.time) == state.latest.observation.status,
                        "invalid IV journal state for " + id);
    }
    archive.Field("origins", out.origins);
    // Keep Finish safe even on a failed restore. Install pending scores only
    // after checking all references and replaying the rows they depend on.
    decltype(out.pending) restored;
    archive.Field("pending", archive.Loading() ? restored : out.pending);
    if (!archive.Loading()) return;

    out.clock = {*out.last_sample};
    std::map<std::uint64_t, const Seen*> observations;
    std::map<std::uint64_t, journal_io::Issued> forecasts;
    for (auto& [target, group] : restored) {
        archive.Require(!group.empty(), "empty IV target");
        for (auto& pending : group) {
            const auto it = out.origins.find(pending.origin_id);
            archive.Require(it != out.origins.end(), "unknown IV forecast origin");
            auto& origin = it->second;
            const auto& seen = origin.seen;
            const auto& row = seen.observation;
            const auto& id = row.instrument.option_id;
            archive.Require(out.states.contains(id) && pending.origin_id == seen.id &&
                            seen.id <= out.observation_id && seen.time <= out.states.at(id).latest.time &&
                            out.ObservationStatus(row, seen.time) == "ok" && pending.id && pending.id <= out.forecast_id,
                            "invalid IV forecast origin");
            pending.option_id = id;
            pending.target = target;
            pending.baseline = *row.iv_mid;
            ++origin.references;
            const auto& latest = out.states.at(id).latest;
            observations.emplace(seen.id, &seen);
            observations.emplace(latest.id, &latest);
            archive.Require(forecasts.emplace(pending.id, journal_io::Issued{id, seen.id, seen.time, target,
                pending.predicted, origin.times, {}}).second, "duplicate IV forecast");
        }
    }
    for (const auto& origin : out.origins | std::views::values)
        archive.Require(origin.references > 0, "orphan IV forecast origin");
    for (auto& state : out.states | std::views::values)
        if (!state.instrument.underlying_id.empty()) out.WriteInstrument(state);
    for (const auto* row : observations | std::views::values) out.WriteObservation(*row);
    for (const auto& [id, issued] : forecasts)
        issued.Write(archive, out.forecasts, id, out.settings, *out.last_sample);
    archive.Require(out.Check().has_value(), "cannot restore IV journal");
    out.pending = std::move(restored);
}

Status EstimatorJournal::OnSample(std::uint64_t now_ns, std::span<const EstimatorObservation> observations) {
    auto& out = *impl_;
    if (!out.begun || out.finished) return out.Fail("estimator journal is not open");
    if (auto status = out.Check(); !status) return status;
    if (out.last_sample && now_ns <= *out.last_sample) return out.Fail("estimator sample timestamps must increase");
    std::map<std::string, EstimatorObservation> ordered;
    for (const auto& row : observations) {
        const auto& instrument = row.instrument;
        if (!ValidMetadata(row))
            return out.Fail("invalid estimator instrument metadata or observation status");
        if (!ordered.emplace(instrument.option_id, row).second)
            return out.Fail("duplicate estimator observation: " + instrument.option_id);
    }
    // Crossed targets must be scored before ingesting the later snapshot.
    out.Settle(now_ns, false);
    out.clock = {now_ns};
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
    if (out.evaluator.Due(now_ns, out.settings.forecast_seconds)) {
        if (auto status = out.Predict(now_ns); !status) return status;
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
            out.WriteScore(forecast.id, "unfinished_horizon", forecast.baseline);
    }
    out.pending.clear();
    out.origins.clear();
    for (auto& [id, state] : out.states) out.WriteInstrument(state);
    for (auto* stream : {&out.instruments, &out.observations, &out.forecasts, &out.scores}) stream->close();
    if (out.settings.ensemble) out.members.close();
    out.finished = true;
    return out.Check();
}

}  // namespace te
