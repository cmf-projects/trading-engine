#pragma once

#include "common/time.hpp"

#include <chrono>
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
};

struct TradingInterval {
    double open, close;  // calendar seconds from the start of the forecast
};

class MarketTime {
public:
    void Configure(const MarketTimeSettings&);
    [[nodiscard]] std::uint64_t Expiry(int date, bool option = true) const;
    [[nodiscard]] double Tenor(int date, std::uint64_t now, bool option = true) const;
    [[nodiscard]] double AnnualTradingSeconds() const { return annual_trading_seconds_; }
    [[nodiscard]] std::vector<TradingInterval> TradingIntervals(std::uint64_t now, double seconds) const;
    [[nodiscard]] double TradingSeconds(std::uint64_t now, double seconds) const;
    [[nodiscard]] bool SameSession(std::uint64_t first, std::uint64_t second) const;

private:
    using Days = std::chrono::local_days;
    [[nodiscard]] std::chrono::sys_seconds ToSystem(Days, int minute) const;
    [[nodiscard]] Days Day(std::uint64_t) const;
    [[nodiscard]] bool IsTradingDay(Days) const;

    MarketTimeSettings settings_;
    const std::chrono::time_zone* zone_ = nullptr;
    double annual_trading_seconds_ = kSecondsPerYear;
    bool continuous_ = true;
};

}  // namespace te
