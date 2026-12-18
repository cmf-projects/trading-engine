#include "estimator/surface_journal.hpp"

#include <json-c/json.h>

#include <array>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <map>
#include <memory>
#include <sstream>
#include <stdexcept>
#include <string>
#include <vector>

namespace {

using namespace te::estimator;
using te::SurfaceJournal;
using te::SurfaceSample;
constexpr std::uint64_t S = 1'000'000'000;
constexpr double K = 0.12345678901234567;
constexpr int March = 20300315, June = 20300621;

#define CHECK(condition) do { if (!(condition)) throw std::runtime_error( \
    "line " + std::to_string(__LINE__) + ": " #condition); } while (false)

using Row = std::map<std::string, std::string>;
struct Directory {
    std::filesystem::path path = std::filesystem::temp_directory_path() /
        ("te-surface-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    ~Directory() { std::filesystem::remove_all(path); }

    std::vector<Row> Read(const char* name) const {
        std::ifstream input(path / name);
        std::string line, field;
        CHECK(std::getline(input, line));
        std::istringstream header(line);
        std::vector<std::string> columns;
        while (std::getline(header, field, '\t')) columns.push_back(field);
        std::vector<Row> rows;
        while (std::getline(input, line)) {
            std::istringstream fields(line + '\t');
            auto& row = rows.emplace_back();
            for (const auto& column : columns) CHECK(std::getline(fields, row[column], '\t'));
            CHECK(!std::getline(fields, field, '\t'));
        }
        return rows;
    }
    std::map<int, Row> Scores() const {
        std::map<int, Row> scores;
        for (const auto& row : Read("scores.tsv")) {
            CHECK(scores.emplace(std::stoi(row.at("forecast_id")), row).second);
            const bool scored = row.at("score_status") == "scored";
            for (const auto* key : {"actual_iv", "target_observation_id", "fact_ts_ns", "fact_available_ts_ns"})
                CHECK(row.at(key).empty() != scored);
        }
        return scores;
    }
};

te::EstimatorSettings Settings() {
    te::EstimatorSettings settings;
    settings.enabled = true;
    settings.target = "surface";
    settings.models = {{.id = "copy", .kind = "surface_persistence"}};
    settings.sample_seconds = 15;
    settings.forecast_seconds = 60;
    settings.horizons_seconds = {30, 60};
    settings.surface_k = {0, K};
    return settings;
}

SurfaceObservation Slice(Timestamp time, const std::string& future, int expiry, double iv) {
    return {time, future, expiry, 300*S, {{0, iv, time, 300*S}, {K, {}, {}, 0, "outside_range"}}};
}

void SlicesAndHorizons() {
    Directory dir;
    SurfaceJournal journal;
    const auto settings = Settings();
    CHECK(journal.Begin(dir.path.string(), settings, "source\n\"quoted\""));
    Timestamp now{};
    int requests = 0;
    const auto clock = [&] { ++requests; return now; };
    auto a = MakeSurfaceEstimator(settings.models.front(), clock);
    auto b = MakeSurfaceEstimator(settings.models.front(), clock);
    auto c = MakeSurfaceEstimator(settings.models.front(), clock);
    const auto sample = [&](int seconds, double iv) {
        now = {seconds*S};
        const std::array samples{
            SurfaceSample{Slice(now, "A", March, iv), a.get()},
            SurfaceSample{Slice(now, "A", June, .4), b.get()},
            SurfaceSample{Slice(now, "B", March, .6), c.get()}};
        CHECK(a->Observe(samples[0].observation));
        CHECK(b->Observe(samples[1].observation));
        CHECK(c->Observe(samples[2].observation));
        CHECK(journal.OnSample(now.ns, samples));
    };
    sample(0, .20);
    sample(15, .20);
    sample(45, .90);
    sample(60, .21);
    CHECK(journal.Finish(95*S));
    CHECK(journal.Finish(95*S));
    CHECK(requests == 2 * 3 * 2);  // two origins, three slices, two horizons
    CHECK(dir.Read("instruments.tsv").size() == 3);
    const auto observations = dir.Read("observations.tsv");
    const auto forecasts = dir.Read("forecasts.tsv");
    const auto scores = dir.Scores();
    CHECK(observations.size() == 24 && forecasts.size() == 24 && scores.size() == 24);
    CHECK(std::stod(observations[1].at("k")) == K && std::stod(forecasts[1].at("k")) == K);
    CHECK(forecasts[1].at("predicted_iv").empty() && scores.at(2).at("score_status") == "outside_range");
    CHECK(forecasts[0].at("origin_observation_id") == "1" && forecasts[2].at("origin_observation_id") == "1");
    CHECK(std::stod(forecasts[0].at("predicted_iv")) == .20);
    CHECK(std::stod(scores.at(1).at("actual_iv")) == .20);
    CHECK(scores.at(1).at("target_observation_id") == "7");
    CHECK(scores.at(1).at("fact_ts_ns") == std::to_string(15*S));
    CHECK(scores.at(1).at("fact_available_ts_ns") == std::to_string(45*S));
    CHECK(std::stod(scores.at(3).at("actual_iv")) == .21);
    CHECK(scores.at(3).at("target_observation_id") == "19");
    CHECK(std::stod(scores.at(5).at("actual_iv")) == .4);
    CHECK(std::stod(scores.at(9).at("actual_iv")) == .6);
    CHECK(scores.at(13).at("fact_available_ts_ns") == std::to_string(95*S));
    CHECK(scores.at(15).at("score_status") == "unfinished_horizon");
    std::unique_ptr<json_object, decltype(&json_object_put)> manifest(
        json_object_from_file((dir.path / "manifest.json").c_str()), json_object_put);
    CHECK(manifest);
    const auto get = [&](const char* name) { return json_object_object_get(manifest.get(), name); };
    CHECK(std::string(json_object_get_string(get("target"))) == "iv_surface");
    CHECK(std::string(json_object_get_string(get("provenance"))) == "source\n\"quoted\"");
    CHECK(json_object_get_double(json_object_array_get_idx(get("surface_k"), 1)) == K);
    SurfaceJournal collision;
    CHECK(!collision.Begin(dir.path.string(), settings));
}

void SourceAndSessionBoundaries() {
    Directory dir;
    SurfaceJournal journal;
    auto settings = Settings();
    settings.surface_k = {0};
    settings.horizons_seconds = {10, 11, 12, 14};
    settings.max_quote_age_seconds = 11;
    CHECK(journal.Begin(dir.path.string(), settings));
    const Timestamp now{2*S};
    auto model = MakeSurfaceEstimator(settings.models.front(), [&] { return now; });
    SurfaceSample sample{{now, "F", June, 16*S, {{0, 0., Timestamp{S}, 14*S}}}, model.get()};
    CHECK(model->Observe(sample.observation));
    CHECK(journal.OnSample(now.ns, std::span(&sample, 1)));
    // No slice after expiry. Earlier targets still see the previous snapshot.
    CHECK(journal.OnSample(16*S, {}));
    CHECK(journal.Finish(16*S));
    const auto scores = dir.Scores();
    CHECK(scores.size() == 4);
    CHECK(scores.at(1).at("actual_iv") == "0");
    CHECK(scores.at(2).at("score_status") == "missing_target_node");
    CHECK(scores.at(3).at("score_status") == "session_closed");
    CHECK(scores.at(4).at("score_status") == "expired_before_target");
    CHECK(dir.Read("forecasts.tsv")[3].at("predicted_iv").empty());
}

void GapAndRecovery() {
    Directory dir;
    SurfaceJournal journal;
    auto settings = Settings();
    settings.forecast_seconds = 15;
    CHECK(journal.Begin(dir.path.string(), settings));
    Timestamp now{};
    auto model = MakeSurfaceEstimator(settings.models.front(), [&] { return now; });
    SurfaceSample sample{Slice(now, "F", March, .3), model.get()};
    sample.observation.nodes[0].valid_until_ns = 20*S;
    const auto write = [&] { CHECK(journal.OnSample(now.ns, std::span(&sample, 1))); };
    CHECK(model->Observe(sample.observation));
    write();
    now = {15*S};
    sample.observation.time = now;
    sample.observation.nodes[0] = {0, {}, {}, 0, "stale_quote"};
    model->OnGap({GapReason::StaleQuote, {0}, now});
    write();
    now = {60*S};
    sample.observation = Slice(now, "F", March, .5);
    CHECK(model->Observe(sample.observation));
    write();
    CHECK(journal.Finish(now.ns));
    const auto scores = dir.Scores();
    CHECK(scores.at(1).at("score_status") == "missing_target_node");
    CHECK(scores.at(5).at("score_status") == "stale_quote");
    CHECK(std::stod(scores.at(3).at("actual_iv")) == .5); // fresh in the next session
    CHECK(dir.Read("observations.tsv")[2].at("iv").empty());
}

void InvalidSourcesAndSharedTarget() {
    Directory dir;
    SurfaceJournal journal;
    auto settings = Settings();
    settings.forecast_seconds = 30;
    settings.max_quote_age_seconds = 10;
    CHECK(journal.Begin(dir.path.string(), settings));
    Timestamp now{20*S};
    auto model = MakeSurfaceEstimator(settings.models.front(), [&] { return now; });
    SurfaceSample sample{Slice(now, "A", March, .2), model.get()};
    const auto write = [&] { CHECK(journal.OnSample(now.ns, std::span(&sample, 1))); };
    CHECK(model->Observe(sample.observation));
    write();
    now = {50*S};
    sample.observation = Slice(now, "A", March, .3);
    CHECK(model->Observe(sample.observation));
    write();
    now = {80*S};
    sample.observation = Slice(now, "A", March, .4);
    sample.observation.nodes[0].quote = Timestamp{70*S - 1};
    sample.observation.nodes[1] = {K, .6, Timestamp{80*S + 1}, 300*S};
    model->OnGap({GapReason::StaleQuote, {50*S}, now});
    write();
    CHECK(journal.Finish(now.ns));
    const auto observations = dir.Read("observations.tsv");
    CHECK(observations[4].at("status") == "stale_quote" && observations[4].at("iv").empty());
    CHECK(observations[5].at("status") == "future_quote" && observations[5].at("quote_ts_ns").empty());
    const auto scores = dir.Scores();
    CHECK(scores.at(3).at("score_status") == "missing_target_node");
    CHECK(scores.at(5).at("score_status") == "missing_target_node");
    CHECK(scores.at(9).at("score_status") == "stale_quote");
    CHECK(scores.at(10).at("score_status") == "future_quote");
}

void RefuseMismatches() {
    Directory dir;
    SurfaceJournal journal;
    auto settings = Settings();
    settings.horizons_seconds = {60, 60};
    CHECK(!journal.Begin(dir.path.string(), settings));
    settings.horizons_seconds = {60};
    CHECK(journal.Begin(dir.path.string(), settings));
    Timestamp now{};
    auto model = MakeSurfaceEstimator(settings.models.front(), [&] { return now; });
    CHECK(model->Observe(Slice(now, "B", March, .3)));
    SurfaceSample sample{Slice(now, "A", March, .2), model.get()};
    CHECK(journal.OnSample(now.ns, std::span(&sample, 1)));
    now = {60*S};
    sample.observation = Slice(now, "B", March, .5);
    CHECK(journal.OnSample(now.ns, std::span(&sample, 1)));
    CHECK(journal.Finish(now.ns));
    const auto scores = dir.Scores();
    CHECK(scores.at(1).at("score_status") == "surface_mismatch");
    CHECK(scores.at(3).at("score_status") == "interval_mismatch");

    Directory invalid;
    SurfaceJournal other;
    CHECK(other.Begin(invalid.path.string(), settings));
    sample.observation.nodes[1].k += .01;
    CHECK(!other.OnSample(now.ns, std::span(&sample, 1)));
    CHECK(!other.Finish(now.ns));
}

}  // namespace

int main() {
    try {
        SlicesAndHorizons();
        SourceAndSessionBoundaries();
        GapAndRecovery();
        InvalidSourcesAndSharedTarget();
        RefuseMismatches();
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
