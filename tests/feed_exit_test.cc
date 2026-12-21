#include "feed_fixture.hpp"
#include "log/log.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <map>
#include <sstream>
#include <stdexcept>
#include <utility>

namespace {

using namespace transport;
using namespace std::chrono_literals;
constexpr std::uint64_t kMs = 1'000'000;
constexpr std::uint64_t kStep = 100 * kMs;
constexpr int kDate = 20260615;
constexpr auto kOption = "EUCO_20260615_C_100";
constexpr auto kFuture = "FCEU_20260615";
constexpr auto kSecond = "EUCO_20260615_C_100p5";
constexpr auto kPut = "EUCO_20260615_P_100";
constexpr auto kOriginalHedge = "FCEU_20260617";
constexpr auto kNearerFuture = "FCEU_20260616";

using te::test::Require;

enum class PortfolioRegression { None, ReservedSale, PartialSale, PinnedFuture };

enum class ReplacementOutcome { None, Buy, Hold };

enum class Finish { BetweenLegs, Flat, EarlyEnd, EofDrain, TickDrain, LateBid, Unhedged, UnhedgedBeforeFill };

struct Episode {
    const char* name;
    Finish finish;
    std::uint64_t holding_seconds = 3600;
    bool interrupted = false;
    bool delayed_event_fill = false;
    bool portfolio = false;
    ReplacementOutcome replacement = ReplacementOutcome::None;
    PortfolioRegression regression = PortfolioRegression::None;
    bool scheduled_liquidation = false;
    bool daily_session_gap = false;
};

void RunEpisode(const std::filesystem::path& root, const Episode& episode) {
    const auto& [name, finish, holding_seconds, interrupted, delayed_event_fill,
                 portfolio, replacement, regression, scheduled_liquidation, daily_session_gap] = episode;
    te::Config cfg;
    cfg.uds_path = root / "venue.sock";
    cfg.population_id = name;
    cfg.dump_dir = root;
    cfg.fut_dataset = "future";
    cfg.opt_dataset = "option";
    cfg.market_time.timezone = "Europe/Berlin";
    cfg.market_time.option_expiry_minute = cfg.market_time.future_expiry_minute = 960;
    cfg.market_time.option_last_trade_minute = cfg.market_time.future_last_trade_minute = 900;
    if (daily_session_gap) cfg.market_time.option_close_minute = 840;
    cfg.has_strategy = true;
    cfg.entry_mode = te::EntryMode::ExpectedPnl;
    cfg.exit_mode = te::ExitMode::HoldVsClose;
    cfg.holding_seconds = holding_seconds;
    const bool tick_drain = finish == Finish::TickDrain;
    const bool late_bid = finish == Finish::LateBid;
    cfg.step_ns = (delayed_event_fill || tick_drain) ? -1 : static_cast<std::int64_t>(kStep);
    cfg.rv_bars = 1;
    const bool unhedged = finish == Finish::Unhedged || finish == Finish::UnhedgedBeforeFill;
    cfg.hedge_band = (unhedged || late_bid) ? 10 : .5;
    cfg.delta_ns = unhedged ? 250 * kMs : 30 * kMs;
    cfg.hedge_cost.method = te::HedgeCostMethod::MonteCarlo;
    cfg.hedge_cost.paths = 4;
    if (portfolio) {
        cfg.entry_allocation = te::EntryAllocation::Portfolio;
        cfg.qty = cfg.position_limit = 100;
        cfg.hedge_cost.enabled = false;
    }
    if (replacement != ReplacementOutcome::None) {
        cfg.portfolio_management = te::PortfolioManagement::Rebalance;
        cfg.qty = cfg.position_limit = 2;
        cfg.smile.svi_max_quote_age_ns = 1'000 * kMs;
        cfg.option_multipliers = {{kOption, 3}, {kSecond, 12}, {kPut, 30}};
    }
    if (regression == PortfolioRegression::ReservedSale || regression == PortfolioRegression::PartialSale) {
        cfg.exit_mode = te::ExitMode::IvGap;
        cfg.qty = cfg.position_limit = 5;
        cfg.hedge_band = 10;
        cfg.step_ns = 10 * kMs;
        cfg.delta_ns = 100 * kMs;
    } else if (regression == PortfolioRegression::PinnedFuture) {
        cfg.qty = cfg.position_limit = 1;
    }
    te::MarketTime clock;
    clock.Configure(cfg.market_time);
    const auto cutoff = clock.LastTrade(kDate);
    const auto friday_option_close = clock.Expiry(kDate) - (3 * 24 + 2) * 3'600'000 * kMs;
    const auto entry_at = (daily_session_gap ? friday_option_close : cutoff) - (late_bid ? 9'050 : 9'000) * kMs;
    const auto timing = te::IocTiming::ForFeed(cfg.step_ns, cfg.delta_ns);
    const auto delay = timing.match_delay_ns;
    // A valid Friday buy can be reported on a tick after the option session closes.
    const auto first_fill_at = daily_session_gap ? friday_option_close + delay
        : entry_at + (delayed_event_fill ? 400 * kMs : delay);
    const auto reserved_exit = cutoff - timing.decision_interval_ns - 2 * delay;
    const auto close_at = scheduled_liquidation ? entry_at + 2'000 * kMs
                                               : std::min(reserved_exit, first_fill_at + holding_seconds * 1'000 * kMs);
    if (scheduled_liquidation) {
        cfg.portfolio_liquidate_from_ns = close_at;
    }

    const auto result = te::test::RunFeedFixture(cfg, cfg.uds_path, name,
        [&](SpscBus& to_engine, const auto& receive, const auto& payload) {
            const auto end = [&] { return to_engine.TrySend(BusMsgType::End, {}); };
            Require(receive() == BusMsgType::Open, "expected Open");
            if (tick_drain || late_bid) {
                BusOpen open;
                Require(DecodeBusOpen(payload.data(), payload.size(), open) && open.slot_observations,
                        "missing slot observation negotiation");
            }
            Require(to_engine.TrySend(BusMsgType::OpenAck,
                EncodeBusOpenAck({.population_id = name, .status = AckStatus::Ok, .message = {}, .n_slots = 1})),
                "could not send OpenAck");

            std::vector<BusTrade> pending;
            std::vector<BusOrder> orders;
            const auto book = [](const char* instrument, BusPrice price) {
                return BusBookUpdate{instrument, BusBookPatchKind::Keyframe, {{price, 5}}, {{price, 5}}};
            };
            const auto tick_books = [&](std::uint64_t time, std::vector<BusBookUpdate> updates) {
                BusTick next{.pop_ts_ns = time, .books = {},
                    .slots = {{.slot_id = 1, .n_books = static_cast<std::uint32_t>(updates.size()),
                        .books = std::move(updates), .trades = {}}}};
                next.market_drain = tick_drain && time == first_fill_at;
                next.slots.front().trades.swap(pending);
                Require(to_engine.TrySend(BusMsgType::Tick, EncodeBusTick(next)), "could not send tick");
                orders.clear();
                auto reply = receive();
                if (reply == BusMsgType::OrderBatch) {
                    BusOrderBatch batch;
                    Require(DecodeBusOrderBatch(payload.data(), payload.size(), batch), "bad order batch");
                    orders = std::move(batch.orders);
                    auto ack = MakeOrdersAckOk();
                    if (finish == Finish::EofDrain) ack.message = kMarketEofMessage;
                    Require(to_engine.TrySend(BusMsgType::OrdersAck, EncodeBusOrdersAck(ack)), "could not send OrdersAck");
                    reply = receive();
                }
                Require(reply == BusMsgType::Advance, "expected Advance");
            };
            const auto tick = [&](std::uint64_t time, BusPrice forward) {
                tick_books(time, {book(kFuture, forward), book(kOption, {0, 45})});
            };
            const auto queue_fill = [&](const char* instrument, BusSide side) {
                Require(orders.size() == 1 && orders.front().component_id == instrument &&
                            orders.front().side == side && orders.front().qty == 1,
                        std::string("expected one IOC for ") + instrument);
                const auto& order = orders.front();
                pending.push_back({order.client_order_id, BusExecType::Fill, order.component_id, order.price, 1, 0});
            };

            if (portfolio) {
                const auto f = [&] { return book(kFuture, {100, 40}); };
                const auto a = [&](std::uint64_t bid_qty) {
                    return BusBookUpdate{kOption, BusBookPatchKind::Keyframe, {{{0, 45}, bid_qty}}, {{{0, 45}, 60}}};
                };
                const auto b = [](bool has_bid) {
                    BusBookUpdate update{kSecond, BusBookPatchKind::Keyframe, {}, {{{0, 30}, 20}}};
                    if (has_bid) update.bids.push_back({{0, 30}, 20});
                    return update;
                };
                const auto option_order = [&](const char* instrument, BusSide side, std::uint64_t qty) {
                    const auto order = std::ranges::find(orders, instrument, &BusOrder::component_id);
                    Require(order != orders.end() && order->side == side && order->qty == qty,
                            std::string("unexpected IOC for ") + instrument + " qty=" + std::to_string(qty));
                    return *order;
                };
                const auto fill = [&](const BusOrder& order, std::uint64_t qty) {
                    pending.push_back({order.client_order_id, BusExecType::Fill, order.component_id, order.price,
                                       qty, order.qty - qty});
                };
                const auto cancel = [&](const BusOrder& order) {
                    pending.push_back({order.client_order_id, BusExecType::Cancel, order.component_id, {}, 0, 0});
                };
                const auto fill_hedge = [&] {
                    for (const auto& order : orders) {
                        if (order.component_id == kFuture) fill(order, order.qty);
                    }
                };

                if (regression == PortfolioRegression::ReservedSale || regression == PortfolioRegression::PartialSale) {
                    const auto exit_quote = [&] { return book(kOption, {8, 0}); };
                    const auto check_no_sale = [&](std::uint64_t time) {
                        tick_books(time, {f(), exit_quote()});
                        Require(orders.empty(), "extra sale while confirmed inventory is reserved");
                    };
                    tick_books(entry_at - 60'000 * kMs, {book(kFuture, {100, 0}), book(kOption, {0, 45})});
                    tick_books(entry_at, {f(), book(kOption, {0, 45})});
                    const auto buy = option_order(kOption, BusSide::Buy, 5);
                    fill(buy, 2);
                    tick_books(entry_at + 100 * kMs, {f(), exit_quote()});
                    const auto sell = option_order(kOption, BusSide::Sell, 2);
                    check_no_sale(entry_at + 110 * kMs);

                    if (regression == PortfolioRegression::ReservedSale) {
                        cancel(buy);
                        fill(sell, 2);
                        check_no_sale(entry_at + 200 * kMs);
                    } else {
                        fill(sell, 1);
                        check_no_sale(entry_at + 200 * kMs);
                        check_no_sale(entry_at + 210 * kMs);
                        cancel(sell);
                        tick_books(entry_at + 220 * kMs, {f(), exit_quote()});
                        fill(option_order(kOption, BusSide::Sell, 1), 1);
                        cancel(buy);
                        check_no_sale(entry_at + 320 * kMs);
                    }
                    Require(end(), "could not send End for reserved sale");
                    return;
                }

                if (regression == PortfolioRegression::PinnedFuture) {
                    const auto original = [&] { return book(kOriginalHedge, {100, 40}); };
                    const auto nearer = [&] { return book(kNearerFuture, {101, 0}); };
                    const auto option = [&] { return book(kOption, {0, 45}); };
                    const auto liquidation_bid = BusBookUpdate{kOption, BusBookPatchKind::Keyframe,
                                                               {{{0, 45}, 5}}, {}};
                    tick_books(entry_at - 60'000 * kMs, {book(kOriginalHedge, {100, 0}), option()});
                    tick_books(entry_at, {original(), option()});
                    fill(option_order(kOption, BusSide::Buy, 1), 1);
                    tick_books(first_fill_at, {original(), option()});
                    fill(option_order(kOriginalHedge, BusSide::Sell, 1), 1);
                    tick_books(first_fill_at + delay, {original(), nearer(), option()});
                    Require(orders.empty(), "new future triggered an order during the episode");

                    tick_books(close_at, {original(), nearer(), liquidation_bid});
                    fill(option_order(kOption, BusSide::Sell, 1), 1);
                    tick_books(close_at + delay, {original(), nearer(), liquidation_bid});
                    // Apply the returned order to expose both real positions if the wrong future is bought.
                    Require(orders.size() == 1 && orders.front().side == BusSide::Buy && orders.front().qty == 1,
                            "expected one closing futures lot");
                    const auto unwind = orders.front();
                    fill(unwind, 1);
                    tick_books(close_at + 2 * delay, {original(), nearer(), liquidation_bid});
                    Require(orders.empty(), "unexpected order after unwind");
                    Require(end(), "could not send End after futures unwind");
                    Require(unwind.component_id == kOriginalHedge, "unwind bought " + unwind.component_id +
                            " instead of " + kOriginalHedge);
                    return;
                }

                if (replacement != ReplacementOutcome::None) {
                    const auto start = entry_at;
                    const auto quote_a = [&] { return book(kOption, {0, 45}); };
                    const auto c_bid = [](BusBookPatchKind kind) {
                        return BusBookUpdate{kSecond, kind, {{{0, 30}, 5}}, {}};
                    };
                    const auto c_ask = [] {
                        return BusBookUpdate{kSecond, BusBookPatchKind::Diff, {}, {{{0, 30}, 5}}};
                    };
                    const auto b_quote = [](BusPrice ask) {
                        return BusBookUpdate{kPut, BusBookPatchKind::Keyframe, {{{0, 15}, 5}}, {{ask, 5}}};
                    };
                    tick_books(start - 60'000 * kMs, {book(kFuture, {100, 0}), quote_a()});
                    tick_books(start, {f(), quote_a()});
                    fill(option_order(kOption, BusSide::Buy, 1), 1);
                    tick_books(start + 100 * kMs, {f(), c_bid(BusBookPatchKind::Keyframe)});
                    (void)option_order(kFuture, BusSide::Sell, 2);
                    fill_hedge();
                    tick_books(start + 200 * kMs, {f()});
                    Require(orders.empty(), "unexpected option order without a new ask");
                    tick_books(start + 600 * kMs, {f(), c_ask()});
                    fill(option_order(kSecond, BusSide::Buy, 1), 1);
                    tick_books(start + 700 * kMs, {f()});
                    Require(orders.size() == 1 && orders.front().component_id == kFuture, "C hedge expected");
                    fill_hedge();
                    tick_books(start + 800 * kMs, {f(), quote_a(), b_quote({0, 15})});
                    fill(option_order(kOption, BusSide::Sell, 1), 1);
                    tick_books(start + 900 * kMs, {f()});
                    Require(orders.size() == 1 && orders.front().component_id == kFuture &&
                            orders.front().side == BusSide::Buy, "A sale must rebalance hedge");
                    fill_hedge();
                    tick_books(start + 1'150 * kMs, {f()});
                    Require(orders.empty(), "option trade before C can be valued");
                    if (replacement == ReplacementOutcome::Buy) {
                        tick_books(start + 1'200 * kMs, {f(), c_bid(BusBookPatchKind::Diff)});
                        fill(option_order(kPut, BusSide::Buy, 1), 1);
                        tick_books(start + 1'300 * kMs, {f()});
                        fill_hedge();
                        tick_books(start + 1'400 * kMs, {f()});
                    } else {
                        tick_books(start + 1'200 * kMs, {f(), c_bid(BusBookPatchKind::Diff), b_quote({1, 0})});
                        Require(orders.empty(), "wider replacement ask must leave capacity free");
                    }
                    Require(end(), "could not send replacement End");
                    return;
                }

                tick_books(entry_at - 60'000 * kMs, {book(kFuture, {100, 0}), a(60)});
                Require(orders.empty(), "portfolio orders before RV warmup");
                tick_books(entry_at, {f(), a(60)});
                fill(option_order(kOption, BusSide::Buy, 60), 60);
                tick_books(first_fill_at, {f(), b(true)});
                Require(orders.size() == 1 && orders.front().component_id == kFuture &&
                        orders.front().side == BusSide::Sell, "hedge must precede add-on");
                fill_hedge();
                auto now = first_fill_at + 100 * kMs;
                tick_books(now, {f()});
                cancel(option_order(kSecond, BusSide::Buy, 20));
                tick_books(now += 100 * kMs, {f()});
                Require(orders.empty(), "Cancel replenished the consumed ask");
                tick_books(now += 100 * kMs, {f()});
                Require(orders.empty(), "futures-only tick replenished the consumed ask");
                tick_books(now += 100 * kMs, {f(), b(true)});
                fill(option_order(kSecond, BusSide::Buy, 20), 20);
                pending.push_back(pending.back());
                tick_books(now += 100 * kMs, {f()});
                Require(orders.size() == 1 && orders.front().component_id == kFuture,
                        "B fill must be hedged before the next buy");
                fill_hedge();
                tick_books(now += 100 * kMs, {f(), b(true)});
                const auto last_buy = option_order(kSecond, BusSide::Buy, 20);
                Require(orders.size() == 1, "changing the leader sent a sale");
                if (finish == Finish::EarlyEnd) {
                    fill(last_buy, 20);
                    tick_books(now + 200 * kMs, {f()});
                    Require(end(), "could not send regular End");
                    return;
                }

                tick_books(close_at, {f(), a(30), b(false)});
                const auto a_close = option_order(kOption, BusSide::Sell, 30);
                Require(orders.size() == 1, "closed an unavailable leg");
                fill(a_close, 15);
                cancel(a_close);
                fill(last_buy, 20);
                tick_books(close_at + 1 * kMs, {f(), a(45), b(false)});
                const auto a_retry = option_order(kOption, BusSide::Sell, 45);
                if (interrupted) {
                    Require(end(), "could not send End between sales");
                    return;
                }
                fill(a_retry, 45);
                fill_hedge();
                for (int i = 2; i <= 3; ++i) {
                    tick_books(close_at + i * kMs, {f(), b(true)});
                    fill(option_order(kSecond, BusSide::Sell, 20), 20);
                    fill_hedge();
                }
                tick_books(close_at + 4 * kMs, {f(), b(true)});
                Require(orders.size() == 1 && orders.front().component_id == kFuture,
                        "expected only final hedge unwind");
                fill_hedge();
                tick_books(close_at + 5 * kMs, {f()});
                if (scheduled_liquidation) {
                    tick_books(close_at + 6 * kMs, {f(), a(60), b(true)});
                    Require(orders.empty(), "opened a new position after scheduled liquidation");
                }
                Require(end(), "could not send flat End");
                return;
            }

            tick(entry_at - 60'000 * kMs, {100, 0});
            Require(orders.empty(), "orders before RV was ready");
            tick(entry_at, {100, 40});
            queue_fill(kOption, BusSide::Buy);
            if (late_bid) {
                // Grid ticks are 100 ms apart. The bid returns 50 ms before
                // cutoff, leaving enough time for a 30 ms IOC off the grid.
                tick(entry_at + cfg.delta_ns, {100, 40});
                Require(orders.empty(), "unexpected hedge after entry");
                tick_books(cutoff - 150 * kMs, {book(kFuture, {100, 40}),
                    {kOption, BusBookPatchKind::Keyframe, {}, {{{0, 45}, 5}}}});
                Require(orders.empty(), "sold without a bid");
                tick(cutoff - 50 * kMs, {100, 40});
                queue_fill(kOption, BusSide::Sell);
                tick_books(cutoff - 20 * kMs, {});
                Require(orders.empty(), "unexpected order after late sale");
                Require(end(), "could not send End after late sale");
                return;
            }
            if (tick_drain) {
                // The IOC is still in flight on the last market tick. No batch
                // is sent there, so only the fill tick can announce the drain.
                auto inflight = std::exchange(pending, {});
                tick_books(entry_at + kMs, {});
                Require(orders.empty(), "unexpected batch on final market tick");
                pending = std::move(inflight);
                tick_books(first_fill_at, {});
            } else {
                tick(first_fill_at, {100, 40});
            }
            if (finish == Finish::EofDrain || tick_drain) {
                // With a normal ACK the very same fill generates the hedge below.
                Require(orders.empty(), "new hedge order after market EOF");
                Require(end(), "could not send End after drain");
                return;
            }
            if (!unhedged) {
                queue_fill(kFuture, BusSide::Sell);
                tick(first_fill_at + delay, {100, 40});
            }
            Require(orders.empty(), "unexpected order after entry");
            if (finish != Finish::EarlyEnd) {
                const auto last_entry_tick = first_fill_at + (unhedged ? 0 : delay);
                for (auto time = last_entry_tick + kStep; time < close_at; time += kStep) {
                    tick(time, {100, 40});
                    Require(orders.empty(), "closed before the entry horizon");
                }
                tick(close_at, {100, 40});
                queue_fill(kOption, BusSide::Sell);
                if (finish == Finish::UnhedgedBeforeFill) {
                    Require(end(), "could not send End before option sale filled");
                    return;
                }
                tick(close_at + delay, {100, 40});
                if (!unhedged) {
                    queue_fill(kFuture, BusSide::Buy);
                    if (finish == Finish::Flat) {
                        tick(close_at + 2 * delay, {100, 40});
                        Require(orders.empty(), "unexpected order after closing both legs");
                    }
                } else {
                    Require(orders.empty(), "unexpected hedge in unhedged episode");
                }
            }
            Require(end(), "could not send End");
        }, (tick_drain || late_bid) ? kSlotObservations : "");
    Require(result.ok != interrupted, "unexpected feed result: " + result.error);
    if (interrupted) {
        const auto reason = scheduled_liquidation ? "scheduled portfolio liquidation" : "final trading window";
        Require(result.error.find(reason) != std::string::npos, "missing unfinished exit error");
    }
    std::ifstream report(root / name / "1" / "summary.txt");
    const std::string summary((std::istreambuf_iterator<char>(report)), {});
    if (finish == Finish::EofDrain || tick_drain) {
        Require(result.orders == 1 && result.trades == 1 && summary.contains("fills 1\n") &&
                summary.contains(std::string("open ") + kOption + " 1 "), "lost the fill after EOF");
        return;
    }
    if (regression != PortfolioRegression::None) {
        Require(summary.contains("open_positions 0\n"), "unfinished inventory in summary");
        std::ifstream fills(root / name / "1" / "trades_train.tsv");
        std::map<std::string, int> inventory;
        for (std::string row; std::getline(fills, row);) {
            if (!row.starts_with("fill\t")) continue;
            std::istringstream fields(row);
            std::string kind, instrument, right, strike;
            std::uint64_t time, id;
            int maturity, sign, qty;
            Require(static_cast<bool>(fields >> kind >> time >> id >> instrument >> right >> strike >> maturity >> sign >> qty),
                    "invalid fill journal row");
            inventory[instrument] += sign * qty;
        }
        Require(inventory.at(kOption) == 0, "nonzero option fills");
        if (regression == PortfolioRegression::PinnedFuture) {
            Require(inventory.at(kOriginalHedge) == 0 && !inventory.contains(kNearerFuture),
                    "futures inventory did not flatten per instrument");
            std::ifstream audit(root / name / "1" / "portfolio_orders.tsv");
            const std::string order_log((std::istreambuf_iterator<char>(audit)), {});
            Require(!order_log.contains(kNearerFuture), "an order used the nearer future");
            const auto* chain = result.books.chain(1);
            Require(chain && !chain->expiries.empty() && chain->expiries.front().future &&
                    chain->expiries.front().future->component_id == kNearerFuture,
                    "flat portfolio still pins the original future");
        }
        return;
    }
    if (replacement != ReplacementOutcome::None) {
        Require(!summary.contains(std::string("open ") + kOption + ' '), "sold A remains open");
        Require(summary.contains(std::string("open ") + kSecond + " 1 "), "wrong C balance");
        Require(summary.contains(std::string("open ") + kPut + " 1 ") ==
                (replacement == ReplacementOutcome::Buy), "wrong B balance");
        const auto read = [&](const char* name) {
            std::ifstream in(root / episode.name / "1" / name);
            return std::string((std::istreambuf_iterator<char>(in)), {});
        };
        const auto replacement_ns = std::to_string(entry_at + 800 * kMs);
        const auto orders = read("portfolio_orders.tsv");
        Require(orders.contains("\treplacement_sell\t" + replacement_ns + "\n"), "sale not linked to replacement");
        const auto decisions = read("portfolio_decisions.tsv");
        Require(decisions.contains("\tmissing_base_forecast\t" + replacement_ns + "\n"),
                "unavailable C valuation lost replacement id");
        if (replacement == ReplacementOutcome::Buy) {
            Require(orders.contains("\treplacement_buy\t" + replacement_ns + "\n"), "purchase lost replacement id");
        } else {
            Require(decisions.contains("\treplacement_no_buy\t" + replacement_ns + "\n"),
                    "hold decision lost replacement id");
        }
        const auto fills = read("trades_train.tsv");
        Require(fills.contains(std::string("\t") + kOption + "\tC\t100\t20260615\t-1\t1\t"),
                "missing sale fill for replacement");
        return;
    }
    if (portfolio) {
        if (finish == Finish::EarlyEnd) {
            Require(summary.contains(std::string("open ") + kOption + " 60 "), "missing 60 A in ordinary End");
            Require(summary.contains(std::string("open ") + kSecond + " 40 "), "missing 40 B in ordinary End");
            Require(summary.contains("realized_pnl ") && summary.contains("hypothetical_close_pnl "),
                    "missing portfolio valuations");
        } else if (interrupted) {
            Require(summary.contains(std::string("open ") + kOption + " 45 "), "wrong unfinished A balance");
            Require(summary.contains(std::string("open ") + kSecond + " 40 "), "wrong unfinished B balance");
        } else {
            Require(summary.contains("open_positions 0\n"), "portfolio did not flatten");
        }
        return;
    }
    const bool one_open_leg = finish == Finish::BetweenLegs || finish == Finish::UnhedgedBeforeFill;
    const auto expected = one_open_leg ? 1 : finish == Finish::EarlyEnd ? 2 : 0;
    Require(summary.contains("open_positions " + std::to_string(expected) + "\n"), "wrong number of open legs");
    if (finish == Finish::BetweenLegs || finish == Finish::EarlyEnd) {
        Require(summary.contains(std::string("open ") + kFuture + " -1 "), "missing actual futures short");
    }
    if (finish == Finish::UnhedgedBeforeFill) {
        Require(summary.contains("fills 1\n"), "only the option purchase should have filled");
    }
    if (finish == Finish::EarlyEnd || finish == Finish::UnhedgedBeforeFill) {
        Require(summary.contains(std::string("open ") + kOption + " 1 "), "missing actual option long");
    }
}

}  // namespace

int main(int argc, char** argv) {
    char temporary[] = "/tmp/trading-feed-exit-XXXXXX";
    const char* path = argc == 2 ? argv[1] : mkdtemp(temporary);
    if (!path) return 1;
    const std::filesystem::path root(path);
    int status = 0;
    te::InitLogging();
    constexpr std::array cases{
        Episode{.name = "between-legs", .finish = Finish::BetweenLegs, .interrupted = true},
        Episode{"flat", Finish::Flat},
        Episode{"early-end", Finish::EarlyEnd},
        Episode{"eof-drain", Finish::EofDrain},
        Episode{"tick-drain", Finish::TickDrain},
        Episode{"late-bid-exact-arrival", Finish::LateBid},
        Episode{.name = "daily-session-gap", .finish = Finish::EarlyEnd, .daily_session_gap = true},
        Episode{"unhedged", Finish::Unhedged},
        Episode{.name = "unhedged-before-fill", .finish = Finish::UnhedgedBeforeFill, .interrupted = true},
        Episode{.name = "unhedged-exact-deadline", .finish = Finish::UnhedgedBeforeFill,
                .holding_seconds = 8, .interrupted = true},
        Episode{"unhedged-exact-deadline-filled", Finish::Unhedged, 8},
        Episode{"unhedged-ordinary-horizon", Finish::UnhedgedBeforeFill, 2},
        Episode{.name = "event-late-fill-deadline", .finish = Finish::UnhedgedBeforeFill,
                .holding_seconds = 8, .interrupted = true, .delayed_event_fill = true},
        Episode{.name = "event-late-fill-flat", .finish = Finish::Unhedged,
                .holding_seconds = 8, .delayed_event_fill = true},
        Episode{.name = "event-late-fill-ordinary", .finish = Finish::UnhedgedBeforeFill,
                .holding_seconds = 2, .delayed_event_fill = true},
        Episode{.name = "portfolio-open", .finish = Finish::EarlyEnd, .delayed_event_fill = true, .portfolio = true},
        Episode{.name = "portfolio-final-end", .finish = Finish::BetweenLegs,
                .interrupted = true, .delayed_event_fill = true, .portfolio = true},
        Episode{.name = "portfolio-flat", .finish = Finish::Flat, .delayed_event_fill = true, .portfolio = true},
        Episode{.name = "portfolio-scheduled-flat", .finish = Finish::Flat, .delayed_event_fill = true,
                .portfolio = true, .scheduled_liquidation = true},
        Episode{.name = "portfolio-scheduled-incomplete", .finish = Finish::BetweenLegs, .interrupted = true,
                .delayed_event_fill = true, .portfolio = true, .scheduled_liquidation = true},
        Episode{.name = "replacement-after-stale", .finish = Finish::EarlyEnd,
                .delayed_event_fill = true, .portfolio = true, .replacement = ReplacementOutcome::Buy},
        Episode{.name = "replacement-hold-after-stale", .finish = Finish::EarlyEnd,
                .delayed_event_fill = true, .portfolio = true, .replacement = ReplacementOutcome::Hold},
        Episode{.name = "portfolio-reserved-sale", .finish = Finish::Flat, .holding_seconds = 2,
                .portfolio = true, .regression = PortfolioRegression::ReservedSale},
        Episode{.name = "portfolio-partial-sale", .finish = Finish::Flat, .holding_seconds = 2,
                .portfolio = true, .regression = PortfolioRegression::PartialSale},
        Episode{.name = "portfolio-pinned-future", .finish = Finish::Flat, .holding_seconds = 2,
                .portfolio = true, .regression = PortfolioRegression::PinnedFuture},
    };
    for (const auto& episode : cases) {
        try {
            RunEpisode(root, episode);
        } catch (const std::exception& error) {
            std::cerr << episode.name << ": " << error.what() << '\n';
            status = 1;
        }
    }
    if (argc != 2) {
        std::filesystem::remove_all(root);
    }
    return status;
}
