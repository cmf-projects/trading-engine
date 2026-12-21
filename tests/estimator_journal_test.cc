#include "estimator/checkpoint.hpp"
#include "estimator/ensemble.hpp"
#include "estimator/evaluator.hpp"
#include "estimator/journal.hpp"
#include "estimator/model.hpp"
#include "estimator/rv_journal.hpp"
#include "estimator/rv_model.hpp"

#include <json-c/json.h>

#include <array>
#include <chrono>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <limits>
#include <map>
#include <memory>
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

void HorizonDependentMeanReversion() {
    Directory directory("mean-reversion");
    auto settings = Settings();
    settings.horizons_seconds = {60, 120};
    settings.models.push_back({.id = "mr", .kind = "mean_reversion", .half_life_seconds = 60,
                               .min_observations = 2, .reversion_half_life_seconds = 60});
    te::EstimatorJournal journal;
    CHECK(journal.Begin(directory.path.string(), settings));
    Sample(journal, 0, Observation(0, .2));
    Sample(journal, 60*S, Observation(60*S, .4));
    Sample(journal, 120*S, Observation(120*S, .6));
    Sample(journal, 180*S, Observation(180*S, .9));
    Sample(journal, 240*S, Observation(240*S, .8));
    auto invalid = Observation(300*S, .7);
    invalid.status = "stale_quote";
    Sample(journal, 300*S, invalid);
    Sample(journal, 360*S, Observation(360*S, .1));
    Sample(journal, 420*S, Observation(420*S, .3));
    Sample(journal, 480*S, Observation(480*S, .5));
    CHECK(journal.Finish(480*S));

    const auto forecasts = Read(directory, "forecasts.tsv");
    const auto scores = Read(directory, "scores.tsv");
    // At t=120 the lagged EWMA is .3 and the current IV is .6.
    CHECK(ById(forecasts, "7").at("status") == "warmup");
    CHECK(Near(ById(forecasts, "9").at("predicted_iv"), .6));
    CHECK(Near(ById(forecasts, "10").at("predicted_iv"), .6));
    CHECK(ById(forecasts, "11").at("horizon_seconds") == "60");
    CHECK(ById(forecasts, "12").at("horizon_seconds") == "120");
    CHECK(Near(ById(forecasts, "11").at("predicted_iv"), .45));
    CHECK(Near(ById(forecasts, "12").at("predicted_iv"), .375));
    CHECK(Near(ById(scores, "11").at("actual_iv"), .9));
    CHECK(Near(ById(scores, "12").at("actual_iv"), .8));
    CHECK(Near(ById(scores, "12").at("baseline_predicted_iv"), .6));

    // A bad observation discards old IV history and restarts warmup.
    CHECK(ById(forecasts, "23").at("status") == "invalid_observation");
    CHECK(ById(forecasts, "31").at("status") == "warmup");
    CHECK(Near(ById(forecasts, "35").at("predicted_iv"), .35));
    CHECK(Near(ById(forecasts, "36").at("predicted_iv"), .275));
}

void IntegratedVarianceTargets() {
    Directory directory("rv");
    auto settings = Settings();
    settings.target = "rv";
    settings.horizons_seconds = {60, 120};
    settings.models = {{.id = "rolling", .kind = "rolling", .window_seconds = 120, .min_observations = 1},
                       {.id = "ewma", .kind = "ewma", .half_life_seconds = 60, .min_observations = 1},
                       {.id = "garch", .kind = "garch11", .min_observations = 1,
                        .garch_omega = .00001, .garch_alpha = .2, .garch_beta = .5},
                       {.id = "heston", .kind = "heston", .min_observations = 1,
                        .heston_theta = .0001, .heston_kappa = .1, .heston_relative_variance = .5},
                       {.id = "hw", .kind = "hull_white", .min_observations = 1,
                        .hull_white_initial_variance = .0001, .hull_white_xi = .1},
                       {.id = "scott", .kind = "scott", .min_observations = 1,
                        .scott_theta = .0001, .scott_kappa = .1, .scott_log_variance_var = .5},
                       {.id = "fast_slow", .kind = "fast_slow", .window_seconds = 120,
                        .half_life_seconds = 60, .min_observations = 1, .reversion_half_life_seconds = 60}};
    te::RvJournal journal;
    CHECK(journal.Begin(directory.path.string(), settings));
    const auto sample = [&](int time, double log_price, std::string status = "ok") {
        const te::RvObservation row{.future_id = "future", .expiry = 20300101, .last_trade_ns = 1200*S,
            .valid_until_ns = 480*S, .mid = 100 * std::exp(log_price), .quote_ns = time*S, .status = std::move(status)};
        CHECK(journal.OnSample(time*S, std::span(&row, 1)));
    };
    sample(0, 0);
    sample(60, .01);
    sample(120, .03);
    sample(180, .06);
    sample(240, .095, "stale_quote");
    sample(300, .2);
    sample(360, .21);
    sample(420, .22);
    CHECK(journal.Finish());

    const auto forecasts = Read(directory, "forecasts.tsv");
    const auto scores = Read(directory, "scores.tsv");
    const auto at = [&](int origin, int horizon, const std::string& model) -> const Row& {
        for (const auto& row : forecasts) {
            if (row.at("origin_ts_ns") == std::to_string(origin*S) &&
                row.at("horizon_seconds") == std::to_string(horizon) && row.at("estimator_id") == model)
                return row;
        }
        throw std::runtime_error("missing RV forecast");
    };
    const auto score = [&](int origin, int horizon, const std::string& model) -> const Row& {
        return ById(scores, at(origin, horizon, model).at("forecast_id"));
    };

    CHECK(at(0, 60, "rolling").at("status") == "warmup");
    CHECK(Near(at(60, 120, "rolling").at("predicted_variance"), .0002));
    CHECK(Near(at(60, 120, "ewma").at("predicted_variance"), .0002));
    const double first = .00001 + .2 * .0001 + .5 * (.00001 / .3);
    CHECK(Near(at(60, 60, "garch").at("predicted_variance"), first));
    CHECK(Near(at(60, 120, "garch").at("predicted_variance"), first + .00001 + .7 * first));
    CHECK(Near(score(60, 60, "garch").at("actual_variance"), .0004));
    CHECK(score(60, 60, "garch").at("target_observation_id") == "3");
    CHECK(score(60, 60, "garch").at("fact_ts_ns") == std::to_string(120*S));
    CHECK(score(60, 60, "garch").at("fact_available_ts_ns") == std::to_string(120*S));
    CHECK(at(300, 60, "fast_slow").at("model_status") == "missing_data");
    CHECK(at(300, 60, "fast_slow").at("last_observation_ts_ns") == std::to_string(180*S));
    CHECK(at(300, 60, "fast_slow").at("future_quote_age_ns") == std::to_string(120*S));
    CHECK(at(300, 60, "fast_slow").at("origin_ts_ns") == std::to_string(300*S));
    CHECK(at(300, 60, "fast_slow").at("predicted_variance").empty());
    CHECK(score(120, 120, "fast_slow").at("fact_available_ts_ns").empty());
    for (const auto& model : settings.models) {
        CHECK(Near(score(60, 120, model.id).at("actual_variance"), .0013));
        CHECK(score(120, 120, model.id).at("score_status") == "gap_in_target");
        CHECK(at(300, 60, model.id).at("status") == "warmup");
        CHECK(at(420, 60, model.id).at("status") == "session_closed_before_target");
    }
    CHECK(Near(score(360, 60, "rolling").at("actual_variance"), .0001));
    CHECK(Near(at(360, 60, "garch").at("predicted_variance"), first));
    CHECK(Near(at(360, 60, "heston").at("predicted_variance"), .0001));
    CHECK(Near(at(360, 60, "hw").at("predicted_variance"), .0001));
    CHECK(Near(at(360, 60, "scott").at("predicted_variance"), .0001));
    const double fast = .0005, slow = .0003375;
    CHECK(Near(at(360, 60, "fast_slow").at("predicted_variance"), slow + (fast - slow) * .5 / std::log(2.)));
}

