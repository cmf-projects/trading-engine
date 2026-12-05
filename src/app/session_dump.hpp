#pragma once

// One population, many strategies. Files land in
// <dump_dir>/<population_id>/<slot_id>/.

#include "book/book.hpp"
#include "strategy/gamma_scalping/option_spread.hpp"
#include "config/config.hpp"
#include "consumer/orders.hpp"
#include "strategy/gamma_scalping/vol_misprice.hpp"
#include "transport/bus_messages.hpp"

#include <array>
#include <cstdint>
#include <expected>
#include <fstream>
#include <string>
#include <unordered_map>
#include <vector>

namespace te {

class SessionDump {
public:
    SessionDump(const Config& cfg, double tick_size);
    ~SessionDump();
    SessionDump(const SessionDump&) = delete;
    SessionDump& operator=(const SessionDump&) = delete;

    [[nodiscard]] std::expected<void, std::string> Begin(std::uint32_t slot_id);
    void NoteFill(std::uint32_t slot_id, std::uint64_t time_ns, std::uint64_t order_id, std::string instrument,
                  std::uint64_t qty, transport::BusPrice price, const LiveOrder& order);
    // Retain the last two-sided mid and the last nonempty side books for traded instruments.
    void NoteBooks(const SlotBooks& books);
    [[nodiscard]] bool FullDiagnostics() const { return cfg_.full_diagnostics; }
    void NoteOptionSpreads(const SlotBooks&, std::uint64_t now);
    void NoteGamma(std::uint32_t slot_id, std::uint64_t now, std::span<const GammaQuote> rows,
                   const VolMisprice& strategy);
    void NotePortfolioDecision(std::uint32_t slot_id, std::uint64_t now, const VolMisprice&);
    void NotePortfolioOrder(std::uint64_t now, std::uint64_t id, const TouchOrder&);
    void NotePortfolioCancel(std::uint32_t slot_id, std::uint64_t now, std::uint64_t id, const LiveOrder&);
    void NoteExit(std::uint32_t slot_id, const Market&, Position seen, const VolMisprice&);
    void NoteSvi(std::uint32_t slot_id, std::uint64_t now, const VolMisprice& strategy);
    void NoteRisk(const SlotBooks&, std::uint64_t, const VolMisprice&, const Position&, const ChainQuote&);
    [[nodiscard]] std::expected<void, std::string> Finish(const VolMisprice& strategy);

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
        int directory_fd = -1;
        std::ofstream svi_log, risk_log, gamma_log, spread_log, exit_log, portfolio_log, portfolio_order_log;
        struct LastSpread {
            OptionSpreadQuote quote;
            std::uint64_t seen;
        };
        std::unordered_map<std::string, LastSpread> last_spreads;
        struct Holding {
            double qty = 0, avg = 0, scale = 1, realized = 0, cash = 0;
            std::optional<double> mark;
            bool option = false;
            std::vector<Level> last_bids, last_asks;
        };
        std::unordered_map<std::string, Holding> positions;
        std::vector<std::string> first_fill_order;
        double cash = 0, hedge_cost = 0;
        std::uint64_t hedge_fills = 0, hedge_volume = 0;
        double long_premium = 0, peak_long_premium = 0;
        double long_premium_pnl = 0, peak_premium_pnl = 0, option_commission = 0, option_spread = 0;
        std::size_t option_fills_without_mid = 0;
        struct Risk {
            std::uint64_t time_ns = 0;
            std::string future;
            double residual = NAN, forward = NAN;
            bool above_limit = false;
            double seconds = 0, above_seconds = 0, absolute = 0, squared = 0, maximum = 0;
            double delta_pnl = 0, increment_mean = 0, increment_m2 = 0;
            std::size_t increments = 0;
        } risk;
        bool unit_scale = true, short_option_opened = false;
        std::size_t fill_count = 0;
        std::uint64_t first_fill_time = 0, last_fill_time = 0;
        std::vector<Fill> pending_fills;
        std::uintmax_t trade_bytes = 0;
        bool retry_trades = false;
    };

    struct DiagnosticLog {
        const char* name;
        std::ofstream Slot::*stream;
    };
    static constexpr std::array kDiagnosticLogs{
        DiagnosticLog{"svi_fits.tsv", &Slot::svi_log},
        DiagnosticLog{"hedge_risk.tsv", &Slot::risk_log},
        DiagnosticLog{"gamma_scores.tsv", &Slot::gamma_log},
        DiagnosticLog{"option_spread_estimates.tsv", &Slot::spread_log},
        DiagnosticLog{"gamma_exit.tsv", &Slot::exit_log},
        DiagnosticLog{"portfolio_decisions.tsv", &Slot::portfolio_log},
        DiagnosticLog{"portfolio_orders.tsv", &Slot::portfolio_order_log},
    };

    std::ofstream& PortfolioOrders(std::uint32_t slot_id);
    [[nodiscard]] std::string LogPath(std::uint32_t slot_id, std::ofstream Slot::*stream) const;
    [[nodiscard]] std::expected<void, std::string> BeginSlot(std::uint32_t slot_id, Slot&);
    Slot& SlotFor(std::uint32_t slot_id);
    [[nodiscard]] std::expected<void, std::string> WriteTrades(std::uint32_t slot_id, Slot& slot, bool final_pass);
    [[nodiscard]] std::expected<void, std::string> WriteSummary(std::uint32_t slot_id, const Slot& slot,
                                                               const VolMisprice& strategy) const;
    [[nodiscard]] std::expected<void, std::string> WriteConfig(std::uint32_t slot_id) const;
    [[nodiscard]] std::expected<void, std::string> WriteModel(std::uint32_t slot_id,
                                                             const VolMisprice& strategy) const;
    [[nodiscard]] std::string Dir(std::uint32_t slot_id) const;

    Config cfg_;
    double tick_size_ = 0.01;
    std::unordered_map<std::uint32_t, Slot> slots_;
};

}  // namespace te
