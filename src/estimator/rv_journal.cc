#include "estimator/rv_journal.hpp"

#include "common/time.hpp"
#include "estimator/journal_io.hpp"
#include "estimator/rv_model.hpp"

#include <cmath>
#include <filesystem>
#include <fstream>
#include <limits>
#include <locale>
#include <map>
#include <string_view>
#include <utility>
#include <vector>

namespace te {
namespace {

using Status = std::expected<void, std::string>;
using journal_io::Age;
using journal_io::Json;
using journal_io::Number;
using journal_io::SafeText;

template <typename T>
void JsonArray(std::ostream& output, const std::vector<T>& values) {
    output << '[';
    const char* separator = "";
    for (const auto value : values) {
        output << separator << value;
        separator = ", ";
    }
    output << ']';
}

struct Future {
    int expiry;
    std::uint64_t last_trade_ns;
    std::vector<std::unique_ptr<estimator::RvView>> models;
    std::optional<double> previous_mid;
    std::uint64_t previous_close = 0;
    estimator::SourceTimes times;
    estimator::RvTargets targets;

    void Checkpoint(checkpoint::Archive& archive) {
        archive.Field("expiry", expiry);
        archive.Field("last_trade_ns", last_trade_ns);
        archive.Field("previous_mid", previous_mid);
        archive.Field("previous_close", previous_close);
        archive.Field("targets", targets);
        // The bound path uses live source times from the external model.
    }
};

struct Origin {
    std::uint64_t observation, time, quote, close;
    double mid, log_return;
    estimator::SourceTimes times;
    estimator::Duration::rep compute_ns;

    void Checkpoint(checkpoint::Archive& archive) {
        archive.Field("observation_id", observation);
        archive.Field("time", time);
        archive.Field("quote", quote);
        archive.Field("close", close);
        archive.Field("mid", mid);
        archive.Field("log_return", log_return);
        journal_io::CheckpointTimes(archive, times);
        archive.Field("compute_ns", compute_ns);
    }
};

}  // namespace

struct RvJournal::Impl {
    EstimatorSettings settings;
    std::filesystem::path directory;
    std::ofstream instruments, observations, forecasts, scores, members;
    std::map<std::string, Future> futures;
    std::map<std::uint64_t, Origin> origins;
    journal_io::Bindings<estimator::RvView> bound;
    estimator::Evaluator evaluator;
    estimator::Timestamp clock{};
    std::optional<std::uint64_t> last_ns;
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
            return Fail("cannot write RV journal in " + directory.string());
        return {};
    }

    std::string ObservationStatus(const RvObservation& row, std::uint64_t now) const {
        if (now >= row.last_trade_ns) return "expired";
        if (row.status != "ok") return row.status;
        if (!row.valid_until_ns || now >= row.valid_until_ns) return "session_closed";
        if (!row.mid || !std::isfinite(*row.mid) || *row.mid <= 0) return "invalid_quote";
        if (!row.quote_ns || *row.quote_ns > now) return "missing_quote_time";
        if (now - *row.quote_ns > settings.max_quote_age_seconds * kNanosecondsPerSecond) return "stale_quote";
        return "ok";
    }

    auto Writer() {
        return [this](std::uint64_t forecast, std::string_view status, std::optional<estimator::Fact> fact = {},
                      std::optional<double> error = {}) {
            scores << forecast << '\t' << status << '\t';
            if (fact) scores << fact->value;
            scores << '\t';
            Number(scores, error);
            scores << '\t';
            if (fact) scores << fact->observation_id;
            journal_io::WriteFactTime(scores, fact);
            if (!bound.empty()) origins.erase(forecast);
        };
    }

