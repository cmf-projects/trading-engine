#include "estimator/journal.hpp"
#include "estimator/model.hpp"

#include <array>
#include <chrono>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <limits>
#include <map>
#include <sstream>
#include <string>
#include <vector>

namespace {

int failures = 0;
void Check(bool condition, const char* expression, int line) {
    if (!condition) {
        std::cerr << "FAIL " << line << ": " << expression << '\n';
        ++failures;
    }
}
#define CHECK(condition) Check(static_cast<bool>(condition), #condition, __LINE__)
constexpr std::uint64_t S = 1'000'000'000;

struct Directory {
    std::filesystem::path path;
    explicit Directory(const std::string& name) {
        static unsigned sequence = 0;
        path = std::filesystem::temp_directory_path() / ("te-estimator-" + name + "-" +
            std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()) + "-" + std::to_string(++sequence));
        std::filesystem::create_directories(path);
    }
    ~Directory() { std::filesystem::remove_all(path); }
};

std::vector<std::string> Fields(const std::string& line) {
    std::vector<std::string> result;
    std::size_t start = 0;
    for (;;) {
        auto end = line.find('\t', start);
        result.push_back(line.substr(start, end == std::string::npos ? end : end - start));
        if (end == std::string::npos) return result;
        start = end + 1;
    }
}
using Row = std::map<std::string, std::string>;
std::vector<Row> Read(const Directory& directory, const std::string& filename) {
    std::ifstream input(directory.path / filename);
    std::string line;
    std::getline(input, line);
    auto columns = Fields(line);
    std::vector<Row> rows;
    while (std::getline(input, line)) {
        auto fields = Fields(line);
        CHECK(fields.size() == columns.size());
        Row row;
        for (std::size_t i = 0; i < std::min(fields.size(), columns.size()); ++i) row[columns[i]] = fields[i];
        rows.push_back(std::move(row));
    }
    return rows;
}
const Row& ById(const std::vector<Row>& rows, const std::string& id) {
    for (const auto& row : rows) if (row.at("forecast_id") == id) return row;
    throw std::runtime_error("missing forecast " + id);
}
bool Near(const std::string& value, double expected) {
    return !value.empty() && std::abs(std::stod(value) - expected) < 1e-12;
}

te::EstimatorSettings Settings() {
    te::EstimatorSettings settings;
    settings.enabled = true;
    settings.horizons_seconds = {60};
    settings.models = {{.id = "persistence", .kind = "persistence", .min_observations = 1}};
    return settings;
}

te::EstimatorObservation Observation(std::uint64_t now, double iv) {
    return {.instrument = {.option_id = "option", .symbol = "option symbol", .underlying_id = "future",
                           .expiry = 20300101, .strike = 100, .right = 'C'},
            .option_bid = 1, .option_ask = 2, .forward_mid = 100, .time_to_expiry = .5,
            .iv_bid = iv, .iv_mid = iv, .iv_ask = iv,
            .option_quote_ns = now, .underlying_quote_ns = now};
}
void Sample(te::EstimatorJournal& journal, std::uint64_t now, te::EstimatorObservation observation) {
    CHECK(journal.OnSample(now, std::span(&observation, 1)));
}

void ModelsAndKnownScores() {
    Directory directory("values");
    auto settings = Settings();
    settings.models.push_back({.id = "ewma", .kind = "ewma", .half_life_seconds = 60, .min_observations = 2});
    settings.models.push_back({.id = "rolling", .kind = "rolling", .window_seconds = 120, .min_observations = 2});
    te::EstimatorJournal journal;
    CHECK(journal.Begin(directory.path.string(), settings, "source\n\"quoted\"\\path"));
    Sample(journal, 0, Observation(0, .2));
    Sample(journal, 60*S, Observation(60*S, .4));
    Sample(journal, 120*S, Observation(120*S, .6));
    CHECK(journal.Finish(120*S));
    CHECK(journal.Finish(120*S));
    const auto forecasts = Read(directory, "forecasts.tsv");
    const auto scores = Read(directory, "scores.tsv");
    CHECK(forecasts.size() == 9 && scores.size() == 9);
    CHECK(Near(ById(forecasts, "1").at("predicted_iv"), .2));
    CHECK(ById(forecasts, "2").at("predicted_iv").empty());
    CHECK(ById(scores, "2").at("score_status") == "model_not_ready");
    CHECK(Near(ById(forecasts, "5").at("predicted_iv"), .3));
    CHECK(Near(ById(forecasts, "6").at("predicted_iv"), .3));
    CHECK(Near(ById(forecasts, "8").at("predicted_iv"), .45));
    CHECK(Near(ById(forecasts, "9").at("predicted_iv"), .5));
    CHECK(Near(ById(scores, "1").at("actual_iv"), .4));
    CHECK(Near(ById(scores, "1").at("error_iv"), -.2));
    CHECK(Near(ById(scores, "5").at("baseline_predicted_iv"), .4));
    CHECK(Near(ById(scores, "5").at("baseline_abs_error_iv"), .2));
    CHECK(ById(scores, "9").at("score_status") == "unfinished_horizon");
    CHECK(Read(directory, "observations.tsv").size() == 3);
    CHECK(Read(directory, "instruments.tsv").size() == 1);
}

