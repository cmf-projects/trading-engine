#include "strategy/gamma_scalping/strategy_state.hpp"

#include "log/log.hpp"
#include "strategy/gamma_scalping/numeric.hpp"

#include <toml++/toml.hpp>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <iterator>
#include <limits>
#include <sstream>
#include <utility>

namespace te {
namespace {

constexpr const char* kModeNames[] = {"train", "frozen", "adaptive"};

[[nodiscard]] const char* ModeName(StrategyMode mode) {
    const auto index = static_cast<std::size_t>(mode);
    return index < std::size(kModeNames) ? kModeNames[index] : "frozen";
}

[[nodiscard]] bool ParseMode(const std::string& value, StrategyMode& mode) {
    for (std::size_t i = 0; i < std::size(kModeNames); ++i) {
        if (value == kModeNames[i]) {
            mode = static_cast<StrategyMode>(i);
            return true;
        }
    }
    return false;
}

// Store payload. Integers are little-endian, a double is its IEEE-754 bytes,
// a bool is one byte, a string is a u32 size and the bytes.
struct Writer {
    std::string bytes;

    bool operator()(std::uint32_t value) {
        for (int shift = 0; shift < 32; shift += 8) {
            bytes.push_back(static_cast<char>(value >> shift));
        }
        return true;
    }
    bool operator()(std::uint64_t value) {
        return (*this)(static_cast<std::uint32_t>(value)) && (*this)(static_cast<std::uint32_t>(value >> 32));
    }
    bool operator()(int value) { return (*this)(static_cast<std::uint32_t>(value)); }
    bool operator()(double value) {
        static_assert(sizeof(double) == 8, "IEEE-754 double");
        bytes.append(reinterpret_cast<const char*>(&value), 8);
        return true;
    }
    bool operator()(bool value) {
        bytes.push_back(value ? 1 : 0);
        return true;
    }
    bool operator()(const std::string& value) {
        (*this)(static_cast<std::uint32_t>(value.size()));
        bytes += value;
        return true;
    }
};

// The same fields back. False on a short payload, a non-finite double, a bool
// that is not 0 or 1, or a string above one megabyte.
struct Reader {
    std::string bytes;
    std::size_t at = 0;