void GarchEgarchAndHarModels() {
    const te::EstimatorModelSettings garch{.id = "garch22", .kind = "garch", .min_observations = 1,
        .garch_omega = .00002, .garch_alpha_lags = {.12, .08}, .garch_beta_lags = {.50, .10}};
    te::RvEstimator garch_model(garch, 60);
    CHECK(!garch_model.Forecast(1));
    garch_model.Observe(.04);
    const double steady = .0001;
    const double first = .00002 + .12 * .0016 + .08 * steady + .60 * steady;
    const double second = .00002 + .62 * first + .08 * .0016 + .10 * steady;
    const double third = .00002 + .62 * second + .18 * first;
    CHECK(std::abs(garch_model.Forecast(3).value_or(-1) - (first + second + third)) < 1e-14);
    garch_model.OnGap();
    garch_model.Observe(-.04);
    CHECK(std::abs(garch_model.Forecast(1).value_or(-1) - first) < 1e-14);

    const te::EstimatorModelSettings egarch{.id = "egarch", .kind = "egarch11", .min_observations = 1,
        .egarch_omega = .3 * std::log(steady), .egarch_alpha = 0, .egarch_gamma = -.2, .egarch_beta = .7};
    te::RvEstimator down(egarch, 60), up(egarch, 60);
    down.Observe(-.02);
    up.Observe(.02);
    const double expected = steady * (std::exp(.4) + std::exp(.7 * .4 + .02) +
        std::exp(.7 * .7 * .4 + .02 * (1 + .7 * .7)));
    CHECK(std::abs(down.Forecast(3).value_or(-1) - expected) < 1e-14);
    CHECK(down.Forecast(3) > up.Forecast(3));

    const te::EstimatorModelSettings har{.id = "har", .kind = "har", .min_observations = 1,
        .har_windows_seconds = {60, 120, 180},
        .har_coefficients = {{60, {0, 1, 0, 0}}, {120, {1e-5, 0, .5, .5}}}};
    te::RvEstimator har_model(har, 60);
    har_model.Observe(.01);
    har_model.Observe(.02);
    CHECK(!har_model.Forecast(1));
    har_model.Observe(.03);
    const double predicted = 2 * (1e-5 + .5 * (.0004 + .0009) / 2 + .5 * (.0001 + .0004 + .0009) / 3);
    CHECK(std::abs(har_model.Forecast(1).value_or(-1) - .0009) < 1e-14);
    CHECK(std::abs(har_model.Forecast(2).value_or(-1) - predicted) < 1e-14);
    har_model.OnGap();
    CHECK(!har_model.Forecast(2));
}

