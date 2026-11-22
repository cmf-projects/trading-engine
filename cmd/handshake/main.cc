#include "config/config.hpp"
#include "control/conn.hpp"

#include <cstdlib>
#include <exception>
#include <iostream>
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
    if (argc > 1) {
        std::cerr << "handshake takes no arguments\n"
                  << "config: options/engine.toml (override the file with CONFIG=...)\n";
        return EXIT_FAILURE;
    }
    (void)argv;

    try {
        const te::Config cfg = te::LoadConfig(ConfigPath());

        te::ControlConn conn = te::ControlConn::Connect(cfg.uds_path);
        if (!conn.valid()) {
            std::cerr << "connect failed: " << cfg.uds_path << "\n";
            return EXIT_FAILURE;
        }

        const transport::CreateAck ack =
            conn.RequestCreateQueues(transport::CreateQueues{cfg.population_id});
        if (ack.status != transport::AckStatus::Ok) {
            std::cerr << "create failed: population_id=" << ack.population_id
                      << " code=" << static_cast<unsigned>(ack.reason_code) << " "
                      << ack.message << "\n";
            return EXIT_FAILURE;
        }

        std::cout << "population_id=" << ack.population_id << " out=" << ack.out_queue
                  << " in=" << ack.in_queue << "\n";
        return EXIT_SUCCESS;
    } catch (const std::exception& ex) {
        std::cerr << ex.what() << "\n";
        return EXIT_FAILURE;
    }
}
