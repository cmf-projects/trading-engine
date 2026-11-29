#include "strategy/gamma_scalping/open_book.hpp"

#include "book/book.hpp"
#include "log/log.hpp"
#include "strategy/gamma_scalping/gamma_score.hpp"
#include "strategy/gamma_scalping/portfolio.hpp"

#include <algorithm>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <limits>

namespace te {
namespace {

constexpr double kQty = 1e-9;
constexpr std::uint64_t kNs = 1000000000ULL;

[[nodiscard]] bool Finite(double value) noexcept { return std::isfinite(value); }

[[nodiscard]] const char* StateName(OpenState state) noexcept {
    switch (state) {
        case OpenState::Idle:
            return "IDLE";
        case OpenState::Opening:
            return "OPENING";
        case OpenState::Hedging:
            return "HEDGING";
        case OpenState::Active:
            return "ACTIVE";
        case OpenState::Closing:
            return "CLOSING";
        case OpenState::Aborting:
            return "ABORTING";
        case OpenState::Error:
            return "ERROR";
    }
    return "ERROR";
}

[[nodiscard]] std::uint64_t Age(std::uint64_t now, std::uint64_t then) noexcept {
    return now >= then ? now - then : 0;
}

void ApplyInventory(double& qty, double& avg, double& realized, double signed_qty, double price, double multiplier) {
    if (!Finite(signed_qty) || std::abs(signed_qty) < kQty || !(multiplier > 0.0) || !Finite(price)) {
        return;
    }
    if (std::abs(qty) < kQty || qty * signed_qty > 0.0) {
        const double next = qty + signed_qty;
        avg = std::abs(next) < kQty ? 0.0 : (avg * qty + price * signed_qty) / next;
        qty = next;
        return;
    }
    const double close = std::min(std::abs(qty), std::abs(signed_qty));
    realized += close * (price - avg) * (qty > 0.0 ? 1.0 : -1.0) * multiplier;
    const double next = qty + signed_qty;
    if (std::abs(next) < kQty) {
        qty = 0;
        avg = 0;
        return;
    }
    if (qty * next < 0.0) {
        avg = price;
    }
    qty = next;
}

}  // namespace

OpenBook::OpenBook(OpenConfig config) : config_(std::move(config)) {}

double OpenBook::actual_qty(int instrument_id) const {
    const Leg* leg = Find(instrument_id);
    return leg == nullptr ? 0.0 : leg->actual;
}

double OpenBook::pending_qty(int instrument_id) const { return Pending(instrument_id, 1) + Pending(instrument_id, -1); }

double OpenBook::pending_future() const {
    double pending = 0;
    for (const Live& order : live_) {
        if (!order.option) {
            pending += static_cast<double>(order.sign) * static_cast<double>(order.leaves);
        }
    }
    return pending;
}

double OpenBook::target_qty(int instrument_id) const {
    const Leg* leg = Find(instrument_id);
    return leg == nullptr ? 0.0 : leg->spec.target_qty;
}

double OpenBook::actual_net_delta() const {
    double delta = actual_future_;
    for (const Leg& leg : legs_) {
        delta += leg.actual * leg.spec.delta_in_futures;
    }
    return delta;
}

double OpenBook::projected_net_delta() const { return actual_net_delta() + pending_future(); }

EntryBlock OpenBook::Gate(const OpenIntent& intent, std::uint64_t time_ns) const {
    if (state_ != OpenState::Idle) {
        return EntryBlock::NotIdle;
    }
    if (std::abs(actual_future_) > kQty) {
        return EntryBlock::PositionExists;
    }
    for (const Leg& leg : legs_) {
        if (leg.actual > kQty) {
            return EntryBlock::PositionExists;
        }
    }
    if (!live_.empty()) {
        return EntryBlock::PendingExists;
    }
    if (!intent.valid || intent.legs.empty()) {
        return EntryBlock::Empty;
    }
    if (!(intent.conservative_pnl > config_.min_conservative_pnl)) {
        return EntryBlock::Pnl;
    }
    if (!(intent.conservative_rv > intent.break_even_rv + config_.min_rv_margin)) {
        return EntryBlock::RvEdge;
    }
    if (!intent.risk_ok) {
        return EntryBlock::Risk;
    }
    if (!intent.forecast_fresh ||
        Age(time_ns, intent.forecast_time_ns) > static_cast<std::uint64_t>(config_.max_forecast_age_s * kNs)) {
        return EntryBlock::StaleForecast;
    }
    for (const OpenLeg& leg : intent.legs) {
        if (!(leg.target_qty > 0.0) || !(leg.ask_qty + kQty >= leg.target_qty) || !(leg.ask_price > 0.0)) {
            return EntryBlock::Liquidity;
        }
        if (Age(time_ns, leg.quote_time_ns) > static_cast<std::uint64_t>(config_.max_quote_age_s * kNs)) {
            return EntryBlock::StaleQuote;
        }
    }
    return EntryBlock::Ok;
}

bool OpenBook::TimedOut(std::uint64_t time_ns) const noexcept {
    if (!started_ || time_ns < started_ns_) {
        return false;
    }
    return time_ns - started_ns_ > static_cast<std::uint64_t>(config_.open_timeout_s * kNs);
}

OpenBook::Leg* OpenBook::Find(int instrument_id) {
    for (Leg& leg : legs_) {
        if (leg.spec.instrument_id == instrument_id) {
            return &leg;
        }
    }
    return nullptr;
}

const OpenBook::Leg* OpenBook::Find(int instrument_id) const {
    for (const Leg& leg : legs_) {
        if (leg.spec.instrument_id == instrument_id) {
            return &leg;
        }
    }
    return nullptr;
}

double OpenBook::Pending(int instrument_id, int sign) const {
    double pending = 0;
    for (const Live& order : live_) {
        if (order.option && order.instrument_id == instrument_id && order.sign == sign) {
            pending += static_cast<double>(order.leaves);
        }
    }
    return pending;
}

void OpenBook::SetState(OpenState next) {
    if (next == state_) {
        return;
    }
    LOG_INFO("open state {} -> {}", StateName(state_), StateName(next));
    state_ = next;
}

OpenCommand OpenBook::MakeOrder(int instrument_id, bool option, int sign, std::uint64_t qty, double price,
                                const std::string& component) {
    Live live;
    live.id = next_id_++;
    live.instrument_id = instrument_id;
    live.option = option;
    live.sign = sign;
    live.original = qty;
    live.leaves = qty;
    live.price = price;
    live.component_id = component;
    OpenCommand command;
    command.client_order_id = live.id;
    command.instrument_id = instrument_id;
    command.option = option;
    command.sign = sign;
    command.qty = qty;
    command.price = price;
    command.component_id = component;
    LOG_INFO("open order id={} instrument={} {} qty={} px={}", live.id, instrument_id, sign > 0 ? "buy" : "sell", qty,
             price);
    live_.push_back(std::move(live));
    return command;
}

void OpenBook::BeginAbort(AbortCause cause, std::uint64_t time_ns, OpenStep& step) {
    if (state_ == OpenState::Aborting || state_ == OpenState::Error || state_ == OpenState::Idle) {
        return;
    }
    abort_ = cause;
    LOG_INFO("open abort cause={} t={}", static_cast<int>(cause), time_ns);
    SetState(OpenState::Aborting);
    if (!config_.cancel_supported) {
        return;
    }
    for (const Live& order : live_) {
        OpenCommand cancel;
        cancel.cancel = true;
        cancel.client_order_id = order.id;
        cancel.instrument_id = order.instrument_id;
        cancel.option = order.option;
        cancel.sign = order.sign;
        cancel.qty = order.leaves;
        step.orders.push_back(cancel);
        LOG_INFO("open cancel id={}", order.id);
    }
}

void OpenBook::EmitOptions(OpenStep& step) {
    if (state_ != OpenState::Opening || !quotes_ok_ || !forecast_fresh_ || !economics_ok_ || !risk_ok_ ||
        !liquidity_ok_) {
        return;
    }
    for (const Leg& leg : legs_) {
        const double projected = leg.actual + Pending(leg.spec.instrument_id, 1) - Pending(leg.spec.instrument_id, -1);
        if (projected + kQty >= leg.spec.target_qty) {
            continue;
        }
        bool working = false;
        for (const Live& order : live_) {
            if (order.option && order.instrument_id == leg.spec.instrument_id) {
                working = true;
            }
        }
        if (working) {
            continue;
        }
        const double need = leg.spec.target_qty - projected;
        const auto qty = static_cast<std::uint64_t>(std::llround(need));
        if (qty == 0 || leg.spec.ask_qty + kQty < static_cast<double>(qty)) {
            continue;
        }
        step.orders.push_back(
            MakeOrder(leg.spec.instrument_id, true, 1, qty, leg.spec.ask_price, leg.spec.component_id));
    }
}

void OpenBook::EmitHedge(OpenStep& step) {
    if (state_ != OpenState::Opening && state_ != OpenState::Hedging && state_ != OpenState::Aborting) {
        return;
    }
    if (!quotes_ok_ || !(future_bid_ > 0.0) || !(future_ask_ > future_bid_)) {
        return;
    }
    for (const Live& order : live_) {
        if (!order.option) {
            return;
        }
    }
    const double actual = actual_net_delta();
    const double limit = state_ == OpenState::Hedging ? config_.active_delta_limit : config_.opening_delta_limit;
    if (state_ != OpenState::Aborting && std::abs(actual) <= limit) {
        return;
    }
    const HedgeClip clip = RoundFuturesHedge(projected_net_delta(), config_.lot);
    if (clip.trade == 0.0 || !Finite(clip.trade)) {
        return;
    }
    const int sign = clip.trade > 0.0 ? 1 : -1;
    const auto qty = static_cast<std::uint64_t>(std::llround(std::abs(clip.trade)));
    if (qty == 0) {
        return;
    }
    const double price = sign > 0 ? future_ask_ : future_bid_;
    step.orders.push_back(MakeOrder(-1, false, sign, qty, price, "future"));
}

void OpenBook::EmitLiquidation(OpenStep& step) {
    if (state_ != OpenState::Aborting && state_ != OpenState::Closing) {
        return;
    }
    for (const Leg& leg : legs_) {
        const double pending_sell = Pending(leg.spec.instrument_id, -1);
        const double covered = pending_sell;
        if (leg.actual <= covered + kQty) {
            continue;
        }
        const auto qty = static_cast<std::uint64_t>(std::llround(leg.actual - covered));
        if (qty == 0 || !(leg.spec.bid_price > 0.0)) {
            continue;
        }
        step.orders.push_back(MakeOrder(leg.spec.instrument_id, true, -1, qty, leg.spec.bid_price, leg.spec.component_id));
    }
}

void OpenBook::ConsiderState(std::uint64_t time_ns, OpenStep& step) {
    if (state_ == OpenState::Error || state_ == OpenState::Idle) {
        return;
    }
    if (state_ == OpenState::Active || state_ == OpenState::Closing) {
        Manage(time_ns, step);
        if (state_ != OpenState::Aborting) {
            return;
        }
    }
    if ((state_ == OpenState::Opening || state_ == OpenState::Hedging) && TimedOut(time_ns)) {
        BeginAbort(AbortCause::Timeout, time_ns, step);
    }
    if (state_ == OpenState::Opening || state_ == OpenState::Hedging) {
        if (!quotes_ok_ || !forecast_fresh_) {
            BeginAbort(AbortCause::StaleQuote, time_ns, step);
        } else if (!economics_ok_) {
            BeginAbort(AbortCause::Economics, time_ns, step);
        } else if (!liquidity_ok_) {
            BeginAbort(AbortCause::Liquidity, time_ns, step);
        } else if (!risk_ok_) {
            BeginAbort(AbortCause::Risk, time_ns, step);
        } else if (std::abs(actual_net_delta()) > config_.critical_delta_limit) {
            BeginAbort(AbortCause::Delta, time_ns, step);
        }
    }
    if (state_ == OpenState::Aborting) {
        EmitLiquidation(step);
        EmitHedge(step);
        bool flat = std::abs(actual_future_) <= kQty;
        for (const Leg& leg : legs_) {
            flat = flat && leg.actual <= kQty;
        }
        if (flat && live_.empty()) {
            if (opened_) {
                FinishTrade(time_ns);
            }
            legs_.clear();
            SetState(OpenState::Idle);
        }
        return;
    }
    bool options_done = true;
    for (const Leg& leg : legs_) {
        const double projected = leg.actual + Pending(leg.spec.instrument_id, 1);
        if (leg.actual + kQty < leg.spec.target_qty || projected + kQty < leg.spec.target_qty) {
            options_done = false;
        }
    }
    bool any_live = !live_.empty();
    if (state_ == OpenState::Opening && options_done) {
        if (!any_live && std::abs(actual_net_delta()) <= config_.active_delta_limit) {
            opened_at_ns_ = time_ns;
            opened_ = true;
            SetState(OpenState::Active);
            return;
        }
        SetState(OpenState::Hedging);
    }
    if (state_ == OpenState::Opening) {
        EmitHedge(step);
    }
    if (state_ == OpenState::Hedging) {
        EmitHedge(step);
        if (live_.empty() && std::abs(actual_net_delta()) <= config_.active_delta_limit) {
            opened_at_ns_ = time_ns;
            opened_ = true;
            SetState(OpenState::Active);
        }
    }
}

void OpenBook::Refresh(const OpenMarket& market, OpenStep& step) {
    quotes_ok_ = market.quotes_ok;
    forecast_fresh_ = market.forecast_fresh;
    economics_ok_ = market.economics_ok;
    risk_ok_ = market.risk_ok;
    liquidity_ok_ = market.liquidity_ok;
    const double marked_net = NetPnl();
    if (market.future_bid > 0.0) {
        future_bid_ = market.future_bid;
    }
    if (market.future_ask > 0.0) {
        future_ask_ = market.future_ask;
    }
    if (market.forward > 0.0) {
        seen_forward_ = market.forward;
        seen_iv_ = market.iv;
    }
    time_to_expiry_s_ = market.time_to_expiry_s;
    session_ending_ = market.session_ending;
    has_hold_ = market.has_hold;
    remaining_pnl_ = market.remaining_pnl;
    has_immediate_ = market.has_immediate;
    immediate_pnl_ = market.immediate_pnl;
    if (market.option_bid > 0.0 || market.option_ask > 0.0) {
        for (Leg& leg : legs_) {
            if (market.quote_instrument != 0 && leg.spec.instrument_id != market.quote_instrument) {
                continue;
            }
            if (market.option_bid > 0.0) {
                leg.spec.bid_price = market.option_bid;
            }
            if (market.option_ask > 0.0) {
                leg.spec.ask_price = market.option_ask;
            }
        }
    }
    if (market.realized_rv > 0.0) {
        last_rv_ = market.realized_rv;
    }
    // Explain the price move with the greeks from the previous snapshot.
    // The new greeks are installed afterwards and drive the hedge.
    Accrue(market.time_ns, marked_net);
    if (market.has_delta || market.has_greeks) {
        if (Leg* leg = Find(market.delta_instrument)) {
            if (market.has_delta) {
                leg->spec.delta_in_futures = market.delta_in_futures;
            }
            if (market.has_greeks) {
                leg->spec.gamma_in_futures = market.gamma_in_futures;
                leg->spec.vega = market.vega;
                leg->spec.vanna = market.vanna;
                leg->spec.volga = market.volga;
                leg->spec.theta = market.theta;
            }
        }
    }
    ConsiderState(market.time_ns, step);
}

OpenStep OpenBook::TryEnter(const OpenIntent& intent, std::uint64_t time_ns) {
    OpenStep step;
    step.block = Gate(intent, time_ns);
    step.state = state_;
    if (step.block != EntryBlock::Ok) {
        LOG_INFO("open skip reason={} t={}", static_cast<int>(step.block), time_ns);
        return step;
    }
    legs_.clear();
    legs_.reserve(intent.legs.size());
    for (const OpenLeg& leg : intent.legs) {
        legs_.push_back(Leg{leg, 0, 0, 0});
    }
    future_bid_ = intent.future_bid;
    future_ask_ = intent.future_ask;
    future_avg_ = 0;
    future_realized_ = 0;
    total_fees_ = 0;
    hedge_count_ = 0;
    hedge_turnover_ = 0;
    peak_pnl_ = 0;
    max_drawdown_ = 0;
    last_threshold_ = 0;
    parts_ = {};
    closed_ = {};
    have_mark_ = false;
    seen_forward_ = 0;
    seen_iv_ = 0;
    last_forward_ = 0;
    last_iv_ = 0;
    last_net_ = 0;
    last_mark_ns_ = 0;
    close_reason_ = CloseReason::None;
    signal_ = CloseReason::None;
    signal_since_ns_ = 0;
    stale_since_ns_ = 0;
    opened_at_ns_ = 0;
    opened_ = false;
    entry_expected_ = intent.expected_pnl;
    entry_conservative_ = intent.conservative_pnl;
    entry_rv_ = intent.conservative_rv;
    entry_iv_ = intent.entry_iv;
    last_iv_ = intent.entry_iv;
    started_ns_ = time_ns;
    started_ = true;
    quotes_ok_ = true;
    forecast_fresh_ = true;
    economics_ok_ = true;
    risk_ok_ = true;
    liquidity_ok_ = true;
    abort_ = AbortCause::None;
    SetState(OpenState::Opening);
    EmitOptions(step);
    step.state = state_;
    return step;
}

OpenStep OpenBook::OnMarket(const OpenMarket& market) {
    OpenStep step;
    Refresh(market, step);
    NoteMark(market.time_ns);
    step.state = state_;
    step.abort = abort_;
    step.close = close_reason_;
    return step;
}

OpenStep OpenBook::OnReport(const OpenReport& report) {
    OpenStep step;
    step.state = state_;
    if (state_ == OpenState::Idle) {
        LOG_INFO("open ignore report id={} while idle", report.order_id);
        return step;
    }
    Live* order = nullptr;
    for (Live& live : live_) {
        if (live.id == report.order_id) {
            order = &live;
        }
    }
    if (order == nullptr) {
        LOG_INFO("open ignore unknown id={}", report.order_id);
        step.state = state_;
        return step;
    }
    const std::uint64_t key = report.exec_key != 0
                                  ? report.exec_key
                                  : (static_cast<std::uint64_t>(report.kind) << 56) ^ (report.qty << 24) ^ report.leaves;
    if (std::find(order->seen.begin(), order->seen.end(), key) != order->seen.end()) {
        LOG_INFO("open duplicate id={} key={}", report.order_id, key);
        step.state = state_;
        return step;
    }
    if (report.kind == OpenReportKind::Fill) {
        if (report.qty == 0 || report.qty > order->leaves) {
            LOG_INFO("open bad fill id={} qty={} leaves={}", report.order_id, report.qty, order->leaves);
            SetState(OpenState::Error);
            step.state = state_;
            return step;
        }
        order->seen.push_back(key);
        order->filled += report.qty;
        order->leaves = report.leaves <= order->leaves - report.qty ? report.leaves : order->leaves - report.qty;
        Accrue(report.time_ns == 0 ? started_ns_ : report.time_ns, NetPnl());
        const double before_net = NetPnl();
        const double signed_qty = static_cast<double>(order->sign) * static_cast<double>(report.qty);
        if (order->option) {
            if (Leg* leg = Find(order->instrument_id)) {
                const double mult = leg->spec.multiplier > 0.0 ? leg->spec.multiplier : 1.0;
                ApplyInventory(leg->actual, leg->avg, leg->realized, signed_qty, report.price, mult);
                if (leg->actual < -kQty) {
                    SetState(OpenState::Error);
                    step.state = state_;
                    return step;
                }
                leg->fees += report.fee;
            }
        } else {
            const double mult = config_.futures_multiplier > 0.0 ? config_.futures_multiplier : 1.0;
            ApplyInventory(actual_future_, future_avg_, future_realized_, signed_qty, report.price, mult);
            hedge_count_ += 1;
            hedge_turnover_ += static_cast<double>(report.qty);
        }
        total_fees_ += report.fee;
        parts_.costs += report.fee;
        parts_.unexplained += (NetPnl() - before_net) + report.fee;
        last_net_ = NetPnl();
        if (have_mark_) {
            last_mark_ns_ = report.time_ns == 0 ? last_mark_ns_ : report.time_ns;
        }
        OpenFill done;
        done.order_id = report.order_id;
        done.instrument_id = order->instrument_id;
        done.qty = static_cast<double>(report.qty);
        done.price = report.price;
        done.fee = report.fee;
        done.time_ns = report.time_ns;
        done.sign = order->sign;
        done.option = order->option;
        fills_.push_back(done);
        NoteMark(report.time_ns == 0 ? started_ns_ : report.time_ns);
        LOG_INFO("open fill id={} qty={} leaves={} px={} fee={}", report.order_id, report.qty, order->leaves,
                 report.price, report.fee);
        if (order->leaves == 0) {
            live_.erase(std::remove_if(live_.begin(), live_.end(),
                                       [&](const Live& live) { return live.id == report.order_id; }),
                        live_.end());
        }
    } else {
        order->seen.push_back(key);
        LOG_INFO("open terminal id={} kind={}", report.order_id, static_cast<int>(report.kind));
        live_.erase(std::remove_if(live_.begin(), live_.end(),
                                   [&](const Live& live) { return live.id == report.order_id; }),
                    live_.end());
    }
    if (state_ == OpenState::Opening) {
        EmitOptions(step);
    }
    UpdatePnl();
    ConsiderState(report.time_ns == 0 ? started_ns_ : report.time_ns, step);
    step.state = state_;
    step.abort = abort_;
    step.close = close_reason_;
    return step;
}

BookPnl OpenBook::pnl() const {
    BookPnl out;
    const double fut_mult = config_.futures_multiplier > 0.0 ? config_.futures_multiplier : 1.0;
    const double fut_mid = future_bid_ > 0.0 && future_ask_ > future_bid_ ? 0.5 * (future_bid_ + future_ask_) : 0.0;
    for (const Leg& leg : legs_) {
        out.realized_option += leg.realized;
        const double mult = leg.spec.multiplier > 0.0 ? leg.spec.multiplier : 1.0;
        const double mid = leg.spec.bid_price > 0.0 && leg.spec.ask_price > leg.spec.bid_price
                               ? 0.5 * (leg.spec.bid_price + leg.spec.ask_price)
                               : leg.spec.bid_price;
        if (leg.actual > kQty && mid > 0.0) {
            out.unrealized_option += leg.actual * (mid - leg.avg) * mult;
        }
    }
    out.realized_futures = future_realized_;
    if (std::abs(actual_future_) > kQty && fut_mid > 0.0) {
        out.unrealized_futures = actual_future_ * (fut_mid - future_avg_) * fut_mult;
    }
    out.fees = total_fees_;
    out.net = out.realized_option + out.unrealized_option + out.realized_futures + out.unrealized_futures - out.fees;
    out.liquidation = LiquidationPnl();
    out.hedge_count = hedge_count_;
    out.hedge_turnover = hedge_turnover_;
    out.max_drawdown = max_drawdown_;
    return out;
}

double OpenBook::NetPnl() const { return pnl().net; }

double OpenBook::LiquidationPnl() const {
    const double fut_mult = config_.futures_multiplier > 0.0 ? config_.futures_multiplier : 1.0;
    double value = future_realized_;
    double close_qty = std::abs(actual_future_);
    if (actual_future_ > kQty && future_bid_ > 0.0) {
        value += actual_future_ * (future_bid_ - future_avg_) * fut_mult;
    } else if (actual_future_ < -kQty && future_ask_ > 0.0) {
        value += actual_future_ * (future_ask_ - future_avg_) * fut_mult;
    }
    for (const Leg& leg : legs_) {
        value += leg.realized;
        const double mult = leg.spec.multiplier > 0.0 ? leg.spec.multiplier : 1.0;
        if (leg.actual > kQty && leg.spec.bid_price > 0.0) {
            value += leg.actual * (leg.spec.bid_price - leg.avg) * mult;
            close_qty += leg.actual;
        }
    }
    value -= total_fees_;
    value -= close_qty * config_.close_fee_per_contract;
    return value;
}

double OpenBook::Threshold() const {
    if (!(config_.threshold_multiplier >= 1.0)) {
        return 0;
    }
    FuturesBook book;
    book.bid = future_bid_;
    book.ask = future_ask_;
    book.multiplier = config_.futures_multiplier > 0.0 ? config_.futures_multiplier : 1.0;
    book.fee_per_contract = config_.futures_fee_per_contract;
    book.slippage = config_.futures_slippage;
    const std::optional<FuturesTradeCost> cost = MakeFuturesTradeCost(book);
    if (!cost) {
        return 0;
    }
    const double unit = cost->unit_cost;
    double gamma = 0;
    for (const Leg& leg : legs_) {
        gamma += leg.actual * leg.spec.gamma_in_futures;
    }
    double raw = RawPortfolioDeltaThreshold(gamma, unit, config_.threshold_multiplier);
    if (!Finite(raw)) {
        return 0;
    }
    if (raw < config_.min_delta_threshold) {
        raw = config_.min_delta_threshold;
    }
    if (raw > config_.max_delta_threshold) {
        raw = config_.max_delta_threshold;
    }
    if (config_.lot.min_order > 0.0) {
        raw = std::max(raw, config_.lot.min_order * 0.5);
    }
    return raw;
}

void OpenBook::UpdatePnl() {
    const double net = NetPnl();
    if (net > peak_pnl_) {
        peak_pnl_ = net;
    }
    if (peak_pnl_ - net > max_drawdown_) {
        max_drawdown_ = peak_pnl_ - net;
    }
}

void OpenBook::Accrue(std::uint64_t time_ns, double marked_net) {
    if (!(seen_forward_ > 0.0)) {
        return;
    }
    if (!have_mark_) {
        last_forward_ = seen_forward_;
        last_iv_ = seen_iv_;
        last_mark_ns_ = time_ns;
        last_net_ = NetPnl();
        have_mark_ = true;
        return;
    }
    if (time_ns < last_mark_ns_) {
        return;
    }
    const double fut_mult = config_.futures_multiplier > 0.0 ? config_.futures_multiplier : 1.0;
    const double d_f = seen_forward_ - last_forward_;
    const double d_iv = seen_iv_ - last_iv_;
    const double dt = static_cast<double>(time_ns - last_mark_ns_) / (kSecondsPerYear * 1e9);
    const double now = NetPnl();
    const PnlParts before = parts_;
    double delta = 0;
    double gamma = 0;
    double theta = 0;
    double vega = 0;
    double vanna = 0;
    double volga = 0;
    for (const Leg& leg : legs_) {
        delta += leg.actual * leg.spec.delta_in_futures * fut_mult;
        gamma += leg.actual * leg.spec.gamma_in_futures * fut_mult;
        theta += leg.actual * leg.spec.theta;
        vega += leg.actual * leg.spec.vega;
        vanna += leg.actual * leg.spec.vanna;
        volga += leg.actual * leg.spec.volga;
    }
    parts_.delta += delta * d_f;
    parts_.gamma += 0.5 * gamma * d_f * d_f;
    parts_.theta += theta * dt;
    parts_.vega += vega * d_iv;
    parts_.vanna += vanna * d_f * d_iv;
    parts_.volga += 0.5 * volga * d_iv * d_iv;
    parts_.futures += actual_future_ * fut_mult * d_f;
    last_forward_ = seen_forward_;
    last_iv_ = seen_iv_;
    last_mark_ns_ = time_ns;
    last_net_ = now;
    UpdatePnl();
    const double explained = (parts_.delta - before.delta) + (parts_.gamma - before.gamma) + (parts_.theta - before.theta) +
                             (parts_.vega - before.vega) + (parts_.vanna - before.vanna) + (parts_.volga - before.volga) +
                             (parts_.futures - before.futures) - (parts_.costs - before.costs);
    parts_.unexplained += (now - marked_net) - explained;
}

void OpenBook::NoteSignal(CloseReason reason, bool critical, std::uint64_t time_ns, OpenStep& step) {
    if (reason == CloseReason::None) {
        signal_ = CloseReason::None;
        return;
    }
    const std::uint64_t wait = static_cast<std::uint64_t>(config_.confirm_s * kNs);
    if (!critical && wait > 0) {
        if (signal_ != reason) {
            signal_ = reason;
            signal_since_ns_ = time_ns;
            return;
        }
        if (time_ns < signal_since_ns_ || time_ns - signal_since_ns_ < wait) {
            return;
        }
    }
    LOG_INFO("open exit reason={} t={}", static_cast<int>(reason), time_ns);
    if (critical && (reason == CloseReason::Risk || reason == CloseReason::Delta || reason == CloseReason::StaleData)) {
        BeginAbort(reason == CloseReason::Risk ? AbortCause::Risk
                   : reason == CloseReason::Delta ? AbortCause::Delta
                                                  : AbortCause::StaleQuote,
                   time_ns, step);
        close_reason_ = reason;
        return;
    }
    BeginClose(reason, time_ns, step);
}

void OpenBook::BeginClose(CloseReason reason, std::uint64_t time_ns, OpenStep& step) {
    if (state_ != OpenState::Active) {
        return;
    }
    close_reason_ = reason;
    LOG_INFO("open close reason={} t={}", static_cast<int>(reason), time_ns);
    SetState(OpenState::Closing);
    if (!config_.cancel_supported) {
        return;
    }
    for (const Live& order : live_) {
        if (!order.option || order.sign < 0) {
            continue;
        }
        OpenCommand cancel;
        cancel.cancel = true;
        cancel.client_order_id = order.id;
        cancel.instrument_id = order.instrument_id;
        cancel.option = true;
        cancel.sign = order.sign;
        cancel.qty = order.leaves;
        step.orders.push_back(cancel);
        LOG_INFO("open cancel buy id={}", order.id);
    }
}

void OpenBook::FinishTrade(std::uint64_t time_ns) {
    closed_ = {};
    closed_.set = true;
    closed_.open_ns = opened_at_ns_;
    closed_.close_ns = time_ns;
    if (time_ns >= opened_at_ns_) {
        closed_.hold_s = static_cast<double>(time_ns - opened_at_ns_) / 1e9;
    }
    closed_.entry_expected_pnl = entry_expected_;
    closed_.entry_conservative_pnl = entry_conservative_;
    closed_.net_pnl = NetPnl();
    closed_.forecast_rv = entry_rv_;
    closed_.realized_rv = last_rv_;
    closed_.iv_change = have_mark_ ? last_iv_ - entry_iv_ : 0.0;
    closed_.hedge_count = hedge_count_;
    closed_.hedge_turnover = hedge_turnover_;
    closed_.fees = total_fees_;
    closed_.max_drawdown = max_drawdown_;
    closed_.reason = close_reason_;
    closed_.parts = parts_;
    for (const Leg& leg : legs_) {
        closed_.instruments.push_back(leg.spec.instrument_id);
        closed_.quantities.push_back(leg.spec.target_qty);
    }
    WriteFillDump();
}

void OpenBook::NoteMark(std::uint64_t time_ns) {
    if (config_.fill_dump.empty()) {
        return;
    }
    const BookPnl now = pnl();
    marks_.push_back(PnlMark{time_ns, now.realized_option + now.realized_futures - now.fees, now.net});
}

void OpenBook::WriteFillDump() const {
    if (config_.fill_dump.empty()) {
        return;
    }
    const bool as_file = config_.fill_dump.ends_with(".tsv") || config_.fill_dump.ends_with(".txt") ||
                         config_.fill_dump.ends_with(".csv");
    std::string trades_path = config_.fill_dump;
    std::string summary_path;
    if (!as_file) {
        std::error_code error;
        std::filesystem::create_directories(config_.fill_dump, error);
        if (error) {
            return;
        }
        const std::string mode = config_.run_mode.empty() ? "book" : config_.run_mode;
        trades_path = config_.fill_dump + "/trades_" + mode + ".tsv";
        summary_path = config_.fill_dump + "/summary_" + mode + ".txt";
    }
    std::ofstream out(trades_path, std::ios::trunc);
    if (!out) {
        return;
    }
    out.precision(std::numeric_limits<double>::max_digits10);
    out << "mode\t" << (config_.run_mode.empty() ? "book" : config_.run_mode) << "\n";
    out << "kind\ttime_ns\tinstrument\tsign\tqty\tprice\tfee\trealized\tnet\n";
    for (const PnlMark& mark : marks_) {
        out << "mark\t" << mark.time_ns << "\t0\t0\t0\t0\t0\t" << mark.realized << "\t" << mark.net << "\n";
    }
    for (const OpenFill& fill : fills_) {
        double realized = 0;
        double net = 0;
        bool marked = false;
        for (const PnlMark& mark : marks_) {
            if (mark.time_ns == fill.time_ns) {
                realized = mark.realized;
                net = mark.net;
                marked = true;
            }
        }
        out << "fill\t" << fill.time_ns << "\t" << fill.instrument_id << "\t" << fill.sign << "\t" << fill.qty << "\t"
            << fill.price << "\t" << fill.fee << "\t";
        if (marked) {
            out << realized << "\t" << net;
        }
        out << "\n";
    }
    if (summary_path.empty() || !out) {
        return;
    }
    const BookPnl now = pnl();
    double first = 0;
    double last = 0;
    if (!fills_.empty()) {
        first = static_cast<double>(fills_.front().time_ns);
        last = static_cast<double>(fills_.back().time_ns);
    }
    const double span_s = (last - first) / 1e9;
    std::ofstream summary(summary_path, std::ios::trunc);
    if (!summary) {
        return;
    }
    summary << "mode " << (config_.run_mode.empty() ? "book" : config_.run_mode) << "\n";
    summary << "fills " << fills_.size() << "\n";
    summary << "realized_pnl " << (now.realized_option + now.realized_futures - now.fees) << "\n";
    summary << "net " << now.net << "\n";
    if (fills_.size() >= 2 && span_s > 0.0) {
        summary << "mean_gap_s " << span_s / static_cast<double>(fills_.size() - 1) << "\n";
    } else {
        summary << "mean_gap_s -\n";
    }
}

void OpenBook::EmitDynamicHedge(OpenStep& step, bool flatten) {
    if (!flatten && !(config_.threshold_multiplier >= 1.0)) {
        return;
    }
    if (!quotes_ok_ || !(future_bid_ > 0.0) || !(future_ask_ > future_bid_)) {
        return;
    }
    const double actual = actual_net_delta();
    if (config_.cancel_supported && std::abs(actual) > config_.critical_delta_limit) {
        for (const Live& order : live_) {
            if (order.option) {
                continue;
            }
            const bool helps = (actual > 0.0 && order.sign < 0) || (actual < 0.0 && order.sign > 0);
            if (helps) {
                continue;
            }
            OpenCommand cancel;
            cancel.cancel = true;
            cancel.client_order_id = order.id;
            cancel.instrument_id = order.instrument_id;
            cancel.option = false;
            cancel.qty = order.leaves;
            step.orders.push_back(cancel);
            LOG_INFO("open rehedge cancel id={} actual={}", order.id, actual);
            return;
        }
    }
    for (const Live& order : live_) {
        if (!order.option) {
            return;
        }
    }
    const double projected = projected_net_delta();
    const double threshold = flatten ? 0.0 : Threshold();
    last_threshold_ = threshold;
    if (!flatten && std::abs(projected) < threshold) {
        return;
    }
    const HedgeClip clip = RoundFuturesHedge(projected, config_.lot);
    if (clip.trade == 0.0 || !Finite(clip.trade) || std::abs(clip.residual) + 1e-9 >= std::abs(projected)) {
        return;
    }
    const int sign = clip.trade > 0.0 ? 1 : -1;
    const auto qty = static_cast<std::uint64_t>(std::llround(std::abs(clip.trade)));
    if (qty == 0) {
        return;
    }
    LOG_INFO("open hedge projected={} threshold={} qty={}", projected, threshold, qty);
    step.orders.push_back(MakeOrder(-1, false, sign, qty, sign > 0 ? future_ask_ : future_bid_, "future"));
}

void OpenBook::Manage(std::uint64_t time_ns, OpenStep& step) {
    Accrue(time_ns, NetPnl());
    UpdatePnl();
    if (!quotes_ok_) {
        if (stale_since_ns_ == 0) {
            stale_since_ns_ = time_ns;
        }
    } else {
        stale_since_ns_ = 0;
    }
    if (state_ == OpenState::Active) {
        const double stale_s = stale_since_ns_ == 0 || time_ns < stale_since_ns_
                                   ? 0.0
                                   : static_cast<double>(time_ns - stale_since_ns_) / 1e9;
        if (config_.exit_risk && !risk_ok_) {
            NoteSignal(CloseReason::Risk, true, time_ns, step);
        } else if (config_.exit_stale && stale_s > config_.max_stale_s) {
            NoteSignal(CloseReason::StaleData, true, time_ns, step);
        } else if (std::abs(actual_net_delta()) > config_.critical_delta_limit) {
            NoteSignal(CloseReason::Delta, true, time_ns, step);
        } else if (config_.exit_expiry && time_to_expiry_s_ < config_.min_time_to_expiry_s) {
            NoteSignal(CloseReason::Expiry, true, time_ns, step);
        } else if (config_.exit_session && !config_.allow_overnight && session_ending_) {
            NoteSignal(CloseReason::Session, true, time_ns, step);
        } else {
            CloseReason economic = CloseReason::None;
            const BookPnl now = pnl();
            if (config_.exit_horizon && opened_at_ns_ > 0 && time_ns >= opened_at_ns_ &&
                time_ns - opened_at_ns_ >= static_cast<std::uint64_t>(config_.horizon_s * kNs)) {
                economic = CloseReason::Horizon;
            } else if (config_.exit_remaining && has_hold_) {
                const double immediate = has_immediate_ ? immediate_pnl_ : now.liquidation;
                if (remaining_pnl_ - immediate < config_.min_remaining_edge) {
                    economic = CloseReason::Remaining;
                }
            } else if (config_.exit_stop && now.net <= -config_.stop_loss) {
                economic = CloseReason::StopLoss;
            } else if (config_.exit_take && now.net >= config_.take_profit) {
                economic = CloseReason::TakeProfit;
            } else if (config_.exit_drawdown && max_drawdown_ >= config_.max_drawdown && config_.max_drawdown > 0.0) {
                economic = CloseReason::Drawdown;
            }
            NoteSignal(economic, false, time_ns, step);
        }
    }
    if (state_ == OpenState::Closing) {
        EmitLiquidation(step);
        bool options_open = false;
        for (const Leg& leg : legs_) {
            options_open = options_open || leg.actual > kQty;
        }
        EmitDynamicHedge(step, !options_open);
        bool flat = std::abs(actual_future_) <= kQty;
        for (const Leg& leg : legs_) {
            flat = flat && leg.actual <= kQty;
        }
        if (flat && live_.empty()) {
            FinishTrade(time_ns);
            legs_.clear();
            SetState(OpenState::Idle);
        }
        return;
    }
    if (state_ == OpenState::Active) {
        EmitDynamicHedge(step, false);
    }
}

OpenStep OpenBook::OnVenueTrade(const transport::BusTrade& trade, std::uint64_t time_ns, double tick_size, double fee) {
    OpenReport report;
    report.order_id = trade.client_order_id;
    report.kind = trade.exec_type == transport::BusExecType::Cancel ? OpenReportKind::Cancel : OpenReportKind::Fill;
    report.qty = trade.qty;
    report.leaves = trade.leaves;
    report.fee = fee;
    report.time_ns = time_ns;
    if (const std::optional<double> price = PriceToDouble(trade.price, tick_size)) {
        report.price = *price;
    }
    if (trade.exec_type != transport::BusExecType::Fill && trade.exec_type != transport::BusExecType::Cancel) {
        OpenStep step;
        step.state = state_;
        return step;
    }
    return OnReport(report);
}

}  // namespace te
