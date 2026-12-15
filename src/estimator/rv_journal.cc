#include "estimator/rv_journal.hpp"

#include "common/time.hpp"
#include "estimator/journal_io.hpp"
#include "estimator/rv_model.hpp"

#include <chrono>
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
using Clock = std::chrono::steady_clock;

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

struct Pending {
    std::uint64_t forecast_id;
    long double origin_variance;
    double predicted;
};

struct Future {
    int expiry;
    std::uint64_t last_trade_ns;
    std::vector<RvEstimator> models;
    std::optional<double> previous_mid;
    std::uint64_t previous_close = 0;
    long double variance = 0;
    std::map<std::uint64_t, std::vector<Pending>> pending;
};

}  // namespace

struct RvJournal::Impl {
    EstimatorSettings settings;
    std::filesystem::path directory;
    std::ofstream instruments, observations, forecasts, scores;
    std::map<std::string, Future> futures;
    std::optional<std::uint64_t> anchor_ns, last_ns;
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

    void WriteScore(std::uint64_t forecast, std::string_view status,
                    std::optional<double> actual = {}, std::optional<double> error = {}) {
        scores << forecast << '\t' << status << '\t';
        Number(scores, actual);
        scores << '\t';
        Number(scores, error);
        scores << '\n';
    }

    void Settle(Future& future, std::uint64_t now) {
        auto pending = future.pending.find(now);
        if (pending == future.pending.end()) return;
        for (const auto& forecast : pending->second) {
            const double actual = static_cast<double>(future.variance - forecast.origin_variance);
            WriteScore(forecast.forecast_id, "scored", actual, forecast.predicted - actual);
        }
        future.pending.erase(pending);
    }

    Status Predict(Future& future, const RvObservation& row, std::uint64_t now, std::string_view origin_status) {
        for (const int horizon : settings.horizons_seconds) {
            const auto delta = horizon * kNanosecondsPerSecond;
            if (now > std::numeric_limits<std::uint64_t>::max() - delta)
                return Fail("RV forecast timestamp overflow");
            const auto target = now + delta;
            for (std::size_t i = 0; i < future.models.size(); ++i) {
                const auto& model = settings.models[i];
                std::optional<double> predicted;
                std::optional<Clock::duration> elapsed;
                std::string_view status;
                if (model.training && model.training->future_id != row.future_id) status = "outside_training_scope";
                else if (model.training && now < model.training->until_ns) status = "pre_training_cutoff";
                else if (target >= row.last_trade_ns) status = "expired_before_target";
                else if (target >= row.valid_until_ns) status = "session_closed_before_target";
                else if (origin_status != "ok") status = "invalid_observation";
                else {
                    const auto start = Clock::now();
                    predicted = future.models[i].Forecast(horizon / settings.sample_seconds);
                    elapsed = Clock::now() - start;
                    if (!predicted) status = "warmup";
                    else if (!std::isfinite(*predicted) || *predicted < 0) {
                        predicted.reset();
                        status = "numerical_error";
                    } else status = "ok";
                }

                const auto id = ++forecast_id;
                forecasts << id << '\t' << row.future_id << '\t' << model.id << "\t1\t" << now
                          << '\t' << target << '\t' << horizon << '\t' << observation_id << '\t';
                Number(forecasts, predicted);
                forecasts << '\t' << status << '\t';
                if (elapsed) forecasts << std::chrono::duration_cast<std::chrono::nanoseconds>(*elapsed).count();
                forecasts << '\n';

                if (predicted) future.pending[target].push_back({id, future.variance, *predicted});
                else WriteScore(id, status == "warmup" ? "model_not_ready" : status);
            }
        }
        return {};
    }

    void InvalidatePending(Future& future, std::string_view status) {
        for (const auto& [target, forecasts] : future.pending) {
            for (const auto& forecast : forecasts) WriteScore(forecast.forecast_id, status);
        }
        future.pending.clear();
    }

