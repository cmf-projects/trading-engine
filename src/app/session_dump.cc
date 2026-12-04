#include "app/session_dump.hpp"
#include "strategy/gamma_scalping/gamma_score.hpp"

#include "book/book.hpp"
#include "book/chain.hpp"
#include "log/log.hpp"

#include <algorithm>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <stdexcept>
#include <iomanip>

namespace te {
namespace {

[[nodiscard]] const char* Mode(const Config& cfg) {
    return cfg.strategy_mode.empty() ? "train" : cfg.strategy_mode.c_str();
}

}  // namespace

SessionDump::SessionDump(const Config& cfg, double tick_size) : cfg_(cfg), tick_size_(tick_size) {}

std::string SessionDump::Dir(std::uint32_t slot_id) const {
    const std::string root = cfg_.dump_dir.empty() ? "dump" : cfg_.dump_dir;
    return root + "/" + cfg_.population_id + "/" + std::to_string(slot_id);
}

void SessionDump::NoteOptionSpreads(const SlotBooks& books, std::uint64_t now) {
    auto& slot = slots_[books.slot_id];
    auto& out = slot.spread_log;
    if (!out.is_open()) {
        std::filesystem::create_directories(Dir(books.slot_id));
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

void SessionDump::NoteGamma(std::uint32_t slot_id, std::uint64_t now, std::span<const GammaQuote> rows,
                            const VolMisprice& strategy) {
    auto& out = slots_[slot_id].gamma_log;
    if (!out.is_open()) {
        std::filesystem::create_directories(Dir(slot_id));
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
    auto& out = slots_[slot_id].svi_log;
    if (!out.is_open()) {
        const auto dir = Dir(slot_id);
        std::filesystem::create_directories(dir);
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
    Slot& slot = slots_[slot_id];
    const double signed_qty = fill.sign * static_cast<double>(qty);
    auto& holding = slot.positions[fill.instrument];
    holding.scale = fill.scale;
    slot.cash -= signed_qty * fill.price * fill.scale;
    if (order.option) {
        fill.option_cost =
            MeasureOptionFill(holding.qty, order.sign, qty, fill.price, order.decision_mid, fill.scale,
                              cfg_.option_entry_commission, cfg_.OptionExitCommission(fill.instrument));
        slot.cash -= fill.option_cost->commission;
    } else {
        const double fee = qty * cfg_.futures_fee_per_contract;
        slot.cash -= fee;
        ++slot.hedge_fills;
        slot.hedge_volume += qty;
        slot.hedge_cost += signed_qty * (fill.price - order.decision_mid) * fill.scale + fee;
    }
    holding.qty += signed_qty;
    slot.traded.insert(fill.instrument);
    slot.fills.push_back(std::move(fill));
    const int batch = cfg_.dump_batch_trades > 0 ? cfg_.dump_batch_trades : 20;
    if (static_cast<int>(slot.fills.size() - slot.flushed) >= batch) {
        WriteTrades(slot_id, slot, false);
    }
}

void SessionDump::NoteBooks(std::uint32_t slot_id, const std::vector<Book>& books) {
    const auto it = slots_.find(slot_id);
    if (it == slots_.end() || it->second.traded.empty()) {
        return;
    }
    Slot& slot = it->second;
    for (const Book& book : books) {
        if (book.bids.empty() || book.asks.empty() || !slot.traded.contains(book.component_id)) {
            continue;
        }
        const std::optional<double> bid = PriceToDouble(book.bids.front().price, tick_size_);
        const std::optional<double> ask = PriceToDouble(book.asks.front().price, tick_size_);
        if (!bid || !ask || !(*ask >= *bid)) {
            continue;
        }
        slot.marks[book.component_id] = 0.5 * (*bid + *ask);
    }
}

void SessionDump::NoteRisk(const SlotBooks& books, std::uint64_t now, const VolMisprice& strategy,
                           Position filled) {
    auto& slot = slots_[books.slot_id];
    NoteBooks(books.slot_id, books.books);
    auto& out = slot.risk_log;
    if (!out.is_open()) {
        const auto dir = Dir(books.slot_id);
        std::filesystem::create_directories(dir);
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
        auto it = slot.marks.find(id);
        if (it == slot.marks.end()) {
            equity = NAN;
            break;
        }
        equity += pos.qty * it->second * pos.scale;
    }
    const auto& g = strategy.hedge_greeks;
    const auto quote =
        FindQuote(books.chain, strategy.expiry_date, strategy.strike, strategy.right == OptionRight::Call);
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
    const double residual =
        filled.option == 0 ? filled.future : (g.value ? filled.future + filled.option * g.delta() : NAN);
    out << now << '\t' << strategy.dynamics.settings().greeks_mode << '\t' << g.mode << '\t' << g.fallback << '\t'
        << g.elapsed_us << '\t' << filled.option << '\t' << filled.future << '\t' << residual << '\t' << equity
        << '\t' << slot.hedge_cost << '\t' << slot.hedge_fills << '\t' << slot.hedge_volume << '\t' << forward
        << '\t' << strategy.strike << '\t' << static_cast<int>(strategy.right) << '\t' << strategy.expiry_date
        << '\t' << strategy.expiry << '\t' << strategy.filter.level << '\t' << quote_ns << '\n';
}

void SessionDump::WriteTrades(std::uint32_t slot_id, Slot& slot, bool final_pass) {
    const bool pending = slot.flushed < slot.fills.size();
    const bool empty_final = final_pass && slot.fills.empty() && !slot.wrote;
    if (!pending && !empty_final) {
        return;
    }
    const std::string dir = Dir(slot_id);
    std::error_code error;
    std::filesystem::create_directories(dir, error);
    if (error) {
        LOG_ERROR("dump mkdir {} {}", dir, error.message());
        return;
    }
    const std::string path = dir + "/trades_" + Mode(cfg_) + ".tsv";
    std::ofstream out(path, slot.wrote ? std::ios::app : std::ios::trunc);
    if (!out) {
        LOG_ERROR("dump trades {}", path);
        return;
    }
    out.precision(17);
    if (!slot.wrote) {
        out << "mode\t" << Mode(cfg_) << "\n";
        out << "population\t" << cfg_.population_id << "\n";
        out << "slot\t" << slot_id << "\n";
        out << "kind\ttime_ns\tid\tinstrument\tright\tstrike\texpiry\tsign\tqty\tprice\tdecision_time_"
               "ns\tdecision_mid\topening_"
               "qty\tclosing_qty\tactual_option_spread_cost\tactual_option_commission\tactual_option_total_"
               "cost\tpnl_currency\n";
        slot.wrote = true;
    }
    for (std::size_t i = slot.flushed; i < slot.fills.size(); ++i) {
        const Fill& fill = slot.fills[i];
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
    slot.flushed = slot.fills.size();
}

void SessionDump::WriteSummary(std::uint32_t slot_id, const Slot& slot, const VolMisprice& strategy) const {
    const std::string dir = Dir(slot_id);
    std::ofstream out(dir + "/summary.txt", std::ios::trunc);
    if (!out) {
        return;
    }
    struct Lot {
        double pos = 0;
        double avg = 0;
        double scale = 1;
        double realized = 0;
        double cash = 0;
    };
    std::vector<std::pair<std::string, Lot>> lots;
    double long_premium = 0;
    double peak_long_premium = 0;
    double long_premium_pnl = 0, peak_premium_pnl = 0, option_commission = 0, option_spread = 0;
    std::size_t option_fills_without_mid = 0;
    bool unit_scale = true;
    bool short_option_opened = false;
    double first = 0;
    double last = 0;
    for (std::size_t i = 0; i < slot.fills.size(); ++i) {
        const Fill& fill = slot.fills[i];
        if (i == 0) {
            first = static_cast<double>(fill.time_ns);
        }
        last = static_cast<double>(fill.time_ns);
        Lot* lot = nullptr;
        for (auto& item : lots) {
            if (item.first == fill.instrument) {
                lot = &item.second;
                break;
            }
        }
        if (lot == nullptr) {
            lots.emplace_back(fill.instrument, Lot{});
            lot = &lots.back().second;
        }
        const double qty = static_cast<double>(fill.sign) * static_cast<double>(fill.qty);
        lot->scale = fill.scale;
        unit_scale &= fill.scale == 1;
        lot->cash -= qty * fill.price * fill.scale;
        if (const auto& c = fill.option_cost) {
            option_commission += c->commission;
            option_spread += c->spread.value_or(0);
            option_fills_without_mid += !c->spread;
            lot->cash -= c->commission;
            lot->realized -= c->commission;
        } else {
            const double fee = fill.qty * cfg_.futures_fee_per_contract;
            lot->cash -= fee;
            lot->realized -= fee;
        }
        const double pos = lot->pos;
        if (fill.option_cost) {
            const double closed_long = std::min(std::max(pos, 0.0), std::max(-qty, 0.0));
            const double opened_long = std::max(qty + std::min(pos, 0.0), 0.0);
            long_premium += opened_long * fill.price - closed_long * lot->avg;
            peak_long_premium = std::max(peak_long_premium, long_premium);
            long_premium_pnl += (opened_long * fill.price - closed_long * lot->avg) * fill.scale;
            peak_premium_pnl = std::max(peak_premium_pnl, long_premium_pnl);
            short_option_opened |= pos + qty < 0.0;
        }
        if (pos == 0.0 || (pos > 0.0) == (qty > 0.0)) {
            const double next = pos + qty;
            lot->avg = next == 0.0 ? 0.0 : (lot->avg * pos + fill.price * qty) / next;
            lot->pos = next;
            continue;
        }
        const double close = std::min(std::abs(pos), std::abs(qty));
        const double direction = pos > 0.0 ? 1.0 : -1.0;
        lot->realized += direction * (fill.price - lot->avg) * close * fill.scale;
        const double left = std::abs(pos) - close;
        const double opened = std::abs(qty) - close;
        if (left > 0.0) {
            lot->pos = direction * left;
        } else if (opened > 0.0) {
            lot->pos = -direction * opened;
            lot->avg = fill.price;
        } else {
            lot->pos = 0.0;
            lot->avg = 0.0;
        }
    }
    double cash = 0;
    double realized = 0;
    double pnl = 0;
    bool marked = true;
    for (const auto& item : lots) {
        cash += item.second.cash;
        realized += item.second.realized;
        if (item.second.pos == 0.0) {
            continue;
        }
        const auto mark = slot.marks.find(item.first);
        if (mark == slot.marks.end()) {
            marked = false;
            continue;
        }
        pnl += item.second.pos * mark->second * item.second.scale;
    }
    pnl += cash;
    const double span_s = (last - first) / 1e9;
    out << "mode " << Mode(cfg_) << "\n";
    out << "population " << cfg_.population_id << "\n";
    out << "slot " << slot_id << "\n";
    out << "fills " << slot.fills.size() << "\n";
    out << "pnl_currency " << cfg_.pnl_currency << "\n"
        << "option_commission " << option_commission << "\n"
        << "option_fills_without_mid " << option_fills_without_mid << "\n"
        << "actual_option_spread_cost " << (option_fills_without_mid ? NAN : option_spread) << "\n"
        << "actual_option_total_cost " << (option_fills_without_mid ? NAN : option_spread + option_commission)
        << "\n";
    out << "cash " << cash << "\n";
    out << "realized_pnl " << realized << "\n";
    if (marked) {
        out << "pnl " << pnl << "\n";
    } else {
        out << "pnl -\n";
        out << "note open_unmarked\n";
    }
    out << "peak_long_option_premium_quote " << peak_long_premium << "\n";
    out << "peak_long_option_premium " << peak_premium_pnl << "\n";
    if (marked && peak_premium_pnl > 0 && !short_option_opened) {
        out << "pnl_pct_on_peak_long_option_premium " << 100 * pnl / peak_premium_pnl << "\n";
    } else {
        out << "pnl_pct_on_peak_long_option_premium -\n";
    }
    if (unit_scale && marked && peak_long_premium > 0.0 && !short_option_opened) {
        out << "pnl_pct_on_peak_long_option_premium_quote " << 100.0 * pnl / peak_long_premium << "\n";
    } else {
        out << "pnl_pct_on_peak_long_option_premium_quote -\n";
    }
    int open_positions = 0;
    for (const auto& item : lots) {
        if (item.second.pos != 0.0) {
            ++open_positions;
        }
    }
    out << "open_positions " << open_positions << "\n";
    if (open_positions > 0) {
        out << "note negative_pnl_only_after_sale\n";
    }
    for (const auto& item : lots) {
        if (item.second.pos == 0.0) {
            continue;
        }
        out << "open " << item.first << " " << item.second.pos << " " << item.second.avg << " ";
        const auto mark = slot.marks.find(item.first);
        if (mark == slot.marks.end()) {
            out << "-\n";
        } else {
            out << mark->second << "\n";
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
    if (slot.fills.size() >= 2 && span_s > 0.0) {
        out << "mean_gap_s " << span_s / static_cast<double>(slot.fills.size() - 1) << "\n";
        out << "fills_per_s " << static_cast<double>(slot.fills.size()) / span_s << "\n";
    } else {
        out << "mean_gap_s -\nfills_per_s -\n";
    }
    if (slot.fills.empty()) {
        out << "note no_fills\n";
    }
}

void SessionDump::WriteConfig(std::uint32_t slot_id) const {
    std::ofstream out(Dir(slot_id) + "/config.toml", std::ios::trunc);
    if (!out) {
        return;
    }
    out << "population_id = \"" << cfg_.population_id << "\"\n";
    out << "fut_dataset = \"" << cfg_.fut_dataset << "\"\n";
    out << "opt_dataset = \"" << cfg_.opt_dataset << "\"\n";
    out << "tick_size = \"" << cfg_.tick_size << "\"\n";
    out << "\n[strategy]\n";
    out << "mode = \"" << Mode(cfg_) << "\"\n";
    out << "entry_mode = " << (cfg_.entry_mode == EntryMode::ExpectedPnl ? "\"expected_pnl\"" : "\"iv_gap\"") << "\n";
    if (cfg_.holding_seconds > 0) {
        out << std::setprecision(17) << "holding_seconds = " << cfg_.holding_seconds << "\n";
    }
    out << "edge_in = " << cfg_.edge_in << "\n";
    out << "edge_out = " << cfg_.edge_out << "\n";
    out << "qty = " << cfg_.qty << "\n";
    out << "position_limit = " << cfg_.position_limit << "\n";
    out << "allow_reduce_on_invalid_smile = " << std::boolalpha << cfg_.allow_reduce_on_invalid_smile << "\n";
    out << "hedge_band = " << cfg_.hedge_band << "\n";
    out << "hedge_spread_mode = \"" << cfg_.hedge_spread_mode << "\"\n";
    out << "hedge_spread_window_days = " << cfg_.hedge_spread_window_days << "\n";
    out << "hedge_cost_ticks = " << cfg_.hedge_cost_ticks << "\n";
    out << "hedge_multiple = " << cfg_.hedge_multiple << "\n";
    if (cfg_.hedge_max_residual_pct) {
        out << "hedge_max_residual_pct = " << *cfg_.hedge_max_residual_pct << "\n";
    }
    out << "rv_bars = " << cfg_.rv_bars << "\n";
    out << "q = " << cfg_.strategy_q << "\n";
    out << "\n[strategy.dump]\n";
    out << "dir = \"" << (cfg_.dump_dir.empty() ? "dump" : cfg_.dump_dir) << "\"\n";
    out << "batch_trades = " << cfg_.dump_batch_trades << "\n";
    out << std::setprecision(17) << "option_multiplier = " << cfg_.option_multiplier << "\n";
    out << "pnl_currency = " << toml::value{cfg_.pnl_currency} << "\n"
        << "option_fx_to_pnl = " << cfg_.option_fx_to_pnl << "\n"
        << "future_fx_to_pnl = " << cfg_.future_fx_to_pnl << "\n"
        << "futures_fee_per_contract = " << cfg_.futures_fee_per_contract << "\n"
        << "future_multiplier = " << cfg_.future_multiplier << "\n"
        << "option_entry_commission = " << cfg_.option_entry_commission << "\n"
        << "option_exit_commission = " << cfg_.option_exit_commission << "\n";
    const auto write_overrides = [&](const char* key, const auto& values) {
        if (values.empty()) {
            return;
        }
        toml::table overrides;
        for (const auto& [id, v] : values) {
            overrides.insert(id, v);
        }
        out << "\n[strategy.dump." << key << "]\n" << overrides << "\n";
    };
    write_overrides("option_multipliers", cfg_.option_multipliers);
    write_overrides("option_exit_commissions", cfg_.option_exit_commissions);
    write_overrides("option_fx_overrides", cfg_.option_fx_overrides);
    out << "\n[hedge_cost]\nenabled = " << std::boolalpha << cfg_.hedge_cost.enabled
        << "\nmethod = " << toml::value{HedgeCostMethodName(cfg_.hedge_cost.method)}
        << "\n[hedge_cost.monte_carlo]\npaths = " << cfg_.hedge_cost.paths
        << "\ntime_step_seconds = " << cfg_.hedge_cost.time_step_seconds << "\nseed = " << cfg_.hedge_cost.seed << "\n";
    WriteSmileSettings(out, cfg_.smile);
}

void SessionDump::WriteModel(std::uint32_t slot_id, const VolMisprice& strategy) const {
    std::ofstream out(Dir(slot_id) + "/model.toml", std::ios::trunc);
    if (!out) {
        return;
    }
    out << "mode = \"" << Mode(cfg_) << "\"\n";
    out << "fair_vol = " << strategy.fair_vol << "\n";
    out << "kalman_level = " << strategy.filter.level << "\n";
    out << "kalman_variance = " << strategy.filter.variance << "\n";
    out << "q = " << strategy.q << "\n";
    out << "entry_mode = " << (cfg_.entry_mode == EntryMode::ExpectedPnl ? "\"expected_pnl\"" : "\"iv_gap\"") << "\n";
    if (cfg_.holding_seconds > 0) {
        out << std::setprecision(17) << "holding_seconds = " << cfg_.holding_seconds << "\n";
    }
    out << "edge_in = " << strategy.edge_in << "\n";
    out << "edge_out = " << strategy.edge_out << "\n";
    out << "hedge_band = " << strategy.live_hedge_band << "\n";
}

void SessionDump::Finish(const VolMisprice& strategy) {
    if (slots_.empty()) {
        slots_.emplace(1, Slot{});
    }
    for (auto& [slot_id, slot] : slots_) {
        const std::string dir = Dir(slot_id);
        std::error_code error;
        std::filesystem::create_directories(dir, error);
        if (error) {
            LOG_ERROR("dump mkdir {} {}", dir, error.message());
            continue;
        }
        WriteTrades(slot_id, slot, true);
        WriteSummary(slot_id, slot, strategy);
        WriteConfig(slot_id);
        WriteModel(slot_id, strategy);
        LOG_INFO("dump population={} slot={} fills={} dir={}", cfg_.population_id, slot_id, slot.fills.size(), dir);
    }
}

}  // namespace te
