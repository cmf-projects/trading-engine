#include "estimator/surface_journal.hpp"

#include "common/time.hpp"
#include "estimator/evaluator.hpp"
#include "estimator/journal_io.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <limits>
#include <locale>
#include <map>
#include <optional>
#include <set>
#include <string_view>
#include <utility>
#include <vector>

namespace te {
namespace {

using Status = std::expected<void, std::string>;
using Key = std::pair<std::string, int>;
using estimator::SurfaceNode;
using estimator::Timestamp;
using journal_io::SafeText;

struct Pending {
    std::uint64_t id;
    std::size_t index;
};

// Sample IDs are consecutive in grid order. The grid is fixed for the run,
// so a pending forecast needs only an index into the latest complete slice.
struct Slice {
    std::uint64_t expiry_ns = 0, first_id = 0;
    std::vector<SurfaceNode> latest;
    std::map<std::uint64_t, std::vector<Pending>> pending;
};

void WriteManifest(std::ostream& out, const EstimatorSettings& settings, const std::string& provenance) {
    out << "{\n  \"schema_version\": 1,\n  \"target\": \"iv_surface\",\n"
           "  \"iv_units\": \"fraction\",\n  \"timestamp_units\": \"unix_nanoseconds\",\n"
           "  \"horizon_clock\": \"calendar_seconds\",\n"
           "  \"target_matching\": \"latest_surface_as_of\",\n"
           "  \"invalid_observation_policy\": \"no_carry\",\n"
        << "  \"sample_seconds\": " << settings.sample_seconds << ",\n"
        << "  \"forecast_seconds\": " << settings.forecast_seconds << ",\n"
        << "  \"max_quote_age_seconds\": " << settings.max_quote_age_seconds << ",\n";
    const auto array = [&](std::string_view name, const auto& values) {
        out << "  \"" << name << "\": [";
        for (std::size_t i = 0; i < values.size(); ++i) {
            if (i) out << ", ";
            out << values[i];
        }
        out << "],\n";
    };
    array("surface_k", settings.surface_k);
    array("horizons_seconds", settings.horizons_seconds);
    out << "  ";
    journal_io::WriteModels(out, settings, [](const auto&) {});
    out << ",\n  \"provenance\": " << journal_io::Json(provenance) << "\n}\n";
}

bool ValidIv(const SurfaceNode& node) {
    return node.iv && std::isfinite(*node.iv) && *node.iv >= 0;
}

bool ValidExpiry(int date) {
    using namespace std::chrono;
    return date >= 10000101 && date <= 99991231 &&
           (year{date / 10000} / (date / 100 % 100) / (date % 100)).ok();
}

}  // namespace

struct SurfaceJournal::Impl {
    EstimatorSettings settings;
    estimator::Evaluator evaluator;
    std::map<Key, Slice> slices;
    std::optional<std::uint64_t> last_sample;
    std::uint64_t observation_id = 0, forecast_id = 0;
    std::ofstream instruments, observations, forecasts, scores;
    bool begun = false, finished = false;
    std::string failure;