    Status Predict(Future& future, const RvObservation& row, std::uint64_t now, bool valid, std::optional<double> ret) {
        const auto* external = bound.empty() ? nullptr : &bound.at(row.future_id);
        const auto times = external ? external->times() : future.times;
        for (const int horizon : settings.horizons_seconds) {
            if (now > std::numeric_limits<std::uint64_t>::max() - horizon * kNanosecondsPerSecond)
                return Fail("RV forecast timestamp overflow");
            for (std::size_t i = 0; i < journal_io::OutputCount(settings); ++i) {
                const auto& model = external ? external->model : *future.models[i];
                const std::span models(settings.models);
                const auto evaluation = evaluator.Request(model, horizon, row,
                    settings.ensemble ? models : models.subspan(i, 1), valid, ret.has_value());
                const auto predicted = evaluation.Issued();
                const auto id = ++forecast_id;
                if (settings.ensemble && !journal_io::WriteMembers(members, id, *settings.ensemble, evaluation))
                    return Fail("invalid RV ensemble diagnostics");
                journal_io::WriteForecast(forecasts, id, row.future_id, journal_io::OutputId(settings, i),
                                          horizon, observation_id, evaluation, times);
                if (predicted) {
                    future.targets.Track(evaluation.target, id, *predicted);
                    if (external) origins.emplace(id, Origin{observation_id, now, *row.quote_ns,
                        row.valid_until_ns, *row.mid, *ret, times, evaluation.compute_time->count()});
                } else Writer()(id, evaluation.ScoreStatus());
            }
        }
        return {};
    }

    void WriteObservation(std::uint64_t id, std::uint64_t now, const std::string& future,
                          std::optional<double> mid, std::optional<std::uint64_t> quote,
                          std::uint64_t close, std::string_view status, std::optional<double> ret) {
        observations << id << '\t' << now << '\t' << future << '\t';
        Number(observations, mid);
        observations << '\t';
        Number(observations, Age(now, quote));
        observations << '\t' << close << '\t' << status << '\t';
        Number(observations, ret);
        observations << '\n';
    }

    Status Ingest(Future& future, const RvObservation& row, std::uint64_t now, bool issue) {
        const std::string status = ObservationStatus(row, now);
        const auto mid = status == "ok" ? row.mid : std::nullopt;
        std::optional<double> ret;
        if (mid && future.previous_mid && now < future.previous_close)
            ret = bound.empty() ? LogReturn(*future.previous_mid, *mid) : row.prepared_log_return;
        if (ret) {
            if (!std::isfinite(*ret)) return Fail("invalid RV return: " + row.future_id);
            future.times = {clock, {}, journal_io::Stamp(row.quote_ns)};
            for (auto& model : future.models) {
                if (!model->Observe({clock, ret, estimator::Timestamp{*row.quote_ns}}))
                    return Fail("RV estimator rejected observation: " + row.future_id);
            }
        } else if (future.previous_mid) {
            const auto reason = status == "stale_quote" ? estimator::GapReason::StaleQuote
                                                        : estimator::GapReason::MissingData;
            for (auto& model : future.models) model->OnGap({reason, {*last_ns}, clock});
        }
        future.previous_mid = mid;
        future.previous_close = row.valid_until_ns;

        WriteObservation(++observation_id, now, row.future_id, row.mid, row.quote_ns, row.valid_until_ns, status, ret);

        future.targets.Advance(now, observation_id, ret, Writer());
        if (issue && row.valid_until_ns > now && row.last_trade_ns > now)
            return Predict(future, row, now, status == "ok", ret);
        return {};
    }

