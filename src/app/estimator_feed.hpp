#pragma once

#include "book/book.hpp"
#include "config/config.hpp"
#include "estimator/journal.hpp"

#include <cstdint>
#include <expected>
#include <optional>
#include <string>
#include <unordered_map>

namespace te {

// Observes raw option quotes independently of strategy selection or positions.
// The caller holds the slot dump lock from Begin through Finish.
class EstimatorFeed {
public:
    [[nodiscard]] std::expected<void, std::string> Begin(const Config&);
    [[nodiscard]] std::expected<void, std::string> OnTick(const SlotBooks&, std::uint64_t now_ns);
    [[nodiscard]] std::expected<void, std::string> Finish(std::uint64_t now_ns);

private:
    Config config_;
    MarketTime clock_;
    EstimatorJournal journal_;
    std::optional<std::uint64_t> next_sample_ns_;
    std::optional<std::uint64_t> last_tick_ns_;
    bool begun_ = false;
    std::unordered_map<std::string, std::string> underlying_by_option_;
};

} // namespace te
