#include "strategy/gamma_scalping/expected_pnl.hpp"

#include <cmath>
#include <iostream>
#include <limits>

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

constexpr double kWeek = 7.0 * 86400.0;

te::ExpectedPnLInput Base() {
    te::ExpectedPnLInput in;
    in.instrument_id = 7;
    in.expiration = 40.0 / 365.0;
    in.strike = 100;
    in.option_type = 1;
    in.holding_seconds = kWeek;
    in.option_quantity = 10;
    in.threshold_multiplier = 5;
    in.delta_threshold = 0.5;
    in.forward = 100;
    in.position_gamma = 20;
    in.position_theta = -6000;
    in.gamma_in_futures = 0.4;
    in.option_round_trip = 220;
    in.hedge_cost_per_contract = 2.5;
    in.hedge_unit_cost = 0.05;
    in.initial_hedge_cost = 25;
    in.estimated_final_hedge_cost = 25;
    in.option_premium = 10 * 100 * 3.1;
    in.forecast_rv = 0.50;
    in.forecast_valid = true;
    in.forecast_horizon_seconds = kWeek;
    in.expiry_years = 1;
    in.quotes_fresh = true;
    return in;
}

double Years() { return 7.0 / 365.0; }

void TestBasic() {
    const te::ExpectedPnLInput in = Base();
    te::ExpectedPnLResult direct;
    te::FillExpectedPnL(in, direct);
    const double integrated = 0.25 * Years();
    CHECK(direct.is_valid);
    CHECK(direct.status == te::PnLStatus::Valid);
    CHECK(Near(direct.forecast_integrated_variance, integrated, 1e-12));
    CHECK(Near(direct.forecast_integrated_variance, 0.004794520548, 1e-12));
    CHECK(Near(direct.expected_gamma_pnl, 479.452054795, 1e-6));
    CHECK(Near(direct.expected_theta_pnl, -115.068493151, 1e-6));
    CHECK(direct.expected_theta_pnl < 0.0);
    CHECK(Near(direct.expected_gross_pnl, 364.383561644, 1e-6));
    CHECK(Near(direct.expected_hedge_count, 30.684931507, 1e-6));
    CHECK(Near(direct.expected_hedge_turnover, 15.342465753, 1e-6));
    CHECK(Near(direct.expected_hedge_count * direct.delta_threshold, direct.expected_hedge_turnover, 1e-9));
    CHECK(Near(direct.expected_dynamic_hedge_cost, 38.356164384, 1e-6));
    CHECK(Near(direct.expected_hedge_turnover * 2.5, direct.expected_dynamic_hedge_cost, 1e-9));
    CHECK(Near(direct.expected_total_trading_cost, 308.356164384, 1e-6));
    CHECK(Near(direct.expected_net_pnl, 56.027397260, 1e-6));
    CHECK(direct.expected_pnl_per_option && Near(*direct.expected_pnl_per_option, 5.602739726, 1e-6));
    CHECK(Near(direct.expected_net_pnl, direct.expected_gamma_pnl + direct.expected_theta_pnl - direct.option_round_trip_cost -
                                             direct.expected_dynamic_hedge_cost - direct.initial_hedge_cost -
                                             direct.estimated_final_hedge_cost,
               1e-8));
    CHECK(Near(direct.expected_net_pnl_without_costs, direct.expected_gross_pnl, 1e-12));
    CHECK(direct.has_positive_expected_pnl);
    CHECK(direct.is_final_hedge_cost_estimated);
    CHECK(direct.forecast_timestamp == 0.0);

    te::ExpectedPnLInput given = in;
    given.forecast_has_integrated = true;
    given.forecast_integrated_variance = integrated;
    te::ExpectedPnLResult from_integrated;
    te::FillExpectedPnL(given, from_integrated);
    CHECK(Near(from_integrated.expected_net_pnl, direct.expected_net_pnl, 1e-9));
    given.forecast_integrated_variance = integrated * Years();
    te::ExpectedPnLResult doubled;
    te::FillExpectedPnL(given, doubled);
    CHECK(std::abs(doubled.expected_gamma_pnl - direct.expected_gamma_pnl) > 1.0);
}

