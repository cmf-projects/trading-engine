#include "app/run.hpp"
#include "strategy/gamma_scalping/option_spread.hpp"

#include "app/open.hpp"
#include "app/session_dump.hpp"
#include "consumer/orders.hpp"
#include "log/hot_log.hpp"
#include "log/log.hpp"
#include "strategy/gamma_scalping/vol_misprice.hpp"
#include "transport/bus_framing.hpp"
#include "transport/shm_queue.hpp"
#include "transport/spsc_bus.hpp"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <ctime>
#include <unordered_set>
#include <expected>
#include <limits>
#include <optional>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

namespace te {
namespace {

[[nodiscard]] bool Recv(transport::SpscBus& bus, transport::BusMsgType& type,
                        std::vector<std::uint8_t>& payload, std::chrono::milliseconds timeout) {
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    while (std::chrono::steady_clock::now() < deadline) {
        const transport::BusRecvResult result = bus.TryRecv(type, payload);
        if (result == transport::BusRecvResult::Message) {
            return true;
        }
        if (result == transport::BusRecvResult::ProtocolError) {
            return false;
        }
        bus.Wait(deadline);
    }
    return false;
}

[[nodiscard]] std::string Touch(const std::vector<Level>& levels) {
    if (levels.empty()) {
        return "-";
    }
    const Level& top = levels.front();
    return std::to_string(top.price.whole) + "+" + std::to_string(top.price.frac) + "x" +
           std::to_string(top.qty);
}

void LogBooks(std::uint64_t pop_ts, const Books& books, int trades) {
    for (const SlotBooks& slot : books.slots()) {
        for (const Book& book : slot.books) {
            LOG_INFO("tick pop_ts={} slot={} {} bid={} ask={} levels={}/{} trades={}", pop_ts,
                     slot.slot_id, book.component_id, Touch(book.bids), Touch(book.asks),
                     book.bids.size(), book.asks.size(), trades);
        }
    }
}

[[nodiscard]] int CountTrades(const transport::BusTick& tick) {
    int n = 0;
    for (const transport::BusSlotTick& slot : tick.slots) {
        n += static_cast<int>(slot.trades.size());
    }
    return n;
}

constexpr auto kBusWait = std::chrono::milliseconds(60'000);

template <typename T>
using OkOr = std::expected<T, std::string>;
using Status = OkOr<void>;

[[nodiscard]] std::unexpected<std::string> Err(std::string message) {
    LOG_ERROR("{}", message);
    return std::unexpected(std::move(message));
}

struct FeedLink {
    transport::ShmQueueMapping out_map;
    transport::ShmQueueMapping in_map;
    transport::SpscBus from_venue;
    transport::SpscBus to_venue;
    std::vector<std::uint8_t> encode_buf;
    std::vector<std::uint8_t> payload;

    FeedLink(transport::ShmQueueMapping out, transport::ShmQueueMapping in)
        : out_map(std::move(out)),
          in_map(std::move(in)),
          from_venue(out_map.get()),
          to_venue(in_map.get()) {
        encode_buf.reserve(1024);
        payload.reserve(4096);
    }
};

[[nodiscard]] OkOr<FeedLink> AttachLink(const transport::CreateAck& ack) {
    auto out_map = transport::AttachShmQueue(ack.out_queue);
    auto in_map = transport::AttachShmQueue(ack.in_queue);
    if (!out_map || !in_map) {
        return Err("attach shm failed");
    }
    return FeedLink(std::move(*out_map), std::move(*in_map));
}

[[nodiscard]] OkOr<transport::BusOpen> OpenPopulation(FeedLink& link, const Config& cfg) {
    transport::BusOpen opened = MakeOpen(cfg);
    LOG_INFO("open components={}", opened.components.size());
    transport::EncodeBusOpenInto(opened, link.encode_buf);
    if (!link.to_venue.TrySend(transport::BusMsgType::Open, link.encode_buf)) {
        return Err("Open send failed");
    }
    transport::BusMsgType type{};
    if (!Recv(link.from_venue, type, link.payload, kBusWait) || type != transport::BusMsgType::OpenAck) {
        return Err("expected OpenAck");
    }
    transport::BusOpenAck open_ack;
    if (!transport::DecodeBusOpenAck(link.payload.data(), link.payload.size(), open_ack) ||
        open_ack.status != transport::AckStatus::Ok) {
        return Err("OpenAck error: " + open_ack.message);
    }
    return opened;
}

struct OrderState {
    Position filled;
    std::unordered_map<std::uint64_t, LiveOrder> live;
    std::uint64_t next_id = 1;
    int option_expiry = 0, future_expiry = 0;
    std::optional<HedgeFutureBinding> portfolio_hedge;
    std::vector<TouchOrder> intentions;

    [[nodiscard]] Status ApplyFills(const transport::BusTick&, SessionDump&);
    [[nodiscard]] int ExpiredExposure(int active_expiry, bool option_maturity, std::uint64_t now,
                                      const MarketTime&) const;
    [[nodiscard]] Status Send(FeedLink&, FeedResult&, std::uint64_t time_ns, const MarketTime&,
                              std::uint64_t delay, bool portfolio, SessionDump&);
};

Status OrderState::ApplyFills(const transport::BusTick& tick, SessionDump& dump) {
    std::string late_fill;
    for (const transport::BusSlotTick& slot : tick.slots) {
        for (const transport::BusTrade& trade : slot.trades) {
            const auto it = live.find(trade.client_order_id);
            if (it == live.end()) {
                continue;
            }
            if (slot.slot_id != it->second.slot_id) {
                return Err("own-order report on the wrong slot for order " + std::to_string(trade.client_order_id));
            }
            const auto applied = ApplyOwnTrade(trade, it->second, filled, tick.pop_ts_ns);
            if (applied == TradeApplication::Invalid) {
                return Err("inconsistent own-order report for order " + std::to_string(trade.client_order_id));
            }
            if (applied == TradeApplication::Ignored) {
                continue;
            }
            if (trade.exec_type == transport::BusExecType::Cancel && it->second.portfolio) {
                dump.NotePortfolioCancel(slot.slot_id, tick.pop_ts_ns, trade.client_order_id, it->second);
            }
            if (trade.exec_type == transport::BusExecType::Fill) {
                LOG_INFO("fill pop_ts={} id={} {} {} qty={} leaves={} px={}+{}", tick.pop_ts_ns,
                         trade.client_order_id, trade.component_id,
                         it->second.sign > 0 ? "buy" : "sell", trade.qty, trade.leaves, trade.price.whole,
                         trade.price.frac);
                dump.NoteFill(slot.slot_id, tick.pop_ts_ns, trade.client_order_id, trade.component_id, trade.qty,
                              trade.price, it->second);
                if (it->second.last_trade_ns && tick.pop_ts_ns >= it->second.last_trade_ns) {
                    late_fill = trade.component_id;
                }
            }
            if (it->second.leaves == 0) {
                live.erase(it);
            }
        }
    }
    if (filled.option == 0 && filled.future == 0 && live.empty()) {
        filled.first_long_fill_ns.reset();
        filled.entry_horizon.reset();
        portfolio_hedge.reset();
    }
    if (!late_fill.empty()) {
        return Err("fill at or after last trading time for " + late_fill);
    }
    return {};
}

int OrderState::ExpiredExposure(int active_expiry, bool option_maturity, std::uint64_t now,
                                const MarketTime& clock) const {
    const auto passed = [&](int expiry, bool option = true) {
        return expiry > 0 && now >= clock.Expiry(expiry, option);
    };
    if (passed(active_expiry, option_maturity) && (filled.option != 0 || filled.future != 0 || !live.empty())) {
        return active_expiry;
    }
    if (passed(option_expiry) && (filled.option != 0 || std::ranges::any_of(live, [](const auto& item) {
            return item.second.option;
        }))) {
        return option_expiry;
    }
    if (passed(future_expiry, false) && (filled.future != 0 || std::ranges::any_of(live, [](const auto& item) {
            return !item.second.option;
        }))) {
        return future_expiry;
    }
    return 0;
}

Status OrderState::Send(FeedLink& link, FeedResult& result, std::uint64_t time_ns,
                        const MarketTime& clock, std::uint64_t delay, bool portfolio, SessionDump& dump) {
    if (intentions.empty()) {
        return {};
    }
    transport::BusOrderBatch batch;
    batch.orders.reserve(intentions.size());
    for (const TouchOrder& intention : intentions) {
        if (portfolio && !intention.option &&
            (!portfolio_hedge || intention.component_id != portfolio_hedge->component_id)) {
            return Err("portfolio futures order must use the episode hedge");
        }
        const auto leg = DescribeEncoded(intention.component_id, 1.0);
        if (leg && !clock.CanTrade(leg->expiry, intention.option, time_ns, delay)) {
            continue;
        }
        transport::BusOrder order;
        order.slot_id = intention.slot_id;
        order.client_order_id = next_id++;
        order.component_id = intention.component_id;
        order.side = intention.side;
        order.price = intention.price;
        order.qty = intention.qty;
        order.tif = transport::BusTimeInForce::Ioc;
        const int sign = intention.side == transport::BusSide::Buy ? 1 : -1;
        live.emplace(order.client_order_id, LiveOrder{.option = intention.option,
                                                      .sign = sign,
                                                      .leaves = order.qty,
                                                      .decision_mid = intention.decision_mid,
                                                      .decision_time_ns = time_ns,
                                                      .last_trade_ns = leg ? clock.LastTrade(leg->expiry, intention.option) : 0,
                                                      .entry_horizon = intention.entry_horizon,
                                                      .component_id = intention.component_id,
                                                      .slot_id = intention.slot_id,
                                                      .portfolio = portfolio,
                                                      .reason = intention.reason,
                                                      .replacement_ns = intention.replacement_ns});
        if (portfolio) {
            dump.NotePortfolioOrder(time_ns, order.client_order_id, intention);
        }
        (intention.option ? option_expiry : future_expiry) = leg ? leg->expiry : 0;
        LOG_INFO("order id={} {} {} qty={} px={}+{}", order.client_order_id, order.component_id,
                 sign > 0 ? "buy" : "sell", order.qty, order.price.whole, order.price.frac);
        batch.orders.push_back(std::move(order));
    }
    if (batch.orders.empty()) {
        return {};
    }
    transport::EncodeBusOrderBatchInto(batch, link.encode_buf);
    if (!link.to_venue.TrySend(transport::BusMsgType::OrderBatch, link.encode_buf)) {
        return Err("OrderBatch send failed");
    }
    transport::BusMsgType type{};
    if (!Recv(link.from_venue, type, link.payload, kBusWait) || type != transport::BusMsgType::OrdersAck) {
        return Err("expected OrdersAck");
    }
    transport::BusOrdersAck ack_orders;
    if (!transport::DecodeBusOrdersAck(link.payload.data(), link.payload.size(), ack_orders) ||
        ack_orders.status != transport::AckStatus::Ok) {
        return Err("OrdersAck error: " + ack_orders.message);
    }
    result.orders += static_cast<int>(batch.orders.size());
    return {};
}

[[nodiscard]] int ClockDay(std::uint64_t ns) {
    const std::time_t sec = static_cast<std::time_t>(ns / 1000000000ULL);
    std::tm tm{};
    gmtime_r(&sec, &tm);
    return (tm.tm_year + 1900) * 10000 + (tm.tm_mon + 1) * 100 + tm.tm_mday;
}

struct InstrumentState {
    std::vector<LegDesc> legs;
    std::unordered_set<std::string> seen;
    int last_day = 0;

    void Update(Books&, const transport::BusTick&, VolMisprice&, int day, double tick_size, bool new_books,
                bool keep_expiry, const HedgeFutureBinding* hedge);

private:
    [[nodiscard]] bool NoteInstrument(const std::string&, double tick_size);
    [[nodiscard]] bool NoteArrivals(const transport::BusTick&, double tick_size);
    [[nodiscard]] bool DropExpired(Books&, const MarketTime&, std::uint64_t now);
};

// First time this component id is a real leg. Directory names and ids already
// in `seen` are skipped. Returns true when a leg was added.
bool InstrumentState::NoteInstrument(const std::string& id, double tick_size) {
    if (id.empty() || id == "futures" || id == "options" || seen.contains(id)) {
        return false;
    }
    std::optional<LegDesc> leg = DescribeEncoded(id, tick_size);
    if (!leg) {
        return false;
    }
    legs.push_back(std::move(*leg));
    seen.insert(id);
#if CMF_HOT_LOG
    LOG_INFO("instrument arrive {}", id);
#endif
    return true;
}

bool InstrumentState::NoteArrivals(const transport::BusTick& tick, double tick_size) {
    bool changed = false;
    const std::uint32_t n_shared = std::min(tick.n_books, static_cast<std::uint32_t>(tick.books.size()));
    for (std::uint32_t i = 0; i < n_shared; ++i) {
        changed = NoteInstrument(tick.books[i].component_id, tick_size) || changed;
    }
    for (const transport::BusSlotTick& slot : tick.slots) {
        const std::uint32_t n_books = std::min(slot.n_books, static_cast<std::uint32_t>(slot.books.size()));
        for (std::uint32_t i = 0; i < n_books; ++i) {
            changed = NoteInstrument(slot.books[i].component_id, tick_size) || changed;
        }
    }
    return changed;
}

bool InstrumentState::DropExpired(Books& books, const MarketTime& clock, std::uint64_t now) {
    std::unordered_set<std::string> expired;
    for (const auto& leg : legs) {
        if (leg.expiry > 0 && now >= clock.Expiry(leg.expiry, leg.kind != LegKind::Future)) {
            expired.insert(leg.component_id);
#if CMF_HOT_LOG
            LOG_INFO("instrument drop {}", leg.component_id);
#endif
        }
    }
    if (expired.empty()) {
        return false;
    }
    books.DropMany(expired);
    for (const auto& id : expired) {
        seen.erase(id);
    }
    std::erase_if(legs, [&](const LegDesc& leg) { return expired.contains(leg.component_id); });
    return true;
}

void InstrumentState::Update(Books& books, const transport::BusTick& tick, VolMisprice& strategy,
                             int day, double tick_size, bool new_books, bool keep_expiry,
                             const HedgeFutureBinding* hedge) {
    bool changed = NoteArrivals(tick, tick_size);
    const bool past_active_expiry = strategy.expiry_date != 0 &&
                                    tick.pop_ts_ns >= strategy.clock.Expiry(strategy.expiry_date, strategy.UsesOptionExpiry());
    if ((changed || day != last_day || past_active_expiry) && !(keep_expiry && past_active_expiry)) {
        changed = DropExpired(books, strategy.clock, tick.pop_ts_ns) || changed;
    }
    last_day = day;
    if (changed || new_books) {
        for (const SlotBooks& slot : books.slots()) {
            books.Bind(slot.slot_id, legs, strategy.UsesOptionExpiry(), hedge);
        }
    }
    // RunFeed opens one slot. Its chain owns the contract currently bound to this strategy.
    if (!keep_expiry) {
        strategy.BindExpiry(books.slots().front().chain, day, tick.pop_ts_ns);
    }
}

void CollectOrders(VolMisprice& strategy, const Books& books, OrderState& orders,
                   std::uint64_t time_ns, SessionDump& dump) {
    auto& intentions = orders.intentions;
    intentions.clear();
    const auto pending = SummarizePendingOrders(orders.filled, orders.live);
    const Position& seen = pending.accounted;
    for (const SlotBooks& slot : books.slots()) {
        if (strategy.expiry_date != 0) {
            strategy.expiry = strategy.clock.Tenor(strategy.expiry_date, time_ns, strategy.UsesOptionExpiry());
        }
        Market market{slot.chain, time_ns};
        market.full_diagnostics = dump.FullDiagnostics();
        market.filled = orders.filled;
        market.accounted_position = seen;
        market.option_order_pending = pending.option;
        market.option_sell_pending = pending.option_sell;
        market.option_sell_leaves = pending.option_sell_leaves;
        market.future_order_pending = pending.future;
        const double strike_before = strategy.strike;
        const OptionRight right_before = strategy.right;
        const Target target = strategy.OnTick(market, orders.filled);
        const auto& quote = target.quote;
        const bool portfolio = strategy.entry.entry_allocation == EntryAllocation::Portfolio;
        if (market.full_diagnostics) {
            if (portfolio) dump.NotePortfolioDecision(slot.slot_id, time_ns, strategy);
            dump.NoteExit(slot.slot_id, market, seen, strategy);
            dump.NoteOptionSpreads(slot, time_ns);
            dump.NoteGamma(slot.slot_id, time_ns, strategy.GammaQuotes(market), strategy);
            if (strategy.use_svi) {
                dump.NoteSvi(slot.slot_id, time_ns, strategy);
            }
        }
        dump.NoteRisk(slot, time_ns, strategy, orders.filled, quote);
        if (strategy.strike > 0.0 &&
            (strategy.strike != strike_before || strategy.right != right_before)) {
            LOG_INFO("strategy strike={} expiry={} right={}", strategy.strike, quote.option_expiry,
                     strategy.right == OptionRight::Call ? "C" : "P");
        }
        const std::size_t from = intentions.size();
        OrdersForTarget(target, seen, market.option_order_pending ? nullptr : quote.option,
                        market.future_order_pending ? nullptr : quote.future, intentions);
        for (std::size_t i = from; i < intentions.size(); ++i) {
            TouchOrder& order = intentions[i];
            order.slot_id = slot.slot_id;
            if (order.option) {
                if (portfolio && !orders.portfolio_hedge && order.side == transport::BusSide::Buy && quote.future) {
                    const auto future = DescribeEncoded(quote.future->component_id, quote.future_tick);
                    orders.portfolio_hedge.emplace(quote.future->component_id, quote.option_expiry,
                                                   future ? future->expiry : 0);
                }
                continue;
            }
            if (quote.option && quote.option->component_id == order.component_id) {
                order.option = true;
                order.decision_mid = OptionSpreadAt(*quote.option, quote.option_tick, time_ns, strategy.svi_max_quote_age_ns)
                    .mid.value_or(NAN);
            } else if (quote.future && !quote.future->bids.empty() && !quote.future->asks.empty()) {
                const auto bid = PriceToDouble(quote.future->bids.front().price, quote.future_tick);
                const auto ask = PriceToDouble(quote.future->asks.front().price, quote.future_tick);
                if (bid && ask) {
                    order.decision_mid = 0.5 * (*bid + *ask);
                }
            }
        }
    }
}

[[nodiscard]] Status HandleTick(FeedLink& link, const transport::BusTick& tick, FeedResult& result,
                                VolMisprice& strategy, OrderState& orders, InstrumentState& instruments,
                                double tick_size, SessionDump& dump) {
#if CMF_HOT_LOG
    const auto t0 = std::chrono::steady_clock::now();
#endif
    const int trades = CountTrades(tick);
    const auto previous_books = result.books.slots().empty() ? 0 : result.books.slots().front().books.size();
    result.books.Apply(tick);
    const bool had_portfolio_hedge = orders.portfolio_hedge.has_value();
    if (Status status = orders.ApplyFills(tick, dump); !status) {
        return status;
    }
    if (result.books.slots().empty()) {
        return Err("tick has no slots");
    }
#if CMF_HOT_LOG
    const auto t1 = std::chrono::steady_clock::now();
#endif
    const int day = ClockDay(tick.pop_ts_ns);
    const bool pnl_exit = strategy.entry.exit_mode == ExitMode::HoldVsClose;
    if (pnl_exit && orders.filled.option != 0 && orders.option_expiry > 0 &&
        !strategy.clock.CanTrade(orders.option_expiry, true, tick.pop_ts_ns)) {
        return Err("last trading time passed with an open option position");
    }
    if (pnl_exit && orders.filled.future != 0 && orders.future_expiry > 0 &&
        !strategy.clock.CanTrade(orders.future_expiry, false, tick.pop_ts_ns)) {
        return Err("last trading time passed with an open futures hedge");
    }
    const bool portfolio = strategy.entry.entry_allocation == EntryAllocation::Portfolio;
    const bool keep_expiry = (pnl_exit || portfolio) && strategy.expiry_date != 0 &&
                             (orders.filled.option != 0 || orders.filled.future != 0 || !orders.live.empty());
    const int expiration_to_check = keep_expiry && !portfolio ? 0 : strategy.expiry_date;
    if (const int expired = orders.ExpiredExposure(expiration_to_check, strategy.UsesOptionExpiry(),
                                                   tick.pop_ts_ns, strategy.clock);
        expired != 0) {
        return Err("expiry " + std::to_string(expired) + " passed with open positions or unresolved IOC orders");
    }
    const bool new_books = result.books.slots().front().books.size() != previous_books;
    const auto* hedge = orders.portfolio_hedge ? &*orders.portfolio_hedge : nullptr;
    const bool hedge_released = had_portfolio_hedge && !hedge;
    instruments.Update(result.books, tick, strategy, day, tick_size, new_books || hedge_released, keep_expiry, hedge);
    result.trades += trades;
    ++result.ticks;
    if (result.ticks <= 1 || result.ticks % 5000 == 0) {
        LogBooks(tick.pop_ts_ns, result.books, trades);
    }
#if CMF_HOT_LOG
    const auto t2 = std::chrono::steady_clock::now();
    const auto t3 = t2;
#endif
    CollectOrders(strategy, result.books, orders, tick.pop_ts_ns, dump);
#if CMF_HOT_LOG
    const auto t4 = std::chrono::steady_clock::now();
#endif
    if (strategy.exit_decision && strategy.exit_decision->reason == "option_close_window_missed") {
        return Err("last executable option close was missed");
    }
    if (Status status = orders.Send(link, result, tick.pop_ts_ns, strategy.clock,
                                    strategy.ioc_timing.match_delay_ns, portfolio, dump); !status) {
        return status;
    }
    transport::EncodeBusAdvanceInto(link.encode_buf);
    if (!link.to_venue.TrySend(transport::BusMsgType::Advance, link.encode_buf)) {
        return Err("Advance send failed");
    }
#if CMF_HOT_LOG
    const auto t5 = std::chrono::steady_clock::now();
    static std::uint64_t apply_ns = 0;
    static std::uint64_t log_ns = 0;
    static std::uint64_t strat_ns = 0;
    static std::uint64_t rest_ns = 0;
    static std::uint64_t n = 0;
    static auto last = t5;
    apply_ns += static_cast<std::uint64_t>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(t1 - t0).count());
    log_ns += static_cast<std::uint64_t>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(t2 - t1).count());
    strat_ns += static_cast<std::uint64_t>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(t4 - t3).count());
    rest_ns += static_cast<std::uint64_t>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(t5 - t4).count());
    ++n;
    if (t5 - last >= std::chrono::seconds(5)) {
        std::fprintf(stderr, "hot listen apply_ms=%.0f log_ms=%.0f strategy_ms=%.0f send_ms=%.0f n=%llu\n",
                     apply_ns / 1e6, log_ns / 1e6, strat_ns / 1e6, rest_ns / 1e6,
                     static_cast<unsigned long long>(n));
        apply_ns = log_ns = strat_ns = rest_ns = n = 0;
        last = t5;
    }
