#include "estimator/checkpoint.hpp"
#include "estimator/ensemble.hpp"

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

void IvAverage() {
    constexpr double large = std::numeric_limits<double>::max();
    te::EstimatorSettings settings{
        .models = {{.id = "last", .min_observations = 1}, {.id = "mean", .kind = "rolling"}},
        .ensemble = te::EnsembleSettings{"blend", {{"last", large}, {"mean", large / 2}}}};
    CHECK(te::ValidateEstimatorSettings(settings));
    const auto clock = [] { return At(10h + 45s); };
    auto model = MakeIvEnsemble(settings, clock);
    auto isolated = MakeIvEnsemble(settings, clock);
    CHECK(model->Requirements().iv_mid && !model->Requirements().spread);
    CHECK(model->Observe({At(10h - 1min), .125, {}, {}}));
    const auto first = model->Forecast(1min);
    CHECK(!model->Ready() && first.prediction == std::unexpected(Warmup));
    CHECK(first.members.size() == 2 && first.members[0].first == "last" && first.members[1].first == "mean");
    CHECK(first.members[0].second.prediction->iv == .125);
    CHECK(first.members[1].second.prediction == std::unexpected(Warmup));
    CHECK(model->Observe({At(10h), .5, {}, {}}));
    CHECK(!model->Observe({At(10h), .25, {}, {}}));
    CHECK(model->Ready() && !isolated->Ready());
    CHECK(!isolated->Forecast(1min).origin);
    const auto result = model->Forecast(5min);
    CHECK(result.now == clock() && result.last_observation == At(10h));
    CHECK(result.origin == At(10h) && result.target == At(10h + 5min));
    CHECK(result.prediction && result.prediction->iv == .4375);
    CHECK(model->ForecastAt(At(10h), 1min).prediction->iv == .4375);
    CHECK(model->ForecastAt(clock(), 1min).prediction == std::unexpected(UnsupportedOrigin));
    CHECK(model->Forecast(1ns).prediction == std::unexpected(UnsupportedHorizon));
    CHECK(model->Forecast(0s).prediction == std::unexpected(UnsupportedHorizon));
    auto snapshot = te::checkpoint::Archive::Create(clock().ns);
    model->Checkpoint(snapshot);
    auto input = te::checkpoint::Archive::Parse(snapshot.Dump());
    isolated->Checkpoint(input);
    CHECK(isolated->Forecast(5min).prediction->iv == .4375);
    model->Reset();
    CHECK(!model->Ready() && !model->Forecast(1min).last_observation);
    CHECK(isolated->Ready());
}

void RvGapAndResume() {
    te::EstimatorSettings settings{
        .models = {{.id = "slow", .kind = "fast_slow"}, {.id = "roll", .kind = "rolling"}},
        .target = "rv",
        .ensemble = te::EnsembleSettings{"pair", {{"slow", 1}, {"roll", 3}}}};
    CHECK(te::ValidateEstimatorSettings(settings));
    auto now = At(10h);
    const auto clock = [&] { return now; };
    auto model = MakeRvEnsemble(settings, "F", clock);
    CHECK(model->Requirements().log_return && !model->Requirements().spread);
    CHECK(model->Observe({At(10h - 1min), .01, {}}));
    CHECK(model->Observe({now, -.02, {}}));
    CHECK(model->Ready());
    CHECK(model->Forecast(65s).prediction == std::unexpected(UnsupportedHorizon));
    model->OnGap({GapReason::TradingHalt, now, At(10h + 1min)});
    now = At(10h + 1min);
    auto snapshot = te::checkpoint::Archive::Create(now.ns);
    model->Checkpoint(snapshot);
    auto input = te::checkpoint::Archive::Parse(snapshot.Dump());
    const auto rejects = [&](const te::EstimatorSettings& config, std::string future) {
        try {
            MakeRvEnsemble(config, future, clock)->Checkpoint(input);
            return false;
        } catch (const std::runtime_error&) {
            return true;
        }
    };
    CHECK(rejects(settings, "G"));
    auto other = settings;
    other.ensemble->id = "elsewhere";
    CHECK(rejects(other, "F"));
    other = settings;
    other.ensemble->weights["roll"] = 2;
    CHECK(rejects(other, "F"));
    other.models[1].id = "new";
    other.ensemble->weights = {{"slow", 1}, {"new", 3}};
    CHECK(rejects(other, "F"));
    auto resumed = MakeRvEnsemble(settings, "F", clock);
    resumed->Checkpoint(input);
    for (auto* view : {model.get(), resumed.get()}) {
        const auto gap = view->Forecast(1min);
        CHECK(!view->Ready() && !gap.prediction && !gap.last_observation && !gap.origin && !gap.target);
        CHECK(gap.members[0].second.last_observation == At(10h));
        CHECK(gap.members[0].second.prediction == std::unexpected(MissingData));
        CHECK(!gap.members[1].second.last_observation);
        CHECK(gap.members[1].second.prediction == std::unexpected(Warmup));
    }
    now = At(10h + 3min);
    for (auto* view : {model.get(), resumed.get()}) {
        CHECK(view->Observe({now, .03, {}}));
        const auto warm = view->Forecast(1min);
        CHECK(warm.prediction == std::unexpected(Warmup));
        CHECK(warm.members[0].second.prediction && !warm.members[1].second.prediction);
    }
    now = At(10h + 4min);
    CHECK(model->Observe({now, .01, {}}) && resumed->Observe({now, .01, {}}));
    for (auto horizon : {1min, 5min}) {
        const auto result = model->Forecast(horizon);
        const auto slow = result.members[0].second.prediction->variance;
        const auto rolling = result.members[1].second.prediction->variance;
        CHECK(slow != rolling && std::abs(result.prediction->variance - (slow + 3 * rolling) / 4) < 1e-16);
        CHECK(result.prediction->variance == resumed->Forecast(horizon).prediction->variance);
    }
    settings.models[0].training = te::RvTrainingPeriod{"G", 60, 0, At(9h).ns};
    auto foreign = MakeRvEnsemble(settings, "F", clock);
    CHECK(foreign->Observe({At(10h), .01, {}}));
    CHECK(foreign->Observe({At(10h + 1min), .02, {}}));
    CHECK(foreign->Ready() && foreign->Forecast(5min).prediction == std::unexpected(OutsideTrainingScope));
}

