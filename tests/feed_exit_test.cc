#include "app/run.hpp"
#include "log/log.hpp"
#include "transport/bus_framing.hpp"
#include "transport/shm_queue.hpp"
#include "transport/spsc_bus.hpp"

#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <future>
#include <iostream>
#include <iterator>
#include <stdexcept>

namespace {

using namespace transport;
using namespace std::chrono_literals;
constexpr std::uint64_t kMs = 1'000'000;
constexpr std::uint64_t kStep = 100 * kMs;
constexpr int kDate = 20260615;
constexpr auto kOption = "EUCO_20260615_C_100";
constexpr auto kFuture = "FCEU_20260615";

void Require(bool condition, std::string_view message) {
    if (!condition) {
        throw std::runtime_error(std::string(message));
    }
}

struct TestSocket {
    int fd;
    ~TestSocket() { close(fd); }
};

enum class Finish { BetweenLegs, Flat, EarlyEnd, Unhedged, UnhedgedBeforeFill };

struct Episode {
    const char* name;
    Finish finish;
    std::uint64_t holding_seconds = 3600;
    bool interrupted = false;
    bool delayed_event_fill = false;
};

void RunEpisode(const std::filesystem::path& root, const Episode& episode) {
    const auto& [name, finish, holding_seconds, interrupted, delayed_event_fill] = episode;
    te::Config cfg;
    cfg.uds_path = root / "venue.sock";
    cfg.population_id = name;
    cfg.dump_dir = root;
    cfg.fut_dataset = "future";
    cfg.opt_dataset = "option";
    cfg.market_time.timezone = "Europe/Berlin";
    cfg.market_time.option_expiry_minute = cfg.market_time.future_expiry_minute = 960;
    cfg.market_time.option_last_trade_minute = cfg.market_time.future_last_trade_minute = 900;
    cfg.has_strategy = true;
    cfg.entry_mode = te::EntryMode::ExpectedPnl;
    cfg.exit_mode = te::ExitMode::HoldVsClose;
    cfg.holding_seconds = holding_seconds;
    cfg.step_ns = delayed_event_fill ? -1 : static_cast<std::int64_t>(kStep);
    cfg.rv_bars = 1;
    const bool unhedged = finish == Finish::Unhedged || finish == Finish::UnhedgedBeforeFill;
    cfg.hedge_band = unhedged ? 10 : .5;
    cfg.delta_ns = unhedged ? 250 * kMs : 30 * kMs;
    cfg.hedge_cost.method = te::HedgeCostMethod::MonteCarlo;
    cfg.hedge_cost.paths = 4;
    te::MarketTime clock;
    clock.Configure(cfg.market_time);
    const auto cutoff = clock.LastTrade(kDate);
    const auto entry_at = cutoff - 9'000 * kMs;
    const auto timing = te::IocTiming::ForFeed(cfg.step_ns, cfg.delta_ns);
    const auto delay = timing.match_delay_ns;
    const auto first_fill_at = entry_at + (delayed_event_fill ? 400 * kMs : delay);
    const auto reserved_exit = cutoff - timing.decision_interval_ns - 2 * delay;
    const auto close_at = std::min(reserved_exit, first_fill_at + holding_seconds * 1'000 * kMs);

    std::filesystem::remove(cfg.uds_path);
    sockaddr_un address{};
    address.sun_family = AF_UNIX;
    Require(cfg.uds_path.size() < sizeof(address.sun_path), "test socket pathname too long");
    std::strcpy(address.sun_path, cfg.uds_path.c_str());
    const TestSocket server{socket(AF_UNIX, SOCK_STREAM, 0)};
    Require(server.fd >= 0 && bind(server.fd, reinterpret_cast<const sockaddr*>(&address), sizeof(address)) == 0 &&
                listen(server.fd, 1) == 0, "could not listen on test socket");
    auto conn = te::ControlConn::Connect(cfg.uds_path);
    Require(conn.valid(), "could not connect to test socket");
    const TestSocket peer{accept(server.fd, nullptr, nullptr)};
    const auto ended = Frame(ControlMsgType::SessionEnded,
        EncodeSessionEnded(SessionEnded{.population_id = name, .status = SessionEndStatus::Ok, .message = "tape end"}));
    Require(peer.fd >= 0 && write(peer.fd, ended.data(), ended.size()) == static_cast<ssize_t>(ended.size()),
            "could not send SessionEnded");

    const auto names = MakeUniqueQueueNames();
    auto out = CreateShmQueue(names.out_name);
    auto in = CreateShmQueue(names.in_name);
    Require(out && in, "could not create feed test queues");
    auto venue = std::async(std::launch::async, [&] {
        SpscBus to_engine(out->get()), from_engine(in->get());
        std::vector<std::uint8_t> payload;
        const auto receive = [&] {
            const auto deadline = std::chrono::steady_clock::now() + 2s;
            while (std::chrono::steady_clock::now() < deadline) {
                BusMsgType type{};
                auto result = from_engine.TryRecv(type, payload);
                if (result == BusRecvResult::Message) return type;
                Require(result == BusRecvResult::Empty, "bad engine frame");
                from_engine.Wait(deadline);
            }
            throw std::runtime_error("engine did not respond");
        };
        const auto end = [&] { return to_engine.TrySend(BusMsgType::End, {}); };
        try {
            Require(receive() == BusMsgType::Open, "expected Open");
            Require(to_engine.TrySend(BusMsgType::OpenAck,
                EncodeBusOpenAck({.population_id = name, .status = AckStatus::Ok, .message = {}, .n_slots = 1})),
                "could not send OpenAck");

            std::vector<BusTrade> pending;
            std::vector<BusOrder> orders;
            const auto book = [](const char* instrument, BusPrice price) {
                return BusBookUpdate{instrument, BusBookPatchKind::Keyframe, {{price, 5}}, {{price, 5}}};
            };
            const auto tick = [&](std::uint64_t time, BusPrice forward) {
                BusTick next{.pop_ts_ns = time, .books = {},
                    .slots = {{.slot_id = 1, .n_books = 2,
                        .books = {book(kFuture, forward), book(kOption, {0, 45})}, .trades = {}}}};
                next.slots.front().trades.swap(pending);
                Require(to_engine.TrySend(BusMsgType::Tick, EncodeBusTick(next)), "could not send tick");
                orders.clear();
                auto reply = receive();
                if (reply == BusMsgType::OrderBatch) {
                    BusOrderBatch batch;
                    Require(DecodeBusOrderBatch(payload.data(), payload.size(), batch), "bad order batch");
                    orders = std::move(batch.orders);
                    Require(to_engine.TrySend(BusMsgType::OrdersAck,
                        EncodeBusOrdersAck({.status = AckStatus::Ok, .message = {}})), "could not send OrdersAck");
                    reply = receive();
                }
                Require(reply == BusMsgType::Advance, "expected Advance");
            };
            const auto queue_fill = [&](const char* instrument, BusSide side) {
                Require(orders.size() == 1 && orders.front().component_id == instrument &&
                            orders.front().side == side && orders.front().qty == 1,
                        std::string("expected one IOC for ") + instrument);
                const auto& order = orders.front();
                pending.push_back({order.client_order_id, BusExecType::Fill, order.component_id, order.price, 1, 0});
            };

            tick(entry_at - 60'000 * kMs, {100, 0});
            Require(orders.empty(), "orders before RV was ready");
            tick(entry_at, {100, 40});
            queue_fill(kOption, BusSide::Buy);
            tick(first_fill_at, {100, 40});
            if (!unhedged) {
                queue_fill(kFuture, BusSide::Sell);
                tick(first_fill_at + delay, {100, 40});
            }
            Require(orders.empty(), "unexpected order after entry");
            if (finish != Finish::EarlyEnd) {
                const auto last_entry_tick = first_fill_at + (unhedged ? 0 : delay);
                for (auto time = last_entry_tick + kStep; time < close_at; time += kStep) {
                    tick(time, {100, 40});
                    Require(orders.empty(), "closed before the entry horizon");
                }
                tick(close_at, {100, 40});
                queue_fill(kOption, BusSide::Sell);
                if (finish == Finish::UnhedgedBeforeFill) {
                    Require(end(), "could not send End before option sale filled");
                    return;
                }
                tick(close_at + delay, {100, 40});
                if (!unhedged) {
                    queue_fill(kFuture, BusSide::Buy);
                    if (finish == Finish::Flat) {
                        tick(close_at + 2 * delay, {100, 40});
                        Require(orders.empty(), "unexpected order after closing both legs");
                    }
                } else {
                    Require(orders.empty(), "unexpected hedge in unhedged episode");
                }
            }
            Require(end(), "could not send End");
        } catch (...) {
            (void)end();
            throw;
        }
    });
    const auto result = te::RunFeed(conn, cfg, MakeCreateOk(name, names.out_name, names.in_name));
    venue.get();
    Require(result.ok != interrupted, "unexpected feed result: " + result.error);
    if (interrupted) {
        Require(result.error.find("final trading window") != std::string::npos, "missing unfinished exit error");
    }
    std::ifstream report(root / name / "1" / "summary.txt");
    const std::string summary((std::istreambuf_iterator<char>(report)), {});
    const bool one_open_leg = finish == Finish::BetweenLegs || finish == Finish::UnhedgedBeforeFill;
    const auto expected = one_open_leg ? 1 : finish == Finish::EarlyEnd ? 2 : 0;
    Require(summary.contains("open_positions " + std::to_string(expected) + "\n"), "wrong number of open legs");
    if (finish == Finish::BetweenLegs || finish == Finish::EarlyEnd) {
        Require(summary.contains(std::string("open ") + kFuture + " -1 "), "missing actual futures short");
    }
    if (finish == Finish::UnhedgedBeforeFill) {
        Require(summary.contains("fills 1\n"), "only the option purchase should have filled");
    }
    if (finish == Finish::EarlyEnd || finish == Finish::UnhedgedBeforeFill) {
        Require(summary.contains(std::string("open ") + kOption + " 1 "), "missing actual option long");
    }
}

}  // namespace

int main(int argc, char** argv) {
    char temporary[] = "/tmp/trading-feed-exit-XXXXXX";
    const char* path = argc == 2 ? argv[1] : mkdtemp(temporary);
    if (!path) return 1;
    const std::filesystem::path root(path);
    int status = 0;
    te::InitLogging();
    constexpr std::array cases{
        Episode{.name = "between-legs", .finish = Finish::BetweenLegs, .interrupted = true},
        Episode{"flat", Finish::Flat},
        Episode{"early-end", Finish::EarlyEnd},
        Episode{"unhedged", Finish::Unhedged},
        Episode{.name = "unhedged-before-fill", .finish = Finish::UnhedgedBeforeFill, .interrupted = true},
        Episode{.name = "unhedged-exact-deadline", .finish = Finish::UnhedgedBeforeFill,
                .holding_seconds = 8, .interrupted = true},
        Episode{"unhedged-exact-deadline-filled", Finish::Unhedged, 8},
        Episode{"unhedged-ordinary-horizon", Finish::UnhedgedBeforeFill, 2},
        Episode{.name = "event-late-fill-deadline", .finish = Finish::UnhedgedBeforeFill,
                .holding_seconds = 8, .interrupted = true, .delayed_event_fill = true},
        Episode{.name = "event-late-fill-flat", .finish = Finish::Unhedged,
                .holding_seconds = 8, .delayed_event_fill = true},
        Episode{.name = "event-late-fill-ordinary", .finish = Finish::UnhedgedBeforeFill,
                .holding_seconds = 2, .delayed_event_fill = true},
    };
    for (const auto& episode : cases) {
        try {
            RunEpisode(root, episode);
        } catch (const std::exception& error) {
            std::cerr << episode.name << ": " << error.what() << '\n';
            status = 1;
        }
    }
    if (argc != 2) {
        std::filesystem::remove_all(root);
    }
    return status;
}
