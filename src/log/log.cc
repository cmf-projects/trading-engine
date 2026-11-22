#include "log/log.hpp"

#include <spdlog/sinks/stdout_color_sinks.h>

#include <memory>

namespace te {

void InitLogging() {
    auto sink = std::make_shared<spdlog::sinks::stderr_color_sink_mt>();
    auto logger = std::make_shared<spdlog::logger>("trading-engine", sink);
    spdlog::set_default_logger(std::move(logger));
    spdlog::set_level(static_cast<spdlog::level::level_enum>(SPDLOG_ACTIVE_LEVEL));
    spdlog::flush_on(spdlog::level::warn);
    spdlog::set_pattern("[%Y-%m-%d %H:%M:%S.%e] [%^%l%$] %v");
}

}  // namespace te
