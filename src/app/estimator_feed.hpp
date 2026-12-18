#pragma once

#include "book/book.hpp"
#include "config/config.hpp"
#include "estimator/contract.hpp"
#include "estimator/journal.hpp"
#include "estimator/rv_journal.hpp"
#include "estimator/surface.hpp"
#include "estimator/surface_journal.hpp"

#include <cstdint>
#include <expected>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace te {

enum class ConsumerStatus { Accepted, ModelRefusal, TooOld };

struct ObservationAges {
    std::optional<estimator::Duration> observation, option_quote, future_quote;
    ConsumerStatus status;
};

// Bound to one model. Only an accepted update changes its source timestamps.
struct ObservationTimes {
    std::optional<estimator::Timestamp> observation, option_quote, future_quote;

    template<class Prediction>
    [[nodiscard]] ObservationAges Check(const estimator::ForecastResult<Prediction>& result,
                                       std::optional<estimator::Duration> limit = {}) const {
        const auto age = [&](auto time) -> std::optional<estimator::Duration> {
            if (!time || *time > result.now) return {};
            const auto elapsed = result.now.ns - time->ns;
            if (!std::in_range<estimator::Duration::rep>(elapsed)) return {};
            return estimator::Duration{elapsed};
        };
        ObservationAges ages{age(result.last_observation), {}, {}, ConsumerStatus::ModelRefusal};
        if (observation && observation == result.last_observation) {
            ages.option_quote = age(option_quote);
            ages.future_quote = age(future_quote);
        }
        if (result.prediction)
            ages.status = limit && (!ages.observation || *ages.observation > *limit)
                ? ConsumerStatus::TooOld : ConsumerStatus::Accepted;
        return ages;
    }
};

// One sampler per slot. Externally supplied models must outlive the sampler and have fixed
// requirements. Bind each instance to just one contract before the first tick.
class EstimatorInputs {
public:
    using Iv = estimator::IEstimator<estimator::IvObservation, estimator::IvPrediction>;
    using Rv = estimator::IEstimator<estimator::RvObservation, estimator::RvPrediction>;
    explicit EstimatorInputs(const Config&);
    const ObservationTimes& Bind(const std::string& option_id, Iv&);
    const ObservationTimes& Bind(const std::string& future_id, Rv&);

    // A confirmed halt is a property of the visible snapshot. The current bus
    // has no such signal. Missing quotes alone never imply a halt.
    [[nodiscard]] std::expected<void, std::string> OnTick(const SlotBooks&, std::uint64_t now_ns,
                                                          bool confirmed_halt = false);
    struct Computations { std::size_t iv_mid = 0, log_return = 0, spread = 0; };
    [[nodiscard]] Computations computations() const { return computations_; }

private:
    friend class EstimatorFeed;
    using Status = std::expected<void, std::string>;
    struct FutureContract {
        int expiry;
        double tick;
        std::uint64_t last_trade_ns;
        // Prices from the visible snapshot, including for crossed grid points.
        double bid = 0, ask = 0;
    };
    template<class Model>
    struct Group {
        std::unique_ptr<Model> owned;
        std::unordered_map<Model*, ObservationTimes> models;
        bool requested = false;
        std::optional<double> previous_mid;
    };

    // Research journals borrow the slot's model for each newly visible contract.
    // A companion journal in strategy mode manages its own model catalog.
    template<class Model, class Journal>
    Status Attach(const std::string& id, Group<Model>&, Journal&);
    template<class Model, class Journal>
    void CheckpointGroups(checkpoint::Archive&, const SlotBooks&,
                          std::unordered_map<std::string, Group<Model>>&, Journal&);
    Status Tick(const SlotBooks&, std::uint64_t, bool halt, EstimatorJournal*, RvJournal*, SurfaceJournal*);
    Status SampleSurface(std::uint64_t, std::vector<EstimatorObservation>&, SurfaceJournal&);
    Status OnRvTick(const SlotBooks&, std::uint64_t, bool halt, RvJournal*);
    void ReadFutures(const SlotBooks&, std::uint64_t now, bool all);
    Status SampleRv(std::uint64_t now, std::uint64_t interval, RvJournal*);
    void UpdateHalt(std::uint64_t now, bool halt);
    [[nodiscard]] std::optional<estimator::GapEvent> Gap(std::uint64_t now, bool option,
                                                         bool missing, bool stale) const;

    EstimatorSettings settings_;
    bool research_ = false;
    MarketTime clock_;
    const std::chrono::time_zone* zone_ = nullptr;
    bool weekdays_only_ = false, halted_ = false, halt_since_sample_ = false;
    std::optional<std::uint64_t> previous_sample_ns_;
    std::unordered_set<const void*> bound_;
    std::unordered_map<std::string, Group<Iv>> iv_;
    std::unordered_map<std::string, Group<Rv>> rv_;
    struct Slice {
        std::uint64_t expiry_ns;
        std::unique_ptr<estimator::SurfaceView> model;
    };
    using SliceKey = std::pair<std::string, int>;  // Bound future and option expiry.
    std::map<SliceKey, Slice> surface_;
    Computations computations_;
    std::unordered_map<std::string, std::optional<FutureContract>> future_contracts_;
    std::vector<RvObservation> visible_futures_;
    std::vector<RvObservation> rv_sample_;
    double tick_size_ = 0;
    std::optional<std::uint64_t> next_sample_ns_;
    std::optional<std::uint64_t> last_tick_ns_;
    std::unordered_map<std::string, std::string> underlying_by_option_;
};

// Observes raw books independently of strategy selection or positions.
// The caller holds the slot dump lock from Begin through Finish.
class EstimatorFeed {
public:
    [[nodiscard]] std::expected<void, std::string> Begin(const Config&);
    [[nodiscard]] std::expected<void, std::string> OnTick(const SlotBooks&, std::uint64_t now_ns);
    // The slot's books must already represent the same tick, before any new updates.
    void Checkpoint(checkpoint::Archive&, const SlotBooks&);
    [[nodiscard]] std::expected<void, std::string> Finish(std::uint64_t now_ns);

private:
    std::optional<EstimatorInputs> inputs_;
    EstimatorJournal journal_;
    std::optional<RvJournal> rv_journal_;
    std::optional<SurfaceJournal> surface_journal_;
    bool begun_ = false;
};

} // namespace te
