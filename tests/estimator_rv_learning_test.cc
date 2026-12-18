#include "config/config.hpp"
#include "estimator/checkpoint.hpp"
#include "estimator/rv_journal.hpp"
#include "estimator/rv_model.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <iostream>
#include <memory>
#include <stdexcept>

namespace {

using namespace std::chrono_literals;
using namespace te::estimator;
using te::EstimatorModelSettings;

void Check(bool ok, const char* expr, int line) {
    if (!ok) throw std::runtime_error("line " + std::to_string(line) + ": " + expr);
}
#define CHECK(expr) Check(static_cast<bool>(expr), #expr, __LINE__)

constexpr Timestamp At(Duration time) { return {static_cast<std::uint64_t>(time.count())}; }
constexpr auto cutoff = 160min;
constexpr double correction = 1e-6;

EstimatorModelSettings Parameters(const char* path) {
    if (!path) {
        return {.id = "har", .kind = "har", .har_windows_seconds = {120, 300, 600},
                .har_coefficients = {{60, {1e-6, .2, .5, .1}}, {120, {2e-6, .3, .4, .1}}},
                .training = te::RvTrainingPeriod{"future", 60, 0, At(cutoff).ns}};
    }
    const auto settings = te::LoadConfig(path).estimator;
    CHECK(settings.target == "rv" && settings.sample_seconds == 60);
    const auto it = std::ranges::find(settings.models, "har", &EstimatorModelSettings::id);
    CHECK(it != settings.models.end() && it->kind == "har");
    CHECK(it->training && it->training->future_id == "future" && it->training->sample_seconds == 60);
    CHECK(it->training->from_ns == 0 && it->training->until_ns == At(cutoff).ns);
    CHECK(it->har_windows_seconds == std::vector<int>({120, 300, 600}));
    return *it;
}

struct Score {
    std::uint64_t id;
    std::string_view status;
    std::optional<Fact> fact;
    std::optional<double> error;
};

// One forecast stream, one horizon. Only the first verified nonzero error
// selects a new intercept. The direction and size are a test fixture.
struct OnlineAdapter {
    int horizon = 60;
    std::optional<HarUpdate> update{};

    void Checkpoint(te::checkpoint::Archive& archive) {
        archive.Match("horizon", horizon);
        archive.Field("update", update);
        archive.Require(!update || (update->future_id == "future" && update->sample_seconds == 60 &&
                                    update->horizon_seconds == horizon), "incompatible HAR adapter");
    }

