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

std::error_code FileError() {
    return {errno, std::generic_category()};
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

SessionDump::SessionDump(const Config& cfg, double tick_size) : cfg_(cfg), tick_size_(tick_size) {}

SessionDump::~SessionDump() {
    for (auto& [id, slot] : slots_) {
        if (slot.directory_fd >= 0) {
            // Keep the slot locked until its streams have closed, even on exceptions.
            for (auto* stream : {&slot.svi_log, &slot.risk_log, &slot.gamma_log, &slot.spread_log, &slot.exit_log}) {
                if (stream->is_open()) {
                    stream->close();
                }
            }
            close(slot.directory_fd);
        }
    }
}

std::string SessionDump::Dir(std::uint32_t slot_id) const {
    const std::string root = cfg_.dump_dir.empty() ? "dump" : cfg_.dump_dir;
    return root + "/" + cfg_.population_id + "/" + std::to_string(slot_id);
}

std::expected<void, std::string> SessionDump::BeginSlot(std::uint32_t slot_id, Slot& slot) {
    if (slot.directory_fd >= 0) {
        return {};
    }
    const std::string dir = Dir(slot_id);
    std::error_code error;
    std::filesystem::create_directories(dir, error);
    if (error) {
        return DumpError("create dump directory", dir, error);
    }
    const int fd = open(dir.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (fd < 0) {
        return DumpError("open dump directory", dir, FileError());
    }
    if (flock(fd, LOCK_EX | LOCK_NB) < 0) {
        error = FileError();
        close(fd);
        return DumpError("lock dump directory", dir, error);
    }
    // These files describe the current session. Some are only emitted in full mode,
    // or only when a particular strategy/approximation is active.
    for (const auto* name : {"summary.txt", "option_spread_estimates.tsv", "gamma_exit.tsv", "gamma_scores.tsv",
                             "svi_fits.tsv", "hedge_risk.tsv"}) {
        const auto path = dir + "/" + name;
        const auto type = std::filesystem::symlink_status(path, error).type();
        if (type == std::filesystem::file_type::not_found) {
            error.clear();
            continue;
        }
        if (!error && type != std::filesystem::file_type::regular && type != std::filesystem::file_type::symlink) {
            error = std::make_error_code(std::errc::invalid_argument);
        }
        if (!error) {
            std::filesystem::remove(path, error);
        }
        if (error) {
            close(fd);
            return DumpError("remove old dump file", path, error);
        }
    }
    slot.directory_fd = fd;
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
        out.open(Dir(books.slot_id) + "/option_spread_estimates.tsv");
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

void SessionDump::NoteExit(std::uint32_t slot_id, const Market& market, Position seen,
                           const VolMisprice& strategy) {
    if (!strategy.exit_decision) {
        return;
    }
    const auto& d = *strategy.exit_decision;
    auto& out = SlotFor(slot_id).exit_log;
    if (!out.is_open()) {
        out.open(Dir(slot_id) + "/gamma_exit.tsv");
        if (!out) {
            throw std::runtime_error("cannot open gamma exit decisions");
        }
        out << std::setprecision(17)
            << "time_ns\tinstrument\texpiry\tstrike\tright\tfilled_option\tseen_option\tfilled_future\tseen_future"
               "\tfirst_fill_ns\tdeadline_ns\tremaining_seconds\tforecast_rv\tpnl_currency\texit_pnl_buffer\treason"
               "\tgamma_pnl\ttheta_cost\toption_exit_now\tfutures_unwind_now\thedge_adjustment\thedge_rebalance"
               "\toption_exit_at_end\tfutures_unwind_at_end\tclose_now\thold\thold_advantage\n";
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
    out << '\t' << d.remaining_seconds << '\t' << strategy.fair_vol << '\t' << cfg_.pnl_currency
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
    out << '\n';
}

void SessionDump::NoteGamma(std::uint32_t slot_id, std::uint64_t now, std::span<const GammaQuote> rows,
                            const VolMisprice& strategy) {
    auto& out = SlotFor(slot_id).gamma_log;
    if (!out.is_open()) {
        out.open(Dir(slot_id) + "/gamma_scores.tsv");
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
               "\thedge_cost_p95\thedge_cost_us\tfew_expected_rebalances\n";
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
        out << '\t' << strategy.fair_vol << '\t' << strategy.entry.holding_seconds << '\t' << strategy.EntryQuantity()
            << '\t' << (d ? d->pnl.gamma_pnl : NAN) << '\t' << (d ? -d->pnl.theta_pnl : NAN)
            << '\t' << (d ? d->pnl.round_trip_cost : NAN) << '\t' << (d ? d->expected_net_pnl : NAN)
            << '\t' << (d ? d->break_even_rv : NAN) << '\t' << (d ? d->result : "not_evaluated")
            << '\t' << (!cfg_.hedge_cost.enabled ? "disabled" : HedgeCostMethodName(cfg_.hedge_cost.method))
            << '\t' << (h ? h->count : NAN) << '\t' << (h ? h->volume : NAN)
            << '\t' << (h ? h->initial : NAN) << '\t' << (h ? h->rebalance : NAN) << '\t' << (h ? h->closing : NAN)
            << '\t' << (h ? h->total() : NAN) << '\t' << (d ? d->pnl.net() : NAN)
            << '\t' << (h ? h->stddev : NAN) << '\t' << (h ? h->p50 : NAN)
            << '\t' << (h ? h->p90 : NAN) << '\t' << (h ? h->p95 : NAN) << '\t' << (h ? h->elapsed_us : NAN)
            << '\t' << (h && h->few_expected_rebalances) << '\n';
    }
}
void SessionDump::NoteSvi(std::uint32_t slot_id, std::uint64_t now, const VolMisprice& strategy) {
    auto& out = SlotFor(slot_id).svi_log;
    if (!out.is_open()) {
        const auto dir = Dir(slot_id);
        out.open(dir + "/svi_fits.tsv");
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
    fill.scale = order.option ? cfg_.OptionMultiplier(fill.instrument) * cfg_.OptionFx(fill.instrument)
                              : cfg_.future_multiplier * cfg_.future_fx_to_pnl;
    fill.decision_mid = order.decision_mid;
    fill.decision_time_ns = order.decision_time_ns;
    Slot& slot = SlotFor(slot_id);
    const double signed_qty = fill.sign * static_cast<double>(qty);
    auto [it, first_instrument_fill] = slot.positions.try_emplace(fill.instrument);
    auto& holding = it->second;
    if (first_instrument_fill) {
        slot.first_fill_order.push_back(fill.instrument);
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

void SessionDump::NoteBooks(std::uint32_t slot_id, const std::vector<Book>& books) {
    const auto it = slots_.find(slot_id);
    if (it == slots_.end() || it->second.positions.empty()) {
        return;
    }
    Slot& slot = it->second;
    for (const Book& book : books) {
        if (book.bids.empty() || book.asks.empty()) {
            continue;
        }
        auto holding = slot.positions.find(book.component_id);
        if (holding == slot.positions.end()) {
            continue;
        }
        const std::optional<double> bid = PriceToDouble(book.bids.front().price, tick_size_);
        const std::optional<double> ask = PriceToDouble(book.asks.front().price, tick_size_);
        if (!bid || !ask || !(*ask >= *bid)) {
            continue;
        }
        holding->second.mark = 0.5 * (*bid + *ask);
    }
}

void SessionDump::NoteRisk(const SlotBooks& books, std::uint64_t now, const VolMisprice& strategy,
                           Position filled, const ChainQuote& quote) {
    auto& slot = SlotFor(books.slot_id);
    NoteBooks(books.slot_id, books.books);
    auto& out = slot.risk_log;
    if (!out.is_open()) {
        const auto dir = Dir(books.slot_id);
        out.open(dir + "/hedge_risk.tsv");
        if (!out) {
            throw std::runtime_error("cannot open hedge risk diagnostics");
        }
        out << std::setprecision(17)
            << "time_ns\trequested\tactual\tfallback\tgreeks_us\toption_qty\tfuture_qty\tresidual_"
               "delta\tequity\thedge_cost\thedge_fills\thedge_"
               "volume\tforward\tstrike\tright\texpiry\ttenor\tmarket_iv\tquote_ns\n";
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
    double forward = NAN;
    std::uint64_t quote_ns = 0;
    if (strategy.quoted() && quote.future && quote.option && !quote.future->asks.empty() &&
        !quote.future->bids.empty() && quote.future->fresh(now, strategy.svi_max_quote_age_ns) &&
        quote.option->fresh(now, strategy.svi_max_quote_age_ns)) {
        const auto bid = PriceToDouble(quote.future->bids.front().price, quote.future_tick);
        const auto ask = PriceToDouble(quote.future->asks.front().price, quote.future_tick);
        if (bid && ask) {
            forward = (*bid + *ask) / 2;
            quote_ns = std::max(*quote.option->bid_time_ns, *quote.option->ask_time_ns);
        }
    }
    const double scale = cfg_.exit_mode == ExitMode::HoldVsClose && quote.option
        ? cfg_.FuturesPerOptionDelta(quote.option->component_id) : 1;
    const double residual =
        filled.option == 0 ? filled.future : (g.value ? filled.future + filled.option * g.delta() * scale : NAN);
    out << now << '\t' << strategy.dynamics.settings().greeks_mode << '\t' << g.mode << '\t' << g.fallback << '\t'
        << g.elapsed_us << '\t' << filled.option << '\t' << filled.future << '\t' << residual << '\t' << equity
        << '\t' << slot.hedge_cost << '\t' << slot.hedge_fills << '\t' << slot.hedge_volume << '\t' << forward
        << '\t' << strategy.strike << '\t' << static_cast<int>(strategy.right) << '\t' << quote.option_expiry
        << '\t' << (quote.option_expiry ? YearFraction(quote.option_expiry, now) : strategy.expiry)
        << '\t' << strategy.filter.level << '\t' << quote_ns << '\n';
}

std::expected<void, std::string> SessionDump::WriteTrades(std::uint32_t slot_id, Slot& slot, bool final_pass) {
    if (slot.pending_fills.empty() && (!final_pass || slot.trade_bytes != 0)) {
        return {};
    }
    const std::string path = Dir(slot_id) + "/trades_" + Mode(cfg_) + ".tsv";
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

std::expected<void, std::string> SessionDump::WriteSummary(std::uint32_t slot_id, const Slot& slot,
                                                           const VolMisprice& strategy) const {
    const std::string path = Dir(slot_id) + "/summary.txt";
    errno = 0;
    std::ofstream out(path, std::ios::trunc);
    if (!out) {
        return DumpError("open dump file", path, FileError());
    }
    double cash = 0;
    double realized = 0;
    double pnl = 0;
    bool marked = true;
    int open_positions = 0;
    for (const auto& id : slot.first_fill_order) {
        const auto& holding = slot.positions.at(id);
        cash += holding.cash;
        realized += holding.realized;
        if (holding.qty == 0) {
            continue;
        }
        ++open_positions;
        if (!holding.mark) {
            marked = false;
            continue;
        }
        pnl += holding.qty * *holding.mark * holding.scale;
    }
    pnl += cash;
    const double span_s = (static_cast<double>(slot.last_fill_time) -
                           static_cast<double>(slot.first_fill_time)) / 1e9;
    out << "mode " << Mode(cfg_) << "\n";
    out << "population " << cfg_.population_id << "\n";
    out << "slot " << slot_id << "\n";
    out << "fills " << slot.fill_count << "\n";
    out << "pnl_currency " << cfg_.pnl_currency << "\n"
        << "option_commission " << slot.option_commission << "\n"
        << "option_fills_without_mid " << slot.option_fills_without_mid << "\n"
        << "actual_option_spread_cost " << (slot.option_fills_without_mid ? NAN : slot.option_spread) << "\n"
        << "actual_option_total_cost " << (slot.option_fills_without_mid ? NAN : slot.option_spread + slot.option_commission)
        << "\n";
    out << "cash " << cash << "\n";
    out << "realized_pnl " << realized << "\n";
    if (marked) {
        out << "pnl " << pnl << "\n";
    } else {
        out << "pnl -\n";
        out << "note open_unmarked\n";
    }
    out << "peak_long_option_premium_quote " << slot.peak_long_premium << "\n";
    out << "peak_long_option_premium " << slot.peak_premium_pnl << "\n";
    if (marked && slot.peak_premium_pnl > 0 && !slot.short_option_opened) {
        out << "pnl_pct_on_peak_long_option_premium " << 100 * pnl / slot.peak_premium_pnl << "\n";
    } else {
        out << "pnl_pct_on_peak_long_option_premium -\n";
    }
    if (slot.unit_scale && marked && slot.peak_long_premium > 0.0 && !slot.short_option_opened) {
        out << "pnl_pct_on_peak_long_option_premium_quote " << 100.0 * pnl / slot.peak_long_premium << "\n";
    } else {
        out << "pnl_pct_on_peak_long_option_premium_quote -\n";
    }
    out << "open_positions " << open_positions << "\n";
    if (open_positions > 0) {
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
    out << "fair_vol " << strategy.fair_vol << "\n";
    out << "kalman_level " << strategy.filter.level << "\n";
    out << "smile_restricted_ticks " << strategy.restricted_ticks << "\n";
    out << "smile_blocked_option_targets " << strategy.blocked_option_targets << "\n";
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
    write_grid("nodes", strategy.validation_totals.nodes);
    write_grid(strategy.use_svi ? "svi" : "spline", strategy.validation_totals.spline);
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
    const std::string path = Dir(slot_id) + "/config.toml";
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
    const std::string path = Dir(slot_id) + "/model.toml";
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
    if (slots_.empty()) {
        slots_.emplace(1, Slot{});
    }
    std::expected<void, std::string> result;
    for (auto& [slot_id, slot] : slots_) {
        const std::string dir = Dir(slot_id);
        auto status = BeginSlot(slot_id, slot);
        if (status) {
            status = WriteTrades(slot_id, slot, true);
        }
        for (const auto& [stream, name] : {
                 std::pair{&slot.svi_log, "svi_fits.tsv"}, std::pair{&slot.risk_log, "hedge_risk.tsv"},
                 std::pair{&slot.gamma_log, "gamma_scores.tsv"}, std::pair{&slot.spread_log, "option_spread_estimates.tsv"},
                 std::pair{&slot.exit_log, "gamma_exit.tsv"}}) {
            if (stream->is_open()) {
                auto closed = CloseOutput(*stream, dir + "/" + name);
                if (status && !closed) {
                    status = std::move(closed);
                }
            }
        }
        if (status) {
            status = WriteConfig(slot_id);
        }
        if (status) {
            status = WriteModel(slot_id, strategy);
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