void TestEffective() {
    te::ExpectedPnLInput sticky = Base();
    sticky.greeks_model = te::DeltaHedgeModel::StickyMoneyness;
    sticky.position_gamma = 30;
    sticky.gamma_in_futures = 0.6;
    te::ExpectedPnLResult standard;
    te::ExpectedPnLResult effective;
    te::FillExpectedPnL(Base(), standard);
    te::FillExpectedPnL(sticky, effective);
    CHECK(Near(effective.expected_gamma_pnl, 719.178082, 1e-3));
    CHECK(Near(effective.expected_theta_pnl, standard.expected_theta_pnl, 1e-9));
    CHECK(Near(effective.expected_hedge_count, 69.041096, 1e-3));
    CHECK(Near(effective.expected_dynamic_hedge_cost, 86.301370, 1e-3));
    CHECK(Near(effective.expected_total_trading_cost, 356.301370, 1e-3));
    CHECK(Near(effective.expected_net_pnl, 247.808219, 1e-3));
    CHECK(Near(effective.expected_gamma_pnl / standard.expected_gamma_pnl, 1.5, 1e-12));
    CHECK(Near(effective.expected_hedge_count / standard.expected_hedge_count, 2.25, 1e-9));

    te::DynamicHedgeView view;
    view.forward = 100;
    view.hedge_unit_cost = 0.05;
    view.quotes_fresh = true;
    view.model_ok = true;
    const te::DeltaThresholdBand band = *te::MakeDeltaThresholdBand(0.01, 10);
    const te::HedgeMultiplier multiplier = *te::MakeHedgeMultiplier(5);
    view.model = te::DeltaHedgeModel::Standard;
    view.gamma = 0.4;
    te::DynamicHedge classic_hedge;
    te::FillDynamicHedge(view, band, multiplier, classic_hedge);
    view.model = te::DeltaHedgeModel::StickyMoneyness;
    view.gamma = 0.6;
    te::DynamicHedge sticky_hedge;
    te::FillDynamicHedge(view, band, multiplier, sticky_hedge);
    CHECK(Near(classic_hedge.dynamic_delta_threshold, 0.2, 1e-12));
    CHECK(Near(sticky_hedge.dynamic_delta_threshold, 0.3, 1e-12));

    te::ExpectedPnLInput capped = Base();
    capped.delta_threshold = 0.2;
    te::ExpectedPnLInput rich = capped;
    rich.greeks_model = te::DeltaHedgeModel::StickyMoneyness;
    rich.position_gamma = 200;
    rich.gamma_in_futures = 4;
    te::ExpectedPnLResult plain;
    te::ExpectedPnLResult crowded;
    te::FillExpectedPnL(capped, plain);
    te::FillExpectedPnL(rich, crowded);
    CHECK(crowded.is_valid);
    CHECK(crowded.expected_net_pnl < plain.expected_net_pnl);
}

void TestScenarios() {
    const double scales[] = {0.4, 0.6, 0.8, 1.0, 1.2, 1.4};
    const double nets[] = {-314.493151, -226.273973, -102.767123, 56.027397, 250.109589, 479.479452};
    const double gammas[] = {76.712329, 172.602740, 306.849315, 479.452055, 690.410959, 939.726027};
    te::ExpectedPnLResult rows[6];
    CHECK(te::FillPnLScenarios(Base(), scales, rows));
    const double theta = rows[3].expected_theta_pnl;
    const double fixed = rows[3].option_round_trip_cost + rows[3].initial_hedge_cost + rows[3].estimated_final_hedge_cost;
    for (int i = 0; i < 6; ++i) {
        CHECK(rows[i].is_valid);
        CHECK(Near(rows[i].expected_gamma_pnl, gammas[i], 1e-3));
        CHECK(Near(rows[i].expected_net_pnl, nets[i], 1e-3));
        CHECK(Near(rows[i].expected_theta_pnl, theta, 1e-9));
        CHECK(Near(rows[i].option_round_trip_cost + rows[i].initial_hedge_cost + rows[i].estimated_final_hedge_cost, fixed,
                   1e-9));
        CHECK(Near(rows[i].expected_gamma_pnl / rows[3].expected_gamma_pnl, scales[i] * scales[i], 1e-9));
        CHECK(Near(rows[i].expected_dynamic_hedge_cost / rows[3].expected_dynamic_hedge_cost, scales[i] * scales[i], 1e-9));
    }
    CHECK(te::DefaultPnLScenarioMultipliers().size() == 7);
}

