#include "config/config.hpp"

#include <exception>
#include <fstream>
#include <iostream>
#include <sstream>
#include <string>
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

[[nodiscard]] std::string WriteTemp(const std::string& body) {
    const std::string path = "/tmp/te-config-" + std::to_string(::getpid()) + ".toml";
    std::ofstream out(path);
    out << body;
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
    ::unlink(saved.c_str());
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
    const auto rebalance = load(portfolio + "exit_mode='hold_vs_close'\nportfolio_management='rebalance'\n"
                                          "portfolio_allow_replacement=false\n");
    CHECK(rebalance.portfolio_management == te::PortfolioManagement::Rebalance);
    CHECK(!rebalance.portfolio_allow_replacement);
    for (const auto* original : {&legacy, &staged, &rebalance}) {
        std::ostringstream serialized;
        te::WriteConfig(serialized, *original);
        const auto roundtrip = load(serialized.str());
        CHECK(roundtrip.entry_allocation == original->entry_allocation);
        CHECK(roundtrip.portfolio_management == original->portfolio_management);
        CHECK(roundtrip.portfolio_allow_replacement == original->portfolio_allow_replacement);
    }
    ExpectThrow(pnl + "entry_allocation='unknown'\n", "entry_allocation");
    ExpectThrow(base + "entry_allocation='portfolio'\n", "expected_pnl");
    ExpectThrow(base + "entry_allocation='staged'\n", "expected_pnl");
    ExpectThrow(portfolio + "staged_entry=false\n", "staged_entry");
    ExpectThrow(portfolio + "portfolio_management='rebalance'\n", "hold_vs_close");
    ExpectThrow(portfolio + "portfolio_management='unknown'\n", "portfolio_management");
    ExpectThrow(pnl + "portfolio_management='episode'\n", "portfolio");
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
void TestMissingFile() {
    bool threw = false;
    try {
        (void)te::LoadConfig("/tmp/te-config-missing.toml");
    } catch (const std::exception& ex) {
        threw = true;
        CHECK(std::string(ex.what()).find("not found") != std::string::npos);
    }
    CHECK(threw);
}

}  // namespace

int main() {
    TestReadsBothKeys();
    TestConfigRoundTrip();
    TestKalmanObservationVarianceFloor();
    TestSmileReductionPolicy();
    TestHedgeSpreadMode();
    TestEntryConfig();
    TestPortfolioConfig();
    TestMarketTime();
    TestSviConfig();
    TestSmileCombinations();
    TestMissingFile();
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
