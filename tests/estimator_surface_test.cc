#include "estimator/surface.hpp"
#include "estimator/journal.hpp"

#include <cmath>
#include <cstdlib>
#include <iostream>
#include <limits>
#include <stdexcept>

namespace {

using namespace std::chrono_literals;
using namespace te::estimator;

static_assert(EstimatorPair<SurfaceObservation, SurfacePrediction>);
static_assert(!EstimatorPair<SurfaceObservation, IvPrediction> && !EstimatorPair<SurfaceObservation, RvPrediction>);
static_assert(!EstimatorPair<IvObservation, SurfacePrediction> && !EstimatorPair<RvObservation, SurfacePrediction>);

void Check(bool ok, const char* expr, int line) {
    if (!ok) {
        std::cerr << "FAIL " << line << ": " << expr << '\n';
        std::exit(1);
    }
}
#define CHECK(expr) Check(static_cast<bool>(expr), #expr, __LINE__)

void Reject(auto fn) {
    try {
        fn();
        CHECK(false);
    } catch (const std::invalid_argument&) {}
}

constexpr Timestamp At(Duration time) { return {static_cast<std::uint64_t>(time.count())}; }

te::EstimatorObservation Row(double strike, char side, double iv) {
    te::EstimatorObservation row;
    row.instrument = {"option", "option", "F1", 20260320, strike, side, At(1h).ns};
    row.forward_mid = 100;
    row.iv_mid = iv;
    row.option_quote_ns = At(8s).ns;
    row.underlying_quote_ns = At(9s).ns;
    row.valid_until_ns = At(45min).ns;
    return row;
}

void TestBuild() {
    const double high = std::log(1.25);
    const double grid[]{-0.1, 0, high / 4, high, 0.3};
    te::EstimatorObservation rows[]{Row(125, 'P', 0.30), Row(100, 'C', 0.18), Row(100, 'P', 0.22),
                                    Row(110, 'C', 0.90)};
    rows[0].underlying_quote_ns = At(6s).ns;
    rows[1].option_quote_ns = At(7s).ns;
    rows[2].valid_until_ns = At(40min).ns;
    rows[3].status = "stale_quote";
    const auto obs = BuildSurface(At(10s), rows, grid);
    CHECK(obs.underlying_id == "F1" && obs.expiry == 20260320 && obs.expiry_ns == At(1h).ns);
    CHECK(obs.time == At(10s) && obs.nodes.size() == std::size(grid));
    for (std::size_t i = 0; i < obs.nodes.size(); ++i) CHECK(obs.nodes[i].k == grid[i]);
    const auto& nodes = obs.nodes;
    CHECK(nodes[0].status == "outside_range" && !nodes[0].iv && !nodes[0].quote);
    CHECK(nodes[4].status == "outside_range" && !nodes[4].iv && !nodes[4].quote);
    CHECK(nodes[1].iv == 0.20 && nodes[1].quote == At(7s) && nodes[1].valid_until_ns == At(40min).ns);
    CHECK(nodes[3].iv == 0.30 && nodes[3].quote == At(6s) && nodes[3].valid_until_ns == At(45min).ns);
    CHECK(nodes[2].status == "ok" && nodes[2].iv && std::abs(*nodes[2].iv - 0.225) < 1e-14);
    CHECK(nodes[2].quote == At(6s) && nodes[2].valid_until_ns == At(40min).ns);
    te::EstimatorObservation duplicates[]{rows[1], rows[2], Row(100, 'P', 0.26)};
    const auto combined = BuildSurface(At(10s), duplicates, grid);
    CHECK(combined.nodes[1].iv && std::abs(*combined.nodes[1].iv - 0.21) < 1e-14);
    duplicates[2].forward_mid = 101;
    Reject([&] { (void)BuildSurface(At(10s), duplicates, grid); });

    rows[1].option_quote_ns = At(11s).ns;
    CHECK(BuildSurface(At(10s), rows, grid).nodes[1].iv == 0.22);
    rows[2].instrument.underlying_id = "F2";
    Reject([&] { (void)BuildSurface(At(10s), rows, grid); });
    rows[2].instrument.underlying_id = "F1";
    rows[2].instrument.expiry++;
    Reject([&] { (void)BuildSurface(At(10s), rows, grid); });
    Reject([&] { (void)BuildSurface(At(10s), {}, grid); });
}

void TestDecimalPrices() {
    const double grid[]{0};
    for (bool lower : {true, false}) {
        const double strike = lower ? 0.3 : 3 * 0.1;
        const double forward = lower ? 3 * 0.1 : 0.3;
        te::EstimatorObservation rows[]{Row(strike, 'C', 0.25), Row(lower ? 0.4 : 0.2, 'P', 0.50)};
        rows[0].forward_mid = rows[1].forward_mid = forward;
        rows[1].option_quote_ns = At(5s).ns;
        rows[1].valid_until_ns = At(20min).ns;
        const auto single = std::span(rows).first(1);
        const auto atm = BuildSurface(At(10s), single, grid).nodes.front();
        CHECK(atm.k == 0 && atm.iv == 0.25 && atm.status == "ok");
        const auto inside = BuildSurface(At(10s), rows, grid).nodes.front();
        CHECK(inside.k == 0 && inside.iv == 0.25 && inside.quote == At(8s));
        CHECK(inside.valid_until_ns == At(45min).ns);
        rows[0].instrument.strike += lower ? -1e-14 : 1e-14;
        const auto outside = BuildSurface(At(10s), single, grid).nodes.front();
        CHECK(outside.k == 0 && !outside.iv && outside.status == "outside_range");
    }
}

void TestMissing() {
    const double grid[]{0};
    te::EstimatorObservation row[]{Row(100, 'C', 0)};
    const auto sample = [&] { return BuildSurface(At(10s), row, grid).nodes.front(); };
    CHECK(sample().iv == 0);
    row[0].status = "stale_quote";
    CHECK(!sample().iv && sample().status == "stale_quote");
    row[0].status = "ok";
    row[0].underlying_quote_ns = At(10s + 1ns).ns;
    CHECK(!sample().iv && sample().status == "future_quote");
    row[0].underlying_quote_ns.reset();
    CHECK(!sample().iv && sample().status == "missing_timestamp");
    row[0].underlying_quote_ns = At(10s).ns;
    row[0].valid_until_ns = At(10s).ns;
    CHECK(!sample().iv && sample().status == "session_closed");
    row[0].valid_until_ns = 0;
    CHECK(sample().valid_until_ns == At(1h).ns);
    row[0].iv_mid = std::numeric_limits<double>::quiet_NaN();
    CHECK(!sample().iv && sample().status == "invalid_iv");
}

void TestModel() {
    const te::EstimatorModelSettings settings{.id = "persist", .kind = "surface_persistence", .min_observations = 1};
    auto now = At(10s);
    auto clock = [&] { return now; };
    Reject([&] { (void)MakeSurfaceEstimator(settings, {}); });
    Reject([&] { (void)MakeSurfaceEstimator({.id = "iv", .kind = "persistence"}, clock); });
    auto model = MakeSurfaceEstimator(settings, clock);
    CHECK(model->Requirements().iv_mid && !model->Requirements().log_return);
    CHECK(!model->Ready() && model->Forecast(1min).prediction == std::unexpected(ForecastError::Warmup));
    const double grid[]{-0.2, 0, 0.1};
    te::EstimatorObservation rows[]{Row(100, 'C', 0.25), Row(125, 'P', 0.35)};
    const auto first = BuildSurface(now, rows, grid);
    CHECK(model->Observe(first) && model->Ready());
    CHECK(!model->Observe(first));
    for (const auto horizon : {1min, 5min, 1min}) {
        const auto result = model->Forecast(horizon);
        CHECK(result.now == now && result.origin == now && result.last_observation == now);
        CHECK(result.target == At(10s + horizon) && result.prediction);
        const auto& pred = *result.prediction;
        CHECK(pred.underlying_id == "F1" && pred.expiry == 20260320 && pred.nodes.size() == std::size(grid));
        for (std::size_t i = 0; i < pred.nodes.size(); ++i) {
            CHECK(pred.nodes[i].k == grid[i] && pred.nodes[i].iv == first.nodes[i].iv);
            CHECK(pred.nodes[i].status == first.nodes[i].status && pred.nodes[i].quote == first.nodes[i].quote);
        }
    }
    CHECK(model->Forecast(0s).prediction == std::unexpected(ForecastError::UnsupportedHorizon));
    CHECK(model->Forecast(1h - 10s).prediction == std::unexpected(ForecastError::UnsupportedHorizon));
    CHECK(model->ForecastAt(At(11s), 1min).prediction == std::unexpected(ForecastError::UnsupportedOrigin));
    now = At(20s);
    auto next = BuildSurface(now, std::span(rows).first(1), grid);
    next.underlying_id = "F2";
    CHECK(!model->Observe(next));
    next.underlying_id = "F1";
    ++next.expiry;
    CHECK(!model->Observe(next));
    --next.expiry;
    next.nodes.front().k = -0.1;
    CHECK(!model->Observe(next));
    next.nodes.front().k = grid[0];
    next.nodes[1].quote = At(21s);
    CHECK(!model->Observe(next));
    CHECK(model->Forecast(1min).last_observation == first.time);
    next.nodes[1].quote = now;
    CHECK(model->Observe(next));
    const auto partial = model->Forecast(1min);
    CHECK(partial.prediction && !partial.prediction->nodes[2].iv && partial.prediction->nodes[1].iv);
    now = At(45min);
    CHECK(model->Forecast(1min).prediction == std::unexpected(ForecastError::Stale));
    model->OnGap({GapReason::SessionBreak, next.time, now});
    CHECK(!model->Ready() && !model->Forecast(1min).last_observation);
    next.time = now;
    next.nodes[1].valid_until_ns = At(55min).ns;
    next.underlying_id = "F2";
    CHECK(!model->Observe(next));
    model->Reset();
    CHECK(model->Observe(next) && model->Ready());
}

}  // namespace

int main() {
    TestBuild();
    TestDecimalPrices();
    TestMissing();
    TestModel();
}
