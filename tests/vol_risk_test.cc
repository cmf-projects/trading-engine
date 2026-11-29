#include "strategy/gamma_scalping/vol_risk.hpp"

#include <array>
#include <cmath>
#include <iostream>
#include <limits>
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

void TestParallel() {
    const te::TaylorParts down = te::TaylorMove(0, 0, 0, 40000, 0, 10000, 0, -0.03, 0, 0, 1);
    CHECK(Near(down.vega_pnl, -1200, 1e-12));
    CHECK(Near(down.volga_pnl, 4.5, 1e-12));
    CHECK(Near(down.approximate, -1195.5, 1e-12));
    const te::TaylorParts up = te::TaylorMove(0, 0, 0, 40000, 0, 10000, 0, 0.03, 0, 0, 1);
    CHECK(Near(up.vega_pnl, 1200, 1e-12));
    CHECK(Near(up.volga_pnl, 4.5, 1e-12));
    CHECK(Near(up.approximate, 1204.5, 1e-12));
    CHECK(std::abs(down.approximate) != std::abs(up.approximate));
    CHECK(Near(te::CrushedIv(0.40, 0.05, te::IvShockKind::AbsoluteCrush), 0.35, 1e-15));
    CHECK(Near(te::CrushedIv(0.40, 0.20, te::IvShockKind::RelativeCrush), 0.32, 1e-15));
    CHECK(!(te::CrushedIv(0.04, 0.05, te::IvShockKind::AbsoluteCrush) > 0.0));
}

void TestJoint() {
    const te::TaylorParts parts = te::TaylorMove(0, 40, 0, 40000, 200, 10000, 5, -0.03, 0, 0, 50);
    CHECK(Near(parts.delta_pnl, 0, 1e-12));
    CHECK(Near(parts.gamma_pnl, 500, 1e-12));
    CHECK(Near(parts.vega_pnl, -1200, 1e-12));
    CHECK(Near(parts.vanna_pnl, -30, 1e-12));
    CHECK(Near(parts.volga_pnl, 4.5, 1e-12));
    CHECK(Near(parts.approximate, -725.5, 1e-12));
    CHECK(parts.approximate < 0.0);
    CHECK(parts.gamma_pnl > 0.0);
}

void TestFactors() {
    te::VolLeg legs[3];
    const double strikes[] = {100 * std::exp(-0.10), 100, 100 * std::exp(0.10)};
    for (int i = 0; i < 3; ++i) {
        legs[i].instrument_id = i + 1;
        legs[i].strike = strikes[i];
        legs[i].quantity = 1;
        legs[i].multiplier = 1;
        legs[i].vega = 10000;
        legs[i].iv = 0.30;
        legs[i].expiry = 0.25;
        legs[i].option_type = 1;
    }
    const te::FactorExposure exposure = te::FactorExposures(legs, 100, 0.10);
    CHECK(exposure.ok);
    CHECK(Near(exposure.level_vega, 30000, 1e-8));
    CHECK(Near(exposure.skew_vega, 0, 1e-8));
    CHECK(Near(exposure.curvature_vega, 20000, 1e-8));
    const te::FactorShock shock{-0.02, 0.01, 0.005};
    CHECK(Near(te::FactorDIv(-1, shock), -0.025, 1e-15));
    CHECK(Near(te::FactorDIv(0, shock), -0.020, 1e-15));
    CHECK(Near(te::FactorDIv(1, shock), -0.005, 1e-15));
    CHECK(Near(te::FactorVegaPnl(exposure, shock), -500, 1e-8));
    double summed = 0;
    for (const double z : {-1.0, 0.0, 1.0}) {
        summed += 10000.0 * te::FactorDIv(z, shock);
    }
    CHECK(Near(summed, te::FactorVegaPnl(exposure, shock), 1e-8));
}

