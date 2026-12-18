#include "estimator/rv_model.hpp"
#include "estimator/checkpoint.hpp"

#include <chrono>
#include <cmath>
#include <cstdlib>
#include <iostream>
#include <limits>
#include <stdexcept>

namespace {

using namespace std::chrono_literals;
using namespace te::estimator;
using enum ForecastError;

void Check(bool ok, const char* expr, int line) {
    if (!ok) {
        std::cerr << "FAIL " << line << ": " << expr << '\n';
        std::exit(1);
    }
}
#define CHECK(expr) Check(static_cast<bool>(expr), #expr, __LINE__)

constexpr Timestamp At(Duration time) { return {static_cast<std::uint64_t>(time.count())}; }

te::EstimatorModelSettings Settings(const std::string& kind) {
    return {
        .id = kind, .kind = kind, .window_seconds = 180, .half_life_seconds = 120, .min_observations = 2,
        .garch_omega = 1e-5, .garch_alpha = 0.1, .garch_beta = 0.7,
        .garch_alpha_lags = {0.1, 0.1}, .garch_beta_lags = {0.5, 0.1},
        .egarch_omega = -2, .egarch_alpha = 0.1, .egarch_gamma = -0.05, .egarch_beta = 0.8,
        .heston_theta = 1e-4, .heston_kappa = 0.1, .heston_relative_variance = 0.2,
        .hull_white_initial_variance = 1e-4, .hull_white_xi = 0.2,
        .scott_theta = 1e-4, .scott_kappa = 0.2, .scott_log_variance_var = 0.3,
        .har_windows_seconds = {60, 120, 180},
        .har_coefficients = {{60, {1e-6, 0.2, 0.5, 0.1}}, {300, {0, 0.3, 0.3, 0.3}}},
    };
}

void CompareModels() {
    for (const auto* kind : {"rolling", "ewma", "fast_slow", "har", "garch11", "garch", "egarch11",
                             "heston", "hull_white", "scott"}) {
        const auto settings = Settings(kind);
        CHECK(te::ValidateEstimatorSettings({.horizons_seconds = {60, 300}, .models = {settings}, .target = "rv"}));
        te::RvEstimator reference(settings, 60);
        auto time = 10h + 0min;
        const auto clock = [&] { return At(time + 45s); };
        auto model = MakeRvEstimator(settings, 60, "F", clock);
        const auto resume = [&](Timestamp saved) {
            auto snapshot = te::checkpoint::Archive::Create(saved.ns);
            model->Checkpoint(snapshot);
            auto input = te::checkpoint::Archive::Parse(snapshot.Dump());
            model = MakeRvEstimator(settings, 60, "F", clock);
            model->Checkpoint(input);
        };
        CHECK(model->Requirements().log_return && !model->Requirements().iv_mid);
        CHECK(!model->Ready() && model->Forecast(1min).prediction == std::unexpected(Warmup));
        const auto observe = [&](double value) {
            time += 1min;
            reference.Observe(value);
            CHECK(model->Observe({At(time), value, At(time - 3s)}));
            resume(clock());
            CHECK(!model->Observe({At(time), value, {}}));
            const auto& view = *model;
            for (int steps : {5, 1, 5}) {
                const auto horizon = steps * 1min;
                const auto expected = reference.Forecast(steps);
                const auto fixed = view.Forecast(horizon);
                const auto exact = view.ForecastAt(At(time), horizon);
                CHECK(fixed.last_observation == At(time) && fixed.origin == At(time));
                CHECK(fixed.now == At(time + 45s) && fixed.target == At(time + horizon));
                CHECK(view.Ready() == expected.has_value());
                if (expected) {
                    CHECK(std::isfinite(*expected) && fixed.prediction && exact.prediction);
                    CHECK(fixed.prediction->variance == *expected && exact.prediction->variance == *expected);
                } else {
                    CHECK(fixed.prediction == std::unexpected(Warmup) && exact.prediction == std::unexpected(Warmup));
                }
                CHECK(view.ForecastAt(fixed.now, horizon).prediction == std::unexpected(UnsupportedOrigin));
            }
        };
        for (double value : {0.01, -0.02, 0.015, 0.0, -0.01, 0.025, 1e-10, 0.0}) observe(value);
        CHECK(model->Ready());
        reference.OnGap();
        model->OnGap({GapReason::MissingData, At(time), At(time + 1min)});
        resume(At(time + 1min));
        const bool hold = settings.kind == "fast_slow";
        const auto gap = model->Forecast(1min);
        CHECK(!model->Ready() && gap.prediction == std::unexpected(hold ? MissingData : Warmup));
        if (hold) {
            CHECK(gap.last_observation == At(time));
            CHECK(!model->Observe({At(time), 0.1, {}}));
            CHECK(!model->Observe({At(time + 2min + 1ns), 0.1, {}}));
        } else {
            CHECK(!gap.last_observation);
        }
        time += 2min;  // Missing price, then a new base price.
        observe(0.03);
        CHECK(model->Ready() == hold);
        observe(-0.02);
        observe(0.007);
        reference = te::RvEstimator(settings, 60);
        model->Reset();
        CHECK(!model->Ready() && !model->Forecast(1min).last_observation);
        observe(0.02);
        CHECK(!model->Ready());
        observe(0.0);
        observe(0.01);
    }
}

void IncompatibleCheckpoint() {
    const auto clock = [] { return At(10h); };
    auto model = MakeRvEstimator(Settings("har"), 60, "F", clock);
    CHECK(model->Observe({clock(), .001, {}}));
    auto snapshot = te::checkpoint::Archive::Create(clock().ns);
    model->Checkpoint(snapshot);
    auto input = te::checkpoint::Archive::Parse(snapshot.Dump());
    const auto rejects = [&](auto other) {
        try {
            other->Checkpoint(input);
            return false;
        } catch (const std::runtime_error&) {
            return true;
        }
    };
    CHECK(rejects(MakeRvEstimator(Settings("rolling"), 60, "F", clock)));
    CHECK(rejects(MakeRvEstimator(Settings("har"), 30, "F", clock)));
    CHECK(rejects(MakeRvEstimator(Settings("har"), 60, "G", clock)));
    CHECK(rejects(MakeRvEstimator(Settings("har"), 60, "F", clock, [](int, Timestamp) {
        return std::optional<HarUpdate>{};
    })));
}

void RejectionsAndZero() {
    const auto clock = [] { return At(10h + 45s); };
    auto model = MakeRvEstimator(Settings("rolling"), 60, "F", clock);
    auto isolated = MakeRvEstimator(Settings("rolling"), 60, "F", clock);
    CHECK(model->Observe({At(10h - 1min), 0.0, {}}));
    for (const auto t : {At(9h), At(10h - 1min), At(10h - 1ns), At(10h + 1min)})
        CHECK(!model->Observe({t, 0.1, {}}));
    CHECK(!model->Observe({At(10h), {}, {}}));
    CHECK(!model->Observe({At(10h), 0.1, At(10h + 1ns)}));
    CHECK(!model->Observe({At(10h), std::numeric_limits<double>::quiet_NaN(), {}}));
    CHECK(!model->Observe({At(10h), std::numeric_limits<double>::infinity(), {}}));
    CHECK(!model->Ready() && model->Forecast(1min).last_observation == At(10h - 1min));
    CHECK(model->Observe({At(10h), 0.0, {}}));
    CHECK(!isolated->Ready() && !isolated->Forecast(1min).last_observation);
    for (const auto h : {0ns, -1ns, 1min - 1ns, 5min + 1ns})
        CHECK(model->Forecast(h).prediction == std::unexpected(UnsupportedHorizon));
    CHECK(model->Forecast(5min).prediction.value().variance == 0.0);
    auto small = Settings("rolling");
    small.min_observations = 1;
    auto seconds = MakeRvEstimator(small, 1, "F", clock);
    CHECK(seconds->Observe({At(10h), 1.0, {}}));
    constexpr int max_steps = std::numeric_limits<int>::max();
    CHECK(seconds->Forecast(1s * max_steps).prediction.value().variance == max_steps);
    CHECK(seconds->Forecast(1s * max_steps + 1s).prediction == std::unexpected(UnsupportedHorizon));
}

void TrainingAndHorizons() {
    auto har = Settings("har");
    har.training = te::RvTrainingPeriod{"F", 60, At(9h).ns, At(10h).ns};
    const auto clock = [] { return At(11h); };
    auto model = MakeRvEstimator(har, 60, "F", clock);
    auto outside = MakeRvEstimator(har, 60, "G", clock);
    for (int run = 0; run < 2; ++run) {
        for (int i = 3; i > 0; --i) CHECK(model->Observe({At(10h - i * 1min), 0.01, {}}));
        CHECK(model->Ready() && model->Forecast(5min).prediction == std::unexpected(PreTrainingCutoff));
        CHECK(model->Observe({At(10h), 0.01, {}}));
        CHECK(model->Forecast(5min).prediction && model->ForecastAt(At(10h), 1min).prediction);
        CHECK(model->Forecast(2min).prediction == std::unexpected(MissingCoefficients));
        CHECK(model->Forecast(2min + 1ns).prediction == std::unexpected(UnsupportedHorizon));
        CHECK(model->Forecast(5min).prediction);
        model->Reset();
    }
    CHECK(outside->Observe({At(10h), 0.01, {}}));
    CHECK(outside->Forecast(1min).prediction == std::unexpected(OutsideTrainingScope));
    har.training->sample_seconds = 30;
    auto grid = MakeRvEstimator(har, 60, "F", clock);
    CHECK(grid->Observe({At(10h), 0.01, {}}));
    CHECK(grid->Forecast(1min).prediction == std::unexpected(OutsideTrainingScope));
}

void NumericalErrors() {
    for (const auto* kind : {"ewma", "rolling", "egarch11", "har"}) {
        auto model = MakeRvEstimator(Settings(kind), 60, "F", [] { return At(10h); });
        for (int i = 2; i >= 0; --i)
            CHECK(model->Observe({At(10h - i * 1min), std::numeric_limits<double>::max(), {}}));
        CHECK(model->Forecast(1min).prediction == std::unexpected(NumericalError));
    }
}

void ResumeEgarchFailure(double alpha, double third_return, std::string_view expected_state) {
    auto settings = Settings("egarch11");
    settings.egarch_omega = -3;
    settings.egarch_alpha = alpha;
    settings.egarch_gamma = -1;
    CHECK(te::ValidateEstimatorSettings({.models = {settings}, .target = "rv"}));
    auto time = 10h + 0min;
    const auto clock = [&] { return At(time); };
    auto continuous = MakeRvEstimator(settings, 60, "F", clock);
    auto split = MakeRvEstimator(settings, 60, "F", clock);
    const auto observe = [&](double value) {
        time += 1min;
        for (auto* model : {continuous.get(), split.get()})
            CHECK(model->Observe({clock(), value, clock()}));
    };
    observe(std::log1p(.01));
    observe(std::log1p(.01));
    observe(third_return);
    auto output = te::checkpoint::Archive::Create(clock().ns);
    split->Checkpoint(output);
    const auto json = output.Dump();
    CHECK(json.contains(expected_state));
    auto input = te::checkpoint::Archive::Parse(json);
    split = MakeRvEstimator(settings, 60, "F", clock);
    split->Checkpoint(input);
    for (auto* model : {continuous.get(), split.get()}) {
        CHECK(model->Ready() && model->Forecast(1min).last_observation == clock());
        CHECK(model->Forecast(1min).prediction == std::unexpected(NumericalError));
    }
    observe(.001);
    for (auto* model : {continuous.get(), split.get()}) {
        CHECK(model->Forecast(1min).prediction == std::unexpected(NumericalError));
        model->OnGap({GapReason::MissingData, clock(), At(time + 1min)});
        CHECK(!model->Ready() && model->Forecast(1min).prediction == std::unexpected(Warmup));
    }
    time += 1min;
    observe(0.);
    observe(0.);
    CHECK(split->Forecast(1min).prediction.value().variance ==
          continuous->Forecast(1min).prediction.value().variance);
}

void EwmaUnderflow() {
    for (const auto* kind : {"ewma", "fast_slow"}) {
        auto settings = Settings(kind);
        settings.window_seconds = 3600;
        settings.half_life_seconds = 1;
        CHECK(te::ValidateEstimatorSettings({.sample_seconds = 1800, .forecast_seconds = 1800,
            .horizons_seconds = {1800}, .models = {settings}, .target = "rv"}));
        auto model = MakeRvEstimator(settings, 1800, "F", [] { return At(10h); });
        for (int i = 2; i >= 0; --i) CHECK(model->Observe({At(10h - i * 30min), 0.01, {}}));
        CHECK(!model->Ready());
        CHECK(model->Forecast(30min).prediction == std::unexpected(NumericalError));
    }
}

void InvalidFactories() {
    const auto rejects = [](const char* kind, int step, const char* id, std::function<Timestamp()> clock) {
        try {
            (void)MakeRvEstimator(Settings(kind), step, id, clock);
            return false;
        } catch (const std::invalid_argument&) {
            return true;
        }
    };
    const auto clock = [] { return At(10h); };
    CHECK(rejects("persistence", 60, "F", clock));
    CHECK(rejects("rolling", 0, "F", clock));
    CHECK(rejects("rolling", 60, "", clock));
    CHECK(rejects("rolling", 60, "F", {}));
}

}  // namespace

int main() {
    CompareModels();
    IncompatibleCheckpoint();
    RejectionsAndZero();
    TrainingAndHorizons();
    NumericalErrors();
    ResumeEgarchFailure(.1, std::log1p(.01), "nan");
    ResumeEgarchFailure(.1, std::log1p(-.01), "+inf");
    ResumeEgarchFailure(-.1, std::log1p(.01), "-inf");
    EwmaUnderflow();
    InvalidFactories();
}
