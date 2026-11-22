#pragma once

// Attach the SPSC pair from CreateAck, open one population, and fold every
// Tick into Books. Orders are not sent. Each tick ends with Advance.

#include "book/book.hpp"
#include "config/config.hpp"
#include "control/conn.hpp"

#include <string>

namespace te {

struct FeedResult {
    int ticks = 0;
    int trades = 0;
    bool ok = false;
    std::string error;
    Books books;
};

// `ack` is a successful CreateQueues response. The venue must already be listening.
[[nodiscard]] FeedResult RunFeed(ControlConn& conn, const Config& cfg,
                                 const transport::CreateAck& ack);

}  // namespace te
