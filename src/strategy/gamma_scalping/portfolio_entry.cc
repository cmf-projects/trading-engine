#include "strategy/gamma_scalping/vol_misprice.hpp"

#include "book/book.hpp"
#include "strategy/gamma_scalping/numeric.hpp"
#include "strategy/gamma_scalping/option_spread.hpp"

#include <limits>
#include <numeric>
#include <ranges>
#include <tuple>

namespace te {
namespace {

std::uint64_t DurationNs(double seconds) {
    constexpr auto max = std::numeric_limits<std::uint64_t>::max();
    if (!(seconds > 0)) return 0;
    const double ns = std::ceil(seconds * kNanosecondsPerSecond);
    return ns >= static_cast<double>(max) ? max : static_cast<std::uint64_t>(ns);
}

struct PortfolioLeg {
    const Book* book;
    double strike, tick;
    OptionRight right;
    int held, free_to_sell;
    OptionSpreadQuote touch;
    std::optional<OptionPnL> pnl;
    std::size_t index = 0;
};

struct PortfolioAction {
    const PortfolioLeg* buy = nullptr;
    const PortfolioLeg* sell = nullptr;
    int buy_qty = 0;
    int sell_qty = 0;
    int turnover() const { return buy_qty + sell_qty; }
};

bool Fresh(std::optional<std::uint64_t> ts, std::uint64_t now, std::uint64_t age) {
    return ts && *ts <= now && now - *ts <= age;
}

std::optional<double> FreshBid(const PortfolioLeg& leg, std::uint64_t now, std::uint64_t age) {
    if (!Fresh(leg.book->bid_time_ns, now, age) || leg.book->bids.empty() || !leg.book->bids.front().qty) {
        return std::nullopt;
    }
    const auto bid = PriceToDouble(leg.book->bids.front().price, leg.tick);
    return bid && *bid > 0 ? bid : std::nullopt;
}

} // namespace

void VolMisprice::ResetPortfolio() {
    portfolio_quotes_.clear();
    portfolio_close_reason_ = {};
    replacement_.reset();
    portfolio_decisions.clear();
    portfolio_status = {};
    portfolio_replacement_ns = 0;
    portfolio_deadline_ns.reset();
}

void VolMisprice::ManagePortfolio(Target& target, const Market& market, const Position& filled,
                                  const ExpiryNode* node, HedgeForecastMarket forecast,
                                  const RawSviSmile* smile, bool restricted) {
    portfolio_decisions.clear();
    portfolio_status = "hold";
    portfolio_replacement_ns = replacement_ ? replacement_->decision_ns : 0;
    portfolio_deadline_ns.reset();
    target.quote.option = nullptr;
    if (!node) {
        portfolio_status = "missing_expiry";
        return;
    }
    target.quote.option_expiry = node->expiry;
    const auto now = market.time_ns;
    const auto delay = ioc_timing.match_delay_ns;
    const auto cutoff = filled.LimitCloseDeadline(CloseDeadline(node->expiry, node->future_expiry));
    const auto matches_before = [&](auto deadline) { return now < deadline && delay < deadline - now; };
    const auto liquidate_from = entry.portfolio_liquidate_from_ns;
    const bool rebalance = entry.portfolio_management == PortfolioManagement::Rebalance;
    const bool economic_exit = entry.exit_mode == ExitMode::HoldVsClose;
    const bool flat = filled.option == 0 && filled.future == 0 &&
                      !market.option_order_pending && !market.future_order_pending;
    if (flat) portfolio_close_reason_ = {};
    const bool already_closing = !portfolio_close_reason_.empty();

    const auto& accounted = market.accounted_position ? *market.accounted_position : filled;
    const auto requested = DurationNs(entry.holding_seconds);
    auto end = cutoff;
    if (filled.first_long_fill_ns && !flat && !rebalance) {
        const auto first = *filled.first_long_fill_ns;
        const auto duration = filled.entry_horizon ? filled.entry_horizon->holding_ns : requested;
        end = first + std::min(duration, cutoff > first ? cutoff - first : std::uint64_t{0});
        end = std::min(end, cutoff);
    }
    portfolio_deadline_ns = liquidate_from ? std::min(end, *liquidate_from) : end;
    if (liquidate_from && now >= *liquidate_from && portfolio_close_reason_.empty()) {
        portfolio_close_reason_ = "close_replay_end";
    } else if (filled.option > 0 || market.option_order_pending) {
        if (now >= cutoff || (economic_exit && !rebalance && now >= end)) {
            portfolio_close_reason_ = "close_deadline";
        }
    }
    const bool can_reduce = !restricted || allow_reduce_on_invalid_smile;
    const auto request_voluntary_close = [&](std::string_view reason) {
        if (can_reduce) {
            portfolio_close_reason_ = reason;
        } else {
            portfolio_status = "blocked_smile_close";
            ++blocked_option_targets;
        }
    };
    const bool option_trade = clock.CanTrade(node->expiry, true, now, delay);
    const bool can_consider_buys = portfolio_close_reason_.empty() && !restricted && matches_before(end) && option_trade &&
        (!liquidate_from || matches_before(*liquidate_from)) &&
        !market.option_order_pending && !market.future_order_pending && Pos(forecast.forward, fair_vol);
    const int free = std::max(0, EntryQuantity() - accounted.option);
    const bool scan_buys = can_consider_buys && (free > 0 || (rebalance && entry.portfolio_allow_replacement));

    std::vector<PortfolioLeg> legs;
    if (filled.option || scan_buys) {
        const auto add = [&](const Book* book, double strike_k, double tick, OptionRight side) {
            if (!book) return;
            const int held = filled.OptionQuantity(book->component_id);
            if (held == 0 && !scan_buys) return;
            const auto sell = market.option_sell_leaves.find(book->component_id);
            const auto leaves = sell == market.option_sell_leaves.end() ? 0 : sell->second;
            const int available_to_sell = held - static_cast<int>(std::min<std::uint64_t>(held, leaves));
            legs.push_back({book, strike_k, tick, side, held, available_to_sell,
                            OptionSpreadAt(*book, tick, now, svi_max_quote_age_ns), {}});
        };
        for (const auto& strike_node : node->strikes) {
            if (strike_node.option_expiry && strike_node.option_expiry != node->expiry) continue;
            add(strike_node.call, strike_node.strike, strike_node.call_tick, OptionRight::Call);
            add(strike_node.put, strike_node.strike, strike_node.put_tick, OptionRight::Put);
        }
    }
    const auto by_instrument = [](const auto& leg) {
        return std::tuple{leg.strike, leg.right == OptionRight::Put, std::string_view(leg.book->component_id)};
    };
    std::ranges::sort(legs, {}, by_instrument);
    int marked_quantity = 0;
    bool complete_hedge = true;
    DeltaGamma exposure{};
    std::vector<HedgeContract> contracts;
    std::vector<HedgeLegQuantity> base;
    const auto active_horizon = matches_before(end) ? end - now : std::uint64_t{0};
    const auto initial_holding = matches_before(cutoff) ? std::min(requested, cutoff - now - delay) : 0;
    const auto duration = flat || rebalance ? initial_holding : active_horizon;
    forecast.holding_seconds = std::min(expiry * kSecondsPerYear, double(duration) / kNanosecondsPerSecond);
    const double years = forecast.holding_seconds / kSecondsPerYear;
    const double risk_years = clock.TradingSeconds(now, forecast.holding_seconds) / clock.AnnualTradingSeconds();
    const bool can_price = Pos(forecast.forward, fair_vol, years) && risk_years > 0;
    const bool compare_episode_exit = economic_exit && !rebalance && filled.option > 0 && portfolio_close_reason_.empty();
    const bool need_valuation = can_price && (scan_buys || compare_episode_exit ||
        (rebalance && filled.option > 0 && !market.option_order_pending && !market.future_order_pending));
    const bool gap_exit = !economic_exit && portfolio_close_reason_.empty();
    bool gap_close_signal = false;
    for (auto& leg : legs) {
        const auto observed = observed_iv_.find(leg.book);
        const double iv = observed == observed_iv_.end() ? NAN : observed->second;
        if (leg.held > 0 && gap_exit && std::isfinite(iv)) {
            const double gap = iv - fair_vol;
            gap_close_signal |= gap >= edge_in || std::abs(gap) <= edge_out;
        }
        if (leg.held == 0 && !need_valuation) continue;
        const auto& id = leg.book->component_id;
        Black76 spec{forecast.forward, leg.strike, iv, expiry, discount};
        SelectedGreeks greeks;
        if (Pos(forecast.forward)) greeks = dynamics.Greeks(node->expiry, leg.right, spec, smile);
        const double scale = entry.FuturesPerDelta(id, 1);
        if (leg.held > 0) {
            marked_quantity += leg.held;
            auto& quote_state = portfolio_quotes_[id];
            if (Pos(iv)) quote_state.last_iv = iv;
            auto live = greeks;
            if (!live.value && Pos(forecast.forward, quote_state.last_iv)) {
                auto fallback = spec;
                fallback.vol = quote_state.last_iv;
                live = dynamics.Greeks(node->expiry, leg.right, fallback, nullptr);
                live.mode = "emergency";
                live.fallback = "last_known_market_iv";
            }
            complete_hedge &= live.value.has_value();
            if (live.value) {
                hedge_greeks.elapsed_us += live.elapsed_us;
                if (hedge_greeks.fallback == "no_quote" || live.mode == "emergency") {
                    hedge_greeks.fallback = live.fallback;
                }
                exposure.delta += scale * leg.held * live.delta();
                exposure.gamma += scale * leg.held * live.gamma();
            }
        }
        if (need_valuation && greeks.value && leg.touch.mid) {
            const double point_value = entry.OptionPointValue(id);
            const auto costs = EstimateOptionCost(leg.touch, 1, point_value, 0, entry.OptionExitCommission(id));
            if (costs) {
                leg.pnl = PriceLongOption(forecast.forward, greeks.value->gamma * point_value,
                    greeks.value->theta * point_value, fair_vol, years, costs->exit_spread + costs->exit_commission,
                    risk_years);
            }
            if (leg.pnl) {
                leg.index = contracts.size();
                contracts.push_back(MakeHedgeContract(spec, leg.right, node->expiry, scale, greeks, smile));
                if (leg.held > 0) base.push_back({leg.index, leg.held});
            }
        }
    }
    if (filled.option > 0) {
        const bool valid_hedge = marked_quantity == filled.option && complete_hedge &&
                                 Finite(exposure.delta, exposure.gamma);
        if (valid_hedge) {
            const auto hedge = DecideDeltaHedge(*this, 1, exposure, filled.future, forecast.tick, forecast.cost_ticks);
            hedge_residual = hedge.residual;
            live_hedge_band = hedge.band;
            hedge_greeks.mode = "portfolio";
            hedge_greeks.value = Black76Greeks{.delta = exposure.delta, .gamma = exposure.gamma};
            if (!market.future_order_pending && (now < cutoff || filled.future != 0)) {
                target.future = filled.future + hedge.order;
            }
        } else {
            portfolio_status = "missing_held_greeks";
        }
    }
    if (gap_close_signal) request_voluntary_close("close_iv_gap");
    const auto sell_all = [&] {
        replacement_.reset();
        portfolio_status = portfolio_close_reason_;
        if (!option_trade) {
            if (economic_exit && filled.option > 0) {
                auto& decision = exit_decision.emplace();
                decision.instrument = "portfolio";
                decision.reason = "option_close_window_missed";
                decision.deadline_ns = end;
            }
            return;
        }
        if (!can_reduce) {
            portfolio_status = "blocked_smile_close";
            ++blocked_option_targets;
            return;
        }
        for (const auto& leg : legs) {
            if (leg.free_to_sell <= 0 || !FreshBid(leg, now, svi_max_quote_age_ns)) continue;
            const int quantity = std::min<std::uint64_t>(leg.free_to_sell, leg.book->bids.front().qty);
            target.option_orders.push_back({leg.book, leg.touch.mid.value_or(NAN), -quantity, {},
                                            portfolio_close_reason_});
        }
        if (!already_closing && !market.future_order_pending && !target.option_orders.empty()) {
            target.future = filled.future;
        }
    };
    if (!portfolio_close_reason_.empty()) {
        sell_all();
        return;
    }
    if (filled.option == 0 && !flat && !market.option_order_pending) {
        portfolio_status = "unwinding_hedge";
        return;
    }
    const bool pending = market.option_order_pending || market.future_order_pending;
    if (pending && !compare_episode_exit) {
        portfolio_status = "ioc_pending";
        return;
    }

    const bool hedge_required = target.future != filled.future;
    if (replacement_ && filled.OptionQuantity(replacement_->sold) >= replacement_->quantity_before) {
        // No IOC is pending here. A sale without a fill released no capacity.
        replacement_.reset();
        portfolio_replacement_ns = 0;
    }
    const auto replacement_ns = portfolio_replacement_ns;
    if (replacement_ && (hedge_required || !can_consider_buys)) {
        portfolio_status = hedge_required ? "hedge_priority" : "replacement_quote_unavailable";
        return;
    }
    const bool portfolio_priced = std::accumulate(base.begin(), base.end(), 0,
        [](int qty, const auto& leg) { return qty + leg.quantity; }) == filled.option;
    if (!need_valuation || !portfolio_priced) {
        if (filled.option > 0 && (scan_buys || economic_exit)) portfolio_status = "missing_base_forecast";
        return;
    }

    std::vector<PortfolioAction> actions(1);
    std::vector<const PortfolioLeg*> buys, sells;
    if (rebalance && !hedge_required && can_reduce && option_trade) {
        for (const auto& leg : legs) {
            if (!leg.pnl || leg.free_to_sell <= 0 || !FreshBid(leg, now, svi_max_quote_age_ns)) continue;
            const auto state = portfolio_quotes_.find(leg.book->component_id);
            if (state != portfolio_quotes_.end() && state->second.sold_bid == leg.book->bid_time_ns) continue;
            sells.push_back(&leg);
            if (!replacement_ns) actions.push_back({nullptr, &leg, 0, 1});
        }
    }
    if (scan_buys && !hedge_required && (rebalance || economic_exit || !flat || requested <= initial_holding)) {
        for (const auto& leg : legs) {
            const auto state = portfolio_quotes_.find(leg.book->component_id);
            const bool used = state != portfolio_quotes_.end() && state->second.bought_ask &&
                              state->second.bought_ask == leg.book->ask_time_ns;
            const int quantity = leg.book->asks.empty() ? 0 :
                rebalance ? 1 : std::min<std::uint64_t>(free, leg.book->asks.front().qty);
            const auto rejection = [&]() -> std::string_view {
                if (replacement_ && leg.book->component_id == replacement_->sold) return "replacement_same_leg";
                if (!leg.touch.mid || !quantity) return "missing_or_stale_ask";
                if (used) return "ask_already_used";
                if (!leg.pnl) return "missing_option_forecast";
                return {};
            }();
            if (!rejection.empty()) {
                if (market.full_diagnostics) {
                    portfolio_decisions.push_back({leg.book, nullptr, quantity, 0, leg.touch.ask.value_or(NAN), NAN,
                        forecast.holding_seconds, NAN, NAN, NAN, NAN, NAN,
                        rebalance ? entry.exit_pnl_buffer : 0, rejection, replacement_ns});
                }
                continue;
            }
            buys.push_back(&leg);
            if (free > 0) {
                actions.push_back({&leg, nullptr, quantity, 0});
            }
        }
    }
    if (rebalance && free == 0 && entry.portfolio_allow_replacement && !replacement_ns) {
        for (const auto* sell : sells) {
            for (const auto* buy : buys) {
                if (buy != sell) actions.push_back({buy, sell, 1, 1});
            }
        }
    }
    if (actions.size() == 1 && (!economic_exit || rebalance || !filled.option)) {
        if (hedge_required) portfolio_status = "hedge_priority";
        if (replacement_) portfolio_status = "replacement_quote_unavailable";
        return;
    }

    std::vector<std::vector<HedgeLegQuantity>> alternatives{base};
    alternatives.reserve(actions.size());
    for (const auto& action : std::span(actions).subspan(1)) {
        auto& alternative = alternatives.emplace_back(base);
        if (action.sell) {
            auto leg = std::ranges::find(alternative, action.sell->index, &HedgeLegQuantity::leg);
            leg->quantity -= action.sell_qty;
            if (leg->quantity == 0) alternative.erase(leg);
        }
        if (action.buy) {
            auto leg = std::ranges::find(alternative, action.buy->index, &HedgeLegQuantity::leg);
            if (leg == alternative.end()) {
                alternative.push_back({action.buy->index, action.buy_qty});
            } else {
                leg->quantity += action.buy_qty;
            }
            std::ranges::sort(alternative, {}, &HedgeLegQuantity::leg);
        }
    }
    const auto costs = ForecastPortfolioHedges(contracts, alternatives, filled.future, forecast,
        *this, entry.hedge_cost, market.full_diagnostics ? HedgeForecastDetail::Full : HedgeForecastDetail::CostsOnly);
    if (!costs.front()) {
        portfolio_status = "invalid_base_hedge_forecast";
        return;
    }
    const auto& hold = *costs.front();
    if (economic_exit && !rebalance && filled.option > 0) {
        double gamma = 0, theta = 0, option_liquidation = 0;
        for (const auto& leg : legs) {
            if (!leg.held) continue;
            gamma += leg.held * leg.pnl->gamma_pnl;
            theta += leg.held * leg.pnl->theta_pnl;
            option_liquidation += leg.held * leg.pnl->round_trip_cost;
        }
        const double unwind = entry.hedge_cost.enabled ? std::abs(filled.future) * forecast.cost_per_contract : 0;
        OptionExitPnL pnl{gamma, -theta, option_liquidation, unwind,
                         hold.initial, hold.rebalance, option_liquidation, hold.closing};
        const bool close = pnl.should_close(entry.exit_pnl_buffer);
        auto& decision = exit_decision.emplace();
        decision.instrument = "portfolio";
        decision.reason = close ? "close_pnl" : "hold_pnl";
        decision.deadline_ns = end;
        decision.remaining_seconds = forecast.holding_seconds;
        decision.pnl = pnl;
        if (close) {
            request_voluntary_close("close_pnl");
            if (can_reduce) {
                sell_all();
            } else {
                decision.reason = "blocked_smile";
            }
            return;
        }
    }

    const double buffer = rebalance ? entry.exit_pnl_buffer : 0;
    double best_pnl = buffer;
    std::size_t best = 0;
    std::optional<std::size_t> best_log;
    bool evaluated_purchase = false;
    const auto tie_order = [&](const PortfolioAction& action) {
        const auto leg_index = [&](const PortfolioLeg* leg) {
            return leg ? static_cast<std::size_t>(leg - legs.data()) : legs.size();
        };
        const auto buy = leg_index(action.buy);
        const auto sell = leg_index(action.sell);
        return std::tuple{rebalance ? action.turnover() : 0, std::min(buy, sell), std::max(buy, sell), sell};
    };
    for (std::size_t i = 1; i < actions.size(); ++i) {
        const auto& action = actions[i];
        double pnl = 0, execution = 0;
        double ask = NAN, bid = NAN;
        if (action.buy) {
            const auto& leg = *action.buy;
            ask = *leg.touch.ask;
            pnl += action.buy_qty * leg.pnl->net();
            execution += action.buy_qty * ((ask - *leg.touch.mid) * entry.OptionPointValue(leg.book->component_id) +
                                            entry.option_entry_commission);
        }
        if (action.sell) {
            const auto& leg = *action.sell;
            bid = *leg.touch.bid;
            pnl -= action.sell_qty * leg.pnl->net();
            execution += action.sell_qty * ((*leg.touch.mid - bid) * entry.OptionPointValue(leg.book->component_id) +
                                             entry.OptionExitCommission(leg.book->component_id));
        }
        const double hedge_cost = costs[i] ? costs[i]->total() : NAN;
        const double improvement = pnl - execution - (hedge_cost - hold.total());
        evaluated_purchase |= action.buy && std::isfinite(improvement);
        const bool enough = std::isfinite(improvement) && improvement > buffer;
        bool delta_ok = true;
        if (action.buy && hedge_max_residual_delta) {
            DeltaGamma next{};
            for (const auto [index, qty] : alternatives[i]) {
                const auto& c = contracts[index];
                next.delta += qty * c.futures_per_delta * c.delta;
                next.gamma += qty * c.futures_per_delta * c.gamma;
            }
            const auto hedge = DecideDeltaHedge(*this, 1, next, filled.future, forecast.tick, forecast.cost_ticks);
            delta_ok = std::abs(hedge.residual + hedge.order) <= *hedge_max_residual_delta;
        }
        const auto reason = !costs[i] ? "invalid_hedge_forecast" : !delta_ok ? "initial_delta_limit" :
                            !enough ? "below_buffer" : "outscored";
        if (market.full_diagnostics) {
            portfolio_decisions.push_back({action.buy ? action.buy->book : nullptr,
                action.sell ? action.sell->book : nullptr, action.buy_qty, action.sell_qty, ask, bid,
                forecast.holding_seconds, pnl, execution, hold.total(), hedge_cost, improvement, buffer,
                reason, replacement_ns});
        }
        if (enough && delta_ok && (improvement > best_pnl ||
            (improvement == best_pnl && tie_order(action) < tie_order(actions[best])))) {
            best = i;
            best_pnl = improvement;
            if (market.full_diagnostics) best_log = portfolio_decisions.size() - 1;
        }
    }
    if (replacement_) {
        if (!evaluated_purchase) {
            portfolio_status = "replacement_forecast_unavailable";
            return;
        }
        replacement_.reset();
    }
    if (!best) {
        portfolio_status = replacement_ns ? "replacement_no_buy" : "no_improvement";
        return;
    }
    const auto& selected = actions[best];
    portfolio_status = selected.sell ? (selected.buy ? "replacement_sell" : "sell") :
                                      (replacement_ns ? "replacement_buy" : "buy");
    if (best_log) {
        auto& row = portfolio_decisions[*best_log];
        row.result = portfolio_status;
        if (selected.sell && selected.buy) row.replacement_ns = now;
    }
    if (selected.sell) {
        const auto& leg = *selected.sell;
        portfolio_quotes_[leg.book->component_id].sold_bid = leg.book->bid_time_ns;
        if (selected.buy) replacement_ = Replacement{leg.book->component_id, leg.held, now};
        target.option_orders.push_back({leg.book, *leg.touch.mid, -selected.sell_qty, {},
                                        portfolio_status, selected.buy ? now : 0});
    } else {
        const auto& leg = *selected.buy;
        auto& state = portfolio_quotes_[leg.book->component_id];
        state.bought_ask = leg.book->ask_time_ns;
        const auto observed = observed_iv_.find(leg.book);
        state.last_iv = observed == observed_iv_.end() ? contracts[leg.index].option.vol : observed->second;
        target.option_orders.push_back({leg.book, *leg.touch.mid, selected.buy_qty,
                                         EntryHorizon{initial_holding, cutoff}, portfolio_status, replacement_ns});
    }
}

} // namespace te
