#include "control/conn.hpp"

#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

#include <atomic>
#include <cerrno>
#include <cstdint>
#include <cstring>
#include <iostream>
#include <string>
#include <thread>
#include <vector>

namespace {

int g_failures = 0;

void Check(bool cond, const char* expr, int line) {
    if (!cond) {
        std::cerr << "FAIL " << line << ": " << expr << "\n";
        ++g_failures;
    }
}

#define CHECK(cond) Check(static_cast<bool>(cond), #cond, __LINE__)

void TestCreateQueuesGolden() {
    const std::uint8_t expected[] = {
        0x01, 0x00, 0x00, 0x00, 0x09, 0x00, 0x00, 0x00, 0x05, 0x00, 0x00, 0x00,
        'p',  'o',  'p',  '-',  '1',
    };
    const auto frame = transport::Frame(transport::ControlMsgType::CreateQueues,
                                 transport::EncodeCreateQueues(transport::CreateQueues{.population_id = "pop-1"}));
    CHECK(frame.size() == sizeof(expected));
    CHECK(std::memcmp(frame.data(), expected, sizeof(expected)) == 0);

    transport::ParsedFrame parsed;
    std::size_t consumed = 0;
    CHECK(transport::TryParseFrame(frame.data(), frame.size(), parsed, &consumed));
    CHECK(consumed == frame.size());
    CHECK(parsed.type == transport::ControlMsgType::CreateQueues);
    transport::CreateQueues decoded;
    CHECK(transport::DecodeCreateQueues(parsed.payload.data(), parsed.payload.size(), decoded));
    CHECK(decoded.population_id == "pop-1");
}

void TestCreateAckGolden() {
    const std::uint8_t payload[] = {
        0x05, 0x00, 0x00, 0x00, 'p', 'o', 'p', '-', '1', 0x01, 0x00, 0x00, 0x00, 0x00,
        0x00, 0x00, 0x00, 0x00, 0x05, 0x00, 0x00, 0x00, 'o',  'u',  't',  '-',  'a',
        0x04, 0x00, 0x00, 0x00, 'i',  'n',  '-',  'a',
    };
    transport::CreateAck ack;
    CHECK(transport::DecodeCreateAck(payload, sizeof(payload), ack));
    CHECK(ack.population_id == "pop-1");
    CHECK(ack.status == transport::AckStatus::Ok);
    CHECK(ack.reason_code == transport::ErrorCode::Unspecified);
    CHECK(ack.message.empty());
    CHECK(ack.out_queue == "out-a");
    CHECK(ack.in_queue == "in-a");

    const auto encoded = transport::EncodeCreateAck(ack);
    CHECK(encoded.size() == sizeof(payload));
    CHECK(std::memcmp(encoded.data(), payload, sizeof(payload)) == 0);
}

void TestSessionEndedGolden() {
    const std::uint8_t payload[] = {
        0x05, 0x00, 0x00, 0x00, 'p', 'o', 'p', '-', '1', 0x02, 0x0f, 0x00, 0x00, 0x00,
        0x01, 0x00, 0x00, 0x00, 'x',
    };
    transport::SessionEnded ended;
    CHECK(transport::DecodeSessionEnded(payload, sizeof(payload), ended));
    CHECK(ended.population_id == "pop-1");
    CHECK(ended.status == transport::SessionEndStatus::Fatal);
    CHECK(ended.reason_code == transport::ErrorCode::DrainTimeout);
    CHECK(ended.message == "x");

    const auto encoded = transport::EncodeSessionEnded(ended);
    CHECK(encoded.size() == sizeof(payload));
    CHECK(std::memcmp(encoded.data(), payload, sizeof(payload)) == 0);
}

void TestRejectsTrailingByte() {
    auto payload = transport::EncodeCreateQueues(transport::CreateQueues{.population_id = "pop-1"});
    payload.push_back(0);
    transport::CreateQueues decoded;
    CHECK(!transport::DecodeCreateQueues(payload.data(), payload.size(), decoded));
}

void TestShortFrameDoesNotConsume() {
    const auto frame = transport::Frame(transport::ControlMsgType::CreateQueues,
                                 transport::EncodeCreateQueues(transport::CreateQueues{.population_id = "pop-1"}));
    transport::ParsedFrame parsed;
    std::size_t consumed = 99;
    CHECK(!transport::TryParseFrame(frame.data(), 7, parsed, &consumed));
    CHECK(consumed == 0);

    std::vector<std::uint8_t> two = frame;
    two.insert(two.end(), frame.begin(), frame.end());
    CHECK(transport::TryParseFrame(two.data(), two.size(), parsed, &consumed));
    CHECK(consumed == frame.size());
    CHECK(transport::TryParseFrame(two.data() + consumed, two.size() - consumed, parsed, &consumed));
    CHECK(consumed == frame.size());
}

[[nodiscard]] bool WriteAll(int fd, const std::uint8_t* data, std::size_t size) {
    std::size_t off = 0;
    while (off < size) {
        const ssize_t n = ::send(fd, data + off, size - off, MSG_NOSIGNAL);
        if (n <= 0) {
            if (n < 0 && errno == EINTR) {
                continue;
            }
            return false;
        }
        off += static_cast<std::size_t>(n);
    }
    return true;
}

[[nodiscard]] bool ReadFrameFd(int fd, transport::ParsedFrame& frame) {
    std::vector<std::uint8_t> buf;
    while (true) {
        std::size_t consumed = 0;
        if (transport::TryParseFrame(buf.data(), buf.size(), frame, &consumed)) {
            return true;
        }
        std::uint8_t tmp[256];
        const ssize_t n = ::recv(fd, tmp, sizeof(tmp), 0);
        if (n <= 0) {
            if (n < 0 && errno == EINTR) {
                continue;
            }
            return false;
        }
        buf.insert(buf.end(), tmp, tmp + n);
    }
}

void TestLoopback(bool legacy) {
    const std::string path = "/tmp/te-control-test.sock";
    ::unlink(path.c_str());

    const int listen_fd = ::socket(AF_UNIX, SOCK_STREAM, 0);
    CHECK(listen_fd >= 0);
    sockaddr_un addr{};
    addr.sun_family = AF_UNIX;
    std::memcpy(addr.sun_path, path.c_str(), path.size() + 1);
    CHECK(::bind(listen_fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == 0);
    CHECK(::listen(listen_fd, 1) == 0);

    std::atomic<bool> listening{false};
    std::string server_error;
    std::thread server([&] {
        listening.store(true);
        const int client = ::accept(listen_fd, nullptr, nullptr);
        if (client < 0) {
            server_error = "accept";
            return;
        }
        transport::ParsedFrame frame;
        if (!ReadFrameFd(client, frame) || frame.type != transport::ControlMsgType::CreateQueues) {
            server_error = "frame";
            ::close(client);
            return;
        }
        transport::CreateQueues req;
        if (!transport::DecodeCreateQueues(frame.payload.data(), frame.payload.size(), req) ||
            !req.source_timestamps || req.population_id != "te-1") {
            server_error = "payload";
            ::close(client);
            return;
        }
        if (legacy) {
            const auto reject = transport::MakeCreateReject("", transport::ErrorCode::BadControlPayload,
                                                             "bad create payload");
            const auto reply = transport::Frame(transport::ControlMsgType::CreateAck, transport::EncodeCreateAck(reject));
            if (!WriteAll(client, reply.data(), reply.size()) || !ReadFrameFd(client, frame) ||
                frame.type != transport::ControlMsgType::CreateQueues ||
                frame.payload != transport::EncodeCreateQueues({"te-1"})) {
                server_error = "legacy retry";
                ::close(client);
                return;
            }
        }
        transport::CreateAck ack;
        ack.population_id = req.population_id;
        ack.status = transport::AckStatus::Ok;
        ack.out_queue = "/cmf-out";
        ack.in_queue = "/cmf-in";
        const auto bytes = transport::Frame(transport::ControlMsgType::CreateAck, transport::EncodeCreateAck(ack));
        if (!WriteAll(client, bytes.data(), bytes.size())) {
            server_error = "write";
        }
        ::close(client);
    });

    while (!listening.load()) {
        std::this_thread::yield();
    }

    te::ControlConn conn = te::ControlConn::Connect(path);
    CHECK(conn.valid());
    const auto ack = conn.RequestCreateQueues({.population_id = "te-1", .source_timestamps = true});
    CHECK(ack.status == transport::AckStatus::Ok);
    CHECK(ack.population_id == "te-1");
    CHECK(ack.out_queue == "/cmf-out");
    CHECK(ack.in_queue == "/cmf-in");

    server.join();
    CHECK(server_error.empty());
    ::close(listen_fd);
    ::unlink(path.c_str());
}

void TestConnectMiss() {
    te::ControlConn conn = te::ControlConn::Connect("/tmp/te-control-missing.sock");
    CHECK(!conn.valid());
    const transport::CreateAck ack = conn.RequestCreateQueues(transport::CreateQueues{.population_id = "te-1"});
    CHECK(ack.status == transport::AckStatus::Error);
    CHECK(ack.reason_code == transport::ErrorCode::CreateFailed);
}

}  // namespace

int main() {
    TestCreateQueuesGolden();
    TestCreateAckGolden();
    TestSessionEndedGolden();
    TestRejectsTrailingByte();
    TestShortFrameDoesNotConsume();
    TestLoopback(false);
    TestLoopback(true);
    TestConnectMiss();
    if (g_failures != 0) {
        std::cerr << g_failures << " check(s) failed\n";
        return 1;
    }
    std::cout << "ok\n";
    return 0;
}