void TestVolgaMatrix() {
    te::VolLeg legs[3];
    const double strikes[] = {100 * std::exp(-0.10), 100, 100 * std::exp(0.10)};
    for (int i = 0; i < 3; ++i) {
        legs[i].strike = strikes[i];
        legs[i].quantity = 1;
        legs[i].multiplier = 1;
        legs[i].volga = 1000;
        legs[i].iv = 0.30;
    }
    const te::FactorVolga matrix = te::FactorVolgaMatrix(legs, 100, 0.10);
    CHECK(matrix.ok);
    const double want[] = {3000, 0, 2000, 0, 2000, 0, 2000, 0, 2000};
    for (int i = 0; i < 9; ++i) {
        CHECK(Near(matrix.m[i], want[i], 1e-6));
    }
    const te::FactorShock shock{-0.02, 0.01, 0.005};
    CHECK(Near(te::FactorVolgaQuadratic(matrix, shock), 0.525, 1e-9));
    double direct = 0;
    for (const double z : {-1.0, 0.0, 1.0}) {
        const double d_iv = te::FactorDIv(z, shock);
        direct += 0.5 * 1000.0 * d_iv * d_iv;
    }
    CHECK(Near(direct, 0.525, 1e-9));
}

void TestBreakEven() {
    const te::BreakEvenIv flat = te::BreakEvenIvDrop(500, 20000, 0);
    CHECK(flat.linear_status == te::BreakEvenIvStatus::Found);
    CHECK(Near(flat.linear, 0.025, 1e-12));
    CHECK(Near(flat.quadratic, 0.025, 1e-12));
    CHECK(flat.exact && Near(*flat.exact, 0.025, 1e-6));
    const te::RiskRatio zeroed = te::VolatilityRisk(500, 20000 * -0.025);
    CHECK(Near(zeroed.adjusted_pnl, 0, 1e-9));
    const te::BreakEvenIv curved = te::BreakEvenIvDrop(500, 20000, 10000);
    CHECK(curved.quadratic_status == te::BreakEvenIvStatus::Found);
    CHECK(curved.quadratic > flat.linear);
    CHECK(curved.quadratic < flat.linear + 0.01);
    CHECK(te::BreakEvenIvDrop(-1, 20000, 0).linear_status == te::BreakEvenIvStatus::NonPositivePnl);
    CHECK(te::BreakEvenIvDrop(500, -10, 0).linear_status == te::BreakEvenIvStatus::NoRoot);
}

void TestKalman() {
    const double vega[] = {10000, 20000};
    const double full[] = {0.0001, 0.00005, 0.00005, 0.0004};
    const te::CovarianceRisk risk = te::IvEstimationRisk(vega, full, 2, 1e-10, 1e-6);
    CHECK(risk.status == te::CovarianceStatus::Ok);
    CHECK(Near(risk.variance, 190000, 1e-6));
    CHECK(Near(risk.standard_deviation, 435.889894, 1e-4));
    const double diag[] = {0.0001, 0, 0, 0.0004};
    const te::CovarianceRisk alone = te::IvEstimationRisk(vega, diag, 2, 1e-10, 1e-6);
    CHECK(Near(alone.variance, 170000, 1e-6));
    CHECK(Near(alone.standard_deviation, 412.310563, 1e-4));
    CHECK(risk.variance > alone.variance);
    const double skew[] = {0.0001, 0.01, 0.0, 0.0004};
    CHECK(te::IvEstimationRisk(vega, skew, 2, 1e-8, 1e-6).status == te::CovarianceStatus::Asymmetric);
    const double bad[] = {-1.0, 0, 0, -1.0};
    CHECK(te::IvEstimationRisk(vega, bad, 2, 1e-8, 1e-4).status == te::CovarianceStatus::Negative);
    const double tiny[] = {-1e-12, 0, 0, -1e-12};
    const te::CovarianceRisk rounded = te::IvEstimationRisk(vega, tiny, 2, 1e-8, 1e-3);
    CHECK(rounded.status == te::CovarianceStatus::Ok);
    CHECK(Near(rounded.variance, 0, 0));
    CHECK(te::IvEstimationRisk({}, {}, 0, 0, 0).status == te::CovarianceStatus::Missing);
}

