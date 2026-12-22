#include "config/config.hpp"

#include <algorithm>
#include <cstdlib>
#include <exception>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <sstream>
#include <stdexcept>
#include <string>
#include <toml++/toml.hpp>
#include <unistd.h>

namespace {

int g_failures = 0;

void Check(bool cond, const char* expr, int line) {
    if (!cond) {
        std::cerr << "FAIL " << line << ": " << expr << "\n";
        ++g_failures;
    }
}

#define CHECK(cond) Check(static_cast<bool>(cond), #cond, __LINE__)

const std::filesystem::path& ConfigDirectory() {
    struct Directory {
        std::filesystem::path path;
        Directory() {
            auto pattern = (std::filesystem::temp_directory_path() / "te-config-XXXXXX").string();
            if (!::mkdtemp(pattern.data())) throw std::runtime_error("cannot create temporary config directory");
            path = pattern;
        }
        ~Directory() {
            std::error_code ec;
            std::filesystem::remove_all(path, ec);
        }
    };
    static const Directory dir;
    return dir.path;
}

[[nodiscard]] std::string WriteTemp(const std::string& body) {
    const auto path = (ConfigDirectory() / "config.toml").string();
    std::ofstream out(path);
    out.exceptions(std::ios::badbit | std::ios::failbit);
    out << body;
    out.close();
    return path;
}

void ExpectThrow(const std::string& body, const char* what) {
    const std::string path = WriteTemp(body);
    bool threw = false;
    try {
        (void)te::LoadConfig(path);
    } catch (const std::exception& ex) {
        threw = true;
        CHECK(std::string(ex.what()).find(what) != std::string::npos);
    }
    CHECK(threw);
    ::unlink(path.c_str());
}

void TestKalmanObservationVarianceFloor() {
    const std::string header = "uds_path='/tmp/x'\npopulation_id='test'\n[strategy]\n";
    ExpectThrow(header + "kalman_r_floor=0", "kalman_r_floor");
    ExpectThrow(header + "kalman_r_floor=-0.01", "kalman_r_floor");
    ExpectThrow(header + "kalman_r_floor=inf", "kalman_r_floor");
    ExpectThrow(header + "kalman_r_floor='small'", "kalman_r_floor");
}

void TestConfigRoundTrip() {
    const auto input = WriteTemp(R"toml(
uds_path = '/tmp/socket "quoted".sock'
population_id = "replay"
dataset = 'legacy\path'
fut_dataset = '/tmp/futures with spaces'
opt_dataset = '/tmp/options\path'
class_code = "XEUR"
sec_code = "EUCO"
tick_size = "0.0001"
md_lag_ns = 123456789
delta_ns = 987654321
step_ns = 10000000000
impact_lambda = "1e-9"
[strategy]
mode = "frozen"
entry_mode = "expected_pnl"
holding_seconds = 123456.78901234567
exit_mode = "hold_vs_close"
staged_entry = true
exit_pnl_buffer = 1.25
kalman_r_floor = 0.000004
hedge_spread_mode = "p90"
hedge_spread_window_days = 3
hedge_max_residual_pct = 1.25
[strategy.dump]
dir = '/tmp/dump "quoted"'
diagnostics = "brief"
futures_fee_per_contract = 0.75
option_multipliers = { 'opt."1"' = 10.25 }
option_fx_overrides = { 'opt."1"' = 1.25 }
option_exit_commissions = { 'opt."1"' = 0.125 }
[hedge_cost]
enabled = false
method = "monte_carlo"
[hedge_cost.monte_carlo]
paths = 321
time_step_seconds = 17
seed = 1234567890123
[smile]
approximation = "svi"
greeks_mode = "svi"
svi_grid_points = 51
[smile.dynamics]
model_path = '/tmp/model "quoted".json'
)toml");
    const auto source = te::LoadConfig(input);
    std::ostringstream text;
    te::WriteConfig(text, source);
    const auto result = te::LoadConfig(WriteTemp(text.str()));
    CHECK(result.has_strategy && !result.full_diagnostics);
    CHECK(source.kalman_r_floor == 0.000004 && result.kalman_r_floor == source.kalman_r_floor);
    CHECK(result.exit_mode == te::ExitMode::HoldVsClose && result.exit_pnl_buffer == 1.25);
    CHECK(result.entry_allocation == te::EntryAllocation::Staged);
    CHECK(result.uds_path == source.uds_path && result.dataset == source.dataset);
    CHECK(result.fut_dataset == source.fut_dataset && result.opt_dataset == source.opt_dataset);
    CHECK(result.class_code == "XEUR" && result.sec_code == "EUCO" && result.tick_size == "0.0001");
    CHECK(result.step_ns == 10000000000 && result.md_lag_ns == 123456789 && result.delta_ns == 987654321);
    CHECK(result.impact_lambda == "1e-9" && result.holding_seconds == source.holding_seconds);
    CHECK(result.dump_dir == source.dump_dir && result.option_multipliers == source.option_multipliers);
    CHECK(result.option_fx_overrides == source.option_fx_overrides &&
          result.option_exit_commissions == source.option_exit_commissions);
    CHECK(result.smile.svi_grid_points == 51 && result.smile.dynamics.model_path == source.smile.dynamics.model_path);
    CHECK(result.futures_fee_per_contract == 0.75);
    CHECK(!result.hedge_cost.enabled && result.hedge_cost.method == te::HedgeCostMethod::MonteCarlo);
    CHECK(result.hedge_cost.paths == 321 && result.hedge_cost.time_step_seconds == 17 &&
          result.hedge_cost.seed == 1234567890123);
    std::ostringstream second;
    te::WriteConfig(second, result);
    CHECK(text.str() == second.str());
    ::unlink(input.c_str());
}

void TestReadsBothKeys() {
    const std::string path = WriteTemp(
        "uds_path = \"/tmp/cmf-population.sock\"\n"
        "population_id = \"te-1\"\n");
    const te::Config cfg = te::LoadConfig(path);
    CHECK(cfg.uds_path == "/tmp/cmf-population.sock");
    CHECK(cfg.population_id == "te-1");
    CHECK(cfg.allow_reduce_on_invalid_smile);
    CHECK(cfg.smile.approximation == "spline" && cfg.smile.svi_grid_points == 500);
    CHECK(cfg.smile.greeks_mode == "market");
    CHECK(cfg.hedge_spread_mode == "fixed");
    CHECK(cfg.hedge_spread_window_days == 7);
    CHECK(!cfg.hedge_max_residual_pct);
    ::unlink(path.c_str());
}

void TestSmileReductionPolicy() {
    const std::string header = "uds_path = '/tmp/x.sock'\npopulation_id = 'test'\n[strategy]\n";
    for (const bool enabled : {false, true}) {
        const auto path = WriteTemp(header + "allow_reduce_on_invalid_smile = " + (enabled ? "true" : "false"));
        CHECK(te::LoadConfig(path).allow_reduce_on_invalid_smile == enabled);
        ::unlink(path.c_str());
    }
    ExpectThrow(header + "allow_reduce_on_invalid_smile = 'false'", "must be a boolean");
}

void TestHedgeSpreadMode() {
    const std::string base = "uds_path = \"/tmp/x.sock\"\npopulation_id = \"te-1\"\n[strategy]\n";
    for (const char* mode : {"current", "median", "p90"}) {
        const std::string path = WriteTemp(base + "hedge_spread_mode = \"" + mode + "\"\n"
                                               "hedge_spread_window_days = 3\n"
                                               "hedge_max_residual_pct = 1.5\n");
        const te::Config cfg = te::LoadConfig(path);
        CHECK(cfg.hedge_spread_mode == mode);
        CHECK(cfg.hedge_spread_window_days == 3);
        CHECK(cfg.hedge_max_residual_pct == 1.5);
        ::unlink(path.c_str());
    }
    ExpectThrow(base + "hedge_spread_mode = \"typo\"\n", "hedge_spread_mode");
    ExpectThrow(base + "hedge_spread_window_days = 0\n", "hedge_spread_window_days");
    ExpectThrow(base + "hedge_spread_window_days = 1.5\n", "hedge_spread_window_days");
    ExpectThrow(base + "hedge_max_residual_pct = -1\n", "hedge_max_residual_pct");
    ExpectThrow(base + "hedge_max_residual_pct = 101\n", "hedge_max_residual_pct");
    ExpectThrow(base + "hedge_max_residual_pct = nan\n", "hedge_max_residual_pct");
}

void TestMarketTime() {
    using namespace std::chrono;
    const auto path = WriteTemp("uds_path='/tmp/x'\npopulation_id='test'\nclass_code='XEUR'\n"
                                "sec_code='FCEU'\n[market_time]\nclosed_dates=[20260615]\n");
    const auto config = te::LoadConfig(path);
    ::unlink(path.c_str());
    te::MarketTime clock;
    clock.Configure(config.market_time);
    const auto timestamp = [](int date, int hour) {
        const auto day = sys_days{year{2026} / June / date};
        return static_cast<std::uint64_t>(duration_cast<nanoseconds>((day + hours{hour}).time_since_epoch()).count());
    };
    CHECK(clock.Expiry(20260612) == timestamp(12, 14));
    CHECK(clock.LastTrade(20260612) == timestamp(12, 13));
    CHECK(clock.Expiry(20260615, false) == clock.LastTrade(20260615, false));
    const auto cutoff = clock.LastTrade(20260612);
    CHECK(clock.CanTrade(20260612, true, cutoff - 2, 1));
    CHECK(!clock.CanTrade(20260612, true, cutoff - 1, 1));
    CHECK(!clock.CanTrade(20260612, true, cutoff));
    CHECK(!clock.CanTrade(20260612, true, timestamp(12, 14) + 1));
    constexpr std::uint64_t ms = 1'000'000;
    const auto exact = te::IocTiming::ForFeed(100 * ms, 30 * ms, te::IocTiming::Arrival::Exact);
    CHECK(exact.CloseDeadline(cutoff) == cutoff - 130 * ms);
    CHECK(exact.CloseDeadline(cutoff, 2) == cutoff - 160 * ms);
    CHECK(clock.CanTrade(20260612, true, cutoff - 50 * ms, exact.match_delay_ns));
    CHECK(!clock.CanTrade(20260612, true, cutoff - 30 * ms, exact.match_delay_ns));
    const auto legacy = te::IocTiming::ForFeed(100 * ms, 30 * ms);
    CHECK(legacy.CloseDeadline(cutoff, 2) == cutoff - 300 * ms);
    CHECK(!clock.CanTrade(20260612, true, cutoff - 50 * ms, legacy.match_delay_ns));
    const auto slow = te::IocTiming::ForFeed(100 * ms, 250 * ms, te::IocTiming::Arrival::Exact);
    CHECK(slow.match_delay_ns == 250 * ms && slow.decision_interval_ns == 100 * ms);
    CHECK(clock.Tenor(20260612, timestamp(12, 14) + 1) < 0);
    CHECK(std::abs(clock.Tenor(20260612, timestamp(12, 13)) * te::kSecondsPerYear - 3600) < 1e-9);
    CHECK(!clock.SameSession(timestamp(12, 20), timestamp(15, 0)));
    CHECK(clock.TradingSeconds(timestamp(12, 20), 53 * 3600.) == 3600);
    CHECK(clock.AnnualTradingSeconds() == 252 * 22 * 3600);
    std::ostringstream serialized;
    te::WriteConfig(serialized, config);
    const auto saved = WriteTemp(serialized.str());
    const auto market_time = te::LoadConfig(saved).market_time;
    CHECK(market_time.closed_dates == std::vector<int>{20260615});
    CHECK(market_time.option_last_trade_minute == 900 && market_time.future_last_trade_minute == 900);
    CHECK(!market_time.option_open_minute && !market_time.option_close_minute);
    ::unlink(saved.c_str());

    const std::string base = "uds_path='/tmp/x'\npopulation_id='test'\n[market_time]\n"
                             "open_minute=540\nclose_minute=1020\nweekdays_only=true\n"
                             "sessions_per_year=252\nclosed_dates=[20260615]\n";
    ExpectThrow(base + "option_open_minute=1441", "option_open_minute");
    ExpectThrow(base + "option_close_minute=539", "option session");
    ExpectThrow(base + "option_open_minute=900\noption_close_minute=900", "option session");
    const auto with_options = WriteTemp(base + "option_open_minute=600\noption_close_minute=900");
    auto split = te::LoadConfig(with_options);
    ::unlink(with_options.c_str());
    std::ostringstream saved_split;
    te::WriteConfig(saved_split, split);
    const auto split_saved = WriteTemp(saved_split.str());
    split = te::LoadConfig(split_saved);
    ::unlink(split_saved.c_str());
    CHECK(split.market_time.option_open_minute == 600 && split.market_time.option_close_minute == 900);
    clock.Configure(split.market_time);

    constexpr auto second = te::kNanosecondsPerSecond;
    constexpr auto delay = 2 * second;
    const auto option_open = timestamp(12, 10);
    const auto option_close = timestamp(12, 15);
    const auto future_close = timestamp(12, 17);
    CHECK(!clock.CanTrade(0, true, option_open - 1, delay));
    CHECK(clock.CanTrade(0, true, option_open, delay));
    CHECK(clock.CanTrade(0, true, option_close - delay - 1, delay));
    CHECK(!clock.CanTrade(0, true, option_close - delay, delay));
    CHECK(!clock.CanTrade(0, true, option_close));
    CHECK(clock.CanTrade(0, false, option_close, delay));
    CHECK(clock.BeforeLastTrade(20260619, true, option_close, delay));
    CHECK(!clock.CanTrade(0, true, timestamp(13, 11)));
    CHECK(!clock.CanTrade(0, false, timestamp(15, 11)));

    const te::IocTiming timing{delay, second};
    const auto windows = clock.LiquidationSessions(option_close - 60 * second, 5 * 86400., 2, timing);
    CHECK(windows.size() == 2);
    if (windows.size() == 2) {
        CHECK(windows[0].open == 0 && windows[0].close == 57);
        CHECK(windows[1].open == double(timestamp(16, 10) - (option_close - 60 * second)) / second);
    }
    CHECK(clock.AnnualTradingSeconds() == 252 * 8 * 3600);
    CHECK(clock.TradingSeconds(option_close, 3600) == 3600);

    split.market_time.option_close_minute = 1080;
    clock.Configure(split.market_time);
    CHECK(clock.CanLiquidate(0, 0, future_close - 2 * delay - 1, delay));
    CHECK(!clock.CanLiquidate(0, 0, future_close - 2 * delay, delay));
    const auto future_limited = clock.LiquidationSessions(future_close - 60 * second, 120, 1, timing);
    CHECK(future_limited.size() == 1 && future_limited.front().close == 55);
    const auto strict = clock.LiquidationSessions(future_close - 60 * second, 120, 1, {delay, 0});
    CHECK(strict.size() == 1 && std::abs(strict.front().close - (56 - 1e-9)) < 1e-12);

    const auto midnight = timestamp(13, 0);
    const te::MarketTime continuous;
    CHECK(continuous.CanLiquidate(0, 0, midnight - second, delay));
    CHECK(continuous.TradingSeconds(midnight - second, 10) == 10);
}

void TestEntryConfig() {
    const std::string base = "uds_path='/tmp/x'\npopulation_id='test'\n[strategy]\n";
    const auto load = [&](const std::string& extra) {
        const auto path = WriteTemp(base + extra);
        auto cfg = te::LoadConfig(path);
        ::unlink(path.c_str());
        return cfg;
    };
    CHECK(load("").entry_mode == te::EntryMode::IvGap);
    const auto mc = load("[strategy.dump]\nfutures_fee_per_contract=1.5\n[hedge_cost]\nenabled=false\n"
                         "method='monte_carlo'\n[hedge_cost.monte_carlo]\npaths=64\ntime_step_seconds=2\nseed=0");
    CHECK(!mc.hedge_cost.enabled && mc.hedge_cost.method == te::HedgeCostMethod::MonteCarlo &&
          mc.hedge_cost.paths == 64 && mc.hedge_cost.time_step_seconds == 2 && mc.hedge_cost.seed == 0);
    CHECK(mc.futures_fee_per_contract == 1.5 && load("").hedge_cost.enabled);
    for (const std::string method : {"analytical", "fast_monte_carlo", "monte_carlo"}) {
        const auto cfg = load("[hedge_cost]\nmethod='" + method + "'");
        CHECK(te::HedgeCostMethodName(cfg.hedge_cost.method) == method);
        std::ostringstream serialized;
        te::WriteConfig(serialized, cfg);
        const auto path = WriteTemp(serialized.str());
        CHECK(te::LoadConfig(path).hedge_cost.method == cfg.hedge_cost.method);
        ::unlink(path.c_str());
    }
    ExpectThrow(base + "[hedge_cost]\nmethod='mc'", "method");
    ExpectThrow(base + "[hedge_cost.monte_carlo]\npaths=0", "paths");
    ExpectThrow(base + "[hedge_cost.monte_carlo]\ntime_step_seconds=-1", "time_step_seconds");
    ExpectThrow(base + "[hedge_cost.monte_carlo]\nseed=-1", "seed");
    ExpectThrow(base + "[strategy.dump]\nfutures_fee_per_contract=-1", "futures_fee_per_contract");
    const auto cfg = load("entry_mode='expected_pnl'\nholding_seconds=3600\n[strategy.dump.option_exit_commissions]\nA=0.5");
    CHECK(cfg.entry_mode == te::EntryMode::ExpectedPnl && cfg.holding_seconds == 3600);
    CHECK(cfg.OptionExitCommission("A") == .5 && cfg.OptionExitCommission("B") == 0);
    CHECK(cfg.exit_mode == te::ExitMode::IvGap && cfg.exit_pnl_buffer == 0);
    CHECK(cfg.entry_allocation == te::EntryAllocation::Single);
    const std::string hold = "entry_mode='expected_pnl'\nholding_seconds=3600\nexit_mode='hold_vs_close'\n";
    const auto exit = load(hold + "exit_pnl_buffer=1.25");
    CHECK(exit.exit_mode == te::ExitMode::HoldVsClose && exit.exit_pnl_buffer == 1.25);
    ExpectThrow(base + "exit_mode='hold_vs_close'", "requires entry_mode expected_pnl");
    ExpectThrow(base + "staged_entry=true", "staged_entry");
    ExpectThrow(base + hold + "staged_entry='true'", "staged_entry");
    ExpectThrow(base + "exit_mode='typo'", "exit_mode");
    for (const auto* invalid : {"-1", "nan", "inf", "'money'"}) {
        ExpectThrow(base + hold + "exit_pnl_buffer=" + invalid, "exit_pnl_buffer");
    }
    ExpectThrow(base + "entry_mode='typo'", "entry_mode");
    for (const auto suffix : {"", "\nholding_seconds=0", "\nholding_seconds=-1", "\nholding_seconds=nan",
                              "\nholding_seconds='day'"}) {
        ExpectThrow(base + "entry_mode='expected_pnl'" + suffix, "holding_seconds");
    }
}

void TestPortfolioConfig() {
    const std::string base = "uds_path='/tmp/x'\npopulation_id='test'\n[strategy]\n";
    const std::string pnl = base + "entry_mode='expected_pnl'\nholding_seconds=3600\n";
    const auto load = [](const std::string& body) {
        const auto path = WriteTemp(body);
        auto cfg = te::LoadConfig(path);
        ::unlink(path.c_str());
        return cfg;
    };
    const auto legacy = load(pnl + "staged_entry=true\n");
    CHECK(legacy.entry_allocation == te::EntryAllocation::Staged);
    const auto staged = load(pnl + "entry_allocation='staged'\n");
    CHECK(staged.entry_allocation == legacy.entry_allocation);
    const std::string portfolio = pnl + "entry_allocation='portfolio'\n";
    CHECK(load(portfolio).portfolio_management == te::PortfolioManagement::Episode);
    const std::string rolling_portfolio = portfolio + "exit_mode='hold_vs_close'\nportfolio_rolling_exit=true\n";
    const auto rolling = load(rolling_portfolio);
    CHECK(rolling.portfolio_rolling_exit);
    ExpectThrow(portfolio + "portfolio_rolling_exit=true\n", "portfolio_rolling_exit");
    ExpectThrow(rolling_portfolio + "portfolio_management='rebalance'\n", "portfolio_rolling_exit");
    ExpectThrow(pnl + "exit_mode='hold_vs_close'\nportfolio_rolling_exit=true\n", "portfolio_rolling_exit");
    const auto adaptive_portfolio = portfolio + "exit_mode='hold_vs_close'\nportfolio_adaptive_exit=true\n";
    const auto adaptive = load(adaptive_portfolio);
    const auto margin = load(adaptive_portfolio + "adaptive_exit_min_gain=50\nadaptive_exit_error_multiplier=0.5\n"
                                                  "adaptive_exit_hedge_step_seconds=1800\n"
                                                  "portfolio_adaptive_entry=true\nadaptive_iv_forecast=true\n"
                                                  "adaptive_delta_risk_sigma=1.25\n");
    CHECK(margin.adaptive_exit_min_gain == 50 && margin.adaptive_exit_error_multiplier == .5);
    CHECK(margin.adaptive_exit_hedge_step_seconds == 1800);
    CHECK(margin.portfolio_adaptive_entry && !adaptive.portfolio_adaptive_entry);
    CHECK(margin.adaptive_iv_forecast && margin.adaptive_delta_risk_sigma == 1.25);
    CHECK(!adaptive.adaptive_iv_forecast && adaptive.adaptive_delta_risk_sigma == 0);
    ExpectThrow(adaptive_portfolio + "adaptive_iv_forecast=true\n", "adaptive_iv_forecast");
    ExpectThrow(adaptive_portfolio + "adaptive_delta_risk_sigma=1\n", "adaptive_delta_risk_sigma");
    for (const std::string invalid : {"-1", "inf", "nan", "'1'"}) {
        ExpectThrow(adaptive_portfolio + "adaptive_exit_min_gain=50\nadaptive_delta_risk_sigma=" + invalid,
                    "adaptive_delta_risk_sigma");
    }
    ExpectThrow(adaptive_portfolio + "portfolio_adaptive_entry=true\n", "portfolio_adaptive_entry");
    ExpectThrow(adaptive_portfolio + "adaptive_exit_min_gain=50\nportfolio_adaptive_entry=1\n",
                "portfolio_adaptive_entry");
    ExpectThrow(rolling_portfolio + "adaptive_exit_hedge_step_seconds=1800\n", "adaptive_exit_hedge_step_seconds");
    ExpectThrow(adaptive_portfolio + "adaptive_exit_hedge_step_seconds=1800.5\n", "adaptive_exit_hedge_step_seconds");
    ExpectThrow(adaptive_portfolio + "adaptive_exit_hedge_step_seconds=0\n", "adaptive_exit_hedge_step_seconds");
    CHECK(load(adaptive_portfolio + "adaptive_exit_min_gain=50\n").adaptive_exit_error_multiplier == 1);
    ExpectThrow(rolling_portfolio + "adaptive_exit_min_gain=50\n", "adaptive_exit_min_gain");
    ExpectThrow(adaptive_portfolio + "adaptive_exit_min_gain=50\n[hedge_cost]\nenabled=false\n",
                "adaptive_exit_min_gain");
    ExpectThrow(adaptive_portfolio + "adaptive_exit_error_multiplier=1\n", "adaptive_exit_error_multiplier");
    for (const std::string invalid : {"0", "-1", "inf", "nan", "'50'"}) {
        ExpectThrow(adaptive_portfolio + "adaptive_exit_min_gain=" + invalid, "adaptive_exit_min_gain");
    }
    for (const std::string invalid : {"-1", "inf", "nan", "'1'"}) {
        ExpectThrow(adaptive_portfolio + "adaptive_exit_min_gain=50\nadaptive_exit_error_multiplier=" + invalid,
                    "adaptive_exit_error_multiplier");
    }
    CHECK(adaptive.portfolio_adaptive_exit && !adaptive.portfolio_rolling_exit);
    ExpectThrow(portfolio + "portfolio_adaptive_exit=true\n", "portfolio_adaptive_exit");
    ExpectThrow(rolling_portfolio + "portfolio_adaptive_exit=true\n", "portfolio_adaptive_exit");
    const auto rebalance = load(portfolio + "exit_mode='hold_vs_close'\nportfolio_management='rebalance'\n"
                                          "portfolio_allow_replacement=false\n"
                                          "qty=20\nposition_limit=20\nportfolio_min_entry_qty=20\n"
                                          "entry_max_residual_delta_pct=5\nentry_require_hedge_resolution=true\n"
                                          "portfolio_liquidate_from_ns=1775653200000000000\n");
    CHECK(rebalance.portfolio_management == te::PortfolioManagement::Rebalance);
    CHECK(!rebalance.portfolio_allow_replacement);
    CHECK(rebalance.portfolio_liquidate_from_ns == 1775653200000000000ULL);
    CHECK(rebalance.portfolio_min_entry_qty == 20);
    CHECK(rebalance.entry_max_residual_delta_pct == 5);
    CHECK(rebalance.entry_require_hedge_resolution);
    for (const auto* original : {&legacy, &staged, &rebalance, &rolling, &adaptive, &margin}) {
        std::ostringstream serialized;
        te::WriteConfig(serialized, *original);
        const auto roundtrip = load(serialized.str());
        CHECK(roundtrip.entry_allocation == original->entry_allocation);
        CHECK(roundtrip.portfolio_management == original->portfolio_management);
        CHECK(roundtrip.portfolio_rolling_exit == original->portfolio_rolling_exit);
        CHECK(roundtrip.portfolio_adaptive_exit == original->portfolio_adaptive_exit);
        CHECK(roundtrip.portfolio_adaptive_entry == original->portfolio_adaptive_entry);
        CHECK(roundtrip.adaptive_exit_min_gain == original->adaptive_exit_min_gain);
        CHECK(roundtrip.adaptive_exit_error_multiplier == original->adaptive_exit_error_multiplier);
        CHECK(roundtrip.adaptive_exit_hedge_step_seconds == original->adaptive_exit_hedge_step_seconds);
        CHECK(roundtrip.adaptive_iv_forecast == original->adaptive_iv_forecast);
        CHECK(roundtrip.adaptive_delta_risk_sigma == original->adaptive_delta_risk_sigma);
        CHECK(roundtrip.portfolio_allow_replacement == original->portfolio_allow_replacement);
        CHECK(roundtrip.portfolio_liquidate_from_ns == original->portfolio_liquidate_from_ns);
        CHECK(roundtrip.portfolio_min_entry_qty == original->portfolio_min_entry_qty);
        CHECK(roundtrip.entry_max_residual_delta_pct == original->entry_max_residual_delta_pct);
        CHECK(roundtrip.entry_require_hedge_resolution == original->entry_require_hedge_resolution);
    }
    ExpectThrow(pnl + "entry_allocation='unknown'\n", "entry_allocation");
    ExpectThrow(base + "entry_allocation='portfolio'\n", "expected_pnl");
    ExpectThrow(base + "entry_allocation='staged'\n", "expected_pnl");
    ExpectThrow(portfolio + "staged_entry=false\n", "staged_entry");
    ExpectThrow(portfolio + "portfolio_management='rebalance'\n", "hold_vs_close");
    ExpectThrow(portfolio + "portfolio_management='unknown'\n", "portfolio_management");
    ExpectThrow(pnl + "portfolio_management='episode'\n", "portfolio");
    ExpectThrow(pnl + "portfolio_liquidate_from_ns=123\n", "portfolio");
    ExpectThrow(portfolio + "portfolio_liquidate_from_ns=0\n", "portfolio_liquidate_from_ns");
    ExpectThrow(pnl + "portfolio_min_entry_qty=1\n", "portfolio_min_entry_qty");
    ExpectThrow(portfolio + "portfolio_min_entry_qty=20\n", "portfolio_min_entry_qty");
    ExpectThrow(portfolio + "portfolio_min_entry_qty=1.0\n", "portfolio_min_entry_qty");
    const auto short_only = load(base + "iv_gap_short_only=true\nliquidate_from_ns=1775653200000000000\n"
                                        "entry_max_residual_delta_pct=5\n");
    CHECK(short_only.iv_gap_short_only);
    CHECK(short_only.entry_max_residual_delta_pct == 5);
    CHECK(short_only.liquidate_from_ns == 1775653200000000000ULL);
    std::ostringstream short_serialized;
    te::WriteConfig(short_serialized, short_only);
    const auto short_roundtrip = load(short_serialized.str());
    CHECK(short_roundtrip.iv_gap_short_only);
    CHECK(short_roundtrip.entry_max_residual_delta_pct == 5);
    CHECK(short_roundtrip.liquidate_from_ns == short_only.liquidate_from_ns);
    ExpectThrow(pnl + "iv_gap_short_only=true\n", "iv_gap_short_only");
    ExpectThrow(portfolio + "liquidate_from_ns=123\n", "liquidate_from_ns");
    ExpectThrow(base + "liquidate_from_ns=0\n", "liquidate_from_ns");
    ExpectThrow(pnl + "entry_max_residual_delta_pct=105\n", "entry_max_residual_delta_pct");
    ExpectThrow(pnl + "entry_require_hedge_resolution=true\n", "entry_max_residual_delta_pct");
    ExpectThrow(pnl + "entry_max_residual_delta_pct=5\nentry_require_hedge_resolution=1\n", "entry_require_hedge_resolution");
}


void TestSviConfig() {
    const std::string hdr = "uds_path = '/tmp/x.sock'\npopulation_id = 'test'\n[strategy]\n";
    auto path = WriteTemp(hdr + "smile_model='svi'\nhedge_iv_source='svi'\nsvi_grid_points=800\nsvi_max_iv_error=0.02\n"
                                "svi_max_quote_age_ns=500\nsvi_epsilon=0.0\nsvi_variance_floor=1e-10");
    const auto cfg = te::LoadConfig(path);
    CHECK(cfg.smile.approximation == "svi" && cfg.smile.svi_grid_points == 800 &&
          cfg.smile.svi_max_iv_error == 0.02);
    CHECK(cfg.smile.greeks_mode == "svi");
    CHECK(cfg.smile.svi_max_quote_age_ns == 500 && cfg.smile.svi_epsilon == 0 &&
          cfg.smile.svi_variance_floor == 1e-10);
    ::unlink(path.c_str());
    ExpectThrow(hdr + "hedge_iv_source='svi'", "requires smile_model=svi");
    ExpectThrow(hdr + "hedge_iv_source='unknown'", "hedge_iv_source");
    ExpectThrow(hdr + "hedge_iv_source=false", "hedge_iv_source");
    ExpectThrow(hdr + "smile_model='unknown'", "smile_model");
    ExpectThrow(hdr + "svi_grid_points=1", "svi_grid_points");
    ExpectThrow(hdr + "svi_max_quote_age_ns=-1", "svi_max_quote_age_ns");
    ExpectThrow(hdr + "svi_max_iv_error=nan", "svi_max_iv_error");
    ExpectThrow(hdr + "svi_variance_floor=0", "svi_variance_floor");
    ExpectThrow(hdr + "svi_epsilon=-0.1", "svi_epsilon");
}

void TestSmileCombinations() {
    const std::string header = "uds_path='/tmp/socket'\npopulation_id='test'\n[smile]\n";
    for (std::string approximation : {"spline", "svi"}) {
        for (std::string greeks : {"market", "svi", "effective"}) {
            for (std::string mode : {"disabled", "train", "frozen", "adaptive"}) {
                const auto cfg = header + "approximation='" + approximation + "'\ngreeks_mode='" + greeks +
                                 "'\n[smile.dynamics]\nmode='" + mode + "'";
                const bool valid = approximation == "spline" ? greeks == "market" && mode == "disabled"
                                                             : greeks != "effective" || mode != "disabled";
                if (!valid) {
                    ExpectThrow(cfg, "require");
                    continue;
                }
                const auto path = WriteTemp(cfg);
                const auto settings = te::LoadConfig(path).smile;
                ::unlink(path.c_str());
                CHECK(settings.approximation == approximation && settings.greeks_mode == greeks &&
                      settings.dynamics.mode == mode);
            }
        }
    }
    ExpectThrow(header + "[smile.dynamics]\nforgetting_factor=1.1", "forgetting_factor");
    ExpectThrow(header + "[smile.dynamics]\nalpha_max=-1.0", "alpha");
}
void TestGammaMultipliers() {
    const std::string hdr = "uds_path='/tmp/x'\npopulation_id='test'\n[strategy.dump]\n";
    const auto path = WriteTemp(hdr + "option_multiplier=25\noption_multipliers={call=100.5}\n");
    const auto cfg = te::LoadConfig(path);
    ::unlink(path.c_str());
    CHECK(cfg.option_multiplier == 25 && cfg.option_multipliers.at("call") == 100.5);
    ExpectThrow(hdr + "option_entry_commission=-0.5", "option_entry_commission");
    ExpectThrow(hdr + "option_exit_commission=inf", "option_exit_commission");
    ExpectThrow(hdr + "option_fx_to_pnl=0", "option_fx_to_pnl");
    ExpectThrow(hdr + "future_multiplier=0", "future_multiplier");
    ExpectThrow(hdr + "option_multiplier=0", "multiplier");
    ExpectThrow(hdr + "option_multipliers={put=nan}", "multiplier");
    ExpectThrow(hdr + "option_multiplier='50'", "multiplier");
}
std::string EffectiveText(const te::Config& cfg) {
    std::ostringstream out;
    te::WriteConfig(out, cfg);
    return out.str();
}

std::string PopulationText(const te::PopulationConfig& cfg) {
    std::ostringstream out;
    te::WritePopulationConfig(out, cfg);
    return out.str();
}

te::PopulationConfig PopulationFrom(const std::string& body) {
    const auto path = WriteTemp(body);
    try {
        auto cfg = te::LoadPopulationConfig(path);
        ::unlink(path.c_str());
        return cfg;
    } catch (...) {
        ::unlink(path.c_str());
        throw;
    }
}

const std::string shared = "[population]\nuds_path='/tmp/s'\npopulation_id='compare'\nfut_dataset='f'\nopt_dataset='o'\n";

void TestPopulationExample() {
    auto legacy = PopulationFrom("uds_path='/tmp/s'\npopulation_id='compare'\n");
    CHECK(!legacy.multi && legacy.slots.size() == 1 && legacy.slots[0].slot_id == 1);
    CHECK(legacy.slots[0].smile.dynamics.model_path == "smile_dynamics.json");
    CHECK(legacy.workers == 0 && PopulationText(legacy).find("workers") == std::string::npos);

    const auto example = std::filesystem::path(__FILE__).parent_path().parent_path() / "options/engine-multi.example.toml";
    const auto population = te::LoadPopulationConfig(example.string());
    CHECK(population.multi && population.slots.size() == 4);
    const auto& slots = population.slots;
    CHECK(slots[0].slot_id == 1 && slots[0].strategy_name == "single" && slots[0].variant_name == "analytical");
    CHECK(slots[1].slot_id == 2 && slots[1].strategy_name == "single" && slots[1].variant_name == "mc");
    CHECK(slots[2].slot_id == 7 && slots[2].strategy_name == "portfolio" && slots[2].variant_name == "fast_mc");
    CHECK(slots[3].slot_id == 8 && slots[3].strategy_name == "portfolio" && slots[3].variant_name == "off");
    for (const auto& cfg : slots) {
        CHECK(cfg.strategy_mode == "train");
        CHECK(cfg.qty == (cfg.slot_id <= 2 ? 10 : 50));
        CHECK(cfg.holding_seconds == (cfg.slot_id <= 2 ? 3600 : 14400));
        CHECK(cfg.entry_allocation == (cfg.slot_id <= 2 ? te::EntryAllocation::Single : te::EntryAllocation::Portfolio));
        CHECK(cfg.smile.greeks_mode == (cfg.slot_id <= 2 ? "market" : "effective"));
        CHECK(cfg.smile.dynamics.mode == (cfg.slot_id <= 2 ? "disabled" : "train"));
        CHECK(cfg.hedge_cost.time_step_seconds == (cfg.slot_id <= 2 ? 60 : 300));
        CHECK(cfg.hedge_cost.enabled == (cfg.slot_id != 8));
        const auto single = PopulationFrom(EffectiveText(cfg));
        CHECK(!single.multi && single.slots.size() == 1 && EffectiveText(single.slots[0]) == EffectiveText(cfg));
    }
    CHECK(slots[0].hedge_cost.method == te::HedgeCostMethod::Analytical);
    CHECK(slots[1].hedge_cost.method == te::HedgeCostMethod::MonteCarlo &&
          slots[1].hedge_cost.paths == 1000 && slots[1].hedge_cost.seed == 42);
    CHECK(slots[2].hedge_cost.method == te::HedgeCostMethod::FastMonteCarlo &&
          slots[2].hedge_cost.paths == 256 && slots[2].hedge_cost.seed == 17);
    CHECK(slots[2].smile.dynamics.model_path == "dump/xeur-method-comparison/7/smile_dynamics.json");
    CHECK(slots[3].smile.dynamics.model_path == "dump/xeur-method-comparison/8/smile_dynamics.json");
    auto copy = population;
    std::reverse(copy.slots.begin(), copy.slots.end());
    const auto rerun = PopulationFrom(PopulationText(copy));
    CHECK(rerun.multi && rerun.slots.size() == slots.size());
    for (size_t i = 0; i < slots.size(); ++i) CHECK(EffectiveText(rerun.slots[i]) == EffectiveText(slots[i]));
}

void TestPopulationOptionHours() {
    const std::string variant = "[strategies.gamma.variants.a]\nslot_id=1\n";
    const auto population = PopulationFrom(shared + "[population.market_time]\n"
        "option_open_minute=480\noption_close_minute=1140\n"
        "[run]\nmode='train'\ndump_dir='d'\n" + variant);
    const auto& settings = population.slots.front().market_time;
    CHECK(settings.option_open_minute == 480 && settings.option_close_minute == 1140);
    const auto round_trip = PopulationFrom(PopulationText(population));
    const auto& saved = round_trip.slots.front().market_time;
    CHECK(saved.option_open_minute == 480 && saved.option_close_minute == 1140);
}

void TestAdaptiveExitPopulationVariant() {
    const auto population = PopulationFrom(shared +
        "[run]\nmode='train'\ndump_dir='d'\n[strategies.gamma]\nstrategy.entry_mode='expected_pnl'\n"
        "strategy.exit_mode='hold_vs_close'\nstrategy.holding_seconds=3600\n"
        "strategy.entry_allocation='portfolio'\n"
        "[strategies.gamma.variants.fixed]\nslot_id=1\n"
        "[strategies.gamma.variants.adaptive]\nslot_id=2\nstrategy.portfolio_adaptive_exit=true\n"
        "strategy.adaptive_exit_min_gain=50\nstrategy.adaptive_exit_error_multiplier=2\n"
        "strategy.portfolio_adaptive_entry=true\nstrategy.adaptive_iv_forecast=true\n"
        "strategy.adaptive_delta_risk_sigma=1\n");
    CHECK(population.slots.size() == 2);
    CHECK(!population.slots.at(0).portfolio_adaptive_exit);
    CHECK(population.slots.at(1).portfolio_adaptive_exit);
    CHECK(population.slots.at(1).adaptive_exit_min_gain == 50);
    CHECK(population.slots.at(1).adaptive_exit_error_multiplier == 2);
    CHECK(population.slots.at(1).portfolio_adaptive_entry && !population.slots.at(0).portfolio_adaptive_entry);
    CHECK(population.slots.at(1).adaptive_iv_forecast && population.slots.at(1).adaptive_delta_risk_sigma == 1);
}

void TestPopulationInheritance() {
    const auto header = shared + "[run]\nmode='adaptive'\ndump_dir='d'\n";
    const std::string group = "[strategies.abc]\nmd_lag_ns=9\ndelta_ns=123\nstrategy.qty=4\n"
        "strategy.dump.option_fx_overrides={'a.b'=2, c=3}\nsmile.approximation='svi'\nsmile.dynamics.enabled=true\n";
    const std::string first = "[strategies.abc.variants.v]\nslot_id=4294967295\nmd_lag_ns=0\n"
        "strategy.qty=0\nhedge_cost.enabled=false\nstrategy.dump.option_fx_overrides={'a.b'=4, d=5}\n";
    const std::string second = "[strategies.abc.variants.second]\nslot_id=5\nsmile.dynamics.enabled=false\n";
    const std::string other = "[strategies.other.variants.v]\nslot_id=6\n";
    const auto a = PopulationFrom(header + group + first + second + other);
    const auto b = PopulationFrom(header + other + group + second + first);
    CHECK(PopulationText(a) == PopulationText(b));
    CHECK(a.slots[0].qty == 4 && a.slots[0].md_lag_ns == 9 && a.slots[0].hedge_cost.enabled);
    CHECK(a.slots[0].OptionFx("a.b") == 2 && a.slots[0].smile.dynamics.mode == "disabled");
    CHECK(a.slots[1].qty == 1 && a.slots[1].option_fx_overrides.empty());
    CHECK(a.slots[2].qty == 0 && a.slots[2].md_lag_ns == 0 && a.slots[2].delta_ns == 123);
    CHECK(!a.slots[2].hedge_cost.enabled && a.slots[2].smile.dynamics.mode == "adaptive");
    CHECK(a.slots[2].OptionFx("a.b") == 4 && a.slots[2].OptionFx("c") == 3 && a.slots[2].OptionFx("d") == 5);
    const auto saved = PopulationText(a);
    CHECK(PopulationText(PopulationFrom(saved)) == saved);
    const auto extended = PopulationFrom(saved + "[strategies.abc.variants.third]\nslot_id=7\n");
    const auto& added = extended.slots.at(2);
    CHECK(added.slot_id == 7 && added.qty == 4 && added.md_lag_ns == 9 && added.delta_ns == 123);
    CHECK(added.OptionFx("a.b") == 2 && added.OptionFx("c") == 3 && added.smile.dynamics.mode == "adaptive");
    CHECK(added.smile.dynamics.model_path == "d/compare/7/smile_dynamics.json");

    auto edited = a;
    edited.slots[0].qty = 9;
    CHECK(PopulationFrom(PopulationText(edited)).slots[0].qty == 9);
}

void TestPopulationWorkers() {
    const auto header = shared + "[run]\nmode='train'\ndump_dir='d'\n";
    const std::string group = "[strategies.a]\nstrategy.qty=12\n[strategies.a.variants.b]\nslot_id=1\n";
    auto original = PopulationFrom(header + group);
    CHECK(original.workers == 0);
    for (const std::uint32_t count : {0u, 1u, 4u, UINT32_MAX}) {
        const auto loaded = PopulationFrom(header + "workers=" + std::to_string(count) + "\n" + group);
        CHECK(loaded.workers == count && PopulationFrom(PopulationText(loaded)).workers == count);
        original.workers = count;
        const auto extended = PopulationFrom(PopulationText(original) + "[strategies.a.variants.c]\nslot_id=2\n");
        CHECK(extended.workers == count && extended.slots.at(1).qty == 12);
        te::PopulationConfig constructed{original.slots, true};
        constructed.workers = count;
        CHECK(PopulationFrom(PopulationText(constructed)).workers == count);
    }
}

void ExpectPopulationError(const std::string& body, std::initializer_list<std::string_view> fields) {
    try {
        (void)PopulationFrom(body);
        std::cerr << "unexpectedly accepted:\n" << body << "\n";
        CHECK(false);
    } catch (const std::exception& ex) {
        for (const auto field : fields) {
            if (std::string_view(ex.what()).find(field) == std::string_view::npos) {
                std::cerr << "missing " << field << " in " << ex.what() << "\n";
                CHECK(false);
            }
        }
    }
}

void TestSourceTimestamps() {
    const std::string single = "uds_path='/tmp/s'\npopulation_id='compare'\n";
    const std::string suffix = "[run]\nmode='train'\ndump_dir='d'\n[strategies.a.variants.b]\nslot_id=1\n";
    for (bool multi : {false, true}) {
        auto load = [&](const std::string& setting) {
            return (multi ? shared : single) + setting + (multi ? suffix : "");
        };
        CHECK(PopulationFrom(load("")).slots.at(0).source_timestamps);
        auto off = PopulationFrom(load("source_timestamps=false\n"));
        CHECK(!off.slots.at(0).source_timestamps);
        CHECK(!PopulationFrom(PopulationText(off)).slots.at(0).source_timestamps);
        ExpectPopulationError(load("source_timestamps='false'\n"), {"source_timestamps"});
    }
}

void TestStrategyNumbers() {
    const std::string single = "uds_path='/tmp/s'\npopulation_id='compare'\n";
    const auto header = shared + "[run]\nmode='train'\ndump_dir='d'\n";
    const std::string variant = "[strategies.a.variants.b]\nslot_id=4\n";
    const auto multi = header + variant;
    const auto reject = [&](const std::string& key, const std::string& value) {
        const auto setting = "strategy." + key + "=" + value;
        ExpectThrow(single + setting, key.c_str());
        ExpectPopulationError(single + setting, {key});
        ExpectPopulationError(multi + setting, {key, "slot_id=4"});
    };
    for (const auto field : {"qty", "position_limit", "rv_bars", "rv_window_bars", "dump.batch_trades"}) {
        for (const auto value : {"'0'", "false", "1.0", "1e300", "2147483648", "-2147483649"}) reject(field, value);
    }
    const std::string adaptive = "strategy.entry_mode='expected_pnl'\nstrategy.holding_seconds=60\n"
        "strategy.entry_allocation='portfolio'\nstrategy.exit_mode='hold_vs_close'\nstrategy.portfolio_adaptive_exit=true\n";
    for (const std::string field : {"adaptive_exit_hedge_step_seconds", "portfolio_min_entry_qty"}) {
        const auto invalid = adaptive + "strategy." + field + "=1e300";
        ExpectThrow(single + invalid, field.c_str());
        ExpectPopulationError(single + invalid, {field});
        ExpectPopulationError(multi + invalid, {field, "slot_id=4"});
    }
    for (const auto field : {"qty", "position_limit", "rv_bars", "edge_in", "edge_out", "hedge_band",
                             "hedge_cost_ticks", "hedge_multiple"}) reject(field, "-1");
    reject("rv_bars", "0");
    reject("edge_out", "0.01");
    reject("edge_in", "0");
    reject("liquidate_from_ns", "1.0");
    for (const auto field : {"hedge_band", "kalman_r_floor", "dump.option_multiplier"}) {
        reject(field, "9007199254740993");
        reject(field, "9223372036854775807");
    }
    for (const auto field : {"edge_in", "edge_out", "hedge_band", "hedge_cost_ticks", "hedge_multiple",
                             "kalman_r_floor", "q", "holding_seconds"}) {
        for (const auto value : {"'1'", "true", "nan", "inf", "-inf"}) reject(field, value);
    }
    for (const auto& prefix : {single, multi}) {
        const auto defaults = PopulationFrom(prefix + "strategy.position_limit=1").slots.at(0);
        CHECK(defaults.qty == 1 && defaults.rv_bars == 15);
        const auto idle = PopulationFrom(prefix + "strategy.qty=0\nstrategy.position_limit=0\n"
            "strategy.rv_bars=1\nstrategy.hedge_band=0\nstrategy.edge_in=1\nstrategy.edge_out=0\n"
            "strategy.hedge_cost_ticks=0\nstrategy.hedge_multiple=0\nstrategy.dump.batch_trades=0").slots.at(0);
        CHECK(idle.qty == 0 && idle.position_limit == 0 && idle.rv_bars == 1 && idle.dump_batch_trades == 0);
        CHECK(idle.edge_in == 1 && idle.edge_out == 0 && idle.hedge_band == 0 &&
              idle.hedge_cost_ticks == 0 && idle.hedge_multiple == 0);
        CHECK(PopulationFrom(prefix + "strategy.qty=2147483647").slots.at(0).qty == 2147483647);
        const auto exact = PopulationFrom(prefix + "strategy.hedge_band=18014398509481984\n"
            "strategy.kalman_r_floor=18014398509481984\nstrategy.dump.option_multiplier=18014398509481984").slots.at(0);
        CHECK(exact.hedge_band == 0x1p54 && exact.kalman_r_floor == 0x1p54 && exact.option_multiplier == 0x1p54);
    }
    // The variant supplies the matching entry threshold for its inherited exit.
    const auto group = header + "[strategies.a]\nstrategy.edge_out=0.1\n";
    ExpectPopulationError(group + variant, {"edge_out", "slot_id=4"});
    CHECK(PopulationFrom(group + variant + "strategy.edge_in=0.2").slots.at(0).edge_out == 0.1);
}

void TestDynamicsModes() {
    const auto path_literal = [](const std::string& path) {
        std::ostringstream out;
        out << toml::value{path};
        return out.str();
    };
    const auto dump = (ConfigDirectory() / "dump").string();
    const auto model = (ConfigDirectory() / "slot's seed.json").string();
    const auto dump_setting = "dump_dir=" + path_literal(dump) + "\n";
    const auto model_setting = "smile.dynamics.model_path=" + path_literal(model) + "\n";
    const std::string no_run = "uds_path='/tmp/s'\npopulation_id='compare'\nfut_dataset='f'\nopt_dataset='o'\n"
                               "smile.approximation='svi'\n";
    const auto single = no_run + "run." + dump_setting;
    const std::string variant = "[strategies.a.variants.on]\nslot_id=4\nsmile.approximation='svi'\n";
    const std::string default_path = "smile_dynamics.json";
    const auto check_slot = [](const te::Config& slot, const std::string& strategy,
                               const std::string& mode, const std::string& path) {
        CHECK(slot.strategy_mode == strategy);
        CHECK(slot.smile.dynamics.mode == mode);
        CHECK(slot.smile.dynamics.model_path == path);
        const auto text = EffectiveText(slot);
        const auto direct = te::LoadConfig(WriteTemp(text));
        CHECK(direct.run_task == slot.run_task && direct.strategy_mode == strategy);
        CHECK(direct.smile.dynamics.mode == mode && direct.smile.dynamics.model_path == path);
        const auto replay = PopulationFrom(text);
        CHECK(!replay.multi && replay.slots.size() == 1);
        const auto& restored = replay.slots.at(0);
        CHECK(restored.run_task == slot.run_task);
        CHECK(restored.strategy_mode == strategy && restored.smile.dynamics.mode == mode);
        CHECK(restored.smile.dynamics.model_path == path && restored.slot_id == slot.slot_id);
    };
    const auto check_single = [&](const std::string& body, const std::string& strategy,
                                  const std::string& mode, const std::string& task = "strategy") {
        const auto direct = te::LoadConfig(WriteTemp(body));
        const auto slot = PopulationFrom(body).slots.at(0);
        CHECK(direct.run_task == task && slot.run_task == task);
        CHECK(direct.strategy_mode == strategy && direct.smile.dynamics.mode == mode);
        CHECK(direct.smile.dynamics.model_path == default_path);
        check_slot(slot, strategy, mode, default_path);
    };
    const auto reject = [](const std::string& body, const std::string& source, const std::string& mode) {
        const auto dynamics = "smile.dynamics.mode=" + mode;
        ExpectThrow(body, dynamics.c_str());
        ExpectPopulationError(body, {source + "=frozen", dynamics, "frozen or disabled"});
    };
    for (const std::string run : {"train", "frozen", "adaptive"}) {
        const auto one = single + "run.mode='" + run + "'\n";
        const auto many = shared + "[run]\nmode='" + run + "'\n" + dump_setting;
        for (const std::string mode : {"disabled", "train", "frozen", "adaptive"}) {
            const auto setting = "smile.dynamics.mode='" + mode + "'\n";
            if (run == "frozen" && (mode == "train" || mode == "adaptive")) {
                reject(one + setting, "run.mode", mode);
                reject(one + "run.task='strategy'\nstrategy.mode='adaptive'\nsmile.dynamics.enabled=false\n" +
                       setting + model_setting, "run.mode", mode);
                reject(single + "strategy.mode='frozen'\n" + setting, "strategy.mode", mode);
                reject(no_run + "strategy.mode='frozen'\n" + setting, "strategy.mode", mode);
                check_single(one + "run.task='estimator'\n" + setting, run, mode, "estimator");
            } else {
                check_single(one + setting, run, mode);
            }
            ExpectPopulationError(many + variant + setting,
                                  {"slot_id=4", "smile.dynamics.mode", "run.mode", "smile.dynamics.enabled"});
        }
        check_slot(PopulationFrom(one).slots.at(0), run, "disabled", default_path);
        check_slot(PopulationFrom(one + "smile.dynamics.enabled=true").slots.at(0), run, "disabled", default_path);
        check_slot(PopulationFrom(one + "smile.dynamics.enabled=false").slots.at(0), run, "disabled", default_path);
        const auto local = "strategy.mode='" + run + "'\n";
        check_slot(PopulationFrom(single + local).slots.at(0), run, "disabled", default_path);
        ExpectPopulationError(many + variant + local, {"slot_id=4", "strategy.mode", "run.mode"});

        const auto population = PopulationFrom(many + variant + "smile.dynamics.enabled=true\n"
            "[strategies.a.variants.off]\nslot_id=5\nsmile.approximation='svi'\nsmile.dynamics.enabled=false\n"
            "[strategies.a.variants.omitted]\nslot_id=6\nsmile.approximation='svi'\n"
            "[strategies.a.variants.custom]\nslot_id=7\nsmile.approximation='svi'\nsmile.dynamics.enabled=true\n" +
            model_setting);
        CHECK(population.multi && population.slots.size() == 4);
        check_slot(population.slots.at(0), run, run, dump + "/compare/4/" + default_path);
        check_slot(population.slots.at(1), run, "disabled", default_path);
        check_slot(population.slots.at(2), run, "disabled", default_path);
        check_slot(population.slots.at(3), run, run, model);
        const auto replay = PopulationFrom(PopulationText(population));
        CHECK(replay.multi && replay.slots.size() == population.slots.size());
        for (size_t i = 0; i < population.slots.size(); ++i)
            CHECK(EffectiveText(replay.slots.at(i)) == EffectiveText(population.slots[i]));
    }

    check_single(single + "run.mode='adaptive'\nstrategy.mode='frozen'\nsmile.dynamics.mode='train'", "adaptive", "train");
    check_single(no_run + "strategy.mode='frozen'\nsmile.dynamics.mode='frozen'", "frozen", "frozen");
    ExpectPopulationError(single + "run.mode='disabled'", {"run.mode"});
    ExpectPopulationError(single + "smile.dynamics.mode='unknown'", {"smile.dynamics.mode"});
}

void TestDynamicsDumpPaths() {
    namespace fs = std::filesystem;
    const auto root = ConfigDirectory() / "model-dump";
    const auto slot = root / "compare" / "1";
    fs::create_directories(slot / "estimator");
    const std::string single = "uds_path='/tmp/s'\npopulation_id='compare'\nrun.mode='frozen'\n"
        "smile.approximation='svi'\nsmile.dynamics.mode='frozen'\nrun.dump_dir='" + root.string() + "'\n";
    const auto multi = shared + "[run]\nmode='frozen'\ndump_dir='" + root.string() + "'\n"
        "[strategies.a.variants.peer]\nslot_id=1\n[strategies.a.variants.reader]\nslot_id=2\n"
        "smile.approximation='svi'\nsmile.dynamics.enabled=true\n";
    const auto reject = [&](const fs::path& path) {
        const auto model = "smile.dynamics.model_path='" + path.string() + "'";
        ExpectPopulationError(single + model, {"model_path", "slot_id=1", "conflicts"});
        ExpectPopulationError(multi + model, {"model_path", "slot_id=2", "conflicts"});
    };
    const auto summary = slot / "summary.txt";
    std::ofstream(summary) << "original model";
    reject(slot / "estimator/../summary.txt");
    fs::create_symlink(summary, root / "reader.json");
    reject(root / "reader.json");
    fs::create_hard_link(summary, root / "alias.json");
    reject(root / "alias.json");
    fs::create_symlink(root / "future.json", slot / "config.toml");
    reject(root / "future.json");
    for (const auto name : {"manifest.json", "instruments.tsv", "observations.tsv", "forecasts.tsv",
                            "scores.tsv", "members.tsv", "metrics_by_option.tsv", "metrics_by_future.tsv"}) {
        const auto journal = slot / "estimator" / name;
        std::ofstream(journal) << "estimator model";
        reject(journal);
        std::string bytes;
        std::getline(std::ifstream(journal), bytes);
        CHECK(bytes == "estimator model");
    }
    std::string bytes;
    std::getline(std::ifstream(summary), bytes);
    CHECK(bytes == "original model");
    const auto safe = slot / "estimator" / "custom.json";
    CHECK(PopulationFrom(single + "smile.dynamics.model_path='" + safe.string() + "'").slots.size() == 1);
}

void TestFutureDumpAliases() {
    namespace fs = std::filesystem;
    const auto root = ConfigDirectory() / "future-dump";
    const auto population = root / "compare";
    fs::create_directories(root);
    fs::create_directory_symlink("compare/1", root / "first");
    fs::create_directory_symlink(population / "2", root / "second");
    const std::string single = "uds_path='/tmp/s'\npopulation_id='compare'\nrun.dump_dir='" + root.string() + "'\n";
    const auto model = single + "smile.approximation='svi'\nsmile.dynamics.mode='train'\n";
    const auto upper = model + "smile.dynamics.model_path='" + (population / "1/SUMMARY.TXT").string() + "'";
    if (fs::exists(ConfigDirectory() / "FUTURE-DUMP")) {
        ExpectPopulationError(upper, {"model_path", "conflicts"});
    } else {
        CHECK(PopulationFrom(upper).slots.size() == 1);
    }
    ExpectPopulationError(model + "smile.dynamics.model_path='" + (root / "first/summary.txt").string() + "'",
                          {"model_path", "slot_id=1", "conflicts"});
    ExpectPopulationError(single + "run.task='estimator'\nestimator.checkpoint_out='" +
                          (root / "first/checkpoint.json").string() + "'", {"checkpoint_out", "population dump"});
    ExpectPopulationError("uds_path='/tmp/s'\npopulation_id='compare'\nrun.task='estimator'\nrun.dump_dir='" +
                          (root / "first/../..").string() + "'\nestimator.checkpoint_out='" +
                          (population / "checkpoint.json").string() + "'", {"checkpoint_out", "population dump"});
    CHECK(!fs::exists(population));

    fs::create_directories(population / "1");
    const auto file = population / "model.json";
    std::ofstream(file) << "original model";
    const auto config = population / "1/config.toml";
    fs::create_symlink(root / "second/../model.json", config);
    const auto multi = shared + "[run]\nmode='frozen'\ndump_dir='" + root.string() + "'\n"
        "[strategies.a.variants.peer]\nslot_id=1\n[strategies.a.variants.reader]\nslot_id=2\n"
        "smile.approximation='svi'\nsmile.dynamics.enabled=true\n";
    ExpectPopulationError(multi + "smile.dynamics.model_path='" + file.string() + "'",
                          {"model_path", "slot_id=2", "conflicts"});
    CHECK(!fs::exists(population / "2") && fs::is_symlink(config));
    std::string bytes;
    std::getline(std::ifstream(file), bytes);
    CHECK(bytes == "original model");
    fs::create_directory_symlink("cycle", root / "cycle");
    ExpectPopulationError(model + "smile.dynamics.model_path='" + (root / "cycle/x").string() + "'",
                          {"too many symlinks"});
    fs::create_directory_symlink(".", root / "link0");
    for (int i = 1; i <= 5; ++i) {
        const auto prev = "link" + std::to_string(i - 1);
        fs::create_directory_symlink(prev + "/" + prev, root / ("link" + std::to_string(i)));
    }
    // Depth six, but 63 link expansions in total.
    ExpectPopulationError(model + "smile.dynamics.model_path='" + (root / "link5/x").string() + "'",
                          {"too many symlinks"});
}

void TestPopulationValidation() {
    const std::string header = shared + "[run]\nmode='train'\ndump_dir='d'\n";
    const std::string variant = "[strategies.a.variants.b]\nslot_id=4\n";
    const auto reject = ExpectPopulationError;
    for (const auto invalid : {"-1", "4294967296", "1.0", "true", "'2'", "[]"}) {
        reject(header + "workers=" + invalid + "\n" + variant, {"run.workers"});
    }
    reject(header + "[strategies.a]\nworkers=2\n" + variant, {"strategies.a.workers", "slot_id=4"});
    reject(header + variant + "workers=2", {"strategies.a.variants.b.workers", "slot_id=4"});
    const auto research = header + "task='estimator'\n";
    const auto resume = research + "[estimator]\nstart='resume'\ncheckpoint_in='base.json'\n";
    const auto peer = "[strategies.a.variants.c]\nslot_id=5\n";
    const auto slots = PopulationFrom(resume + variant + "estimator.checkpoint_out='first.json'\n" +
                                     peer + "estimator.checkpoint_out='second.json'\n");
    CHECK(slots.slots[0].estimator.checkpoint_in == "base.json");
    CHECK(slots.slots[1].estimator.checkpoint_out == "second.json");
    reject(resume + variant + "estimator.checkpoint_out='./base.json'", {"checkpoint_out", "conflicts"});
    reject(resume + "checkpoint_out='same.json'\n" + variant + peer, {"checkpoint_out", "slot_id=5"});
    reject(resume + variant + "estimator.checkpoint_out='state'\n" + peer +
           "estimator.checkpoint_out='state/second.json'", {"checkpoint_out", "conflicts"});
    reject(resume + variant + "estimator.checkpoint_out='d'", {"checkpoint_out"});
    reject(resume + variant + "estimator.checkpoint_out='d/compare/4/estimator/manifest.json'",
           {"checkpoint_out", "dump"});
    const std::string catalog = "[[estimator.models]]\nid='a'\nkind='ewma'\n"
                                "[[estimator.models]]\nid='b'\nkind='rolling'\n";
    reject("uds_path='/tmp/s'\npopulation_id='p'\n[run]\ntask='estimator'\n" + catalog,
           {"estimator.model_id", "variants", "slot_id"});
    reject(research + catalog + variant, {"estimator.model_id", "slot_id=4"});
    reject(research + catalog + variant + "estimator.model_id='absent'", {"model_id", "absent", "slot_id=4"});
    reject(research + "[estimator]\nmodel_id='a'\n" + catalog + variant +
           "estimator.ensemble={id='mix',weights={a=1,b=2}}", {"ensemble", "model_id", "slot_id=4"});
    reject(research + catalog + variant + "estimator.ensemble={id='mix',weights={a=1,c=2}}",
           {"ensemble.weights", "slot_id=4"});
    reject(research + catalog + variant + "estimator.model_id='b'\nestimator.sample_seconds=7",
           {"forecast_seconds", "slot_id=4"});
    reject(research + "[estimator]\ntarget='rv'\n[[estimator.models]]\nid='h'\nkind='har'\n"
           "har_windows_seconds=[60,120,180]\nhar_coefficients={300=[0,0,0,1]}\n" +
           variant + "estimator.horizons_seconds=[300,600]", {"coefficients", "slot_id=4"});
    reject(header, {"strategies"});
    reject(header + "[strategies]", {"strategies"});
    reject(header + "[strategies.a.variants]", {"strategies.a.variants"});
    reject(header + "[strategies.a.variants.b]", {"strategies.a.variants.b", "slot_id"});
    for (const auto id : {"-1", "0", "4294967296", "1.0", "true"}) {
        reject(header + "[strategies.a.variants.b]\nslot_id=" + id, {"slot_id"});
    }
    reject(header + variant + "[strategies.c.variants.b]\nslot_id=4", {"slot_id=4", "duplicate"});
    reject("uds_path='/tmp/old'\n" + header + variant, {"uds_path"});
    reject(header + "[strategies.'a.b'.variants.x]\nslot_id=3", {"strategies.a.b"});
    reject(header + "[strategies.a.variants.'b+']\nslot_id=3", {"strategies.a.variants.b+"});
    reject(header + variant + "strategy.mode='adaptive'", {"strategy.mode", "run.mode", "slot_id=4"});
    reject(header + variant + "smile.dynamics.mode='frozen'", {"smile.dynamics.mode", "run.mode", "slot_id=4"});
    reject(header + variant + "strategy.dump.dir='x'", {"strategy.dump.dir", "run.dump_dir", "slot_id=4"});
    reject(header + variant + "strategy.dump.diagnostix='brief'", {"strategies.a.variants.b.strategy.dump.diagnostix", "slot_id=4"});
    reject(header + variant + "smile.svi_max_iteration=0", {"smile.svi_max_iteration", "slot_id=4"});
    reject(header + variant + "strategy.qty='typo'", {"strategy.qty", "slot_id=4"});
    reject(header + variant + "smile.dynamics.enabled=1", {"smile.dynamics.enabled", "slot_id=4"});
    reject(header + variant + "smile.approximation='svi'\nsmile.greeks_mode='effective'", {"effective", "slot_id=4"});
    reject(header + variant + "delta_ns=0", {"delta_ns", "slot_id=4"});
    reject(header + variant + "impact_lambda='oops'", {"impact_lambda", "slot_id=4"});
    reject(shared + "[run]\nmode='unknown'\ndump_dir='d'\n" + variant, {"run.mode"});
    reject(shared + variant, {"run"});
    reject("[run]\nmode='train'\ndump_dir='d'\n" + variant, {"population"});

    const std::string models = "[strategies.a]\nsmile.approximation='svi'\nsmile.dynamics.enabled=true\n"
        "smile.dynamics.model_path='./seed.json'\n" + variant +
        "[strategies.a.variants.c]\nslot_id=5\nsmile.dynamics.model_path='seed.json'\n";
    reject(header + models, {"model_path", "slot_id=4", "slot_id=5"});
    const auto active = variant + "smile.approximation='svi'\nsmile.dynamics.enabled=true\n";
    const std::string neighbor = "[strategies.b.variants.c]\nslot_id=5\nstrategy.dump.diagnostics='brief'\n";
    for (const auto name : {"config.toml", "strategies.tsv", "4/config.toml", "4/model.toml",
                            "5/summary.txt", "5/trades_train.tsv", "5/hedge_risk.tsv", "5"}) {
        reject(header + active + "smile.dynamics.model_path='d/compare/" + name + "'\n" + neighbor,
               {"model_path", "slot_id=4", name});
    }
    reject(shared + "[run]\nmode='frozen'\ndump_dir='d'\n" + active +
           "smile.dynamics.model_path='d/compare/4/trades_frozen.tsv'", {"model_path", "slot_id=4", "trades_frozen.tsv"});
    reject(header + active + "smile.dynamics.model_path='/tmp'", {"model_path", "slot_id=4", "/tmp"});
    CHECK(PopulationFrom(shared + "[run]\nmode='frozen'\ndump_dir='d'\n" + models).slots.size() == 2);
    CHECK(PopulationFrom(header + models + "smile.dynamics.enabled=false").slots.size() == 2);
}

void TestEstimatorConfig() {
    const std::string single = "uds_path='/tmp/iv.sock'\npopulation_id='iv-test'\nfut_dataset='fut'\nopt_dataset='opt'\n";
    const auto path = WriteTemp(single + R"toml(
[run]
task='estimator'
mode='frozen'
dump_dir='iv-dump'
workers=2
[estimator]
enabled=false
model_id='revert'
sample_seconds=5
forecast_seconds=10
max_quote_age_seconds=0
horizons_seconds=[30,60]
[[estimator.models]]
id='last'
kind='persistence'
min_observations=1
[[estimator.models]]
id='slow'
kind='ewma'
half_life_seconds=45
min_observations=3
[[estimator.models]]
id='revert'
kind='mean_reversion'
half_life_seconds=360
reversion_half_life_seconds=90
min_observations=3
)toml");
    const auto catalog = te::LoadConfig(path);
    const auto population = te::LoadPopulationConfig(path);
    CHECK(catalog.estimator.models.size() == 3 && catalog.estimator.models[1].half_life_seconds == 45);
    CHECK(catalog.estimator.model_id == "revert");
    const auto saved_catalog = te::LoadConfig(WriteTemp(EffectiveText(catalog)));
    CHECK(saved_catalog.estimator.models.size() == 3 && saved_catalog.estimator.models[1].min_observations == 3);
    const auto& cfg = population.slots.front();
    CHECK(!population.multi && population.workers == 2);
    CHECK(cfg.run_task == "estimator" && cfg.estimator.enabled);
    CHECK(cfg.estimator.start == "cold" && cfg.estimator.learning == "frozen");
    CHECK(cfg.estimator.checkpoint_in.empty() && cfg.estimator.checkpoint_out.empty());
    const auto checkpoint = single + "[run]\ntask='estimator'\n[estimator]\n";
    ExpectThrow(checkpoint + "start='resume'", "checkpoint_in");
    ExpectThrow(checkpoint + "checkpoint_in='previous.json'", "resume");
    ExpectThrow(checkpoint + "start='restart'", "estimator.start");
    ExpectThrow(checkpoint + "learning='train'", "learning");
    ExpectThrow(checkpoint + "learning='adaptive'", "adapter");
    ExpectThrow(checkpoint + "checkpoint_out=123", "checkpoint_out");
    ExpectThrow(single + "[estimator]\ncheckpoint_out='file.json'", "run.task");
    const auto resumed = te::LoadConfig(WriteTemp(checkpoint +
        "start='resume'\nlearning='frozen'\ncheckpoint_in='one.json'\ncheckpoint_out='two.json'"));
    std::ostringstream saved_checkpoint;
    te::WriteConfig(saved_checkpoint, resumed);
    const auto read = te::LoadConfig(WriteTemp(saved_checkpoint.str())).estimator;
    CHECK(read.start == "resume" && read.learning == "frozen");
    CHECK(read.checkpoint_in == "one.json" && read.checkpoint_out == "two.json");
    CHECK(cfg.strategy_mode == "frozen" && cfg.dump_dir == "iv-dump");
    CHECK(cfg.estimator.sample_seconds == 5 && cfg.estimator.forecast_seconds == 10);
    CHECK(cfg.estimator.horizons_seconds == std::vector<int>({30, 60}));
    CHECK(cfg.estimator.models.size() == 1 && cfg.estimator.model_id == "revert");
    CHECK(cfg.estimator.models.front().kind == "mean_reversion");
    CHECK(cfg.estimator.models.front().half_life_seconds == 360);
    CHECK(cfg.estimator.models.front().reversion_half_life_seconds == 90);
    std::ostringstream saved;
    te::WritePopulationConfig(saved, population);
    const auto restored = te::LoadPopulationConfig(WriteTemp(saved.str()));
    CHECK(restored.workers == 2 && restored.slots.front().run_task == "estimator");
    CHECK(restored.slots.front().estimator.models.size() == 1);
    CHECK(restored.slots.front().estimator.models.front().min_observations == 3);
    CHECK(restored.slots.front().estimator.models.front().reversion_half_life_seconds == 90);
    ExpectThrow(single + "[run]\ntask='typo'", "run.task");
    ExpectThrow(single + "[run]\ntask='estimator'\nunknown=1", "unknown field run.unknown");
    ExpectThrow(single + "[estimator]\nsample_seconds=0", "sampling/forecast");
    ExpectThrow(single + "[estimator]\nsample_seconds=7\nforecast_seconds=10", "forecast_seconds");
    ExpectThrow(single + "[estimator]\nhorizons_seconds=[30,30]", "horizons");
    ExpectThrow(single + "[estimator]\nhorizons_seconds=[]", "horizons");
    ExpectThrow(single + "[estimator]\nmodels=[]", "models");
    ExpectThrow(single + "[estimator]\nmax_quote_age_seconds=-1", "max quote age");
    ExpectThrow(single + "[estimator]\nsample_second=60", "unknown field estimator.sample_second");
    ExpectThrow(single + "[[estimator.models]]\nid='x'\nkind='wrong'", "kind");
    ExpectThrow(single + "[[estimator.models]]\nid='x'\nkind='ewma'\nhalf_life_second=2", "half_life_second");
    ExpectThrow(single + "[[estimator.models]]\nid='x'\nkind='ewma'\n[[estimator.models]]\nid='x'\nkind='rolling'", "unique");

    ExpectThrow(single + "[[estimator.models]]\nid='x'\nkind='mean_reversion'\nreversion_half_life_seconds=0",
                "reversion_half_life_seconds");

    const auto dotted = te::LoadConfig(WriteTemp(single +
        "[[estimator.models]]\nid='ewma.v1'\nkind='ewma'\n"));
    CHECK(dotted.estimator.models.front().id == "ewma.v1");
    CHECK(te::ValidateEstimatorSettings(dotted.estimator));
    const auto rv = te::LoadConfig(WriteTemp(single + "[estimator]\ntarget='rv'\n"));
    CHECK(rv.estimator.target == "rv" && rv.estimator.models.front().kind == "rolling");
    const auto fixed = single + R"toml(
[estimator]
target='rv'
[[estimator.models]]
id='garch'
kind='garch11'
garch_omega=2e-9
garch_alpha=0.13
garch_beta=0.77
)toml";
    const auto garch = te::LoadConfig(WriteTemp(fixed));
    std::ostringstream garch_saved;
    te::WriteConfig(garch_saved, garch);
    const auto result = te::LoadConfig(WriteTemp(garch_saved.str()));
    CHECK(result.estimator.target == "rv" && result.estimator.models.front().garch_omega == 2e-9);
    CHECK(result.estimator.models.front().garch_alpha == 0.13 && result.estimator.models.front().garch_beta == 0.77);
    const auto heston = single + "[estimator]\ntarget='rv'\n[[estimator.models]]\nid='h'\nkind='heston'\n";
    const auto parameters = heston + "heston_theta=2e-8\nheston_kappa=0.1\n";
    ExpectThrow(parameters, "Heston");
    ExpectThrow(parameters + "heston_relative_variance=1.1", "Heston");
    ExpectThrow(heston + "heston_theta=0\nheston_kappa=0.1\nheston_relative_variance=0.5", "Heston");
    ExpectThrow(heston + "heston_theta=1e-8\nheston_kappa=0\nheston_relative_variance=0.5", "Heston");
    ExpectThrow(single + "[[estimator.models]]\nid='h'\nkind='heston'", "kind");
    std::ostringstream saved_heston;
    te::WriteConfig(saved_heston, te::LoadConfig(WriteTemp(parameters + "heston_relative_variance=0.7")));
    const auto restored_heston = te::LoadConfig(WriteTemp(saved_heston.str())).estimator.models.front();
    CHECK(restored_heston.heston_theta == 2e-8 && restored_heston.heston_kappa == 0.1);
    CHECK(restored_heston.heston_relative_variance == 0.7);
    const auto hw = single + "[estimator]\ntarget='rv'\n[[estimator.models]]\nid='hw'\nkind='hull_white'\n";
    const auto initial = hw + "hull_white_initial_variance=1.5e-8\n";
    ExpectThrow(initial, "Hull-White");
    ExpectThrow(initial + "hull_white_xi=-0.1", "Hull-White");
    ExpectThrow(initial + "hull_white_xi=1.01", "Hull-White");
    ExpectThrow(hw + "hull_white_initial_variance=0\nhull_white_xi=0.1", "Hull-White");
    ExpectThrow(single + "[[estimator.models]]\nid='hw'\nkind='hull_white'", "kind");
    std::ostringstream saved_hw;
    te::WriteConfig(saved_hw, te::LoadConfig(WriteTemp(initial + "hull_white_xi=0.125")));
    const auto restored_hw = te::LoadConfig(WriteTemp(saved_hw.str())).estimator.models.front();
    CHECK(restored_hw.hull_white_initial_variance == 1.5e-8 && restored_hw.hull_white_xi == 0.125);
    const auto scott = single + "[estimator]\ntarget='rv'\n[[estimator.models]]\nid='s'\nkind='scott'\n";
    const auto exp_ou = scott + "scott_theta=1.5e-8\nscott_kappa=0.1\n";
    ExpectThrow(exp_ou, "Scott");
    ExpectThrow(exp_ou + "scott_log_variance_var=-0.1", "Scott");
    ExpectThrow(exp_ou + "scott_log_variance_var=2.01", "Scott");
    ExpectThrow(scott + "scott_theta=0\nscott_kappa=0.1\nscott_log_variance_var=1", "Scott");
    ExpectThrow(scott + "scott_theta=1e-8\nscott_kappa=0\nscott_log_variance_var=1", "Scott");
    ExpectThrow(single + "[[estimator.models]]\nid='s'\nkind='scott'", "kind");
    std::ostringstream saved_scott;
    te::WriteConfig(saved_scott, te::LoadConfig(WriteTemp(exp_ou + "scott_log_variance_var=1.25")));
    const auto restored_scott = te::LoadConfig(WriteTemp(saved_scott.str())).estimator.models.front();
    CHECK(restored_scott.scott_theta == 1.5e-8 && restored_scott.scott_kappa == 0.1);
    CHECK(restored_scott.scott_log_variance_var == 1.25);
    ExpectThrow(single + "[estimator]\ntarget='rv'\nhorizons_seconds=[59]", "multiples");
    ExpectThrow(single + "[estimator]\ntarget='rv'\n[[estimator.models]]\nid='last'\nkind='persistence'", "kind");
    ExpectThrow(single + "[estimator]\ntarget='rv'\n[[estimator.models]]\nid='g'\nkind='garch11'", "omega");
    const auto empty_dump = te::LoadConfig(WriteTemp(single + "[strategy.dump]\ndir=''\n"));
    CHECK(empty_dump.dump_dir.empty());
    std::ostringstream normalized;
    te::WriteConfig(normalized, empty_dump);
    const auto normalized_cfg = te::LoadPopulationConfig(WriteTemp(normalized.str()));
    CHECK(normalized_cfg.slots.front().dump_dir == "dump");

