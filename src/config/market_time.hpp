#pragma once

#include "common/time.hpp"

#include <chrono>
#include <cstddef>
#include <optional>
#include <string>
#include <vector>

namespace te {

struct MarketTimeSettings {
    std::string timezone = "UTC";
    int open_minute = 0;
    int close_minute = 1440;
    int option_expiry_minute = 0;
    int future_expiry_minute = 0;
    bool weekdays_only = false;
    double sessions_per_year = 365;
    std::vector<int> closed_dates;
    std::optional<int> option_last_trade_minute;
    std::optional<int> future_last_trade_minute;
};

struct IocTiming {
    std::uint64_t match_delay_ns = 0;
    std::uint64_t decision_interval_ns = 0;

    [[nodiscard]] static IocTiming ForFeed(std::int64_t step_ns, std::uint64_t delay_ns);
    [[nodiscard]] std::uint64_t CloseDeadline(std::uint64_t cutoff) const;
};

struct TradingInterval {
    double open, close;  // calendar seconds from the start of the forecast
};

class MarketTime {
public:
    void Configure(const MarketTimeSettings&);
    [[nodiscard]] std::uint64_t Expiry(int date, bool option = true) const;
    [[nodiscard]] std::uint64_t LastTrade(int date, bool option = true) const;
    [[nodiscard]] bool CanTrade(int date, bool option, std::uint64_t now, std::uint64_t delay = 0) const;
    [[nodiscard]] double Tenor(int date, std::uint64_t now, bool option = true) const;
    [[nodiscard]] double AnnualTradingSeconds() const { return annual_trading_seconds_; }
    [[nodiscard]] std::vector<TradingInterval> TradingIntervals(std::uint64_t now, double seconds) const;
    // Keeps calendar session boundaries even when sessions form a continuous interval.
    [[nodiscard]] std::vector<TradingInterval> TradingSessions(std::uint64_t now, double seconds,
                                                             std::size_t max_sessions) const;
    [[nodiscard]] double TradingSeconds(std::uint64_t now, double seconds) const;
    [[nodiscard]] bool SameSession(std::uint64_t first, std::uint64_t second) const;

private:
    using Days = std::chrono::local_days;
    [[nodiscard]] std::chrono::sys_seconds ToSystem(Days, int minute) const;
    [[nodiscard]] std::uint64_t Timestamp(int date, int minute) const;
    [[nodiscard]] Days Day(std::uint64_t) const;
    [[nodiscard]] bool IsTradingDay(Days) const;

    MarketTimeSettings settings_;
    const std::chrono::time_zone* zone_ = nullptr;
    double annual_trading_seconds_ = kSecondsPerYear;
    bool continuous_ = true;
};

}  // namespace te
