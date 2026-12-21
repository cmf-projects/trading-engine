#include "app/session_dump.hpp"
#include "strategy/gamma_scalping/gamma_score.hpp"
#include "strategy/gamma_scalping/numeric.hpp"

#include "book/book.hpp"
#include "book/chain.hpp"
#include "log/log.hpp"

#include <algorithm>
#include <cerrno>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <stdexcept>
#include <iomanip>
#include <fcntl.h>
#include <sys/file.h>
#include <unistd.h>

namespace te {
namespace {

[[nodiscard]] const char* Mode(const Config& cfg) {
    return cfg.strategy_mode.empty() ? "train" : cfg.strategy_mode.c_str();
}

std::unexpected<std::string> DumpError(std::string_view operation, const std::string& path,
                                       std::error_code error = {}) {
    if (!error) {
        error = std::make_error_code(std::errc::io_error);
    }
    return std::unexpected(std::string(operation) + " " + path + ": " + error.message());
}

// Signed cash flow from closing the entire holding against one visible side.
std::optional<double> CloseCashFlow(double position, const std::vector<Level>& side,
                                    double tick_size, double scale, double fee, bool option) {
    double remaining = std::abs(position);
    double value = 0;
    for (const auto& level : side) {
        const auto price = PriceToDouble(level.price, tick_size);
        if (!price || (option && *price < 0)) {
            return std::nullopt;
        }
        const double lots = std::min(remaining, static_cast<double>(level.qty));
        value += lots * *price;
        remaining -= lots;
        if (remaining == 0) {
            return (position > 0 ? value : -value) * scale - std::abs(position) * fee;
        }
    }
    return std::nullopt;
}

std::error_code FileError() {
    return {errno, std::generic_category()};
}

std::string PopulationDirectory(const Config& cfg) {
    return (cfg.dump_dir.empty() ? "dump" : cfg.dump_dir) + "/" + cfg.population_id;
}

std::expected<int, std::string> LockDirectory(const std::string& dir, int lock) {
    std::error_code error;
    std::filesystem::create_directories(dir, error);
    if (error) {
        return DumpError("create dump directory", dir, error);
    }
    const int fd = open(dir.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (fd < 0) {
        return DumpError("open dump directory", dir, FileError());
    }
    if (flock(fd, lock | LOCK_NB) < 0) {
        error = FileError();
        close(fd);
        return DumpError("lock dump directory", dir, error);
    }
    return fd;
}

// Readers (including listen restarting from config.toml) see a complete file at rename.
std::expected<void, std::string> ReplaceFile(const std::string& path, std::string_view contents) {
    std::string temporary = path + ".XXXXXX";
    const int fd = mkstemp(temporary.data());
    if (fd < 0) {
        return DumpError("create temporary dump file", path, FileError());
    }
    std::error_code error;
    while (!contents.empty()) {
        const auto count = write(fd, contents.data(), contents.size());
        if (count < 0 && errno == EINTR) continue;
        if (count <= 0) {
            error = count < 0 ? FileError() : std::make_error_code(std::errc::io_error);
            break;
        }
        contents.remove_prefix(static_cast<std::size_t>(count));
    }
    if (close(fd) < 0 && !error) error = FileError();
    if (!error && rename(temporary.c_str(), path.c_str()) < 0) error = FileError();
    if (error) {
        unlink(temporary.c_str());
        return DumpError("write dump file", path, error);
    }
    return {};
}

constexpr std::string_view kIndexHeader =
    "strategy\tvariant\tslot_id\tdump_path\tstatus\tfills\trealized_pnl\tpnl\t"
    "hypothetical_close_pnl\tpnl_currency\terror";

// A standalone replay can overwrite a slot that belongs to the last indexed run.
std::expected<bool, std::string> IndexContainsSlot(const std::string& path, std::uint32_t id) {
    std::ifstream input(path);
    if (!input) {
        if (errno == ENOENT) return false;
        return DumpError("read dump index", path, FileError());
    }
    std::string line;
    if (!std::getline(input, line) || line != kIndexHeader) {
        return DumpError("unrecognized dump index", path);
    }
    const auto slot_id = std::to_string(id);
    while (std::getline(input, line)) {
        std::istringstream row(line);
        std::string field;
        if (!std::getline(row, field, '\t') || !std::getline(row, field, '\t') || !std::getline(row, field, '\t'))
            return DumpError("malformed dump index", path);
        if (field == slot_id) return true;
    }
    if (!input.eof()) return DumpError("read dump index", path);
    return false;
}

void WriteAmount(std::ostream& out, std::optional<double> amount) {
    if (amount) out << *amount;
    else out << '-';
}

std::expected<void, std::string> CloseOutput(std::ofstream& out, const std::string& path) {
    if (out.is_open()) {
        out.close();
    }
    if (!out) {
        return DumpError("write dump file", path, FileError());
    }
    return {};
}

}  // namespace

PopulationDump::~PopulationDump() {
    if (directory_fd_ >= 0) close(directory_fd_);
}

std::expected<void, std::string> PopulationDump::Begin() {
    if (directory_fd_ >= 0) return {};
    if (cfg_.slots.empty()) return std::unexpected("cannot dump an empty population");
    const auto dir = PopulationDirectory(cfg_.slots.front());
    const auto config_path = dir + "/" + dump_files::config;
    std::ostringstream config;
    if (cfg_.multi) {
        try {
            WritePopulationConfig(config, cfg_);
        } catch (const std::exception& ex) {
            return std::unexpected("serialize " + config_path + ": " + ex.what());
        }
        if (!config) return DumpError("serialize population config", config_path);
    }
    auto fd = LockDirectory(dir, cfg_.multi ? LOCK_EX : LOCK_SH);
    if (!fd) return std::unexpected(fd.error());
    directory_fd_ = *fd;
    const auto path = dir + "/" + dump_files::index;
    // An old final index must not advertise success while new slot files are being written.
    std::expected<void, std::string> status;
    const auto invalidate = cfg_.multi ? std::expected<bool, std::string>(true)
                                       : IndexContainsSlot(path, cfg_.slots.front().slot_id);
    if (!invalidate) status = std::unexpected(invalidate.error());
    else if (*invalidate && unlink(path.c_str()) < 0 && errno != ENOENT)
        status = DumpError("remove old dump index", path, FileError());
    else if (cfg_.multi)
        status = ReplaceFile(config_path, config.view());
    if (!status) {
        close(directory_fd_);
        directory_fd_ = -1;
    }
    return status;
}

std::expected<void, std::string> PopulationDump::Finish(std::span<const SlotDumpResult> results) {
    if (directory_fd_ < 0) return std::unexpected("population dump has not begun");
    if (!cfg_.multi) return {};
    if (results.size() != cfg_.slots.size()) return std::unexpected("population dump result count mismatch");
    std::unordered_map<std::uint32_t, const SlotDumpResult*> by_id;
    for (const auto& row : results) by_id.emplace(row.slot_id, &row);
    std::ostringstream out;
    out << kIndexHeader << '\n';
    for (const auto& slot : cfg_.slots) {
        const auto it = by_id.find(slot.slot_id);
        if (it == by_id.end()) return std::unexpected("missing dump result for slot " + std::to_string(slot.slot_id));
        const auto& row = *it->second;
        const auto& m = row.metrics;
        out << slot.strategy_name << '\t' << slot.variant_name << '\t' << slot.slot_id << '\t'
            << slot.slot_id << "/\t" << row.status << '\t' << m.fills << '\t' << m.realized_pnl << '\t';
        WriteAmount(out, m.pnl);
        out << '\t';
        WriteAmount(out, m.hypothetical_close_pnl);
        // A path or an exception message can contain line breaks or tabs.
        auto error = row.error;
        std::ranges::replace_if(error, [](char c) { return c == '\r' || c == '\n' || c == '\t'; }, ' ');
        out << '\t' << slot.pnl_currency << '\t' << error << '\n';
    }
    const auto path = PopulationDirectory(cfg_.slots.front()) + "/" + dump_files::index;
    if (!out) return DumpError("serialize dump index", path);
    return ReplaceFile(path, out.view());
}

SessionDump::SessionDump(const Config& cfg, double tick_size) : cfg_(cfg), tick_size_(tick_size) {}

SessionDump::~SessionDump() {
    for (auto& [id, slot] : slots_) {
        if (slot.directory_fd >= 0) {
            // Keep the slot locked until its streams have closed, even on exceptions.
            for (const auto& log : kDiagnosticLogs) {
                auto& stream = slot.*log.stream;
                if (stream.is_open()) {
                    stream.close();
                }
            }
            close(slot.directory_fd);
        }
    }
}

std::string SessionDump::Dir(std::uint32_t slot_id) const {
    return PopulationDirectory(cfg_) + "/" + std::to_string(slot_id);
}

std::string SessionDump::LogPath(std::uint32_t slot_id, std::ofstream Slot::*stream) const {
    const auto log = std::ranges::find(kDiagnosticLogs, stream, &DiagnosticLog::stream);
    if (log == kDiagnosticLogs.end()) {
        throw std::logic_error("unregistered diagnostic log");
    }
    return Dir(slot_id) + "/" + log->name;
}

std::expected<void, std::string> SessionDump::BeginSlot(std::uint32_t slot_id, Slot& slot) {
    if (slot.directory_fd >= 0) {
        return {};
    }
    const std::string dir = Dir(slot_id);
    auto fd = LockDirectory(dir, LOCK_EX);
    if (!fd) return std::unexpected(fd.error());
    std::error_code error;
    // These files describe the current session. Some are only emitted in full mode,
    // or only when a particular strategy/approximation is active.
    const auto remove_old_file = [&](const char* name) -> std::expected<void, std::string> {
        const auto path = dir + "/" + name;
        const auto type = std::filesystem::symlink_status(path, error).type();
        if (type == std::filesystem::file_type::not_found) {
            error.clear();
            return {};
        }
        if (!error && type != std::filesystem::file_type::regular && type != std::filesystem::file_type::symlink) {
            error = std::make_error_code(std::errc::invalid_argument);
        }
        if (!error) {
            std::filesystem::remove(path, error);
        }
        if (error) {
            return DumpError("remove old dump file", path, error);
        }
        return {};
    };
    auto status = remove_old_file(dump_files::summary);
    if (status) status = remove_old_file(dump_files::model);
    for (const auto name : dump_files::diagnostics) {
        if (status) {
            status = remove_old_file(name);
        }
    }
    if (!status) {
        close(*fd);
        return status;
    }
    slot.directory_fd = *fd;
    return {};
}

std::expected<void, std::string> SessionDump::Begin(std::uint32_t slot_id) {
    return BeginSlot(slot_id, slots_[slot_id]);
}

SessionDump::Slot& SessionDump::SlotFor(std::uint32_t slot_id) {
    auto& slot = slots_[slot_id];
    if (auto status = BeginSlot(slot_id, slot); !status) {
        throw std::runtime_error(status.error());
    }
    return slot;
}

void SessionDump::NoteOptionSpreads(const SlotBooks& books, std::uint64_t now) {
    auto& slot = SlotFor(books.slot_id);
    auto& out = slot.spread_log;
    if (!out.is_open()) {
        out.open(LogPath(books.slot_id, &Slot::spread_log));
        if (!out) {
            throw std::runtime_error("cannot open option spread estimates");
        }
        out << std::setprecision(17)
            << "time_ns\tinstrument\tstatus\tbid\task\tmid\tqty\tmultiplier\tfx_to_pnl\tpnl_currency"
               "\tentry_spread_cost\texpected_exit_spread_cost\tentry_commission\texit_commission\toption_total_"
               "cost\n";
    }
    const auto qty = static_cast<std::uint64_t>(std::max(0, cfg_.qty));
    const auto record = [&](const std::string& id, const OptionSpreadQuote& q) {
        const double m = cfg_.OptionMultiplier(id);
        const double fx = cfg_.OptionFx(id);
        const auto c =
            EstimateOptionCost(q, qty, m * fx, cfg_.option_entry_commission, cfg_.OptionExitCommission(id));
        out << now << '\t' << id << '\t' << q.status << '\t' << q.bid.value_or(NAN) << '\t' << q.ask.value_or(NAN)
            << '\t' << q.mid.value_or(NAN) << '\t' << qty << '\t' << m << '\t' << fx << '\t' << cfg_.pnl_currency
            << '\t' << (c ? c->entry_spread : NAN) << '\t' << (c ? c->exit_spread : NAN) << '\t'
            << qty * cfg_.option_entry_commission << '\t' << qty * cfg_.OptionExitCommission(id) << '\t'
            << (c ? c->total : NAN) << '\n';
    };
    const auto visit = [&](const Book* book, double tick) {
        if (!book) {
            return;
        }
        auto q = OptionSpreadAt(*book, tick, now, cfg_.smile.svi_max_quote_age_ns);
        auto [it, inserted] = slot.last_spreads.try_emplace(book->component_id, Slot::LastSpread{q, now});
        auto& last = it->second;
        last.seen = now;
        if (inserted || last.quote != q) {
            record(book->component_id, q);
            last.quote = q;
        }
    };
    for (const auto& expiry : books.chain.expiries) {
        for (const auto& strike : expiry.strikes) {
            visit(strike.call, strike.call_tick);
            visit(strike.put, strike.put_tick);
        }
    }
    std::erase_if(slot.last_spreads, [&](const auto& item) {
        if (item.second.seen == now) {
            return false;
        }
        record(item.first, {{}, {}, {}, "removed"});
        return true;
    });
}

void SessionDump::NotePortfolioDecision(std::uint32_t slot_id, std::uint64_t now,
                                        const VolMisprice& strategy) {
    auto& out = SlotFor(slot_id).portfolio_log;
    if (!out.is_open()) {
        out.open(LogPath(slot_id, &Slot::portfolio_log));
        if (!out) throw std::runtime_error("cannot open portfolio decision diagnostics");
        out << std::setprecision(17)
            << "time_ns\tdeadline_ns\tbuy\tsell\tbuy_qty\tsell_qty\task\tbid\tholding_seconds"
               "\toption_pnl\texecution_cost\thedge_before\thedge_after\timprovement\tbuffer"
               "\tresult\treplacement_ns";
        if (cfg_.UsesAdaptiveEntryForecast()) out << "\tadaptive_entry_gain\tadaptive_entry_seconds";
        out << '\n';
    }
    const auto deadline = strategy.portfolio_deadline_ns.value_or(0);
    if (strategy.portfolio_decisions.empty() || strategy.portfolio_status == "replacement_no_buy") {
        out << now << '\t' << deadline << "\t-\t-\t0\t0\tnan\tnan\tnan\tnan\tnan\tnan\tnan\tnan\tnan\t"
            << strategy.portfolio_status << '\t' << strategy.portfolio_replacement_ns;
        if (cfg_.UsesAdaptiveEntryForecast()) out << "\tnan\tnan";
        out << '\n';
    }
    for (const auto& row : strategy.portfolio_decisions) {
        out << now << '\t' << deadline << '\t' << (row.buy ? row.buy->component_id : "-") << '\t'
            << (row.sell ? row.sell->component_id : "-") << '\t' << row.buy_qty << '\t' << row.sell_qty << '\t'
            << row.ask << '\t' << row.bid << '\t' << row.holding_seconds << '\t' << row.option_pnl << '\t'
            << row.execution_cost << '\t' << row.hedge_before << '\t' << row.hedge_after << '\t'
            << row.improvement << '\t' << row.buffer << '\t' << row.result << '\t' << row.replacement_ns;
        if (cfg_.UsesAdaptiveEntryForecast()) out << '\t' << row.adaptive_entry_gain << '\t' << row.adaptive_entry_seconds;
        out << '\n';
    }
}

std::ofstream& SessionDump::PortfolioOrders(std::uint32_t slot_id) {
    auto& out = SlotFor(slot_id).portfolio_order_log;
    if (!out.is_open()) {
        out.open(LogPath(slot_id, &Slot::portfolio_order_log));
        if (!out) throw std::runtime_error("cannot open portfolio order journal");
        out << std::setprecision(17)
            << "time_ns\torder_id\tevent\tcomponent_id\tside\tqty\tprice\tdecision_mid\treason"
               "\treplacement_ns\n";
    }
    return out;
}

void SessionDump::NotePortfolioOrder(std::uint64_t now, std::uint64_t id, const TouchOrder& order) {
    PortfolioOrders(order.slot_id) << now << '\t' << id << "\tsend\t" << order.component_id << '\t'
        << (order.side == transport::BusSide::Buy ? "buy" : "sell") << '\t' << order.qty << '\t'
        << PriceToDouble(order.price, tick_size_).value_or(NAN) << '\t' << order.decision_mid << '\t'
        << (order.option ? order.reason : "hedge") << '\t' << order.replacement_ns << '\n';
}

void SessionDump::NotePortfolioCancel(std::uint32_t slot_id, std::uint64_t now, std::uint64_t id,
                                      const LiveOrder& order) {
    PortfolioOrders(slot_id) << now << '\t' << id << "\tcancel\t" << order.component_id << '\t'
        << (order.sign > 0 ? "buy" : "sell") << "\t0\tnan\t" << order.decision_mid << '\t'
        << (order.option ? order.reason : "hedge") << '\t' << order.replacement_ns << '\n';
}

void SessionDump::NoteExit(const SlotBooks& books, const Market& market, const Position& seen,
                           const VolMisprice& strategy) {
    if (!strategy.exit_decision) {
        return;
    }
    const auto& d = *strategy.exit_decision;
    auto& slot = SlotFor(books.slot_id);
    auto& out = slot.exit_log;
    if (!out.is_open()) {
        out.open(LogPath(books.slot_id, &Slot::exit_log));
        if (!out) {
            throw std::runtime_error("cannot open gamma exit decisions");
        }
        out << std::setprecision(17)
            << "time_ns\tinstrument\texpiry\tstrike\tright\tfilled_option\tseen_option\tfilled_future\tseen_future"
               "\tfirst_fill_ns\tdeadline_ns\tremaining_seconds\tforecast_rv\tpnl_currency\texit_pnl_buffer\treason"
               "\tgamma_pnl\ttheta_cost\toption_exit_now\tfutures_unwind_now\thedge_adjustment\thedge_rebalance"
               "\toption_exit_at_end\tfutures_unwind_at_end\tclose_now\thold\thold_advantage"
               "\tforecast_error_cost\tmin_hold_gain\tconservative_hold_gain\tliquidation_pnl"
               "\tforecast_iv_pnl\tpost_hedge_delta\tdelta_risk_cost\n";
    }
    out << market.time_ns << '\t' << d.instrument << '\t' << strategy.expiry_date << '\t' << strategy.strike
        << '\t' << (strategy.right == OptionRight::Call ? 'C' : 'P')
        << '\t' << market.filled.option << '\t' << seen.option << '\t' << market.filled.future << '\t' << seen.future
        << '\t';
    if (market.filled.first_long_fill_ns) {
        out << *market.filled.first_long_fill_ns;
    }
    out << '\t';
    if (d.deadline_ns) {
        out << *d.deadline_ns;
    }
    out << '\t' << d.remaining_seconds << '\t' << d.forecast_rv.value_or(strategy.fair_vol) << '\t' << cfg_.pnl_currency
        << '\t' << cfg_.exit_pnl_buffer << '\t' << d.reason;
    if (d.pnl) {
        const auto& p = *d.pnl;
        out << '\t' << p.gamma_pnl << '\t' << p.theta_cost << '\t' << p.option_exit_now
            << '\t' << p.futures_unwind_now << '\t' << p.hedge_adjustment << '\t' << p.hedge_rebalance
            << '\t' << p.option_exit_at_end << '\t' << p.futures_unwind_at_end
            << '\t' << p.close_now() << '\t' << p.hold() << '\t' << p.advantage();
    } else {
        out << "\tnan\tnan\tnan\tnan\tnan\tnan\tnan\tnan\tnan\tnan\tnan";
    }
    double liquidation_pnl = NAN;
    if (strategy.entry.portfolio_adaptive_exit && d.pnl) {
        liquidation_pnl = slot.cash;
        for (const auto& id : slot.first_fill_order) {
            const auto& holding = slot.positions.at(id);
            if (holding.qty == 0) continue;
            const Book* book = books.Find(id);
            if (!book || !book->fresh(market.time_ns, strategy.svi_max_quote_age_ns)) {
                liquidation_pnl = NAN;
                break;
            }
            const auto flow = CloseHolding(id, holding, book->bids, book->asks);
            if (!flow) {
                liquidation_pnl = NAN;
                break;
            }
            liquidation_pnl += *flow;
        }
    }
    const auto minimum = strategy.entry.adaptive_exit_min_gain;
    const double conservative_gain = d.forecast_error_cost ? d.ConservativeGain() : NAN;
    out << '\t' << d.forecast_error_cost.value_or(NAN) << '\t' << minimum.value_or(NAN)
        << '\t' << conservative_gain << '\t' << liquidation_pnl << '\t' << (d.pnl ? d.pnl->iv_pnl : NAN)
        << '\t' << d.post_hedge_delta << '\t' << (d.pnl ? d.delta_risk_cost : NAN) << '\n';
}

void SessionDump::NoteGamma(std::uint32_t slot_id, std::uint64_t now, std::span<const GammaQuote> rows,
                            const VolMisprice& strategy) {
    auto& out = SlotFor(slot_id).gamma_log;
    if (!out.is_open()) {
        out.open(LogPath(slot_id, &Slot::gamma_log));
        if (!out) {
            throw std::runtime_error("cannot open gamma_scores.tsv");
        }
        out << std::setprecision(17)
            << "time_ns\tinstrument\texpiry\tstrike\tright\tforward\task\tmultiplier\trequested\tactual\tfallback"
               "\tiv\tgamma\ttheta_annual\tgamma_effective\tgamma_exposure\tgamma_efficiency\tgamma_theta_"
               "ratio\tbase_break_even_rv\tforecast_rv\tholding_seconds\tentry_qty\tgamma_pnl\ttheta_cost"
               "\toption_cost\texpected_pnl\tbreak_even_rv\tentry_result"
               "\thedge_cost_method\texpected_hedge_count\texpected_hedge_volume\tinitial_hedge_cost"
               "\texpected_rebalance_cost\texpected_closing_hedge_cost\texpected_hedge_cost"
               "\texpected_pnl_before_hedge\thedge_cost_stddev\thedge_cost_p50\thedge_cost_p90"
               "\thedge_cost_p95\thedge_cost_us\tfew_expected_rebalances\thedge_cost_per_contract\tholding_ns\n";
    }
    for (const auto& q : rows) {
        const auto& id = q.book->component_id;
        const double multiplier = cfg_.OptionMultiplier(id);
        const auto& g = q.greeks.value;
        StrikeAnalytics row;
        row.gamma = g ? g->gamma : NAN;
        const double theta = g ? g->theta : NAN;
        FillLongGammaMetrics(row, q.forward, theta, q.ask, multiplier);
        out << now << '\t' << id << '\t' << q.expiry << '\t' << q.strike << '\t'
            << (q.right == OptionRight::Call ? 'C' : 'P') << '\t' << q.forward << '\t' << q.ask << '\t'
            << multiplier << '\t' << cfg_.smile.greeks_mode << '\t' << q.greeks.mode << '\t' << q.greeks.fallback
            << '\t' << q.iv << '\t' << row.gamma << '\t' << theta << '\t'
            << (g && q.greeks.mode == "effective" ? g->gamma_effective : NAN) << '\t'
            << row.gamma_exposure.value_or(NAN) << '\t' << row.gamma_efficiency.value_or(NAN) << '\t'
            << row.gamma_score.value_or(NAN) << '\t' << row.break_even_rv.value_or(NAN);
        const auto decision = strategy.entry_decisions.find(q.book);
        const auto* d = decision == strategy.entry_decisions.end() ? nullptr : &decision->second;
        const auto* h = d && d->hedge ? &*d->hedge : nullptr;
        out << '\t' << strategy.fair_vol << '\t' << (d && std::isfinite(d->holding_seconds) ? d->holding_seconds : strategy.entry.holding_seconds)
            << '\t' << strategy.EntryQuantity()
            << '\t' << (d ? d->pnl.gamma_pnl : NAN) << '\t' << (d ? -d->pnl.theta_pnl : NAN)
            << '\t' << (d ? d->pnl.round_trip_cost : NAN) << '\t' << (d ? d->expected_net_pnl : NAN)
            << '\t' << (d ? d->break_even_rv : NAN) << '\t' << (d ? d->result : "not_evaluated")
            << '\t' << (!cfg_.hedge_cost.enabled ? "disabled" : HedgeCostMethodName(cfg_.hedge_cost.method))
            << '\t' << (h ? h->count : NAN) << '\t' << (h ? h->volume : NAN)
            << '\t' << (h ? h->initial : NAN) << '\t' << (h ? h->rebalance : NAN) << '\t' << (h ? h->closing : NAN)
            << '\t' << (h ? h->total() : NAN) << '\t' << (d ? d->pnl.net() : NAN)
            << '\t' << (h ? h->stddev : NAN) << '\t' << (h ? h->p50 : NAN)
            << '\t' << (h ? h->p90 : NAN) << '\t' << (h ? h->p95 : NAN) << '\t' << (h ? h->elapsed_us : NAN)
            << '\t' << (h && h->few_expected_rebalances) << '\t' << (d ? d->hedge_cost_per_contract : NAN)
            << '\t';
        if (d) {
            out << d->horizon.holding_ns;
        }
        out << '\n';
    }
}
void SessionDump::NoteSvi(std::uint32_t slot_id, std::uint64_t now, const VolMisprice& strategy) {
    auto& out = SlotFor(slot_id).svi_log;
    if (!out.is_open()) {
        const auto dir = Dir(slot_id);
        out.open(LogPath(slot_id, &Slot::svi_log));
        if (!out) {
            throw std::runtime_error("cannot open SVI diagnostics in " + dir);
        }
        out << std::setprecision(17)
            << "time_ns\texpiry\tstatus\toptimizer\twarm_start\titerations\tobservations\tfit_us"
               "\ta\tb\trho\tm\ts\trmse_iv\trmse_w\tmax_iv_error\tmax_w_error"
               "\tmin_g\tmin_k\tg_violations\tcall_violations\tnode_violations\talpha\tbeta\tse_alpha\tse_"
               "beta\tobservations_rls\ttrained\tscored\trmse_prediction\trmse_sticky_strike\trmse_sticky_"
               "moneyness\tskipped\tupdate_status\tupdate_us\n";
    }
    for (const auto& [date, slice] : strategy.svi_expiries) {
        const auto& d = slice.smile.diagnostics;
        out << now << '\t' << date << '\t' << d.reason << '\t' << d.optimizer << '\t' << d.warm_start << '\t'
            << d.iterations << '\t' << d.observations << '\t' << d.fit_us;
        if (d.candidate) {
            const auto& p = *d.candidate;
            out << '\t' << p.a << '\t' << p.b << '\t' << p.rho << '\t' << p.m << '\t' << p.s;
        } else {
            out << "\tnan\tnan\tnan\tnan\tnan";
        }
        out << '\t' << d.rmse_iv << '\t' << d.rmse_w << '\t' << d.max_iv_error << '\t' << d.max_w_error << '\t'
            << d.density.min_g << '\t' << d.density.min_k << '\t' << d.density.violations << '\t'
            << d.prices.bounds.count + d.prices.vertical.count + d.prices.butterfly.count + d.prices.invalid
            << '\t' << d.node_violations;
        const auto& slices = strategy.dynamics.slices();
        if (auto it = slices.find(date); it != slices.end()) {
            const auto& s = it->second.state;
            const auto& l = it->second.last;
            out << '\t' << s.coefficients[0] << '\t' << s.coefficients[1] << '\t' << std::sqrt(s.covariance(0, 0))
                << '\t' << std::sqrt(s.covariance(1, 1)) << '\t' << s.observations << '\t' << s.trained << '\t'
                << l.scored << '\t' << l.prediction_rmse << '\t' << l.strike_rmse << '\t' << l.moneyness_rmse
                << '\t' << l.skipped << '\t' << l.status << '\t' << l.elapsed_us << '\n';
        } else {
            out << "\tnan\tnan\tnan\tnan\t0\t0\t0\tnan\tnan\tnan\t0\tdisabled\t0\n";
        }
    }
}

void SessionDump::NoteFill(std::uint32_t slot_id, std::uint64_t time_ns, std::uint64_t order_id,
                           std::string instrument, std::uint64_t qty, transport::BusPrice price,
                           const LiveOrder& order) {
    const std::optional<double> px = PriceToDouble(price, tick_size_);
    Fill fill;
    fill.time_ns = time_ns;
    fill.order_id = order_id;
    fill.instrument = std::move(instrument);
    if (const std::optional<LegDesc> leg = DescribeEncoded(fill.instrument, tick_size_)) {
        fill.expiry = leg->expiry;
        if (leg->kind == LegKind::Call || leg->kind == LegKind::Put) {
            fill.right = leg->kind == LegKind::Call ? 'C' : 'P';
            fill.has_strike = true;
            fill.strike = leg->strike;
        }
    }
    fill.sign = order.sign;
    fill.qty = qty;
    if (!px || !std::isfinite(*px) || (order.option && *px < 0)) {
        throw std::runtime_error("invalid venue fill price");
    }
    fill.price = *px;
    fill.scale = order.option ? cfg_.OptionPointValue(fill.instrument) : cfg_.FuturePointValue();
    fill.decision_mid = order.decision_mid;
    fill.decision_time_ns = order.decision_time_ns;
    Slot& slot = SlotFor(slot_id);
    const double signed_qty = fill.sign * static_cast<double>(qty);
    auto [it, first_instrument_fill] = slot.positions.try_emplace(fill.instrument);
    auto& holding = it->second;
    if (first_instrument_fill) {
        slot.first_fill_order.push_back(fill.instrument);
        holding.option = order.option;
    }
    holding.scale = fill.scale;
    slot.unit_scale &= fill.scale == 1;
    const double gross = signed_qty * fill.price * fill.scale;
    slot.cash -= gross;
    holding.cash -= gross;
    if (order.option) {
        fill.option_cost =
            MeasureOptionFill(holding.qty, order.sign, qty, fill.price, order.decision_mid, fill.scale,
                              cfg_.option_entry_commission, cfg_.OptionExitCommission(fill.instrument));
        const auto& cost = *fill.option_cost;
        slot.cash -= cost.commission;
        holding.cash -= cost.commission;
        holding.realized -= cost.commission;
        slot.option_commission += cost.commission;
        slot.option_spread += cost.spread.value_or(0);
        slot.option_fills_without_mid += !cost.spread;

        const double closed_long = std::min(std::max(holding.qty, 0.0), std::max(-signed_qty, 0.0));
        const double opened_long = std::max(signed_qty + std::min(holding.qty, 0.0), 0.0);
        const double premium_change = opened_long * fill.price - closed_long * holding.avg;
        slot.long_premium += premium_change;
        slot.peak_long_premium = std::max(slot.peak_long_premium, slot.long_premium);
        slot.long_premium_pnl += premium_change * fill.scale;
        slot.peak_premium_pnl = std::max(slot.peak_premium_pnl, slot.long_premium_pnl);
        slot.short_option_opened |= holding.qty + signed_qty < 0;
    } else {
        const double fee = qty * cfg_.futures_fee_per_contract;
        slot.cash -= fee;
        holding.cash -= fee;
        holding.realized -= fee;
        ++slot.hedge_fills;
        slot.hedge_volume += qty;
        slot.hedge_cost += signed_qty * (fill.price - order.decision_mid) * fill.scale + fee;
    }
    ApplyInventory(holding.qty, holding.avg, holding.realized, signed_qty, fill.price, fill.scale);
    if (slot.fill_count++ == 0) {
        slot.first_fill_time = time_ns;
    }
    slot.last_fill_time = time_ns;
    slot.pending_fills.push_back(std::move(fill));
    const int batch = cfg_.dump_batch_trades > 0 ? cfg_.dump_batch_trades : 20;
    if (slot.pending_fills.size() >= static_cast<std::size_t>(batch)) {
        if (auto status = WriteTrades(slot_id, slot, false); !status) {
            LOG_ERROR("{}", status.error());
        }
    }
}

void SessionDump::NoteBooks(const SlotBooks& books) {
    const auto slot = slots_.find(books.slot_id);
    if (slot == slots_.end()) {
        return;
    }
    // Even while flat, refresh the mark for a later fill on a one-sided book.
    for (auto& [instrument, holding] : slot->second.positions) {
        const Book* book = books.Find(instrument);
        if (!book) {
            continue;
        }
        if (!book->bids.empty() && !book->asks.empty()) {
            const auto bid = PriceToDouble(book->bids.front().price, tick_size_);
            const auto ask = PriceToDouble(book->asks.front().price, tick_size_);
            if (!bid || !ask || *ask < *bid) {
                continue;
            }
            holding.mark = 0.5 * (*bid + *ask);
        }
        if (!book->bids.empty()) {
            holding.last_bids = book->bids;
        }
        if (!book->asks.empty()) {
            holding.last_asks = book->asks;
        }
    }
}

void SessionDump::NoteRisk(const SlotBooks& books, std::uint64_t now, const VolMisprice& strategy,
                           const Position& filled, const ChainQuote& quote) {
    auto& slot = SlotFor(books.slot_id);
    NoteBooks(books);
    const bool active = filled.option != 0 || filled.future != 0;
    auto& risk = slot.risk;
    if (!cfg_.full_diagnostics && !active && !std::isfinite(risk.residual)) {
        return;
    }
    double forward = NAN;
    const std::string_view future = quote.future ? quote.future->component_id : std::string_view{};
    if (quote.future && !quote.future->asks.empty() && !quote.future->bids.empty() &&
        quote.future->fresh(now, strategy.svi_max_quote_age_ns)) {
        const auto bid = PriceToDouble(quote.future->bids.front().price, quote.future_tick);
        const auto ask = PriceToDouble(quote.future->asks.front().price, quote.future_tick);
        if (bid && ask && *bid <= *ask) {
            forward = (*bid + *ask) / 2;
        }
    }
    const double residual = strategy.hedge_residual;
    const auto limit = strategy.ResidualLimit(residual - filled.future);
    double delta_pnl = NAN;
    if (active && std::isfinite(residual)) {
        risk.maximum = std::max(risk.maximum, std::abs(residual));
    }
    if (std::isfinite(risk.residual) && std::isfinite(residual) && now > risk.time_ns &&
        now - risk.time_ns <= strategy.svi_max_quote_age_ns && future == risk.future) {
        const double elapsed = static_cast<double>(now - risk.time_ns) / kNanosecondsPerSecond;
        risk.seconds += elapsed;
        risk.absolute += std::abs(risk.residual) * elapsed;
        risk.squared += risk.residual * risk.residual * elapsed;
        if (risk.above_limit) {
            risk.above_seconds += elapsed;
        }
        if (Finite(forward, risk.forward)) {
            delta_pnl = risk.residual * (forward - risk.forward) * cfg_.FuturePointValue();
            risk.delta_pnl += delta_pnl;
            const double error = delta_pnl - risk.increment_mean;
            risk.increment_mean += error / ++risk.increments;
            risk.increment_m2 += error * (delta_pnl - risk.increment_mean);
        }
    }
    risk.time_ns = now;
    if (risk.future != future) {
        risk.future = future;
    }
    risk.residual = active ? residual : NAN;
    risk.forward = forward;
    risk.above_limit = limit && std::abs(residual) > *limit;
    if (!cfg_.full_diagnostics) {
        return;
    }
    auto& out = slot.risk_log;
    if (!out.is_open()) {
        out.open(LogPath(books.slot_id, &Slot::risk_log));
        if (!out) {
            throw std::runtime_error("cannot open hedge risk diagnostics");
        }
        out << std::setprecision(17)
            << "time_ns\trequested\tactual\tfallback\tgreeks_us\toption_qty\tfuture_qty\tresidual_"
               "delta\tequity\thedge_cost\thedge_fills\thedge_"
               "volume\tforward\tstrike\tright\texpiry\ttenor\tmarket_iv\tquote_ns\tresidual_delta_limit\tdelta_pnl_increment";
        if (cfg_.entry_allocation == EntryAllocation::Portfolio) out << "\toption_legs";
        out << '\n';
    }
    double equity = slot.cash;
    for (const auto& [id, pos] : slot.positions) {
        if (pos.qty == 0) {
            continue;
        }
        if (!pos.mark) {
            equity = NAN;
            break;
        }
        equity += pos.qty * *pos.mark * pos.scale;
    }
    const auto& g = strategy.hedge_greeks;
    const auto quote_ns = strategy.quoted() && quote.option && quote.option->fresh(now, strategy.svi_max_quote_age_ns)
        ? std::max(*quote.option->bid_time_ns, *quote.option->ask_time_ns) : 0;
    out << now << '\t' << strategy.dynamics.settings().greeks_mode << '\t' << g.mode << '\t' << g.fallback << '\t'
        << g.elapsed_us << '\t' << filled.option << '\t' << filled.future << '\t' << residual << '\t' << equity
        << '\t' << slot.hedge_cost << '\t' << slot.hedge_fills << '\t' << slot.hedge_volume << '\t' << forward
        << '\t' << strategy.strike << '\t' << static_cast<int>(strategy.right) << '\t' << quote.option_expiry
        << '\t' << (quote.option_expiry ? strategy.clock.Tenor(quote.option_expiry, now) : strategy.expiry)
        << '\t' << strategy.filter.level << '\t' << quote_ns << '\t' << limit.value_or(NAN) << '\t' << delta_pnl;
    if (cfg_.entry_allocation == EntryAllocation::Portfolio) {
        out << '\t';
        for (const auto& [id, qty] : filled.option_legs) out << id << '=' << qty << ' ';
    }
    out << '\n';
}

std::expected<void, std::string> SessionDump::WriteTrades(std::uint32_t slot_id, Slot& slot, bool final_pass) {
    if (slot.pending_fills.empty() && (!final_pass || slot.trade_bytes != 0)) {
        return {};
    }
    const std::string path = Dir(slot_id) + "/" + dump_files::Trades(cfg_.strategy_mode);
    const bool append = slot.trade_bytes != 0;
    if (append && slot.retry_trades) {
        // A failed write may have left a partial batch on disk.
        std::error_code error;
        std::filesystem::resize_file(path, slot.trade_bytes, error);
        if (error) {
            return DumpError("restore dump trades", path, error);
        }
    }
    errno = 0;
    std::ofstream out(path, append ? std::ios::app | std::ios::ate : std::ios::trunc);
    if (!out) {
        return DumpError("open dump trades", path, FileError());
    }
    errno = 0;
    out.precision(17);
    if (!append) {
        out << "mode\t" << Mode(cfg_) << "\n";
        out << "population\t" << cfg_.population_id << "\n";
        out << "slot\t" << slot_id << "\n";
        out << "kind\ttime_ns\tid\tinstrument\tright\tstrike\texpiry\tsign\tqty\tprice\tdecision_time_"
               "ns\tdecision_mid\topening_"
               "qty\tclosing_qty\tactual_option_spread_cost\tactual_option_commission\tactual_option_total_"
               "cost\tpnl_currency\n";
    }
    for (const Fill& fill : slot.pending_fills) {
        out << "fill\t" << fill.time_ns << "\t" << fill.order_id << "\t" << fill.instrument << "\t";
        if (fill.right == 'C' || fill.right == 'P') {
            out << fill.right;
        } else {
            out << '-';
        }
        out << '\t';
        if (fill.has_strike) {
            const auto flags = out.flags();
            const auto precision = out.precision();
            out << std::defaultfloat << std::setprecision(8) << fill.strike;
            out.flags(flags);
            out.precision(precision);
        } else {
            out << '-';
        }
        out << '\t';
        if (fill.expiry > 0) {
            out << fill.expiry;
        } else {
            out << '-';
        }
        out << "\t" << fill.sign << "\t" << fill.qty << "\t" << fill.price << '\t' << fill.decision_time_ns << '\t'
            << fill.decision_mid;
        if (const auto& c = fill.option_cost) {
            out << '\t' << c->opening_qty << '\t' << c->closing_qty << '\t' << c->spread.value_or(NAN) << '\t'
                << c->commission << '\t' << (c->spread.value_or(NAN) + c->commission);
        } else {
            out << "\t-\t-\t-\t-\t-";
        }
        out << '\t' << cfg_.pnl_currency << '\n';
    }
    out.flush();
    const auto end = out.tellp();
    out.close();
    if (!out || end < 0) {
        slot.retry_trades = true;
        return DumpError("write dump trades", path, FileError());
    }
    slot.trade_bytes = static_cast<std::uintmax_t>(end);
    slot.retry_trades = false;
    slot.pending_fills.clear();
    return {};
}

std::optional<double> SessionDump::CloseHolding(const std::string& id, const Slot::Holding& holding,
                                                const std::vector<Level>& bids, const std::vector<Level>& asks) const {
    const auto& side = holding.qty > 0 ? bids : asks;
    const double fee = holding.option ? cfg_.OptionExitCommission(id) : cfg_.futures_fee_per_contract;
    return CloseCashFlow(holding.qty, side, tick_size_, holding.scale, fee, holding.option);
}

SlotDumpMetrics SessionDump::Metrics(std::uint32_t slot_id) const {
    SlotDumpMetrics metrics;
    const auto it = slots_.find(slot_id);
    if (it == slots_.end()) return metrics;
    const auto& slot = it->second;
    metrics.fills = slot.fill_count;
    for (const auto& id : slot.first_fill_order) {
        const auto& holding = slot.positions.at(id);
        metrics.cash += holding.cash;
        metrics.realized_pnl += holding.realized;
        if (holding.qty == 0) {
            continue;
        }
        ++metrics.open_positions;
        if (metrics.hypothetical_close_pnl) {
            const auto flow = CloseHolding(id, holding, holding.last_bids, holding.last_asks);
            if (flow) {
                *metrics.hypothetical_close_pnl += *flow;
            } else {
                metrics.hypothetical_close_pnl.reset();
            }
        }
        if (!holding.mark) {
            metrics.pnl.reset();
        } else if (metrics.pnl) {
            *metrics.pnl += holding.qty * *holding.mark * holding.scale;
        }
    }
    if (metrics.pnl) *metrics.pnl += metrics.cash;
    if (metrics.hypothetical_close_pnl) *metrics.hypothetical_close_pnl += metrics.cash;
    return metrics;
}

std::expected<void, std::string> SessionDump::WriteSummary(std::uint32_t slot_id, const Slot& slot,
                                                           const VolMisprice* strategy) const {
    const std::string path = Dir(slot_id) + "/" + dump_files::summary;
    errno = 0;
    std::ofstream out(path, std::ios::trunc);
    if (!out) {
        return DumpError("open dump file", path, FileError());
    }
    const auto metrics = Metrics(slot_id);
    const double span_s = (static_cast<double>(slot.last_fill_time) -
                           static_cast<double>(slot.first_fill_time)) / 1e9;
    out << "mode " << Mode(cfg_) << "\n";
    out << "population " << cfg_.population_id << "\n";
    out << "slot " << slot_id << "\n";
    out << "fills " << slot.fill_count << "\n";
    if (cfg_.entry_allocation == EntryAllocation::Portfolio) {
        out << "portfolio_management " << PortfolioManagementName(cfg_.portfolio_management) << "\n";
        out << "portfolio_status " << (strategy ? strategy->portfolio_status : "uninitialized") << "\n";
        if (strategy && cfg_.UsesAdaptiveEntryForecast()) {
            const auto& stats = strategy->adaptive_entry_stats;
            out << "adaptive_entry_checked " << stats.checked << "\n"
                << "adaptive_entry_rejected " << stats.rejected << "\n"
                << "adaptive_entry_best_gain_before_futures " << stats.best_gain_before_futures.value_or(NAN) << "\n";
        }
    }
    out << "pnl_currency " << cfg_.pnl_currency << "\n"
        << "option_commission " << slot.option_commission << "\n"
        << "option_fills_without_mid " << slot.option_fills_without_mid << "\n"
        << "actual_option_spread_cost " << (slot.option_fills_without_mid ? NAN : slot.option_spread) << "\n"
        << "actual_option_total_cost " << (slot.option_fills_without_mid ? NAN : slot.option_spread + slot.option_commission)
        << "\n";
    out << "cash " << metrics.cash << "\n";
    out << "realized_pnl " << metrics.realized_pnl << "\n";
    out << "pnl ";
    WriteAmount(out, metrics.pnl);
    out << '\n';
    if (!metrics.pnl) out << "note open_unmarked\n";
    out << "hypothetical_close_pnl ";
    WriteAmount(out, metrics.hypothetical_close_pnl);
    out << '\n';
    out << "peak_long_option_premium_quote " << slot.peak_long_premium << "\n";
    out << "peak_long_option_premium " << slot.peak_premium_pnl << "\n";
    if (metrics.pnl && slot.peak_premium_pnl > 0 && !slot.short_option_opened) {
        out << "pnl_pct_on_peak_long_option_premium " << 100 * *metrics.pnl / slot.peak_premium_pnl << "\n";
    } else {
        out << "pnl_pct_on_peak_long_option_premium -\n";
    }
    if (slot.unit_scale && metrics.pnl && slot.peak_long_premium > 0.0 && !slot.short_option_opened) {
        out << "pnl_pct_on_peak_long_option_premium_quote " << 100.0 * *metrics.pnl / slot.peak_long_premium << "\n";
    } else {
        out << "pnl_pct_on_peak_long_option_premium_quote -\n";
    }
    out << "open_positions " << metrics.open_positions << "\n";
    if (metrics.open_positions > 0) {
        out << "note negative_pnl_only_after_sale\n";
    }
    for (const auto& id : slot.first_fill_order) {
        const auto& holding = slot.positions.at(id);
        if (holding.qty == 0) {
            continue;
        }
        out << "open " << id << " " << holding.qty << " " << holding.avg << " ";
        if (holding.mark) {
            out << *holding.mark << "\n";
        } else {
            out << "-\n";
        }
    }
    const auto& risk = slot.risk;
    out << "residual_delta_seconds " << risk.seconds << "\n"
        << "residual_delta_mean_abs " << (risk.seconds > 0 ? risk.absolute / risk.seconds : NAN) << "\n"
        << "residual_delta_rms " << (risk.seconds > 0 ? std::sqrt(risk.squared / risk.seconds) : NAN) << "\n"
        << "residual_delta_max_abs " << risk.maximum << "\n"
        << "residual_delta_seconds_above_limit " << risk.above_seconds << "\n"
        << "residual_delta_pnl " << risk.delta_pnl << "\n"
        << "residual_delta_pnl_increments " << risk.increments << "\n"
        << "residual_delta_pnl_increment_variance "
        << (risk.increments > 1 ? risk.increment_m2 / (risk.increments - 1) : NAN) << "\n";
    if (strategy) {
        out << "fair_vol " << strategy->fair_vol << "\n";
        out << "kalman_level " << strategy->filter.level << "\n";
        out << "smile_restricted_ticks " << strategy->restricted_ticks << "\n";
        out << "smile_blocked_option_targets " << strategy->blocked_option_targets << "\n";
        const auto write_grid = [&](const char* grid, const SmileGridReport& report) {
            const auto write_rule = [&](const char* rule, const PriceViolations& violations) {
                out << "smile_" << grid << "_" << rule << "_count " << violations.count << "\n";
                out << "smile_" << grid << "_" << rule << "_max_error " << violations.max_error << "\n";
            };
            out << "smile_" << grid << "_invalid " << report.invalid << "\n";
            write_rule("bounds", report.bounds);
            write_rule("vertical", report.vertical);
            write_rule("butterfly", report.butterfly);
        };
        write_grid("nodes", strategy->validation_totals.nodes);
        write_grid(strategy->use_svi ? "svi" : "spline", strategy->validation_totals.spline);
    }
    if (slot.fill_count >= 2 && span_s > 0.0) {
        out << "mean_gap_s " << span_s / static_cast<double>(slot.fill_count - 1) << "\n";
        out << "fills_per_s " << static_cast<double>(slot.fill_count) / span_s << "\n";
    } else {
        out << "mean_gap_s -\nfills_per_s -\n";
    }
    if (slot.fill_count == 0) {
        out << "note no_fills\n";
    }
    return CloseOutput(out, path);
}

std::expected<void, std::string> SessionDump::WriteConfig(std::uint32_t slot_id) const {
    const std::string path = Dir(slot_id) + "/" + dump_files::config;
    errno = 0;
    std::ofstream out(path, std::ios::trunc);
    if (!out) {
        return DumpError("open dump file", path, FileError());
    }
    te::WriteConfig(out, cfg_);
    return CloseOutput(out, path);
}

std::expected<void, std::string> SessionDump::WriteModel(std::uint32_t slot_id,
                                                         const VolMisprice& strategy) const {
    const std::string path = Dir(slot_id) + "/" + dump_files::model;
    errno = 0;
    std::ofstream out(path, std::ios::trunc);
    if (!out) {
        return DumpError("open dump file", path, FileError());
    }
    out << "mode = \"" << Mode(cfg_) << "\"\n";
    out << "fair_vol = " << strategy.fair_vol << "\n";
    out << "kalman_level = " << strategy.filter.level << "\n";
    out << "kalman_variance = " << strategy.filter.variance << "\n";
    out << "q = " << strategy.q << "\n";
    out << "entry_mode = " << (cfg_.entry_mode == EntryMode::ExpectedPnl ? "\"expected_pnl\"" : "\"iv_gap\"") << "\n";
    out << "entry_allocation = \"" << EntryAllocationName(cfg_.entry_allocation) << "\"\n";
    if (cfg_.entry_allocation == EntryAllocation::Portfolio) {
        out << "portfolio_management = \"" << PortfolioManagementName(cfg_.portfolio_management) << "\"\n";
    }
    out << "exit_mode = " << (cfg_.exit_mode == ExitMode::HoldVsClose ? "\"hold_vs_close\"" : "\"iv_gap\"") << "\n";
    out << std::setprecision(17) << "exit_pnl_buffer = " << cfg_.exit_pnl_buffer << "\n";
    if (cfg_.holding_seconds > 0) {
        out << std::setprecision(17) << "holding_seconds = " << cfg_.holding_seconds << "\n";
    }
    out << "edge_in = " << strategy.edge_in << "\n";
    out << "edge_out = " << strategy.edge_out << "\n";
    out << "hedge_band = " << strategy.live_hedge_band << "\n";
    return CloseOutput(out, path);
}

std::expected<void, std::string> SessionDump::Finish(const VolMisprice& strategy) {
    return Finish(&strategy);
}

std::expected<void, std::string> SessionDump::Finish(const VolMisprice* strategy) {
    if (slots_.empty()) {
        slots_.try_emplace(cfg_.slot_id);
    }
    std::expected<void, std::string> result;
    for (auto& [slot_id, slot] : slots_) {
        const std::string dir = Dir(slot_id);
        auto status = BeginSlot(slot_id, slot);
        if (status) {
            status = WriteTrades(slot_id, slot, true);
        }
        for (const auto& log : kDiagnosticLogs) {
            auto& stream = slot.*log.stream;
            if (stream.is_open()) {
                auto closed = CloseOutput(stream, dir + "/" + log.name);
                if (status && !closed) {
                    status = std::move(closed);
                }
            }
        }
        if (status) {
            status = WriteConfig(slot_id);
        }
        if (status && strategy) {
            status = WriteModel(slot_id, *strategy);
        }
        if (status) {
            status = WriteSummary(slot_id, slot, strategy);
        }
        if (!status) {
            if (result) {
                result = std::move(status);
            }
            continue;
        }
        LOG_INFO("dump population={} slot={} fills={} dir={}", cfg_.population_id, slot_id, slot.fill_count, dir);
    }
    return result;
}

}  // namespace te