    const std::string multi = R"toml(
[population]
uds_path='/tmp/iv.sock'
population_id='iv-multi'
fut_dataset='fut'
opt_dataset='opt'
[run]
task='estimator'
mode='frozen'
dump_dir='iv-dump'
[estimator]
horizons_seconds=[60]
sample_seconds=10
forecast_seconds=20
[strategies.iv.variants.first]
slot_id=1
[strategies.iv.variants.second]
slot_id=2
estimator.forecast_seconds=30
)toml";
    const auto both = te::LoadPopulationConfig(WriteTemp(multi));
    CHECK(both.multi && both.slots.size() == 2);
    CHECK(both.slots[0].run_task == "estimator" && both.slots[1].estimator.enabled);
    CHECK(both.slots[0].estimator.forecast_seconds == 20 && both.slots[1].estimator.forecast_seconds == 30);
    std::ostringstream replay;
    te::WritePopulationConfig(replay, both);
    const auto again = te::LoadPopulationConfig(WriteTemp(replay.str()));
    CHECK(again.slots[1].estimator.forecast_seconds == 30 && again.slots[1].run_task == "estimator");
    ::unlink(path.c_str());
}

void TestSurfaceConfig() {
    const std::string single = "uds_path='/tmp/s'\npopulation_id='p'\n";
    const std::string research = "[run]\ntask='estimator'\nmode='frozen'\ndump_dir='out'\n";
    const std::string surface = "[estimator]\ntarget='surface'\n";
    const auto base = single + research + surface;
    const auto defaults = PopulationFrom(base).slots.front().estimator;
    CHECK(defaults.enabled && defaults.target == "surface");
    CHECK(defaults.surface_k == std::vector<double>({-0.1, -0.05, 0, 0.05, 0.1}));
    CHECK(defaults.models.size() == 1 && defaults.model_id == "surface_persistence");
    CHECK(defaults.models.front().kind == "surface_persistence" && defaults.models.front().min_observations == 1);
    const auto example = std::filesystem::path(__FILE__).parent_path().parent_path() / "options/estimator-surface.example.toml";
    const auto loaded = te::LoadPopulationConfig(example.string()).slots.front().estimator;
    CHECK(loaded.surface_k == defaults.surface_k && loaded.model_id == defaults.model_id);

    const auto multi = PopulationFrom(shared + research + surface + R"toml(
surface_k = [-0.20123456789012345, 0, 0.08]
[[estimator.models]]
id = 'carry'
kind = 'surface_persistence'
[strategies.test.variants.all]
slot_id = 1
[strategies.test.variants.atm]
slot_id = 2
estimator.surface_k = [0]
)toml");
    const auto replay = PopulationFrom(PopulationText(multi));
    CHECK(replay.slots.size() == 2 && replay.slots.front().estimator.model_id == "carry");
    CHECK(replay.slots.front().estimator.surface_k == std::vector<double>({-0.20123456789012345, 0, 0.08}));
    CHECK(replay.slots.back().estimator.surface_k == std::vector<double>{0});
    const auto slot = PopulationFrom(EffectiveText(replay.slots.front())).slots.front().estimator;
    CHECK(slot.target == "surface" && slot.surface_k == multi.slots.front().estimator.surface_k);
    CHECK(EffectiveText(PopulationFrom(single).slots.front()).find("surface_k") == std::string::npos);

    for (auto invalid : {"[]", "[1,0]", "[0,0]", "[nan]", "[-inf]", "[true]", "['k']", "0"})
        ExpectThrow(base + "surface_k=" + invalid, "surface_k");
    ExpectThrow(single + surface, "run.task");
    ExpectThrow(single + "[estimator]\nsurface_k=[0]", "target");
    ExpectThrow(base + "model_id='persistence'", "model_id");
    ExpectThrow(base + "ensemble={id='mix',weights={a=1,b=1}}", "ensemble");
    ExpectThrow(base + "start='resume'\ncheckpoint_in='resume.json'", "cold");
    ExpectThrow(base + "checkpoint_out='save.json'", "checkpoint");
    ExpectThrow(base + "learning='adaptive'", "frozen");
    ExpectThrow(base + "[[estimator.models]]\nid='x'\nkind='ewma'", "kind");
    const std::string model = "[[estimator.models]]\nid='x'\nkind='surface_persistence'\n";
    ExpectThrow(single + model, "kind");
    ExpectThrow(base + model + "gap_policy='hold'", "gap_policy");
    ExpectThrow(base + model + "min_observations=2", "min_observations");
    ExpectThrow(base + model + "weight=2", "weight");
}