void TestRatio() {
    const te::RiskRatio ratio = te::VolatilityRisk(500, -750);
    CHECK(Near(ratio.stress_loss, 750, 1e-12));
    CHECK(ratio.ratio && Near(*ratio.ratio, 1.5, 1e-12));
    CHECK(ratio.coverage && Near(*ratio.coverage, 500.0 / 750.0, 1e-12));
    CHECK(Near(ratio.adjusted_pnl, -250, 1e-12));
    te::PortfolioVolatilityRiskResult risk;
    risk.is_valid = true;
    risk.portfolio_conservative_expected_pnl = 500;
    risk.volatility_stress_loss = 750;
    risk.volatility_risk_ratio = 1.5;
    risk.scenario_results.push_back({});
    risk.scenario_results.back().is_valid = true;
    te::VolRiskLimits limits;
    limits.enabled = true;
    limits.max_volatility_risk_ratio = 1;
    CHECK(!te::VolLimitsPass(risk, limits));
    const te::RiskRatio flat = te::VolatilityRisk(500, 0);
    CHECK(!flat.ratio);
    CHECK(!flat.coverage);
}

void TestReprice() {
    te::VolLeg leg;
    leg.option_type = 1;
    leg.quantity = 1;
    leg.multiplier = 100;
    leg.strike = 100;
    leg.expiry = 0.25;
    leg.iv = 0.20;
    const te::Black76 base_spec{100, 100, 0.20, 0.25, 1};
    const te::Black76Greeks model = te::PriceGreeks(te::OptionRight::Call, base_spec);
    leg.delta = model.delta;
    leg.gamma = model.gamma;
    leg.vega = model.vega;
    leg.vanna = model.vanna;
    leg.volga = model.volga;
    te::ShockSpec shock;
    shock.kind = te::IvShockKind::Factor;
    shock.factor.level = -0.05;
    const te::ScenarioResult priced = te::RepriceShock(std::span<const te::VolLeg>(&leg, 1), 100, shock);
    CHECK(priced.is_valid);
    CHECK(Near(model.price, 3.987761, 1e-5));
    const te::Black76 low_spec{100, 100, 0.15, 0.25, 1};
    const double low = te::PriceGreeks(te::OptionRight::Call, low_spec).price;
    CHECK(Near(low, 2.991366, 1e-5));
    CHECK(Near(priced.exact_stress_pnl, 100.0 * (low - model.price), 1e-8));
    CHECK(Near(priced.exact_stress_pnl, -99.6395, 1e-3));
    CHECK(priced.exact_stress_pnl < 0.0);

    te::ShockSpec small = shock;
    small.factor.level = -0.001;
    const te::ScenarioResult close = te::RepriceShock(std::span<const te::VolLeg>(&leg, 1), 100, small);
    CHECK(close.is_valid);
    CHECK(std::abs(close.approximation_error) < std::abs(priced.approximation_error));

    const std::vector<double> cached = te::CacheInstrumentStress(std::span<const te::VolLeg>(&leg, 1), 100, shock);
    CHECK(cached.size() == 1);
    te::VolLeg scaled = leg;
    scaled.quantity = 2;
    CHECK(Near(te::PortfolioFromCache(std::span<const te::VolLeg>(&scaled, 1), cached, 0, 50, 0),
               2.0 * priced.exact_stress_pnl, 1e-8));
}