    Status Ingest(Future& future, const RvObservation& row, std::uint64_t now, bool issue) {
        const std::string status = ObservationStatus(row, now);
        const auto mid = status == "ok" ? row.mid : std::nullopt;
        std::optional<double> ret;
        if (mid && future.previous_mid && now < future.previous_close) ret = LogReturn(*future.previous_mid, *mid);
        // Rebase the cumulative sum when there are no live targets that reference it.
        if (future.pending.empty()) future.variance = 0;
        if (ret) {
            future.variance += static_cast<long double>(*ret) * *ret;
            for (auto& model : future.models) model.Observe(*ret);
        } else if (future.previous_mid) {
            future.variance = 0;
            InvalidatePending(future, "gap_in_target");
            for (auto& model : future.models) model.OnGap();
        }
        future.previous_mid = mid;
        future.previous_close = row.valid_until_ns;

        observations << ++observation_id << '\t' << now << '\t' << row.future_id << '\t';
        Number(observations, row.mid);
        observations << '\t';
        Number(observations, Age(now, row.quote_ns));
        observations << '\t' << row.valid_until_ns << '\t' << status << '\t';
        Number(observations, ret);
        observations << '\n';

        Settle(future, now);
        if (issue && row.valid_until_ns > now && row.last_trade_ns > now) return Predict(future, row, now, status);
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
        output << ",\n  \"models\": [";
        const char* separator = "";
        for (const auto& model : settings.models) {
            output << separator << "\n    {\"id\": " << Json(model.id) << ", \"kind\": " << Json(model.kind)
                   << ", \"model_revision\": 1, \"min_observations\": " << model.min_observations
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
            output << '}';
            separator = ",";
        }
        output << "\n  ],\n  \"provenance\": " << Json(provenance) << "\n}\n";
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
    out.directory = directory;
    out.settings = settings;
    std::error_code error;
    std::filesystem::create_directories(out.directory, error);
    if (error) return out.Fail("cannot create RV journal in " + directory + ": " + error.message());
    try {
        for (const auto name : {"manifest.json", "instruments.tsv", "observations.tsv", "forecasts.tsv", "scores.tsv"}) {
            if (std::filesystem::exists(std::filesystem::symlink_status(out.directory / name)))
                return out.Fail("RV journal already exists: " + (out.directory / name).string());
        }
        for (const auto& [name, stream] : {std::pair{"instruments.tsv", &out.instruments},
                                          {"observations.tsv", &out.observations},
                                          {"forecasts.tsv", &out.forecasts}, {"scores.tsv", &out.scores}}) {
            stream->open(out.directory / name);
            stream->imbue(std::locale::classic());
            *stream << std::setprecision(17);
        }
        out.instruments << "future_id\texpiry\tlast_trade_ns\n";
        out.observations << "observation_id\tts_ns\tfuture_id\tmid\tquote_age_ms\tvalid_until_ns\tstatus\tlog_return\n";
        out.forecasts << "forecast_id\tfuture_id\testimator_id\tmodel_revision\torigin_ts_ns\ttarget_ts_ns"
                         "\thorizon_seconds\torigin_observation_id\tpredicted_variance\tstatus\tforecast_compute_ns\n";
        out.scores << "forecast_id\tscore_status\tactual_variance\terror_variance\n";
        if (auto status = out.Check(); !status) return status;
        if (auto status = out.WriteManifest(provenance); !status) return out.Fail(status.error());
        out.begun = true;
        return {};
    } catch (const std::filesystem::filesystem_error& err) {
        return out.Fail("RV journal: " + std::string(err.what()));
    }
}

Status RvJournal::OnSample(std::uint64_t now, std::span<const RvObservation> observations) {
    auto& out = *impl_;
    if (!out.begun || out.finished) return out.Fail("RV journal is not open");
    if (auto status = out.Check(); !status) return status;
    if (out.last_ns && (now <= *out.last_ns || now - *out.last_ns != out.settings.sample_seconds * kNanosecondsPerSecond))
        return out.Fail("RV samples must advance by exactly sample_seconds");
    if (!out.anchor_ns) out.anchor_ns = now;
    const bool issue = (now - *out.anchor_ns) % (out.settings.forecast_seconds * kNanosecondsPerSecond) == 0;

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
            .last_trade_ns = row->last_trade_ns, .models = {}, .previous_mid = {}, .pending = {}});
        auto& future = it->second;
        if (inserted) {
            for (const auto& model : out.settings.models) future.models.emplace_back(model, out.settings.sample_seconds);
            out.instruments << id << '\t' << future.expiry << '\t' << future.last_trade_ns << '\n';
        } else if (future.expiry != row->expiry || future.last_trade_ns != row->last_trade_ns) {
            return out.Fail("RV instrument metadata changed: " + id);
        }
    }
    for (auto& [id, future] : out.futures) {
        const auto found = observed.find(id);
        if (found != observed.end()) {
            if (auto status = out.Ingest(future, *found->second, now, issue); !status) return status;
        } else if (future.previous_mid || !future.pending.empty()) {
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
    for (auto& [id, future] : out.futures) out.InvalidatePending(future, "unfinished_horizon");
    for (auto* stream : {&out.instruments, &out.observations, &out.forecasts, &out.scores}) stream->close();
    out.finished = true;
    return out.Check();
}

}  // namespace te
