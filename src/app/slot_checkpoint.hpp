#pragma once

#include "app/estimator_feed.hpp"

namespace te {

// Per-slot staging keeps the old file intact through session and dump finalization.
class SlotCheckpoint {
public:
    explicit SlotCheckpoint(const Config& cfg) : cfg_(cfg) {}
    ~SlotCheckpoint();
    SlotCheckpoint(const SlotCheckpoint&) = delete;
    SlotCheckpoint& operator=(const SlotCheckpoint&) = delete;

    void Restore(EstimatorFeed&, Books&);
    void SetFeedMode(bool source_keyframes, bool source_timestamps);
    bool CheckFrame(const SlotBooks&, const transport::BusTick&, const transport::BusSlotTick&);
    bool NeedsCheck() const { return last_tick_ || check_futures_ || check_options_; }
    void Stage(EstimatorFeed&, const SlotBooks*, std::uint64_t now);
    void Publish();

private:
    const Config& cfg_;
    std::optional<std::uint64_t> last_tick_;
    bool check_futures_ = false, check_options_ = false;
    bool source_snapshot_keyframes_ = false;
    bool source_timestamps_ = false;
    std::string temporary_;
};

}  // namespace te
