#pragma once

#include <cstdint>

namespace te {

inline constexpr int kSecondsPerDay = 24 * 60 * 60;
inline constexpr std::uint64_t kNanosecondsPerSecond = 1'000'000'000;
inline constexpr double kSecondsPerYear = 365.0 * kSecondsPerDay;

}  // namespace te