void TestEstimatorSelection() {
    const std::string single = "uds_path='/tmp/s'\npopulation_id='p'\n";
    const auto research = single + "[run]\ntask='estimator'\n";
    const auto iv = PopulationFrom(research).slots.front().estimator;
    CHECK(iv.models.size() == 1 && iv.model_id == "persistence" && iv.models.front().min_observations == 1);
    const auto rv = PopulationFrom(research + "[estimator]\ntarget='rv'\n").slots.front().estimator;
    CHECK(rv.models.size() == 1 && rv.model_id == "rolling_60m" && rv.models.front().min_observations == 15);
    const auto selected = PopulationFrom(research + "[estimator]\nmodel_id='ewma_30m'\n");
    CHECK(selected.slots.front().estimator.models.front().kind == "ewma");
    const std::string only = "[[estimator.models]]\nid='a.1'\nkind='ewma'\n";
    const auto automatic = PopulationFrom(research + only);
    CHECK(automatic.slots.front().estimator.model_id == "a.1");
    CHECK(PopulationText(automatic).find("gap_policy") != std::string::npos);
    const auto strategy = PopulationFrom(single + "[estimator]\nenabled=true\n" + only +
                                         "[[estimator.models]]\nid='b'\nkind='rolling'\n");
    CHECK(strategy.slots.front().estimator.models.size() == 2);
    CHECK(PopulationFrom(PopulationText(strategy)).slots.front().estimator.models.size() == 2);
    const auto selected_strategy = PopulationFrom(single + "[estimator]\nenabled=true\nmodel_id='a.1'\n" +
                                                  only + "[[estimator.models]]\nid='b'\nkind='rolling'\n");
    CHECK(selected_strategy.slots.front().estimator.models.size() == 1);
    CHECK(selected_strategy.slots.front().estimator.models.front().id == "a.1");
    ExpectThrow(research + "[estimator]\nmodel_id='missing'\n" + only, "model_id");
    ExpectThrow(research + "[estimator]\nmodel_id=42\n", "model_id");
    ExpectThrow(research + "[estimator]\nmodel_id=''\n", "model_id");
    ExpectThrow(research + only + "gap_policy='hold'", "gap_policy");
    ExpectThrow(research + only + "gap_policy='decay'", "gap_policy");
    ExpectThrow(research + only + "gap_policy=false", "gap_policy");
    const std::string fast = "[estimator]\ntarget='rv'\n[[estimator.models]]\nid='fs'\nkind='fast_slow'\n";
    ExpectThrow(research + fast + "gap_policy='reset'", "gap_policy");
    const auto held = PopulationFrom(research + fast);
    CHECK(held.slots.front().estimator.models.front().GapPolicyName() == "hold");
    CHECK(PopulationText(held).find("hold") != std::string::npos);

    const auto multi = PopulationFrom(shared + R"toml(
[run]
task='estimator'
mode='frozen'
dump_dir='out'
[estimator]
model_id='slow'
[[estimator.models]]
id='slow'
kind='ewma'
half_life_seconds=240
[[estimator.models]]
id='fast'
kind='ewma'
half_life_seconds=60
[strategies.iv.variants.first]
slot_id=5
[strategies.iv.variants.second]
slot_id=7
estimator.model_id='fast'
)toml");
    const auto replay = PopulationFrom(PopulationText(multi));
    CHECK(replay.slots.size() == 2);
    CHECK(replay.slots[0].estimator.models.size() == 1 && replay.slots[0].estimator.model_id == "slow");
    CHECK(replay.slots[0].estimator.models.front().half_life_seconds == 240);
    CHECK(replay.slots[1].estimator.models.size() == 1 && replay.slots[1].estimator.model_id == "fast");
    CHECK(replay.slots[1].estimator.models.front().half_life_seconds == 60);

    const auto options = std::filesystem::path(__FILE__).parent_path().parent_path() / "options";
    for (const auto file : {"estimator.example.toml", "estimator-rv.example.toml"}) {
        const auto path = (options / file).string();
        const auto catalog = te::LoadConfig(path);
        const auto slot = te::LoadPopulationConfig(path).slots.front();
        CHECK(catalog.estimator.models.size() > 1 && slot.estimator.models.size() == 1);
        CHECK(slot.estimator.models.front().id == catalog.estimator.model_id);
    }
    std::ifstream input(options / "estimator-rv.example.toml");
    std::ostringstream enabled;
    for (std::string line; std::getline(input, line);) {
        if (line.starts_with("model_id = ")) continue;
        if (line.starts_with("# [estimator.ensemble]") || line.starts_with("# id = ") ||
            line.starts_with("# weights = ")) line.erase(0, 2);
        enabled << line << '\n';
    }
    const auto mix = PopulationFrom(enabled.str()).slots.front().estimator;
    CHECK(mix.ensemble && mix.ensemble->id == "ewma_har" && mix.models.size() == 2);
    const auto example = te::LoadPopulationConfig((options / "estimator-multi.example.toml").string());
    CHECK(example.multi && example.slots.size() == 2);
    for (const auto& slot : example.slots) {
        const auto loaded = PopulationFrom(EffectiveText(slot)).slots.front();
        CHECK(loaded.slot_id == slot.slot_id && loaded.estimator.models.size() == 1);
        CHECK(loaded.estimator.model_id == slot.estimator.model_id);
        CHECK(loaded.estimator.models.front().GapPolicyName() == (slot.slot_id == 1 ? "reset" : "hold"));
    }
}