#endif
    return {};
}

[[nodiscard]] Status DriveTicks(FeedLink& link, FeedResult& result, VolMisprice& strategy,
                                  double tick_size, SessionDump& dump) {
    OrderState orders;
    InstrumentState instruments;
    transport::BusTick tick;
    transport::BusMsgType type{};
    for (;;) {
        if (!Recv(link.from_venue, type, link.payload, kBusWait)) {
            return Err("recv timeout");
        }
        if (type == transport::BusMsgType::End) {
            if (!transport::DecodeBusEnd(link.payload.data(), link.payload.size())) {
                return Err("bad End");
            }
            for (const SlotBooks& slot : result.books.slots()) {
                dump.NoteBooks(slot);
            }
            const auto pending = SummarizePendingOrders(orders.filled, orders.live);
            const bool option_exposure = orders.filled.option != 0 || pending.option;
            const bool future_exposure = orders.filled.future != 0 || pending.future;
            const int future_expiry = future_exposure ? orders.future_expiry : 0;
            auto close_deadline = orders.filled.LimitCloseDeadline(
                strategy.CloseDeadline(orders.option_expiry, future_expiry));
            if (strategy.entry.entry_allocation == EntryAllocation::Portfolio) {
                for (const auto& [id, order] : orders.live) {
                    if (order.entry_horizon) {
                        close_deadline = std::min(close_deadline, order.entry_horizon->close_deadline_ns);
                    }
                }
            }
            if (strategy.entry.exit_mode == ExitMode::HoldVsClose && (option_exposure || future_exposure) &&
                tick.pop_ts_ns >= close_deadline) {
                return Err("feed ended during final trading window with an open position or unresolved IOC");
            }
            return {};
        }
        if (type == transport::BusMsgType::Error) {
            transport::BusError error;
            if (transport::DecodeBusError(link.payload.data(), link.payload.size(), error)) {
                return Err("venue error: " + error.message);
            }
            return Err("venue error");
        }
        if (type != transport::BusMsgType::Tick) {
            return Err("unexpected bus message");
        }
        if (!transport::DecodeBusTick(link.payload.data(), link.payload.size(), tick)) {
            return Err("bad Tick");
        }
        if (Status status = HandleTick(link, tick, result, strategy, orders, instruments, tick_size, dump);
            !status) {
            for (const SlotBooks& slot : result.books.slots()) {
                dump.NoteBooks(slot);
            }
            return status;
        }
    }
}

