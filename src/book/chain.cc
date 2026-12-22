#include "book/chain.hpp"
#include "common/time.hpp"

#include "book/book.hpp"
#include "log/log.hpp"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdlib>
#include <string>
#include <string_view>
#include <utility>

namespace te {
namespace {

constexpr double kStrikeTol = 1e-6;

[[nodiscard]] ExpiryNode* FindExpiry(Chain& chain, int expiry) {
    for (ExpiryNode& node : chain.expiries) {
        if (node.expiry == expiry) {
            return &node;
        }
    }
    return nullptr;
}

[[nodiscard]] StrikeNode* FindStrike(ExpiryNode& node, double strike) {
    for (StrikeNode& level : node.strikes) {
        if (std::abs(level.strike - strike) <= kStrikeTol) {
            return &level;
        }
    }
    return nullptr;
}

}  // namespace

namespace {

[[nodiscard]] std::optional<int> DateIn(std::string_view text) {
    for (std::size_t i = 0; i + 8 <= text.size(); ++i) {
        if (i > 0 && std::isdigit(static_cast<unsigned char>(text[i - 1])) != 0) {
            continue;
        }
        if (i + 8 < text.size() && std::isdigit(static_cast<unsigned char>(text[i + 8])) != 0) {
            continue;
        }
        int value = 0;
        bool digits = true;
        for (int k = 0; k < 8; ++k) {
            const unsigned char ch = static_cast<unsigned char>(text[i + static_cast<std::size_t>(k)]);
            if (std::isdigit(ch) == 0) {
                digits = false;
                break;
            }
            value = value * 10 + (ch - '0');
        }
        if (digits) {
            return value;
        }
    }
    return std::nullopt;
}

[[nodiscard]] bool TokenIs(std::string_view token, char mark) {
    return token.size() == 1 && token[0] == mark;
}

}  // namespace

std::optional<LegDesc> DescribeComponent(const transport::BusComponent& component) {
    if (component.component_id.empty()) {
        return std::nullopt;
    }
    double tick = 0;
    try {
        tick = std::stod(component.tick_size);
    } catch (const std::exception&) {
        return std::nullopt;
    }
    if (!(tick > 0.0)) {
        return std::nullopt;
    }
    LegDesc desc;
    desc.component_id = component.component_id;
    desc.tick = tick;
    if (component.role == transport::BusAssetRole::Spot) {
        desc.kind = LegKind::Spot;
        return desc;
    }
    const std::optional<int> expiry = DateIn(component.sec_code);
    if (!expiry) {
        return std::nullopt;
    }
    desc.expiry = *expiry;
    if (component.role == transport::BusAssetRole::Future) {
        desc.kind = LegKind::Future;
        return desc;
    }
    if (component.role != transport::BusAssetRole::Option) {
        return std::nullopt;
    }
    std::string_view rest(component.sec_code);
    bool saw_right = false;
    while (!rest.empty()) {
        const std::size_t cut = rest.find(' ');
        const std::string_view token = rest.substr(0, cut);
        rest = cut == std::string_view::npos ? std::string_view{} : rest.substr(cut + 1);
        if (!saw_right) {
            if (TokenIs(token, 'C') || TokenIs(token, 'P')) {
                desc.kind = TokenIs(token, 'C') ? LegKind::Call : LegKind::Put;
                saw_right = true;
            }
            continue;
        }
        try {
            desc.strike = std::stod(std::string(token));
        } catch (const std::exception&) {
            return std::nullopt;
        }
        if (!(desc.strike > 0.0)) {
            return std::nullopt;
        }
        return desc;
    }
    return std::nullopt;
}

std::optional<LegDesc> DescribeEncoded(std::string_view component_id, double tick) {
    if (component_id.empty() || !(tick > 0.0)) {
        return std::nullopt;
    }
    LegDesc desc;
    desc.component_id = std::string(component_id);
    desc.tick = tick;
    std::string token;
    std::string strike_token;
    bool saw_right = false;
    auto take = [&](std::string_view piece) {
        if (piece.size() == 8) {
            bool digits = true;
            for (const char c : piece) {
                if (c < '0' || c > '9') {
                    digits = false;
                    break;
                }
            }
            if (digits) {
                desc.expiry = std::stoi(std::string(piece));
            }
        }
        if (!saw_right && (piece == "C" || piece == "P")) {
            desc.kind = piece == "C" ? LegKind::Call : LegKind::Put;
            saw_right = true;
            return;
        }
        if (saw_right && strike_token.empty()) {
            strike_token = std::string(piece);
        }
    };
    std::size_t begin = 0;
    for (std::size_t i = 0; i <= component_id.size(); ++i) {
        if (i == component_id.size() || component_id[i] == '_') {
            if (i > begin) {
                take(component_id.substr(begin, i - begin));
            }
            begin = i + 1;
        }
    }
    if (desc.expiry <= 0) {
        return std::nullopt;
    }
    if (!saw_right) {
        desc.kind = LegKind::Future;
        return desc;
    }
    for (char& c : strike_token) {
        if (c == 'p') {
            c = '.';
        }
    }
    try {
        desc.strike = std::stod(strike_token);
    } catch (const std::exception&) {
        return std::nullopt;
    }
    if (!(desc.strike > 0.0)) {
        return std::nullopt;
    }
    return desc;
}

Chain BindChain(const Books& books, std::uint32_t slot_id, std::span<const LegDesc> legs, bool by_option_expiry,
                const HedgeFutureBinding* hedge) {
    const auto it = std::ranges::find(books.slots(), slot_id, &SlotBooks::slot_id);
    return it == books.slots().end() ? Chain{} : it->BoundChain(legs, by_option_expiry, hedge);
}

Chain SlotBooks::BoundChain(std::span<const LegDesc> legs, bool by_option_expiry,
                            const HedgeFutureBinding* hedge) const {
    std::vector<Leg> ready;
    ready.reserve(legs.size());
    for (const LegDesc& desc : legs) {
        const Book* book = Find(desc.component_id);
        if (book == nullptr) {
            continue;
        }
        ready.push_back(Leg{
            .book = book,
            .tick = desc.tick,
            .kind = desc.kind,
            .expiry = desc.expiry,
            .strike = desc.strike,
        });
    }
    auto chain = BuildChain(ready, by_option_expiry);
    if (hedge) {
        const auto node = std::ranges::find(chain.expiries, hedge->option_expiry, &ExpiryNode::expiry);
        if (node != chain.expiries.end()) {
            const auto future = std::ranges::find_if(ready, [&](const Leg& leg) {
                return leg.kind == LegKind::Future && leg.book->component_id == hedge->component_id;
            });
            // A missing pinned book leaves the hedge unavailable until it returns.
            node->future = future == ready.end() ? nullptr : future->book;
            node->future_tick = future == ready.end() ? 0 : future->tick;
            node->future_expiry = hedge->future_expiry;
        }
    }
    return chain;
}

[[nodiscard]] int CalendarDays(int yyyymmdd) {
    const int year = yyyymmdd / 10000;
    const unsigned month = static_cast<unsigned>((yyyymmdd / 100) % 100);
    const unsigned day = static_cast<unsigned>(yyyymmdd % 100);
    if (year < 1970 || month < 1 || month > 12 || day < 1 || day > 31) {
        LOG_WARN("CalendarDays: invalid date yyyymmdd={}", yyyymmdd);
        return 0;
    }
    int y = year;
    y -= month <= 2;
    const int era = (y >= 0 ? y : y - 399) / 400;
    const unsigned yoe = static_cast<unsigned>(y - era * 400);
    const unsigned doy = (153 * (month + (month > 2 ? -3 : 9)) + 2) / 5 + day - 1;
    const unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    return era * 146097 + static_cast<int>(doe) - 719468;
}

double YearFraction(int yyyymmdd, std::uint64_t now_ns) {
    const int days = CalendarDays(yyyymmdd);
    constexpr double day_ns = static_cast<double>(kSecondsPerDay) * kNanosecondsPerSecond;
    return days > 0 ? (days * day_ns - static_cast<double>(now_ns)) / (kSecondsPerYear * kNanosecondsPerSecond) : 0.0;
}

namespace {

[[nodiscard]] bool StrikeLess(const StrikeNode& a, const StrikeNode& b) {
    return a.strike < b.strike;
}

ExpiryNode& EnsureExpiry(Chain& chain, int expiry) {
    if (ExpiryNode* found = FindExpiry(chain, expiry)) {
        return *found;
    }
    ExpiryNode created;
    created.expiry = expiry;
    chain.expiries.push_back(std::move(created));
    return chain.expiries.back();
}

StrikeNode& EnsureStrike(ExpiryNode& node, double strike) {
    if (StrikeNode* found = FindStrike(node, strike)) {
        return *found;
    }
    StrikeNode created;
    created.strike = strike;
    node.strikes.push_back(std::move(created));
    return node.strikes.back();
}

void PlaceLeg(Chain& chain, const Leg& leg) {
    if (leg.book == nullptr) {
        return;
    }
    if (leg.kind == LegKind::Spot) {
        if (chain.spot == nullptr) {
            chain.spot = leg.book;
            chain.spot_tick = leg.tick;
        }
        return;
    }
    if (leg.expiry <= 0) {
        return;
    }
    ExpiryNode& expiry = EnsureExpiry(chain, leg.expiry);
    if (leg.kind == LegKind::Future) {
        if (expiry.future == nullptr) {
            expiry.future = leg.book;
            expiry.future_tick = leg.tick;
            expiry.future_expiry = leg.expiry;
        }
        return;
    }
    if (leg.kind != LegKind::Call && leg.kind != LegKind::Put) {
        return;
    }
    StrikeNode& strike = EnsureStrike(expiry, leg.strike);
    strike.option_expiry = leg.expiry;
    if (leg.kind == LegKind::Call && strike.call == nullptr) {
        strike.call = leg.book;
        strike.call_tick = leg.tick;
    } else if (leg.kind == LegKind::Put && strike.put == nullptr) {
        strike.put = leg.book;
        strike.put_tick = leg.tick;
    }
}

void SortChain(Chain& chain) {
    std::sort(chain.expiries.begin(), chain.expiries.end(),
              [](const ExpiryNode& a, const ExpiryNode& b) { return a.expiry < b.expiry; });
    for (ExpiryNode& expiry : chain.expiries) {
        std::sort(expiry.strikes.begin(), expiry.strikes.end(), StrikeLess);
    }
}

// Options of a cycle expire within three calendar days of that cycle's future.
void AttachNearbyOptions(Chain& chain) {
    std::vector<char> drop(chain.expiries.size(), 0);
    for (std::size_t i = 0; i < chain.expiries.size(); ++i) {
        ExpiryNode& future = chain.expiries[i];
        if (future.future == nullptr) {
            continue;
        }
        const int future_day = CalendarDays(future.expiry);
        if (future_day <= 0) {
            continue;
        }
        for (std::size_t j = 0; j < chain.expiries.size(); ++j) {
            ExpiryNode& option = chain.expiries[j];
            if (j == i || option.future != nullptr || option.strikes.empty()) {
                continue;
            }
            const int option_day = CalendarDays(option.expiry);
            if (option_day <= 0 || std::abs(future_day - option_day) > 3) {
                continue;
            }
            future.strikes.insert(future.strikes.end(), std::make_move_iterator(option.strikes.begin()),
                                  std::make_move_iterator(option.strikes.end()));
            option.strikes.clear();
            drop[j] = 1;
        }
        std::sort(future.strikes.begin(), future.strikes.end(), StrikeLess);
    }
    std::vector<ExpiryNode> kept;
    kept.reserve(chain.expiries.size());
    for (std::size_t i = 0; i < chain.expiries.size(); ++i) {
        if (drop[i] == 0) {
            kept.push_back(std::move(chain.expiries[i]));
        }
    }
    chain.expiries = std::move(kept);
}

}  // namespace

Chain BuildChain(std::span<const Leg> legs, bool by_option_expiry) {
    Chain chain;
    chain.expiries.reserve(legs.size());
    for (const Leg& leg : legs) {
        PlaceLeg(chain, leg);
    }
    SortChain(chain);
    if (by_option_expiry) {
        // Keep actual option maturities separate, including two maturities
        // sharing one future. Only original futures are eligible for pairing.
        for (auto& node : chain.expiries) {
            if (node.future || node.strikes.empty()) {
                continue;
            }
            int nearest = 4;
            for (const Leg& leg : legs) {
                if (leg.kind != LegKind::Future || !leg.book) {
                    continue;
                }
                const int days = std::abs(CalendarDays(leg.expiry) - CalendarDays(node.expiry));
                // The same futures can arrive in either shared or per-slot books.
                // Prefer the earlier expiry on a tie, independent of arrival order.
                if (days < nearest || (days == nearest && node.future && leg.expiry < node.future_expiry)) {
                    nearest = days;
                    node.future = leg.book;
                    node.future_tick = leg.tick;
                    node.future_expiry = leg.expiry;
                }
            }
        }
        std::erase_if(chain.expiries, [](const ExpiryNode& node) { return node.strikes.empty(); });
    } else {
        AttachNearbyOptions(chain);
    }
    return chain;
}

ChainQuote FindQuote(const Chain& chain, int expiry, double strike, bool call, std::string_view component_id) {
    const ExpiryNode* node = nullptr;
    if (expiry == 0) {
        if (chain.expiries.size() == 1) {
            node = &chain.expiries.front();
        }
    } else {
        for (const ExpiryNode& item : chain.expiries) {
            if (item.expiry == expiry) {
                node = &item;
                break;
            }
        }
    }
    ChainQuote quote;
    if (node == nullptr) {
        return quote;
    }
    quote.future = node->future;
    quote.future_tick = node->future_tick;
    for (const StrikeNode& level : node->strikes) {
        if (std::abs(level.strike - strike) > kStrikeTol) {
            continue;
        }
        const Book* option = call ? level.call : level.put;
        if (!option || (!component_id.empty() && option->component_id != component_id)) {
            continue;
        }
        quote.option = option;
        quote.option_tick = call ? level.call_tick : level.put_tick;
        quote.option_expiry = level.option_expiry ? level.option_expiry : node->expiry;
        break;
    }
    return quote;
}

}  // namespace te
