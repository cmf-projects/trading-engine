#include "app/open.hpp"

namespace te {

std::expected<void, std::string> ValidateFeedConfig(const Config& cfg) {
    if (cfg.fut_dataset.empty() || cfg.opt_dataset.empty()) {
        return std::unexpected("fut_dataset and opt_dataset are required");
    }
    return {};
}

transport::BusOpen MakeOpen(const Config& cfg) {
    return MakeOpen(PopulationConfig{.slots = {cfg}});
}

transport::BusOpen MakeOpen(const PopulationConfig& population) {
    const auto& cfg = population.slots.at(0);
    transport::BusOpen open;
    open.population_id = cfg.population_id;
    open.step_ns = cfg.step_ns;
    // Instruments are not listed up front. Each file is one cursor. A symbol
    // gets a slot when its first row arrives and loses it after expiry.
    open.components.push_back(transport::BusComponent{
        .component_id = "futures",
        .role = transport::BusAssetRole::Future,
        .dataset_path = cfg.fut_dataset,
        .class_code = cfg.class_code,
        .sec_code = "*",
        .tick_size = cfg.tick_size,
    });
    open.components.push_back(transport::BusComponent{
        .component_id = "options",
        .role = transport::BusAssetRole::Option,
        .dataset_path = cfg.opt_dataset,
        .class_code = cfg.class_code,
        .sec_code = "*",
        .tick_size = cfg.tick_size,
    });
    for (const Config& slot : population.slots) {
        open.slots.push_back(transport::BusSlotConfig{
            .slot_id = slot.slot_id,
            .md_lag_ns = slot.md_lag_ns,
            .delta_ns = slot.delta_ns,
            .impact_lambda = slot.impact_lambda,
        });
    }
    return open;
}

}  // namespace te
