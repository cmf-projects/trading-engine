#include "feed_fixture.hpp"
#include "estimator/checkpoint.hpp"
#include "log/log.hpp"

#include <algorithm>
#include <array>
#include <cstdlib>
#include <fstream>
#include <iostream>
#include <map>
#include <ranges>
#include <regex>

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

struct ReplayOutputs {
    std::vector<std::vector<std::uint8_t>> order_batches;
    std::map<std::filesystem::path, std::string> files;
};

ReplayOutputs CheckMixedEnd(const std::filesystem::path& root, std::uint32_t workers,
                            const std::string& capabilities = {}) {
    ReplayOutputs outputs;
    const std::string id = "multi-feed";
    auto cfg = MakeConfig(root, id);
    cfg.workers = workers;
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
            Require(!open.slot_observations, "requested slot flags from a legacy venue");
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
                const BusPrice option_price = time > close_at ? BusPrice{0, 55} : BusPrice{0, 45};
                const BusBookUpdate option{kOption, BusBookPatchKind::Keyframe,
                                           {{option_price, 5}}, {{option_price, 5}}};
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
                auto& bytes = outputs.order_batches.emplace_back();
                if (reply == BusMsgType::OrderBatch) {
                    bytes = payload;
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
            Require(buys[0].slot_id == 1 && buys[1].slot_id == 7, "batch is not ordered by slot ID");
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
                    fills[7].push_back({sell.client_order_id, BusExecType::Fill, kOption, {0, 55}, 1, 0});
                }
            }
            Require(tick(close_at + 300 * kMs, {100, 40}).empty(), "order after final close");
            Require(bus.TrySend(BusMsgType::End, {}), "End failed");
        }, capabilities);
    Require(!result.ok && result.error.contains("final trading window"), "expected unfinished exit in slot 1");
    Require(result.ticks == static_cast<int>(outputs.order_batches.size()) && result.orders == 4 && result.trades == 4,
            "incorrect tick, order or execution report counts");
    const auto dir = root / id;
    const auto held = Read(dir / "1/summary.txt");
    Require(held.contains("open_positions 1\n") && held.contains("\npnl 0.1\n"),
            "slot 1 lost its long or its mark-to-market PnL");
    const auto closed = Read(dir / "7/summary.txt");
    Require(closed.contains("open_positions 0\n"), "slot 7 is still long");
    Require(closed.contains("fills 2\n") && closed.contains("realized_pnl 0.1\n"),
            "slot 7 fill count or realized PnL is wrong");
    Require(Read(dir / "8/summary.txt").contains("fills 0\n"), "idle slot inherited a fill");
    Require(!Read(dir / "8/trades_train.tsv").contains("\nfill\t"), "idle slot has a trade");
    Require(!result.books.Find(8, kOption), "slot 8 saw another slot's option");
    const auto index = Read(dir / "strategies.tsv");
    for (auto [slot, status] : {std::pair{1, "error"}, {7, "ok"}, {8, "ok"}}) {
        auto n = std::to_string(slot);
        Require(index.contains("test\tv" + n + "\t" + n + "\t" + n + "/\t" + status + "\t"),
                "wrong index row for slot " + n);
    }
    outputs.files["strategies.tsv"] = index;
    for (const auto& slot : cfg.slots) {
        for (const auto name : {"config.toml", "model.toml", "summary.txt", "trades_train.tsv",
                                "option_spread_estimates.tsv"}) {
            const auto file = std::filesystem::path(std::to_string(slot.slot_id)) / name;
            outputs.files[file] = Read(dir / file);
        }
    }
    return outputs;
}