void TestBreakEven() {
    te::ExpectedPnLResult row;
    te::FillExpectedPnL(Base(), row);
    CHECK(row.gamma_retention_factor && Near(*row.gamma_retention_factor, 0.92, 1e-12));
    CHECK(row.has_finite_break_even_rv);
    CHECK(row.break_even_rv && Near(*row.break_even_rv, 0.4672, 5e-4));
    const double gamma_net = 20.0 * 0.92;
    const double fixed = 270.0;
    const double inside = 2.0 * (6000.0 + fixed / Years()) / (gamma_net * 100.0 * 100.0);
    CHECK(Near(*row.break_even_rv, std::sqrt(inside), 1e-9));

    te::ExpectedPnLInput at = Base();
    at.forecast_rv = *row.break_even_rv;
    te::ExpectedPnLResult zero;
    te::FillExpectedPnL(at, zero);
    CHECK(Near(zero.expected_net_pnl, 0.0, 1e-6));
    const double edge_net = 0.5 * gamma_net * 100.0 * 100.0 * Years() * (0.50 * 0.50 - inside);
    CHECK(Near(edge_net, row.expected_net_pnl, 1e-6));

    at.forecast_rv = *row.break_even_rv * 0.9;
    te::ExpectedPnLResult under;
    te::FillExpectedPnL(at, under);
    at.forecast_rv = *row.break_even_rv * 1.1;
    te::ExpectedPnLResult over;
    te::FillExpectedPnL(at, over);
    CHECK(under.expected_net_pnl < 0.0);
    CHECK(over.expected_net_pnl > 0.0);
}

void TestZeroCosts() {
    te::ExpectedPnLInput in = Base();
    in.option_round_trip = 0;
    in.hedge_cost_per_contract = 0;
    in.hedge_unit_cost = 0;
    in.initial_hedge_cost = 0;
    in.estimated_final_hedge_cost = 0;
    te::ExpectedPnLResult row;
    te::FillExpectedPnL(in, row);
    CHECK(row.is_valid);
    CHECK(Near(row.expected_gamma_pnl, 479.452054795, 1e-6));
    CHECK(Near(row.expected_theta_pnl, -115.068493151, 1e-6));
    CHECK(row.expected_total_trading_cost == 0.0);
    CHECK(Near(row.expected_net_pnl, 364.383561644, 1e-6));
    CHECK(row.gamma_retention_factor && *row.gamma_retention_factor == 1.0);
    CHECK(row.expected_hedge_count > 0.0);
}

void TestZeroForecast() {
    te::ExpectedPnLInput in = Base();
    in.forecast_rv = 0;
    te::ExpectedPnLResult row;
    te::FillExpectedPnL(in, row);
    CHECK(row.is_valid);
    CHECK(row.is_forecast_valid);
    CHECK(row.expected_gamma_pnl == 0.0);
    CHECK(row.expected_hedge_count == 0.0);
    CHECK(row.expected_hedge_turnover == 0.0);
    CHECK(row.expected_dynamic_hedge_cost == 0.0);
    CHECK(Near(row.expected_theta_pnl, -115.068493151, 1e-6));
    CHECK(Near(row.expected_total_trading_cost, 270, 1e-9));
    CHECK(Near(row.expected_net_pnl, -385.068493151, 1e-6));
    CHECK(!row.trading_cost_ratio);
    CHECK(!row.theta_cost_ratio);
    CHECK(!row.net_gamma_income_ratio);

    in.forecast_valid = false;
    te::ExpectedPnLResult missing;
    te::FillExpectedPnL(in, missing);
    CHECK(!missing.is_valid);
    CHECK(missing.status == te::PnLStatus::InvalidForecast);
    CHECK(!missing.is_forecast_valid);
}

void TestInefficient() {
    te::ExpectedPnLInput in = Base();
    in.delta_threshold = 0.02;
    te::ExpectedPnLResult row;
    te::FillExpectedPnL(in, row);
    CHECK(row.is_valid);
    CHECK(Near(2.0 * 0.05 * 0.4, 0.04, 1e-15));
    CHECK(row.gamma_retention_factor && Near(*row.gamma_retention_factor, -1.0, 1e-12));
    CHECK(Near(row.expected_dynamic_hedge_cost, 958.904109589, 1e-5));
    CHECK(Near(row.expected_net_pnl, -864.520547945, 1e-5));
    CHECK(!row.has_finite_break_even_rv);
    CHECK(!row.has_positive_expected_pnl);
    CHECK(row.net_gamma_income_ratio && *row.net_gamma_income_ratio < 0.0);
}