void TestEnsembleSelection() {
    const std::string single = "uds_path='/tmp/s'\npopulation_id='p'\n";
    const auto research = single + "[run]\ntask='estimator'\n";
    const std::string defaults = "[estimator.ensemble]\nid='mix'\nweights={persistence=1,ewma_30m=2}\n";
    const auto iv = PopulationFrom(research + defaults).slots.front().estimator;
    CHECK(iv.enabled && !iv.model_id && iv.ensemble && iv.ensemble->id == "mix");
    CHECK(iv.models.size() == 2 && iv.models.front().id == "persistence" && iv.models.back().id == "ewma_30m");
    ExpectThrow(single + defaults, "run.task");
    ExpectThrow(research + "[estimator]\nmodel_id='persistence'\n" + defaults, "model_id");
    ExpectThrow(research + "[estimator]\nensemble=1", "estimator.ensemble");
    ExpectThrow(research + defaults + "extra=2", "ensemble.extra");
    const auto ensemble = research + "[estimator.ensemble]\n";
    const std::string weights = "weights={persistence=1,ewma_30m=2}";
    ExpectThrow(ensemble + weights, "ensemble.id");
    for (const auto id : {"''", "'bad name'", "'rolling_60m'", "1"})
        ExpectThrow(ensemble + "id=" + id + "\n" + weights, "ensemble.id");
    const auto mix = ensemble + "id='mix'\n";
    ExpectThrow(mix, "ensemble.weights");
    for (const auto invalid : {"[]", "{}", "{persistence=1}", "{persistence=1,absent=2}"})
        ExpectThrow(mix + "weights=" + invalid, "ensemble.weights");
    for (const auto invalid : {"0", "-1", "inf", "nan", "true", "'2'", "[2]"})
        ExpectThrow(mix + "weights={persistence=1,ewma_30m=" + invalid + "}", "ensemble.weights.ewma_30m");

    const std::string catalog = R"toml(
[estimator]
target='rv'
horizons_seconds=[300]
[[estimator.models]]
id='har'
kind='har'
har_windows_seconds=[60,120,180]
har_coefficients={300=[0,0,0,1]}
[[estimator.models]]
id='unused'
kind='rolling'
[[estimator.models]]
id='ewma.1'
kind='ewma'
half_life_seconds=240
)toml";
    const std::string choice = "id='forecast.rv'\nweights={'ewma.1'=2.5,har=4}\n";
    const auto full = te::LoadConfig(WriteTemp(research + catalog + "[estimator.ensemble]\n" + choice));
    const auto saved = EffectiveText(full);
    CHECK(te::LoadConfig(WriteTemp(saved)).estimator.models.size() == 3);
    const auto slot = PopulationFrom(saved);
    const auto rv = PopulationFrom(PopulationText(slot)).slots.front().estimator;
    CHECK(!rv.model_id && rv.ensemble && rv.ensemble->id == "forecast.rv");
    CHECK(rv.ensemble->weights.at("ewma.1") == 2.5 && rv.ensemble->weights.at("har") == 4);
    CHECK(rv.models.size() == 2 && rv.models[0].id == "har" && rv.models[1].id == "ewma.1");
    CHECK(rv.models[0].har_coefficients.at(300).back() == 1 && rv.models[1].half_life_seconds == 240);

    auto multi = PopulationFrom(shared + "[run]\ntask='estimator'\nmode='frozen'\ndump_dir='d'\n" + catalog +
        "[strategies.compare.variants.single]\nslot_id=1\nestimator.model_id='har'\n"
        "[strategies.blend.estimator.ensemble]\n" + choice +
        "[strategies.blend.variants.base]\nslot_id=2\n"
        "[strategies.blend.variants.adjusted]\nslot_id=3\nestimator.ensemble.weights.har=8\n");
    const auto replay = PopulationFrom(PopulationText(multi));
    CHECK(replay.slots.size() == 3 && replay.slots[0].estimator.model_id == "har");
    CHECK(!replay.slots[0].estimator.ensemble && replay.slots[1].estimator.ensemble->weights == rv.ensemble->weights);
    CHECK(replay.slots[2].estimator.ensemble->weights.at("har") == 8);
    CHECK(replay.slots[2].estimator.ensemble->weights.at("ewma.1") == 2.5);
    multi.slots[1].estimator.ensemble->weights.at("har") = 7;
    const auto edited = PopulationFrom(PopulationText(multi));
    CHECK(edited.slots[1].estimator.ensemble->weights.at("har") == 7);
    CHECK(edited.slots[1].estimator.models.size() == 2 && edited.slots[2].estimator.ensemble->weights.at("har") == 8);
}