void CheckForeignDrainDeadline(const std::filesystem::path& root) {
    const std::string id = "foreign-drain";
    auto cfg = MakeConfig(root, id);
    cfg.slots.resize(2);
    auto& held = cfg.slots[0];   // 7
    auto& other = cfg.slots[1];  // 1
    held.delta_ns = 200 * kMs;
    other.delta_ns = 300 * kMs;
    te::MarketTime clock;
    clock.Configure(held.market_time);
    const auto cutoff = clock.LastTrade(20260615);
    const auto entry = cutoff - 9'000 * kMs;
    // With a 100 ms grid and two reserved IOC delays, slot 1 must close
    // 700 ms before cutoff. Its sale arrives after slot 7's 500 ms deadline.
    const auto last = cutoff - 700 * kMs;
    auto play = [&](bool trade_other) {
        other.qty = other.position_limit = trade_other ? 1 : 0;
        const auto result = te::test::RunFeedFixture(cfg, held.uds_path, id,
            [&](SpscBus& bus, const auto& receive, const auto& payload) {
                Require(receive() == BusMsgType::Open, "missing Open");
                Require(bus.TrySend(BusMsgType::OpenAck, EncodeBusOpenAck(MakeBusOpenOk(id, 2))), "OpenAck failed");
                BusTick tick{};
                tick.slots = {{.slot_id = 7, .books = {}, .trades = {}},
                              {.slot_id = 1, .books = {}, .trades = {}}};
                const auto send = [&](std::uint64_t now) {
                    tick.pop_ts_ns = now;
                    Require(bus.TrySend(BusMsgType::Tick, EncodeBusTick(tick)), "Tick failed");
                    for (auto& row : tick.slots) row.trades.clear();
                    BusOrderBatch batch;
                    auto reply = receive();
                    if (reply == BusMsgType::OrderBatch) {
                        Require(DecodeBusOrderBatch(payload.data(), payload.size(), batch), "bad OrderBatch");
                        auto ack = MakeOrdersAckOk();
                        if (now == last) ack.message = kMarketEofMessage;
                        Require(bus.TrySend(BusMsgType::OrdersAck, EncodeBusOrdersAck(ack)), "OrdersAck failed");
                        reply = receive();
                    }
                    Require(reply == BusMsgType::Advance, "expected Advance");
                    return batch.orders;
                };
                const auto fill = [&](std::size_t slot, const BusOrder& order) {
                    auto& row = tick.slots[slot];
                    Require(row.slot_id == order.slot_id && order.component_id == kOption, "wrong slot or leg");
                    row.trades = {{order.client_order_id, BusExecType::Fill, kOption, order.price, 1, 0}};
                };
                tick.books = {{kFuture, BusBookPatchKind::Keyframe, {{{100, 0}, 5}}, {{{100, 0}, 5}}},
                              {kOption, BusBookPatchKind::Keyframe, {{{0, 45}, 5}}, {{{0, 45}, 5}}}};
                tick.n_books = 2;
                Require(send(entry - 60'000 * kMs).empty(), "order during warmup");
                tick.books.front().bids.front().price = tick.books.front().asks.front().price = {100, 40};
                const auto buys = send(entry);
                Require(buys.size() == (trade_other ? 2u : 1u), "missing option buy");
                fill(0, buys.back());
                Require(send(entry + held.delta_ns).empty(), "unexpected order on slot 7 fill");
                if (trade_other) fill(1, buys.front());
                Require(send(entry + other.delta_ns).empty(), "unexpected order on slot 1 fill");
                const auto sells = send(last);
                Require(sells.size() == (trade_other ? 1u : 0u), "unexpected final market orders");
                if (trade_other) {
                    Require(sells.front().side == BusSide::Sell, "expected closing sale");
                    fill(1, sells.front());
                    tick.n_books = 0;
                    tick.market_drain = true;
                    tick.slots[0].observe = false;
                    Require(send(last + other.delta_ns).empty(), "unexpected order on drain");
                }
                Require(bus.TrySend(BusMsgType::End, {}), "End failed");
            }, kSlotObservations);
        Require(result.ok, result.error);
        const auto summary = Read(root / id / "7/summary.txt");
        Require(summary.contains("open_positions 1\n"), "slot 7 must still be long");
        return summary;
    };
    const auto baseline = play(false);
    Require(play(true) == baseline, "foreign arrival changed slot 7 final state");
}

void CheckSlotObservations(const std::filesystem::path& root) {
    const std::string id = "slot-observations";
    auto cfg = MakeConfig(root, id);
    cfg.slots.resize(2);
    auto& trading = cfg.slots[0];  // 7
    auto& research = cfg.slots[1]; // 1
    trading.step_ns = research.step_ns = 10 * kMs;
    trading.delta_ns = 5 * kMs;
    research.run_task = "estimator";
    auto& settings = research.estimator;
    settings.enabled = true;
    settings.target = "rv";
    settings.models = {{.id = "roll", .kind = "rolling", .window_seconds = 2, .min_observations = 1}};
    settings.model_id = "roll";
    settings.sample_seconds = settings.forecast_seconds = 1;
    settings.horizons_seconds = {1};
    settings.checkpoint_out = (root / "observed.json").string();

    te::MarketTime clock;
    clock.Configure(research.market_time);
    const auto start = clock.LastTrade(20260615) - 9'000 * kMs;
    const auto play = [&](bool submit, bool final_grid) {
        trading.qty = trading.position_limit = submit ? 1 : 0;
        const auto result = te::test::RunFeedFixture(cfg, trading.uds_path, id,
            [&](SpscBus& bus, const auto& receive, const auto& payload) {
                Require(receive() == BusMsgType::Open, "missing Open");
                BusOpen open;
                Require(DecodeBusOpen(payload.data(), payload.size(), open) && open.slot_observations,
                        "did not request advertised slot flags");
                Require(bus.TrySend(BusMsgType::OpenAck, EncodeBusOpenAck(MakeBusOpenOk(id, 2))), "OpenAck failed");
                BusTick tick{};
                tick.slots = {{.slot_id = 1, .books = {}, .trades = {}},
                              {.slot_id = 7, .books = {}, .trades = {}}};
                const auto send = [&](std::uint64_t now) {
                    tick.pop_ts_ns = now;
                    Require(bus.TrySend(BusMsgType::Tick, EncodeBusTick(tick)), "Tick failed");
                    return receive();
                };
                tick.books = {{kFuture, BusBookPatchKind::Keyframe, {{{100, 0}, 5}}, {{{100, 0}, 5}}},
                              {kOption, BusBookPatchKind::Keyframe, {{{0, 45}, 5}}, {{{0, 45}, 5}}}};
                tick.n_books = 2;
                Require(send(start - 60'000 * kMs) == BusMsgType::Advance, "order during warmup");
                tick.books.front().bids.front().price = tick.books.front().asks.front().price = {100, 40};
                auto reply = send(start);
                tick.n_books = 0;
                if (submit) {
                    BusOrderBatch batch;
                    Require(reply == BusMsgType::OrderBatch && DecodeBusOrderBatch(payload.data(), payload.size(), batch)
                            && batch.orders.size() == 1 && batch.orders.front().slot_id == 7, "expected slot 7 IOC");
                    Require(bus.TrySend(BusMsgType::OrdersAck, EncodeBusOrdersAck(MakeOrdersAckOk())), "OrdersAck failed");
                    Require(receive() == BusMsgType::Advance, "missing Advance");
                    const auto& order = batch.orders.front();
                    tick.slots[0].observe = false;
                    tick.slots[1].trades = {{order.client_order_id, BusExecType::Fill, kOption, order.price, 1, 0}};
                    reply = send(start + 5 * kMs);
                    tick.slots[0].observe = true;
                    tick.slots[1].trades.clear();
                }
                Require(reply == BusMsgType::Advance, "unexpected order on IOC arrival");
                if (final_grid) Require(send(start + 10 * kMs) == BusMsgType::Advance, "empty grid tick failed");
                Require(bus.TrySend(BusMsgType::End, {}), "End failed");
            }, kSlotObservations);
        Require(result.ok, result.error);
        const auto saved = Read(settings.checkpoint_out);
        const auto expected = final_grid ? start + 10 * kMs : start;
        Require(te::checkpoint::Archive::Parse(saved).Time() == expected, "incorrect last observation time");
        // Parse already verified the checksum. Wall time spent computing an RV
        // forecast varies between replays and also changes that checksum.
        static const std::regex timing(R"re("(compute_ns|checksum)":\d+)re");
        return std::regex_replace(saved, timing, R"("$1":0)");
    };
    for (bool final_grid : {false, true}) {
        const auto baseline = play(false, final_grid);
        Require(play(true, final_grid) == baseline, "foreign IOC changed estimator state");
    }
}

void CheckWorkerEquivalence(const std::filesystem::path& root) {
    const auto sequential = CheckMixedEnd(root, 1);
    // A venue with only the earlier observation flag cannot decode the new Open.
    Require(CheckMixedEnd(root, 1, "slot_observations=true").order_batches == sequential.order_batches,
            "observation-only venue changed legacy behavior");
    for (auto workers : {2u, 4u, 0u}) {
        const auto parallel = CheckMixedEnd(root, workers);
        const auto label = " with workers=" + std::to_string(workers);
        Require(sequential.order_batches == parallel.order_batches, "per-tick order batches changed" + label);
        for (const auto& [file, expected] : sequential.files) {
            Require(parallel.files.at(file) == expected, file.string() + " changed" + label);
        }
    }
}

void CheckModelDumpConflict(const std::filesystem::path& root) {
    namespace fs = std::filesystem;
    auto population = MakeConfig(root, "model-conflict");
    auto& slot = population.slots.front();
    slot.strategy_mode = "frozen";
    slot.smile.approximation = "svi";
    slot.smile.dynamics.mode = "frozen";
    const auto dir = root / slot.population_id;
    const auto summary = dir / "7/summary.txt";
    const auto manifest = dir / "1/estimator/manifest.json";
    fs::create_directories(summary.parent_path());
    fs::create_directories(manifest.parent_path());
    std::ofstream(summary) << "old summary";
    std::ofstream(manifest) << "old manifest";
    std::ofstream(dir / "config.toml") << "old population";
    te::ControlConn conn;
    const auto reject = [&](const auto& config) {
        const auto result = te::RunFeed(conn, config, {});
        Require(!result.ok && result.error.contains("model_path") && result.error.contains("conflicts"),
                "direct RunFeed missed a model collision: " + result.error);
        Require(Read(summary) == "old summary" && Read(manifest) == "old manifest" &&
                Read(dir / "config.toml") == "old population", "dump modified before model validation");
    };
    slot.smile.dynamics.model_path = summary.string();
    reject(slot);
    fs::create_hard_link(manifest, root / "manifest-alias.json");
    slot.smile.dynamics.model_path = (root / "manifest-alias.json").string();
    reject(population);

    const auto model = root / "shared-model.json";
    std::ofstream(model) << "original model";
    slot.smile.dynamics.model_path = model.string();
    auto& research = population.slots.at(1);
    research.run_task = "estimator";
    research.estimator.checkpoint_out = model.string();
    reject(population);
    research.estimator.checkpoint_out.clear();
    research.estimator.start = "resume";
    research.estimator.checkpoint_in = model.string();
    te::ValidateCheckpointPaths(population.slots);  // Two readers can share a path.
    slot.strategy_mode = slot.smile.dynamics.mode = "adaptive";
    reject(population);
    Require(Read(model) == "original model", "mixed-slot validation overwrote the model");
}

void CheckWorkerFailure(const std::filesystem::path& root) {
    const std::string id = "worker-failure";
    auto cfg = MakeConfig(root, id);
    cfg.workers = 2;
    for (bool fail : {true, false}) {
        const auto result = te::test::RunFeedFixture(cfg, cfg.slots.front().uds_path, id,
            [&](SpscBus& bus, const auto& receive, const auto&) {
                Require(receive() == BusMsgType::Open, "missing Open on pooled replay");
                const auto dir = root / id;
                if (fail) {
                    for (auto slot : {"1", "7"}) {
                        std::filesystem::create_directory(dir / slot / "option_spread_estimates.tsv");
                    }
                }
                Require(bus.TrySend(BusMsgType::OpenAck, EncodeBusOpenAck(MakeBusOpenOk(id, 3))), "OpenAck failed");
                BusTick tick{};
                tick.pop_ts_ns = 1000;
                for (auto slot : {7u, 8u, 1u}) tick.slots.push_back({.slot_id = slot, .books = {}, .trades = {}});
                Require(bus.TrySend(BusMsgType::Tick, EncodeBusTick(tick)), "Tick failed");
                if (fail) {
                    Require(receive() == BusMsgType::Close, "failed decisions must close before another batch or Advance");
                    for (auto slot : {"1", "7"}) {
                        std::filesystem::remove(dir / slot / "option_spread_estimates.tsv");
                    }
                } else {
                    Require(receive() == BusMsgType::Advance, "healthy replay did not advance");
                    Require(bus.TrySend(BusMsgType::End, {}), "End failed");
                }
            });
        if (fail) {
            Require(!result.ok && result.error.contains("slot 1") && result.error.contains("1000"),
                    "missing ordered slot failure or timestamp");
            const auto index = Read(root / id / "strategies.tsv");
            for (auto slot : {"1", "7", "8"}) {
                Require(index.contains(std::string(slot) + "/\tincomplete\t"), "missing interrupted slot outcome");
            }
        } else {
            Require(result.ok && result.ticks == 1, "pool or directory locks survived failed replay");
        }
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

void CheckEstimatorResume(const std::filesystem::path& root, bool ensemble = false) {
    auto cfg = MakeConfig(root, "checkpoint").slots.front();
    cfg.run_task = "estimator";
    auto& settings = cfg.estimator;
    settings.enabled = true;
    settings.target = "rv";
    settings.models = {{.id = "roll", .kind = "rolling", .window_seconds = 2, .min_observations = 1}};
    if (ensemble) {
        settings.models.push_back({.id = "ema", .kind = "ewma", .min_observations = 1});
        settings.ensemble = te::EnsembleSettings{"mix", {{"roll", 1}, {"ema", 2}}};
    } else settings.model_id = "roll";
    settings.sample_seconds = settings.forecast_seconds = 1;
    settings.horizons_seconds = {1};
    te::MarketTime clock;
    clock.Configure(cfg.market_time);
    const auto t = clock.LastTrade(20260615) - 60'000 * kMs;
    const auto file = root / "checkpoints" / "first.json";
    const auto output = root / "checkpoints" / "next.json";
    const auto dir = root / cfg.population_id / std::to_string(cfg.slot_id) / "estimator";
    enum class Mode { Normal, BeforeOpen, Future, Foreign, DelayedForeign, Failure, Reseed, Diff64, Diff65 };
    auto play = [&](int first, int end, Mode mode = Mode::Normal) {
        return te::test::RunFeedFixture(cfg, cfg.uds_path, cfg.population_id,
            [&](SpscBus& bus, const auto& receive, const auto&) {
                if (mode == Mode::BeforeOpen) return;
                Require(receive() == BusMsgType::Open, "missing Open");
                Require(bus.TrySend(BusMsgType::OpenAck, EncodeBusOpenAck(MakeBusOpenOk(cfg.population_id, 1))),
                        "OpenAck failed");
                for (int i = first; i <= end; ++i) {
                    BusTick tick{};
                    tick.pop_ts_ns = t + i * 1000 * kMs;
                    tick.slots.push_back({.slot_id = cfg.slot_id, .books = {}, .trades = {}});
                    auto& row = tick.slots.front();
                    const bool foreign = mode == Mode::Foreign || (mode == Mode::DelayedForeign && i > first);
                    if (i == 0 || foreign) {
                        tick.books.push_back({foreign ? "FCEU_20260915" : kFuture,
                            BusBookPatchKind::Keyframe, {{{99, 0}, 3}, {{98, 0}, 4}}, {{{101, 0}, 7}}});
                        tick.n_books = 1;
                    } else if (mode == Mode::Diff64 || mode == Mode::Diff65) {
                        // Remove the two older bids, keeping the top, then add 62 or 63 new levels.
                        row.books.push_back({kFuture, BusBookPatchKind::Keyframe, {{{100, 0}, 1}}, {{{101, 0}, 7}}});
                        for (int j = 0; j < (mode == Mode::Diff64 ? 62 : 63); ++j)
                            row.books.front().bids.push_back({{97 - j, 0}, 3});
                        row.n_books = 1;
                    } else if (mode == Mode::Reseed) {
                        row.books.push_back({kFuture, BusBookPatchKind::Keyframe,
                            {{{100, 0}, 1}, {{97, 0}, 8}}, {{{101, 0}, 7}}});
                        row.n_books = 1;
                    } else if (mode != Mode::DelayedForeign) {
                        // The first new diff removes a level and must expose the saved depth.
                        row.books.push_back({kFuture, BusBookPatchKind::Diff,
                            {{{100, 0}, i == 1 ? 1u : 0u}}, {}});
                        row.n_books = 1;
                    }
                    Require(bus.TrySend(BusMsgType::Tick, EncodeBusTick(tick)), "Tick failed");
                    if (foreign || mode == Mode::Future) return;
                    Require(receive() == BusMsgType::Advance, "missing Advance");
                }
                if (mode == Mode::Failure) {
                    Require(bus.TrySend(BusMsgType::Error, {}), "Error failed");
                } else Require(bus.TrySend(BusMsgType::End, {}), "End failed");
            });
    };
    auto status = play(0, 3);
    Require(status.ok, status.error);
    const auto scores = Read(dir / "scores.tsv");
    const auto observations = Read(dir / "observations.tsv");
    Require(scores.contains("scored"), "missing RV reference scores");
    settings.checkpoint_out = file.string();
    status = play(0, 1);
    Require(status.ok, status.error);
    const auto original = Read(file);
    settings.start = "resume";
    settings.checkpoint_in = file.string();
    settings.checkpoint_out = output.string();
    for (const int first : {1, 2}) {
        status = play(first, 3);
        Require(status.ok, status.error);
        Require(Read(file) == original && !Read(output).empty(), "checkpoint overwritten or missing");
        const auto* book = status.books.Find(cfg.slot_id, kFuture);
        Require(book && book->bids.size() == 2 && book->asks.size() == 1 && book->ask_time_ns == t,
                "saved depth or quote time lost");
        const auto rows = Read(dir / "observations.tsv");
        const auto suffix = rows.substr(rows.find('\n') + 1);
        Require(!suffix.empty() && observations.ends_with(suffix), "resumed observation mismatch");
        Require(Read(dir / "scores.tsv").contains("scored"), "open RV target lost");
    }
    status = play(2, 2, Mode::Reseed);
    Require(status.ok, status.error);
    const auto* seeded = status.books.Find(cfg.slot_id, kFuture);
    Require(seeded && seeded->bids.size() == 2 && seeded->bids.back().price.whole == 97 &&
            seeded->bid_time_ns == t + 1000 * kMs && seeded->ask_time_ns == t,
            "reseed refreshed an unchanged best quote or lost new depth");
    for (const auto mode : {Mode::Diff64, Mode::Diff65}) {
        status = play(2, 2, mode);
        Require(status.ok, status.error);
        const auto* book = status.books.Find(cfg.slot_id, kFuture);
        const bool full = mode == Mode::Diff65;
        Require(book && book->bid_time_ns == t + (full ? 2000 : 1000) * kMs &&
                book->ask_time_ns == t + (full ? 2000 : 0) * kMs, "wrong venue diff threshold");
    }
    const auto prior = Read(output);
    auto reject = [&](Mode mode, std::string_view message) {
        auto result = play(mode == Mode::Future ? 0 : 2, mode == Mode::DelayedForeign ? 3 : 2, mode);
        Require(!result.ok && result.error.contains(message), result.error);
        Require(Read(output) == prior, "failed session published a snapshot");
    };
    reject(Mode::Failure, "venue error");
    reject(Mode::Future, "future");
    reject(Mode::Foreign, "contracts");
    reject(Mode::DelayedForeign, "contracts");
    if (ensemble) {
        ++settings.models.back().half_life_seconds;
        reject(Mode::BeforeOpen, "incompatible");
        --settings.models.back().half_life_seconds;
        settings.ensemble->weights["ema"] = 4;
        reject(Mode::BeforeOpen, "incompatible");
        settings.ensemble->weights = {{"roll", 1}, {"other", 2}};
        settings.models.back().id = "other";
        reject(Mode::BeforeOpen, "incompatible");
        settings.models.back().id = "ema";
        settings.ensemble->weights = {{"roll", 1}, {"ema", 2}};
    }
    const auto alias = dir.parent_path() / "config.toml";
    std::filesystem::remove(alias);
    std::filesystem::create_hard_link(file, alias);
    reject(Mode::BeforeOpen, "conflicts with population dump");
    Require(Read(file) == original, "dump truncated checkpoint input");
    std::filesystem::remove(alias);
    const auto manifest = dir / "manifest.json";
    std::filesystem::remove(manifest);
    std::filesystem::create_symlink(output, manifest);
    settings.checkpoint_out = manifest.string();
    reject(Mode::BeforeOpen, "conflicts with population dump");
    Require(std::filesystem::is_symlink(manifest), "dump collision checked too late");
    std::filesystem::remove(manifest);
    settings.checkpoint_out = output.string();
    ++settings.models.front().window_seconds;
    reject(Mode::BeforeOpen, "incompatible");
    --settings.models.front().window_seconds;
    ++settings.sample_seconds;
    settings.forecast_seconds = 2;
    settings.horizons_seconds = {2};
    reject(Mode::BeforeOpen, "incompatible");
    settings.sample_seconds = settings.forecast_seconds = 1;
    settings.horizons_seconds = {1};
    settings.target = "iv";
    reject(Mode::BeforeOpen, "incompatible");
    settings.target = "rv";
    auto corrupt = original;
    corrupt.replace(corrupt.find("\"version\":1"), 11, "\"version\":2");
    std::ofstream(file) << corrupt;
    reject(Mode::BeforeOpen, "version");
    corrupt = original;
    corrupt[corrupt.find(kFuture)] = 'X';
    std::ofstream(file) << corrupt;
    reject(Mode::BeforeOpen, "checksum");
    std::ofstream(file) << "{";
    reject(Mode::BeforeOpen, "invalid JSON");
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
        CheckModelDumpConflict(path);
        CheckEstimatorResume(path, true);
        CheckEstimatorResume(path);
        Require(!std::filesystem::exists(std::filesystem::path(path) / "checkpoint/7/estimator/members.tsv"),
                "ensemble diagnostics survived a single-model rerun");
        CheckSlotObservations(path);
        CheckForeignDrainDeadline(path);
        CheckWorkerEquivalence(path);
        CheckWorkerFailure(path);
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