    Status Fail(std::string message) {
        if (failure.empty()) failure = std::move(message);
        return std::unexpected(failure);
    }
    Status Check() {
        if (!failure.empty()) return std::unexpected(failure);
        if (!instruments || !observations || !forecasts || !scores) return Fail("cannot write surface journal");
        return {};
    }
    bool Fresh(const SurfaceNode& node, std::uint64_t time) const {
        return node.quote && node.quote->ns <= time &&
               time - node.quote->ns <= settings.max_quote_age_seconds * kNanosecondsPerSecond;
    }
    void Ingest(const Key& key, Slice& slice, const estimator::SurfaceObservation& row) {
        const auto now = row.time.ns;
        if (!slice.expiry_ns) {
            slice.expiry_ns = row.expiry_ns;
            instruments << key.first << '\t' << key.second << '\t' << slice.expiry_ns << '\n';
        }
        slice.first_id = observation_id + 1;
        slice.latest = row.nodes;
        for (auto& node : slice.latest) {
            node.valid_until_ns = std::min(node.valid_until_ns, slice.expiry_ns);
            if (node.status == "ok") {
                if (now >= slice.expiry_ns) node.status = "expired";
                else if (now >= node.valid_until_ns) node.status = "session_closed";
                else if (!ValidIv(node)) node.status = "invalid_iv";
                else if (!node.quote) node.status = "missing_timestamp";
                else if (node.quote->ns > now) node.status = "future_quote";
                else if (!Fresh(node, now)) node.status = "stale_quote";
            }
            if (node.status != "ok") node.iv.reset();
            observations << ++observation_id << '\t' << now << '\t' << key.first << '\t' << key.second
                         << '\t' << node.k << '\t';
            journal_io::Number(observations, node.iv);
            observations << '\t';
            if (node.quote && node.quote->ns <= now) observations << node.quote->ns;
            observations << '\t' << node.valid_until_ns << '\t' << node.status << '\n';
        }
    }
    void Score(std::uint64_t id, std::string_view status, std::optional<estimator::Fact> fact = {}) {
        scores << id << '\t';
        if (fact) scores << fact->observation_id;
        scores << '\t';
        if (fact) scores << fact->value;
        scores << '\t' << status;
        journal_io::WriteFactTime(scores, fact);
    }
    void Settle(std::uint64_t now, bool inclusive) {
        for (auto& [key, slice] : slices) {
            auto& pending = slice.pending;
            const auto end = inclusive ? pending.upper_bound(now) : pending.lower_bound(now);
            for (auto it = pending.begin(); it != end; ++it) {
                const auto target = it->first;
                for (const auto& [id, index] : it->second) {
                    if (slice.latest.empty()) {
                        Score(id, "missing_target_node");
                        continue;
                    }
                    const auto& node = slice.latest[index];
                    if (node.status == "session_closed" || (node.valid_until_ns && target >= node.valid_until_ns))
                        Score(id, "session_closed");
                    else if (!node.iv || !Fresh(node, target))
                        Score(id, "missing_target_node");
                    else
                        Score(id, "scored", estimator::Fact{slice.first_id + index, *last_sample, now, *node.iv});
                }
            }
            pending.erase(pending.begin(), end);
        }
    }
    Status Predict(const Key& key, Slice& slice, const estimator::SurfaceView& model, int seconds) {
        const auto now = *last_sample;
        const auto delta = seconds * kNanosecondsPerSecond;
        if (now > std::numeric_limits<std::uint64_t>::max() - delta)
            return Fail("surface forecast timestamp overflow");
        const auto target = now + delta;
        const auto result = model.Forecast(std::chrono::seconds{seconds});
        const auto& prediction = result.prediction;
        std::string_view refusal;
        if (!prediction) refusal = "model_refusal";
        else if (result.now.ns != now || result.origin != Timestamp{now} || result.last_observation != Timestamp{now} ||
                 result.target != Timestamp{target}) refusal = "interval_mismatch";
        else if (prediction->underlying_id != key.first || prediction->expiry != key.second ||
                 prediction->nodes.size() != slice.latest.size()) refusal = "surface_mismatch";

        for (std::size_t i = 0; i < slice.latest.size(); ++i) {
            const auto& origin = slice.latest[i];
            std::string_view status = origin.status;
            std::optional<double> value;
            if (target >= slice.expiry_ns) status = "expired_before_target";
            else if (status == "ok") {
                if (!refusal.empty()) status = refusal;
                else {
                    const auto& node = prediction->nodes[i];
                    if (node.k != origin.k) status = "surface_mismatch";
                    else if (node.status.empty() || !SafeText(node.status)) return Fail("invalid surface prediction status");
                    else if (node.status != "ok") status = node.status;
                    else if (!ValidIv(node)) status = "numerical_error";
                    else value = node.iv;
                }
            }
            const auto id = ++forecast_id;
            forecasts << id << '\t' << key.first << '\t' << key.second << '\t' << origin.k << '\t'
                      << settings.models.front().id << '\t' << now << '\t' << target << '\t' << seconds << '\t'
                      << slice.first_id + i << '\t';
            journal_io::Number(forecasts, value);
            forecasts << '\t' << status << '\n';
            if (value) slice.pending[target].push_back({id, i});
            else Score(id, status);
        }
        return {};
    }
};

SurfaceJournal::SurfaceJournal() : impl_(std::make_unique<Impl>()) {}
SurfaceJournal::~SurfaceJournal() = default;

Status SurfaceJournal::Begin(const std::string& directory, const EstimatorSettings& settings,
                             const std::string& provenance) {
    auto& out = *impl_;
    if (out.begun) return out.Fail("surface journal already begun");
    if (settings.target != "surface" || settings.models.size() != 1)
        return out.Fail("surface journal requires one selected surface estimator");
    if (auto status = ValidateEstimatorSettings(settings); !status) return status;
    out.settings = settings;
    try {
        const std::filesystem::path path(directory);
        std::filesystem::create_directories(path);
        for (const auto* name : {"instruments.tsv", "observations.tsv", "forecasts.tsv", "scores.tsv",
                                 "members.tsv", "manifest.json"}) {
            if (std::filesystem::exists(std::filesystem::symlink_status(path / name)))
                return out.Fail("estimator journal already exists: " + (path / name).string());
        }
        std::ofstream manifest;
        for (const auto& [name, stream] : {std::pair{"instruments.tsv", &out.instruments},
                                           {"observations.tsv", &out.observations},
                                           {"forecasts.tsv", &out.forecasts},
                                           {"scores.tsv", &out.scores}, {"manifest.json", &manifest}}) {
            stream->open(path / name);
            if (!*stream) return out.Fail("cannot open surface journal: " + (path / name).string());
            stream->imbue(std::locale::classic());
            *stream << std::setprecision(std::numeric_limits<double>::max_digits10);
        }
        out.instruments << "underlying_id\texpiry\texpiry_ns\n";
        out.observations << "observation_id\tts_ns\tunderlying_id\texpiry\tk\tiv\tquote_ts_ns\tvalid_until_ns\tstatus\n";
        out.forecasts << "forecast_id\tunderlying_id\texpiry\tk\testimator_id\torigin_ts_ns\ttarget_ts_ns"
                         "\thorizon_seconds\torigin_observation_id\tpredicted_iv\tstatus\n";
        out.scores << "forecast_id\ttarget_observation_id\tactual_iv\tscore_status\tfact_ts_ns\tfact_available_ts_ns\n";
        WriteManifest(manifest, settings, provenance);
        manifest.close();
        if (!manifest) return out.Fail("cannot write surface manifest in " + directory);
        out.begun = true;
        return out.Check();
    } catch (const std::filesystem::filesystem_error& error) {
        return out.Fail("surface journal: " + std::string(error.what()));
    }
}

Status SurfaceJournal::OnSample(std::uint64_t now_ns, std::span<const SurfaceSample> samples) {
    auto& out = *impl_;
    if (!out.begun || out.finished) return out.Fail("surface journal is not open");
    if (auto status = out.Check(); !status) return status;
    if (out.last_sample && now_ns <= *out.last_sample) return out.Fail("surface sample timestamps must increase");
    std::map<Key, const SurfaceSample*> ordered;
    std::set<const estimator::SurfaceView*> models;
    for (const auto& sample : samples) {
        const auto& row = sample.observation;
        const Key key{row.underlying_id, row.expiry};
        if (row.time.ns != now_ns || row.underlying_id.empty() || !SafeText(row.underlying_id) ||
            !ValidExpiry(row.expiry) || !row.expiry_ns || row.nodes.size() != out.settings.surface_k.size())
            return out.Fail("invalid surface snapshot");
        if (!sample.model || !models.insert(sample.model).second || !ordered.emplace(key, &sample).second)
            return out.Fail("missing surface model or duplicate surface binding");
        if (auto it = out.slices.find(key); it != out.slices.end() && it->second.expiry_ns != row.expiry_ns)
            return out.Fail("surface expiry time changed");
        for (std::size_t i = 0; i < row.nodes.size(); ++i) {
            const auto& node = row.nodes[i];
            if (node.k != out.settings.surface_k[i] || node.status.empty() || !SafeText(node.status))
                return out.Fail("invalid surface coordinate or observation status");
        }
    }

    // Only the previous snapshot is available to targets crossed by this tick.
    // Replace the entire grid before settling targets exactly on the tick.
    out.Settle(now_ns, false);
    out.last_sample = now_ns;
    for (auto& [key, slice] : out.slices)
        if (!ordered.contains(key)) slice.latest.clear();
    for (const auto& [key, sample] : ordered) out.Ingest(key, out.slices[key], sample->observation);
    out.Settle(now_ns, true);
    if (out.evaluator.Due(now_ns, out.settings.forecast_seconds)) {
        for (const auto& [key, sample] : ordered) {
            auto& slice = out.slices.at(key);
            if (now_ns >= slice.expiry_ns) continue;
            for (const int seconds : out.settings.horizons_seconds) {
                if (auto status = out.Predict(key, slice, *sample->model, seconds); !status) return status;
            }
        }
    }
    return out.Check();
}

Status SurfaceJournal::Finish(std::uint64_t now_ns) {
    auto& out = *impl_;
    if (!out.begun) return out.Fail("surface journal was not begun");
    if (out.finished) return out.Check();
    if (out.last_sample && now_ns < *out.last_sample) return out.Fail("surface finish precedes last sample");
    out.Settle(now_ns, true);
    for (const auto& [key, slice] : out.slices)
        for (const auto& [target, group] : slice.pending)
            for (const auto& forecast : group) out.Score(forecast.id, "unfinished_horizon");
    out.slices.clear();
    for (auto* stream : {&out.instruments, &out.observations, &out.forecasts, &out.scores}) stream->close();
    out.finished = true;
    return out.Check();
}

}  // namespace te
