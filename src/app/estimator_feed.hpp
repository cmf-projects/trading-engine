#pragma once

#include "book/book.hpp"
#include "config/config.hpp"
#include "estimator/journal.hpp"
#include "estimator/rv_journal.hpp"

#include <cstdint>
#include <expected>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

namespace te {

// Observes raw books independently of strategy selection or positions.
// The caller holds the slot dump lock from Begin through Finish.
class EstimatorFeed {
public:
    [[nodiscard]] std::expected<void, std::string> Begin(const Config&);
    [[nodiscard]] std::expected<void, std::string> OnTick(const SlotBooks&, std::uint64_t now_ns);
    [[nodiscard]] std::expected<void, std::string> Finish(std::uint64_t now_ns);

private:
    struct FutureContract {
        int expiry;
        double tick;
        std::uint64_t last_trade_ns;
    };
    using Status = std::expected<void, std::string>;

    [[nodiscard]] Status OnRvTick(const SlotBooks&, std::uint64_t now);
    [[nodiscard]] Status SampleRv(std::uint64_t now, std::uint64_t interval);

    Config config_;
    MarketTime clock_;
    EstimatorJournal journal_;
    std::optional<RvJournal> rv_journal_;
    std::unordered_map<std::string, std::optional<FutureContract>> future_contracts_;
    std::vector<RvObservation> visible_futures_;
    std::vector<RvObservation> rv_sample_;
    double tick_size_ = 0;
    std::optional<std::uint64_t> next_sample_ns_;
    std::optional<std::uint64_t> last_tick_ns_;
    bool begun_ = false;
    std::unordered_map<std::string, std::string> underlying_by_option_;
};

} // namespace te