    bool Deliver(const EstimatorModelSettings& initial, const Score& score, Timestamp received) {
        if (update || score.status != "scored" || !score.error || !std::isfinite(*score.error) ||
            *score.error == 0 || !score.fact || score.fact->available > received.ns)
            return false;
        auto beta = initial.har_coefficients.at(horizon);
        beta[0] += correction;
        update = HarUpdate{"future", 60, horizon, received, {std::move(beta), true}};
        return true;
    }
};

std::optional<Score> Advance(RvTargets& targets, Timestamp time, std::uint64_t observation,
                             std::optional<double> next_return) {
    std::optional<Score> result;
    targets.Advance(time.ns, observation, next_return,
        [&](std::uint64_t id, std::string_view status, std::optional<Fact> fact, std::optional<double> error) {
            CHECK(!result);
            result = Score{id, status, fact, error};
        });
    return result;
}

Score Settle(const Evaluation& issued, std::optional<double> next_return) {
    RvTargets targets;
    targets.Track(issued.target, 1, issued.Issued().value());
    const auto result = Advance(targets, {issued.target}, 2, next_return);
    CHECK(targets.Empty() && result && result->id == 1);
    return *result;
}

void TwoStepWindows(const EstimatorModelSettings& settings) {
    OnlineAdapter adapter{120};
    RvTargets targets;
    constexpr double exact = 2 * .125 * .125;
    targets.Track(At(cutoff + 2min).ns, 1, exact);
    const auto gap = Advance(targets, At(cutoff + 1min), 1, {});
    CHECK(targets.Empty() && gap && gap->status == "gap_in_target" && !gap->fact && !gap->error);
    CHECK(!adapter.Deliver(settings, *gap, At(cutoff + 1min)));

    // Two overlapping windows. The first is predicted exactly.
    targets.Track(At(cutoff + 4min).ns, 2, exact);
    CHECK(!Advance(targets, At(cutoff + 3min), 3, .125) && !targets.Empty());
    targets.Track(At(cutoff + 5min).ns, 3, exact);
    const auto zero = Advance(targets, At(cutoff + 4min), 4, .125);
    CHECK(zero && zero->id == 2 && zero->fact && zero->fact->available == At(cutoff + 4min).ns);
    CHECK(zero->error == 0 && !adapter.Deliver(settings, *zero, At(cutoff + 4min)));
    CHECK(!adapter.update && !targets.Empty());
    const auto miss = Advance(targets, At(cutoff + 5min), 5, .25);
    CHECK(targets.Empty() && miss && miss->id == 3 && miss->error == exact - (.125 * .125 + .25 * .25));
    CHECK(adapter.Deliver(settings, *miss, At(cutoff + 5min)));
    CHECK(adapter.update->horizon_seconds == 120);
}

void ResumeAdaptive(const EstimatorModelSettings& settings) {
    Timestamp now{};
    struct Stream {
        OnlineAdapter adapter{120};
        RvTargets targets;
        std::unique_ptr<RvView> model;

        Stream(const EstimatorModelSettings& initial, Timestamp& clock)
            : model(MakeRvEstimator(initial, 60, "future", [&clock] { return clock; },
                                    [this](int, Timestamp) { return adapter.update; })) {}

        void Checkpoint(te::checkpoint::Archive& archive) {
            archive.Field("adapter", adapter);
            archive.Field("targets", targets);
            archive.Field("model", *model);
        }
    };
    Stream continuous(settings, now);
    auto split = std::make_unique<Stream>(settings, now);
    const auto resume = [&] {
        auto output = te::checkpoint::Archive::Create(now.ns);
        split->Checkpoint(output);
        auto input = te::checkpoint::Archive::Parse(output.Dump());
        split = std::make_unique<Stream>(settings, now);
        split->Checkpoint(input);
    };
    const auto observe = [&](int step, double ret) {
        now = At(cutoff + step * 1min);
        for (auto* stream : {&continuous, split.get()})
            CHECK(stream->model->Observe({now, ret, now}));
    };
    for (int step = -9; step <= 0; ++step) observe(step, .001);
    constexpr double first = .0011, second = .0012;
    for (int cycle = 0; cycle < 2; ++cycle) {
        const auto id = static_cast<std::uint64_t>(cycle + 1);
        const auto forecast = continuous.model->Forecast(2min);
        const double prediction = forecast.prediction.value().variance;
        CHECK(split->model->Forecast(2min).prediction.value().variance == prediction);
        for (auto* stream : {&continuous, split.get()})
            stream->targets.Track(forecast.target->ns, id, prediction);
        observe(2 * cycle + 1, first);
        for (auto* stream : {&continuous, split.get()})
            CHECK(!Advance(stream->targets, now, 2 * id, first));

        // The second snapshot includes both the learned intercept and a half-complete target.
        resume();
        CHECK(split->adapter.update.has_value() == (cycle == 1));
        CHECK(split->model->Forecast(2min).prediction.value().variance ==
              continuous.model->Forecast(2min).prediction.value().variance);
        observe(2 * cycle + 2, second);
        const auto control = Advance(continuous.targets, now, 2 * id + 1, second);
        const auto restored = Advance(split->targets, now, 2 * id + 1, second);
        CHECK(control && restored && restored->id == id && restored->status == "scored");
        CHECK(restored->fact && restored->fact->available == now.ns && restored->error == control->error);
        CHECK(split->targets.Empty() && continuous.targets.Empty());
        CHECK(continuous.adapter.Deliver(settings, *control, now) == (cycle == 0));
        CHECK(split->adapter.Deliver(settings, *restored, now) == (cycle == 0));
    }
}

void UpdateScope(const EstimatorModelSettings& settings) {
    const auto now = At(cutoff);
    std::optional<HarUpdate> update;
    auto model = MakeRvEstimator(settings, 60, "future", [now] { return now; },
        [&](int seconds, Timestamp origin) {
            CHECK(seconds == 60 && origin == now);
            return update;
        });
    for (int i = 9; i >= 0; --i) CHECK(model->Observe({At(cutoff - i * 1min), .001, {}}));
    const auto forecast = [&] { return model->Forecast(1min).prediction.value().variance; };
    const auto initial = forecast();
    update = HarUpdate{"other", 60, 60, now, {{correction * 4, 0, 0, 0}, true}};
    CHECK(forecast() == initial);
    update->future_id = "future";
    update->sample_seconds = 30;
    CHECK(forecast() == initial);
    update->sample_seconds = 60;
    CHECK(forecast() == correction * 4);
    update->model.beta.pop_back();
    CHECK(model->Forecast(1min).prediction == std::unexpected(ForecastError::NumericalError));
}

double Compare(const EstimatorModelSettings& settings, std::optional<double> next_return) {
    Timestamp now{};
    const auto clock = [&] { return now; };
    OnlineAdapter adapter;
    auto frozen = MakeRvEstimator(settings, 60, "future", clock);
    auto adaptive = MakeRvEstimator(settings, 60, "future", clock,
        [&](int, Timestamp) { return adapter.update; });
    const auto observe = [&](Duration time, double value) {
        now = At(time);
        for (auto* model : {frozen.get(), adaptive.get()})
            CHECK(model->Observe({now, value, now}));
    };
    const auto warm = [&](Duration end) {
        for (auto* model : {frozen.get(), adaptive.get()}) {
            CHECK(!model->Ready());
            CHECK(!model->Forecast(1min).last_observation);
        }
        for (int i = 9; i >= 0; --i) {
            observe(end - i * 1min, .001);
            CHECK(frozen->Ready() == (i == 0) && adaptive->Ready() == (i == 0));
        }
    };
    warm(cutoff - 1min);
    CHECK(frozen->Forecast(1min).prediction == std::unexpected(ForecastError::PreTrainingCutoff));
    CHECK(adaptive->Forecast(1min).prediction == std::unexpected(ForecastError::PreTrainingCutoff));
    observe(cutoff, .001);

    Evaluator evaluator;
    te::RvObservation row;
    row.future_id = "future";
    row.last_trade_ns = row.valid_until_ns = At(cutoff + 1h).ns;
    const auto request = [&](const RvView& model, int seconds) {
        const auto result = evaluator.Request(model, seconds, row, settings, true, true);
        CHECK(result.Issued() && result.origin == now);
        return result;
    };
    CHECK(evaluator.Due(now.ns, 60));
    for (const int seconds : {60, 120}) {
        // Constant returns give all three windows the same mean square.
        const auto& beta = settings.har_coefficients.at(seconds);
        const double expected = (beta[0] + (beta[1] + beta[2] + beta[3]) * 1e-6) * (seconds / 60);
        CHECK(std::abs(*request(*frozen, seconds).Issued() - expected) < 1e-17);
        CHECK(request(*frozen, seconds).Issued() == request(*adaptive, seconds).Issued());
    }
    const auto baseline = request(*frozen, 60);
    const auto issued = request(*adaptive, 60);
    const auto original = issued.Issued().value();
    const auto score = Settle(issued, next_return);
    const auto control = Settle(baseline, next_return);
    CHECK(score.error == control.error && score.status == control.status);

    if (next_return) {
        CHECK(score.status == "scored" && score.fact && score.error && *score.error != 0);
        CHECK(std::abs(*score.error - (original - *next_return * *next_return)) < 1e-17);
        CHECK(!adapter.Deliver(settings, score, now));  // Fact not yet available.
        observe(cutoff + 1min, *next_return);
        CHECK(evaluator.Due(now.ns, 60));
        const auto before = request(*adaptive, 60);
        CHECK(before.Issued() == request(*frozen, 60).Issued() && before.Issued() != baseline.Issued());

        // The result is delivered between grid points. A new request with
        // the old origin must still use the old parameters.
        now = At(cutoff + 90s);
        CHECK(adapter.Deliver(settings, score, now));
        CHECK(!adapter.Deliver(settings, score, At(cutoff + 100s)));
        CHECK(adaptive->Forecast(1min).prediction.value().variance == before.Issued().value());
        CHECK(adaptive->ForecastAt(now, 1min).prediction == std::unexpected(ForecastError::UnsupportedOrigin));

        observe(cutoff + 2min, .001);
        CHECK(evaluator.Due(now.ns, 60));
        const auto difference = *request(*adaptive, 60).Issued() - *request(*frozen, 60).Issued();
        CHECK(std::abs(difference - correction) < 1e-17);
        CHECK(request(*adaptive, 120).Issued() == request(*frozen, 120).Issued());
        CHECK(issued.Issued() == original && score.error == control.error);
    } else {
        CHECK(score.status == "gap_in_target" && !score.error && !score.fact);
        for (auto* model : {frozen.get(), adaptive.get()})
            model->OnGap({GapReason::MissingData, now, At(cutoff + 1min)});
        CHECK(!adapter.Deliver(settings, score, At(cutoff + 1min)));
        CHECK(!adapter.update);
    }

    for (auto* model : {frozen.get(), adaptive.get()}) model->Reset();
    warm(cutoff + 12min);
    CHECK(evaluator.Due(now.ns, 60));
    CHECK(request(*frozen, 60).Issued() == original);
    CHECK(std::abs(*request(*adaptive, 60).Issued() - original - (next_return ? correction : 0)) < 1e-17);
    return original;
}

} // namespace

int main(int argc, char** argv) {
    try {
        const auto settings = Parameters(argc > 1 ? argv[1] : nullptr);
        TwoStepWindows(settings);
        ResumeAdaptive(settings);
        UpdateScope(settings);
        const auto original = Compare(settings, .002);
        CHECK(Compare(settings, .003) == original);
        CHECK(Compare(settings, {}) == original);
        std::cout << "HAR original=" << original << " correction=" << correction << '\n';
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
