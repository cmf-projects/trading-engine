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

struct RvObservation {
    std::string future_id;
    int expiry = 0;
    std::uint64_t last_trade_ns = 0;
    std::uint64_t valid_until_ns = 0; // Exclusive session end. Zero outside a session.
    std::optional<double> mid;
    std::optional<std::uint64_t> quote_ns;
    std::string status = "ok";
    // Only with Bind. Missing means no return on this step, including a rebase.
    std::optional<double> prepared_log_return{};
};

// Each sample represents the same grid point for every futures contract.
// Forecasts are issued once; their targets are sums of subsequent squared
// log returns. A gap invalidates every target window that crosses it.
class RvJournal {
public:
    RvJournal();
    ~RvJournal();
    RvJournal(const RvJournal&) = delete;
    RvJournal& operator=(const RvJournal&) = delete;

    [[nodiscard]] std::expected<void, std::string> Begin(const std::string& directory,
        const EstimatorSettings& settings, const std::string& provenance = {});
    // Bind one estimator per instrument before its first row. Required for ensembles.
    // All instruments in the journal must use the same path. The engine
    // owns the model and callback sources through Finish. It updates them
    // before each OnSample. A binding is unique by both model and instrument.
    [[nodiscard]] std::expected<void, std::string> Bind(const std::string& id, const estimator::RvView& model,
                                                         estimator::ReadSourceTimes times);
    // Research path only. Restore after Begin and binding all saved instruments.
    void Checkpoint(checkpoint::Archive&);
    [[nodiscard]] std::optional<std::uint64_t> LastSample() const;
    [[nodiscard]] std::optional<double> PreviousMid(const std::string& id) const;
    [[nodiscard]] bool MatchesFuture(const std::string& id, int expiry, std::uint64_t last_trade_ns) const;
    [[nodiscard]] std::expected<void, std::string> OnSample(std::uint64_t now,
        std::span<const RvObservation> observations);
    [[nodiscard]] std::expected<void, std::string> Finish();

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace te
