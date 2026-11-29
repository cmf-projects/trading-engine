#pragma once

// Three run modes share one event path. TRAIN may replace a coefficient when a
// fit already exists. FROZEN loads those coefficients and does not write them.
// ADAPTIVE takes a clipped step toward the same fit. Kalman level, EWMA
// variance, the RV forecast inputs and the greeks keep updating in every mode:
// that is state, not a trained weight.
//
// A parameter with no fit is left alone. Flags do not invent one.
// Save, load and the diagnostic dump are explicit. A book tick does not write
// a file. Rows later than the market clock are not part of a fit.

#include "strategy/filter.hpp"
#include "strategy/realized_vol.hpp"

#include <cstdint>
#include <string>
#include <vector>

namespace te {

inline constexpr int kStrategyStoreVersion = 1;
inline constexpr char kStrategyStoreMagic[4] = {'T', 'E', '2', '4'};

enum class StrategyMode : std::uint8_t { Train, Frozen, Adaptive };

enum class StoreKind : std::uint32_t { Config = 1, Checkpoint = 2, Runtime = 3 };

enum class StoreStatus : std::uint8_t { Ok, Io, BadMagic, BadVersion, BadKind, BadPayload };

enum class LearnStatus : std::uint8_t { Unchanged, Updated, Unsupported, Rejected, Insufficient };

struct TrainingSwitches {
    bool kalman_hyperparameters = false;
    bool rv_model = false;
    bool smile_model = false;
    bool strategy_parameters = false;
};

struct AdaptationLimits {
    // Fraction of the gap between the current coefficient and the new fit.
    double learning_rate = 0.001;
    // Largest |step| / |current| accepted in one ADAPTIVE update.
    double max_relative_parameter_change = 0.05;
};

// Hyperparameters. Not the Kalman level and not the HAR betas.
struct StrategyConfig {
    StrategyMode mode = StrategyMode::Frozen;
    std::string strategy_version = "research-24";
    std::string sample_id;
    TrainingSwitches training;
    AdaptationLimits adaptation;
    bool load_checkpoint = false;
    bool save_checkpoint = false;
    std::string checkpoint_path;
    bool restore_runtime = false;
    bool warmup = true;
    bool dump_trades = false;
    bool dump_parameters = false;
    bool dump_trade_analytics = false;
    double process_var = kVolProcessVar;
    double kalman_level = 0.20;
    double ewma_half_life_s = 60;
    double ewma_interval_s = 1;
    double threshold_multiplier = 0;
};

// Trained coefficients. HAR betas are the only ones a fit produces today.
struct ModelCheckpoint {
    int model_version = kVolModelVersion;
    std::vector<double> har_beta;
    bool har_ready = false;
};

struct RuntimePosition {
    int instrument = 0;
    double qty = 0;
    double avg = 0;
    double realized = 0;
};

struct RuntimeOrder {
    std::uint64_t id = 0;
    int instrument = 0;
    int sign = 0;
    std::uint64_t leaves = 0;
    double price = 0;
    bool option = true;
};

// Kalman (x, P), EWMA variance, positions and live orders.
struct RuntimeState {
    double kalman_level = 0;
    double kalman_variance = 0;
    double ewma_variance = 0;
    double ewma_warmup_sum = 0;
    int ewma_count = 0;
    bool ewma_ready = false;
    double last_time = 0;
    int observation_count = 0;
    double realized_pnl = 0;
    double fees = 0;
    std::vector<RuntimePosition> positions;
    std::vector<RuntimeOrder> orders;
};

struct MarketTick {
    double time = 0;
    double iv_mid = 0;
    double iv_width = 0;
    bool has_iv = false;
    double log_return = 0;
    bool has_return = false;
};

struct HarRow {
    double time = 0;
    double target = 0;
    std::vector<double> features;
};

struct TapeFill {
    double time = 0;
    int instrument = 0;
    double qty = 0;
    double price = 0;
    double fee = 0;
    bool option = true;
};

struct TradeGreeks {
    double iv = 0;
    double delta = 0;
    double gamma = 0;
    double vega = 0;
    double theta = 0;
};

// Supplied by the book when a trade ends. The dump stores it. It does not trade.
struct ClosedTradeNote {
    double open_time = 0;
    double close_time = 0;
    double expected_pnl = 0;
    double conservative_pnl = 0;
    double forecast_rv = 0;
    double realized_rv = 0;
    double break_even_rv = 0;
    TradeGreeks entry;
    TradeGreeks exit_greeks;
    double hedge_threshold = 0;
    int hedge_count = 0;
    double expected_cost = 0;
    double actual_cost = 0;
    int open_reason = 0;
    int close_reason = 0;
    double net_pnl = 0;
};

struct ParameterChange {
    double time = 0;
    int index = 0;
    double previous = 0;
    double next = 0;
};

// One step toward `proposed`, limited by the learning rate and the relative cap.
[[nodiscard]] double AdaptCoefficient(double current, double proposed, const AdaptationLimits& limits);

[[nodiscard]] StoreStatus SaveStrategyConfig(const std::string& path, const StrategyConfig& config);
[[nodiscard]] StoreStatus LoadStrategyConfig(const std::string& path, StrategyConfig& config);
[[nodiscard]] StoreStatus SaveModelCheckpoint(const std::string& path, const ModelCheckpoint& model);
[[nodiscard]] StoreStatus LoadModelCheckpoint(const std::string& path, ModelCheckpoint& model);
[[nodiscard]] StoreStatus SaveRuntimeState(const std::string& path, const RuntimeState& state);
[[nodiscard]] StoreStatus LoadRuntimeState(const std::string& path, RuntimeState& state);

// Reads [strategy] from an engine TOML file. Unknown keys and a bad mode fail.
// Feed keys in the same file are ignored.
[[nodiscard]] StoreStatus LoadStrategyToml(const std::string& path, StrategyConfig& config);

class StrategyMemory {
public:
    explicit StrategyMemory(StrategyConfig config);

