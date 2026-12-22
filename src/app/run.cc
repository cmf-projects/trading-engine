#include "app/run.hpp"
#include "strategy/gamma_scalping/option_spread.hpp"

#include "app/open.hpp"
#include "app/estimator_feed.hpp"
#include "app/session_dump.hpp"
#include "app/slot_checkpoint.hpp"
#include "consumer/orders.hpp"
#include "log/hot_log.hpp"
#include "log/log.hpp"
#include "parallel/worker_team.hpp"
#include "strategy/gamma_scalping/vol_misprice.hpp"
#include "transport/bus_framing.hpp"
#include "transport/shm_queue.hpp"
#include "transport/spsc_bus.hpp"

#ifdef __linux__
#include <sched.h>
#endif

#include <algorithm>
#include <atomic>
#include <limits>
#include <exception>
#include <thread>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <ctime>
#include <unordered_set>
#include <expected>
#include <map>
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

template <class Action>
Status Attempt(Action&& action) {
    try {
        return action();
    } catch (const std::exception& error) {
        return std::unexpected(error.what());
    }
}

struct FeedLink {
    transport::ShmQueueMapping out_map;
    transport::ShmQueueMapping in_map;
    transport::SpscBus from_venue;
    transport::SpscBus to_venue;
    std::vector<std::uint8_t> encode_buf;
    std::vector<std::uint8_t> payload;

    bool slot_observations = false;
    bool source_timestamps = false;
    bool market_eof = false;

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
    FeedLink link(std::move(*out_map), std::move(*in_map));
    link.source_timestamps = ack.message == transport::kSourceTimestamps;
    link.slot_observations = link.source_timestamps || ack.message == transport::kSlotObservations;
    if (!link.source_timestamps) {
        LOG_WARN("source_timestamps inactive, quote age uses delivery time");
    }
    return link;
}

[[nodiscard]] OkOr<transport::BusOpenAck> OpenPopulation(FeedLink& link, const PopulationConfig& cfg) {
    transport::BusOpen opened = MakeOpen(cfg);
    opened.slot_observations = link.slot_observations;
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
    if (open_ack.population_id != opened.population_id || open_ack.n_slots != opened.slots.size()) {
        return Err("OpenAck population_id or n_slots does not match Open");
    }
    return open_ack;
}

struct OrderState {
    Position filled;
    std::unordered_map<std::uint64_t, LiveOrder> live;
    std::uint64_t next_id = 1;
    int option_expiry = 0, future_expiry = 0;
    std::optional<HedgeFutureBinding> portfolio_hedge;
    std::vector<TouchOrder> intentions;

    [[nodiscard]] Status ApplyFills(const transport::BusSlotTick&, std::uint64_t now, SessionDump&);
    [[nodiscard]] int ExpiredExposure(int active_expiry, bool option_maturity, std::uint64_t now,
                                      const MarketTime&) const;
    [[nodiscard]] Status AppendOrders(transport::BusOrderBatch&, std::uint64_t time_ns, const MarketTime&,
                              std::uint64_t delay, bool portfolio, SessionDump&);
};

