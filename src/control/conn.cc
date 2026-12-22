#include "control/conn.hpp"

#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

#include <cerrno>
#include <cstring>
#include <utility>

namespace te {
namespace {

void CloseFd(int fd) noexcept {
    if (fd >= 0) {
        ::close(fd);
    }
}

[[nodiscard]] bool WriteAll(int fd, const std::uint8_t* data, std::size_t size) {
    std::size_t off = 0;
    while (off < size) {
        const ssize_t n = ::send(fd, data + off, size - off, MSG_NOSIGNAL);
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            return false;
        }
        if (n == 0) {
            return false;
        }
        off += static_cast<std::size_t>(n);
    }
    return true;
}

[[nodiscard]] bool ReadSome(int fd, std::vector<std::uint8_t>& buf) {
    std::uint8_t tmp[4096];
    const ssize_t n = ::recv(fd, tmp, sizeof(tmp), 0);
    if (n < 0) {
        if (errno == EINTR) {
            return ReadSome(fd, buf);
        }
        return false;
    }
    if (n == 0) {
        return false;
    }
    buf.insert(buf.end(), tmp, tmp + n);
    return true;
}

}  // namespace

ControlConn::ControlConn(int fd) noexcept : fd_(fd) {}

ControlConn::~ControlConn() { CloseFd(fd_); }

ControlConn::ControlConn(ControlConn&& other) noexcept
    : fd_(other.fd_), inbuf_(std::move(other.inbuf_)) {
    other.fd_ = -1;
}

ControlConn& ControlConn::operator=(ControlConn&& other) noexcept {
    if (this != &other) {
        CloseFd(fd_);
        fd_ = other.fd_;
        inbuf_ = std::move(other.inbuf_);
        other.fd_ = -1;
    }
    return *this;
}

ControlConn ControlConn::Connect(const std::string& path) {
    const int fd = ::socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0) {
        return ControlConn{};
    }
    sockaddr_un addr{};
    addr.sun_family = AF_UNIX;
    if (path.size() >= sizeof(addr.sun_path)) {
        CloseFd(fd);
        return ControlConn{};
    }
    std::memcpy(addr.sun_path, path.c_str(), path.size() + 1);
    if (::connect(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0) {
        CloseFd(fd);
        return ControlConn{};
    }
    return ControlConn{fd};
}

bool ControlConn::WriteFrame(transport::ControlMsgType type,
                             const std::vector<std::uint8_t>& payload) {
    if (fd_ < 0) {
        return false;
    }
    const auto bytes = transport::Frame(type, payload);
    return WriteAll(fd_, bytes.data(), bytes.size());
}

bool ControlConn::ReadFrame(transport::ParsedFrame& frame) {
    if (fd_ < 0) {
        return false;
    }
    while (true) {
        std::size_t consumed = 0;
        if (transport::TryParseFrame(inbuf_.data(), inbuf_.size(), frame, &consumed)) {
            inbuf_.erase(inbuf_.begin(), inbuf_.begin() + static_cast<std::ptrdiff_t>(consumed));
            return true;
        }
        if (!ReadSome(fd_, inbuf_)) {
            return false;
        }
    }
}

transport::CreateAck ControlConn::RequestCreateQueues(const transport::CreateQueues& req) {
    auto reject = [&](const char* message) {
        transport::CreateAck ack;
        ack.population_id = req.population_id;
        ack.status = transport::AckStatus::Error;
        ack.reason_code = transport::ErrorCode::CreateFailed;
        ack.message = message;
        return ack;
    };

    if (!WriteFrame(transport::ControlMsgType::CreateQueues, transport::EncodeCreateQueues(req))) {
        return reject("write CreateQueues failed");
    }

    transport::ParsedFrame frame;
    if (!ReadFrame(frame) || frame.type != transport::ControlMsgType::CreateAck) {
        return reject("bad CreateAck frame");
    }

    transport::CreateAck ack;
    if (!transport::DecodeCreateAck(frame.payload.data(), frame.payload.size(), ack)) {
        return reject("bad CreateAck payload");
    }
    // Older venues reject the optional trailer before allocating any queues.
    // Only this explicit rejection permits a single retry on the same socket.
    if (req.source_timestamps && ack.status == transport::AckStatus::Error &&
        ack.reason_code == transport::ErrorCode::BadControlPayload) {
        return RequestCreateQueues({.population_id = req.population_id});
    }
    return ack;
}

bool ControlConn::Recv(transport::ParsedFrame& frame) { return ReadFrame(frame); }

}  // namespace te