    [[nodiscard]] const StrategyConfig& config() const noexcept { return config_; }
    [[nodiscard]] const ModelCheckpoint& checkpoint() const noexcept { return model_; }
    [[nodiscard]] const RuntimeState& runtime() const noexcept { return runtime_; }
    [[nodiscard]] const std::vector<ParameterChange>& parameter_history() const noexcept { return history_; }
    [[nodiscard]] const std::vector<TapeFill>& fills() const noexcept { return fills_; }
    [[nodiscard]] const std::vector<ClosedTradeNote>& trades() const noexcept { return trades_; }

    void InstallCheckpoint(ModelCheckpoint model);
    void InstallRuntime(RuntimeState state);

    // Market clock. Updates the Kalman level and the EWMA variance. Does not write.
    bool OnMarket(const MarketTick& tick);

    // HAR only. Other Train* calls report that no fit exists and change nothing.
    [[nodiscard]] LearnStatus RefitHar(const std::vector<HarRow>& rows, double now);
    [[nodiscard]] LearnStatus TrainKalmanHyperparameters();
    [[nodiscard]] LearnStatus TrainSmile();
    [[nodiscard]] LearnStatus TrainStrategyParameters();

    void NoteOrder(const RuntimeOrder& order);
    void NoteCancel(std::uint64_t id);
    void NoteFill(const TapeFill& fill);
    void NoteTrade(const ClosedTradeNote& trade);

    // One file, after the run or after a trade. Not from OnMarket.
    [[nodiscard]] StoreStatus FlushDiagnostics(const std::string& path) const;

private:
    void CaptureStart();
    void PublishFilter();
    [[nodiscard]] bool AllowWrite() const noexcept;

    StrategyConfig config_;
    ModelCheckpoint model_;
    RuntimeState runtime_;
    VolFilter filter_;
    EwmaVolatility ewma_;
    std::vector<ParameterChange> history_;
    std::vector<RuntimeOrder> journal_orders_;
    std::vector<TapeFill> fills_;
    std::vector<ClosedTradeNote> trades_;
    StrategyConfig initial_config_;
    std::vector<double> initial_beta_;
    bool captured_ = false;
    bool clock_ = false;
};

}  // namespace te
