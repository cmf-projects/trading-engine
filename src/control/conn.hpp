#pragma once

// One long-lived Unix socket to the venue control plane.
// Frames and their types come from cmf_wire. CreateQueues opens the population.
// SessionEnded arrives later on this same socket, after the bus sends End.

#include "transport/uds_framing.hpp"

#include <string>
#include <vector>

namespace te {

class ControlConn {
public:
    ControlConn() = default;
    ~ControlConn();

    ControlConn(const ControlConn&) = delete;
    ControlConn& operator=(const ControlConn&) = delete;
    ControlConn(ControlConn&& other) noexcept;
    ControlConn& operator=(ControlConn&& other) noexcept;

    // Invalid connection when the path is too long or connect() fails.
    [[nodiscard]] static ControlConn Connect(const std::string& path);

    [[nodiscard]] bool valid() const noexcept { return fd_ >= 0; }

    [[nodiscard]] transport::CreateAck RequestCreateQueues(const transport::CreateQueues& req);

    // Blocks until one full frame arrives, or the socket closes.
    [[nodiscard]] bool Recv(transport::ParsedFrame& frame);

private:
    explicit ControlConn(int fd) noexcept;

    [[nodiscard]] bool WriteFrame(transport::ControlMsgType type,
                                  const std::vector<std::uint8_t>& payload);
    [[nodiscard]] bool ReadFrame(transport::ParsedFrame& frame);

    int fd_ = -1;
    std::vector<std::uint8_t> inbuf_;
};

}  // namespace te