void TestProperties() {
    const te::ExpectedPnLResult base_row = [] {
        te::ExpectedPnLResult row;
        te::FillExpectedPnL(Base(), row);
        return row;
    }();
    te::ExpectedPnLInput longer = Base();
    longer.holding_seconds = 14.0 * 86400.0;
    longer.forecast_horizon_seconds = longer.holding_seconds;
    te::ExpectedPnLResult two_weeks;
    te::FillExpectedPnL(longer, two_weeks);
    CHECK(Near(two_weeks.expected_theta_pnl, 2.0 * base_row.expected_theta_pnl, 1e-9));
    CHECK(Near(two_weeks.expected_gamma_pnl, 2.0 * base_row.expected_gamma_pnl, 1e-9));

    te::ExpectedPnLInput scaled = Base();
    scaled.option_quantity = 20;
    scaled.position_gamma = 40;
    scaled.position_theta = -12000;
    scaled.gamma_in_futures = 0.8;
    scaled.option_round_trip = 440;
    scaled.initial_hedge_cost = 50;
    scaled.estimated_final_hedge_cost = 50;
    te::ExpectedPnLResult linear;
    te::FillExpectedPnL(scaled, linear);
    te::ExpectedPnLInput lumpy = scaled;
    lumpy.initial_hedge_cost = 25;
    lumpy.estimated_final_hedge_cost = 25;
    te::ExpectedPnLResult discrete;
    te::FillExpectedPnL(lumpy, discrete);
    CHECK(linear.expected_pnl_per_option && discrete.expected_pnl_per_option);
    CHECK(std::abs(*linear.expected_pnl_per_option - *discrete.expected_pnl_per_option) > 0.1);

    CHECK(base_row.pnl_variance_sensitivity && base_row.pnl_rv_sensitivity && base_row.pnl_impact_of_one_vol_point);
    te::ExpectedPnLInput bumped = Base();
    bumped.forecast_rv = 0.51;
    te::ExpectedPnLResult up;
    te::FillExpectedPnL(bumped, up);
    CHECK(Near(*base_row.pnl_impact_of_one_vol_point, up.expected_net_pnl - base_row.expected_net_pnl, 1e-6));
    const double gamma_net = 18.4;
    CHECK(Near(*base_row.pnl_variance_sensitivity, 0.5 * gamma_net * 10000.0 * Years(), 1e-6));
    CHECK(Near(*base_row.pnl_rv_sensitivity, gamma_net * 10000.0 * Years() * 0.50, 1e-6));

    const std::optional<te::OptionRoundTrip> ticket = te::MakeOptionRoundTrip(10, 100, 2.90, 3.10, 20);
    CHECK(ticket);
    CHECK(Near(ticket->entry + ticket->exit_estimate, 10 * 100 * 0.20, 1e-12));
    CHECK(Near(ticket->round_trip, 200 + 20, 1e-12));
    CHECK(!te::MakeOptionRoundTrip(10, 100, 2.90, 3.10, -20));

    te::PnLStress fixed;
    fixed.hedge_cost_scale = 2;
    fixed.mode = te::FuturesStressMode::FixedThreshold;
    te::ExpectedPnLResult fixed_row;
    te::FillStressedPnL(Base(), fixed, fixed_row);
    CHECK(Near(fixed_row.expected_dynamic_hedge_cost, 2.0 * base_row.expected_dynamic_hedge_cost, 1e-8));
    CHECK(Near(fixed_row.delta_threshold, 0.5, 1e-12));

    te::PnLStress repriced = fixed;
    repriced.mode = te::FuturesStressMode::RecomputeThreshold;
    repriced.min_delta_threshold = 0.01;
    repriced.max_delta_threshold = 10;
    te::ExpectedPnLResult repriced_row;
    te::FillStressedPnL(Base(), repriced, repriced_row);
    CHECK(repriced_row.is_valid);
    CHECK(std::abs(repriced_row.delta_threshold - fixed_row.delta_threshold) > 1e-6);
    CHECK(std::abs(repriced_row.expected_dynamic_hedge_cost - fixed_row.expected_dynamic_hedge_cost) > 1e-4);

    te::ExpectedPnLInput bad = Base();
    bad.forward = std::numeric_limits<double>::quiet_NaN();
    te::ExpectedPnLResult nan_row;
    te::FillExpectedPnL(bad, nan_row);
    CHECK(!nan_row.is_valid);
    CHECK(nan_row.status == te::PnLStatus::InvalidInput);
    bad = Base();
    bad.quotes_fresh = false;
    te::FillExpectedPnL(bad, nan_row);
    CHECK(nan_row.status == te::PnLStatus::StaleMarketData);
    bad = Base();
    bad.forecast_horizon_seconds = kWeek * 2;
    te::FillExpectedPnL(bad, nan_row);
    CHECK(nan_row.status == te::PnLStatus::InvalidForecast);
    bad = Base();
    bad.expiry_years = 1.0 / 365.0;
    te::FillExpectedPnL(bad, nan_row);
    CHECK(nan_row.status == te::PnLStatus::InvalidInput);
}

}  // namespace

int main() {
    TestBasic();
    TestEffective();
    TestScenarios();
    TestBreakEven();
    TestZeroCosts();
    TestZeroForecast();
    TestInefficient();
    TestProperties();
    if (g_failures != 0) {
        std::cerr << g_failures << " check(s) failed\n";
        return 1;
    }
    std::cout << "ok\n";
    return 0;
}