void HestonProjection() {
    constexpr double theta = 1e-4, kappa = .25, d = .7;
    te::EstimatorModelSettings settings{.id = "h", .kind = "heston", .min_observations = 2,
        .heston_theta = theta, .heston_kappa = kappa, .heston_relative_variance = d};
    te::RvEstimator model(settings, 60);
    model.Observe(.02);
    CHECK(!model.Forecast(1));
    model.Observe(-.005);

    // Independent batch projection: invert the covariance matrix of two
    // consecutive squared returns, then project the future integral on both.
    const double a = std::exp(-kappa), b = (1 - a) / kappa;
    const double diagonal = 2 + 6 * d * (kappa - 1 + a) / (kappa * kappa);
    const double off_diagonal = d * b * b;
    const double det = diagonal * diagonal - off_diagonal * off_diagonal;
    const double first = (diagonal * (.0004 - theta) - off_diagonal * (.000025 - theta)) / det;
    const double second = (diagonal * (.000025 - theta) - off_diagonal * (.0004 - theta)) / det;
    for (int steps : {1, 5, 15, 30}) {
        const double integral = (1 - std::exp(-kappa * steps)) / kappa;
        const double expected = steps * theta + d * b * integral * (a * first + second);
        CHECK(std::abs(model.Forecast(steps).value_or(-1) - expected) < 1e-16);
    }
    const auto original = model.Forecast(5);
    model.OnGap();
    model.Observe(-.02);
    CHECK(!model.Forecast(5));
    model.Observe(.005);
    CHECK(model.Forecast(5) == original);

    settings.heston_relative_variance = 0;
    te::RvEstimator constant(settings, 60);
    constant.Observe(0);
    constant.Observe(.5);
    CHECK(std::abs(constant.Forecast(30).value_or(-1) - 30 * theta) < 1e-16);

    settings.heston_relative_variance = 1;
    for (double speed : {1e-10, 1.0}) {
        settings.heston_kappa = speed;
        te::RvEstimator quiet(settings, 60);
        for (int i = 0; i < 10000; ++i) quiet.Observe(0);
        const double forecast = quiet.Forecast(30).value_or(-1);
        CHECK(forecast > 0 && forecast < 30 * theta);
    }
}

void HullWhiteProjection() {
    constexpr double v0 = 1e-4, xi = .5, q = xi * xi;
    te::EstimatorModelSettings settings{.id = "hw", .kind = "hull_white", .min_observations = 2,
        .hull_white_initial_variance = v0, .hull_white_xi = xi};
    te::RvEstimator model(settings, 60);
    model.Observe(.02);
    CHECK(!model.Forecast(1));
    model.Observe(-.005);

    // Batch projection on (r1², r2²). Unlike Heston, E[V²] grows between steps.
    const double growth = std::exp(q);
    const double a = (growth - 1) / q, b = 2 * (growth - 1 - q) / (q * q);
    const double d1 = 3 * b - 1, d2 = 3 * b * growth - 1, off = a - 1;
    const double det = d1 * d2 - off * off;
    const double first = (d2 * (.0004 - v0) - off * (.000025 - v0)) / det;
    const double second = (d1 * (.000025 - v0) - off * (.0004 - v0)) / det;
    const double projected = v0 + (a - 1) * first + (growth * a - 1) * second;
    for (int steps : {1, 5, 15, 30})
        CHECK(std::abs(model.Forecast(steps).value_or(-1) - steps * projected) < 1e-16);

    const auto original = model.Forecast(30);
    model.OnGap();
    model.Observe(-.02);
    CHECK(!model.Forecast(30));
    model.Observe(.005);
    CHECK(model.Forecast(30) == original);

    settings.hull_white_xi = 0;
    te::RvEstimator constant(settings, 60);
    constant.Observe(.5);
    constant.Observe(0);
    CHECK(constant.Forecast(30) == 30 * v0);

    // A direct second moment would overflow at xi = 1 on this history.
    for (double speed : {1e-8, .01, 1.0}) {
        settings.hull_white_xi = speed;
        te::RvEstimator long_run(settings, 60);
        for (int i = 0; i < 10000; ++i) long_run.Observe(i % 2 ? .02 : 0);
        const double prediction = long_run.Forecast(30).value_or(-1);
        CHECK(prediction > 0 && prediction <= 30 * .0004);
    }
}

void ScottProjection() {
    constexpr double theta = 1e-4, kappa = .23, q = 2;
    te::EstimatorModelSettings settings{.id = "scott", .kind = "scott", .min_observations = 3,
        .scott_theta = theta, .scott_kappa = kappa, .scott_log_variance_var = q};
    te::RvEstimator model(settings, 60);
    model.Observe(.02);
    model.Observe(-.005);
    CHECK(!model.Forecast(1));
    model.Observe(.015);

    // Independent batch projection. Integrate the exact expOU kernel with
    // Simpson's rule on each half of the triangular lag distribution.
    const auto covariance = [&](int lag) {
        constexpr int n = 1000;
        double sum = 0;
        for (int i = -n; i <= n; ++i) {
            const double x = static_cast<double>(i) / n;
            const double kernel = std::expm1(q * std::exp(-kappa * std::abs(lag + x)));
            sum += (i % 2 ? 4 : 2) * (1 - std::abs(x)) * kernel;
        }
        return sum / (3 * n);
    };
    // Invert the symmetric Toeplitz covariance of three observed squares.
    const double a = 2 + 3 * covariance(0), b = covariance(1), c = covariance(2);
    const double det = a * (a*a - c*c) - 2 * b*b * (a - c);
    const double x = .0004 - theta, y = .000025 - theta, z = .000225 - theta;
    const double first = ((a*a - b*b)*x + b*(c - a)*y + (b*b - a*c)*z) / det;
    const double second = (b*(c - a)*(x + z) + (a*a - c*c)*y) / det;
    const double third = ((b*b - a*c)*x + b*(c - a)*y + (a*a - b*b)*z) / det;
    double expected = 0;
    for (int h = 1; h <= 30; ++h) {
        expected += theta + first * covariance(h + 2) + second * covariance(h + 1) + third * covariance(h);
        CHECK(std::abs(model.Forecast(h).value_or(-1) - expected) < 1e-14);
    }
    const auto original = model.Forecast(30);
    model.OnGap();
    model.Observe(-.02);
    model.Observe(.005);
    CHECK(!model.Forecast(1));
    model.Observe(-.015);
    CHECK(model.Forecast(30) == original);

    settings.scott_log_variance_var = 0;
    te::RvEstimator constant(settings, 60);
    for (double r : {.02, .1, 0.0}) constant.Observe(r);
    CHECK(constant.Forecast(30) == 30 * theta);

    settings.scott_log_variance_var = q;
    for (double rate : {1e-10, .005, 1.0}) {
        settings.scott_kappa = rate;
        te::RvEstimator long_run(settings, 60);
        for (int i = 0; i < 10000; ++i) long_run.Observe(i % 2 ? .02 : 0);
        const double prediction = long_run.Forecast(30).value_or(-1);
        CHECK(prediction > 0 && prediction <= 30 * .0004);
    }
}

