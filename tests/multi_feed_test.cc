#include "feed_fixture.hpp"
#include "log/log.hpp"

#include <algorithm>
#include <array>
#include <cstdlib>
#include <fstream>
#include <iostream>
#include <map>
#include <ranges>

namespace {

using namespace transport;
using te::test::Require;
constexpr std::uint64_t kMs = 1'000'000;
constexpr auto kFuture = "FCEU_20260615";
constexpr auto kOption = "EUCO_20260615_C_100";

te::PopulationConfig MakeConfig(const std::filesystem::path& root, const std::string& id) {
    te::PopulationConfig population;
    population.multi = true;
    for (const std::uint32_t slot : {7, 1, 8}) {
        te::Config cfg;
        cfg.slot_id = slot;
        cfg.strategy_name = "test";
        cfg.variant_name = "v" + std::to_string(slot);
        cfg.population_id = id;
        cfg.uds_path = (root / "venue.sock").string();
        cfg.dump_dir = root.string();
        cfg.opt_dataset = "option";
        cfg.fut_dataset = "future";
        cfg.has_strategy = true;
        cfg.entry_mode = te::EntryMode::ExpectedPnl;
        cfg.exit_mode = te::ExitMode::HoldVsClose;
        cfg.holding_seconds = 3600;
        cfg.qty = cfg.position_limit = slot == 1 ? 2 : slot == 7 ? 1 : 0;
        cfg.rv_bars = 1;
        cfg.hedge_band = 10;
        cfg.hedge_cost.enabled = false;
        cfg.step_ns = 100 * kMs;
        cfg.md_lag_ns = slot * kMs;
        cfg.delta_ns = 250 * kMs;
        cfg.market_time.timezone = "Europe/Berlin";
        cfg.market_time.option_expiry_minute = cfg.market_time.future_expiry_minute = 960;
        cfg.market_time.option_last_trade_minute = cfg.market_time.future_last_trade_minute = 900;
        population.slots.push_back(cfg);
    }
    return population;
}

std::string Read(const std::filesystem::path& path) {
    std::ifstream stream(path);
    Require(stream.good(), "missing file " + path.string());
    return std::string(std::istreambuf_iterator<char>(stream), {});
}

void CheckMixedEnd(const std::filesystem::path& root) {
    const std::string id = "multi-feed";
    const auto cfg = MakeConfig(root, id);
    te::MarketTime clock;
    clock.Configure(cfg.slots.front().market_time);
    const auto cutoff = clock.LastTrade(20260615);
    const auto entry_at = cutoff - 9000 * kMs;
    const auto close_at = cutoff - 700 * kMs;
    const auto result = te::test::RunFeedFixture(cfg, cfg.slots.front().uds_path, id,
        [&](SpscBus& bus, const auto& receive, const auto& payload) {
            Require(receive() == BusMsgType::Open, "missing Open");
            BusOpen open;
            Require(DecodeBusOpen(payload.data(), payload.size(), open), "bad Open");
            Require(open.components.size() == 2 && open.slots.size() == 3, "wrong shared feed or slots");
            for (const auto& slot : cfg.slots) {
                const auto row = std::ranges::find(open.slots, slot.slot_id, &BusSlotConfig::slot_id);
                Require(row != open.slots.end() && row->md_lag_ns == slot.md_lag_ns && row->delta_ns == slot.delta_ns,
                        "slot timing differs from config");
            }
            Require(bus.TrySend(BusMsgType::OpenAck, EncodeBusOpenAck(MakeBusOpenOk(id, 3))), "OpenAck failed");

            std::map<std::uint32_t, std::vector<BusTrade>> fills;
            auto order = std::array<std::uint32_t, 3>{1, 8, 7};
            const auto tick = [&](std::uint64_t time, BusPrice future_price, bool initial = false) {
                BusTick frame{};
                frame.pop_ts_ns = time;
                const BusBookUpdate future{kFuture, BusBookPatchKind::Keyframe, {{future_price, 5}}, {{future_price, 5}}};
                const BusBookUpdate option{kOption, BusBookPatchKind::Keyframe, {{{0, 45}, 5}}, {{{0, 45}, 5}}};
                if (initial) {
                    frame.books = {future};
                    frame.n_books = 1;
                }
                std::ranges::reverse(order);
                for (auto slot : order) {
                    BusSlotTick row{};
                    row.slot_id = slot;
                    if (!initial) row.books.push_back(future);
                    // The idle slot never receives the option.
                    if (slot != 8) row.books.push_back(option);
                    row.n_books = static_cast<std::uint32_t>(row.books.size());
                    row.trades.swap(fills[slot]);
                    frame.slots.push_back(std::move(row));
                }
                Require(bus.TrySend(BusMsgType::Tick, EncodeBusTick(frame)), "Tick failed");
                BusOrderBatch batch;
                auto reply = receive();
                if (reply == BusMsgType::OrderBatch) {
                    Require(DecodeBusOrderBatch(payload.data(), payload.size(), batch), "bad OrderBatch");
                    Require(bus.TrySend(BusMsgType::OrdersAck, EncodeBusOrdersAck({.status = AckStatus::Ok, .message = {}})),
                            "OrdersAck failed");
                    reply = receive();
                }
                Require(reply == BusMsgType::Advance, "expected exactly one batch before Advance");
                return batch.orders;
            };

            Require(tick(entry_at - 60'000 * kMs, {100, 0}, true).empty(), "unexpected warmup order");
            const auto buys = tick(entry_at, {100, 40});
            Require(buys.size() == 2, "expected both entry orders in the same batch");
            Require(buys.front().client_order_id == buys.back().client_order_id, "expected independent local IDs");
            for (const auto& b : buys) {
                Require((b.slot_id == 1 || b.slot_id == 7) && b.component_id == kOption && b.side == BusSide::Buy,
                        "entry order assigned to wrong slot or leg");
                Require(b.qty == (b.slot_id == 1 ? 2u : 1u), "wrong order size");
                fills[b.slot_id].push_back({b.client_order_id, BusExecType::Fill, kOption, b.price, 1, b.qty - 1});
                if (b.qty > 1) fills[b.slot_id].push_back({b.client_order_id, BusExecType::Cancel, kOption, {}, 0, 0});
            }
            for (auto time = entry_at + 300 * kMs; time < close_at; time += 100 * kMs) {
                Require(tick(time, {100, 40}).empty(), "premature exit or duplicated entry");
            }
            const auto sells = tick(close_at, {100, 40});
            Require(sells.size() == 2, "missing exit IOC");
            for (const auto& sell : sells) {
                Require(sell.side == BusSide::Sell && sell.qty == 1 && sell.component_id == kOption, "incorrect exit");
                if (sell.slot_id == 7) {
                    fills[7].push_back({sell.client_order_id, BusExecType::Fill, kOption, sell.price, 1, 0});
                }
            }
            Require(tick(close_at + 300 * kMs, {100, 40}).empty(), "order after final close");
            Require(bus.TrySend(BusMsgType::End, {}), "End failed");
        });
    Require(!result.ok && result.error.contains("final trading window"), "expected unfinished exit in slot 1");
    const auto dir = root / id;
    Require(Read(dir / "1/summary.txt").contains("open_positions 1\n"), "slot 1 lost its long");
    Require(Read(dir / "7/summary.txt").contains("open_positions 0\n"), "slot 7 is still long");
    Require(Read(dir / "7/summary.txt").contains("fills 2\n"), "slot 7 fill count is wrong");
    Require(Read(dir / "8/summary.txt").contains("fills 0\n"), "idle slot inherited a fill");
    Require(!Read(dir / "8/trades_train.tsv").contains("\nfill\t"), "idle slot has a trade");
    Require(!result.books.Find(8, kOption), "slot 8 saw another slot's option");
    const auto index = Read(dir / "strategies.tsv");
    for (auto [slot, status] : {std::pair{1, "error"}, {7, "ok"}, {8, "ok"}}) {
        auto n = std::to_string(slot);
        Require(index.contains("test\tv" + n + "\t" + n + "\t" + n + "/\t" + status + "\t"),
                "wrong index row for slot " + n);
    }
}

void CheckFailedModelReload(const std::filesystem::path& root) {
    const std::string id = "failed-model-load";
    auto cfg = MakeConfig(root, id);
    for (auto& slot : cfg.slots) slot.strategy_mode = "frozen";
    auto& failed = cfg.slots.front();
    failed.smile.approximation = "svi";
    failed.smile.dynamics.mode = "frozen";
    failed.smile.dynamics.model_path = (root / "missing-checkpoint.json").string();

    const auto dir = root / id / std::to_string(failed.slot_id);
    std::filesystem::create_directories(dir);
    for (const char* name : {"summary.txt", "trades_frozen.tsv", "model.toml", "svi_fits.tsv"}) {
        std::ofstream(dir / name) << "previous run";
    }
    const auto result = te::test::RunFeedFixture(cfg, failed.uds_path, id,
        [&](SpscBus&, const auto& receive, const auto&) {
            Require(receive() == BusMsgType::Close, "failed initialization should close the venue queues");
        });
    Require(!result.ok && result.ticks == 0, "opened a population with a missing checkpoint");
    Require(Read(dir / "summary.txt").contains("fills 0\n"), "old slot summary survived failed initialization");
    const auto trades = Read(dir / "trades_frozen.tsv");
    Require(trades.contains("time_ns") && !trades.contains("previous run"), "stale executions after load failure");
    Require(!std::filesystem::exists(dir / "model.toml"), "uninitialized slot advertised a model");
    Require(!std::filesystem::exists(dir / "svi_fits.tsv"), "uninitialized slot retained stale diagnostics");
    Require(Read(dir / "config.toml").contains("missing-checkpoint.json"), "missing effective config after failure");
    const auto index = Read(root / id / "strategies.tsv");
    Require(index.contains("7/\terror\t0\t") && index.contains("1/\tincomplete\t0\t"),
            "incorrect slot outcomes after failed initialization");
}

enum class Fault { AckCount, AckId, Missing, Duplicate, Unknown, ShortSecond };

void CheckInvalidFrame(const std::filesystem::path& root, Fault fault) {
    const std::string id = "fault-" + std::to_string(static_cast<int>(fault));
    const auto cfg = MakeConfig(root, id);
    const auto result = te::test::RunFeedFixture(cfg, cfg.slots.front().uds_path, id,
        [&](SpscBus& bus, const auto& receive, const auto&) {
            Require(receive() == BusMsgType::Open, "missing Open");
            const auto ack = MakeBusOpenOk(fault == Fault::AckId ? "other" : id, fault == Fault::AckCount ? 1 : 3);
            Require(bus.TrySend(BusMsgType::OpenAck, EncodeBusOpenAck(ack)), "OpenAck failed");
            BusTick tick{};
            tick.pop_ts_ns = 1000;
            for (auto slot : {1u, 7u, 8u}) tick.slots.push_back({.slot_id = slot, .books = {}, .trades = {}});
            if (fault == Fault::ShortSecond) {
                Require(bus.TrySend(BusMsgType::Tick, EncodeBusTick(tick)), "first Tick failed");
                Require(receive() == BusMsgType::Advance, "valid first Tick did not advance");
                tick.pop_ts_ns = 2000;
            }
            if (fault == Fault::Missing || fault == Fault::ShortSecond) tick.slots.pop_back();
            if (fault == Fault::Duplicate) tick.slots.back().slot_id = 1;
            if (fault == Fault::Unknown) tick.slots.back().slot_id = 42;
            Require(bus.TrySend(BusMsgType::Tick, EncodeBusTick(tick)), "Tick failed");
            Require(bus.TrySend(BusMsgType::End, {}), "End failed");
        });
    Require(!result.ok && result.ticks == (fault == Fault::ShortSecond ? 1 : 0), "accepted invalid frame " + id);
    if (fault == Fault::ShortSecond) {
        Require(result.error.contains("missing slot 8") && result.error.contains("2000"),
                "missing slot ID or time after shortened second Tick");
    }
}
}  // namespace

int main() {
    te::InitLogging();
    char pattern[] = "/tmp/multi-feed-XXXXXX";
    const auto* path = mkdtemp(pattern);
    if (!path) return 1;
    try {
        CheckMixedEnd(path);
        CheckFailedModelReload(path);
        for (auto fault : {Fault::AckCount, Fault::AckId, Fault::Missing, Fault::Duplicate, Fault::Unknown, Fault::ShortSecond}) {
            CheckInvalidFrame(path, fault);
        }
    } catch (const std::exception& error) {
        std::cerr << path << ": " << error.what() << '\n';
        return 1;
    }
    std::filesystem::remove_all(path);
}
