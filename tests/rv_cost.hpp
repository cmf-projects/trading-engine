#pragma once

#include "book/book.hpp"
#include "config/config.hpp"

#include <chrono>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace rv_cost {

using Clock = std::chrono::steady_clock;
using Ns = std::chrono::nanoseconds;

struct Frame {
    std::uint64_t time;
    te::SlotBooks books;
};

struct Metric {
    std::string stage;
    std::uint64_t operations;
    Ns elapsed;
};

struct Prediction {
    std::uint64_t time;
    std::string future;
    int seconds;
    std::optional<double> variance;
    bool operator==(const Prediction&) const = default;
};

using Metrics = std::vector<Metric>;
using Predictions = std::vector<Prediction>;

// Cross-check the timed calls against the same tape with no per-call timers.
Predictions MeasureModels(const te::Config&, const std::vector<Frame>&, Metrics&);

}  // namespace rv_cost