void RvShockAndRecovery() {
    const std::vector<te::EstimatorModelSettings> models{
        {.id = "rolling", .kind = "rolling", .window_seconds = 3600},
        {.id = "ewma", .kind = "ewma", .half_life_seconds = 1800},
        {.id = "fast_slow", .kind = "fast_slow", .window_seconds = 3600, .half_life_seconds = 86400},
        {.id = "garch11", .kind = "garch11", .garch_omega = 5e-8, .garch_alpha = .1, .garch_beta = .85},
        {.id = "garch22", .kind = "garch", .garch_omega = 5e-8,
         .garch_alpha_lags = {.08, .02}, .garch_beta_lags = {.65, .2}},
        {.id = "egarch", .kind = "egarch11", .egarch_omega = .1 * std::log(1e-6),
         .egarch_alpha = .12, .egarch_gamma = -.04, .egarch_beta = .9},
        {.id = "har", .kind = "har", .har_windows_seconds = {300, 900, 3600},
         .har_coefficients = {{300, {0, .5, .3, .2}}}},
        {.id = "heston", .kind = "heston", .heston_theta = 1e-6, .heston_kappa = .05,
         .heston_relative_variance = .5},
        {.id = "hw", .kind = "hull_white", .hull_white_initial_variance = 1e-6, .hull_white_xi = .1},
        {.id = "scott", .kind = "scott", .scott_theta = 1e-6, .scott_kappa = .05, .scott_log_variance_var = .5},
    };
    for (const auto& settings : models) {
        te::RvEstimator model(settings, 60);
        const auto regime = [&](int count, double magnitude) {
            for (int i = 0; i < count; ++i) model.Observe(i % 2 ? magnitude : -magnitude);
            return model.Forecast(5).value_or(-1);
        };
        const double quiet = regime(120, .001);
        const double shock = regime(1, .006);
        const double recovered = regime(180, .001);
        const double sustained = regime(120, .004);
        const double after = regime(180, .001);
        CHECK(quiet > 0 && shock > quiet && std::isfinite(shock));
        CHECK(recovered > 0 && recovered < shock);
        CHECK(sustained > recovered && std::isfinite(sustained));
        CHECK(after > 0 && after < sustained);
    }
}

void TrainedRvForecastsRespectCutoffAndContract() {
    Directory directory("rv-fit-scope");
    auto settings = Settings();
    settings.target = "rv";
    settings.models = {{.id = "fit", .kind = "garch11", .min_observations = 1, .garch_omega = 1e-5,
        .training = te::RvTrainingPeriod{"future", 60, 0, 120*S}}};
    te::RvJournal journal;
    CHECK(journal.Begin(directory.path.string(), settings));
    for (const auto now : {0*S, 60*S, 120*S, 180*S}) {
        const te::RvObservation row{.future_id = "future", .expiry = 20300101, .last_trade_ns = 1200*S,
            .valid_until_ns = 1200*S, .mid = 100, .quote_ns = now};
        auto other = row;
        other.future_id = "other";
        const std::array rows{row, other};
        CHECK(journal.OnSample(now, rows));
    }
    CHECK(journal.Finish());
    const auto forecasts = Read(directory, "forecasts.tsv");
    for (const auto& row : forecasts) {
        const std::string expected = row.at("future_id") == "other" ? "outside_training_scope" :
            std::stoull(row.at("origin_ts_ns")) < 120*S ? "pre_training_cutoff" : "ok";
        CHECK(row.at("status") == expected);
    }
}