Status OrderState::ApplyFills(const transport::BusSlotTick& slot, std::uint64_t now, SessionDump& dump) {
    std::string late_fill;
    for (const transport::BusTrade& trade : slot.trades) {
        const auto it = live.find(trade.client_order_id);
        if (it == live.end()) {
            continue;
        }
        if (slot.slot_id != it->second.slot_id) {
            return Err("own-order report on the wrong slot for order " + std::to_string(trade.client_order_id));
        }
        const auto applied = ApplyOwnTrade(trade, it->second, filled, now);
        if (applied == TradeApplication::Invalid) {
            return Err("inconsistent own-order report for order " + std::to_string(trade.client_order_id));
        }
        if (applied == TradeApplication::Ignored) {
            continue;
        }
        if (trade.exec_type == transport::BusExecType::Cancel && it->second.portfolio) {
            dump.NotePortfolioCancel(slot.slot_id, now, trade.client_order_id, it->second);
        }
        if (trade.exec_type == transport::BusExecType::Fill) {
            LOG_INFO("fill pop_ts={} slot={} id={} {} {} qty={} leaves={} px={}+{}", now, slot.slot_id,
                     trade.client_order_id, trade.component_id,
                     it->second.sign > 0 ? "buy" : "sell", trade.qty, trade.leaves, trade.price.whole,
                     trade.price.frac);
            dump.NoteFill(slot.slot_id, now, trade.client_order_id, trade.component_id, trade.qty,
                          trade.price, it->second);
            if (it->second.last_trade_ns && now >= it->second.last_trade_ns) {
                late_fill = trade.component_id;
            }
        }
        if (it->second.leaves == 0) {
            live.erase(it);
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

Status OrderState::AppendOrders(transport::BusOrderBatch& batch, std::uint64_t time_ns,
                        const MarketTime& clock, std::uint64_t delay, bool portfolio, SessionDump& dump) {
    for (const TouchOrder& intention : intentions) {
        if (portfolio && !intention.option &&
            (!portfolio_hedge || intention.component_id != portfolio_hedge->component_id)) {
            return Err("portfolio futures order must use the episode hedge");
        }
        const auto leg = DescribeEncoded(intention.component_id, 1.0);
        if (!clock.CanTrade(leg ? leg->expiry : 0, intention.option, time_ns, delay)) {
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
        LOG_INFO("order slot={} id={} {} {} qty={} px={}+{}", order.slot_id, order.client_order_id, order.component_id,
                 sign > 0 ? "buy" : "sell", order.qty, order.price.whole, order.price.frac);
        batch.orders.push_back(std::move(order));
    }
    return {};
}

Status SendOrders(FeedLink& link, const transport::BusOrderBatch& batch, FeedResult& result) {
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
    link.market_eof = ack_orders.message == transport::kMarketEofMessage;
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
    int last_day = 0;

    void Update(SlotBooks&, VolMisprice&, std::uint64_t now, int day,
                double tick_size, bool hedge_released, bool keep_expiry, const HedgeFutureBinding* hedge);

private:
    std::size_t known_books = 0;
    void NoteInstrument(const std::string&, double tick_size);
    [[nodiscard]] bool DropExpired(SlotBooks&, const MarketTime&, std::uint64_t now);
};

// Only newly appended book shells reach this function.
void InstrumentState::NoteInstrument(const std::string& id, double tick_size) {
    if (id.empty() || id == "futures" || id == "options") {
        return;
    }
    std::optional<LegDesc> leg = DescribeEncoded(id, tick_size);
    if (!leg) {
        return;
    }
    legs.push_back(std::move(*leg));
#if CMF_HOT_LOG
    LOG_INFO("instrument arrive {}", id);
#endif
}

bool InstrumentState::DropExpired(SlotBooks& slot, const MarketTime& clock, std::uint64_t now) {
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
    slot.DropMany(expired);
    std::erase_if(legs, [&](const LegDesc& leg) { return expired.contains(leg.component_id); });
    return true;
}

void InstrumentState::Update(SlotBooks& slot, VolMisprice& strategy,
                             std::uint64_t now, int day, double tick_size, bool hedge_released,
                             bool keep_expiry, const HedgeFutureBinding* hedge) {
    // Apply appends each newly visible book once. Expiry removals happen only below.
    const bool new_books = slot.books.size() != known_books;
    for (std::size_t i = known_books; i < slot.books.size(); ++i) {
        NoteInstrument(slot.books[i].component_id, tick_size);
    }
    const bool past_active_expiry = strategy.expiry_date != 0 &&
                                    now >= strategy.clock.Expiry(strategy.expiry_date, strategy.UsesOptionExpiry());
    bool dropped = false;
    if ((new_books || day != last_day || past_active_expiry) && !(keep_expiry && past_active_expiry)) {
        dropped = DropExpired(slot, strategy.clock, now);
    }
    last_day = day;
    known_books = slot.books.size();
    if (new_books || dropped || hedge_released) {
        slot.chain = slot.BoundChain(legs, strategy.UsesOptionExpiry(), hedge);
    }
    if (!keep_expiry) strategy.BindExpiry(slot.chain, day, now);
}

void CollectOrders(VolMisprice& strategy, const SlotBooks& slot, OrderState& orders,
                   std::uint64_t time_ns, SessionDump& dump, const WorkerTeam* forecast_workers) {
    auto& intentions = orders.intentions;
    intentions.clear();
    const auto pending = SummarizePendingOrders(orders.filled, orders.live);
    const Position& seen = pending.accounted;
    if (strategy.expiry_date != 0) {
        strategy.expiry = strategy.clock.Tenor(strategy.expiry_date, time_ns, strategy.UsesOptionExpiry());
    }
    Market market{slot.chain, time_ns};
    market.workers = forecast_workers;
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
        dump.NoteExit(slot, market, seen, strategy);
        dump.NoteOptionSpreads(slot, time_ns);
        dump.NoteGamma(slot.slot_id, time_ns, strategy.GammaQuotes(market), strategy);
        if (strategy.use_svi) {
            dump.NoteSvi(slot.slot_id, time_ns, strategy);
        }
    } else if (strategy.entry.portfolio_adaptive_exit && strategy.exit_decision && strategy.exit_decision->pnl) {
        dump.NoteExit(slot, market, seen, strategy);
    }
    dump.NoteRisk(slot, time_ns, strategy, orders.filled, quote);
    if (strategy.strike > 0.0 &&
        (strategy.strike != strike_before || strategy.right != right_before)) {
        LOG_INFO("strategy strike={} expiry={} right={}", strategy.strike, quote.option_expiry,
                 strategy.right == OptionRight::Call ? "C" : "P");
    }
    OrdersForTarget(target, seen, market.option_order_pending ? nullptr : quote.option,
                    market.future_order_pending ? nullptr : quote.future, intentions);
    for (TouchOrder& order : intentions) {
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

struct SlotRuntime {
    explicit SlotRuntime(const Config& cfg)
        : tick_size(std::stod(cfg.tick_size)), dump(cfg, tick_size), checkpoint(cfg),
          estimator_only(cfg.run_task == "estimator") {}
    double tick_size;
    SessionDump dump;
    EstimatorFeed estimator;
    SlotCheckpoint checkpoint;
    std::uint64_t last_observation_ns = 0;
    bool repeated_boundary = false;
    bool estimator_only = false;
    VolMisprice strategy;
    OrderState orders;
    InstrumentState instruments;
    SlotBooks* books = nullptr;
    transport::BusOrderBatch batch;
    Status decision;
    const transport::BusSlotTick* frame = nullptr;
    bool hedge_released = false;
    bool dump_open = false;
    bool configured = false;
    std::string error;
};

using Slots = std::map<std::uint32_t, SlotRuntime>;

Status Decide(SlotRuntime& state, std::uint64_t now, int day, bool market_eof,
              const WorkerTeam* forecast_workers) {
    state.last_observation_ns = now;
    auto& slot = *state.books;
    if (std::exchange(state.repeated_boundary, false)) return {};
    if (auto status = state.estimator.OnTick(slot, now); !status) return status;
    if (state.estimator_only) return {};
    auto& strategy = state.strategy;
    auto& orders = state.orders;
    const bool pnl_exit = strategy.entry.exit_mode == ExitMode::HoldVsClose;
    if (pnl_exit && orders.filled.option != 0 && orders.option_expiry > 0 &&
        !strategy.clock.BeforeLastTrade(orders.option_expiry, true, now)) {
        return Err("last trading time passed with an open option position");
    }
    if (pnl_exit && orders.filled.future != 0 && orders.future_expiry > 0 &&
        !strategy.clock.BeforeLastTrade(orders.future_expiry, false, now)) {
        return Err("last trading time passed with an open futures hedge");
    }
    const bool portfolio = strategy.entry.entry_allocation == EntryAllocation::Portfolio;
    const bool keep_expiry = (pnl_exit || portfolio) && strategy.expiry_date != 0 &&
                             (orders.filled.option != 0 || orders.filled.future != 0 || !orders.live.empty());
    const int expiration_to_check = keep_expiry && !portfolio ? 0 : strategy.expiry_date;
    if (const int expired = orders.ExpiredExposure(expiration_to_check, strategy.UsesOptionExpiry(),
                                                   now, strategy.clock);
        expired != 0) {
        return Err("expiry " + std::to_string(expired) + " passed with open positions or unresolved IOC orders");
    }
    // During the drain, retain expiry checks but do not create new orders.
    if (market_eof) return {};
    const auto* hedge = orders.portfolio_hedge ? &*orders.portfolio_hedge : nullptr;
    state.instruments.Update(slot, strategy, now, day, state.tick_size,
                             std::exchange(state.hedge_released, false), keep_expiry, hedge);
    CollectOrders(strategy, slot, orders, now, state.dump, forecast_workers);
    if (strategy.exit_decision && strategy.exit_decision->reason == "option_close_window_missed") {
        return Err("last executable option close was missed");
    }
    return orders.AppendOrders(state.batch, now, strategy.clock, strategy.ioc_timing.match_delay_ns, portfolio, state.dump);
}

unsigned AvailableCpus() noexcept {
#ifdef __linux__
    cpu_set_t mask;
    if (sched_getaffinity(0, sizeof(mask), &mask) == 0) {
        const int available = CPU_COUNT(&mask);
        if (available > 0) return static_cast<unsigned>(available);
    }
#endif
    return std::max(1u, std::thread::hardware_concurrency());
}

int WorkerLimit(const Slots& slots, std::uint32_t requested) {
    const auto cpus = AvailableCpus();
    const bool forecasts = std::ranges::any_of(slots, [](const auto& item) {
        const auto& entry = item.second.strategy.entry;
        return entry.entry_mode == EntryMode::ExpectedPnl && entry.hedge_cost.enabled;
    });
    // With candidate work a single slot can use all available CPUs. Preserve
    // explicit per-slot concurrency when more slots than CPUs were requested.
    const auto limit = forecasts ? std::max<std::size_t>(slots.size(), cpus) : slots.size();
    return static_cast<int>(std::min<std::size_t>({limit, requested ? requested : cpus,
                                                  std::numeric_limits<int>::max()}));
}

class SlotDecisions {
public:
    SlotDecisions(Slots& slots, const WorkerTeam& workers) : workers_(workers) {
        ordered_.reserve(slots.size());
        for (auto& [id, state] : slots) ordered_.push_back(&state);
        LOG_INFO("strategy pool slots={} workers={}", ordered_.size(), workers_.Size());
    }

    Status Run(std::uint64_t now, bool market_eof) {
        const int day = ClockDay(now);
        std::atomic<std::size_t> remaining_slots{ordered_.size()};
        workers_.ForEach(ordered_.size(), [&](std::size_t i) {
            auto& slot = *ordered_[i];
            try {
                slot.batch.orders.clear();
                // Prefer queued slots over regenerating Monte Carlo paths in
                // separate blocks. Expose candidate tasks in the last wave.
                const bool last_wave = remaining_slots.load(std::memory_order_relaxed) <= workers_.Size();
                if (slot.frame->observe) {
                    slot.decision = Decide(slot, now, day, market_eof, last_wave ? &workers_ : nullptr);
                }
            } catch (const std::exception& e) {
                slot.decision = std::unexpected(e.what());
            } catch (...) {
                slot.decision = std::unexpected("unknown strategy exception");
            }
            remaining_slots.fetch_sub(1, std::memory_order_relaxed);
        });
        for (auto* slot : ordered_) {
            if (!slot->decision) return Err("slot " + std::to_string(slot->books->slot_id) + ": " + slot->decision.error());
        }
        return {};
    }

    const transport::BusOrderBatch& Orders() {
        if (ordered_.size() == 1) return ordered_.front()->batch;
        merged_.orders.clear();
        std::size_t count = 0;
        for (const auto* slot : ordered_) count += slot->batch.orders.size();
        if (count == 0) return merged_;
        merged_.orders.reserve(count);
        for (auto* slot : ordered_) {
            for (auto& order : slot->batch.orders) merged_.orders.push_back(std::move(order));
        }
        return merged_;
    }

private:
    const WorkerTeam& workers_;
    std::vector<SlotRuntime*> ordered_;
    transport::BusOrderBatch merged_;
};

Status MatchTickSlots(Slots& slots, const transport::BusTick& tick) {
    for (auto& [id, state] : slots) state.frame = nullptr;
    for (const auto& frame : tick.slots) {
        auto it = slots.find(frame.slot_id);
        if (it == slots.end()) return Err("unexpected slot " + std::to_string(frame.slot_id));
        if (it->second.frame) return Err("duplicate slot " + std::to_string(frame.slot_id));
        it->second.frame = &frame;
    }
    for (const auto& [id, state] : slots) {
        if (!state.frame) return Err("missing slot " + std::to_string(id));
    }
    return {};
}

Status HandleTick(FeedLink& link, const transport::BusTick& tick, FeedResult& result, Slots& slots,
                  SlotDecisions& decisions) {
#if CMF_HOT_LOG
    const auto t0 = std::chrono::steady_clock::now();
#endif
    if (auto status = MatchTickSlots(slots, tick); !status) return status;
    std::vector<std::uint32_t> repeated;
    for (auto& [id, state] : slots) {
        if (!state.checkpoint.NeedsCheck()) continue;
        state.repeated_boundary = state.checkpoint.CheckFrame(result.books.At(id), tick, *state.frame);
        if (state.repeated_boundary) repeated.push_back(id);
    }
    result.books.Apply(tick, repeated);
    if (result.ticks == 0) {
        // The slot set is fixed after this first validated frame. Individual
        // book vectors can grow while their owning SlotBooks stay in place.
        for (auto& [id, state] : slots) state.books = &result.books.At(id);
    }
    const int trades = CountTrades(tick);
    result.trades += trades;
    ++result.ticks;
    // Confirm all executions on this tick before making a new decision in any slot.
    std::string fill_error;
    for (auto& [id, state] : slots) {
        const bool had_hedge = state.orders.portfolio_hedge.has_value();
        const auto status = Attempt([&] {
            return state.orders.ApplyFills(*state.frame, tick.pop_ts_ns, state.dump);
        });
        if (!status && fill_error.empty()) {
            fill_error = "slot " + std::to_string(id) + ": " + status.error();
        }
        // Expiry can cancel the last live order on another slot's arrival tick.
        if (had_hedge && !state.orders.portfolio_hedge) state.hedge_released = true;
    }
    if (!fill_error.empty()) return Err(std::move(fill_error));
#if CMF_HOT_LOG
    const auto t1 = std::chrono::steady_clock::now();
#endif
    if (result.ticks == 1 || result.ticks % 5000 == 0) LogBooks(tick.pop_ts_ns, result.books, trades);
#if CMF_HOT_LOG
    const auto t2 = std::chrono::steady_clock::now();
    const auto t3 = t2;
#endif
    // A final common tick without orders produces no OrdersAck. Its next tick
    // can already carry a fill, which must not trigger a new hedge.
    if (link.slot_observations && tick.market_drain) link.market_eof = true;
    if (auto status = decisions.Run(tick.pop_ts_ns, link.market_eof); !status) return status;
#if CMF_HOT_LOG
    const auto t4 = std::chrono::steady_clock::now();
#endif
    if (auto status = SendOrders(link, decisions.Orders(), result); !status) return status;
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

Status CheckEnd(const SlotRuntime& state) {
    if (state.estimator_only) return {};
    const auto& strategy = state.strategy;
    const auto& orders = state.orders;
    const auto pending = SummarizePendingOrders(orders.filled, orders.live);
    const bool option_exposure = orders.filled.option != 0 || pending.option;
    const bool future_exposure = orders.filled.future != 0 || pending.future;
    if (strategy.entry.portfolio_liquidate_from_ns && (option_exposure || future_exposure)) {
        return Err("feed ended with an open position or unresolved IOC before scheduled portfolio liquidation completed");
    }
    if (strategy.entry.liquidate_from_ns && (option_exposure || future_exposure)) {
        return Err("feed ended with an open position or unresolved IOC before scheduled liquidation completed");
    }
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
        state.last_observation_ns >= close_deadline) {
        return Err("feed ended during final trading window with an open position or unresolved IOC");
    }
    return {};
}

Status DriveTicks(FeedLink& link, FeedResult& result, Slots& slots, std::uint64_t& now, const WorkerTeam& workers) {
    transport::BusTick tick;
    SlotDecisions decisions(slots, workers);
    transport::BusMsgType type{};
    for (;;) {
        if (!Recv(link.from_venue, type, link.payload, kBusWait)) return Err("recv timeout");
        if (type == transport::BusMsgType::End) {
            if (!transport::DecodeBusEnd(link.payload.data(), link.payload.size())) return Err("bad End");
            for (auto& [id, state] : slots) {
                if (auto status = CheckEnd(state); !status) state.error = std::move(status.error());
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
        const bool decoded = transport::DecodeBusTick(link.payload.data(), link.payload.size(), tick);
        now = tick.pop_ts_ns;
        if (!decoded) {
            // The reusable decoder rejects a decreasing slot count before reading
            // any IDs. Recover the missing ID for diagnostics on this fatal path.
            transport::BusTick diagnostic;
            if (result.ticks > 0 && transport::DecodeBusTick(link.payload.data(), link.payload.size(), diagnostic)) {
                if (auto status = MatchTickSlots(slots, diagnostic); !status) return status;
            }
            return Err("bad Tick");
        }
        const auto wrong_time_mode = [expected = link.source_timestamps](const auto& batch) {
            for (std::uint32_t i = 0; i < batch.n_books; ++i) {
                if (batch.books[i].source_ts_ns.has_value() != expected) return true;
            }
            return false;
        };
        if (wrong_time_mode(tick) || std::ranges::any_of(tick.slots, wrong_time_mode)) {
            return Err(link.source_timestamps ? "missing source_ts_ns in negotiated Tick"
                                              : "unexpected source_ts_ns in legacy Tick");
        }
        if (auto status = HandleTick(link, tick, result, slots, decisions); !status) return status;
    }
}

[[nodiscard]] Status FinishSession(ControlConn& conn, const std::string& population_id, const FeedResult& result) {
    transport::ParsedFrame ended_frame;
    if (!conn.Recv(ended_frame) || ended_frame.type != transport::ControlMsgType::SessionEnded) {
        return Err("expected SessionEnded");
    }
    transport::SessionEnded ended;
    if (!transport::DecodeSessionEnded(ended_frame.payload.data(), ended_frame.payload.size(), ended)) {
        return Err("bad SessionEnded");
    }
    if (ended.population_id != population_id) return Err("SessionEnded population_id does not match Open");
    if (ended.status != transport::SessionEndStatus::Ok) {
        return Err("SessionEnded fatal: " + ended.message);
    }
    if (result.ticks < 1) {
        return Err("no ticks");
    }
    return {};
}

void ConfigureStrategy(VolMisprice& strategy, const Config& cfg, IocTiming::Arrival arrival,
                       bool source_timestamps) {
    strategy.Reset();
    strategy.InitializeSmile(cfg.smile, source_timestamps ? cfg.md_lag_ns : 0);
    strategy.clock.Configure(cfg.market_time);
    strategy.ioc_timing = IocTiming::ForFeed(cfg.step_ns, cfg.delta_ns, arrival);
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
    strategy.rv_window_bars = cfg.rv_window_bars;
    strategy.q = cfg.strategy_q;
    strategy.kalman_r_floor = cfg.kalman_r_floor;
    LOG_INFO("strategy slot={} mode={} edge_in={} edge_out={} qty={} hedge_band={} q={}", cfg.slot_id, cfg.strategy_mode, strategy.edge_in,
             strategy.edge_out, strategy.qty, strategy.hedge_band, strategy.q);
}

void AppendError(std::string& error, const std::string& reason) {
    if (!error.empty()) error += "; ";
    error += reason;
}

// Once the queues are attached the venue can release them on every exit path,
// including a failed checkpoint load or a rejected Open.
struct ClosePopulation {
    FeedLink& link;
    ~ClosePopulation() {
        transport::EncodeBusCloseInto(link.encode_buf);
        (void)link.to_venue.TrySend(transport::BusMsgType::Close, link.encode_buf);
    }
};

}  // namespace

FeedResult RunFeed(ControlConn& conn, const Config& cfg, const transport::CreateAck& ack) {
    return RunFeed(conn, PopulationConfig{.slots = {cfg}}, ack);
}

FeedResult RunFeed(ControlConn& conn, const PopulationConfig& population, const transport::CreateAck& ack) {
    FeedResult result;
    if (population.slots.empty()) {
        result.error = "population requires at least one slot";
        return result;
    }
    try {
        ValidateCheckpointPaths(population.slots);
    } catch (const std::exception& e) {
        result.error = e.what();
        return result;
    }
    PopulationDump root(population);
    Slots slots;
    for (const auto& cfg : population.slots) {
        if (auto status = ValidateFeedConfig(cfg); !status) {
            result.error = status.error();
            return result;
        }
        if (!cfg.slot_id || !slots.try_emplace(cfg.slot_id, cfg).second) {
            result.error = "invalid or duplicate slot_id " + std::to_string(cfg.slot_id);
            return result;
        }
    }
    auto link = AttachLink(ack);
    // Venues with per-slot observations schedule IOC arrivals at submit + delta.
    const auto arrival = link && link->slot_observations ? IocTiming::Arrival::Exact : IocTiming::Arrival::NextTick;
    std::optional<ClosePopulation> close;
    if (link) close.emplace(*link);

    if (auto status = root.Begin(); !status) {
        result.error = status.error();
        return result;
    }
    for (const auto& cfg : population.slots) {
        auto& state = slots.at(cfg.slot_id);
        auto status = Attempt([&] { return state.dump.Begin(cfg.slot_id); });
        state.dump_open = status.has_value();
        if (status) {
            status = Attempt([&]() -> Status {
                if (!state.estimator_only) {
                    ConfigureStrategy(state.strategy, cfg, arrival, link && link->source_timestamps);
                }
                if (auto started = state.estimator.Begin(cfg); !started) return started;
                state.checkpoint.Restore(state.estimator, result.books);
                return {};
            });
            state.configured = status.has_value();
        }
        if (!status) state.error = std::move(status.error());
    }
    std::uint64_t now = 0;
    auto session = Attempt([&]() -> Status {
        if (!link) return std::unexpected(link.error());
        if (std::ranges::any_of(slots, [](const auto& item) { return !item.second.configured; })) {
            return std::unexpected("slot initialization failed");
        }
        const auto opened = OpenPopulation(*link, population);
        if (!opened) return std::unexpected(opened.error());
        const bool source_keyframes = opened->message == "source_snapshot_keyframes=true";
        for (auto& [id, state] : slots) {
            state.checkpoint.SetFeedMode(source_keyframes, link->source_timestamps);
        }
        Status ticks;
        WorkerTeam::Run(WorkerLimit(slots, population.workers), [&](const WorkerTeam& team) {
            ticks = DriveTicks(*link, result, slots, now, team);
        });
        if (!ticks) return ticks;
        return FinishSession(conn, population.slots.front().population_id, result);
    });
    close.reset();
    if (!session) AppendError(result.error, "at " + std::to_string(now) + ": " + session.error());

    for (const SlotBooks& books : result.books.slots()) {
        auto& state = slots.at(books.slot_id);
        auto mark = Attempt([&]() -> Status {
            state.dump.NoteBooks(books);
            return {};
        });
        if (!mark) AppendError(state.error, mark.error());
    }
    std::vector<SlotDumpResult> rows;
    rows.reserve(slots.size());
    for (auto& [id, state] : slots) {
        SlotDumpResult row{.slot_id = id, .status = "ok", .error = {}, .metrics = {}};
        if (!session) {
            row.status = "incomplete";
            row.error = "at " + std::to_string(now) + ": " + session.error();
        }
        if (state.dump_open) {
            if (session && state.error.empty()) {
                auto staged = Attempt([&]() -> Status {
                    state.checkpoint.Stage(state.estimator, state.books, state.last_observation_ns);
                    return {};
                });
                if (!staged) AppendError(state.error, staged.error());
            }
            auto journal = Attempt([&] { return state.estimator.Finish(state.last_observation_ns); });
            if (!journal) AppendError(state.error, journal.error());
            auto output = Attempt([&] { return state.dump.Finish(
                state.configured && !state.estimator_only ? &state.strategy : nullptr); });
            if (!output) AppendError(state.error, output.error());
            row.metrics = state.dump.Metrics(id);
            if (session && state.error.empty() && !state.estimator_only) {
                auto save = Attempt([&]() -> Status {
                    state.strategy.dynamics.Save();
                    return {};
                });
                if (!save) state.error = save.error();
            }
        }
        if (!state.error.empty()) {
            row.status = "error";
            auto message = "slot " + std::to_string(id) + " at " + std::to_string(now) + ": " + state.error;
            AppendError(row.error, message);
            AppendError(result.error, message);
        }
        rows.push_back(std::move(row));
    }
    if (auto output = root.Finish(rows); !output) AppendError(result.error, output.error());
    if (result.error.empty()) {
        for (auto& [id, state] : slots) {
            auto published = Attempt([&]() -> Status {
                state.checkpoint.Publish();
                return {};
            });
            if (!published) AppendError(result.error, "slot " + std::to_string(id) + ": " + published.error());
        }
    }
    result.ok = result.error.empty();
    return result;
}

}  // namespace te
