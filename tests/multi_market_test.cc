#include "feed_fixture.hpp"
#include "log/log.hpp"
#include "strategy/gamma_scalping/smile_dynamics.hpp"

#include <cstdlib>
#include <fstream>
#include <iostream>
#include <iterator>

namespace {

using namespace transport;
using te::test::Require;
namespace fs = std::filesystem;
constexpr std::uint64_t kMs = 1'000'000;
constexpr int kExpiry = 20260615;

te::PopulationConfig MakePopulation(const fs::path& root, const std::string& name) {
    te::PopulationConfig result;
    result.multi = true;
    for (const auto id : {1u, 7u}) {
        te::Config slot;
        slot.slot_id = id;
        slot.strategy_name = id == 1 ? "first" : "second";
        slot.variant_name = "base";
        slot.population_id = name;
        slot.uds_path = root / "venue.sock";
        slot.dump_dir = root;
        slot.fut_dataset = "future";
        slot.opt_dataset = "option";
        slot.has_strategy = true;
        slot.entry_mode = te::EntryMode::ExpectedPnl;
        slot.exit_mode = te::ExitMode::HoldVsClose;
        slot.holding_seconds = 3600;
        slot.hedge_cost.enabled = false;
        slot.hedge_band = 10;
        slot.rv_bars = 1;
        slot.step_ns = 100 * kMs;
        slot.md_lag_ns = id == 1 ? 0 : 100 * kMs;
        slot.delta_ns = (id == 1 ? 30 : 250) * kMs;
        slot.market_time.timezone = "Europe/Berlin";
        slot.market_time.option_expiry_minute = slot.market_time.future_expiry_minute = 960;
        slot.market_time.option_last_trade_minute = slot.market_time.future_last_trade_minute = 900;
        result.slots.push_back(std::move(slot));
    }
    return result;
}

using Updates = std::vector<BusBookUpdate>;

Updates Quotes(int expiry, BusPrice forward, bool show_option = true) {
    const auto date = std::to_string(expiry);
    Updates updates{{"FCEU_" + date, BusBookPatchKind::Keyframe, {{forward, 5}}, {{forward, 5}}}};
    if (show_option) {
        updates.push_back({"EUCO_" + date + "_C_100", BusBookPatchKind::Keyframe,
                           {{{0, 45}, 5}}, {{{0, 45}, 5}}});
    }
    return updates;
}

BusSlotTick SlotFrame(std::uint32_t id, Updates books = {}, std::vector<BusTrade> trades = {}) {
    return {id, static_cast<std::uint32_t>(books.size()), std::move(books), std::move(trades)};
}

template <class Scenario>
te::FeedResult Replay(const te::PopulationConfig& population, Scenario scenario) {
    const auto& first = population.slots.front();
    return te::test::RunFeedFixture(population, first.uds_path, first.population_id,
        [&](SpscBus& bus, const auto& receive, const auto& payload) {
            Require(receive() == BusMsgType::Open, "missing Open");
            Require(bus.TrySend(BusMsgType::OpenAck, EncodeBusOpenAck(MakeBusOpenOk(first.population_id, 2))),
                    "OpenAck failed");
            const auto tick = [&](std::uint64_t time, BusSlotTick fast, BusSlotTick slow) {
                BusTick frame{};
                frame.pop_ts_ns = time;
                frame.slots = {std::move(slow), std::move(fast)};
                Require(bus.TrySend(BusMsgType::Tick, EncodeBusTick(frame)), "Tick failed");
                BusOrderBatch batch;
                auto reply = receive();
                if (reply == BusMsgType::OrderBatch) {
                    Require(DecodeBusOrderBatch(payload.data(), payload.size(), batch), "bad OrderBatch");
                    Require(bus.TrySend(BusMsgType::OrdersAck, EncodeBusOrdersAck(MakeOrdersAckOk())), "OrdersAck failed");
                    reply = receive();
                }
                Require(reply == BusMsgType::Advance, "missing Advance");
                return batch.orders;
            };
            scenario(tick);
            Require(bus.TrySend(BusMsgType::End, {}), "End failed");
        });
}

BusTrade Fill(const std::vector<BusOrder>& orders, std::uint32_t slot, BusSide side) {
    Require(orders.size() == 1, "expected one order on slot " + std::to_string(slot));
    const auto& order = orders.front();
    Require(order.slot_id == slot && order.side == side && order.component_id == "EUCO_20260615_C_100" &&
            order.qty == 1, "incorrect option order on slot " + std::to_string(slot));
    return {order.client_order_id, BusExecType::Fill, order.component_id, order.price, 1, 0};
}

void CheckVisibilityAndDeadlines(const fs::path& root) {
    const auto cfg = MakePopulation(root, "deadlines");
    te::MarketTime clock;
    clock.Configure(cfg.slots.front().market_time);
    const auto cutoff = clock.LastTrade(kExpiry);
    const auto entry = cutoff - 9'000 * kMs;
    const auto result = Replay(cfg, [&](const auto& tick) {
        // An unquoted strike binds the expiry for RV warmup in both slots.
        auto warm = Quotes(kExpiry, {100, 0}, false);
        warm.push_back({"EUCO_20260615_C_105", BusBookPatchKind::Keyframe, {}, {}});
        Require(tick(entry - 60'000 * kMs, SlotFrame(1, warm), SlotFrame(7, warm)).empty(), "warmup order");
        const auto quoted = Quotes(kExpiry, {100, 40});
        auto first = Fill(tick(entry, SlotFrame(1, quoted), SlotFrame(7, Quotes(kExpiry, {100, 40}, false))),
                          1, BusSide::Buy);
        auto second = Fill(tick(entry + 100 * kMs, SlotFrame(1, {}, {first}), SlotFrame(7, quoted)), 7, BusSide::Buy);
        Require(tick(entry + 400 * kMs, SlotFrame(1), SlotFrame(7, {}, {second})).empty(), "unexpected hedge");
        // A 100 ms grid rounds the 30 and 250 ms delays to 100 and 300 ms.
        // Reserve two matches and one decision interval before the cutoff.
        Require(tick(cutoff - 800 * kMs, SlotFrame(1), SlotFrame(7)).empty(), "early close");
        auto slow_exit = Fill(tick(cutoff - 700 * kMs, SlotFrame(1), SlotFrame(7)), 7, BusSide::Sell);
        Require(tick(cutoff - 400 * kMs, SlotFrame(1), SlotFrame(7, {}, {slow_exit})).empty(), "early fast close");
        auto fast_exit = Fill(tick(cutoff - 300 * kMs, SlotFrame(1), SlotFrame(7)), 1, BusSide::Sell);
        Require(tick(cutoff - 200 * kMs, SlotFrame(1, {}, {fast_exit}), SlotFrame(7)).empty(), "order after close");
    });
    Require(result.ok, result.error);
}

std::string Read(const fs::path& path) {
    std::ifstream input(path);
    Require(input.good(), "missing " + path.string());
    return std::string(std::istreambuf_iterator<char>(input), {});
}

void CheckRolloverAndCheckpoints(const fs::path& root, const std::string& mode) {
    auto cfg = MakePopulation(root, mode);
    const bool shared = mode == "frozen";
    for (auto& slot : cfg.slots) {
        if (slot.slot_id == 7) slot.entry_allocation = te::EntryAllocation::Portfolio;
        slot.strategy_mode = mode;
        slot.smile.approximation = "svi";
        auto& dynamics = slot.smile.dynamics;
        dynamics.mode = mode;
        dynamics.model_path = root / (shared ? "shared.json" : std::to_string(slot.slot_id) + ".json");
        if (shared && slot.slot_id == 7) continue;
        te::DynamicsSlice initial;
        initial.state.coefficients.x() = slot.slot_id == 1 ? 0.25 : 0.75;
        initial.state.observations = 40;
        initial.state.trained = true;
        te::SaveDynamics(dynamics, {{kExpiry, initial}});
    }
    const auto seed = Read(cfg.slots.front().smile.dynamics.model_path);
    te::MarketTime clock;
    clock.Configure(cfg.slots.front().market_time);
    const auto expires = clock.Expiry(kExpiry);
    const auto result = Replay(cfg, [&](const auto& tick) {
        const auto old = Quotes(kExpiry, {100, 0});
        Require(tick(expires - 10'000 * kMs, SlotFrame(1, old), SlotFrame(7, old)).empty(), "old expiry order");
        Require(tick(expires, SlotFrame(1, Quotes(20260616, {100, 0})), SlotFrame(7)).empty(), "roll order");
        Require(tick(expires + 100 * kMs, SlotFrame(1), SlotFrame(7, Quotes(20260617, {100, 0}))).empty(),
                "late roll order");
    });
    Require(result.ok, result.error);
    for (const auto& slot : cfg.slots) {
        const auto mine = slot.slot_id == 1 ? 20260616 : 20260617;
        const auto other = slot.slot_id == 1 ? 20260617 : 20260616;
        const auto* chain = result.books.chain(slot.slot_id);
        Require(chain && chain->expiries.size() == 1 && chain->expiries.front().expiry == mine, "wrong rollover chain");
        const auto log = Read(root / mode / std::to_string(slot.slot_id) / "svi_fits.tsv");
        const auto prefix = std::to_string(expires) + "\t" + std::to_string(mine) + "\t";
        Require(log.contains(prefix) == (slot.slot_id == 1), "incorrect first observation at rollover");
        Require(log.contains(std::to_string(expires + 100 * kMs) + "\t" + std::to_string(mine) + "\t"),
                "missing slot's new expiry");
        Require(!log.contains("\t" + std::to_string(other) + "\t"), "another slot's expiry leaked into SVI");
        const auto alpha = shared || slot.slot_id == 1 ? 0.25 : 0.75;
        Require(log.contains(alpha == 0.25 ? "\t0.25\t0\t1\t1\t40\t" : "\t0.75\t0\t1\t1\t40\t"),
                "the slot did not use its seed on the first expiry");
        const auto& dynamics = slot.smile.dynamics;
        if (shared) {
            Require(Read(dynamics.model_path) == seed, "shared frozen checkpoint changed");
        } else {
            const auto saved = te::LoadDynamics(dynamics);
            Require(saved.size() == 2 && saved.contains(mine) && saved.at(kExpiry).coefficients.x() == alpha &&
                    saved.at(kExpiry).observations == 40, "adaptive checkpoint lost its seed or recorded a foreign expiry");
        }
    }
}

}  // namespace

int main() {
    te::InitLogging();
    char pattern[] = "/tmp/multi-market-XXXXXX";
    const auto* root = mkdtemp(pattern);
    if (!root) return 1;
    try {
        CheckVisibilityAndDeadlines(root);
        CheckRolloverAndCheckpoints(root, "frozen");
        CheckRolloverAndCheckpoints(root, "adaptive");
    } catch (const std::exception& ex) {
        std::cerr << root << ": " << ex.what() << '\n';
        return 1;
    }
    fs::remove_all(root);
}
