#include "strategy/gamma_scalping/gamma_score.hpp"
#include "strategy/gamma_scalping/realized_vol.hpp"

#include <cmath>
#include <iostream>
#include <limits>
#include <stdexcept>
#include <vector>

namespace {

int g_failures = 0;

void Check(bool cond, const char* expr, int line) {
    if (!cond) {
        std::cerr << "FAIL " << line << ": " << expr << "\n";
        ++g_failures;
    }
}

#define CHECK(cond) Check(static_cast<bool>(cond), #cond, __LINE__)

bool Near(double got, double want, double tol) { return std::abs(got - want) <= tol; }

void TestReturns() {
    const double first = *te::LogReturn(100, 101);
    const double second = *te::LogReturn(101, 100);
    CHECK(Near(first, std::log(1.01), 1e-15));
    CHECK(Near(second, -first, 1e-15));
    const double variance = first * first + second * second;
    CHECK(Near(variance, 2.0 * std::log(1.01) * std::log(1.01), 1e-15));
    CHECK(Near(variance, 0.000198018168, 1e-12));
    CHECK(variance > 0.0);
    CHECK(te::LogReturn(100, 100) && *te::LogReturn(100, 100) == 0.0);
    CHECK(!te::LogReturn(0, 100));
    CHECK(!te::LogReturn(100, -1));

    te::PriceSample samples[3];
    samples[0].mid = 100;
    samples[0].kind = te::SampleKind::Price;
    samples[1].kind = te::SampleKind::Missing;
    samples[2].mid = 110;
    samples[2].kind = te::SampleKind::Price;
    std::vector<te::LogReturnPoint> returns;
    te::CollectReturns(samples, returns);
    CHECK(returns.empty());
}

void TestAnnualized() {
    const double returns[] = {0.01, -0.01, 0.02, -0.02};
    const double realized = te::SumSquares(returns);
    CHECK(Near(realized, 0.001, 1e-12));
    const std::optional<te::ScaledVariance> scaled = te::AnnualizeUniform(realized, 4, 86400.0, te::kSecondsPerYear);
    CHECK(scaled);
    CHECK(Near(scaled->annualized, 0.09125, 1e-12));
    CHECK(Near(scaled->volatility, std::sqrt(0.09125), 1e-12));
    CHECK(Near(scaled->volatility, 0.3020761493, 1e-10));
    CHECK(std::abs(scaled->annualized - realized * 365.0) > 0.01);
    CHECK(!te::AnnualizeUniform(-1, 4, 86400, te::kSecondsPerYear));
}

void TestRolling() {
    te::RollingVariance rolling;
    rolling.ConfigureCount(3);
    const double same[] = {0.01, -0.02, 0.03, -0.01};
    for (int i = 0; i < 3; ++i) {
        rolling.Push(i, same[i]);
    }
    CHECK(Near(rolling.sum_squares(), 0.0014, 1e-15));
    CHECK(Near(rolling.DirectSum(), rolling.sum_squares(), 0.0));
    rolling.Push(3, same[3]);
    CHECK(Near(rolling.sum_squares(), 0.0014, 1e-15));
    CHECK(Near(rolling.DirectSum(), rolling.sum_squares(), 1e-15));
    CHECK(rolling.count() == 3);
    CHECK(rolling.is_valid());

    te::RollingVariance changed;
    changed.ConfigureCount(3);
    const double moving[] = {0.01, 0.02, 0.04, 0.03};
    for (const double value : moving) {
        changed.Push(0, value);
    }
    CHECK(Near(changed.sum_squares(), 0.02 * 0.02 + 0.04 * 0.04 + 0.03 * 0.03, 1e-15));
    CHECK(std::abs(changed.sum_squares() - 0.0014) > 1e-4);
    CHECK(Near(changed.DirectSum(), changed.sum_squares(), 1e-15));

    te::RollingVariance timed;
    timed.ConfigureTime(6, 1, 8);
    timed.Push(5, 0.1);
    timed.Push(12, 0.2);
    CHECK(timed.count() == 1);
    CHECK(Near(timed.sum_squares(), 0.04, 1e-15));
}

void TestGrowingCountWindow() {
    te::RollingVariance growing;
    growing.ConfigureGrowingCount(std::numeric_limits<int>::max());
    growing.Push(0, .25);
    CHECK(growing.count() == 1 && growing.sum_squares() == .0625);
    CHECK(!growing.is_valid());

    te::RollingVariance fixed;
    fixed.ConfigureCount(3);
    growing.ConfigureGrowingCount(3);
    for (double value : {0.01, 0.002, 0.0, 0.0, 0.0, 1.0, 0x1p-36, 0.0, 0.0}) {
        fixed.Push(0, value);
        growing.Push(0, value);
        CHECK(growing.count() == fixed.count());
        CHECK(growing.sum_squares() == fixed.sum_squares());
        CHECK(growing.DirectSum() == fixed.DirectSum());
        const auto state = growing.SnapshotCount();
        CHECK(state.next == fixed.SnapshotCount().next);
        growing.ConfigureGrowingCount(3);
        CHECK(growing.RestoreCount(state));
        CHECK(growing.sum_squares() == fixed.sum_squares());
    }
    CHECK(growing.sum_squares() == 0x1p-72);
}

void TestRollingZeroWindow() {
    te::RollingVariance rolling;
    constexpr double tiny = 0x1p-36;
    for (bool timed : {false, true}) {
        if (timed) {
            rolling.ConfigureTime(2.5, 1, 7);
        } else {
            rolling.ConfigureCount(3);
        }
        double time = 0;
        for (double value : {0.01, 0.002, 0.0, 0.0, 0.0}) {
            rolling.Push(time++, value);
        }
        CHECK(rolling.count() == 3);
        CHECK(rolling.is_valid());
        CHECK(rolling.DirectSum() == 0.0);
        CHECK(rolling.sum_squares() == 0.0);
        rolling.Push(time++, tiny);
        rolling.Push(time++, 0.0);
        CHECK(rolling.sum_squares() == tiny * tiny);
        CHECK(rolling.sum_squares() == rolling.DirectSum());

        // The small square is lost in 1 + r² but must survive eviction of 1.
        // Repeat across ring wraps and different positions in the two parts.
        for (double small : {tiny, -tiny, 0x1p-537}) {
            for (double value : {1.0, small, 0.0, 0.0}) {
                rolling.Push(time++, value);
            }
            CHECK(rolling.DirectSum() == small * small);
            CHECK(rolling.sum_squares() == rolling.DirectSum());
            rolling.Push(time++, 0.0);
            CHECK(rolling.sum_squares() == 0.0);
        }
    }
}

void TestRollingExpiryAndReset() {
    te::RollingVariance rolling;
    rolling.ConfigureTime(60, 1, 0);
    CHECK(!rolling.RestoreCount({{0.01}, 1}));
    rolling.Push(1, .2);
    CHECK(rolling.count() == 0 && rolling.sum_squares() == 0);
    try {
        (void)rolling.SnapshotCount();
        CHECK(false);
    } catch (const std::logic_error&) {
    }

    rolling.ConfigureTime(3, 1, 4);
    for (int i = 0; i < 5; ++i) {
        rolling.Push(i, 1.0);
    }
    rolling.Push(5, 0x1p-36);
    CHECK(rolling.count() == 4);
    // Expire three entries across both parts, keeping the exact time boundary.
    rolling.Push(8, 0.0);
    CHECK(rolling.count() == 2);
    CHECK(rolling.coverage() == 2.0 / 3.0);
    CHECK(!rolling.is_valid());
    CHECK(rolling.sum_squares() == 0x1p-72);
    CHECK(rolling.sum_squares() == rolling.DirectSum());
    rolling.Push(12, 0.0);
    CHECK(rolling.count() == 1);
    CHECK(rolling.sum_squares() == 0.0);

    rolling.Push(13, 1.0);
    rolling.Push(16, 2.0);
    CHECK(rolling.sum_squares() == 5.0);
    rolling.ConfigureCount(1);
    CHECK(rolling.count() == 0);
    CHECK(rolling.sum_squares() == 0.0);
    rolling.Push(17, 1.0);
    rolling.Push(18, 0x1p-36);
    CHECK(rolling.count() == 1);
    CHECK(rolling.is_valid());
    CHECK(rolling.sum_squares() == 0x1p-72);
}

void TestEwma() {
    CHECK(Near(te::EwmaStep(0.0001, 0.02, 0.9), 0.00013, 1e-18));
    CHECK(Near(te::EwmaLambda(60, 60), 0.5, 1e-15));
    CHECK(te::EwmaLambda(0, 60) == 0.0);
    te::EwmaVolatility model;
    model.Configure(60, 60, 2);
    CHECK(!model.ready());
    model.Update(0.01);
    CHECK(!model.sample_variance());
    model.Update(0.01);
    CHECK(model.ready());
    CHECK(model.sample_variance() && Near(*model.sample_variance(), 0.0001, 1e-15));
    const double held = *model.sample_variance();
    model.OnGap();
    CHECK(!model.ready());
    model.Configure(60, 60, 1, te::GapPolicy::Hold);
    model.Update(0.02);
    const double before = *model.sample_variance();
    model.OnGap();
    CHECK(model.sample_variance() && *model.sample_variance() == before);
    model.Update(0);
    CHECK(*model.sample_variance() < before);
    CHECK(Near(held, 0.0001, 1e-15));
}

void TestHar() {
    te::HarModel known;
    known.ready = true;
    known.beta = {0.00001, 0.4, 0.3, 0.2};
    const double features[] = {0.0004, 0.0003, 0.0002};
    const std::optional<double> forecast = te::PredictHar(known, features);
    CHECK(forecast && Near(*forecast, 0.0003, 1e-15));

    const double rows[] = {
        1, 0, 0, 0, 1, 0, 0, 0, 1, 1, 1, 0, 0, 1, 1, 1, 0, 1,
    };
    double target[6];
    for (int row = 0; row < 6; ++row) {
        target[row] = 0.00001 + 0.4 * rows[row * 3] + 0.3 * rows[row * 3 + 1] + 0.2 * rows[row * 3 + 2];
    }
    const std::optional<te::HarModel> fit = te::FitHar(target, rows, 6, 3);
    CHECK(fit);
    CHECK(fit->beta.size() == 4);
    const double betas[] = {0.00001, 0.4, 0.3, 0.2};
    for (int i = 0; i < 4; ++i) {
        CHECK(Near(fit->beta[static_cast<std::size_t>(i)], betas[i], 1e-10));
    }
    const double collapsed[] = {1.0, 1.0, 2.0, 2.0, 3.0, 3.0, 4.0, 4.0};
    const double collapsed_target[] = {1.0, 2.0, 3.0, 4.0};
    CHECK(!te::FitHar(collapsed_target, collapsed, 4, 2));
    known.beta = {0, 1, 0, 0};
    const double negative[] = {-1.0, 0.0, 0.0};
    CHECK(!te::PredictHar(known, negative));

    double sessions[22];
    for (int i = 0; i < 21; ++i) {
        sessions[i] = 0.0002;
    }
    sessions[21] = 0.0004;
    const std::optional<te::HarSessionFeatures> built = te::HarFeaturesFromSessions(sessions);
    CHECK(built);
    CHECK(Near(built->daily, 0.0004, 1e-15));
    CHECK(Near(built->weekly, (4 * 0.0002 + 0.0004) / 5.0, 1e-15));
    CHECK(!te::HarFeaturesFromSessions(std::span<const double>(sessions, 21)));
}

void TestHorizon() {
    const te::VolForecast forecast =
        te::MakeVolatilityForecast(te::VolModel::Rolling, 0, 7.0 * 86400.0, 86400.0, 0.09, 4, 1, true, te::kSecondsPerYear);
    CHECK(forecast.is_valid);
    CHECK(forecast.status == te::VolStatus::Valid);
    CHECK(forecast.forecast_annualized_variance && Near(*forecast.forecast_annualized_variance, 0.09, 1e-15));
    CHECK(forecast.forecast_annualized_volatility && Near(*forecast.forecast_annualized_volatility, 0.30, 1e-15));
    CHECK(forecast.forecast_integrated_variance &&
          Near(*forecast.forecast_integrated_variance, 0.09 * 7.0 / 365.0, 1e-15));
    CHECK(Near(*forecast.forecast_integrated_variance, 0.001726027397, 1e-12));
    const double back = *forecast.forecast_integrated_variance / (7.0 / 365.0);
    CHECK(Near(back, 0.09, 1e-12));
    CHECK(Near(std::sqrt(back), 0.30, 1e-12));

    te::TradingCalendar calendar;
    CHECK(calendar.Add(0, 100));
    CHECK(calendar.Add(200, 300));
    const te::VolForecast inside =
        te::MakeVolatilityForecast(te::VolModel::Ewma, 10, 20, 1, 0.09, 4, 1, true, te::kSecondsPerYear, &calendar);
    CHECK(inside.is_valid);
    CHECK(!inside.includes_overnight_risk);
    const te::VolForecast across =
        te::MakeVolatilityForecast(te::VolModel::Ewma, 80, 50, 1, 0.09, 4, 1, true, te::kSecondsPerYear, &calendar);
    CHECK(!across.is_valid);
    CHECK(across.status == te::VolStatus::IncompleteOvernight);
    CHECK(across.includes_overnight_risk);
    CHECK(!te::MakeVolatilityForecast(te::VolModel::Rolling, 0, 10, 1, 0.09, 4, 1, true, te::kSecondsPerYear, nullptr, 5)
               .is_valid);
    CHECK(te::MakeVolatilityForecast(te::VolModel::Rolling, 0, te::kSecondsPerYear / 365.0, 60, 0, 10, 1, true,
                                     te::kSecondsPerYear)
              .is_valid);
    CHECK(Near(te::OvernightVariance(100, 102), std::log(1.02) * std::log(1.02), 1e-15));
}

void TestEdgeAndScore() {
    const std::optional<te::VolatilityEdge> edge = te::CompareVolatility(0.40, 0.30, 7, 7);
    CHECK(edge);
    CHECK(Near(edge->volatility_edge, 0.10, 1e-15));
    CHECK(Near(edge->variance_edge, 0.07, 1e-15));
    CHECK(Near(edge->volatility_ratio, 0.40 / 0.30, 1e-12));
    CHECK(Near(edge->variance_ratio, 0.16 / 0.09, 1e-12));
    const std::optional<te::VolatilityEdge> below = te::CompareVolatility(0.20, 0.30, 7, 7);
    CHECK(below && below->volatility_edge < 0.0 && below->variance_edge < 0.0);
    const std::optional<te::VolatilityEdge> tied = te::CompareVolatility(0.30, 0.30, 7, 7);
    CHECK(tied && tied->volatility_edge == 0.0 && tied->variance_ratio == 1.0);
    CHECK(!te::CompareVolatility(0.40, 0.30, 7, 8));
    CHECK(!te::CompareVolatility(0.40, 0, 7, 7));

    te::VolScore score;
    te::AddForecastScore(score, 0.02, 0.01);
    te::AddForecastScore(score, 0.0, 0.0);
    const te::VolScoreSummary summary = te::SummarizeForecastScore(score);
    CHECK(summary.used == 2);
    CHECK(summary.skipped_nonpositive >= 1);
    CHECK(summary.mae_variance && Near(*summary.mae_variance, 0.005, 1e-15));
    CHECK(summary.bias && Near(*summary.bias, 0.005, 1e-15));
    CHECK(summary.qlike && Near(*summary.qlike, 0.01 / 0.02 - std::log(0.01 / 0.02) - 1.0, 1e-12));
    CHECK(te::TargetOverlapsTest(0, 10, 9));
    CHECK(!te::TargetOverlapsTest(0, 10, 10));
}

void TestSamplerAndSignature() {
    te::PriceSampler sampler;
    te::FuturesQuote quote;
    quote.timestamp = 0;
    quote.bid = 100;
    quote.ask = 100;
    CHECK(sampler.Push(quote));
    quote.timestamp = 10;
    quote.bid = 101;
    quote.ask = 101;
    CHECK(sampler.Push(quote));
    const te::PriceSample early = sampler.At(5, 100);
    CHECK(early.mid && Near(*early.mid, 100, 1e-12));
    quote.timestamp = 20;
    quote.bid = 110;
    quote.ask = 110;
    CHECK(sampler.Push(quote));
    const te::PriceSample still = sampler.At(5, 100);
    CHECK(still.mid && Near(*still.mid, 100, 1e-12));
    CHECK(sampler.At(100, 30).kind == te::SampleKind::Missing);
    CHECK(!sampler.At(100, 30).mid);
    quote.timestamp = 4;
    CHECK(!sampler.Push(quote));
    quote.timestamp = 30;
    quote.ask = 90;
    CHECK(!sampler.Push(quote));

    te::PriceSampler bounce;
    for (int i = 0; i <= 60; ++i) {
        te::FuturesQuote tick;
        tick.timestamp = i;
        const double price = i % 2 == 0 ? 100.0 : 101.0;
        tick.bid = price;
        tick.ask = price;
        CHECK(bounce.Push(tick));
    }
    const double intervals[] = {1.0, 60.0};
    const std::vector<te::SignaturePoint> signature =
        te::VolatilitySignature(bounce, 0, 60, intervals, 1.0, te::kSecondsPerYear);
    CHECK(signature.size() == 2);
    CHECK(signature[0].annualized_volatility && signature[1].annualized_volatility);
    CHECK(*signature[0].annualized_volatility > *signature[1].annualized_volatility);
    CHECK(signature[0].coverage == 1.0);
    CHECK(te::DefaultSamplingSeconds().size() == 6);
    CHECK(te::DefaultRollingWindowSeconds(te::kDefaultSessionSeconds).size() == 8);
    CHECK(te::DefaultHalfLifeSeconds(te::kDefaultSessionSeconds).size() == 5);
    CHECK(te::DefaultHoldingSeconds().size() == 8);
}

}  // namespace

int main() {
    TestReturns();
    TestAnnualized();
    TestRolling();
    TestGrowingCountWindow();
    TestRollingZeroWindow();
    TestRollingExpiryAndReset();
    TestEwma();
    TestHar();
    TestHorizon();
    TestEdgeAndScore();
    TestSamplerAndSignature();
    if (g_failures != 0) {
        std::cerr << g_failures << " check(s) failed\n";
        return 1;
    }
    std::cout << "ok\n";
    return 0;
}
