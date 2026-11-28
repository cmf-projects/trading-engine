#pragma once

// Build BusOpen: one future file and one option file, plus one slot from Config.
// Symbols are registered later, when their first row arrives.

#include "config/config.hpp"

#include "transport/bus_messages.hpp"

#include <expected>
#include <string>

namespace te {

// Both fut_dataset and opt_dataset must be set before MakeOpen.
[[nodiscard]] std::expected<void, std::string> ValidateFeedConfig(const Config& cfg);

[[nodiscard]] transport::BusOpen MakeOpen(const Config& cfg);

}  // namespace te
