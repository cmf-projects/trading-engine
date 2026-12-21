#pragma once

#include "app/run.hpp"
#include "transport/bus_framing.hpp"
#include "transport/shm_queue.hpp"
#include "transport/spsc_bus.hpp"

#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

#include <chrono>
#include <cstring>
#include <filesystem>
#include <future>
#include <stdexcept>
#include <string_view>

namespace te::test {

inline void Require(bool condition, std::string_view message) {
    if (!condition) throw std::runtime_error(std::string(message));
}

template <typename ConfigType, typename Serve>
FeedResult RunFeedFixture(const ConfigType& cfg, const std::string& socket_path,
                          const std::string& name, Serve serve, std::string capabilities = {}) {
    using namespace transport;
    using namespace std::chrono_literals;
    struct TestSocket {
        int fd;
        ~TestSocket() { close(fd); }
    };
    std::filesystem::remove(socket_path);
    sockaddr_un address{};
    address.sun_family = AF_UNIX;
    Require(socket_path.size() < sizeof(address.sun_path), "test socket pathname too long");
    std::strcpy(address.sun_path, socket_path.c_str());
    const TestSocket server{socket(AF_UNIX, SOCK_STREAM, 0)};
    Require(server.fd >= 0 && bind(server.fd, reinterpret_cast<const sockaddr*>(&address), sizeof(address)) == 0 &&
                listen(server.fd, 1) == 0, "could not listen on test socket");
    auto conn = te::ControlConn::Connect(socket_path);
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
        try {
            serve(to_engine, receive, payload);
        } catch (...) {
            (void)to_engine.TrySend(BusMsgType::End, {});
            throw;
        }
    });
    auto ack = MakeCreateOk(name, names.out_name, names.in_name);
    ack.message = std::move(capabilities);
    const auto result = te::RunFeed(conn, cfg, ack);
    venue.get();
    return result;
}

}  // namespace te::test