[[nodiscard]] Status FinishSession(ControlConn& conn, FeedLink& link, FeedResult& result) {
    transport::ParsedFrame ended_frame;
    if (!conn.Recv(ended_frame) || ended_frame.type != transport::ControlMsgType::SessionEnded) {
        return Err("expected SessionEnded");
    }
    transport::SessionEnded ended;
    if (!transport::DecodeSessionEnded(ended_frame.payload.data(), ended_frame.payload.size(), ended)) {
        return Err("bad SessionEnded");
    }
    transport::EncodeBusCloseInto(link.encode_buf);
    (void)link.to_venue.TrySend(transport::BusMsgType::Close, link.encode_buf);
    if (ended.status != transport::SessionEndStatus::Ok) {
        return Err("SessionEnded fatal: " + ended.message);
    }
    if (result.ticks < 1) {
        return Err("no ticks");
    }
    return {};
}

}  // namespace

FeedResult RunFeed(ControlConn& conn, const Config& cfg, const transport::CreateAck& ack) {
    FeedResult result;
    auto fail = [&](std::string message) {
        result.error = std::move(message);
        return std::move(result);
    };

    if (std::expected<void, std::string> valid = ValidateFeedConfig(cfg); !valid) {
        return fail(Err(std::move(valid.error())).error());
    }

    OkOr<FeedLink> link = AttachLink(ack);
    if (!link) {
        return fail(std::move(link.error()));
    }

    OkOr<transport::BusOpen> opened = OpenPopulation(*link, cfg);
    if (!opened) {
        return fail(std::move(opened.error()));
    }

    VolMisprice strategy;
    strategy.Reset();
    strategy.InitializeSmile(cfg.smile);
    strategy.clock.Configure(cfg.market_time);
    strategy.ioc_timing = IocTiming::ForFeed(cfg.step_ns, cfg.delta_ns);
    strategy.entry = cfg;
    strategy.edge_in = cfg.edge_in;
    strategy.edge_out = cfg.edge_out;
    strategy.qty = cfg.qty;
    strategy.position_limit = cfg.position_limit;
    strategy.allow_reduce_on_invalid_smile = cfg.allow_reduce_on_invalid_smile;
    strategy.hedge_band = cfg.hedge_band;
    strategy.hedge_cost_ticks = cfg.hedge_cost_ticks;
    strategy.hedge_multiple = cfg.hedge_multiple;
    strategy.hedge_max_residual_pct = cfg.hedge_max_residual_pct;
    strategy.hedge_max_residual_delta = cfg.hedge_max_residual_delta;
    strategy.hedge_spread_window_days = cfg.hedge_spread_window_days;
    if (cfg.hedge_spread_mode == "current") {
        strategy.hedge_spread_mode = HedgeSpreadMode::Current;
    } else if (cfg.hedge_spread_mode == "median") {
        strategy.hedge_spread_mode = HedgeSpreadMode::Median;
    } else if (cfg.hedge_spread_mode == "p90") {
        strategy.hedge_spread_mode = HedgeSpreadMode::P90;
    }
    strategy.live_hedge_band = strategy.UsesFixedHedgeBand() ? strategy.hedge_band : 0.5;
    strategy.rv_bars = cfg.rv_bars;
    strategy.q = cfg.strategy_q;
    strategy.kalman_r_floor = cfg.kalman_r_floor;
    LOG_INFO("strategy mode={} edge_in={} edge_out={} qty={} hedge_band={} q={}", cfg.strategy_mode, strategy.edge_in,
             strategy.edge_out, strategy.qty, strategy.hedge_band, strategy.q);

    const double tick_size = std::stod(cfg.tick_size);
    SessionDump dump(cfg, tick_size);
    if (Status status = dump.Begin(opened->slots.front().slot_id); !status) {
        return fail(Err(std::move(status.error())).error());
    }
    if (Status status = DriveTicks(*link, result, strategy, tick_size, dump); !status) {
        if (Status output = dump.Finish(strategy); !output) {
            LOG_ERROR("{}", output.error());
            status.error() += "; " + output.error();
        }
        return fail(std::move(status.error()));
    }
    const Status output = dump.Finish(strategy);
    if (Status status = FinishSession(conn, *link, result); !status) {
        if (!output) {
            LOG_ERROR("{}", output.error());
            status.error() += "; " + output.error();
        }
        return fail(std::move(status.error()));
    }
    if (!output) {
        return fail(Err(output.error()).error());
    }
    strategy.dynamics.Save();
    result.ok = true;
    return result;
}

}  // namespace te
