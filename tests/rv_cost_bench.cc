#include "rv_cost.hpp"
#include "rv_cost_model.hpp"

#include "app/estimator_feed.hpp"
#include "book/chain.hpp"
#include "estimator_comparison.hpp"
#include "transport/bus_framing.hpp"

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <stdexcept>
#include <string_view>
#include <sys/resource.h>

namespace rv_cost {
namespace {

namespace fs = std::filesystem;
constexpr std::uint64_t kMinute = 60'000'000'000;
constexpr int kTicks = 480;

te::Config Select(const std::string& path, const std::string& model, const fs::path& output) {
    auto cfg = te::LoadConfig(path);
    auto& settings = cfg.estimator;
    if (cfg.run_task != "estimator" || settings.target != "rv" || settings.ensemble ||
        settings.start != "cold" || settings.learning != "frozen" || !settings.checkpoint_out.empty() ||
        settings.sample_seconds != 60 || settings.forecast_seconds != 60 ||
        settings.horizons_seconds != std::vector{300, 900, 1800} || cfg.tick_size != "0.0001")
        throw std::runtime_error("expected the cold frozen one-minute RV example catalog");
    const auto selected = std::ranges::find(settings.models, model, &te::EstimatorModelSettings::id);
    if (selected == settings.models.end()) throw std::runtime_error("unknown RV model: " + model);
    settings.models = {*selected};
    settings.model_id = model;
    cfg.fut_dataset = "synthetic-rv";
    cfg.opt_dataset = "unused";
    cfg.population_id = "rv-cost";
    cfg.slot_id = 1;
    cfg.step_ns = kMinute;
    cfg.dump_dir = output.string();
    return cfg;
}

// Generation, wire encoding and copying snapshots are fixture costs. Decode
// and book updates run exactly once per frame, outside the estimator slot.
template<bool Timed>
std::vector<Frame> Tape(Metrics& metrics) {
    using namespace transport;
    const std::string ids[]{"FCEU_20260615", "FCEU_20260616", "FCEU_20260617", "FCEU_20260618"};
    const auto start = (te::CalendarDays(20260611) * 1440 + 540) * kMinute;
    std::vector<Frame> frames;
    frames.reserve(kTicks);
    te::Books books;
    books.Prepare(1, ids);
    BusTick decoded{};
    Ns decode{}, apply{};
    std::uint32_t seed = 19;
    for (int i = 0; i < kTicks; ++i) {
        BusTick tick{};
        tick.pop_ts_ns = start + i * kMinute;
        auto& slot = tick.slots.emplace_back();
        slot.slot_id = 1;
        for (const auto& id : ids) {
            seed = 1664525u * seed + 1013904223u;
            const BusPrice mid{100 + static_cast<int>(slot.books.size()), (seed >> 16) % 400};
            slot.books.push_back({id, BusBookPatchKind::Keyframe, {{mid, 5}}, {{mid, 5}}});
        }
        slot.n_books = slot.books.size();
        const auto bytes = EncodeBusTick(tick);
        Clock::time_point before;
        if constexpr (Timed) before = Clock::now();
        if (!DecodeBusTick(bytes.data(), bytes.size(), decoded)) throw std::runtime_error("invalid tape");
        if constexpr (Timed) {
            decode += Clock::now() - before;
            before = Clock::now();
        }
        books.Apply(decoded);
        if constexpr (Timed) apply += Clock::now() - before;
        frames.push_back({decoded.pop_ts_ns, books.At(1)});
    }
    if constexpr (Timed) {
        metrics.push_back({"decode", frames.size(), decode});
        metrics.push_back({"apply", frames.size(), apply});
    }
    return frames;
}

std::uint64_t PeakKiB() {
#ifdef __linux__
    // VmHWM starts at exec, excluding the parent runner's address space.
    std::ifstream status("/proc/self/status");
    for (std::string field; status >> field;) {
        if (field == "VmHWM:") {
            std::uint64_t value;
            std::string unit;
            if (status >> value >> unit && unit == "kB") return value;
            break;
        }
        std::string rest;
        std::getline(status, rest);
    }
    throw std::runtime_error("cannot read VmHWM from /proc/self/status");
#else
    rusage usage{};
    if (getrusage(RUSAGE_SELF, &usage)) throw std::runtime_error("getrusage failed");
#ifdef __APPLE__
    return usage.ru_maxrss / 1024;
#else
    return usage.ru_maxrss;
#endif
#endif
}

void RunSlot(const te::Config& cfg, const std::vector<Frame>& frames) {
    te::EstimatorFeed feed;
    if (auto status = feed.Begin(cfg); !status) throw std::runtime_error(status.error());
    for (const auto& frame : frames)
        if (auto status = feed.OnTick(frame.books, frame.time); !status) throw std::runtime_error(status.error());
    if (auto status = feed.Finish(frames.back().time); !status) throw std::runtime_error(status.error());
}

// Replay already formatted data. This includes open/write/close, not
// conversion to TSV, an fsync or the evaluator's work.
Metric WriteBytes(const fs::path& dir) {
    Metric result{"write", 0, {}};
    const auto copy = dir.parent_path() / "write.tmp";
    for (const auto name : {"instruments.tsv", "observations.tsv", "forecasts.tsv", "scores.tsv"}) {
        const auto file = dir / name;
        std::string data(fs::file_size(file), '\0');
        std::ifstream input(file, std::ios::binary);
        if (!input.read(data.data(), data.size())) throw std::runtime_error("cannot read " + file.string());
        const auto start = Clock::now();
        std::ofstream out(copy, std::ios::binary);
        out.write(data.data(), data.size());
        out.close();
        result.elapsed += Clock::now() - start;
        if (!out || fs::file_size(copy) != data.size()) throw std::runtime_error("write replay failed");
        result.operations += data.size();
        fs::remove(copy);
    }
    return result;
}

std::size_t Verify(const fs::path& dir, const Predictions& expected) {
    const auto rows = te::test::comparison::ReadRows(dir / "forecasts.tsv");
    if (rows.size() != expected.size()) throw std::runtime_error("wrong number of forecasts");
    std::size_t issued = 0;
    for (std::size_t i = 0; i < rows.size(); ++i) {
        const auto& row = rows[i];
        const auto& value = row.at("predicted_variance");
        const auto& pred = expected[i];
        if (row.at("future_id") != pred.future || std::stoull(row.at("origin_ts_ns")) != pred.time ||
            std::stoi(row.at("horizon_seconds")) != pred.seconds ||
            row.at("model_status") != (pred.variance ? "ok" : "warmup") ||
            row.at("status") != (pred.variance ? "ok" : "warmup") || value.empty() != !pred.variance ||
            (pred.variance && std::stod(value) != *pred.variance))
            throw std::runtime_error("slot and model disagree on forecast " + std::to_string(i + 1));
        issued += pred.variance.has_value();
    }
    if (!issued) throw std::runtime_error("no issued forecasts");
    return issued;
}

void Run(const te::Config& cfg, const fs::path& output, bool control) {
    if (!fs::create_directories(output)) throw std::runtime_error("output already exists");
    Metrics metrics;
    if (control) {
        RunSlot(cfg, Tape<false>(metrics));
        return;
    }
    const auto frames = Tape<true>(metrics);
    const auto before = PeakKiB();
    const auto start = Clock::now();
    RunSlot(cfg, frames);
    const auto elapsed = Clock::now() - start;
    const auto peak = PeakKiB();
    metrics.push_back({"slot", frames.size(), elapsed});
    const auto dir = output / cfg.population_id / "1" / "estimator";
    metrics.push_back(WriteBytes(dir));
    const auto predictions = MeasureModels(cfg, frames, metrics);
    // Use this as a scale for interpreting short intervals, not a correction.
    Ns baseline{};
    for (std::size_t i = 0; i < predictions.size(); ++i) {
        const auto begin = Clock::now();
        baseline += Clock::now() - begin;
    }
    metrics.push_back({"clock", predictions.size(), baseline});
    const auto issued = Verify(dir, predictions);

    std::ofstream out(output / "metrics.tsv");
    out << "model_id\tstage\toperations\ttotal_ns\trss_before_kib\trss_peak_kib\tissued\n";
    for (const auto& row : metrics)
        out << cfg.estimator.models.front().id << '\t' << row.stage << '\t' << row.operations << '\t'
            << row.elapsed.count() << '\t' << before << '\t' << peak << '\t' << issued << '\n';
    out.close();
    if (!out) throw std::runtime_error("cannot write metrics");
}

}  // namespace
}  // namespace rv_cost

int main(int argc, char** argv) {
    try {
        if (argc != 4 && !(argc == 5 && std::string_view(argv[4]) == "--control"))
            throw std::runtime_error("usage: rv_cost_bench CATALOG MODEL_ID NEW_DIRECTORY [--control]");
        rv_cost::Run(rv_cost::Select(argv[1], argv[2], argv[3]), argv[3], argc == 5);
    } catch (const std::exception& e) {
        std::cerr << e.what() << '\n';
        return 1;
    }
}
