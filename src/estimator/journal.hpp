#pragma once

#include "estimator/evaluator.hpp"
#include "estimator/settings.hpp"

#include <cstdint>
#include <expected>
#include <memory>
#include <optional>
#include <span>
#include <string>

namespace te {

struct EstimatorInstrument {
    std::string option_id;
    std::string symbol;
    std::string underlying_id;
    int expiry = 0;
    double strike = 0;
    char right = 'C';
    std::uint64_t expiry_ns = 0;
};

struct EstimatorObservation {
    EstimatorInstrument instrument;
    std::optional<double> option_bid, option_ask, forward_mid, time_to_expiry;
    std::optional<double> iv_bid, iv_mid, iv_ask;
    // Oldest timestamp among both quote sides; never after the observation clock.
    std::optional<std::uint64_t> option_quote_ns, underlying_quote_ns;
    // Exclusive end of the common open session. Zero means no bound supplied.
    std::uint64_t valid_until_ns = 0;
    std::string status = "ok";
};

// Buffered journals of online IV forecasts. One OnSample call is the complete
// instrument snapshot at its timestamp. Target matches never use a later sample.
// The journal owns only bounded per-model state and outstanding horizons; historic
// rows needed for pending scores are also written at resume. Call Finish even
// on feed errors to classify pending rows.
class EstimatorJournal {
public:
    EstimatorJournal();
    ~EstimatorJournal();
    EstimatorJournal(const EstimatorJournal&) = delete;
    EstimatorJournal& operator=(const EstimatorJournal&) = delete;

    // Refuses existing journal files. The caller owns the session directory lock.
    [[nodiscard]] std::expected<void, std::string> Begin(const std::string& directory,
        const EstimatorSettings& settings, const std::string& provenance = {});
    // Bind one estimator per instrument before its first row. Required for ensembles.
    // All instruments in the journal must use the same path. The engine
    // owns the model and callback sources through Finish. It updates them
    // before each OnSample. A binding is unique by both model and instrument.
    [[nodiscard]] std::expected<void, std::string> Bind(const std::string& id, const estimator::IvView& model,
                                                         estimator::ReadSourceTimes times);
    // Research path only. Restore after Begin and binding all saved instruments.
    void Checkpoint(checkpoint::Archive&);
    [[nodiscard]] std::optional<std::uint64_t> LastSample() const;
    [[nodiscard]] const EstimatorInstrument& Instrument(const std::string& id) const;
    [[nodiscard]] std::expected<void, std::string> OnSample(std::uint64_t now_ns,
        std::span<const EstimatorObservation> observations);
    [[nodiscard]] std::expected<void, std::string> Finish(std::uint64_t now_ns);

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace te