    Status WriteManifest(const std::string& provenance) const {
        std::ofstream output(directory / "manifest.json");
        output.imbue(std::locale::classic());
        output << std::setprecision(17)
               << "{\n  \"schema_version\": 1,\n  \"target\": \"future_integrated_variance\",\n"
                  "  \"units\": \"squared_log_return\",\n  \"timestamp_units\": \"unix_nanoseconds\",\n"
                  "  \"grid\": \"fixed calendar seconds from first feed tick; visible quotes as of grid time\",\n"
                  "  \"session_policy\": \"both endpoints and all returns inside one futures session\",\n"
                  "  \"gap_policy\": \"invalidate targets crossing a missing return; state policy recorded per model\",\n"
               << "  \"sample_seconds\": " << settings.sample_seconds
               << ",\n  \"forecast_seconds\": " << settings.forecast_seconds
               << ",\n  \"max_quote_age_seconds\": " << settings.max_quote_age_seconds
               << ",\n  \"horizons_seconds\": ";
        JsonArray(output, settings.horizons_seconds);
        output << ",\n  ";
        journal_io::WriteModels(output, settings, [&](const auto& model) {
            output << ", \"min_observations\": " << model.min_observations
                   << ", \"gap_state\": " << Json(model.kind == "fast_slow" ? "hold" : "reset");
            if (model.kind == "ewma") output << ", \"half_life_seconds\": " << model.half_life_seconds;
            if (model.kind == "rolling") output << ", \"window_seconds\": " << model.window_seconds;
            if (model.kind == "fast_slow") {
                output << ", \"window_seconds\": " << model.window_seconds
                       << ", \"half_life_seconds\": " << model.half_life_seconds
                       << ", \"reversion_half_life_seconds\": " << model.reversion_half_life_seconds;
            }
            if (model.kind == "garch11" || model.kind == "garch") {
                output << ", \"garch_omega\": " << model.garch_omega;
                if (model.kind == "garch11") {
                    output << ", \"garch_alpha\": " << model.garch_alpha << ", \"garch_beta\": " << model.garch_beta;
                } else {
                    output << ", \"garch_alpha_lags\": ";
                    JsonArray(output, model.garch_alpha_lags);
                    output << ", \"garch_beta_lags\": ";
                    JsonArray(output, model.garch_beta_lags);
                }
            }
            if (model.kind == "egarch11") {
                output << ", \"innovations\": \"standard_normal\", \"egarch_omega\": " << model.egarch_omega
                       << ", \"egarch_alpha\": " << model.egarch_alpha << ", \"egarch_gamma\": " << model.egarch_gamma
                       << ", \"egarch_beta\": " << model.egarch_beta;
            }
            if (model.kind == "heston" || model.kind == "hull_white" || model.kind == "scott")
                output << ", \"filter\": \"linear_squared_returns\", \"rho\": 0, \"time_unit\": \"sample\"";
            if (model.kind == "heston") {
                output << ", \"heston_theta\": " << model.heston_theta << ", \"heston_kappa\": " << model.heston_kappa
                       << ", \"heston_relative_variance\": " << model.heston_relative_variance;
            }
            if (model.kind == "hull_white") {
                output << ", \"variance_drift\": 0, \"hull_white_initial_variance\": " << model.hull_white_initial_variance
                       << ", \"hull_white_xi\": " << model.hull_white_xi;
            }
            if (model.kind == "scott") {
                output << ", \"scott_theta\": " << model.scott_theta << ", \"scott_kappa\": " << model.scott_kappa
                       << ", \"scott_log_variance_var\": " << model.scott_log_variance_var;
            }
            if (model.kind == "har") {
                output << ", \"har_windows_seconds\": ";
                JsonArray(output, model.har_windows_seconds);
                output << ", \"har_coefficients\": {";
                const char* next_horizon = "";
                for (const auto& [horizon, weights] : model.har_coefficients) {
                    output << next_horizon << Json(std::to_string(horizon)) << ": ";
                    JsonArray(output, weights);
                    next_horizon = ", ";
                }
                output << '}';
            }
            if (model.training) {
                const auto& period = *model.training;
                output << ", \"parameter_source\": \"fitted\", \"training\": {\"future_id\": " << Json(period.future_id)
                       << ", \"sample_seconds\": " << period.sample_seconds << ", \"from_ns\": " << period.from_ns
                       << ", \"until_ns\": " << period.until_ns << '}';
            } else if (UsesRvQuasiLikelihood(model.kind) || model.kind == "har") {
                output << ", \"parameter_source\": \"fixed_config\"";
            }
        });
        output << ",\n  \"provenance\": " << Json(provenance) << "\n}\n";
        output.close();
        if (!output) return std::unexpected("cannot write RV manifest: " + (directory / "manifest.json").string());
        return {};
    }
};

RvJournal::RvJournal() : impl_(std::make_unique<Impl>()) {}
RvJournal::~RvJournal() = default;

