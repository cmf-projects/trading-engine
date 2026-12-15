#include "feed_fixture.hpp"
#include "app/estimator_feed.hpp"
#include "log/log.hpp"

#include <algorithm>
#include <fstream>
#include <iostream>
#include <sstream>

namespace {
using namespace transport;
using te::test::Require;
constexpr std::uint64_t kSecond = 1'000'000'000;
constexpr auto kFuture = "FCEU_20260615";
constexpr auto kCall = "EUCO_20260615_C_100";
constexpr auto kPut = "EUCO_20260615_P_100";

std::string Read(const std::filesystem::path& path) {
    std::ifstream file(path);
    Require(file.good(), "missing " + path.string());
    return {std::istreambuf_iterator<char>(file), {}};
}

te::Config Config(const std::filesystem::path& root, std::string id) {
    te::Config cfg;
    cfg.population_id = std::move(id);
    cfg.uds_path = (root / "venue.sock").string();
    cfg.fut_dataset = "future";
    cfg.opt_dataset = "option";
    cfg.dump_dir = root.string();
    cfg.tick_size = "0.01";
    cfg.run_task = "estimator";
    cfg.estimator.enabled = true;
    cfg.estimator.horizons_seconds = {60};
    cfg.estimator.models = {{.id = "persistence", .kind = "persistence", .min_observations = 1}};
    cfg.market_time.option_expiry_minute = cfg.market_time.future_expiry_minute = 1440;
    cfg.market_time.option_last_trade_minute = cfg.market_time.future_last_trade_minute = 1440;
    // Pure mode must neither load this unavailable checkpoint nor trade.
    cfg.smile.dynamics.mode = "frozen";
    cfg.smile.dynamics.model_path = (root / "absent-model.json").string();
    cfg.qty = 100;
    cfg.position_limit = 100;
    return cfg;
}

void Replay(const std::filesystem::path& root) {
    const auto cfg = Config(root, "iv-feed");
    te::MarketTime clock;
    clock.Configure(cfg.market_time);
    const auto start = clock.Expiry(20260615) - 3600 * kSecond;
    for (int repeat = 0; repeat < 2; ++repeat) {
        const auto result = te::test::RunFeedFixture(cfg, cfg.uds_path, cfg.population_id,
            [&](SpscBus& bus, const auto& receive, const auto& payload) {
                Require(receive() == BusMsgType::Open, "missing Open");
                BusOpen open;
                Require(DecodeBusOpen(payload.data(), payload.size(), open), "bad Open");
                Require(open.slots.size() == 1 && open.components.size() == 2, "wrong Open components");
                Require(bus.TrySend(BusMsgType::OpenAck, EncodeBusOpenAck(MakeBusOpenOk(cfg.population_id, 1))), "OpenAck");
                // The option can become visible before its underlying future.
                BusTick early{};
                early.pop_ts_ns = start - 60 * kSecond;
                BusSlotTick only_option{};
                only_option.slot_id = 1;
                only_option.books = {{kCall, BusBookPatchKind::Keyframe, {{{0, 10}, 5}}, {{{0, 10}, 5}}}};
                only_option.n_books = 1;
                early.slots.push_back(std::move(only_option));
                Require(bus.TrySend(BusMsgType::Tick, EncodeBusTick(early)), "early option Tick");
                Require(receive() == BusMsgType::Advance, "option-before-future failed");
                for (int i = 0; i < 3; ++i) {
                    BusTick tick{};
                    tick.pop_ts_ns = start + i * 60 * kSecond;
                    BusSlotTick slot{};
                    slot.slot_id = 1;
                    const BusPrice option{0, 10 + i};
                    slot.books = {
                        {kFuture, BusBookPatchKind::Keyframe, {{{100, 0}, 5}}, {{{100, 0}, 5}}},
                        {kCall, BusBookPatchKind::Keyframe, {{option, 5}}, {{option, 5}}},
                        {kPut, BusBookPatchKind::Keyframe, {{option, 5}}, {{option, 5}}},
                    };
                    slot.n_books = static_cast<std::uint32_t>(slot.books.size());
                    tick.slots.push_back(std::move(slot));
                    Require(bus.TrySend(BusMsgType::Tick, EncodeBusTick(tick)), "Tick send");
                    Require(receive() == BusMsgType::Advance, "estimator mode emitted orders or failed");
                }
                Require(bus.TrySend(BusMsgType::End, {}), "End send");
                Require(receive() == BusMsgType::Close, "missing Close");
            });
        Require(result.ok, "feed failed: " + result.error);
        Require(result.orders == 0 && result.ticks == 4, "estimator task traded");
        const auto directory = root / cfg.population_id / "1" / "estimator";
        const auto instruments = Read(directory / "instruments.tsv");
        Require(instruments.find(kCall) != std::string::npos && instruments.find(kPut) != std::string::npos,
                "must observe both call and put independently of strategy positions");
        const auto forecasts = Read(directory / "forecasts.tsv");
        Require(std::count(forecasts.begin(), forecasts.end(), '\n') == 8, "repeat run mixed forecasts");
        const auto observed = Read(directory / "observations.tsv");
        Require(observed.find("missing_underlying") != std::string::npos, "missing early-underlying status");
        const auto scores = Read(directory / "scores.tsv");
        Require(scores.find("scored") != std::string::npos && scores.find("unfinished_horizon") != std::string::npos,
                "missing completed or unfinished targets");
        Require(!std::filesystem::exists(root / cfg.population_id / "1" / "model.toml"), "pure mode wrote strategy model");
        const auto provenance = Read(directory / "manifest.json");
        Require(provenance.find("Black76") != std::string::npos && provenance.find("future") != std::string::npos,
                "missing valuation or dataset provenance");
    }
}

void RvGridUsesOnlyVisibleQuotes(const std::filesystem::path& root) {
    auto cfg = Config(root, "rv-feed");
    cfg.estimator.target = "rv";
    cfg.estimator.models = {{.id = "rolling", .kind = "rolling", .min_observations = 1}};
    cfg.estimator.max_quote_age_seconds = 60;
    te::MarketTime clock;
    clock.Configure(cfg.market_time);
    const auto start = clock.Expiry(20260615) - 3600 * kSecond;
    const auto result = te::test::RunFeedFixture(cfg, cfg.uds_path, cfg.population_id,
        [&](SpscBus& bus, const auto& receive, const auto&) {
            Require(receive() == BusMsgType::Open, "RV Open");
            Require(bus.TrySend(BusMsgType::OpenAck, EncodeBusOpenAck(MakeBusOpenOk(cfg.population_id, 1))), "RV OpenAck");
            for (const auto& [seconds, price] : {std::pair{0, 100}, {90, 110}, {120, 121}, {180, 121}}) {
                BusTick tick{};
                tick.pop_ts_ns = start + seconds * kSecond;
                BusSlotTick slot{};
                slot.slot_id = 1;
                const BusPrice mid{price, 0};
                slot.books = {
                    {kFuture, BusBookPatchKind::Keyframe, {{mid, 5}}, {{mid, 5}}},
                    {kCall, BusBookPatchKind::Keyframe, {{{1, 0}, 5}}, {{{1, 0}, 5}}},
                };
                slot.n_books = static_cast<std::uint32_t>(slot.books.size());
                tick.slots.push_back(std::move(slot));
                Require(bus.TrySend(BusMsgType::Tick, EncodeBusTick(tick)), "RV Tick");
                Require(receive() == BusMsgType::Advance, "RV run emitted orders or failed");
            }
            Require(bus.TrySend(BusMsgType::End, {}), "RV End");
            Require(receive() == BusMsgType::Close, "RV Close");
        });
    Require(result.ok && result.orders == 0, "RV replay failed: " + result.error);
    const auto directory = root / cfg.population_id / "1" / "estimator";
    const auto observed = Read(directory / "observations.tsv");
    const auto grid = std::to_string(start + 60 * kSecond);
    Require(observed.find(grid + "\t" + kFuture + "\t100\t60000\t") != std::string::npos,
            "first crossed grid point used a future quote or lost the visible book");
    Require(observed.find(kCall) == std::string::npos, "RV journal observed option prices");
    const auto scores = Read(directory / "scores.tsv");
    Require(scores.find("\tscored\t") != std::string::npos &&
            scores.find("\tunfinished_horizon\t") != std::string::npos, "RV score statuses");
}

void EmptyDumpDirectory(const std::filesystem::path& root) {
    auto cfg = Config(root, "iv-default-dump");
    cfg.dump_dir.clear();
    cfg.smile.dynamics.mode = "disabled";
    const auto previous = std::filesystem::current_path();
    struct RestoreDirectory {
        std::filesystem::path path;
        ~RestoreDirectory() { std::filesystem::current_path(path); }
    } restore{previous};
    std::filesystem::current_path(root);
    const auto result = te::test::RunFeedFixture(cfg, cfg.uds_path, cfg.population_id,
        [&](SpscBus& bus, const auto& receive, const auto&) {
            Require(receive() == BusMsgType::Open, "default dump Open");
            Require(bus.TrySend(BusMsgType::OpenAck, EncodeBusOpenAck(MakeBusOpenOk(cfg.population_id, 1))), "default dump OpenAck");
            BusTick tick{};
            tick.pop_ts_ns = kSecond;
            BusSlotTick slot{};
            slot.slot_id = 1;
            tick.slots.push_back(std::move(slot));
            Require(bus.TrySend(BusMsgType::Tick, EncodeBusTick(tick)), "default dump Tick");
            Require(receive() == BusMsgType::Advance, "default dump Advance");
            Require(bus.TrySend(BusMsgType::End, {}), "default dump End");
            Require(receive() == BusMsgType::Close, "default dump Close");
        });
    Require(result.ok, "empty dump_dir feed failed: " + result.error);
    const auto slot_dir = root / "dump" / cfg.population_id / "1";
    Require(std::filesystem::exists(slot_dir / "summary.txt") &&
            std::filesystem::exists(slot_dir / "estimator" / "manifest.json"),
            "estimator outputs must share the default locked dump directory");
    Require(!std::filesystem::exists(root / cfg.population_id), "journal escaped default dump directory");
    const auto replay = te::LoadPopulationConfig((slot_dir / "config.toml").string());
    Require(replay.slots.front().dump_dir == "dump", "written default-directory config is not replayable");
}

void OutputFailure(const std::filesystem::path& root) {
    const auto cfg = Config(root, "iv-output-error");
    const auto directory = root / cfg.population_id / "1" / "estimator" / "forecasts.tsv";
    std::filesystem::create_directories(directory);
    const auto result = te::test::RunFeedFixture(cfg, cfg.uds_path, cfg.population_id,
        [&](SpscBus&, const auto& receive, const auto&) {
            Require(receive() == BusMsgType::Close, "initialization error must close population before Open");
        });
    Require(!result.ok && result.error.find("forecasts.tsv") != std::string::npos,
            "journal output failure must fail the feed");
}

} // namespace

int main() {
    const auto root = std::filesystem::path("/tmp") / ("te-estimator-feed-" + std::to_string(getpid()));
    try {
        std::filesystem::create_directories(root);
        Replay(root);
        RvGridUsesOnlyVisibleQuotes(root);
        EmptyDumpDirectory(root);
        OutputFailure(root);
        std::filesystem::remove_all(root);
        std::cout << "ok\n";
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        std::filesystem::remove_all(root);
        return 1;
    }
}