void CrossedTargetUsesPastOnly() {
    Directory directory("causal");
    auto settings = Settings();
    settings.horizons_seconds = {90};
    te::EstimatorJournal journal;
    CHECK(journal.Begin(directory.path.string(), settings));
    Sample(journal, 0, Observation(0, .2));
    Sample(journal, 120*S, Observation(120*S, .9));
    CHECK(journal.Finish(120*S));
    const auto scores = Read(directory, "scores.tsv");
    CHECK(ById(scores, "1").at("target_observation_id") == "1");
    CHECK(Near(ById(scores, "1").at("actual_iv"), .2));
    CHECK(Near(ById(scores, "1").at("error_iv"), 0));
}

void StaleAndInvalidTargets() {
    for (int scenario = 0; scenario < 4; ++scenario) {
        Directory directory("invalid");
        auto settings = Settings();
        settings.horizons_seconds = {120};
        if (scenario == 0) settings.max_quote_age_seconds = 30;
        te::EstimatorJournal journal;
        CHECK(journal.Begin(directory.path.string(), settings));
        Sample(journal, 0, Observation(0, .2));
        if (scenario == 1) {
            auto invalid = Observation(60*S, .4);
            invalid.status = "crossed_book";
            Sample(journal, 60*S, invalid);
        } else if (scenario == 2) {
            CHECK(journal.OnSample(60*S, {}));
        } else if (scenario == 3) {
            auto stale = Observation(120*S, .4);
            stale.underlying_quote_ns = 0;
            // A future-dated quote timestamp is not usable at the target.
            stale.option_quote_ns = 121*S;
            Sample(journal, 120*S, stale);
        }
        Sample(journal, 180*S, Observation(180*S, .9));
        CHECK(journal.Finish(180*S));
        const auto scores = Read(directory, "scores.tsv");
        CHECK(ById(scores, "1").at("score_status") == "missing_target_quote");
        CHECK(ById(scores, "1").at("actual_iv").empty());
    }
}

void ExpirySessionAndUnfinished() {
    for (int scenario = 0; scenario < 3; ++scenario) {
        Directory directory("ends");
        auto settings = Settings();
        te::EstimatorJournal journal;
        CHECK(journal.Begin(directory.path.string(), settings));
        auto observation = Observation(0, .2);
        if (scenario == 0) observation.instrument.expiry_ns = 60*S;
        if (scenario == 1) observation.valid_until_ns = 60*S;
        Sample(journal, 0, observation);
        CHECK(journal.Finish((scenario == 1 ? 60 : 30)*S));
        const auto scores = Read(directory, "scores.tsv");
        CHECK(scores.size() == 1);
        const std::array expected{"expired_before_target", "session_closed", "unfinished_horizon"};
        CHECK(scores[0].at("score_status") == expected[scenario]);
    }
    Directory directory("finish-asof");
    te::EstimatorJournal journal;
    CHECK(journal.Begin(directory.path.string(), Settings()));
    Sample(journal, 0, Observation(0, .2));
    CHECK(journal.Finish(70*S));
    CHECK(Read(directory, "scores.tsv")[0].at("score_status") == "scored");
}

void TargetInLaterSession() {
    Directory directory("next-session");
    auto settings = Settings();
    settings.horizons_seconds = {86400};
    te::EstimatorJournal journal;
    CHECK(journal.Begin(directory.path.string(), settings));
    auto origin = Observation(0, .2);
    origin.valid_until_ns = 3600*S;
    Sample(journal, 0, origin);
    auto target = Observation(86400*S, .4);
    target.valid_until_ns = 90000*S;
    Sample(journal, 86400*S, target);
    CHECK(journal.Finish(86400*S));
    const auto forecasts = Read(directory, "forecasts.tsv");
    const auto scores = Read(directory, "scores.tsv");
    CHECK(Near(ById(forecasts, "1").at("predicted_iv"), .2));
    CHECK(ById(scores, "1").at("score_status") == "scored");
    CHECK(Near(ById(scores, "1").at("actual_iv"), .4));
    CHECK(ById(scores, "2").at("score_status") == "unfinished_horizon");
}