void TestMissingFile() {
    bool threw = false;
    try {
        (void)te::LoadConfig((ConfigDirectory() / "missing.toml").string());
    } catch (const std::exception& ex) {
        threw = true;
        CHECK(std::string(ex.what()).find("not found") != std::string::npos);
    }
    CHECK(threw);
}

}  // namespace

int main() {
    TestReadsBothKeys();
    TestEstimatorConfig();
    TestSurfaceConfig();
    TestEstimatorSelection();
    TestEnsembleSelection();
    TestConfigRoundTrip();
    TestKalmanObservationVarianceFloor();
    TestSmileReductionPolicy();
    TestHedgeSpreadMode();
    TestEntryConfig();
    TestPortfolioConfig();
    TestMarketTime();
    TestSviConfig();
    TestSmileCombinations();
    TestSourceTimestamps();
    TestStrategyNumbers();
    TestDynamicsModes();
    TestMissingFile();
    TestPopulationExample();
    TestPopulationOptionHours();
    TestAdaptiveExitPopulationVariant();
    TestPopulationInheritance();
    TestPopulationWorkers();
    TestPopulationValidation();
    TestDynamicsDumpPaths();
    TestFutureDumpAliases();
    TestGammaMultipliers();
    ExpectThrow("uds_path = \"/tmp/x.sock\"\n", "population_id");
    ExpectThrow("population_id = \"te-1\"\n", "uds_path");
    ExpectThrow("uds_path = \"/tmp/x.sock\"\npopulation_id = \"te/1\"\n", "population_id");
    ExpectThrow("uds_path = \"\"\npopulation_id = \"te-1\"\n", "uds_path");
    if (g_failures != 0) {
        std::cerr << g_failures << " check(s) failed\n";
        return 1;
    }
    std::cout << "ok\n";
    return 0;
}