    [[nodiscard]] bool done() const noexcept { return at == bytes.size(); }
    bool Raw(void* out, std::size_t size) {
        if (bytes.size() - at < size) {
            return false;
        }
        std::memcpy(out, bytes.data() + at, size);
        at += size;
        return true;
    }
    bool operator()(std::uint32_t& value) {
        unsigned char raw[4];
        if (!Raw(raw, 4)) {
            return false;
        }
        value = static_cast<std::uint32_t>(raw[0]) | (static_cast<std::uint32_t>(raw[1]) << 8) |
                (static_cast<std::uint32_t>(raw[2]) << 16) | (static_cast<std::uint32_t>(raw[3]) << 24);
        return true;
    }
    bool operator()(std::uint64_t& value) {
        std::uint32_t low = 0;
        std::uint32_t high = 0;
        if (!(*this)(low) || !(*this)(high)) {
            return false;
        }
        value = static_cast<std::uint64_t>(low) | (static_cast<std::uint64_t>(high) << 32);
        return true;
    }
    bool operator()(int& value) {
        std::uint32_t raw = 0;
        if (!(*this)(raw)) {
            return false;
        }
        value = static_cast<int>(raw);
        return true;
    }
    bool operator()(double& value) { return Raw(&value, 8) && Finite(value); }
    bool operator()(bool& value) {
        char byte = 0;
        if (!Raw(&byte, 1) || (byte != 0 && byte != 1)) {
            return false;
        }
        value = byte == 1;
        return true;
    }
    bool operator()(std::string& value) {
        std::uint32_t size = 0;
        if (!(*this)(size) || size > 1'000'000) {
            return false;
        }
        value.assign(size, '\0');
        return Raw(value.data(), size);
    }
};

// A counted list: u32 size, then every item. A load rejects a size above cap.
template <typename T>
bool List(Writer& io, const std::vector<T>& items, std::uint32_t, auto item) {
    io(static_cast<std::uint32_t>(items.size()));
    for (const T& value : items) {
        item(io, value);
    }
    return true;
}

template <typename T>
bool List(Reader& io, std::vector<T>& items, std::uint32_t cap, auto item) {
    std::uint32_t count = 0;
    if (!io(count) || count > cap) {
        return false;
    }
    items.resize(count);
    return std::ranges::all_of(items, [&](T& value) { return item(io, value); });
}

// Field lists. One list drives both the save and the load of a struct, so the
// two cannot drift apart. The order is the file format.
bool ConfigFields(auto& io, auto& c) {
    return io(c.training.kalman_hyperparameters) && io(c.training.rv_model) && io(c.training.smile_model) &&
           io(c.training.strategy_parameters) && io(c.adaptation.learning_rate) &&
           io(c.adaptation.max_relative_parameter_change) && io(c.load_checkpoint) && io(c.save_checkpoint) &&
           io(c.restore_runtime) && io(c.warmup) && io(c.dump_trades) && io(c.dump_parameters) &&
           io(c.dump_trade_analytics) && io(c.process_var) && io(c.process_var_min) && io(c.process_var_max) &&
           io(c.kalman_level) && io(c.ewma_half_life_s) && io(c.ewma_half_life_min_s) && io(c.ewma_half_life_max_s) &&
           io(c.ewma_interval_s) && io(c.train_interval_s) && io(c.forecast_horizon_s) && io(c.threshold_multiplier) &&
           io(c.holding_horizon_s) && io(c.forecast_haircut) && io(c.entry_edge) && io(c.exit_edge) &&
           io(c.strategy_version) && io(c.sample_id) && io(c.checkpoint_path) && io(c.dump_dir) &&
           io(c.dump_batch_trades);
}

bool ModelHead(auto& io, auto& m) {
    return io(m.model_version) && io(m.har_ready) &&
           List(io, m.har_beta, 10'000, [](auto& f, auto& beta) { return f(beta); });
}

// Written by FinishTrain or a training step. An older checkpoint ends after the betas.
bool ModelTail(auto& io, auto& m) {
    return io(m.calibrated) && io(m.process_var) && io(m.ewma_half_life_s) && io(m.threshold_multiplier) &&
           io(m.holding_horizon_s) && io(m.forecast_haircut) && io(m.entry_edge) && io(m.exit_edge) &&
           io(m.train_end_time) && io(m.kalman_nll) && io(m.rv_mse) && io(m.train_updates);
}

bool RuntimeFields(auto& io, auto& s) {
    return io(s.kalman_level) && io(s.kalman_variance) && io(s.ewma_variance) && io(s.ewma_warmup_sum) &&
           io(s.ewma_count) && io(s.ewma_ready) && io(s.last_time) && io(s.observation_count) && io(s.realized_pnl) &&
           io(s.fees) &&
           List(io, s.positions, 100'000,
                [](auto& f, auto& p) { return f(p.instrument) && f(p.qty) && f(p.avg) && f(p.realized); }) &&
           List(io, s.orders, 100'000, [](auto& f, auto& o) {
               return f(o.id) && f(o.instrument) && f(o.sign) && f(o.leaves) && f(o.price) && f(o.option);
           });
}

// File: magic, then version, kind and payload size as u32, then the payload.
[[nodiscard]] StoreStatus WriteFile(const std::string& path, StoreKind kind, const Writer& payload) {
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    if (!out) {
        return StoreStatus::Io;
    }
    Writer head;
    head(static_cast<std::uint32_t>(kStrategyStoreVersion));
    head(static_cast<std::uint32_t>(kind));
    head(static_cast<std::uint32_t>(payload.bytes.size()));
    out.write(kStrategyStoreMagic, 4);
    out.write(head.bytes.data(), static_cast<std::streamsize>(head.bytes.size()));
    out.write(payload.bytes.data(), static_cast<std::streamsize>(payload.bytes.size()));
    return out ? StoreStatus::Ok : StoreStatus::Io;
}

// Reads one stored struct. fields fills a fresh value. The target is replaced
// only when the whole file is valid and nothing follows the payload.
template <typename T>
[[nodiscard]] StoreStatus ReadFile(const std::string& path, StoreKind kind, T& target, auto fields) {
    std::ifstream in(path, std::ios::binary);
    if (!in) {
        return StoreStatus::Io;
    }
    const auto read = [&in](char* data, std::size_t size) {
        in.read(data, static_cast<std::streamsize>(size));
        return static_cast<std::size_t>(in.gcount());
    };
    char magic[4];
    if (read(magic, 4) != 4 || std::memcmp(magic, kStrategyStoreMagic, 4) != 0) {
        return StoreStatus::BadMagic;
    }
    Reader head{std::string(12, '\0')};
    std::uint32_t version = 0;
    std::uint32_t stored_kind = 0;
    std::uint32_t nbytes = 0;
    if (read(head.bytes.data(), 12) != 12 || !head(version) || !head(stored_kind) || !head(nbytes)) {
        return StoreStatus::BadPayload;
    }
    if (version != static_cast<std::uint32_t>(kStrategyStoreVersion)) {
        return StoreStatus::BadVersion;
    }
    if (stored_kind != static_cast<std::uint32_t>(kind)) {
        return StoreStatus::BadKind;
    }
    char extra = 0;
    Reader payload;
    T loaded;
    if (nbytes > 50'000'000) {
        return StoreStatus::BadPayload;
    }
    payload.bytes.assign(nbytes, '\0');
    if ((nbytes > 0 && read(payload.bytes.data(), nbytes) != nbytes) || read(&extra, 1) == 1 ||
        !fields(payload, loaded) || !payload.done()) {
        return StoreStatus::BadPayload;
    }
    target = std::move(loaded);
    return StoreStatus::Ok;
}

// TOML. A missing key keeps the default. A key of another type fails.
template <typename T>
[[nodiscard]] bool Get(const toml::table& table, const char* key, T& value) {
    if (!table.contains(key)) {
        return true;
    }
    const auto parsed = table[key].template value<T>();
    if (parsed) {
        value = *parsed;
    }
    return parsed.has_value();
}

// A number may be written as an integer.
[[nodiscard]] bool Get(const toml::table& table, const char* key, double& value) {
    if (!table.contains(key)) {
        return true;
    }
    if (const auto parsed = table[key].value<double>()) {
        value = *parsed;
        return Finite(value);
    }
    if (const auto parsed = table[key].value<std::int64_t>()) {
        value = static_cast<double>(*parsed);
        return Finite(value);
    }
    return false;
}

[[nodiscard]] bool KnownKeys(const toml::table& table, std::initializer_list<const char*> names) {
    return std::ranges::all_of(table, [&](const auto& entry) {
        return std::ranges::any_of(names, [&](const char* name) { return entry.first == name; });
    });
}

template <typename T>
struct Key {
    const char* name;
    T* slot;
};

// Reads the listed keys of a child table, when the table exists. False on an
// unknown key or a key of another type.
template <typename... T>
[[nodiscard]] bool Section(const toml::table& parent, const char* name, Key<T>... keys) {
    const toml::table* table = parent.contains(name) ? parent[name].as_table() : nullptr;
    return table == nullptr || (KnownKeys(*table, {keys.name...}) && (Get(*table, keys.name, *keys.slot) && ...));
}

constexpr std::pair<const char*, double StrategyConfig::*> kTomlNumbers[] = {
    {"process_var", &StrategyConfig::process_var},
    {"process_var_min", &StrategyConfig::process_var_min},
    {"process_var_max", &StrategyConfig::process_var_max},
    {"kalman_level", &StrategyConfig::kalman_level},
    {"ewma_half_life_s", &StrategyConfig::ewma_half_life_s},
    {"ewma_half_life_min_s", &StrategyConfig::ewma_half_life_min_s},
    {"ewma_half_life_max_s", &StrategyConfig::ewma_half_life_max_s},
    {"ewma_interval_s", &StrategyConfig::ewma_interval_s},
    {"train_interval_s", &StrategyConfig::train_interval_s},
    {"forecast_horizon_s", &StrategyConfig::forecast_horizon_s},
    {"threshold_multiplier", &StrategyConfig::threshold_multiplier},
    {"holding_horizon_s", &StrategyConfig::holding_horizon_s},
    {"forecast_haircut", &StrategyConfig::forecast_haircut},
    {"entry_edge", &StrategyConfig::entry_edge},
    {"exit_edge", &StrategyConfig::exit_edge},
};

// The hyperparameters and policy numbers a checkpoint carries next to the betas.
void CopyPolicy(const auto& from, auto& to) {
    to.process_var = from.process_var;
    to.ewma_half_life_s = from.ewma_half_life_s;
    to.threshold_multiplier = from.threshold_multiplier;
    to.holding_horizon_s = from.holding_horizon_s;
    to.forecast_haircut = from.forecast_haircut;
    to.entry_edge = from.entry_edge;
    to.exit_edge = from.exit_edge;
}

// Log-spaced points over [lo, hi], then the current value pulled into the range.
[[nodiscard]] std::vector<double> LogGrid(double lo, double hi, int points, double current) {
    std::vector<double> grid;
    if (hi == lo) {
        grid.push_back(lo);
    } else {
        for (int i = 0; i < points; ++i) {
            const double t = static_cast<double>(i) / static_cast<double>(points - 1);
            grid.push_back(std::exp(std::log(lo) * (1.0 - t) + std::log(hi) * t));
        }
    }
    grid.push_back(std::min(hi, std::max(lo, current)));
    return grid;
}

// Where a fitted hyperparameter moves: to the fit in Train, one clipped step
// toward it otherwise. Kept inside [lo, hi].
[[nodiscard]] double NextValue(const StrategyConfig& config, double current, double fit, double lo, double hi) {
    const double next =
        config.mode == StrategyMode::Train ? fit : AdaptCoefficient(current, fit, config.adaptation);
    return next < lo ? lo : next > hi ? hi : next;
}

// Moves the stored HAR betas toward a fit, the same way. note(index, before,
// after) is called for every beta that changed. True when any did.
bool AdoptHar(ModelCheckpoint& model, const std::vector<double>& fit, const StrategyConfig& config, auto note) {
    const std::vector<double> previous = model.har_beta;
    if (config.mode == StrategyMode::Train) {
        model.har_beta = fit;
    } else {
        if (model.har_beta.size() != fit.size()) {
            model.har_beta.assign(fit.size(), 0.0);
        }
        for (std::size_t i = 0; i < fit.size(); ++i) {
            model.har_beta[i] = AdaptCoefficient(model.har_beta[i], fit[i], config.adaptation);
        }
    }
    model.har_ready = true;
    bool changed = false;
    for (std::size_t i = 0; i < model.har_beta.size(); ++i) {
        const double before = i < previous.size() ? previous[i] : 0.0;
        if (before != model.har_beta[i]) {
            changed = true;
            note(static_cast<int>(i), before, model.har_beta[i]);
        }
    }
    return changed;
}

}  // namespace

double AdaptCoefficient(double current, double proposed, const AdaptationLimits& limits) {
    if (!Finite(current, proposed) || !NonNeg(limits.learning_rate, limits.max_relative_parameter_change)) {
        return current;
    }
    const double raw = limits.learning_rate * (proposed - current);
    const double cap =
        limits.max_relative_parameter_change * (std::abs(current) > 0.0 ? std::abs(current) : std::abs(proposed));
    return raw > cap ? current + cap : raw < -cap ? current - cap : current + raw;
}

StoreStatus SaveStrategyConfig(const std::string& path, const StrategyConfig& config) {
    Writer out;
    out(static_cast<std::uint32_t>(config.mode));
    ConfigFields(out, config);
    return WriteFile(path, StoreKind::Config, out);
}

StoreStatus LoadStrategyConfig(const std::string& path, StrategyConfig& config) {
    return ReadFile(path, StoreKind::Config, config, [](Reader& in, StrategyConfig& loaded) {
        std::uint32_t mode = 0;
        if (!in(mode) || mode > static_cast<std::uint32_t>(StrategyMode::Adaptive)) {
            return false;
        }
        loaded.mode = static_cast<StrategyMode>(mode);
        return ConfigFields(in, loaded);
    });
}

StoreStatus SaveModelCheckpoint(const std::string& path, const ModelCheckpoint& model) {
    Writer out;
    ModelHead(out, model);
    ModelTail(out, model);
    return WriteFile(path, StoreKind::Checkpoint, out);
}

StoreStatus LoadModelCheckpoint(const std::string& path, ModelCheckpoint& model) {
    return ReadFile(path, StoreKind::Checkpoint, model, [](Reader& in, ModelCheckpoint& loaded) {
        return ModelHead(in, loaded) && (in.done() || ModelTail(in, loaded));
    });
}

StoreStatus SaveRuntimeState(const std::string& path, const RuntimeState& state) {
    Writer out;
    RuntimeFields(out, state);
    return WriteFile(path, StoreKind::Runtime, out);
}

StoreStatus LoadRuntimeState(const std::string& path, RuntimeState& state) {
    return ReadFile(path, StoreKind::Runtime, state,
                    [](Reader& in, RuntimeState& loaded) { return RuntimeFields(in, loaded); });
}

StoreStatus LoadStrategyToml(const std::string& path, StrategyConfig& config) {
    if (!std::filesystem::exists(path)) {
        return StoreStatus::Io;
    }
    toml::table root;
    try {
        root = toml::parse_file(path);
    } catch (const toml::parse_error&) {
        return StoreStatus::BadPayload;
    }
    const auto* strategy = root["strategy"].as_table();
    if (strategy == nullptr ||
        !KnownKeys(*strategy, {"mode", "version", "sample", "process_var", "process_var_min", "process_var_max",
                               "kalman_level", "ewma_half_life_s", "ewma_half_life_min_s", "ewma_half_life_max_s",
                               "ewma_interval_s", "train_interval_s", "forecast_horizon_s", "threshold_multiplier",
                               "holding_horizon_s", "forecast_haircut", "entry_edge", "exit_edge", "checkpoint",
                               "runtime", "training", "adaptation", "diagnostics", "dump"})) {
        return StoreStatus::BadPayload;
    }
    StrategyConfig loaded;
    const auto mode = (*strategy)["mode"].value<std::string>();
    if (!mode || !ParseMode(*mode, loaded.mode)) {
        return StoreStatus::BadPayload;
    }
    loaded.strategy_version = (*strategy)["version"].value<std::string>().value_or(loaded.strategy_version);
    loaded.sample_id = (*strategy)["sample"].value<std::string>().value_or(loaded.sample_id);
    for (const auto& [key, slot] : kTomlNumbers) {
        if (!Get(*strategy, key, loaded.*slot)) {
            return StoreStatus::BadPayload;
        }
    }
    std::int64_t batch = loaded.dump_batch_trades;
    TrainingSwitches& training = loaded.training;
    if (!Section(*strategy, "checkpoint", Key{"load", &loaded.checkpoint_path}, Key{"save", &loaded.save_checkpoint}) ||
        !Section(*strategy, "runtime", Key{"restore", &loaded.restore_runtime}, Key{"warmup", &loaded.warmup}) ||
        !Section(*strategy, "training", Key{"kalman_hyperparameters", &training.kalman_hyperparameters},
                 Key{"rv_model", &training.rv_model}, Key{"smile_model", &training.smile_model},
                 Key{"strategy_parameters", &training.strategy_parameters}) ||
        !Section(*strategy, "adaptation", Key{"learning_rate", &loaded.adaptation.learning_rate},
                 Key{"max_relative_parameter_change", &loaded.adaptation.max_relative_parameter_change}) ||
        !Section(*strategy, "dump", Key{"dir", &loaded.dump_dir}, Key{"batch_trades", &batch}) ||
        !Section(*strategy, "diagnostics", Key{"dump_trades", &loaded.dump_trades},
                 Key{"dump_parameters", &loaded.dump_parameters},
                 Key{"dump_trade_analytics", &loaded.dump_trade_analytics}) ||
        loaded.dump_dir.empty() || batch < 1) {
        return StoreStatus::BadPayload;
    }
    loaded.load_checkpoint = !loaded.checkpoint_path.empty();
    loaded.dump_batch_trades = static_cast<int>(batch);
    config = std::move(loaded);
    return StoreStatus::Ok;
}

StrategyMemory::StrategyMemory(StrategyConfig config) : config_(std::move(config)) {
    filter_.level = config_.kalman_level;
    filter_.variance = 0;
    filter_.process_var = config_.process_var;
    ewma_.Configure(config_.ewma_half_life_s, config_.ewma_interval_s, 1);
    PublishFilter();
}

void StrategyMemory::InstallCheckpoint(ModelCheckpoint model) {
    model_ = std::move(model);
    if (!model_.calibrated) {
        return;
    }
    CopyPolicy(model_, config_);
    filter_.process_var = model_.process_var;
    ewma_.Retune(config_.ewma_half_life_s, config_.ewma_interval_s);
}

void StrategyMemory::InstallRuntime(RuntimeState state) {
    runtime_ = std::move(state);
    filter_.level = runtime_.kalman_level;
    filter_.variance = runtime_.kalman_variance;
    filter_.process_var = config_.process_var;
    ewma_.Restore({runtime_.ewma_variance, runtime_.ewma_warmup_sum, runtime_.ewma_count, runtime_.ewma_ready});
    clock_ = runtime_.observation_count > 0;
}

void StrategyMemory::PublishFilter() {
    runtime_.kalman_level = filter_.level;
    runtime_.kalman_variance = filter_.variance;
    const EwmaVolatility::State ewma = ewma_.Snapshot();
    runtime_.ewma_variance = ewma.variance;
    runtime_.ewma_warmup_sum = ewma.warmup_sum;
    runtime_.ewma_count = ewma.count;
    runtime_.ewma_ready = ewma.ready;
}

void StrategyMemory::CaptureStart() {
    if (captured_) {
        return;
    }
    initial_config_ = config_;
    initial_beta_ = model_.har_beta;
    captured_ = true;
}

bool StrategyMemory::AllowWrite() const noexcept {
    return config_.mode != StrategyMode::Frozen && config_.training.rv_model;
}

bool StrategyMemory::OnMarket(const MarketTick& tick) {
    CaptureStart();
    if (!Finite(tick.time) || (clock_ && tick.time < runtime_.last_time)) {
        return false;
    }
    clock_ = true;
    runtime_.last_time = tick.time;
    ++runtime_.observation_count;
    if (tick.has_iv && Finite(tick.iv_mid) && Finite(tick.iv_width) && tick.iv_width >= 0.0) {
        ivs_.push_back(IvPoint{tick.time, tick.iv_mid, tick.iv_width});
        (void)UpdateVol(filter_, tick.iv_mid, tick.iv_width);
    }
    if (tick.has_return && Finite(tick.log_return)) {
        returns_.push_back(ReturnPoint{tick.time, tick.log_return});
        ewma_.Update(tick.log_return);
    }
    PublishFilter();
    TrackForecasts(tick.time);
    MaybeTrain(tick.time);
    return true;
}

double StrategyMemory::MeanSquare(double from_exclusive, double to_inclusive) const {
    double sum = 0;
    int count = 0;
    for (const ReturnPoint& point : returns_) {
        if (point.time > from_exclusive && point.time <= to_inclusive) {
            sum += point.value * point.value;
            ++count;
        }
    }
    return count == 0 ? std::numeric_limits<double>::quiet_NaN() : sum / static_cast<double>(count);
}

void StrategyMemory::TrackForecasts(double now) {
    const double horizon = config_.forecast_horizon_s;
    if (!(horizon > 0.0)) {
        return;
    }
    for (RvWindow& window : windows_) {
        if (window.closed || window.end > now) {
            continue;
        }
        window.closed = true;
        window.target = MeanSquare(window.start, window.end);
        window.feature = MeanSquare(window.start - horizon, window.start);
        window.usable = Finite(window.target) && Finite(window.feature);
        if (window.usable) {
            ++completed_forecasts_;
        }
    }
    if (returns_.empty()) {
        return;
    }
    if (windows_.empty() || now >= windows_.back().start + horizon) {
        windows_.push_back(RvWindow{now, now + horizon, false, false, 0, 0});
    }
}

void StrategyMemory::Remember(const char* name, int index, double before, double next, double now) {
    history_.push_back(ParameterChange{now, index, before, next, name});
    LOG_INFO("strategy learn {}[{}] {} -> {} t={}", name, index, before, next, now);
}

void StrategyMemory::MaybeTrain(double now) {
    if (!(config_.train_interval_s > 0.0) || (trained_ && now < last_train_time_ + config_.train_interval_s)) {
        return;
    }
    trained_ = true;
    last_train_time_ = now;
    (void)TrainKalmanHyperparameters();
    (void)FitCompletedForecasts(now);
}

LearnStatus StrategyMemory::RefitHar(const std::vector<HarRow>& rows, double now) {
    CaptureStart();
    if (!AllowWrite()) {
        return LearnStatus::Unchanged;
    }
    if (!Finite(now) || (clock_ && now > runtime_.last_time)) {
        return LearnStatus::Rejected;
    }
    const double cutoff = clock_ ? std::min(now, runtime_.last_time) : now;
    const int features = rows.empty() ? 0 : static_cast<int>(rows.front().features.size());
    if (features < 1) {
        return LearnStatus::Insufficient;
    }
    std::vector<double> target;
    std::vector<double> design;
    for (const HarRow& row : rows) {
        if (!Finite(row.time) || row.time > cutoff || static_cast<int>(row.features.size()) != features) {
            continue;
        }
        target.push_back(row.target);
        design.insert(design.end(), row.features.begin(), row.features.end());
    }
    const std::optional<HarModel> fit = FitHar(target, design, static_cast<int>(target.size()), features);
    if (!fit) {
        return LearnStatus::Insufficient;
    }
    const std::size_t size_before = model_.har_beta.size();
    const bool moved = AdoptHar(model_, fit->beta, config_, [&](int index, double before, double after) {
        Remember("har_beta", index, before, after, cutoff);
    });
    return moved || size_before != model_.har_beta.size() ? LearnStatus::Updated : LearnStatus::Unchanged;
}

LearnStatus StrategyMemory::TrainKalmanHyperparameters() {
    CaptureStart();
    if (config_.mode == StrategyMode::Frozen || !config_.training.kalman_hyperparameters) {
        return LearnStatus::Unchanged;
    }
    if (ivs_.size() < 2 || !(config_.process_var_min > 0.0) || !(config_.process_var_max >= config_.process_var_min)) {
        return LearnStatus::Insufficient;
    }
    const double lo = config_.process_var_min;
    const double hi = config_.process_var_max;
    const std::vector<double> grid = LogGrid(lo, hi, 11, config_.process_var);
    double best_q = grid.back();
    double best_nll = std::numeric_limits<double>::infinity();
    for (const double q : grid) {
        VolFilter replay;
        replay.level = config_.kalman_level;
        replay.variance = 0;
        replay.process_var = q;
        double nll = 0;
        int used = 0;
        for (const IvPoint& point : ivs_) {
            if (point.time > runtime_.last_time) {
                break;
            }
            const double predicted = replay.variance + q;
            const double half = point.width * 0.5;
            const double innovation_var = predicted + half * half;
            if (!(innovation_var > 0.0)) {
                continue;
            }
            const double innovation = point.mid - replay.level;
            nll += 0.5 * (std::log(innovation_var) + innovation * innovation / innovation_var);
            (void)UpdateVol(replay, point.mid, point.width);
            ++used;
        }
        if (used >= 2 && nll < best_nll) {
            best_nll = nll;
            best_q = q;
        }
    }
    if (!Finite(best_nll)) {
        return LearnStatus::Insufficient;
    }
    kalman_nll_ = best_nll;
    const double next = NextValue(config_, config_.process_var, best_q, lo, hi);
    if (next == config_.process_var) {
        return LearnStatus::Unchanged;
    }
    Remember("process_var", 0, config_.process_var, next, runtime_.last_time);
    config_.process_var = next;
    filter_.process_var = next;
    model_.process_var = next;
    model_.calibrated = true;
    ++train_updates_;
    return LearnStatus::Updated;
}

LearnStatus StrategyMemory::FitCompletedForecasts(double now) {
    if (config_.mode == StrategyMode::Frozen || !config_.training.rv_model) {
        return LearnStatus::Unchanged;
    }
    std::vector<double> target;
    std::vector<double> design;
    for (const RvWindow& window : windows_) {
        if (!window.usable || window.end > now) {
            continue;
        }
        target.push_back(window.target);
        design.push_back(window.feature);
    }
    LearnStatus status = LearnStatus::Unchanged;
    if (target.size() >= 2) {
        const std::optional<HarModel> fit = FitHar(target, design, static_cast<int>(target.size()), 1);
        if (fit) {
            double sse = 0;
            for (std::size_t i = 0; i < target.size(); ++i) {
                const double pred = fit->beta[0] + fit->beta[1] * design[i];
                const double error = pred - target[i];
                sse += error * error;
            }
            rv_mse_ = sse / static_cast<double>(target.size());
            model_.calibrated = true;
            if (AdoptHar(model_, fit->beta, config_, [&](int index, double before, double after) {
                    Remember("har_beta", index, before, after, now);
                })) {
                status = LearnStatus::Updated;
            }
        }
    }
    const double lo = config_.ewma_half_life_min_s;
    const double hi = config_.ewma_half_life_max_s;
    if (completed_forecasts_ >= 2 && lo > 0.0 && hi > lo) {
        const std::vector<double> grid = LogGrid(lo, hi, 9, config_.ewma_half_life_s);
        double best_h = config_.ewma_half_life_s;
        double best_mse = std::numeric_limits<double>::infinity();
        for (const double half_life : grid) {
            EwmaVolatility replay;
            replay.Configure(half_life, config_.ewma_interval_s, 1);
            std::size_t cursor = 0;
            double sse = 0;
            int scored = 0;
            for (const RvWindow& window : windows_) {
                if (!window.usable || window.end > now) {
                    continue;
                }
                while (cursor < returns_.size() && returns_[cursor].time <= window.start) {
                    replay.Update(returns_[cursor].value);
                    ++cursor;
                }
                const std::optional<double> predicted = replay.annualized_variance(kSecondsPerYear);
                if (!predicted) {
                    continue;
                }
                const double scale = config_.ewma_interval_s > 0.0 ? kSecondsPerYear / config_.ewma_interval_s : 1.0;
                const double realized = window.target * scale;
                const double error = *predicted - realized;
                sse += error * error;
                ++scored;
            }
            if (scored >= 2 && sse < best_mse) {
                best_mse = sse;
                best_h = half_life;
            }
        }
        if (Finite(best_mse)) {
            const double next = NextValue(config_, config_.ewma_half_life_s, best_h, lo, hi);
            if (next != config_.ewma_half_life_s) {
                Remember("ewma_half_life", 0, config_.ewma_half_life_s, next, now);
                config_.ewma_half_life_s = next;
                model_.ewma_half_life_s = next;
                model_.calibrated = true;
                ewma_.Retune(next, config_.ewma_interval_s);
                status = LearnStatus::Updated;
            }
        }
    }
    if (status == LearnStatus::Updated) {
        ++train_updates_;
    }
    return status == LearnStatus::Updated ? status : (target.size() >= 2 ? status : LearnStatus::Insufficient);
}

LearnStatus StrategyMemory::TrainSmile() {
    CaptureStart();
    if (config_.mode == StrategyMode::Frozen || !config_.training.smile_model) {
        return LearnStatus::Unchanged;
    }
    return LearnStatus::Unsupported;
}

LearnStatus StrategyMemory::TrainStrategyParameters() {
    CaptureStart();
    if (book_open_ || config_.mode == StrategyMode::Frozen || !config_.training.strategy_parameters) {
        return LearnStatus::Unchanged;
    }
    // A fill is the execution of the orders that were sent. It is not the result
    // of a hedge multiplier, horizon or threshold that was never sent.
    return LearnStatus::Unsupported;
}

StoreStatus StrategyMemory::FlushDump(bool final_pass) {
    const std::string dir = config_.dump_dir.empty() ? "dump" : config_.dump_dir;
    std::error_code error;
    std::filesystem::create_directories(dir, error);
    if (error) {
        return StoreStatus::Io;
    }
    CopyPolicy(config_, model_);
    model_.train_end_time = runtime_.last_time;
    model_.kalman_nll = kalman_nll_;
    model_.rv_mse = rv_mse_;
    model_.train_updates = train_updates_;
    model_.calibrated = true;
    model_.model_version = kVolModelVersion;
    if (SaveModelCheckpoint(dir + "/model.bin", model_) != StoreStatus::Ok) {
        return StoreStatus::Io;
    }
    // Text file where a double keeps every digit.
    const auto open = [](const std::string& path) {
        std::ofstream out(path, std::ios::trunc);
        out.precision(std::numeric_limits<double>::max_digits10);
        return out;
    };
    const char* mode = ModeName(config_.mode);
    {
        std::ofstream config_out = open(dir + "/config.toml");
        if (!config_out) {
            return StoreStatus::Io;
        }
        config_out << "mode = \"" << mode << "\"\nversion = \"" << config_.strategy_version << "\"\nsample = \""
                   << config_.sample_id << "\"\nprocess_var = " << config_.process_var
                   << "\newma_half_life_s = " << config_.ewma_half_life_s
                   << "\nthreshold_multiplier = " << config_.threshold_multiplier
                   << "\nholding_horizon_s = " << config_.holding_horizon_s
                   << "\nforecast_haircut = " << config_.forecast_haircut << "\nentry_edge = " << config_.entry_edge
                   << "\nexit_edge = " << config_.exit_edge << "\ntrain_interval_s = " << config_.train_interval_s
                   << "\nforecast_horizon_s = " << config_.forecast_horizon_s << "\n[dump]\ndir = \"" << dir
                   << "\"\nbatch_trades = " << config_.dump_batch_trades << "\n";
        if (!config_out) {
            return StoreStatus::Io;
        }
    }
    const bool leftover = flushed_trades_ < trades_.size() || flushed_fills_ < fills_.size();
    if (leftover || (final_pass && batch_index_ == 0)) {
        ++batch_index_;
        std::ostringstream name;
        name << dir << "/trades_" << mode << "_" << std::setw(4) << std::setfill('0') << batch_index_ << ".tsv";
        std::ofstream trades_out = open(name.str());
        if (!trades_out) {
            return StoreStatus::Io;
        }
        trades_out << "mode\t" << mode << "\n";
        trades_out << "kind\ttime\tinstrument\tsign\tqty\tprice\tfee\trealized\tnet\topen\tclose\treason\n";
        for (std::size_t i = flushed_fills_; i < fills_.size(); ++i) {
            const TapeFill& fill = fills_[i];
            trades_out << "fill\t" << fill.time << "\t" << fill.instrument << "\t" << (fill.qty < 0.0 ? -1 : 1) << "\t"
                       << std::abs(fill.qty) << "\t" << fill.price << "\t" << fill.fee << "\t" << fill_realized_[i]
                       << "\t\t\t\t\n";
        }
        for (std::size_t i = flushed_trades_; i < trades_.size(); ++i) {
            const ClosedTradeNote& trade = trades_[i];
            trades_out << "trade\t" << trade.close_time << "\t0\t0\t0\t0\t" << trade.actual_cost << "\t" << trade.net_pnl
                       << "\t" << trade.net_pnl << "\t" << trade.open_time << "\t" << trade.close_time << "\t"
                       << trade.close_reason << "\n";
        }
        if (!trades_out) {
            return StoreStatus::Io;
        }
        flushed_fills_ = fills_.size();
        flushed_trades_ = trades_.size();
    }
    double closed_net = 0;
    for (const ClosedTradeNote& trade : trades_) {
        closed_net += trade.net_pnl;
    }
    double first_time = 0;
    double last_time = 0;
    if (!fills_.empty()) {
        first_time = fills_.front().time;
        last_time = fills_.back().time;
    } else if (!trades_.empty()) {
        first_time = trades_.front().open_time;
        last_time = trades_.back().close_time;
    }
    const double span = last_time - first_time;
    const auto fill_count = static_cast<double>(fills_.size());
    std::ofstream summary = open(dir + "/summary.txt");
    if (!summary) {
        return StoreStatus::Io;
    }
    summary << "mode " << mode << "\nsample " << config_.sample_id << "\nfills " << fills_.size()
            << "\nclosed_trades " << trades_.size() << "\nfirst " << first_time << "\nlast " << last_time << "\nspan "
            << span << "\n";
    if (fills_.size() >= 2 && span > 0.0) {
        summary << "mean_gap " << span / (fill_count - 1.0) << "\nfills_per_unit " << fill_count / span << "\n";
    } else {
        summary << "mean_gap -\nfills_per_unit -\n";
    }
    summary << "realized_pnl " << runtime_.realized_pnl << "\nfees " << runtime_.fees << "\nclosed_net " << closed_net
            << "\nopen_positions "
            << std::ranges::count_if(runtime_.positions,
                                     [](const RuntimePosition& position) { return std::abs(position.qty) > 1e-9; })
            << "\nnote in_sample_pnl_of_orders_sent\nnote not_a_test_set\nnote not_a_search_over_policy\n";
    if (trades_.empty()) {
        summary << "note no_closed_trades_cannot_judge_a_test\n";
    }
    return summary ? StoreStatus::Ok : StoreStatus::Io;
}

StoreStatus StrategyMemory::FinishTrain() { return FlushDump(true); }

void StrategyMemory::NoteOrder(const RuntimeOrder& order) {
    journal_orders_.push_back(order);
    runtime_.orders.push_back(order);
}

void StrategyMemory::NoteCancel(std::uint64_t id) {
    std::erase_if(runtime_.orders, [&](const RuntimeOrder& order) { return order.id == id; });
}

void StrategyMemory::NoteFill(const TapeFill& fill) {
    fills_.push_back(fill);
    runtime_.fees += fill.fee;
    RuntimePosition* position = nullptr;
    for (RuntimePosition& item : runtime_.positions) {
        if (item.instrument == fill.instrument) {
            position = &item;
        }
    }
    if (position == nullptr) {
        runtime_.positions.push_back(RuntimePosition{fill.instrument, 0, 0, 0});
        position = &runtime_.positions.back();
    }
    ApplyInventory(position->qty, position->avg, position->realized, fill.qty, fill.price);
    runtime_.realized_pnl = -runtime_.fees;
    for (const RuntimePosition& item : runtime_.positions) {
        runtime_.realized_pnl += item.realized;
    }
    for (RuntimeOrder& order : runtime_.orders) {
        if (order.instrument == fill.instrument && order.leaves > 0) {
            const auto qty = static_cast<std::uint64_t>(std::llround(std::abs(fill.qty)));
            order.leaves = order.leaves > qty ? order.leaves - qty : 0;
            break;
        }
    }
    std::erase_if(runtime_.orders, [](const RuntimeOrder& order) { return order.leaves == 0; });
    fill_realized_.push_back(runtime_.realized_pnl);
}

void StrategyMemory::NoteTrade(const ClosedTradeNote& trade) {
    trades_.push_back(trade);
    if (config_.dump_batch_trades > 0 &&
        static_cast<int>(trades_.size() - flushed_trades_) >= config_.dump_batch_trades) {
        (void)FlushDump(false);
    }
}

StoreStatus StrategyMemory::FlushDiagnostics(const std::string& path) const {
    std::ofstream out(path, std::ios::trunc);
    if (!out) {
        return StoreStatus::Io;
    }
    out.precision(std::numeric_limits<double>::max_digits10);
    const StrategyConfig& initial = captured_ ? initial_config_ : config_;
    const std::vector<double>& initial_beta = captured_ ? initial_beta_ : model_.har_beta;
    out << "format " << kStrategyStoreVersion << "\nstrategy_version " << initial.strategy_version << "\nsample "
        << initial.sample_id << "\nmode_initial " << ModeName(initial.mode) << "\nmode_final "
        << ModeName(config_.mode) << "\n";
    if (config_.dump_parameters) {
        out << "process_var_initial " << initial.process_var << "\nprocess_var_final " << config_.process_var
            << "\nthreshold_initial " << initial.threshold_multiplier << "\nthreshold_final "
            << config_.threshold_multiplier << "\nbeta_initial " << initial_beta.size();
        for (const double beta : initial_beta) {
            out << " " << beta;
        }
        out << "\nbeta_final " << model_.har_beta.size();
        for (const double beta : model_.har_beta) {
            out << " " << beta;
        }
        out << "\nhistory " << history_.size() << "\n";
        for (const ParameterChange& change : history_) {
            out << "change " << change.time << " " << change.index << " " << change.name << " " << change.previous
                << " " << change.next << "\n";
        }
    }
    if (config_.dump_trades) {
        out << "orders " << journal_orders_.size() << "\n";
        for (const RuntimeOrder& order : journal_orders_) {
            out << "order " << order.id << " " << order.instrument << " " << order.sign << " " << order.leaves << " "
                << order.price << " " << (order.option ? 1 : 0) << "\n";
        }
        out << "fills " << fills_.size() << "\n";
        for (const TapeFill& fill : fills_) {
            out << "fill " << fill.time << " " << fill.instrument << " " << fill.qty << " " << fill.price << " "
                << fill.fee << "\n";
        }
        out << "realized " << runtime_.realized_pnl << "\nfees " << runtime_.fees << "\n";
    }
    if (config_.dump_trade_analytics) {
        out << "trades " << trades_.size() << "\n";
        for (const ClosedTradeNote& trade : trades_) {
            out << "trade " << trade.open_time << " " << trade.close_time << " " << trade.expected_pnl << " "
                << trade.conservative_pnl << " " << trade.forecast_rv << " " << trade.realized_rv << " "
                << trade.break_even_rv << " " << trade.entry.iv << " " << trade.exit_greeks.iv << " "
                << trade.entry.delta << " " << trade.exit_greeks.delta << " " << trade.hedge_threshold << " "
                << trade.hedge_count << " " << trade.expected_cost << " " << trade.actual_cost << " "
                << trade.open_reason << " " << trade.close_reason << " " << trade.net_pnl << "\n";
        }
    }
    return out ? StoreStatus::Ok : StoreStatus::Io;
}

}  // namespace te
