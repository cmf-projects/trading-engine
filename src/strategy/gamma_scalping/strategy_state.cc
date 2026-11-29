#include "strategy/gamma_scalping/strategy_state.hpp"

#include "log/log.hpp"

#include <toml++/toml.hpp>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <limits>
#include <sstream>
#include <utility>

namespace te {
namespace {

constexpr double kQty = 1e-9;

[[nodiscard]] bool Finite(double value) noexcept { return std::isfinite(value); }

void WriteU32(std::ostream& out, std::uint32_t value) {
    const unsigned char bytes[4] = {static_cast<unsigned char>(value), static_cast<unsigned char>(value >> 8),
                                    static_cast<unsigned char>(value >> 16), static_cast<unsigned char>(value >> 24)};
    out.write(reinterpret_cast<const char*>(bytes), 4);
}

void WriteU64(std::ostream& out, std::uint64_t value) {
    WriteU32(out, static_cast<std::uint32_t>(value));
    WriteU32(out, static_cast<std::uint32_t>(value >> 32));
}

void WriteI32(std::ostream& out, std::int32_t value) { WriteU32(out, static_cast<std::uint32_t>(value)); }

void WriteF64(std::ostream& out, double value) {
    unsigned char bytes[8];
    static_assert(sizeof(double) == 8, "IEEE-754 double");
    std::memcpy(bytes, &value, 8);
    out.write(reinterpret_cast<const char*>(bytes), 8);
}

void WriteBool(std::ostream& out, bool value) {
    const char byte = value ? 1 : 0;
    out.write(&byte, 1);
}

void WriteString(std::ostream& out, const std::string& value) {
    WriteU32(out, static_cast<std::uint32_t>(value.size()));
    out.write(value.data(), static_cast<std::streamsize>(value.size()));
}

[[nodiscard]] bool ReadExact(std::istream& in, char* data, std::size_t size) {
    in.read(data, static_cast<std::streamsize>(size));
    return static_cast<std::size_t>(in.gcount()) == size;
}

[[nodiscard]] bool ReadU32(std::istream& in, std::uint32_t& value) {
    unsigned char bytes[4];
    if (!ReadExact(in, reinterpret_cast<char*>(bytes), 4)) {
        return false;
    }
    value = static_cast<std::uint32_t>(bytes[0]) | (static_cast<std::uint32_t>(bytes[1]) << 8) |
            (static_cast<std::uint32_t>(bytes[2]) << 16) | (static_cast<std::uint32_t>(bytes[3]) << 24);
    return true;
}

[[nodiscard]] bool ReadU64(std::istream& in, std::uint64_t& value) {
    std::uint32_t low = 0;
    std::uint32_t high = 0;
    if (!ReadU32(in, low) || !ReadU32(in, high)) {
        return false;
    }
    value = static_cast<std::uint64_t>(low) | (static_cast<std::uint64_t>(high) << 32);
    return true;
}

[[nodiscard]] bool ReadI32(std::istream& in, std::int32_t& value) {
    std::uint32_t raw = 0;
    if (!ReadU32(in, raw)) {
        return false;
    }
    value = static_cast<std::int32_t>(raw);
    return true;
}

[[nodiscard]] bool ReadF64(std::istream& in, double& value) {
    unsigned char bytes[8];
    if (!ReadExact(in, reinterpret_cast<char*>(bytes), 8)) {
        return false;
    }
    std::memcpy(&value, bytes, 8);
    return Finite(value);
}

[[nodiscard]] bool ReadBool(std::istream& in, bool& value) {
    char byte = 0;
    if (!ReadExact(in, &byte, 1) || (byte != 0 && byte != 1)) {
        return false;
    }
    value = byte == 1;
    return true;
}

[[nodiscard]] bool ReadString(std::istream& in, std::string& value) {
    std::uint32_t size = 0;
    if (!ReadU32(in, size) || size > 1'000'000) {
        return false;
    }
    value.assign(size, '\0');
    return size == 0 || ReadExact(in, value.data(), size);
}

struct Header {
    std::uint32_t version = 0;
    std::uint32_t kind = 0;
    std::uint32_t nbytes = 0;
};

[[nodiscard]] StoreStatus ReadHeader(std::istream& in, StoreKind expected, std::string& payload) {
    char magic[4];
    if (!ReadExact(in, magic, 4)) {
        return StoreStatus::BadMagic;
    }
    if (std::memcmp(magic, kStrategyStoreMagic, 4) != 0) {
        return StoreStatus::BadMagic;
    }
    Header header;
    if (!ReadU32(in, header.version) || !ReadU32(in, header.kind) || !ReadU32(in, header.nbytes)) {
        return StoreStatus::BadPayload;
    }
    if (header.version != static_cast<std::uint32_t>(kStrategyStoreVersion)) {
        return StoreStatus::BadVersion;
    }
    if (header.kind != static_cast<std::uint32_t>(expected)) {
        return StoreStatus::BadKind;
    }
    if (header.nbytes > 50'000'000) {
        return StoreStatus::BadPayload;
    }
    payload.assign(header.nbytes, '\0');
    if (header.nbytes > 0 && !ReadExact(in, payload.data(), header.nbytes)) {
        return StoreStatus::BadPayload;
    }
    char extra = 0;
    if (ReadExact(in, &extra, 1)) {
        return StoreStatus::BadPayload;
    }
    return StoreStatus::Ok;
}

void WriteHeader(std::ostream& out, StoreKind kind, const std::string& payload) {
    out.write(kStrategyStoreMagic, 4);
    WriteU32(out, static_cast<std::uint32_t>(kStrategyStoreVersion));
    WriteU32(out, static_cast<std::uint32_t>(kind));
    WriteU32(out, static_cast<std::uint32_t>(payload.size()));
    out.write(payload.data(), static_cast<std::streamsize>(payload.size()));
}

[[nodiscard]] StoreStatus WriteFile(const std::string& path, StoreKind kind, const std::string& payload) {
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    if (!out) {
        return StoreStatus::Io;
    }
    WriteHeader(out, kind, payload);
    return out ? StoreStatus::Ok : StoreStatus::Io;
}

[[nodiscard]] StoreStatus ReadFile(const std::string& path, StoreKind kind, std::string& payload) {
    std::ifstream in(path, std::ios::binary);
    if (!in) {
        return StoreStatus::Io;
    }
    return ReadHeader(in, kind, payload);
}

void ApplyInventory(double& qty, double& avg, double& realized, double signed_qty, double price) {
    if (!Finite(signed_qty) || std::abs(signed_qty) < kQty || !Finite(price)) {
        return;
    }
    if (std::abs(qty) < kQty || qty * signed_qty > 0.0) {
        const double next = qty + signed_qty;
        avg = std::abs(next) < kQty ? 0.0 : (avg * qty + price * signed_qty) / next;
        qty = next;
        return;
    }
    const double close = std::min(std::abs(qty), std::abs(signed_qty));
    realized += close * (price - avg) * (qty > 0.0 ? 1.0 : -1.0);
    const double next = qty + signed_qty;
    if (std::abs(next) < kQty) {
        qty = 0;
        avg = 0;
        return;
    }
    if (qty * next < 0.0) {
        avg = price;
    }
    qty = next;
}

[[nodiscard]] bool ParseMode(const std::string& value, StrategyMode& mode) {
    if (value == "train") {
        mode = StrategyMode::Train;
        return true;
    }
    if (value == "frozen") {
        mode = StrategyMode::Frozen;
        return true;
    }
    if (value == "adaptive") {
        mode = StrategyMode::Adaptive;
        return true;
    }
    return false;
}

void WriteDouble(std::ostream& out, double value) {
    out << std::setprecision(std::numeric_limits<double>::max_digits10) << value;
}

[[nodiscard]] const char* ModeName(StrategyMode mode) {
    switch (mode) {
        case StrategyMode::Train:
            return "train";
        case StrategyMode::Frozen:
            return "frozen";
        case StrategyMode::Adaptive:
            return "adaptive";
    }
    return "frozen";
}

}  // namespace

double AdaptCoefficient(double current, double proposed, const AdaptationLimits& limits) {
    if (!Finite(current) || !Finite(proposed) || !Finite(limits.learning_rate) || limits.learning_rate < 0.0 ||
        !Finite(limits.max_relative_parameter_change) || limits.max_relative_parameter_change < 0.0) {
        return current;
    }
    const double raw = limits.learning_rate * (proposed - current);
    const double base = std::abs(current) > 0.0 ? std::abs(current) : std::abs(proposed);
    const double cap = limits.max_relative_parameter_change * base;
    if (raw > cap) {
        return current + cap;
    }
    if (raw < -cap) {
        return current - cap;
    }
    return current + raw;
}

StoreStatus SaveStrategyConfig(const std::string& path, const StrategyConfig& config) {
    std::ostringstream payload;
    WriteU32(payload, static_cast<std::uint32_t>(config.mode));
    WriteBool(payload, config.training.kalman_hyperparameters);
    WriteBool(payload, config.training.rv_model);
    WriteBool(payload, config.training.smile_model);
    WriteBool(payload, config.training.strategy_parameters);
    WriteF64(payload, config.adaptation.learning_rate);
    WriteF64(payload, config.adaptation.max_relative_parameter_change);
    WriteBool(payload, config.load_checkpoint);
    WriteBool(payload, config.save_checkpoint);
    WriteBool(payload, config.restore_runtime);
    WriteBool(payload, config.warmup);
    WriteBool(payload, config.dump_trades);
    WriteBool(payload, config.dump_parameters);
    WriteBool(payload, config.dump_trade_analytics);
    WriteF64(payload, config.process_var);
    WriteF64(payload, config.process_var_min);
    WriteF64(payload, config.process_var_max);
    WriteF64(payload, config.kalman_level);
    WriteF64(payload, config.ewma_half_life_s);
    WriteF64(payload, config.ewma_half_life_min_s);
    WriteF64(payload, config.ewma_half_life_max_s);
    WriteF64(payload, config.ewma_interval_s);
    WriteF64(payload, config.train_interval_s);
    WriteF64(payload, config.forecast_horizon_s);
    WriteF64(payload, config.threshold_multiplier);
    WriteF64(payload, config.holding_horizon_s);
    WriteF64(payload, config.forecast_haircut);
    WriteF64(payload, config.entry_edge);
    WriteF64(payload, config.exit_edge);
    WriteString(payload, config.strategy_version);
    WriteString(payload, config.sample_id);
    WriteString(payload, config.checkpoint_path);
    WriteString(payload, config.dump_dir);
    WriteI32(payload, config.dump_batch_trades);
    return WriteFile(path, StoreKind::Config, payload.str());
}

StoreStatus LoadStrategyConfig(const std::string& path, StrategyConfig& config) {
    std::string bytes;
    const StoreStatus status = ReadFile(path, StoreKind::Config, bytes);
    if (status != StoreStatus::Ok) {
        return status;
    }
    std::istringstream in(bytes);
    std::uint32_t mode = 0;
    if (!ReadU32(in, mode) || mode > static_cast<std::uint32_t>(StrategyMode::Adaptive)) {
        return StoreStatus::BadPayload;
    }
    StrategyConfig loaded;
    loaded.mode = static_cast<StrategyMode>(mode);
    if (!ReadBool(in, loaded.training.kalman_hyperparameters) || !ReadBool(in, loaded.training.rv_model) ||
        !ReadBool(in, loaded.training.smile_model) || !ReadBool(in, loaded.training.strategy_parameters) ||
        !ReadF64(in, loaded.adaptation.learning_rate) || !ReadF64(in, loaded.adaptation.max_relative_parameter_change) ||
        !ReadBool(in, loaded.load_checkpoint) || !ReadBool(in, loaded.save_checkpoint) ||
        !ReadBool(in, loaded.restore_runtime) || !ReadBool(in, loaded.warmup) || !ReadBool(in, loaded.dump_trades) ||
        !ReadBool(in, loaded.dump_parameters) || !ReadBool(in, loaded.dump_trade_analytics) ||
        !ReadF64(in, loaded.process_var) || !ReadF64(in, loaded.process_var_min) || !ReadF64(in, loaded.process_var_max) ||
        !ReadF64(in, loaded.kalman_level) || !ReadF64(in, loaded.ewma_half_life_s) ||
        !ReadF64(in, loaded.ewma_half_life_min_s) || !ReadF64(in, loaded.ewma_half_life_max_s) ||
        !ReadF64(in, loaded.ewma_interval_s) || !ReadF64(in, loaded.train_interval_s) ||
        !ReadF64(in, loaded.forecast_horizon_s) || !ReadF64(in, loaded.threshold_multiplier) ||
        !ReadF64(in, loaded.holding_horizon_s) || !ReadF64(in, loaded.forecast_haircut) ||
        !ReadF64(in, loaded.entry_edge) || !ReadF64(in, loaded.exit_edge) ||
        !ReadString(in, loaded.strategy_version) || !ReadString(in, loaded.sample_id) ||
        !ReadString(in, loaded.checkpoint_path) || !ReadString(in, loaded.dump_dir) ||
        !ReadI32(in, loaded.dump_batch_trades)) {
        return StoreStatus::BadPayload;
    }
    char extra = 0;
    if (ReadExact(in, &extra, 1)) {
        return StoreStatus::BadPayload;
    }
    config = std::move(loaded);
    return StoreStatus::Ok;
}

StoreStatus SaveModelCheckpoint(const std::string& path, const ModelCheckpoint& model) {
    std::ostringstream payload;
    WriteU32(payload, static_cast<std::uint32_t>(model.model_version));
    WriteBool(payload, model.har_ready);
    WriteU32(payload, static_cast<std::uint32_t>(model.har_beta.size()));
    for (const double beta : model.har_beta) {
        WriteF64(payload, beta);
    }
    WriteBool(payload, model.calibrated);
    WriteF64(payload, model.process_var);
    WriteF64(payload, model.ewma_half_life_s);
    WriteF64(payload, model.threshold_multiplier);
    WriteF64(payload, model.holding_horizon_s);
    WriteF64(payload, model.forecast_haircut);
    WriteF64(payload, model.entry_edge);
    WriteF64(payload, model.exit_edge);
    WriteF64(payload, model.train_end_time);
    WriteF64(payload, model.kalman_nll);
    WriteF64(payload, model.rv_mse);
    WriteI32(payload, model.train_updates);
    return WriteFile(path, StoreKind::Checkpoint, payload.str());
}

StoreStatus LoadModelCheckpoint(const std::string& path, ModelCheckpoint& model) {
    std::string bytes;
    const StoreStatus status = ReadFile(path, StoreKind::Checkpoint, bytes);
    if (status != StoreStatus::Ok) {
        return status;
    }
    std::istringstream in(bytes);
    std::uint32_t version = 0;
    std::uint32_t count = 0;
    ModelCheckpoint loaded;
    bool ready = false;
    if (!ReadU32(in, version) || !ReadBool(in, ready) || !ReadU32(in, count) || count > 10'000) {
        return StoreStatus::BadPayload;
    }
    loaded.model_version = static_cast<int>(version);
    loaded.har_ready = ready;
    loaded.har_beta.resize(count);
    for (std::uint32_t i = 0; i < count; ++i) {
        if (!ReadF64(in, loaded.har_beta[i])) {
            return StoreStatus::BadPayload;
        }
    }
    if (in.peek() != std::char_traits<char>::eof()) {
        if (!ReadBool(in, loaded.calibrated) || !ReadF64(in, loaded.process_var) ||
            !ReadF64(in, loaded.ewma_half_life_s) || !ReadF64(in, loaded.threshold_multiplier) ||
            !ReadF64(in, loaded.holding_horizon_s) || !ReadF64(in, loaded.forecast_haircut) ||
            !ReadF64(in, loaded.entry_edge) || !ReadF64(in, loaded.exit_edge) || !ReadF64(in, loaded.train_end_time) ||
            !ReadF64(in, loaded.kalman_nll) || !ReadF64(in, loaded.rv_mse) || !ReadI32(in, loaded.train_updates)) {
            return StoreStatus::BadPayload;
        }
    }
    char extra = 0;
    if (ReadExact(in, &extra, 1)) {
        return StoreStatus::BadPayload;
    }
    model = std::move(loaded);
    return StoreStatus::Ok;
}

StoreStatus SaveRuntimeState(const std::string& path, const RuntimeState& state) {
    std::ostringstream payload;
    WriteF64(payload, state.kalman_level);
    WriteF64(payload, state.kalman_variance);
    WriteF64(payload, state.ewma_variance);
    WriteF64(payload, state.ewma_warmup_sum);
    WriteI32(payload, state.ewma_count);
    WriteBool(payload, state.ewma_ready);
    WriteF64(payload, state.last_time);
    WriteI32(payload, state.observation_count);
    WriteF64(payload, state.realized_pnl);
    WriteF64(payload, state.fees);
    WriteU32(payload, static_cast<std::uint32_t>(state.positions.size()));
    for (const RuntimePosition& position : state.positions) {
        WriteI32(payload, position.instrument);
        WriteF64(payload, position.qty);
        WriteF64(payload, position.avg);
        WriteF64(payload, position.realized);
    }
    WriteU32(payload, static_cast<std::uint32_t>(state.orders.size()));
    for (const RuntimeOrder& order : state.orders) {
        WriteU64(payload, order.id);
        WriteI32(payload, order.instrument);
        WriteI32(payload, order.sign);
        WriteU64(payload, order.leaves);
        WriteF64(payload, order.price);
        WriteBool(payload, order.option);
    }
    return WriteFile(path, StoreKind::Runtime, payload.str());
}

StoreStatus LoadRuntimeState(const std::string& path, RuntimeState& state) {
    std::string bytes;
    const StoreStatus status = ReadFile(path, StoreKind::Runtime, bytes);
    if (status != StoreStatus::Ok) {
        return status;
    }
    std::istringstream in(bytes);
    RuntimeState loaded;
    std::uint32_t positions = 0;
    std::uint32_t orders = 0;
    if (!ReadF64(in, loaded.kalman_level) || !ReadF64(in, loaded.kalman_variance) || !ReadF64(in, loaded.ewma_variance) ||
        !ReadF64(in, loaded.ewma_warmup_sum) || !ReadI32(in, loaded.ewma_count) || !ReadBool(in, loaded.ewma_ready) ||
        !ReadF64(in, loaded.last_time) || !ReadI32(in, loaded.observation_count) || !ReadF64(in, loaded.realized_pnl) ||
        !ReadF64(in, loaded.fees) || !ReadU32(in, positions) || positions > 100'000) {
        return StoreStatus::BadPayload;
    }
    loaded.positions.resize(positions);
    for (RuntimePosition& position : loaded.positions) {
        if (!ReadI32(in, position.instrument) || !ReadF64(in, position.qty) || !ReadF64(in, position.avg) ||
            !ReadF64(in, position.realized)) {
            return StoreStatus::BadPayload;
        }
    }
    if (!ReadU32(in, orders) || orders > 100'000) {
        return StoreStatus::BadPayload;
    }
    loaded.orders.resize(orders);
    for (RuntimeOrder& order : loaded.orders) {
        if (!ReadU64(in, order.id) || !ReadI32(in, order.instrument) || !ReadI32(in, order.sign) ||
            !ReadU64(in, order.leaves) || !ReadF64(in, order.price) || !ReadBool(in, order.option)) {
            return StoreStatus::BadPayload;
        }
    }
    char extra = 0;
    if (ReadExact(in, &extra, 1)) {
        return StoreStatus::BadPayload;
    }
    state = std::move(loaded);
    return StoreStatus::Ok;
}

[[nodiscard]] bool KnownKeys(const toml::table& table, std::initializer_list<const char*> names) {
    for (auto&& [key, node] : table) {
        (void)node;
        bool known = false;
        for (const char* name : names) {
            known = known || key == name;
        }
        if (!known) {
            return false;
        }
    }
    return true;
}

[[nodiscard]] bool ReadBool(const toml::table& table, const char* key, bool& value) {
    if (!table.contains(key)) {
        return true;
    }
    const auto parsed = table[key].value<bool>();
    if (!parsed) {
        return false;
    }
    value = *parsed;
    return true;
}

[[nodiscard]] bool ReadDouble(const toml::table& table, const char* key, double& value) {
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

[[nodiscard]] const toml::table* Child(const toml::table& table, const char* key) {
    if (!table.contains(key)) {
        return nullptr;
    }
    return table[key].as_table();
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
    if (const auto version = (*strategy)["version"].value<std::string>()) {
        loaded.strategy_version = *version;
    }
    if (const auto sample = (*strategy)["sample"].value<std::string>()) {
        loaded.sample_id = *sample;
    }
    if (!ReadDouble(*strategy, "process_var", loaded.process_var) ||
        !ReadDouble(*strategy, "process_var_min", loaded.process_var_min) ||
        !ReadDouble(*strategy, "process_var_max", loaded.process_var_max) ||
        !ReadDouble(*strategy, "kalman_level", loaded.kalman_level) ||
        !ReadDouble(*strategy, "ewma_half_life_s", loaded.ewma_half_life_s) ||
        !ReadDouble(*strategy, "ewma_half_life_min_s", loaded.ewma_half_life_min_s) ||
        !ReadDouble(*strategy, "ewma_half_life_max_s", loaded.ewma_half_life_max_s) ||
        !ReadDouble(*strategy, "ewma_interval_s", loaded.ewma_interval_s) ||
        !ReadDouble(*strategy, "train_interval_s", loaded.train_interval_s) ||
        !ReadDouble(*strategy, "forecast_horizon_s", loaded.forecast_horizon_s) ||
        !ReadDouble(*strategy, "threshold_multiplier", loaded.threshold_multiplier) ||
        !ReadDouble(*strategy, "holding_horizon_s", loaded.holding_horizon_s) ||
        !ReadDouble(*strategy, "forecast_haircut", loaded.forecast_haircut) ||
        !ReadDouble(*strategy, "entry_edge", loaded.entry_edge) ||
        !ReadDouble(*strategy, "exit_edge", loaded.exit_edge)) {
        return StoreStatus::BadPayload;
    }
    if (const auto* checkpoint = Child(*strategy, "checkpoint")) {
        if (!KnownKeys(*checkpoint, {"load", "save"})) {
            return StoreStatus::BadPayload;
        }
        if (checkpoint->contains("load")) {
            const auto path_value = (*checkpoint)["load"].value<std::string>();
            if (!path_value) {
                return StoreStatus::BadPayload;
            }
            loaded.checkpoint_path = *path_value;
            loaded.load_checkpoint = !loaded.checkpoint_path.empty();
        }
        if (!ReadBool(*checkpoint, "save", loaded.save_checkpoint)) {
            return StoreStatus::BadPayload;
        }
    }
    if (const auto* runtime = Child(*strategy, "runtime")) {
        if (!KnownKeys(*runtime, {"restore", "warmup"}) || !ReadBool(*runtime, "restore", loaded.restore_runtime) ||
            !ReadBool(*runtime, "warmup", loaded.warmup)) {
            return StoreStatus::BadPayload;
        }
    }
    if (const auto* training = Child(*strategy, "training")) {
        if (!KnownKeys(*training, {"kalman_hyperparameters", "rv_model", "smile_model", "strategy_parameters"}) ||
            !ReadBool(*training, "kalman_hyperparameters", loaded.training.kalman_hyperparameters) ||
            !ReadBool(*training, "rv_model", loaded.training.rv_model) ||
            !ReadBool(*training, "smile_model", loaded.training.smile_model) ||
            !ReadBool(*training, "strategy_parameters", loaded.training.strategy_parameters)) {
            return StoreStatus::BadPayload;
        }
    }
    if (const auto* adaptation = Child(*strategy, "adaptation")) {
        if (!KnownKeys(*adaptation, {"learning_rate", "max_relative_parameter_change"}) ||
            !ReadDouble(*adaptation, "learning_rate", loaded.adaptation.learning_rate) ||
            !ReadDouble(*adaptation, "max_relative_parameter_change",
                        loaded.adaptation.max_relative_parameter_change)) {
            return StoreStatus::BadPayload;
        }
    }
    if (const auto* dump = Child(*strategy, "dump")) {
        if (!KnownKeys(*dump, {"dir", "batch_trades"})) {
            return StoreStatus::BadPayload;
        }
        if (dump->contains("dir")) {
            const auto dir = (*dump)["dir"].value<std::string>();
            if (!dir || dir->empty()) {
                return StoreStatus::BadPayload;
            }
            loaded.dump_dir = *dir;
        }
        if (dump->contains("batch_trades")) {
            const auto batch = (*dump)["batch_trades"].value<std::int64_t>();
            if (!batch || *batch < 1) {
                return StoreStatus::BadPayload;
            }
            loaded.dump_batch_trades = static_cast<int>(*batch);
        }
    }
    if (const auto* diagnostics = Child(*strategy, "diagnostics")) {
        if (!KnownKeys(*diagnostics, {"dump_trades", "dump_parameters", "dump_trade_analytics"}) ||
            !ReadBool(*diagnostics, "dump_trades", loaded.dump_trades) ||
            !ReadBool(*diagnostics, "dump_parameters", loaded.dump_parameters) ||
            !ReadBool(*diagnostics, "dump_trade_analytics", loaded.dump_trade_analytics)) {
            return StoreStatus::BadPayload;
        }
    }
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
    config_.process_var = model_.process_var;
    config_.ewma_half_life_s = model_.ewma_half_life_s;
    config_.threshold_multiplier = model_.threshold_multiplier;
    config_.holding_horizon_s = model_.holding_horizon_s;
    config_.forecast_haircut = model_.forecast_haircut;
    config_.entry_edge = model_.entry_edge;
    config_.exit_edge = model_.exit_edge;
    filter_.process_var = model_.process_var;
    ewma_.Retune(config_.ewma_half_life_s, config_.ewma_interval_s);
}

void StrategyMemory::InstallRuntime(RuntimeState state) {
    runtime_ = std::move(state);
    filter_.level = runtime_.kalman_level;
    filter_.variance = runtime_.kalman_variance;
    filter_.process_var = config_.process_var;
    EwmaVolatility::State ewma;
    ewma.variance = runtime_.ewma_variance;
    ewma.warmup_sum = runtime_.ewma_warmup_sum;
    ewma.count = runtime_.ewma_count;
    ewma.ready = runtime_.ewma_ready;
    ewma_.Restore(ewma);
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
    if (count == 0) {
        return std::numeric_limits<double>::quiet_NaN();
    }
    return sum / static_cast<double>(count);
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
    if (!(config_.train_interval_s > 0.0)) {
        return;
    }
    if (trained_ && now < last_train_time_ + config_.train_interval_s) {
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
    if (rows.empty()) {
        return LearnStatus::Insufficient;
    }
    const int features = static_cast<int>(rows.front().features.size());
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
    const std::optional<HarModel> fit =
        FitHar(target, design, static_cast<int>(target.size()), features);
    if (!fit) {
        return LearnStatus::Insufficient;
    }
    const std::vector<double> previous = model_.har_beta;
    if (config_.mode == StrategyMode::Train) {
        model_.har_beta = fit->beta;
    } else if (model_.har_beta.size() != fit->beta.size()) {
        model_.har_beta.assign(fit->beta.size(), 0.0);
        for (std::size_t i = 0; i < fit->beta.size(); ++i) {
            model_.har_beta[i] = AdaptCoefficient(0.0, fit->beta[i], config_.adaptation);
        }
    } else {
        for (std::size_t i = 0; i < fit->beta.size(); ++i) {
            model_.har_beta[i] = AdaptCoefficient(model_.har_beta[i], fit->beta[i], config_.adaptation);
        }
    }
    model_.har_ready = true;
    bool changed = previous.size() != model_.har_beta.size();
    for (std::size_t i = 0; i < model_.har_beta.size(); ++i) {
        const double before = i < previous.size() ? previous[i] : 0.0;
        if (before != model_.har_beta[i]) {
            changed = true;
            Remember("har_beta", static_cast<int>(i), before, model_.har_beta[i], cutoff);
        }
    }
    return changed ? LearnStatus::Updated : LearnStatus::Unchanged;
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
    std::vector<double> grid;
    if (hi == lo) {
        grid.push_back(lo);
    } else {
        constexpr int kGrid = 11;
        for (int i = 0; i < kGrid; ++i) {
            const double t = static_cast<double>(i) / static_cast<double>(kGrid - 1);
            grid.push_back(std::exp(std::log(lo) * (1.0 - t) + std::log(hi) * t));
        }
    }
    const double current = std::min(hi, std::max(lo, config_.process_var));
    grid.push_back(current);
    double best_q = current;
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
    const double proposed = config_.mode == StrategyMode::Train
                                ? best_q
                                : AdaptCoefficient(config_.process_var, best_q, config_.adaptation);
    double next = proposed;
    if (next < lo) {
        next = lo;
    }
    if (next > hi) {
        next = hi;
    }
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
            const std::vector<double> previous = model_.har_beta;
            if (config_.mode == StrategyMode::Train) {
                model_.har_beta = fit->beta;
            } else if (model_.har_beta.size() != fit->beta.size()) {
                model_.har_beta.assign(fit->beta.size(), 0.0);
                for (std::size_t i = 0; i < fit->beta.size(); ++i) {
                    model_.har_beta[i] = AdaptCoefficient(0.0, fit->beta[i], config_.adaptation);
                }
            } else {
                for (std::size_t i = 0; i < fit->beta.size(); ++i) {
                    model_.har_beta[i] = AdaptCoefficient(model_.har_beta[i], fit->beta[i], config_.adaptation);
                }
            }
            model_.har_ready = true;
            model_.calibrated = true;
            for (std::size_t i = 0; i < model_.har_beta.size(); ++i) {
                const double before = i < previous.size() ? previous[i] : 0.0;
                if (before != model_.har_beta[i]) {
                    Remember("har_beta", static_cast<int>(i), before, model_.har_beta[i], now);
                    status = LearnStatus::Updated;
                }
            }
        }
    }
    const double lo = config_.ewma_half_life_min_s;
    const double hi = config_.ewma_half_life_max_s;
    if (completed_forecasts_ >= 2 && lo > 0.0 && hi > lo) {
        std::vector<double> grid;
        constexpr int kGrid = 9;
        for (int i = 0; i < kGrid; ++i) {
            const double t = static_cast<double>(i) / static_cast<double>(kGrid - 1);
            grid.push_back(std::exp(std::log(lo) * (1.0 - t) + std::log(hi) * t));
        }
        grid.push_back(std::min(hi, std::max(lo, config_.ewma_half_life_s)));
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
            const double proposed = config_.mode == StrategyMode::Train
                                        ? best_h
                                        : AdaptCoefficient(config_.ewma_half_life_s, best_h, config_.adaptation);
            double next = proposed;
            if (next < lo) {
                next = lo;
            }
            if (next > hi) {
                next = hi;
            }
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
    model_.process_var = config_.process_var;
    model_.ewma_half_life_s = config_.ewma_half_life_s;
    model_.threshold_multiplier = config_.threshold_multiplier;
    model_.holding_horizon_s = config_.holding_horizon_s;
    model_.forecast_haircut = config_.forecast_haircut;
    model_.entry_edge = config_.entry_edge;
    model_.exit_edge = config_.exit_edge;
    model_.train_end_time = runtime_.last_time;
    model_.kalman_nll = kalman_nll_;
    model_.rv_mse = rv_mse_;
    model_.train_updates = train_updates_;
    model_.calibrated = true;
    model_.model_version = kVolModelVersion;
    if (SaveModelCheckpoint(dir + "/model.bin", model_) != StoreStatus::Ok) {
        return StoreStatus::Io;
    }
    {
        std::ofstream config_out(dir + "/config.toml", std::ios::trunc);
        if (!config_out) {
            return StoreStatus::Io;
        }
        config_out << "mode = \"" << ModeName(config_.mode) << "\"\n";
        config_out << "version = \"" << config_.strategy_version << "\"\n";
        config_out << "sample = \"" << config_.sample_id << "\"\n";
        config_out << "process_var = ";
        WriteDouble(config_out, config_.process_var);
        config_out << "\newma_half_life_s = ";
        WriteDouble(config_out, config_.ewma_half_life_s);
        config_out << "\nthreshold_multiplier = ";
        WriteDouble(config_out, config_.threshold_multiplier);
        config_out << "\nholding_horizon_s = ";
        WriteDouble(config_out, config_.holding_horizon_s);
        config_out << "\nforecast_haircut = ";
        WriteDouble(config_out, config_.forecast_haircut);
        config_out << "\nentry_edge = ";
        WriteDouble(config_out, config_.entry_edge);
        config_out << "\nexit_edge = ";
        WriteDouble(config_out, config_.exit_edge);
        config_out << "\ntrain_interval_s = ";
        WriteDouble(config_out, config_.train_interval_s);
        config_out << "\nforecast_horizon_s = ";
        WriteDouble(config_out, config_.forecast_horizon_s);
        config_out << "\n[dump]\ndir = \"" << dir << "\"\nbatch_trades = " << config_.dump_batch_trades << "\n";
        if (!config_out) {
            return StoreStatus::Io;
        }
    }
    const bool leftover = flushed_trades_ < trades_.size() || flushed_fills_ < fills_.size();
    if (leftover || (final_pass && batch_index_ == 0)) {
        ++batch_index_;
        std::ostringstream name;
        name << dir << "/trades_" << ModeName(config_.mode) << "_" << std::setw(4) << std::setfill('0') << batch_index_
             << ".tsv";
        std::ofstream trades_out(name.str(), std::ios::trunc);
        if (!trades_out) {
            return StoreStatus::Io;
        }
        trades_out.precision(std::numeric_limits<double>::max_digits10);
        trades_out << "mode\t" << ModeName(config_.mode) << "\n";
        trades_out << "kind\ttime\tinstrument\tsign\tqty\tprice\tfee\trealized\tnet\topen\tclose\treason\n";
        for (std::size_t i = flushed_fills_; i < fills_.size(); ++i) {
            const TapeFill& fill = fills_[i];
            const int sign = fill.qty < 0.0 ? -1 : 1;
            trades_out << "fill\t" << fill.time << "\t" << fill.instrument << "\t" << sign << "\t" << std::abs(fill.qty)
                       << "\t" << fill.price << "\t" << fill.fee << "\t" << fill_realized_[i] << "\t\t\t\t\n";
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
    double first_time = 0;
    double last_time = 0;
    for (const ClosedTradeNote& trade : trades_) {
        closed_net += trade.net_pnl;
    }
    if (!fills_.empty()) {
        first_time = fills_.front().time;
        last_time = fills_.back().time;
    } else if (!trades_.empty()) {
        first_time = trades_.front().open_time;
        last_time = trades_.back().close_time;
    }
    const double span = last_time - first_time;
    int open_positions = 0;
    for (const RuntimePosition& position : runtime_.positions) {
        if (std::abs(position.qty) > 1e-9) {
            ++open_positions;
        }
    }
    std::ofstream summary(dir + "/summary.txt", std::ios::trunc);
    if (!summary) {
        return StoreStatus::Io;
    }
    summary << "mode " << ModeName(config_.mode) << "\n";
    summary << "sample " << config_.sample_id << "\n";
    summary << "fills " << fills_.size() << "\n";
    summary << "closed_trades " << trades_.size() << "\n";
    summary << "first ";
    WriteDouble(summary, first_time);
    summary << "\nlast ";
    WriteDouble(summary, last_time);
    summary << "\nspan ";
    WriteDouble(summary, span);
    summary << "\n";
    if (fills_.size() >= 2 && span > 0.0) {
        summary << "mean_gap ";
        WriteDouble(summary, span / static_cast<double>(fills_.size() - 1));
        summary << "\nfills_per_unit ";
        WriteDouble(summary, static_cast<double>(fills_.size()) / span);
        summary << "\n";
    } else {
        summary << "mean_gap -\nfills_per_unit -\n";
    }
    summary << "realized_pnl ";
    WriteDouble(summary, runtime_.realized_pnl);
    summary << "\nfees ";
    WriteDouble(summary, runtime_.fees);
    summary << "\nclosed_net ";
    WriteDouble(summary, closed_net);
    summary << "\nopen_positions " << open_positions << "\n";
    summary << "note in_sample_pnl_of_orders_sent\n";
    summary << "note not_a_test_set\n";
    summary << "note not_a_search_over_policy\n";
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
    const double signed_qty = fill.qty;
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
    ApplyInventory(position->qty, position->avg, position->realized, signed_qty, fill.price);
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
    out << "format " << kStrategyStoreVersion << "\n";
    const StrategyConfig& initial = captured_ ? initial_config_ : config_;
    const std::vector<double>& initial_beta = captured_ ? initial_beta_ : model_.har_beta;
    out << "strategy_version " << initial.strategy_version << "\n";
    out << "sample " << initial.sample_id << "\n";
    out << "mode_initial " << ModeName(initial.mode) << "\n";
    out << "mode_final " << ModeName(config_.mode) << "\n";
    if (config_.dump_parameters) {
        out << "process_var_initial ";
        WriteDouble(out, initial.process_var);
        out << "\nprocess_var_final ";
        WriteDouble(out, config_.process_var);
        out << "\nthreshold_initial ";
        WriteDouble(out, initial.threshold_multiplier);
        out << "\nthreshold_final ";
        WriteDouble(out, config_.threshold_multiplier);
        out << "\nbeta_initial " << initial_beta.size();
        for (const double beta : initial_beta) {
            out << " ";
            WriteDouble(out, beta);
        }
        out << "\nbeta_final " << model_.har_beta.size();
        for (const double beta : model_.har_beta) {
            out << " ";
            WriteDouble(out, beta);
        }
        out << "\nhistory " << history_.size() << "\n";
        for (const ParameterChange& change : history_) {
            out << "change ";
            WriteDouble(out, change.time);
            out << " " << change.index << " " << change.name << " ";
            WriteDouble(out, change.previous);
            out << " ";
            WriteDouble(out, change.next);
            out << "\n";
        }
    }
    if (config_.dump_trades) {
        out << "orders " << journal_orders_.size() << "\n";
        for (const RuntimeOrder& order : journal_orders_) {
            out << "order " << order.id << " " << order.instrument << " " << order.sign << " " << order.leaves << " ";
            WriteDouble(out, order.price);
            out << " " << (order.option ? 1 : 0) << "\n";
        }
        out << "fills " << fills_.size() << "\n";
        for (const TapeFill& fill : fills_) {
            out << "fill ";
            WriteDouble(out, fill.time);
            out << " " << fill.instrument << " ";
            WriteDouble(out, fill.qty);
            out << " ";
            WriteDouble(out, fill.price);
            out << " ";
            WriteDouble(out, fill.fee);
            out << "\n";
        }
        out << "realized ";
        WriteDouble(out, runtime_.realized_pnl);
        out << "\nfees ";
        WriteDouble(out, runtime_.fees);
        out << "\n";
    }
    if (config_.dump_trade_analytics) {
        out << "trades " << trades_.size() << "\n";
        for (const ClosedTradeNote& trade : trades_) {
            out << "trade ";
            WriteDouble(out, trade.open_time);
            out << " ";
            WriteDouble(out, trade.close_time);
            out << " ";
            WriteDouble(out, trade.expected_pnl);
            out << " ";
            WriteDouble(out, trade.conservative_pnl);
            out << " ";
            WriteDouble(out, trade.forecast_rv);
            out << " ";
            WriteDouble(out, trade.realized_rv);
            out << " ";
            WriteDouble(out, trade.break_even_rv);
            out << " ";
            WriteDouble(out, trade.entry.iv);
            out << " ";
            WriteDouble(out, trade.exit_greeks.iv);
            out << " ";
            WriteDouble(out, trade.entry.delta);
            out << " ";
            WriteDouble(out, trade.exit_greeks.delta);
            out << " ";
            WriteDouble(out, trade.hedge_threshold);
            out << " " << trade.hedge_count << " ";
            WriteDouble(out, trade.expected_cost);
            out << " ";
            WriteDouble(out, trade.actual_cost);
            out << " " << trade.open_reason << " " << trade.close_reason << " ";
            WriteDouble(out, trade.net_pnl);
            out << "\n";
        }
    }
    return out ? StoreStatus::Ok : StoreStatus::Io;
}

}  // namespace te
