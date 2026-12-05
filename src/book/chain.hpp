#pragma once

// The chain is the book view of one slot. The wire stays a flat list.
//   spot -> expiry -> future + strikes -> call and put.
//   spot -> expiry -> future + strikes -> call and put.
// One future book is shared by every strike of its expiry.
// Vectors are filled by BuildChain. Revisit their allocations when this
// runs on every tick.

#include "transport/bus_messages.hpp"

#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace te {

struct Book;

enum class LegKind : unsigned char { Unknown = 0, Spot, Future, Call, Put };

struct Leg {
    const Book* book = nullptr;
    double tick = 0;
    LegKind kind = LegKind::Unknown;
    int expiry = 0;
    double strike = 0;
};

// Open row, before a Book exists. sec_code carries the expiry as YYYYMMDD.
// An option also has a C or P token and a strike, for example
// "20260615 C 1.105".
struct LegDesc {
    std::string component_id;
    double tick = 0;
    LegKind kind = LegKind::Unknown;
    int expiry = 0;
    double strike = 0;
};

struct StrikeNode {
    double strike = 0;
    const Book* call = nullptr;
    const Book* put = nullptr;
    double call_tick = 0;
    double put_tick = 0;
    int option_expiry = 0; // Preserved when a nearby future owns this strike in the trading chain.
};

struct ExpiryNode {
    int expiry = 0;
    const Book* future = nullptr;
    double future_tick = 0;
    std::vector<StrikeNode> strikes;
    int future_expiry = 0;
};

struct Chain {
    const Book* spot = nullptr;
    double spot_tick = 0;
    std::vector<ExpiryNode> expiries;
};

// The future selected when the portfolio first sent an opening IOC.
struct HedgeFutureBinding {
    std::string component_id;
    int option_expiry;
    int future_expiry;
};

struct ChainQuote {
    const Book* future = nullptr;
    double future_tick = 0;
    const Book* option = nullptr;
    double option_tick = 0;
    int option_expiry = 0;
};

[[nodiscard]] std::optional<LegDesc> DescribeComponent(const transport::BusComponent& component);

// component_id form produced from a raw symbol: dots become 'p', other
// separators become '_'. "EUCO_SI_20260313_PS_EU_P_1p1100_0".
[[nodiscard]] std::optional<LegDesc> DescribeEncoded(std::string_view component_id, double tick);

// Days since 1970-01-01. Zero when the date is not a real YYYYMMDD.
[[nodiscard]] int CalendarDays(int yyyymmdd);
[[nodiscard]] double YearFraction(int yyyymmdd, std::uint64_t now_ns);

[[nodiscard]] Chain BuildChain(std::span<const Leg> legs, bool by_option_expiry = false);

// expiry 0 selects the chain only when it contains one expiry.
// The future is returned even when that strike has no book on this side.
[[nodiscard]] ChainQuote FindQuote(const Chain& chain, int expiry, double strike, bool call,
                                   std::string_view component_id = {});

}  // namespace te
