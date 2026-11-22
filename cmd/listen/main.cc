#include "config/config.hpp"
#include "control/conn.hpp"
#include "consumer/run.hpp"
#include "log/log.hpp"

#include <cstdlib>
#include <exception>
#include <string>

namespace {

[[nodiscard]] std::string ConfigPath() {
    if (const char* path = std::getenv("CONFIG"); path != nullptr && path[0] != '\0') {
        return path;
    }
    return "options/engine.toml";
}

}  // namespace

int main(int argc, char** argv) {
    te::InitLogging();
    if (argc > 1) {
        LOG_ERROR(
            "listen takes no arguments; config is options/engine.toml (override with CONFIG=...)");
        return EXIT_FAILURE;
    }
    (void)argv;

    try {
        const te::Config cfg = te::LoadConfig(ConfigPath());
        te::ControlConn conn = te::ControlConn::Connect(cfg.uds_path);
        if (!conn.valid()) {
            LOG_ERROR("connect failed: {}", cfg.uds_path);
            return EXIT_FAILURE;
        }

        const transport::CreateAck ack =
            conn.RequestCreateQueues(transport::CreateQueues{cfg.population_id});
        if (ack.status != transport::AckStatus::Ok) {
            LOG_ERROR("create failed: population_id={} code={} {}", ack.population_id,
                      static_cast<unsigned>(ack.reason_code), ack.message);
            return EXIT_FAILURE;
        }

        const te::FeedResult result = te::RunFeed(conn, cfg, ack);
        if (!result.ok) {
            return EXIT_FAILURE;
        }
        LOG_INFO("ticks={} trades={}", result.ticks, result.trades);
        return EXIT_SUCCESS;
    } catch (const std::exception& ex) {
        LOG_ERROR("{}", ex.what());
        return EXIT_FAILURE;
    }
}
