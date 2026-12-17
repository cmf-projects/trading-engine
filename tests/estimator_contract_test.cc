#include "estimator/adapter.hpp"

#include <cmath>
#include <cstdlib>
#include <iostream>
#include <limits>

namespace {

using namespace std::chrono_literals;
using namespace te::estimator;

void Check(bool ok, const char* expr, int line) {
    if (!ok) {
        std::cerr << "FAIL " << line << ": " << expr << '\n';
        std::exit(1);
    }
}
#define CHECK(expr) Check(static_cast<bool>(expr), #expr, __LINE__)

constexpr Timestamp At(Duration time) { return {static_cast<std::uint64_t>(time.count())}; }

template<class Input>
struct TestModel {
    using Observation = Input;
    using Prediction = typename Input::Prediction;
    static constexpr bool iv = std::same_as<Input, IvObservation>;

    int& updates;
    std::optional<Input> last = {};
    bool gap = false;

    FeatureRequirements Requirements() const { return {.iv_mid = iv, .log_return = !iv}; }
    bool Observe(const Input& obs) {
        if constexpr (iv) {
            if (!obs.iv_mid) return false;
        } else {
            if (!obs.log_return) return false;
        }
        ++updates;
        last = obs;
        gap = false;
        return true;
    }
    void OnGap(const GapEvent& event) { gap = event.reason == GapReason::MissingData && event.to > event.from; }
    void Reset() { last.reset(); gap = false; }
    bool Ready() const { return last && !gap; }
    std::optional<Timestamp> LastObservation() const {
        if (!last) return std::nullopt;
        return last->time;
    }
    std::expected<Prediction, ForecastError> Forecast(const ForecastRequest& req) const {
        if (gap) return std::unexpected(ForecastError::MissingData);
        if (req.now.ns - last->time.ns > At(45s).ns) return std::unexpected(ForecastError::Stale);
        if constexpr (iv) {
            return IvPrediction{*last->iv_mid};
        } else {
            if (req.origin != last->time) return std::unexpected(ForecastError::UnsupportedOrigin);
            if (req.horizon % 1min != 0ns) return std::unexpected(ForecastError::UnsupportedHorizon);
            const double variance = *last->log_return * *last->log_return * (req.horizon / 1min);
            if (!std::isfinite(variance)) return std::unexpected(ForecastError::NumericalError);
            return RvPrediction{variance};
        }
    }
};

struct WrongTarget : TestModel<IvObservation> {
    std::expected<RvPrediction, ForecastError> Forecast(const ForecastRequest&) const;
};

using Iv = IEstimator<IvObservation, IvPrediction>;
static_assert(!EstimatorPair<IvObservation, RvPrediction>);
static_assert(!EstimatorModel<WrongTarget>);
static_assert(!std::invocable<decltype(&Iv::Observe), const Iv&, IvObservation>);
static_assert(!std::invocable<decltype(&Iv::Observe), Iv&, RvObservation>);

constexpr Timestamp observed = At(10h);
constexpr Timestamp requested = At(10h + 45s);

void CheckConsumer(const Iv& view) {
    const auto fixed = view.Forecast(5min);
    const auto shifted = view.ForecastAt(requested, 5min);
    CHECK(fixed.now == requested && shifted.now == requested);
    CHECK(fixed.last_observation == observed && shifted.last_observation == observed);
    CHECK(fixed.origin == observed && fixed.target == At(10h + 5min));
    CHECK(shifted.origin == requested && shifted.target == At(10h + 5min + 45s));
    CHECK(fixed.prediction && fixed.prediction->iv == 0.25);
    CHECK(shifted.prediction && shifted.prediction->iv == 0.25);
}

void CheckIv() {
    Timestamp now = requested;
    int updates = 0;
    EstimatorAdapter engine(TestModel<IvObservation>{updates}, [&] { return now; });
    CHECK(engine.Requirements().iv_mid && !engine.Requirements().log_return);
    const auto cold = engine.Forecast(5min);
    CHECK(!engine.Ready() && cold.prediction == std::unexpected(ForecastError::Warmup));
    CHECK(!cold.last_observation && !cold.origin && !cold.target);
    CHECK(engine.Observe({observed, 0.25, At(10h - 10s), At(10h - 3s)}));
    CheckConsumer(engine);
    CHECK(engine.Forecast(1min).target == At(10h + 1min));
    CheckConsumer(engine);
    CHECK(updates == 1 && engine.Ready());

    now = At(10h + 45s + 1ns);
    CHECK(engine.Forecast(5min).prediction == std::unexpected(ForecastError::Stale));
    CHECK(engine.ForecastAt(now, 5min).prediction == std::unexpected(ForecastError::Stale));
    CHECK(engine.ForecastAt(requested, 5min).prediction.has_value());
    CHECK(engine.ForecastAt(At(9h), 5min).prediction == std::unexpected(ForecastError::UnsupportedOrigin));

    engine.OnGap({GapReason::MissingData, observed, now});
    CHECK(!engine.Ready() && engine.Forecast(5min).last_observation == observed);
    CHECK(engine.Forecast(5min).prediction == std::unexpected(ForecastError::MissingData));
    engine.Reset();
    CHECK(!engine.Ready() && !engine.Forecast(5min).last_observation && updates == 1);
}

void CheckRv() {
    int updates = 0;
    EstimatorAdapter engine(TestModel<RvObservation>{updates}, [] { return requested; });
    CHECK(engine.Requirements().log_return && !engine.Requirements().iv_mid);
    CHECK(engine.Observe({observed, 0., {}}));
    CHECK(!engine.Observe({requested, std::nullopt, {}}));
    const auto zero = engine.Forecast(5min);
    CHECK(zero.prediction && zero.prediction->variance == 0. && zero.last_observation == observed);
    CHECK(engine.ForecastAt(requested, 5min).prediction == std::unexpected(ForecastError::UnsupportedOrigin));
    for (Duration h : {0ns, -1ns, 5min + 1ns}) {
        CHECK(engine.Forecast(h).prediction == std::unexpected(ForecastError::UnsupportedHorizon));
    }
    CHECK(updates == 1);
    CHECK(engine.Observe({At(10h + 30s), 0.125, {}}));
    CHECK(engine.Forecast(5min).prediction.value().variance == 5. / 64.);
    CHECK(engine.Forecast(1min).prediction.value().variance == 1. / 64.);
    CHECK(engine.Forecast(5min).prediction.value().variance == 5. / 64.);
    CHECK(updates == 2 && zero.prediction->variance == 0.);
    CHECK(engine.Observe({requested, std::numeric_limits<double>::max(), {}}));
    CHECK(engine.Forecast(1min).prediction == std::unexpected(ForecastError::NumericalError));
}

void CheckOverflow() {
    constexpr auto max = std::numeric_limits<std::uint64_t>::max();
    constexpr Timestamp now{max - 1};
    int updates = 0;
    EstimatorAdapter engine(TestModel<IvObservation>{updates}, [now] { return now; });
    CHECK(engine.Observe({now, 0.25, {}, {}}));
    CHECK(engine.Forecast(1ns).target == Timestamp{max});
    const auto overflow = engine.Forecast(2ns);
    CHECK(!overflow.target && overflow.prediction == std::unexpected(ForecastError::UnsupportedHorizon));
}

}  // namespace

int main() {
    CheckIv();
    CheckRv();
    CheckOverflow();
}
