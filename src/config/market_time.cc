#include "config/market_time.hpp"

#include <algorithm>
#include <cmath>
#include <stdexcept>
#include <limits>

namespace te {
namespace {
using namespace std::chrono;

sys_time<nanoseconds> Time(std::uint64_t ns) {
    return sys_time<nanoseconds>{nanoseconds{ns}};
}
}

void MarketTime::Configure(const MarketTimeSettings& settings) {
    settings_ = settings;
    zone_ = settings.timezone == "UTC" ? nullptr : std::chrono::locate_zone(settings.timezone);
    const auto valid_cutoff = [](int minute) { return minute >= 0 && minute <= 1440; };
    if (!valid_cutoff(settings.open_minute) || !valid_cutoff(settings.close_minute) ||
        settings.close_minute <= settings.open_minute || !valid_cutoff(settings.option_expiry_minute) ||
        !valid_cutoff(settings.future_expiry_minute) || !std::isfinite(settings.sessions_per_year) ||
        settings.sessions_per_year <= 0 || settings.sessions_per_year > 366) {
        throw std::runtime_error("invalid market_time session, expiry or sessions_per_year");
    }
    const auto valid_last_trade = [](std::optional<int> minute, int expiry) {
        return !minute || (*minute >= 0 && *minute <= expiry);
    };
    if (!valid_last_trade(settings.option_last_trade_minute, settings.option_expiry_minute) ||
        !valid_last_trade(settings.future_last_trade_minute, settings.future_expiry_minute)) {
        throw std::runtime_error("market_time last_trade_minute must be between midnight and expiry");
    }
    for (int date : settings.closed_dates) {
        const year_month_day day{year{date / 10000}, month{static_cast<unsigned>(date / 100 % 100)},
                                 std::chrono::day{static_cast<unsigned>(date % 100)}};
        if (!day.ok() || date < 19700101 || date > 99991231) {
            throw std::runtime_error("invalid market_time.closed_dates entry");
        }
    }
    continuous_ = settings.open_minute == 0 && settings.close_minute == 1440 &&
                  !settings.weekdays_only && settings.closed_dates.empty();
    annual_trading_seconds_ = settings.sessions_per_year * (settings.close_minute - settings.open_minute) * 60;
}

sys_seconds MarketTime::ToSystem(Days day, int minute) const {
    const auto time = day + minutes{minute};
    return zone_ ? zone_->to_sys(time, choose::earliest) : sys_seconds{time.time_since_epoch()};
}

MarketTime::Days MarketTime::Day(std::uint64_t ns) const {
    const auto time = Time(ns);
    return zone_ ? floor<days>(zone_->to_local(time)) : Days{floor<days>(time).time_since_epoch()};
}

bool MarketTime::IsTradingDay(Days local_day) const {
    const weekday weekday{local_day};
    if (settings_.weekdays_only && (weekday == Saturday || weekday == Sunday)) {
        return false;
    }
    const year_month_day day{local_day};
    const int date = int(day.year()) * 10000 + unsigned(day.month()) * 100 + unsigned(day.day());
    return std::ranges::find(settings_.closed_dates, date) == settings_.closed_dates.end();
}

std::uint64_t MarketTime::Timestamp(int date, int minute) const {
    if (date <= 0) {
        return 0;
    }
    const year_month_day day{year{date / 10000}, month{static_cast<unsigned>(date / 100 % 100)},
                             std::chrono::day{static_cast<unsigned>(date % 100)}};
    if (!day.ok()) {
        return 0;
    }
    const auto cut = ToSystem(Days{day}, minute);
    const auto seconds = cut.time_since_epoch().count();
    if (seconds <= 0 || seconds > std::numeric_limits<std::int64_t>::max() /
                                  static_cast<std::int64_t>(kNanosecondsPerSecond)) {
        return 0;
    }
    return static_cast<std::uint64_t>(seconds) * kNanosecondsPerSecond;
}

IocTiming IocTiming::ForFeed(std::int64_t step_ns, std::uint64_t delay_ns) {
    if (step_ns <= 0) {
        // Event clocks have no known next tick. Allow one latency period
        // to observe another market event before the last safe send.
        return {delay_ns, delay_ns};
    }
    const auto step = static_cast<std::uint64_t>(step_ns);
    const auto steps = std::max(std::uint64_t{1}, delay_ns / step + (delay_ns % step != 0));
    const auto max = std::numeric_limits<std::uint64_t>::max();
    return {steps <= max / step ? steps * step : max, step};
}

std::uint64_t IocTiming::CloseDeadline(std::uint64_t cutoff) const {
    const auto last_send = cutoff - std::min(cutoff, match_delay_ns);
    return last_send - std::min(last_send, decision_interval_ns);
}

std::uint64_t MarketTime::Expiry(int date, bool option) const {
    return Timestamp(date, option ? settings_.option_expiry_minute : settings_.future_expiry_minute);
}

std::uint64_t MarketTime::LastTrade(int date, bool option) const {
    const int minute = option ? settings_.option_last_trade_minute.value_or(settings_.option_expiry_minute)
                              : settings_.future_last_trade_minute.value_or(settings_.future_expiry_minute);
    return Timestamp(date, minute);
}

bool MarketTime::CanTrade(int date, bool option, std::uint64_t now, std::uint64_t delay) const {
    const auto cutoff = LastTrade(date, option);
    return date == 0 || (now < cutoff && delay < cutoff - now);
}

double MarketTime::Tenor(int date, std::uint64_t now, bool option) const {
    const auto expiry = Expiry(date, option);
    return expiry ? static_cast<double>((static_cast<long double>(expiry) - now) /
                                        (kSecondsPerYear * kNanosecondsPerSecond)) : 0;
}

std::vector<TradingInterval> MarketTime::TradingIntervals(std::uint64_t now, double seconds) const {
    if (!(seconds > 0 && std::isfinite(seconds))) {
        return {};
    }
    if (continuous_) {
        return {{0, seconds}};
    }
    return TradingSessions(now, seconds, std::numeric_limits<std::size_t>::max());
}

std::vector<TradingInterval> MarketTime::TradingSessions(std::uint64_t now, double seconds,
                                                        std::size_t max_sessions) const {
    if (!(seconds > 0 && std::isfinite(seconds)) || max_sessions == 0) {
        return {};
    }
    std::vector<TradingInterval> out;
    const auto first = Time(now);
    for (auto day = Day(now);; day += std::chrono::days{1}) {
        const double open = duration<double>(ToSystem(day, settings_.open_minute) - first).count();
        if (open >= seconds) {
            break;
        }
        if (IsTradingDay(day)) {
            const double close = duration<double>(ToSystem(day, settings_.close_minute) - first).count();
            if (std::max(0., open) < std::min(seconds, close)) {
                out.push_back({std::max(0., open), std::min(seconds, close)});
                if (out.size() == max_sessions) break;
            }
        }
    }
    return out;
}

double MarketTime::TradingSeconds(std::uint64_t now, double seconds) const {
    if (continuous_) {
        return seconds;
    }
    double total = 0;
    for (const auto& session : TradingIntervals(now, seconds)) {
        total += session.close - session.open;
    }
    return total;
}

bool MarketTime::SameSession(std::uint64_t first, std::uint64_t second) const {
    if (continuous_) {
        return true;
    }
    const auto day = Day(first);
    return Day(second) == day && IsTradingDay(day) &&
           ToSystem(day, settings_.open_minute) <= Time(first) &&
           Time(second) < ToSystem(day, settings_.close_minute);
}

}  // namespace te