void ZeroAndWarmupReset() {
    Directory directory("zero");
    auto settings = Settings();
    settings.models = {{.id = "ewma", .kind = "ewma", .half_life_seconds = 60, .min_observations = 2}};
    te::EstimatorJournal journal;
    CHECK(journal.Begin(directory.path.string(), settings));
    Sample(journal, 0, Observation(0, .2));
    auto invalid = Observation(60*S, .3);
    invalid.iv_mid = std::numeric_limits<double>::quiet_NaN();
    Sample(journal, 60*S, invalid);
    Sample(journal, 120*S, Observation(120*S, 0));
    Sample(journal, 180*S, Observation(180*S, 0));
    CHECK(journal.Finish(180*S));
    const auto forecasts = Read(directory, "forecasts.tsv");
    CHECK(ById(forecasts, "3").at("status") == "warmup");
    CHECK(Near(ById(forecasts, "4").at("predicted_iv"), 0));
    CHECK(Read(directory, "observations.tsv")[1].at("iv_mid").empty());
}

void IdentityAndCadence() {
    Directory directory("identity");
    auto settings = Settings();
    settings.forecast_seconds = 120;
    te::EstimatorJournal journal;
    CHECK(journal.Begin(directory.path.string(), settings));
    auto initial = Observation(0, .2);
    initial.instrument.underlying_id.clear();
    initial.status = "missing_future";
    Sample(journal, 0, initial);
    Sample(journal, 60*S, Observation(60*S, .3));
    Sample(journal, 120*S, Observation(120*S, .4));
    CHECK(journal.Finish(120*S));
    const auto instruments = Read(directory, "instruments.tsv");
    CHECK(instruments.size() == 1 && instruments[0].at("underlying_id") == "future");
    CHECK(Read(directory, "forecasts.tsv").size() == 2);
}

void BadInputsAndIo() {
    auto settings = Settings();
    settings.models.push_back(settings.models.front());
    CHECK(!te::ValidateEstimatorSettings(settings));
    settings = Settings();
    settings.horizons_seconds = {60, 60};
    CHECK(!te::ValidateEstimatorSettings(settings));
    settings = Settings();
    settings.forecast_seconds = 1;
    CHECK(!te::ValidateEstimatorSettings(settings));

    Directory directory("reject");
    te::EstimatorJournal journal;
    CHECK(journal.Begin(directory.path.string(), Settings()));
    Sample(journal, 60*S, Observation(60*S, .3));
    auto observation = Observation(30*S, .2);
    CHECK(!journal.OnSample(30*S, std::span(&observation, 1)));
    CHECK(!journal.Finish(60*S));
    te::EstimatorJournal collision;
    CHECK(!collision.Begin(directory.path.string(), Settings()));

    Directory invalid_path("io");
    std::ofstream(invalid_path.path / "file") << "existing";
    te::EstimatorJournal bad_io;
    CHECK(!bad_io.Begin((invalid_path.path / "file" / "nested").string(), Settings()));

    Directory malformed("tsv");
    te::EstimatorJournal bad_tsv;
    CHECK(bad_tsv.Begin(malformed.path.string(), Settings()));
    observation = Observation(0, .2);
    observation.instrument.option_id = "option\tforged";
    CHECK(!bad_tsv.OnSample(0, std::span(&observation, 1)));
    CHECK(!bad_tsv.Finish(0));

    te::IvEstimator model({.id = "ewma", .kind = "ewma", .half_life_seconds = 60, .min_observations = 1});
    CHECK(model.Observe(60*S, .2));
    CHECK(!model.Observe(30*S, .8));
    CHECK(!model.Observe(120*S, std::numeric_limits<double>::infinity()));
    CHECK(model.Forecast() && std::abs(*model.Forecast() - .2) < 1e-12);
}

}  // namespace

int main() {
    ModelsAndKnownScores();
    CrossedTargetUsesPastOnly();
    StaleAndInvalidTargets();
    ExpirySessionAndUnfinished();
    TargetInLaterSession();
    ZeroAndWarmupReset();
    IdentityAndCadence();
    BadInputsAndIo();
    if (failures) std::cerr << failures << " failures\n";
    return failures ? 1 : 0;
}
