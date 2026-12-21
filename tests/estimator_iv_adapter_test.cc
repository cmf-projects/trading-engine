#include "estimator/model.hpp"
#include "estimator/checkpoint.hpp"

#include <cstdlib>
#include <iostream>
#include <limits>
#include <stdexcept>

namespace {

using namespace std::chrono_literals;
using namespace te::estimator;
using Iv = IEstimator<IvObservation, IvPrediction>;

void Check(bool ok, const char* expr, int line) {
    if (!ok) {
        std::cerr << "FAIL " << line << ": " << expr << '\n';
        std::exit(1);
    }
}
#define CHECK(expr) Check(static_cast<bool>(expr), #expr, __LINE__)

constexpr Timestamp At(Duration time) { return {static_cast<std::uint64_t>(time.count())}; }

void CheckCold(const Iv& view) {
    const auto result = view.Forecast(1min);
    CHECK(!view.Ready() && !result.last_observation && !result.origin && !result.target);
    CHECK(result.prediction == std::unexpected(ForecastError::Warmup));
}

void CheckStream(const char* kind) {
    te::EstimatorModelSettings settings{.id = kind, .kind = kind, .window_seconds = 60,
                                        .half_life_seconds = 10, .min_observations = 2,
                                        .reversion_half_life_seconds = 30};
    Timestamp now{};
    te::IvEstimator reference(settings);
    const auto clock = [&] { return now; };
    auto engine = MakeIvEstimator(settings, clock);
    const auto resume = [&] {
        auto snapshot = te::checkpoint::Archive::Create(now.ns);
        engine->Checkpoint(snapshot);
        auto input = te::checkpoint::Archive::Parse(snapshot.Dump());
        engine = MakeIvEstimator(settings, clock);
        engine->Checkpoint(input);
    };
    CHECK(engine->Requirements().iv_mid && !engine->Requirements().log_return);
    CheckCold(*engine);

    auto sample = [&](Duration time, double iv) {
        const auto observed = At(time);
        now = observed;
        CHECK(engine->Observe({observed, iv, {}, {}}));
        CHECK(reference.Observe(observed.ns, iv));
        now = At(time + 1ns);
        resume();
        CHECK(!engine->Observe({observed, iv, {}, {}}));
        const auto& view = *engine;
        CHECK(view.Ready() == reference.Forecast(1).has_value());
        for (const int seconds : {1, 60, std::numeric_limits<int>::max(), 1}) {
            const auto horizon = std::chrono::seconds{seconds};
            const auto expected = reference.Forecast(seconds);
            for (const auto& result : {view.Forecast(horizon), view.ForecastAt(observed, horizon)}) {
                CHECK(result.last_observation == observed && result.origin == observed);
                CHECK(result.target == At(time + horizon));
                if (expected) CHECK(result.prediction && result.prediction->iv == *expected);
                else CHECK(result.prediction == std::unexpected(ForecastError::Warmup));
            }
        }
    };

    sample(0s, 0.21);
    CHECK(!engine->Ready());
    sample(10s, 0.33);
    CHECK(engine->Ready() == (settings.kind != "mean_reversion"));
    sample(12s + 1ns, 0.28);
    CHECK(engine->Ready());
    const auto last = At(12s + 1ns);
    const auto before = engine->Forecast(1min);
    CHECK(!engine->Observe({now, {}, {}, {}}));
    CHECK(!engine->Observe({last, 0.8, {}, {}}));
    CHECK(!engine->Observe({At(5s), 0.8, {}, {}}));
    CHECK(!engine->Observe({now, 0.8, At(13s), {}}));
    CHECK(!engine->Observe({now, 0.8, {}, At(13s)}));
    for (double bad : {-1., std::numeric_limits<double>::quiet_NaN(), std::numeric_limits<double>::infinity()})
        CHECK(!engine->Observe({now, bad, {}, {}}));

    now = At(59s);
    const auto shifted = engine->ForecastAt(now, 1min);
    CHECK(shifted.origin == now && shifted.target == At(119s) && shifted.last_observation == last);
    CHECK(shifted.prediction == std::unexpected(ForecastError::UnsupportedOrigin));
    const auto after = engine->Forecast(1min);
    CHECK(after.now == now && after.origin == last && after.last_observation == last);
    CHECK(after.prediction.value().iv == before.prediction.value().iv);
    sample(60s, 0.15);
    sample(120s, 0.23);
    CHECK(engine->Ready() == (settings.kind != "rolling"));
    sample(130s, 0.17);
    CHECK(engine->Ready());

    engine->OnGap({GapReason::StaleQuote, At(130s), At(140s)});
    reference.Reset();
    now = At(140s);
    resume();
    CheckCold(*engine);
    sample(150s, 0.2);
    sample(160s, 0.3);
    sample(170s, 0.4);
    engine->Reset();
    CheckCold(*engine);
}

void CheckBoundaries() {
    const auto clock = [] { return At(10s); };
    te::EstimatorModelSettings settings{.id = "test", .min_observations = 1};
    auto a = MakeIvEstimator(settings, clock);
    auto b = MakeIvEstimator(settings, clock);
    CHECK(a->Observe({At(10s), 0., At(9s), At(10s)}));
    CheckCold(*b);
    CHECK(b->Observe({At(10s), 0.5, {}, {}}));
    const Duration too_long = std::chrono::seconds{std::numeric_limits<int>::max()} + 1s;
    for (Duration h : {0ns, -1ns, 1ns, 1s + 1ns, too_long})
        CHECK(a->Forecast(h).prediction == std::unexpected(ForecastError::UnsupportedHorizon));
    CHECK(a->Forecast(1s).prediction.value().iv == 0.);
    CHECK(b->Forecast(1s).prediction.value().iv == 0.5);

    settings.kind = "rolling";
    auto rolling = MakeIvEstimator(settings, clock);
    const double max = std::numeric_limits<double>::max();
    CHECK(rolling->Observe({At(9s), max, {}, {}}));
    CHECK(rolling->Observe({At(10s), max, {}, {}}));
    CHECK(rolling->Forecast(1s).prediction == std::unexpected(ForecastError::NumericalError));

    settings.kind = "har";
    try {
        (void)MakeIvEstimator(settings, clock);
        CHECK(false);
    } catch (const std::invalid_argument&) {}
}

}  // namespace

int main() {
    for (const auto kind : {"persistence", "rolling", "ewma", "mean_reversion"}) CheckStream(kind);
    CheckBoundaries();
}
