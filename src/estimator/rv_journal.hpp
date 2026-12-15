#pragma once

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
    [[nodiscard]] std::expected<void, std::string> OnSample(std::uint64_t now,
        std::span<const RvObservation> observations);
    [[nodiscard]] std::expected<void, std::string> Finish();

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace te
