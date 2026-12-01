#include "strategy/gamma_scalping/strategy_state.hpp"

#include <cmath>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>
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

bool Near(double got, double want, double tol = 1e-12) { return std::abs(got - want) <= tol; }

std::string ReadAll(const std::string& path) {
    std::ifstream in(path, std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
}

void Apply(double& qty, double& avg, double& realized, double signed_qty, double price) {
    if (std::abs(qty) < 1e-9 || qty * signed_qty > 0.0) {
        const double next = qty + signed_qty;
        avg = std::abs(next) < 1e-9 ? 0.0 : (avg * qty + price * signed_qty) / next;
        qty = next;
        return;
    }
    const double close = std::min(std::abs(qty), std::abs(signed_qty));
    realized += close * (price - avg) * (qty > 0.0 ? 1.0 : -1.0);
    const double next = qty + signed_qty;
    if (std::abs(next) < 1e-9) {
        qty = 0;
        avg = 0;
        return;
    }
    if (qty * next < 0.0) {
        avg = price;
    }
    qty = next;
}

double Replay(const std::vector<te::TapeFill>& fills) {
    double qty = 0;
    double avg = 0;
    double realized = 0;
    double fees = 0;
    for (const te::TapeFill& fill : fills) {
        Apply(qty, avg, realized, fill.qty, fill.price);
        fees += fill.fee;
    }
    return realized - fees;
}

std::vector<te::HarRow> Line(double y0, double y1) {
    te::HarRow first;
    first.time = 1;
    first.target = y0;
    first.features = {0};
    te::HarRow second;
    second.time = 2;
    second.target = y1;
    second.features = {1};
    return {first, second};
}

te::StrategyConfig TrainConfig() {
    te::StrategyConfig config;
    config.mode = te::StrategyMode::Train;
    config.training.rv_model = true;
    config.training.kalman_hyperparameters = true;
    config.training.smile_model = true;
    config.training.strategy_parameters = true;
    config.sample_id = "sample-a";
    config.threshold_multiplier = 2;
    config.dump_parameters = true;
    config.dump_trades = true;
    config.dump_trade_analytics = true;
    return config;
}

void Touch(te::StrategyMemory& memory, double time) {
    te::MarketTick tick;
    tick.time = time;
    tick.has_iv = true;
    tick.iv_mid = 0.23;
    tick.iv_width = 0.10;
    tick.has_return = true;
    tick.log_return = 0.02;
    CHECK(memory.OnMarket(tick));
}

void TestYamlAndRoundTrip() {
    te::StrategyConfig loaded;
    const auto example = std::filesystem::path(__FILE__).parent_path().parent_path() /
                         "options/strategy-state.example.toml";
    CHECK(te::LoadStrategyToml(example.string(), loaded) == te::StoreStatus::Ok);
    CHECK(loaded.mode == te::StrategyMode::Frozen);
    CHECK(loaded.load_checkpoint);
    CHECK(!loaded.save_checkpoint);
    CHECK(!loaded.restore_runtime);
    CHECK(loaded.warmup);
    CHECK(!loaded.training.rv_model);
    CHECK(Near(loaded.adaptation.learning_rate, 0.001));
    CHECK(Near(loaded.adaptation.max_relative_parameter_change, 0.05));
    CHECK(loaded.dump_trades && loaded.dump_parameters && loaded.dump_trade_analytics);
    CHECK(loaded.dump_dir == "dump");
    CHECK(loaded.dump_batch_trades == 20);

    loaded.sample_id = "sample-a";
    loaded.threshold_multiplier = 2;
    const std::string cfg = "/tmp/te24-config.bin";
    const std::string model_path = "/tmp/te24-model.bin";
    const std::string runtime_path = "/tmp/te24-runtime.bin";
    CHECK(te::SaveStrategyConfig(cfg, loaded) == te::StoreStatus::Ok);
    te::StrategyConfig again;
    CHECK(te::LoadStrategyConfig(cfg, again) == te::StoreStatus::Ok);
    CHECK(again.mode == loaded.mode);
    CHECK(again.sample_id == "sample-a");
    CHECK(Near(again.threshold_multiplier, 2));
    CHECK(Near(again.process_var, loaded.process_var));

    te::ModelCheckpoint model;
    model.model_version = 1;
    model.har_ready = true;
    model.har_beta = {1, 2};
    CHECK(te::SaveModelCheckpoint(model_path, model) == te::StoreStatus::Ok);
    te::ModelCheckpoint model_again;
    CHECK(te::LoadModelCheckpoint(model_path, model_again) == te::StoreStatus::Ok);
    CHECK(model_again.har_ready);
    CHECK(model_again.har_beta.size() == 2);
    CHECK(Near(model_again.har_beta[0], 1));
    CHECK(Near(model_again.har_beta[1], 2));
    CHECK(te::LoadModelCheckpoint(cfg, model_again) == te::StoreStatus::BadKind);

    te::RuntimeState runtime;
    runtime.kalman_level = 0.21;
    runtime.kalman_variance = 1e-6;
    runtime.ewma_variance = 0.0004;
    runtime.ewma_ready = true;
    runtime.ewma_count = 4;
    runtime.last_time = 10;
    runtime.observation_count = 3;
    runtime.realized_pnl = 3.8;
    runtime.positions.push_back(te::RuntimePosition{7, 2, 10, 0});
    runtime.orders.push_back(te::RuntimeOrder{9, 7, 1, 2, 10, true});
    CHECK(te::SaveRuntimeState(runtime_path, runtime) == te::StoreStatus::Ok);
    te::RuntimeState runtime_again;
    CHECK(te::LoadRuntimeState(runtime_path, runtime_again) == te::StoreStatus::Ok);
    CHECK(Near(runtime_again.kalman_level, 0.21));
    CHECK(runtime_again.positions.size() == 1);
    CHECK(runtime_again.positions[0].instrument == 7);
    CHECK(Near(runtime_again.positions[0].qty, 2));
    CHECK(runtime_again.orders.size() == 1);
    CHECK(runtime_again.orders[0].id == 9);

    std::ofstream bad("/tmp/te24-version.bin", std::ios::binary);
    const char magic[4] = {'T', 'E', '2', '4'};
    bad.write(magic, 4);
    const unsigned char version[4] = {99, 0, 0, 0};
    const unsigned char kind[4] = {2, 0, 0, 0};
    const unsigned char size[4] = {0, 0, 0, 0};
    bad.write(reinterpret_cast<const char*>(version), 4);
    bad.write(reinterpret_cast<const char*>(kind), 4);
    bad.write(reinterpret_cast<const char*>(size), 4);
    bad.close();
    CHECK(te::LoadModelCheckpoint("/tmp/te24-version.bin", model_again) == te::StoreStatus::BadVersion);
}

void TestFrozenUpdatesStateOnly() {
    te::StrategyConfig config = TrainConfig();
    config.mode = te::StrategyMode::Frozen;
    te::StrategyMemory memory(config);
    const double process = memory.config().process_var;
    const double lambda = 0;
    (void)lambda;
    te::ModelCheckpoint model;
    model.har_ready = true;
    model.har_beta = {1, 2};
    memory.InstallCheckpoint(model);
    Touch(memory, 10);
    CHECK(memory.runtime().kalman_level != config.kalman_level);
    CHECK(Near(memory.config().process_var, process));
    CHECK(memory.runtime().ewma_ready);
    CHECK(Near(memory.runtime().ewma_variance, 0.0004));
    CHECK(memory.RefitHar(Line(1, 3), 10) == te::LearnStatus::Unchanged);
    CHECK(memory.TrainKalmanHyperparameters() == te::LearnStatus::Unchanged);
    CHECK(memory.TrainSmile() == te::LearnStatus::Unchanged);
    CHECK(memory.TrainStrategyParameters() == te::LearnStatus::Unchanged);
    CHECK(Near(memory.checkpoint().har_beta[0], 1));
    CHECK(Near(memory.checkpoint().har_beta[1], 2));
    CHECK(Near(memory.config().process_var, process));
    CHECK(Near(memory.config().threshold_multiplier, 2));
    const double level = memory.runtime().kalman_level;
    te::MarketTick backwards;
    backwards.time = 9;
    backwards.has_iv = true;
    backwards.iv_mid = 0.5;
    backwards.iv_width = 0.001;
    CHECK(!memory.OnMarket(backwards));
    CHECK(Near(memory.runtime().kalman_level, level));
}

void TestTrainAndAdaptive() {
    te::StrategyMemory trained(TrainConfig());
    Touch(trained, 10);
    CHECK(trained.RefitHar(Line(1, 3), 10) == te::LearnStatus::Updated);
    CHECK(Near(trained.checkpoint().har_beta[0], 1));
    CHECK(Near(trained.checkpoint().har_beta[1], 2));
    CHECK(trained.TrainKalmanHyperparameters() == te::LearnStatus::Insufficient);
    CHECK(trained.TrainSmile() == te::LearnStatus::Unsupported);
    CHECK(trained.TrainStrategyParameters() == te::LearnStatus::Unsupported);
    CHECK(Near(trained.config().process_var, te::kVolProcessVar));
    CHECK(Near(trained.config().threshold_multiplier, 2));

    auto future = Line(1, 3);
    te::HarRow late;
    late.time = 50;
    late.target = 50;
    late.features = {0};
    future.push_back(late);
    te::StrategyMemory causal(TrainConfig());
    Touch(causal, 10);
    CHECK(causal.RefitHar(future, 10) == te::LearnStatus::Updated);
    CHECK(Near(causal.checkpoint().har_beta[0], 1));
    CHECK(Near(causal.checkpoint().har_beta[1], 2));
    CHECK(causal.RefitHar(future, 50) == te::LearnStatus::Rejected);
    CHECK(Near(causal.checkpoint().har_beta[0], 1));

    te::StrategyConfig adaptive = TrainConfig();
    adaptive.mode = te::StrategyMode::Adaptive;
    adaptive.adaptation.learning_rate = 1;
    adaptive.adaptation.max_relative_parameter_change = 0.05;
    te::StrategyMemory capped(adaptive);
    te::ModelCheckpoint start;
    start.har_ready = true;
    start.har_beta = {1, 2};
    capped.InstallCheckpoint(start);
    Touch(capped, 10);
    CHECK(capped.RefitHar(Line(5, 11), 10) == te::LearnStatus::Updated);
    CHECK(Near(capped.checkpoint().har_beta[0], 1.05));
    CHECK(Near(capped.checkpoint().har_beta[1], 2.1));
    CHECK(std::abs(2.1 - 2.0) / 2.0 <= 0.05 + 1e-12);

    adaptive.adaptation.learning_rate = 0.01;
    adaptive.adaptation.max_relative_parameter_change = 0.5;
    te::StrategyMemory slow(adaptive);
    slow.InstallCheckpoint(start);
    Touch(slow, 10);
    CHECK(slow.RefitHar(Line(5, 11), 10) == te::LearnStatus::Updated);
    CHECK(Near(slow.checkpoint().har_beta[1], 2.04));
}

void TestDeterministicAndNewSample() {
    auto run = [](const std::string& path) {
        te::StrategyMemory memory(TrainConfig());
        Touch(memory, 10);
        CHECK(memory.RefitHar(Line(1, 3), 10) == te::LearnStatus::Updated);
        CHECK(te::SaveModelCheckpoint(path, memory.checkpoint()) == te::StoreStatus::Ok);
        CHECK(memory.FlushDiagnostics(path + ".txt") == te::StoreStatus::Ok);
    };
    run("/tmp/te24-det-a.bin");
    run("/tmp/te24-det-b.bin");
    CHECK(ReadAll("/tmp/te24-det-a.bin") == ReadAll("/tmp/te24-det-b.bin"));
    CHECK(ReadAll("/tmp/te24-det-a.bin.txt") == ReadAll("/tmp/te24-det-b.bin.txt"));

    te::ModelCheckpoint model;
    CHECK(te::LoadModelCheckpoint("/tmp/te24-det-a.bin", model) == te::StoreStatus::Ok);
    te::StrategyConfig frozen = TrainConfig();
    frozen.mode = te::StrategyMode::Frozen;
    frozen.sample_id = "sample-b";
    te::StrategyMemory fresh(frozen);
    fresh.InstallCheckpoint(model);
    CHECK(Near(fresh.runtime().kalman_level, 0.20));
    CHECK(fresh.runtime().observation_count == 0);
    CHECK(fresh.runtime().positions.empty());
    Touch(fresh, 3);
    CHECK(fresh.runtime().kalman_level != 0.20);
    CHECK(Near(fresh.checkpoint().har_beta[0], 1));
    CHECK(Near(fresh.checkpoint().har_beta[1], 2));
    CHECK(fresh.runtime().observation_count == 1);
}

te::StrategyConfig LearnConfig(te::StrategyMode mode) {
    te::StrategyConfig config = TrainConfig();
    config.mode = mode;
    config.train_interval_s = 1;
    config.process_var = 1e-3;
    config.process_var_min = 1e-6;
    config.process_var_max = 1e-3;
    config.kalman_level = 0.20;
    config.adaptation.learning_rate = 1;
    config.adaptation.max_relative_parameter_change = 0.1;
    config.ewma_half_life_min_s = config.ewma_half_life_s;
    config.ewma_half_life_max_s = config.ewma_half_life_s;
    return config;
}

void FeedFlatIv(te::StrategyMemory& memory) {
    for (int i = 0; i < 6; ++i) {
        te::MarketTick tick;
        tick.time = i;
        tick.has_iv = true;
        tick.iv_mid = 0.20;
        tick.iv_width = 0.01;
        tick.has_return = true;
        tick.log_return = 0.01;
        CHECK(memory.OnMarket(tick));
    }
}

void TestKalmanAndFrozen() {
    te::StrategyMemory trained(LearnConfig(te::StrategyMode::Train));
    const double threshold = trained.config().threshold_multiplier;
    FeedFlatIv(trained);
    CHECK(Near(trained.config().process_var, 1e-6));
    CHECK(Near(trained.config().threshold_multiplier, threshold));
    trained.SetBookOpen(true);
    CHECK(trained.TrainStrategyParameters() == te::LearnStatus::Unchanged);
    CHECK(Near(trained.config().threshold_multiplier, threshold));
    CHECK(trained.TrainSmile() == te::LearnStatus::Unsupported);

    te::StrategyMemory frozen(LearnConfig(te::StrategyMode::Frozen));
    FeedFlatIv(frozen);
    CHECK(Near(frozen.config().process_var, 1e-3));
    CHECK(frozen.runtime().ewma_ready);
    CHECK(frozen.runtime().observation_count == 6);

    te::StrategyConfig adaptive = LearnConfig(te::StrategyMode::Adaptive);
    adaptive.train_interval_s = 10;
    te::StrategyMemory clipped(adaptive);
    te::MarketTick first;
    first.time = 0;
    first.has_iv = true;
    first.iv_mid = 0.20;
    first.iv_width = 0.01;
    te::MarketTick second = first;
    second.time = 10;
    CHECK(clipped.OnMarket(first));
    CHECK(clipped.OnMarket(second));
    CHECK(Near(clipped.config().process_var, 9e-4, 1e-12));
    CHECK(std::abs(clipped.config().process_var - 1e-3) / 1e-3 <= 0.1 + 1e-9);
}

void TestRvAfterHorizon() {
    te::StrategyConfig config = LearnConfig(te::StrategyMode::Train);
    config.training.kalman_hyperparameters = false;
    config.forecast_horizon_s = 1;
    config.dump_dir = "/tmp/te25-dump";
    config.sample_id = "sample-a";
    te::StrategyMemory memory(config);
    const double squares[] = {0.0, 0.01, 0.03};
    for (int i = 1; i <= 3; ++i) {
        te::MarketTick tick;
        tick.time = i;
        tick.has_return = true;
        tick.log_return = std::sqrt(squares[i - 1]);
        CHECK(memory.OnMarket(tick));
    }
    CHECK(memory.completed_forecasts() == 2);
    CHECK(memory.checkpoint().har_ready);
    CHECK(Near(memory.checkpoint().har_beta[0], 0.01));
    CHECK(Near(memory.checkpoint().har_beta[1], 2));

    te::StrategyMemory early(config);
    for (int i = 1; i <= 2; ++i) {
        te::MarketTick tick;
        tick.time = i;
        tick.has_return = true;
        tick.log_return = std::sqrt(squares[i - 1]);
        CHECK(early.OnMarket(tick));
    }
    CHECK(early.completed_forecasts() == 1);
    CHECK(!early.checkpoint().har_ready);

    te::StrategyMemory again(config);
    for (int i = 1; i <= 3; ++i) {
        te::MarketTick tick;
        tick.time = i;
        tick.has_return = true;
        tick.log_return = std::sqrt(squares[i - 1]);
        CHECK(again.OnMarket(tick));
    }
    CHECK(Near(again.checkpoint().har_beta[0], memory.checkpoint().har_beta[0]));
    CHECK(Near(again.checkpoint().har_beta[1], memory.checkpoint().har_beta[1]));

    te::TapeFill buy;
    buy.time = 4;
    buy.instrument = 3;
    buy.qty = 1;
    buy.price = 10;
    buy.fee = 0;
    const double q = memory.config().process_var;
    memory.NoteFill(buy);
    CHECK(Near(memory.config().process_var, q));
    CHECK(memory.runtime().positions.size() == 1);
    te::ClosedTradeNote trade;
    trade.open_time = 1;
    trade.close_time = 3;
    trade.net_pnl = 1.5;
    trade.expected_pnl = 2;
    trade.forecast_rv = 0.4;
    trade.realized_rv = 0.33;
    trade.actual_cost = 0.2;
    trade.close_reason = 1;
    memory.NoteTrade(trade);

    CHECK(memory.FinishTrain() == te::StoreStatus::Ok);
    const std::string summary = ReadAll("/tmp/te25-dump/summary.txt");
    CHECK(summary.find("mode train") != std::string::npos);
    CHECK(summary.find("fills 1") != std::string::npos);
    CHECK(summary.find("closed_trades 1") != std::string::npos);
    CHECK(summary.find("closed_net ") != std::string::npos);
    CHECK(summary.find("no_closed_trades_cannot_judge_a_test") == std::string::npos);
    const std::string trades = ReadAll("/tmp/te25-dump/trades_train_0001.tsv");
    CHECK(trades.find("mode\ttrain") != std::string::npos);
    CHECK(trades.find("fill\t") != std::string::npos);
    CHECK(trades.find("trade\t") != std::string::npos);
    CHECK(std::filesystem::exists("/tmp/te25-dump/config.toml"));
    te::ModelCheckpoint saved;
    CHECK(te::LoadModelCheckpoint("/tmp/te25-dump/model.bin", saved) == te::StoreStatus::Ok);
    CHECK(saved.calibrated);
    CHECK(Near(saved.train_end_time, 3));
    CHECK(saved.har_ready);
    te::StrategyConfig frozen = config;
    frozen.mode = te::StrategyMode::Frozen;
    frozen.sample_id = "sample-b";
    te::StrategyMemory loaded(frozen);
    loaded.InstallCheckpoint(saved);
    CHECK(loaded.runtime().positions.empty());
    CHECK(loaded.runtime().orders.empty());
    CHECK(Near(loaded.checkpoint().har_beta[0], 0.01));
    CHECK(Near(loaded.config().threshold_multiplier, config.threshold_multiplier));
    te::MarketTick later;
    later.time = 1;
    later.has_iv = true;
    later.iv_mid = 0.25;
    later.iv_width = 0.01;
    CHECK(loaded.OnMarket(later));
    CHECK(loaded.runtime().kalman_level != frozen.kalman_level);
    CHECK(Near(loaded.checkpoint().har_beta[1], 2));
}

void TestDumpBatches() {
    te::StrategyConfig config = TrainConfig();
    config.dump_dir = "/tmp/te25-batch";
    config.dump_batch_trades = 2;
    config.sample_id = "batch";
    std::filesystem::remove_all(config.dump_dir);
    te::StrategyMemory memory(config);
    auto note = [&](double open, double net) {
        te::ClosedTradeNote trade;
        trade.open_time = open;
        trade.close_time = open + 1;
        trade.net_pnl = net;
        memory.NoteTrade(trade);
    };
    note(1, 1);
    CHECK(!std::filesystem::exists(config.dump_dir + "/trades_train_0001.tsv"));
    note(3, -0.5);
    CHECK(std::filesystem::exists(config.dump_dir + "/trades_train_0001.tsv"));
    const std::string first = ReadAll(config.dump_dir + "/trades_train_0001.tsv");
    CHECK(first.find("mode\ttrain") != std::string::npos);
    note(5, 0.25);
    CHECK(!std::filesystem::exists(config.dump_dir + "/trades_train_0002.tsv"));
    CHECK(memory.FinishTrain() == te::StoreStatus::Ok);
    CHECK(std::filesystem::exists(config.dump_dir + "/trades_train_0002.tsv"));
    const std::string summary = ReadAll(config.dump_dir + "/summary.txt");
    CHECK(summary.find("closed_trades 3") != std::string::npos);
    CHECK(summary.find("mode train") != std::string::npos);
    CHECK(std::filesystem::exists(config.dump_dir + "/model.bin"));
    CHECK(ReadAll(config.dump_dir + "/config.toml").find("mode = \"train\"") != std::string::npos);
}

void TestFillPnl() {
    te::StrategyMemory memory(TrainConfig());
    te::TapeFill buy;
    buy.time = 1;
    buy.instrument = 1;
    buy.qty = 2;
    buy.price = 10;
    buy.fee = 0.1;
    te::TapeFill sell = buy;
    sell.time = 2;
    sell.qty = -2;
    sell.price = 12;
    memory.NoteFill(buy);
    memory.NoteFill(sell);
    CHECK(Near(memory.runtime().realized_pnl, 3.8));
    CHECK(Near(memory.runtime().realized_pnl, Replay(memory.fills())));
    CHECK(std::abs(memory.runtime().positions[0].qty) < 1e-9);

    te::ClosedTradeNote trade;
    trade.open_time = 1;
    trade.close_time = 2;
    trade.expected_pnl = 12;
    trade.conservative_pnl = 9;
    trade.forecast_rv = 0.40;
    trade.realized_rv = 0.33;
    trade.break_even_rv = 0.30;
    trade.entry.iv = 0.20;
    trade.exit_greeks.iv = 0.25;
    trade.entry.delta = 0.5;
    trade.exit_greeks.delta = 0.4;
    trade.hedge_threshold = 2;
    trade.hedge_count = 3;
    trade.expected_cost = 1.5;
    trade.actual_cost = 0.2;
    trade.open_reason = 1;
    trade.close_reason = 2;
    trade.net_pnl = 3.8;
    memory.NoteTrade(trade);
    CHECK(memory.FlushDiagnostics("/tmp/te24-pnl.txt") == te::StoreStatus::Ok);
    const std::string text = ReadAll("/tmp/te24-pnl.txt");
    CHECK(text.find("sample-a") != std::string::npos);
    CHECK(text.find("realized ") != std::string::npos);
    CHECK(text.find("trade ") != std::string::npos);
}

}  // namespace

int main() {
    TestYamlAndRoundTrip();
    TestFrozenUpdatesStateOnly();
    TestTrainAndAdaptive();
    TestDeterministicAndNewSample();
    TestFillPnl();
    TestKalmanAndFrozen();
    TestRvAfterHorizon();
    TestDumpBatches();
    if (g_failures != 0) {
        std::cerr << g_failures << " check(s) failed\n";
        return 1;
    }
    std::cout << "ok\n";
    return 0;
}
