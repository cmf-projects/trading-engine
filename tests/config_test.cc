#include "config/config.hpp"

#include <exception>
#include <fstream>
#include <iostream>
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
    ExpectThrow(base + "[hedge_cost]\nmethod='mc'", "method");
    ExpectThrow(base + "[hedge_cost.monte_carlo]\npaths=0", "paths");
    ExpectThrow(base + "[hedge_cost.monte_carlo]\ntime_step_seconds=-1", "time_step_seconds");
    ExpectThrow(base + "[hedge_cost.monte_carlo]\nseed=-1", "seed");
    ExpectThrow(base + "[strategy.dump]\nfutures_fee_per_contract=-1", "futures_fee_per_contract");
    const auto cfg = load("entry_mode='expected_pnl'\nholding_seconds=3600\n[strategy.dump.option_exit_commissions]\nA=0.5");
    CHECK(cfg.entry_mode == te::EntryMode::ExpectedPnl && cfg.holding_seconds == 3600);
    CHECK(cfg.OptionExitCommission("A") == .5 && cfg.OptionExitCommission("B") == 0);
    ExpectThrow(base + "entry_mode='typo'", "entry_mode");
    for (const auto suffix : {"", "\nholding_seconds=0", "\nholding_seconds=-1", "\nholding_seconds=nan",
                              "\nholding_seconds='day'"}) {
        ExpectThrow(base + "entry_mode='expected_pnl'" + suffix, "holding_seconds");
    }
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
    TestSmileReductionPolicy();
    TestHedgeSpreadMode();
    TestEntryConfig();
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
