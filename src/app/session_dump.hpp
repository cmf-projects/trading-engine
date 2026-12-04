#pragma once

// One population, many strategies. Files land in
// <dump_dir>/<population_id>/<slot_id>/.

#include "book/book.hpp"
#include "strategy/gamma_scalping/option_spread.hpp"
#include "config/config.hpp"
#include "consumer/orders.hpp"
#include "strategy/gamma_scalping/vol_misprice.hpp"
#include "transport/bus_messages.hpp"

#include <cstdint>
#include <fstream>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace te {

class SessionDump {
public:
    SessionDump(const Config& cfg, double tick_size);

    void NoteFill(std::uint32_t slot_id, std::uint64_t time_ns, std::uint64_t order_id, std::string instrument,
                  std::uint64_t qty, transport::BusPrice price, const LiveOrder& order);
    // Last two-sided mid of an instrument that already has a fill. Empty sides keep the previous mid.
    void NoteBooks(std::uint32_t slot_id, const std::vector<Book>& books);
    void NoteOptionSpreads(const SlotBooks&, std::uint64_t now);
    void NoteGamma(std::uint32_t slot_id, std::uint64_t now, std::span<const GammaQuote> rows,
                   const VolMisprice& strategy);
    void NoteSvi(std::uint32_t slot_id, std::uint64_t now, const VolMisprice& strategy);
    void NoteRisk(const SlotBooks&, std::uint64_t, const VolMisprice&, Position);
    void Finish(const VolMisprice& strategy);

private:
    struct Fill {
        std::uint64_t time_ns = 0;
        std::uint64_t order_id = 0, decision_time_ns = 0;
        std::string instrument;
        // 'C' or 'P' for an option. Zero for a future.
        char right = 0;
        bool has_strike = false;
        double strike = 0;
        int expiry = 0;
        int sign = 0;
        std::uint64_t qty = 0;
        double price = 0;
        double scale = 1, decision_mid = NAN;
        std::optional<OptionFillCost> option_cost;
    };
    struct Slot {
        std::ofstream svi_log, risk_log, gamma_log, spread_log;
        struct LastSpread {
            OptionSpreadQuote quote;
            std::uint64_t seen;
        };
        std::unordered_map<std::string, LastSpread> last_spreads;
        struct Holding {
            double qty = 0, scale = 1;
        };
        std::unordered_map<std::string, Holding> positions;
        double cash = 0, hedge_cost = 0;
        std::uint64_t hedge_fills = 0, hedge_volume = 0;
        std::vector<Fill> fills;
        std::unordered_set<std::string> traded;
        std::unordered_map<std::string, double> marks;
        std::size_t flushed = 0;
        bool wrote = false;
    };

    void WriteTrades(std::uint32_t slot_id, Slot& slot, bool final_pass);
    void WriteSummary(std::uint32_t slot_id, const Slot& slot, const VolMisprice& strategy) const;
    void WriteConfig(std::uint32_t slot_id) const;
    void WriteModel(std::uint32_t slot_id, const VolMisprice& strategy) const;
    [[nodiscard]] std::string Dir(std::uint32_t slot_id) const;

    Config cfg_;
    double tick_size_ = 0.01;
    std::unordered_map<std::uint32_t, Slot> slots_;
};

}  // namespace te