struct Probe final : IEstimator<IvObservation, IvPrediction> {
    ForecastResult<IvPrediction> result{At(10h), At(10h), At(10h), At(10h + 1min), IvPrediction{0}};
    bool accept = true;
    FeatureRequirements Requirements() const override { return {.iv_mid = true}; }
    bool Observe(const IvObservation& obs) override {
        if (!accept) return false;
        result.last_observation = result.origin = obs.time;
        result.target = Timestamp{obs.time.ns + At(1min).ns};
        return true;
    }
    void OnGap(const GapEvent&) override {}
    void Reset() override {}
    bool Ready() const override { return true; }
    ForecastResult<IvPrediction> Forecast(Duration) const override { return result; }
    ForecastResult<IvPrediction> ForecastAt(Timestamp now, Duration) const override {
        auto shifted = result;
        shifted.now = now;
        shifted.origin = now;
        shifted.target = At(10h + 2min);
        return shifted;
    }
};

void CheckMemberResults() {
    auto first = std::make_unique<Probe>();
    auto second = std::make_unique<Probe>();
    auto& a = first->result;
    auto& b = second->result;
    auto& accept = second->accept;
    std::vector<EnsembleMember<IvObservation>> members;
    members.push_back({"one", 1, std::move(first)});
    members.push_back({"two", 1, std::move(second)});
    auto model = MakeIvEnsemble(std::move(members), [] { return At(10h); });
    accept = false;
    CHECK(model->Observe({At(10h - 1min), 0, {}, {}}));
    CHECK(!model->Ready() && !model->Forecast(1min).prediction);
    accept = true;
    CHECK(model->Observe({At(10h), 0, {}, {}}) && model->Ready());
    const auto original = b;
    const auto fails = [&](ForecastError error) {
        CHECK(model->Forecast(1min).prediction == std::unexpected(error));
        b = original;
    };
    CHECK(model->Forecast(1min).prediction->iv == 0);
    CHECK(model->ForecastAt(At(10h + 1min), 1min).prediction->iv == 0);
    b.now = At(10h + 1ns);
    fails(UnsupportedOrigin);
    b.last_observation = At(10h - 1ns);
    fails(UnsupportedOrigin);
    b.origin = At(10h - 1ns);
    fails(UnsupportedOrigin);
    b.target = At(10h + 2min);
    fails(UnsupportedHorizon);
    b.prediction = IvPrediction{std::numeric_limits<double>::infinity()};
    fails(NumericalError);
    b.prediction = IvPrediction{-.01};
    fails(NumericalError);
    a.prediction = std::unexpected(Stale);
    b.prediction = std::unexpected(MissingData);
    const auto refused = model->Forecast(1min);
    CHECK(!refused.prediction && refused.members.size() == 2);
    CHECK(refused.members[0].second.prediction == std::unexpected(Stale));
    CHECK(refused.members[1].second.prediction == std::unexpected(MissingData));
}

}  // namespace

int main() {
    IvAverage();
    RvGapAndResume();
    CheckMemberResults();
}
