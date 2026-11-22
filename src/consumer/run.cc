#include "consumer/run.hpp"

#include "log/log.hpp"
#include "transport/bus_framing.hpp"
#include "transport/shm_queue.hpp"
#include "transport/spsc_bus.hpp"

#include <chrono>
#include <string>
#include <utility>
#include <vector>

namespace te {
namespace {

[[nodiscard]] bool Recv(transport::SpscBus& bus, transport::BusMsgType& type,
                        std::vector<std::uint8_t>& payload, std::chrono::milliseconds timeout) {
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    while (std::chrono::steady_clock::now() < deadline) {
        const transport::BusRecvResult result = bus.TryRecv(type, payload);
        if (result == transport::BusRecvResult::Message) {
            return true;
        }
        if (result == transport::BusRecvResult::ProtocolError) {
            return false;
        }
        bus.Wait(deadline);
    }
    return false;
}

[[nodiscard]] transport::BusOpen MakeOpen(const Config& cfg) {
    transport::BusOpen open;
    open.population_id = cfg.population_id;
    open.step_ns = cfg.step_ns;
    const transport::BusComponent leg{
        .component_id = {},
        .role = transport::BusAssetRole::Unspecified,
        .dataset_path = cfg.dataset,
        .class_code = cfg.class_code,
        .sec_code = cfg.sec_code,
        .tick_size = cfg.tick_size,
    };
    auto add = [&](const char* id, transport::BusAssetRole role) {
        transport::BusComponent component = leg;
        component.component_id = id;
        component.role = role;
        open.components.push_back(std::move(component));
    };
    add("SPOT", transport::BusAssetRole::Spot);
    add("FUT", transport::BusAssetRole::Future);
    add("OPT", transport::BusAssetRole::Option);
    open.slots.push_back(transport::BusSlotConfig{
        .slot_id = 1,
        .md_lag_ns = cfg.md_lag_ns,
        .delta_ns = cfg.delta_ns,
        .impact_lambda = cfg.impact_lambda,
    });
    return open;
}

[[nodiscard]] std::string Touch(const std::vector<Level>& levels) {
    if (levels.empty()) {
        return "-";
    }
    const Level& top = levels.front();
    return std::to_string(top.price.whole) + "+" + std::to_string(top.price.frac) + "x" +
           std::to_string(top.qty);
}

void LogBooks(std::uint64_t pop_ts, const Books& books, int trades) {
    for (const SlotBooks& slot : books.slots()) {
        for (const Book& book : slot.books) {
            LOG_INFO("tick pop_ts={} slot={} {} bid={} ask={} levels={}/{} trades={}", pop_ts,
                     slot.slot_id, book.component_id, Touch(book.bids), Touch(book.asks),
                     book.bids.size(), book.asks.size(), trades);
        }
    }
}

[[nodiscard]] int CountTrades(const transport::BusTick& tick) {
    int n = 0;
    for (const transport::BusSlotTick& slot : tick.slots) {
        n += static_cast<int>(slot.trades.size());
    }
    return n;
}

}  // namespace

FeedResult RunFeed(ControlConn& conn, const Config& cfg, const transport::CreateAck& ack) {
    FeedResult result;
    auto fail = [&](std::string message) {
        LOG_ERROR("{}", message);
        result.error = std::move(message);
        return result;
    };

    if (cfg.dataset.empty()) {
        return fail("dataset is empty");
    }

    auto out_map = transport::AttachShmQueue(ack.out_queue);
    auto in_map = transport::AttachShmQueue(ack.in_queue);
    if (!out_map || !in_map) {
        return fail("attach shm failed");
    }

    transport::SpscBus from_venue(out_map->get());
    transport::SpscBus to_venue(in_map->get());
    std::vector<std::uint8_t> encode_buf;
    std::vector<std::uint8_t> payload;
    encode_buf.reserve(1024);
    payload.reserve(4096);

    transport::EncodeBusOpenInto(MakeOpen(cfg), encode_buf);
    if (!to_venue.TrySend(transport::BusMsgType::Open, encode_buf)) {
        return fail("Open send failed");
    }

    transport::BusMsgType type{};
    constexpr auto kWait = std::chrono::milliseconds(8'000);
    if (!Recv(from_venue, type, payload, kWait) || type != transport::BusMsgType::OpenAck) {
        return fail("expected OpenAck");
    }
    transport::BusOpenAck open_ack;
    if (!transport::DecodeBusOpenAck(payload.data(), payload.size(), open_ack) ||
        open_ack.status != transport::AckStatus::Ok) {
        return fail("OpenAck error: " + open_ack.message);
    }

    transport::BusTick tick;
    for (;;) {
        if (!Recv(from_venue, type, payload, kWait)) {
            return fail("recv timeout");
        }
        if (type == transport::BusMsgType::End) {
            if (!transport::DecodeBusEnd(payload.data(), payload.size())) {
                return fail("bad End");
            }
            break;
        }
        if (type == transport::BusMsgType::Error) {
            transport::BusError error;
            if (transport::DecodeBusError(payload.data(), payload.size(), error)) {
                return fail("venue error: " + error.message);
            }
            return fail("venue error");
        }
        if (type != transport::BusMsgType::Tick) {
            return fail("unexpected bus message");
        }
        if (!transport::DecodeBusTick(payload.data(), payload.size(), tick)) {
            return fail("bad Tick");
        }

        const int trades = CountTrades(tick);
        result.books.Apply(tick);
        result.trades += trades;
        ++result.ticks;
        LogBooks(tick.pop_ts_ns, result.books, trades);

        transport::EncodeBusAdvanceInto(encode_buf);
        if (!to_venue.TrySend(transport::BusMsgType::Advance, encode_buf)) {
            return fail("Advance send failed");
        }
    }

    transport::ParsedFrame ended_frame;
    if (!conn.Recv(ended_frame) || ended_frame.type != transport::ControlMsgType::SessionEnded) {
        return fail("expected SessionEnded");
    }
    transport::SessionEnded ended;
    if (!transport::DecodeSessionEnded(ended_frame.payload.data(), ended_frame.payload.size(),
                                       ended)) {
        return fail("bad SessionEnded");
    }

    transport::EncodeBusCloseInto(encode_buf);
    (void)to_venue.TrySend(transport::BusMsgType::Close, encode_buf);

    if (ended.status != transport::SessionEndStatus::Ok) {
        return fail("SessionEnded fatal: " + ended.message);
    }
    if (result.ticks < 1) {
        return fail("no ticks");
    }
    result.ok = true;
    return result;
}

}  // namespace te
