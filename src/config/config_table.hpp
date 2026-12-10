#pragma once

#include "config/config.hpp"

namespace te::detail {

toml::table ReadToml(const std::string& path);
Config ParseConfig(const toml::table& table, bool strict = false);
toml::table ConfigTable(const Config& cfg, bool include_strategy = false);
bool IsIdentifier(const std::string& id);
std::uint32_t ReadSlotId(const toml::table& table);

}  // namespace te::detail
