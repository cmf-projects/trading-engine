#pragma once

#include <cmath>
#include <cstdint>
#include <iomanip>
#include <optional>
#include <ostream>
#include <sstream>
#include <string>

namespace te::journal_io {

inline bool SafeText(const std::string& value) {
    return value.find_first_of("\t\r\n") == std::string::npos && value.find('\0') == std::string::npos;
}

inline std::string Json(const std::string& value) {
    std::ostringstream out;
    out << '"';
    for (const unsigned char c : value) {
        if (c == '"' || c == '\\') out << '\\' << c;
        else if (c < 0x20) out << "\\u" << std::hex << std::setw(4) << std::setfill('0') << static_cast<unsigned>(c);
        else out << c;
    }
    out << '"';
    return out.str();
}

inline void Number(std::ostream& out, std::optional<double> value) {
    if (value && std::isfinite(*value)) out << *value;
}

inline std::optional<double> Age(std::uint64_t now, std::optional<std::uint64_t> stamp) {
    if (!stamp || *stamp > now) return {};
    return static_cast<double>(now - *stamp) / 1'000'000.0;
}

}  // namespace te::journal_io