void CrossedTargetUsesPastOnly() {
    Directory directory("causal");
    auto settings = Settings();
    settings.horizons_seconds = {90};
    settings.max_quote_age_seconds = 90;
    te::EstimatorJournal journal;
    CHECK(journal.Begin(directory.path.string(), settings));
    Sample(journal, 0, Observation(0, .20));
    Sample(journal, 120*S, Observation(120*S, .24));
    auto exact = Observation(210*S, .22);
    exact.underlying_quote_ns = 210*S - 1;
    Sample(journal, 210*S, exact);
    Sample(journal, 330*S, Observation(330*S, .23));
    CHECK(journal.Finish(420*S));
    const auto forecasts = Read(directory, "forecasts.tsv");
    const auto scores = Read(directory, "scores.tsv");
    CHECK(forecasts.size() == 4 && scores.size() == 4);
    const auto origin = [&](const char* id) { return ById(forecasts, id).at("origin_observation_id"); };

    // Both the crossed target at 90s and the final target at 420s reuse the
    // origin at the age limit. The quote at 120s cannot affect the first score.
    for (const auto* id : {"1", "4"}) {
        const auto& score = ById(scores, id);
        CHECK(score.at("score_status") == "scored");
        CHECK(score.at("target_observation_id") == origin(id));
        CHECK(score.at("reused_origin") == "1");
        CHECK(Near(score.at("error_iv"), 0));
        CHECK(Near(score.at("baseline_abs_error_iv"), 0));
    }
    CHECK(ById(scores, "1").at("fact_ts_ns") == "0");
    CHECK(ById(scores, "1").at("fact_available_ts_ns") == std::to_string(120*S));
    CHECK(ById(scores, "4").at("fact_available_ts_ns") == std::to_string(420*S));
    CHECK(Near(ById(scores, "1").at("actual_iv"), .20));
    CHECK(Near(ById(scores, "4").at("actual_iv"), .23));

    // A snapshot exactly at 210s is already visible for the second score.
    const auto& on_time = ById(scores, "2");
    CHECK(on_time.at("score_status") == "scored");
    CHECK(on_time.at("reused_origin") == "0");
    CHECK(on_time.at("fact_ts_ns") == on_time.at("fact_available_ts_ns"));
    CHECK(on_time.at("target_observation_id") == origin("3"));
    CHECK(on_time.at("target_observation_id") != origin("2"));
    CHECK(Near(on_time.at("actual_iv"), .22));
    CHECK(Near(on_time.at("baseline_abs_error_iv"), .02));

    // At 300s the underlying quote is one nanosecond too old. The journal
    // retains the candidate ID even though the score is unavailable.
    const auto& stale = ById(scores, "3");
    CHECK(stale.at("target_observation_id") == origin("3"));
    CHECK(stale.at("score_status") == "missing_target_quote");
    CHECK(stale.at("actual_iv").empty());
    CHECK(stale.at("fact_available_ts_ns").empty() && stale.at("reused_origin").empty());
    CHECK(stale.at("error_iv").empty());
    CHECK(stale.at("baseline_abs_error_iv").empty());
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

void BoundIvAndConsumerRefusal() {
    using namespace te::estimator;
    using namespace std::chrono_literals;
    Directory directory("bound-iv");
    auto settings = Settings();
    settings.horizons_seconds = {60, 180};
    Timestamp now{60*S};
    auto model = MakeIvEstimator(settings.models.front(), [&] { return now; });
    te::EstimatorJournal journal;
    CHECK(journal.Begin(directory.path.string(), settings));
    const SourceTimes times{now, Timestamp{50*S}, Timestamp{57*S}};
    CHECK(journal.Bind("option", *model, [&] { return times; }));
    auto row = Observation(now.ns, .25);
    row.instrument.expiry_ns = 240*S;
    row.option_quote_ns = 50*S;
    row.underlying_quote_ns = 57*S;
    CHECK(model->Observe({now, row.iv_mid, Timestamp{50*S}, Timestamp{57*S}}));

    Evaluator evaluator;
    CHECK(evaluator.Due(now.ns, 60));
    CHECK(!evaluator.Due(now.ns, 60));
    CHECK(!evaluator.Due(120*S - 1, 60));
    CHECK(evaluator.Request(*model, 60, row).Issued() == .25);
    Sample(journal, now.ns, row);
    CHECK(evaluator.Request(*model, 60, row).Issued() == .25);
    CHECK(model->Forecast(180s).prediction.value().iv == .25);

    // The engine skipped a model update. The previous good forecast cannot
    // be published a second time under the new interval.
    now = {120*S};
    row = Observation(now.ns, .4);
    row.instrument.expiry_ns = 240*S;
    Sample(journal, now.ns, row);
    CHECK(model->Forecast(60s).last_observation == Timestamp{60*S});
    CHECK(journal.Finish(now.ns));
    const auto forecasts = Read(directory, "forecasts.tsv");
    const auto scores = Read(directory, "scores.tsv");
    CHECK(forecasts.size() == 4 && scores.size() == 4);
    const auto& issued = forecasts.at(0);
    CHECK(issued.at("request_ts_ns") == std::to_string(60*S));
    CHECK(issued.at("observation_age_ns") == "0");
    CHECK(issued.at("option_quote_age_ns") == std::to_string(10*S));
    CHECK(issued.at("future_quote_age_ns") == std::to_string(3*S));
    CHECK(issued.at("model_origin_ts_ns") == issued.at("origin_ts_ns"));
    CHECK(issued.at("model_target_ts_ns") == issued.at("target_ts_ns"));
    CHECK(issued.at("consumer_status") == "accepted");
    CHECK(Near(ById(scores, "1").at("error_iv"), -.15));
    const auto& refused = forecasts.at(1);
    CHECK(refused.at("model_status") == "ok" && Near(refused.at("model_prediction"), .25));
    CHECK(refused.at("consumer_status") == "expired_before_target" && refused.at("predicted_iv").empty());
    CHECK(ById(scores, "2").at("error_iv").empty());
    CHECK(forecasts.at(2).at("model_origin_ts_ns") == std::to_string(60*S));
    CHECK(forecasts.at(2).at("origin_ts_ns") == std::to_string(120*S));
    CHECK(forecasts.at(2).at("predicted_iv").empty());
    CHECK(forecasts.at(2).at("consumer_status") == "interval_mismatch");
    CHECK(forecasts.at(2).at("option_quote_age_ns") == std::to_string(70*S));
    CHECK(forecasts.at(2).at("future_quote_age_ns") == std::to_string(63*S));
    Directory other("duplicate-binding");
    te::EstimatorJournal invalid;
    CHECK(invalid.Begin(other.path.string(), settings));
    CHECK(invalid.Bind("one", *model, [&] { return times; }));
    CHECK(!invalid.Bind("two", *model, [&] { return times; }));
}

void IndependentRvTargets() {
    using namespace te::estimator;
    RvTargets targets;
    std::map<std::uint64_t, double> facts;
    const auto emit = [&](std::uint64_t id, std::string_view status, std::optional<Fact> fact,
                          std::optional<double>) {
        CHECK(status == "scored" && fact);
        if (fact) CHECK(facts.emplace(id, fact->value).second);
    };
    targets.Track(3*S, 1, 0);
    targets.Advance(S, 1, 1., emit);
    targets.Track(3*S, 2, 0);
    constexpr double tiny = 1.e-20;
    targets.Advance(2*S, 2, tiny, emit);
    CHECK(facts.empty());
    auto saved = te::checkpoint::Archive::Create(2*S);
    targets.Checkpoint(saved);
    auto input = te::checkpoint::Archive::Parse(saved.Dump());
    RvTargets resumed;
    resumed.Checkpoint(input);
    resumed.Advance(3*S, 3, -tiny, emit);
    CHECK(resumed.Empty());
    CHECK(facts.size() == 2 && facts.at(1) == 1.);
    CHECK(facts.at(2) == static_cast<double>(2.L * tiny * tiny));
}

void LegacyRvTargets() {
    using te::checkpoint::Archive;
    struct LegacyForecast {
        void Checkpoint(Archive& archive) {
            archive.Match("id", 1);
            archive.Match("origin_variance", .125L);
            archive.Match("predicted", .25);
        }
    };
    for (bool open : {false, true}) {
        auto saved = Archive::Create(S);
        saved.Match("variance", .25L);
        std::map<std::uint64_t, std::vector<LegacyForecast>> pending;
        if (open) pending[2*S].emplace_back();
        saved.Field("pending", pending);
        auto input = Archive::Parse(saved.Dump());
        te::estimator::RvTargets targets;
        try {
            targets.Checkpoint(input);
            CHECK(!open && targets.Empty());
        } catch (const std::runtime_error& error) {
            CHECK(open && std::string_view(error.what()).contains("legacy RV checkpoint with open forecasts"));
        }
    }
}

void BoundRvPreparedReturns() {
    using namespace te::estimator;
    using namespace std::chrono_literals;
    Directory directory("bound-rv");
    auto settings = Settings();
    settings.target = "rv";
    settings.models = {{.id = "rolling", .kind = "rolling", .window_seconds = 60, .min_observations = 1}};
    Timestamp now{0};
    auto model = MakeRvEstimator(settings.models.front(), 60, "future", [&] { return now; });
    te::RvJournal journal;
    CHECK(journal.Begin(directory.path.string(), settings));
    SourceTimes times;
    CHECK(journal.Bind("future", *model, [&] { return times; }));
    const auto sample = [&](int time, std::optional<double> ret) {
        now = {time*S};
        // A constant mid distinguishes using the supplied return from recomputing it.
        const te::RvObservation row{.future_id = "future", .expiry = 20300101, .last_trade_ns = 600*S,
            .valid_until_ns = 600*S, .mid = 100, .quote_ns = now.ns, .prepared_log_return = ret};
        if (ret) {
            CHECK(model->Observe({now, ret, now}));
            times = {now, {}, now};
        }
        CHECK(journal.OnSample(now.ns, std::span(&row, 1)));
    };
    sample(0, {});
    sample(60, .01);
    sample(120, .02);
    sample(180, {});
    CHECK(model->Forecast(60s).last_observation == Timestamp{120*S});
    CHECK(journal.Finish());
    const auto forecasts = Read(directory, "forecasts.tsv");
    const auto scores = Read(directory, "scores.tsv");
    CHECK(forecasts.size() == 4 && scores.size() == 4);
    CHECK(Near(ById(forecasts, "2").at("predicted_variance"), .0001));
    CHECK(Near(ById(scores, "2").at("actual_variance"), .0004));
    CHECK(ById(scores, "3").at("score_status") == "gap_in_target");
    CHECK(ById(forecasts, "4").at("model_origin_ts_ns") == std::to_string(120*S));
    CHECK(ById(forecasts, "4").at("predicted_variance").empty());
    CHECK(ById(forecasts, "4").at("future_quote_age_ns") == std::to_string(60*S));
}

void PartialEnsembleWarmup() {
    using namespace te::estimator;
    Directory directory("ensemble-warmup");
    auto settings = Settings();
    settings.models.push_back({.id = "smooth", .kind = "ewma", .min_observations = 2});
    settings.ensemble = te::EnsembleSettings{"blend", {{"persistence", 1}, {"smooth", 3}}};
    Timestamp now{60*S};
    auto model = MakeIvEnsemble(settings, [&] { return now; });
    te::EstimatorJournal journal;
    CHECK(journal.Begin(directory.path.string(), settings));
    CHECK(journal.Bind("option", *model, [&] { return SourceTimes{now, now, now}; }));
    CHECK(model->Observe({now, .2, now, now}));
    Sample(journal, now.ns, Observation(now.ns, .2));
    CHECK(journal.Finish(now.ns));
    const auto forecasts = Read(directory, "forecasts.tsv");
    CHECK(forecasts.size() == 1 && forecasts[0].at("predicted_iv").empty());
    CHECK(ById(Read(directory, "scores.tsv"), "1").at("score_status") == "model_not_ready");
    const auto rows = Read(directory, "members.tsv");
    CHECK(rows.size() == 2);
    CHECK(rows.at(0).at("model_status") == "ok" && Near(rows.at(0).at("model_prediction"), .2));
    CHECK(rows.at(1).at("model_status") == "warmup" && rows.at(1).at("model_prediction").empty());
}

void CheckMemberJournal(const te::EstimatorSettings& settings, const Directory& full,
                        const Directory& prefix, const Directory& suffix) {
    if (!settings.ensemble) {
        CHECK(!std::filesystem::exists(full.path / "members.tsv"));
        return;
    }
    const auto& ensemble = *settings.ensemble;
    std::unique_ptr<json_object, decltype(&json_object_put)> manifest(
        json_object_from_file((full.path / "manifest.json").c_str()), json_object_put);
    auto* models = json_object_object_get(manifest.get(), "models");
    if (!json_object_is_type(models, json_type_array)) throw std::runtime_error("missing manifest models");
    CHECK(json_object_array_length(models) == 1);
    auto* model = json_object_array_get_idx(models, 0);
    const auto field = [](json_object* value, const char* key) {
        const auto* text = json_object_get_string(json_object_object_get(value, key));
        return std::string(text ? text : "");
    };
    CHECK(field(model, "id") == ensemble.id && field(model, "kind") == "ensemble");
    CHECK(field(model, "availability") == "require_all" && field(model, "aggregation") == "weighted_mean");
    auto* members = json_object_object_get(model, "members");
    if (!json_object_is_type(members, json_type_array)) throw std::runtime_error("missing manifest members");
    CHECK(json_object_array_length(members) == settings.models.size());
    for (std::size_t i = 0; i < settings.models.size(); ++i) {
        auto* member = json_object_array_get_idx(members, i);
        const auto& expected = settings.models[i];
        CHECK(field(member, "id") == expected.id && field(member, "kind") == expected.kind);
        CHECK(Near(field(member, "weight"), ensemble.weights.at(expected.id)));
    }
    // On resume only the parent forecast is replayed. Each request's
    // original diagnostics must appear in exactly one of the two segments.
    auto rows = Read(prefix, "members.tsv");
    const auto tail = Read(suffix, "members.tsv");
    rows.insert(rows.end(), tail.begin(), tail.end());
    CHECK(rows == Read(full, "members.tsv"));
    const auto forecasts = Read(full, "forecasts.tsv");
    CHECK(rows.size() == forecasts.size() * settings.models.size());
    std::size_t index = 0;
    for (const auto& forecast : forecasts) {
        CHECK(forecast.at("estimator_id") == ensemble.id);
        double weighted = 0, total = 0;
        for (const auto& expected : settings.models) {
            const auto& row = rows.at(index++);
            CHECK(row.at("forecast_id") == forecast.at("forecast_id"));
            CHECK(row.at("member_id") == expected.id);
            CHECK(row.at("request_ts_ns") == forecast.at("request_ts_ns"));
            CHECK(row.at("model_now_ts_ns") == forecast.at("request_ts_ns"));
            const double weight = ensemble.weights.at(expected.id);
            CHECK(Near(row.at("weight"), weight));
            if (forecast.at("status") != "ok") {
                CHECK(row.at("model_status") != "ok" && row.at("model_prediction").empty());
                continue;
            }
            CHECK(row.at("model_status") == "ok");
            CHECK(row.at("model_origin_ts_ns") == forecast.at("origin_ts_ns"));
            CHECK(row.at("last_observation_ts_ns") == forecast.at("origin_ts_ns"));
            CHECK(row.at("model_target_ts_ns") == forecast.at("target_ts_ns"));
            weighted += weight * std::stod(row.at("model_prediction"));
            total += weight;
        }
        if (total) CHECK(Near(forecast.at("model_prediction"), weighted / total));
    }
}

void ResumeIvJournal(bool ensemble) {
    using namespace te::estimator;
    Directory full("iv-full"), prefix("iv-prefix"), suffix("iv-resume");
    auto settings = Settings();
    settings.forecast_seconds = 120;
    settings.horizons_seconds = {90, 180, 240};
    Timestamp now{};
    if (ensemble) {
        settings.models.push_back({.id = "smooth", .kind = "ewma", .half_life_seconds = 60, .min_observations = 1});
        settings.ensemble = te::EnsembleSettings{"blend", {{"persistence", 1}, {"smooth", 3}}};
    }
    const auto clock = [&] { return now; };
    auto model = ensemble ? MakeIvEnsemble(settings, clock) : MakeIvEstimator(settings.models.front(), clock);
    SourceTimes times;
    te::EstimatorJournal reference, first, resumed;
    const auto begin = [&](te::EstimatorJournal& journal, const Directory& directory) {
        CHECK(journal.Begin(directory.path.string(), settings));
        CHECK(journal.Bind("option", *model, [&] { return times; }));
    };
    begin(reference, full);
    begin(first, prefix);
    const auto sample = [&](te::EstimatorJournal& segment, int seconds) {
        now = {seconds*S};
        auto row = Observation(now.ns, .2 + seconds * .001);
        row.underlying_quote_ns = now.ns ? now.ns - S : 0;
        times = {now, now, Timestamp{*row.underlying_quote_ns}};
        CHECK(model->Observe({now, row.iv_mid, now, times.future_quote}));
        Sample(reference, now.ns, row);
        Sample(segment, now.ns, row);
    };
    for (int time : {0, 60, 120, 180}) sample(first, time);
    auto saved = te::checkpoint::Archive::Create(now.ns);
    first.Checkpoint(saved);
    CHECK(first.Finish(now.ns));
    begin(resumed, suffix);
    auto input = te::checkpoint::Archive::Parse(saved.Dump());
    resumed.Checkpoint(input);
    CHECK(resumed.LastSample() == now.ns);
    CHECK(resumed.Instrument("option").underlying_id == "future");
    for (int time : {220, 240, 300, 360}) sample(resumed, time);
    CHECK(reference.Finish(now.ns));
    CHECK(resumed.Finish(now.ns));
    CheckMemberJournal(settings, full, prefix, suffix);

    // Targets 90 and 180 are closed. Carry forecasts 3..6, including the
    // target at 210 which uses the non-origin observation at 180.
    auto expected = Read(full, "forecasts.tsv");
    expected.erase(expected.begin(), expected.begin() + 2);
    CHECK(Read(suffix, "forecasts.tsv") == expected);
    auto observations = Read(full, "observations.tsv");
    observations.erase(observations.begin() + 1);
    CHECK(Read(suffix, "observations.tsv") == observations);
    CHECK(Read(suffix, "instruments.tsv") == Read(full, "instruments.tsv"));
    const auto scores = Read(suffix, "scores.tsv"), all = Read(full, "scores.tsv");
    CHECK(scores.size() == expected.size());
    for (const auto& forecast : expected) {
        const auto& id = forecast.at("forecast_id");
        CHECK(ById(scores, id) == ById(all, id));
    }
    CHECK(ById(scores, "4").at("target_observation_id") == "4");
    CHECK(ById(scores, "4").at("fact_available_ts_ns") == std::to_string(220*S));
}

void ResumeRvJournal(bool ensemble) {
    using namespace te::estimator;
    Directory full("rv-full"), prefix("rv-prefix"), suffix("rv-resume");
    auto settings = Settings();
    settings.target = "rv";
    settings.forecast_seconds = 180;
    settings.horizons_seconds = {120, 180, 240};
    settings.models = {{.id = "rolling", .kind = "rolling", .window_seconds = 60, .min_observations = 1}};
    Timestamp now{};
    if (ensemble) {
        settings.models.push_back({.id = "smooth", .kind = "ewma", .half_life_seconds = 60, .min_observations = 1});
        settings.ensemble = te::EnsembleSettings{"blend", {{"rolling", 1}, {"smooth", 3}}};
    }
    const auto clock = [&] { return now; };
    auto model = ensemble ? MakeRvEnsemble(settings, "future", clock)
                          : MakeRvEstimator(settings.models.front(), 60, "future", clock);
    SourceTimes times;
    te::RvJournal reference, first, resumed;
    const auto begin = [&](te::RvJournal& journal, const Directory& directory) {
        CHECK(journal.Begin(directory.path.string(), settings));
        CHECK(journal.Bind("future", *model, [&] { return times; }));
    };
    begin(reference, full);
    begin(first, prefix);
    const auto sample = [&](te::RvJournal& segment, int seconds) {
        now = {seconds*S};
        te::RvObservation row{.future_id = "future", .expiry = 20300101, .last_trade_ns = 1200*S,
            .valid_until_ns = 900*S, .mid = 101, .quote_ns = now.ns};
        if (seconds && seconds != 420) {
            row.prepared_log_return = seconds * .000071;
            times = {now, {}, now};
            CHECK(model->Observe({now, row.prepared_log_return, now}));
        }
        CHECK(reference.OnSample(now.ns, std::span(&row, 1)));
        CHECK(segment.OnSample(now.ns, std::span(&row, 1)));
    };
    for (int time : {0, 60, 120, 180, 240}) sample(first, time);
    auto saved = te::checkpoint::Archive::Create(now.ns);
    first.Checkpoint(saved);
    CHECK(first.Finish());
    begin(resumed, suffix);
    auto input = te::checkpoint::Archive::Parse(saved.Dump());
    resumed.Checkpoint(input);
    CHECK(resumed.LastSample() == now.ns);
    CHECK(resumed.PreviousMid("future") == 101);
    CHECK(resumed.MatchesFuture("future", 20300101, 1200*S));
    for (int time : {300, 360, 420}) sample(resumed, time);
    CHECK(reference.Finish());
    CHECK(resumed.Finish());
    CheckMemberJournal(settings, full, prefix, suffix);

    auto actual = Read(suffix, "forecasts.tsv"), expected = Read(full, "forecasts.tsv");
    const auto before = Read(prefix, "forecasts.tsv");
    expected.erase(expected.begin(), expected.begin() + 3);
    for (const auto* id : {"4", "5", "6"}) CHECK(ById(actual, id) == ById(before, id));
    for (auto& row : actual) row.erase("forecast_compute_ns");
    for (auto& row : expected) row.erase("forecast_compute_ns");
    CHECK(actual == expected);
    auto observations = Read(full, "observations.tsv");
    observations.erase(observations.begin() + 4);
    observations.erase(observations.begin(), observations.begin() + 3);
    CHECK(Read(suffix, "observations.tsv") == observations);
    CHECK(Read(suffix, "instruments.tsv") == Read(full, "instruments.tsv"));
    const auto scores = Read(suffix, "scores.tsv"), all = Read(full, "scores.tsv");
    CHECK(scores.size() == expected.size());
    for (const auto& forecast : expected) {
        const auto& id = forecast.at("forecast_id");
        CHECK(ById(scores, id) == ById(all, id));
    }
    CHECK(ById(scores, "4").at("score_status") == "scored");
    CHECK(ById(scores, "6").at("score_status") == "gap_in_target");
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
    const auto forecast = model.Forecast(60);
    CHECK(forecast && std::abs(*forecast - .2) < 1e-12);
}

}  // namespace

int main() {
    ModelsAndKnownScores();
    HorizonDependentMeanReversion();
    IntegratedVarianceTargets();
    GarchEgarchAndHarModels();
    HestonProjection();
    HullWhiteProjection();
    ScottProjection();
    RvShockAndRecovery();
    TrainedRvForecastsRespectCutoffAndContract();
    CrossedTargetUsesPastOnly();
    StaleAndInvalidTargets();
    ExpirySessionAndUnfinished();
    TargetInLaterSession();
    ZeroAndWarmupReset();
    IdentityAndCadence();
    BoundIvAndConsumerRefusal();
    IndependentRvTargets();
    LegacyRvTargets();
    BoundRvPreparedReturns();
    PartialEnsembleWarmup();
    for (bool ensemble : {false, true}) {
        ResumeIvJournal(ensemble);
        ResumeRvJournal(ensemble);
    }
    BadInputsAndIo();
    if (failures) std::cerr << failures << " failures\n";
    return failures ? 1 : 0;
}