Status RvJournal::Begin(const std::string& directory, const EstimatorSettings& settings, const std::string& provenance) {
    auto& out = *impl_;
    if (out.begun) return out.Fail("RV journal already begun");
    if (settings.target != "rv") return out.Fail("RV journal requires estimator target rv");
    if (auto validated = ValidateEstimatorSettings(settings); !validated) return validated;
    if (settings.ensemble && settings.ensemble->weights.size() != settings.models.size())
        return out.Fail("RV journal requires only selected ensemble models");
    out.directory = directory;
    out.settings = settings;
    std::error_code error;
    std::filesystem::create_directories(out.directory, error);
    if (error) return out.Fail("cannot create RV journal in " + directory + ": " + error.message());
    try {
        for (const auto name : {"manifest.json", "instruments.tsv", "observations.tsv", "forecasts.tsv", "scores.tsv", "members.tsv"}) {
            if (std::filesystem::exists(std::filesystem::symlink_status(out.directory / name)))
                return out.Fail("RV journal already exists: " + (out.directory / name).string());
        }
        for (const auto& [name, stream] : {std::pair{"instruments.tsv", &out.instruments},
                                          {"observations.tsv", &out.observations},
                                          {"forecasts.tsv", &out.forecasts}, {"scores.tsv", &out.scores},
                                          {"members.tsv", &out.members}}) {
            if (stream == &out.members && !settings.ensemble) continue;
            stream->open(out.directory / name);
            stream->imbue(std::locale::classic());
            *stream << std::setprecision(17);
        }
        if (settings.ensemble) out.members << journal_io::kMemberColumns;
        out.instruments << "future_id\texpiry\tlast_trade_ns\n";
        out.observations << "observation_id\tts_ns\tfuture_id\tmid\tquote_age_ms\tvalid_until_ns\tstatus\tlog_return\n";
        out.forecasts << "forecast_id\tfuture_id\testimator_id\tmodel_revision\torigin_ts_ns\ttarget_ts_ns"
                         "\thorizon_seconds\torigin_observation_id\tpredicted_variance\tstatus\tforecast_compute_ns" << journal_io::kEvaluationColumns;
        out.scores << "forecast_id\tscore_status\tactual_variance\terror_variance\ttarget_observation_id\tfact_ts_ns\tfact_available_ts_ns\n";
        if (auto status = out.Check(); !status) return status;
        if (auto status = out.WriteManifest(provenance); !status) return out.Fail(status.error());
        out.begun = true;
        return {};
    } catch (const std::filesystem::filesystem_error& err) {
        return out.Fail("RV journal: " + std::string(err.what()));
    }
}

Status RvJournal::Bind(const std::string& id, const estimator::RvView& model,
                       estimator::ReadSourceTimes times) {
    auto& out = *impl_;
    if (!out.begun || out.finished || journal_io::OutputCount(out.settings) != 1 ||
        (out.bound.empty() && !out.futures.empty()) ||
        !out.bound.Bind(id, model, std::move(times)))
        return out.Fail("invalid RV journal binding: " + id);
    return {};
}

std::optional<std::uint64_t> RvJournal::LastSample() const { return impl_->last_ns; }

std::optional<double> RvJournal::PreviousMid(const std::string& id) const {
    return impl_->futures.at(id).previous_mid;
}

bool RvJournal::MatchesFuture(const std::string& id, int expiry, std::uint64_t last_trade_ns) const {
    const auto& future = impl_->futures.at(id);
    return future.expiry == expiry && future.last_trade_ns == last_trade_ns;
}

void RvJournal::Checkpoint(checkpoint::Archive& archive) {
    auto& out = *impl_;
    archive.Require(out.begun && !out.finished && out.Check(), "RV journal is not open");
    journal_io::CheckpointClock(archive, out.settings, out.last_ns, out.evaluator,
                                out.observation_id, out.forecast_id);
    archive.Field("futures", out.futures);
    archive.Require(out.futures.size() == out.bound.size(), "incompatible RV journal bindings");
    const auto interval = out.settings.sample_seconds * kNanosecondsPerSecond;
    for (const auto& [id, future] : out.futures) {
        archive.Require(out.bound.contains(id) && SafeText(id) && future.expiry > 0 && future.last_trade_ns &&
                        (!future.previous_mid || (*future.previous_mid > 0 && future.previous_close > *out.last_ns &&
                                                  future.last_trade_ns > *out.last_ns)) &&
                        (future.targets.Empty() || future.previous_mid), "invalid RV journal state for " + id);
    }
    archive.Field("origins", out.origins);
    if (!archive.Loading()) return;

    out.clock = {*out.last_ns};
    std::map<std::uint64_t, journal_io::Issued> forecasts;
    for (const auto& [id, future] : out.futures) {
        future.targets.ForEachPending([&](auto target, auto forecast, auto prediction) {
            const auto it = out.origins.find(forecast);
            archive.Require(it != out.origins.end() && forecast && forecast <= out.forecast_id,
                            "unknown RV forecast origin");
            const auto& row = it->second;
            archive.Require(row.observation && row.observation <= out.observation_id && row.mid > 0 &&
                            row.quote <= row.time && row.time <= *out.last_ns && row.compute_ns >= 0 &&
                            (*out.last_ns - row.time) % interval == 0 &&
                            target < future.last_trade_ns && target < row.close, "invalid RV forecast origin");
            archive.Require(forecasts.emplace(forecast, journal_io::Issued{id, row.observation, row.time, target,
                prediction, row.times, estimator::Duration{row.compute_ns}}).second, "duplicate RV forecast");
        });
    }
    archive.Require(forecasts.size() == out.origins.size(), "orphan RV forecast origin");
    for (const auto& [id, future] : out.futures)
        out.instruments << id << '\t' << future.expiry << '\t' << future.last_trade_ns << '\n';
    // Forecast IDs increase in observation order. Several horizons can share
    // the same origin, which must appear only once in observations.tsv.
    std::uint64_t last_origin = 0;
    for (const auto& [id, issued] : forecasts) {
        const auto& row = out.origins.at(id);
        if (row.observation != last_origin) {
            archive.Require(row.observation > last_origin, "out-of-order RV observation");
            out.WriteObservation(row.observation, row.time, issued.instrument, row.mid, row.quote,
                                 row.close, "ok", row.log_return);
            last_origin = row.observation;
        }
        issued.Write(archive, out.forecasts, id, out.settings, *out.last_ns);
    }
    archive.Require(out.Check().has_value(), "cannot restore RV journal");
}