void TestNoDoubleCount() {
    te::VolLeg leg;
    leg.option_type = 1;
    leg.quantity = 1;
    leg.multiplier = 1;
    leg.strike = 100;
    leg.expiry = 0.25;
    leg.iv = 0.30;
    const te::Black76 spec{100, 100, 0.30, 0.25, 1};
    const te::Black76Greeks greeks = te::PriceGreeks(te::OptionRight::Call, spec);
    leg.delta = greeks.delta;
    leg.gamma = greeks.gamma;
    leg.vega = greeks.vega;
    leg.vanna = greeks.vanna;
    leg.volga = greeks.volga;
    te::ShockSpec shock;
    shock.price_fraction = 0.05;
    shock.dynamics = te::SmileDynamics::StickyMoneyness;
    shock.smile.linear = true;
    shock.smile.level = 0.30;
    shock.smile.slope = -0.20;
    const double scenario_k = std::log(100.0 / 105.0);
    const double scenario_iv = 0.30 - 0.20 * scenario_k;
    CHECK(Near(scenario_iv, 0.309758033, 1e-8));
    const te::ScenarioResult priced = te::RepriceShock(std::span<const te::VolLeg>(&leg, 1), 100, shock);
    CHECK(priced.is_valid);
    CHECK(Near(priced.incremental_volatility_pnl, 0, 1e-9));
    const te::Black76Greeks scenario = te::PriceGreeks(te::OptionRight::Call, te::Black76{105, 100, scenario_iv, 0.25, 1});
    CHECK(Near(priced.exact_stress_pnl, scenario.price - greeks.price, 1e-8));

    te::Black76Greeks shifted = greeks;
    CHECK(te::ApplyStickyMoneyness(shifted, 100, -0.20, 0));
    te::ShockSpec tiny = shock;
    tiny.price_fraction = 0.001;
    const te::ScenarioResult small = te::RepriceShock(std::span<const te::VolLeg>(&leg, 1), 100, tiny);
    const double d_f = 0.1;
    const double effective = shifted.delta_effective * d_f + 0.5 * shifted.gamma_effective * d_f * d_f;
    CHECK(std::abs(small.approximate_stress_pnl - small.exact_stress_pnl) < 0.05 * std::max(1e-6, std::abs(small.exact_stress_pnl)));
    CHECK(std::abs(effective - small.exact_stress_pnl) < 0.05 * std::max(1e-6, std::abs(small.exact_stress_pnl)));
}

void TestFuturesHedge() {
    const te::TaylorParts parts = te::TaylorMove(500, 40, 0, 1000, 10, -20, 2, 0, 0, -10, 50);
    CHECK(Near(parts.delta_pnl, 1000, 1e-12));
    CHECK(Near(parts.futures_pnl, -1000, 1e-12));
    CHECK(Near(parts.delta_pnl + parts.futures_pnl, 0, 1e-12));
    CHECK(Near(parts.gamma_pnl, 80, 1e-12));
    CHECK(parts.approximate != 0.0);
}

void TestExtras() {
    const te::TaylorParts zero = te::TaylorMove(1, 1, 1, 1, 1, 1, 0, 0, 0, 0, 1);
    CHECK(Near(zero.approximate, 0, 1e-15));
    CHECK(te::TaylorMove(std::numeric_limits<double>::quiet_NaN(), 0, 0, 0, 0, 0, 0, 0, 0, 0, 1).approximate == 0.0);
    CHECK(te::DefaultLevelShocks().size() == 11);
    CHECK(te::DefaultRelativeCrushes().size() == 5);
    const double k[] = {-0.10, 0.0, 0.10};
    const double iv[] = {0.32, 0.30, 0.28};
    const te::LocalFactors fit = te::FitSmileFactors(k, iv, {}, 0.10, 10);
    CHECK(fit.ok);
    CHECK(Near(fit.level, 0.30, 1e-8));
    CHECK(Near(fit.skew, -0.02, 1e-8));
    CHECK(Near(fit.curvature, 0, 1e-6));
    te::FactorTape tape;
    te::LocalFactors point = fit;
    point.ok = false;
    CHECK(!tape.Append(2, point));
    point.ok = true;
    CHECK(tape.Append(1, point));
    CHECK(!tape.Append(0.5, point));
    point.level = 0.31;
    CHECK(tape.Append(2, point));
    CHECK(tape.Changes().status == te::HistoryStatus::Insufficient);
    point.level = 0.29;
    CHECK(tape.Append(3, point));
    CHECK(tape.Changes().status == te::HistoryStatus::Ok);
    const std::optional<double> worst = te::WorstSmileAdjustedPnl(100, std::array<double, 2>{-30, -10});
    CHECK(worst && Near(*worst, 70, 1e-12));
}

}  // namespace

int main() {
    TestParallel();
    TestJoint();
    TestFactors();
    TestVolgaMatrix();
    TestBreakEven();
    TestKalman();
    TestRatio();
    TestReprice();
    TestNoDoubleCount();
    TestFuturesHedge();
    TestExtras();
    if (g_failures != 0) {
        std::cerr << g_failures << " check(s) failed\n";
        return 1;
    }
    std::cout << "ok\n";
    return 0;
}