Status RvJournal::OnSample(std::uint64_t now, std::span<const RvObservation> observations) {
    auto& out = *impl_;
    if (!out.begun || out.finished) return out.Fail("RV journal is not open");
    if (auto status = out.Check(); !status) return status;
    if (out.last_ns && (now <= *out.last_ns || now - *out.last_ns != out.settings.sample_seconds * kNanosecondsPerSecond))
        return out.Fail("RV samples must advance by exactly sample_seconds");
    out.clock = {now};
    const bool issue = out.evaluator.Due(now, out.settings.forecast_seconds);

    std::map<std::string, const RvObservation*> observed;
    for (const auto& row : observations) {
        if (row.future_id.empty() || !SafeText(row.future_id) || row.expiry <= 0 || !row.last_trade_ns ||
            row.status.empty() || !SafeText(row.status))
            return out.Fail("invalid RV observation metadata");
        if (!observed.try_emplace(row.future_id, &row).second)
            return out.Fail("duplicate RV observation: " + row.future_id);
    }
    for (const auto& [id, row] : observed) {
        auto [it, inserted] = out.futures.try_emplace(id, Future{.expiry = row->expiry,
            .last_trade_ns = row->last_trade_ns, .models = {}, .previous_mid = {},
            .times = {}, .targets = {}});
        auto& future = it->second;
        if (inserted) {
            if (out.bound.empty()) {
                if (out.settings.ensemble) return out.Fail("RV ensemble requires a bound estimator");
                for (const auto& model : out.settings.models)
                    future.models.push_back(estimator::MakeRvEstimator(model, out.settings.sample_seconds, id,
                        [&out] { return out.clock; }));
            } else if (!out.bound.contains(id)) {
                return out.Fail("unbound RV instrument: " + id);
            }
            out.instruments << id << '\t' << future.expiry << '\t' << future.last_trade_ns << '\n';
        } else if (future.expiry != row->expiry || future.last_trade_ns != row->last_trade_ns) {
            return out.Fail("RV instrument metadata changed: " + id);
        }
    }
    for (auto& [id, future] : out.futures) {
        const auto found = observed.find(id);
        if (found != observed.end()) {
            if (auto status = out.Ingest(future, *found->second, now, issue); !status) return status;
        } else if (future.previous_mid || !future.targets.Empty()) {
            const RvObservation missing{.future_id = id, .expiry = future.expiry, .last_trade_ns = future.last_trade_ns,
                .mid = {}, .quote_ns = {}, .status = "missing_instrument"};
            if (auto status = out.Ingest(future, missing, now, false); !status) return status;
        }
    }
    out.last_ns = now;
    return out.Check();
}

Status RvJournal::Finish() {
    auto& out = *impl_;
    if (!out.begun) return out.Fail("RV journal was not begun");
    if (out.finished) return out.Check();
    for (auto& [id, future] : out.futures) future.targets.Close("unfinished_horizon", out.Writer());
    for (auto* stream : {&out.instruments, &out.observations, &out.forecasts, &out.scores}) stream->close();
    if (out.settings.ensemble) out.members.close();
    out.finished = true;
    return out.Check();
}

}  // namespace te
