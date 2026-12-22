#include "feed_fixture.hpp"
#include "app/estimator_feed.hpp"
#include "estimator/adapter.hpp"
#include "estimator/checkpoint.hpp"
#include "estimator/ensemble.hpp"
#include "estimator/model.hpp"
#include "estimator/rv_model.hpp"
#include "log/log.hpp"

#include <algorithm>
#include <fstream>
#include <initializer_list>
#include <iostream>
#include <map>
#include <optional>
#include <sstream>
#include <stdexcept>
#include <utility>

namespace {
using namespace transport;
using te::test::Require;
constexpr std::uint64_t kSecond = 1'000'000'000;
constexpr auto kFuture = "FCEU_20260615";
constexpr auto kCall = "EUCO_20260615_C_100";
constexpr auto kPut = "EUCO_20260615_P_100";

std::string Read(const std::filesystem::path& path) {
    std::ifstream file(path);
    Require(file.good(), "missing " + path.string());
    return {std::istreambuf_iterator<char>(file), {}};
}

te::Config Config(const std::filesystem::path& root, std::string id) {
    te::Config cfg;
    cfg.population_id = std::move(id);
    cfg.uds_path = (root / "venue.sock").string();
    cfg.fut_dataset = "future";
    cfg.opt_dataset = "option";
    cfg.dump_dir = root.string();
    cfg.tick_size = "0.01";
    cfg.run_task = "estimator";
    cfg.estimator.enabled = true;
    cfg.estimator.horizons_seconds = {60};
    cfg.estimator.models = {{.id = "persistence", .kind = "persistence", .min_observations = 1}};
    cfg.market_time.option_expiry_minute = cfg.market_time.future_expiry_minute = 1440;
    cfg.market_time.option_last_trade_minute = cfg.market_time.future_last_trade_minute = 1440;
    // Pure mode must neither load this unavailable checkpoint nor trade.
    cfg.smile.dynamics.mode = "frozen";
    cfg.smile.dynamics.model_path = (root / "absent-model.json").string();
    cfg.qty = 100;
    cfg.position_limit = 100;
    return cfg;
}

void Replay(const std::filesystem::path& root) {
    const auto cfg = Config(root, "iv-feed");
    te::MarketTime clock;
    clock.Configure(cfg.market_time);
    const auto start = clock.Expiry(20260615) - 3600 * kSecond;
    for (int repeat = 0; repeat < 2; ++repeat) {
        const auto result = te::test::RunFeedFixture(cfg, cfg.uds_path, cfg.population_id,
            [&](SpscBus& bus, const auto& receive, const auto& payload) {
                Require(receive() == BusMsgType::Open, "missing Open");
                BusOpen open;
                Require(DecodeBusOpen(payload.data(), payload.size(), open), "bad Open");
                Require(open.slots.size() == 1 && open.components.size() == 2, "wrong Open components");
                Require(bus.TrySend(BusMsgType::OpenAck, EncodeBusOpenAck(MakeBusOpenOk(cfg.population_id, 1))), "OpenAck");
                // The option can become visible before its underlying future.
                BusTick early{};
                early.pop_ts_ns = start - 60 * kSecond;
                BusSlotTick only_option{};
                only_option.slot_id = 1;
                only_option.books = {{kCall, BusBookPatchKind::Keyframe, {{{0, 10}, 5}}, {{{0, 10}, 5}}}};
                only_option.n_books = 1;
                early.slots.push_back(std::move(only_option));
                Require(bus.TrySend(BusMsgType::Tick, EncodeBusTick(early)), "early option Tick");
                Require(receive() == BusMsgType::Advance, "option-before-future failed");
                for (int i = 0; i < 3; ++i) {
                    BusTick tick{};
                    tick.pop_ts_ns = start + i * 60 * kSecond;
                    BusSlotTick slot{};
                    slot.slot_id = 1;
                    const BusPrice option{0, 10 + i};
                    slot.books = {
                        {kFuture, BusBookPatchKind::Keyframe, {{{100, 0}, 5}}, {{{100, 0}, 5}}},
                        {kCall, BusBookPatchKind::Keyframe, {{option, 5}}, {{option, 5}}},
                        {kPut, BusBookPatchKind::Keyframe, {{option, 5}}, {{option, 5}}},
                    };
                    slot.n_books = static_cast<std::uint32_t>(slot.books.size());
                    tick.slots.push_back(std::move(slot));
                    Require(bus.TrySend(BusMsgType::Tick, EncodeBusTick(tick)), "Tick send");
                    Require(receive() == BusMsgType::Advance, "estimator mode emitted orders or failed");
                }
                Require(bus.TrySend(BusMsgType::End, {}), "End send");
                Require(receive() == BusMsgType::Close, "missing Close");
            });
        Require(result.ok, "feed failed: " + result.error);
        Require(result.orders == 0 && result.ticks == 4, "estimator task traded");
        const auto directory = root / cfg.population_id / "1" / "estimator";
        const auto instruments = Read(directory / "instruments.tsv");
        Require(instruments.find(kCall) != std::string::npos && instruments.find(kPut) != std::string::npos,
                "must observe both call and put independently of strategy positions");
        const auto forecasts = Read(directory / "forecasts.tsv");
        Require(std::count(forecasts.begin(), forecasts.end(), '\n') == 8, "repeat run mixed forecasts");
        const auto observed = Read(directory / "observations.tsv");
        Require(observed.find("missing_underlying") != std::string::npos, "missing early-underlying status");
        const auto scores = Read(directory / "scores.tsv");
        Require(scores.find("scored") != std::string::npos && scores.find("unfinished_horizon") != std::string::npos,
                "missing completed or unfinished targets");
        Require(!std::filesystem::exists(root / cfg.population_id / "1" / "model.toml"), "pure mode wrote strategy model");
        const auto provenance = Read(directory / "manifest.json");
        Require(provenance.find("Black76") != std::string::npos && provenance.find("future") != std::string::npos,
                "missing valuation or dataset provenance");
    }
}

void IsolatedIvSlots(const std::filesystem::path& root) {
    auto cfg = Config(root, "iv-slots");
    cfg.market_time.open_minute = 9 * 60;
    cfg.market_time.close_minute = 17 * 60;
    cfg.estimator.models = {{.id = "iv", .kind = "ewma", .min_observations = 2}};
    cfg.strategy_name = "iv";
    cfg.variant_name = "early";
    te::PopulationConfig population;
    population.multi = true;
    population.workers = 2;
    population.slots.push_back(cfg);
    cfg.slot_id = 2;
    cfg.variant_name = "late";
    cfg.md_lag_ns = kSecond;
    population.slots.push_back(cfg);
    const auto start = te::CalendarDays(20260611) * 86400 * kSecond + 36000 * kSecond;
    const auto result = te::test::RunFeedFixture(population, cfg.uds_path, cfg.population_id,
        [&](SpscBus& bus, const auto& receive, const auto& payload) {
            BusOpen open;
            Require(receive() == BusMsgType::Open && DecodeBusOpen(payload.data(), payload.size(), open)
                    && open.slots.size() == 2, "IV slots Open");
            const auto late = std::ranges::find(open.slots, 2u, &BusSlotConfig::slot_id);
            Require(late != open.slots.end() && late->md_lag_ns == kSecond, "lost slot visibility");
            Require(bus.TrySend(BusMsgType::OpenAck, EncodeBusOpenAck(MakeBusOpenOk(cfg.population_id, 2))), "OpenAck");
            // Both sessions start with fresh books. There is no intervening closed-session tick.
            for (int i = 0; i < 4; ++i) {
                BusTick tick{};
                tick.pop_ts_ns = start + (i / 2 * 86400 + i % 2 * 60) * kSecond;
                const BusBookUpdate future{kFuture, BusBookPatchKind::Keyframe, {{{100, 0}, 5}}, {{{100, 0}, 5}}};
                if (!i) {
                    tick.books = {future};
                    tick.n_books = 1;
                }
                for (auto id : {2u, 1u}) {
                    BusSlotTick slot{};
                    slot.slot_id = id;
                    if (i) slot.books.push_back(future);
                    if (id == 1 || i % 2)
                        slot.books.push_back({kCall, BusBookPatchKind::Keyframe, {{{1, 0}, 5}}, {{{1, 0}, 5}}});
                    if (id == 1 && i)
                        slot.books.push_back({kPut, BusBookPatchKind::Keyframe, {{{2, 0}, 5}}, {{{2, 0}, 5}}});
                    slot.n_books = static_cast<std::uint32_t>(slot.books.size());
                    tick.slots.push_back(std::move(slot));
                }
                Require(bus.TrySend(BusMsgType::Tick, EncodeBusTick(tick)) && receive() == BusMsgType::Advance,
                        "research slots emitted an order or failed");
            }
            Require(bus.TrySend(BusMsgType::End, {}) && receive() == BusMsgType::Close, "IV slots Close");
        });
    Require(result.ok && !result.orders && !result.trades && result.ticks == 4, "IV slots: " + result.error);
    for (const auto& slot : population.slots) {
        const auto dir = root / cfg.population_id / std::to_string(slot.slot_id);
        Require(Read(dir / "summary.txt").contains("\nfills 0\n"), "research fills");
        const auto forecasts = Read(dir / "estimator" / "forecasts.tsv");
        std::istringstream rows(forecasts);
        std::string line, calls, puts;
        std::getline(rows, line);
        while (std::getline(rows, line)) {
            const char state = line.contains("\tok\taccepted\t") ? 'A'
                : line.contains("\twarmup\tmodel_refusal\t") ? 'W'
                : line.contains("\tinvalid_observation\t") ? 'I' : '?';
            if (line.contains(kCall)) calls += state;
            else if (line.contains(kPut)) puts += state;
            else Require(false, "unknown option");
        }
        if (slot.slot_id == 1)
            Require(calls == "WAWA" && puts == "WWA", "per-contract warmup or overnight reset failed");
        else
            Require(calls == "WIW" && puts.empty(), "neighbor leaked a quote or model state");
    }
}

void RvGridUsesOnlyVisibleQuotes(const std::filesystem::path& root) {
    auto cfg = Config(root, "rv-feed");
    cfg.estimator.target = "rv";
    cfg.estimator.models = {{.id = "rolling", .kind = "rolling", .min_observations = 1}};
    cfg.estimator.max_quote_age_seconds = 60;
    te::MarketTime clock;
    clock.Configure(cfg.market_time);
    const auto start = clock.Expiry(20260615) - 3600 * kSecond;
    cfg.estimator.models.front().training = te::RvTrainingPeriod{kFuture, 60, start - 60 * kSecond, start};
    constexpr auto late = "FCEU_20260616";
    const auto result = te::test::RunFeedFixture(cfg, cfg.uds_path, cfg.population_id,
        [&](SpscBus& bus, const auto& receive, const auto&) {
            Require(receive() == BusMsgType::Open, "RV Open");
            Require(bus.TrySend(BusMsgType::OpenAck, EncodeBusOpenAck(MakeBusOpenOk(cfg.population_id, 1))), "RV OpenAck");
            for (const auto& [seconds, price] : {std::pair{0, 100}, {90, 110}, {120, 121}, {180, 121}}) {
                BusTick tick{};
                tick.pop_ts_ns = start + seconds * kSecond;
                BusSlotTick slot{};
                slot.slot_id = 1;
                const BusPrice mid{price, 0};
                slot.books = {
                    {kFuture, BusBookPatchKind::Keyframe, {{mid, 5}}, {{mid, 5}}},
                    {kCall, BusBookPatchKind::Keyframe, {{{1, 0}, 5}}, {{{1, 0}, 5}}},
                };
                if (seconds >= 90)
                    slot.books.push_back({late, BusBookPatchKind::Keyframe, {{{90, 0}, 5}}, {{{90, 0}, 5}}});
                slot.n_books = static_cast<std::uint32_t>(slot.books.size());
                tick.slots.push_back(std::move(slot));
                Require(bus.TrySend(BusMsgType::Tick, EncodeBusTick(tick)), "RV Tick");
                Require(receive() == BusMsgType::Advance, "RV run emitted orders or failed");
            }
            Require(bus.TrySend(BusMsgType::End, {}), "RV End");
            Require(receive() == BusMsgType::Close, "RV Close");
        });
    Require(result.ok && result.orders == 0, "RV replay failed: " + result.error);
    const auto directory = root / cfg.population_id / "1" / "estimator";
    const auto observed = Read(directory / "observations.tsv");
    const auto grid = std::to_string(start + 60 * kSecond);
    Require(observed.find(grid + "\t" + kFuture + "\t100\t60000\t") != std::string::npos,
            "first crossed grid point used a future quote or lost the visible book");
    Require(observed.find(kCall) == std::string::npos, "RV journal observed option prices");
    Require(!observed.contains(grid + "\t" + late) &&
            observed.contains(std::to_string(start + 120 * kSecond) + "\t" + late),
            "late future appeared on the wrong grid point");
    const auto forecasts = Read(directory / "forecasts.tsv");
    Require(forecasts.contains("\t" + grid + "\t" + grid + "\t" + grid + "\t" +
                               std::to_string(start + 120 * kSecond) + "\t0\t\t60000000000\tok\taccepted\t0\n"),
            "crossed grid forecast must use the grid time and last visible quote");
    Require(forecasts.contains("\toutside_training_scope\toutside_training_scope\t"),
            "late future shared the trained model");
    const auto manifest = Read(directory / "manifest.json");
    Require(manifest.contains("\"parameter_source\": \"fitted\"") &&
            manifest.contains("\"until_ns\": " + std::to_string(start)), "missing RV training provenance");
    const auto scores = Read(directory / "scores.tsv");
    Require(scores.find("\tscored\t") != std::string::npos &&
            scores.find("\tunfinished_horizon\t") != std::string::npos, "RV score statuses");
}

void RvGapRecovery(const std::filesystem::path& root) {
    for (const std::string kind : {"rolling", "fast_slow"}) {
        auto cfg = Config(root, "rv-gap-" + kind);
        cfg.estimator.target = "rv";
        cfg.estimator.models = {{.id = kind, .kind = kind, .min_observations = 2}};
        cfg.estimator.max_quote_age_seconds = 10;
        const auto start = te::CalendarDays(20260611) * 86400 * kSecond + 36000 * kSecond;
        const auto time = [start](int seconds) { return start + seconds * kSecond; };
        const auto result = te::test::RunFeedFixture(cfg, cfg.uds_path, cfg.population_id,
            [&](SpscBus& bus, const auto& receive, const auto&) {
                Require(receive() == BusMsgType::Open, "RV gap Open");
                Require(bus.TrySend(BusMsgType::OpenAck, EncodeBusOpenAck(MakeBusOpenOk(cfg.population_id, 1))), "OpenAck");
                // 180 and 240 cross stale quotes. 300 supplies a fresh base, then two zero returns.
                for (auto [seconds, price] : {std::pair{0, 100}, {60, 101}, {120, 102},
                                             {300, 110}, {360, 110}, {420, 110}}) {
                    BusTick tick{};
                    tick.pop_ts_ns = time(seconds);
                    const BusPrice mid{price, 0};
                    BusSlotTick slot{};
                    slot.slot_id = 1;
                    slot.books = {{kFuture, BusBookPatchKind::Keyframe, {{mid, 5}}, {{mid, 5}}}};
                    slot.n_books = 1;
                    tick.slots.push_back(std::move(slot));
                    Require(bus.TrySend(BusMsgType::Tick, EncodeBusTick(tick)) && receive() == BusMsgType::Advance,
                            "RV gap emitted orders or failed");
                }
                Require(bus.TrySend(BusMsgType::End, {}) && receive() == BusMsgType::Close, "RV gap Close");
            });
        Require(result.ok && !result.orders && !result.trades, "RV gap replay: " + result.error);
        std::istringstream forecasts(Read(root / cfg.population_id / "1" / "estimator" / "forecasts.tsv"));
        std::string row;
        std::getline(forecasts, row);
        for (int seconds = 0; seconds <= 420; seconds += 60) {
            Require(bool(std::getline(forecasts, row)), "missing RV grid point");
            if (seconds == 120) Require(row.contains("\tok\taccepted\t"), "RV did not warm up before gap");
            if (seconds >= 180 && seconds <= 300) {
                const auto request = "\t" + std::to_string(time(seconds)) + "\t";
                if (kind == "rolling") {
                    Require(row.contains(request + "\t\t\t\t\t\twarmup\t"), "rolling retained a stale observation");
                } else {
                    const auto last = std::to_string(time(120));
                    const auto age = std::to_string(time(seconds) - time(120));
                    Require(row.contains(request + last + "\t" + last + "\t" + std::to_string(time(180)) +
                                         "\t" + age + "\t\t" + age + "\tmissing_data\t"),
                            "hold lost the accepted observation or used the recovery quote");
                }
            }
            if (seconds == 360)
                Require(row.contains(kind == "rolling" ? "\twarmup\tmodel_refusal\t" : "\tok\taccepted\t"),
                        "wrong RV recovery warmup");
            if (seconds == 420) {
                Require(row.contains("\tok\taccepted\t"), "RV recovery failed");
                const double variance = std::stod(row.substr(row.rfind('\t') + 1));
                Require(kind == "rolling" ? variance == 0 : variance > 0, "RV history reset or hold failed");
            }
        }
        Require(!std::getline(forecasts, row), "duplicate RV grid point");
    }
}

void CompanionJournalPreservesOrders(const std::filesystem::path& root) {
    auto cfg = Config(root, "strategy-journal");
    cfg.run_task = "strategy";
    cfg.has_strategy = true;
    cfg.smile.dynamics.mode = "disabled";
    cfg.entry_mode = te::EntryMode::ExpectedPnl;
    cfg.exit_mode = te::ExitMode::HoldVsClose;
    cfg.holding_seconds = 3600;
    cfg.rv_bars = 1;
    cfg.qty = cfg.position_limit = 1;
    cfg.hedge_band = 10;
    cfg.hedge_cost.enabled = false;
    cfg.market_time.timezone = "Europe/Berlin";
    cfg.market_time.option_expiry_minute = cfg.market_time.future_expiry_minute = 960;
    cfg.market_time.option_last_trade_minute = cfg.market_time.future_last_trade_minute = 900;
    cfg.estimator.models.push_back({.id = "extra", .kind = "ewma"});
    te::MarketTime clock;
    clock.Configure(cfg.market_time);
    const auto entry = clock.LastTrade(20260615) - 9 * kSecond;
    const auto run = [&](bool enabled) {
        cfg.estimator.enabled = enabled;
        std::vector<std::uint8_t> orders;
        const auto result = te::test::RunFeedFixture(cfg, cfg.uds_path, cfg.population_id,
            [&](SpscBus& bus, const auto& receive, const auto& payload) {
                Require(receive() == BusMsgType::Open, "strategy Open");
                Require(bus.TrySend(BusMsgType::OpenAck, EncodeBusOpenAck(MakeBusOpenOk(cfg.population_id, 1))), "OpenAck");
                for (int i = 0; i < 2; ++i) {
                    BusTick tick{};
                    tick.pop_ts_ns = i ? entry : entry - 60 * kSecond;
                    const BusPrice mid{100, 40 * i};
                    BusSlotTick slot{};
                    slot.slot_id = 1;
                    slot.books = {
                        {kFuture, BusBookPatchKind::Keyframe, {{mid, 5}}, {{mid, 5}}},
                        {kCall, BusBookPatchKind::Keyframe, {{{0, 45}, 5}}, {{{0, 45}, 5}}},
                    };
                    slot.n_books = 2;
                    tick.slots.push_back(std::move(slot));
                    Require(bus.TrySend(BusMsgType::Tick, EncodeBusTick(tick)), "strategy Tick");
                    if (i) {
                        Require(receive() == BusMsgType::OrderBatch, "strategy did not trade");
                        orders = payload;
                        Require(bus.TrySend(BusMsgType::OrdersAck,
                            EncodeBusOrdersAck({.status = AckStatus::Ok, .message = {}})), "OrdersAck");
                    }
                    Require(receive() == BusMsgType::Advance, "strategy Advance");
                }
                Require(bus.TrySend(BusMsgType::End, {}) && receive() == BusMsgType::Close, "strategy Close");
            });
        Require(result.ok && result.orders == 1, "strategy replay failed: " + result.error);
        return orders;
    };
    const auto baseline = run(false);
    Require(run(true) == baseline, "companion journal changed strategy order");
    const auto forecasts = Read(root / cfg.population_id / "1" / "estimator" / "forecasts.tsv");
    Require(forecasts.contains("\tpersistence\t") && forecasts.contains("\textra\t"),
            "strategy journal lost its model catalog");
}

void CannotMixJournalModels(const std::filesystem::path& root) {
    auto settings = Config(root, "bindings").estimator;
    const auto clock = [] { return te::estimator::Timestamp{kSecond}; };
    const auto times = [] { return te::estimator::SourceTimes{}; };
    auto option = te::estimator::MakeIvEstimator(settings.models.front(), clock);
    te::EstimatorJournal iv;
    te::EstimatorObservation call;
    call.instrument.option_id = kCall;
    call.instrument.strike = 100;
    call.instrument.right = 'C';
    Require(iv.Begin((root / "internal-iv").string(), settings) && iv.OnSample(kSecond, {&call, 1}),
            "failed to initialize internal IV model");
    Require(!iv.Bind(kPut, *option, times), "IV journal switched from internal to external models");

    settings.target = "rv";
    settings.models = {{.id = "rv", .kind = "rolling"}};
    auto future = te::estimator::MakeRvEstimator(settings.models.front(), 60, kFuture, clock);
    te::RvJournal rv;
    te::RvObservation row;
    row.future_id = kFuture;
    row.expiry = 20260615;
    row.last_trade_ns = 120 * kSecond;
    Require(rv.Begin((root / "internal-rv").string(), settings) && rv.OnSample(kSecond, {&row, 1}),
            "failed to initialize internal RV model");
    Require(!rv.Bind("FCEU_20260616", *future, times), "RV journal switched from internal to external models");
}

using namespace std::chrono_literals;
using namespace te::estimator;

template<class Input>
struct Trace {
    std::vector<Input> observations;
    std::vector<GapEvent> gaps;
    bool stale = false;
};

template<class Input>
struct Probe {
    using Observation = Input;
    using Prediction = typename Input::Prediction;
    Trace<Input>& trace;
    bool request = true;
    bool spread = false;

    FeatureRequirements Requirements() const {
        if constexpr (std::same_as<Input, IvObservation>) return {.iv_mid = request};
        return {.log_return = request, .spread = spread};
    }
    bool Observe(const Input& obs) { trace.observations.push_back(obs); return true; }
    void OnGap(const GapEvent& gap) { trace.gaps.push_back(gap); }
    void Reset() { trace = {}; }
    bool Ready() const { return !trace.observations.empty(); }
    std::optional<Timestamp> LastObservation() const {
        if (!Ready()) return {};
        return trace.observations.back().time;
    }
    std::expected<Prediction, ForecastError> Forecast(const ForecastRequest&) const {
        if (trace.stale) return std::unexpected(ForecastError::Stale);
        return Prediction{0.25};
    }
};

te::SlotBooks Snapshot(std::uint64_t time, int price, const std::string& future = kFuture) {
    te::Books books;
    const std::string ids[]{future, kCall, kPut};
    books.Prepare(1, ids);
    for (auto& book : books.At(1).books) {
        const BusPrice mid = book.component_id == future ? BusPrice{price, 0} : BusPrice{0, 10};
        book.bids = book.asks = {{mid, 5}};
        book.bid_time_ns = book.ask_time_ns = time;
    }
    return books.At(1);
}

// A resumed segment carries rows referenced by outstanding forecasts. Compare
// by ID, including source times and statuses, ignoring only RV wall clock cost.
using JournalRows = std::map<std::uint64_t, std::string>;
JournalRows Rows(const std::filesystem::path& path) {
    std::istringstream input(Read(path));
    std::string row;
    std::getline(input, row);
    const auto compute = row.find("\tforecast_compute_ns\t");
    const auto fields = std::count(row.begin(), row.begin() + std::min(compute, row.size()), '\t') + 1;
    JournalRows rows;
    while (std::getline(input, row)) {
        if (compute != std::string::npos) {
            std::size_t begin = 0;
            for (int i = 0; i < fields; ++i) begin = row.find('\t', begin) + 1;
            row.erase(begin, row.find('\t', begin) - begin);
        }
        Require(rows.emplace(std::stoull(row), row).second, "duplicate row in " + path.string());
    }
    return rows;
}

void SurfaceFeed(const std::filesystem::path& root) {
    auto cfg = Config(root, "surface-feed");
    cfg.estimator.target = "surface";
    cfg.estimator.models = {{.id = "surface", .kind = "surface_persistence", .min_observations = 1}};
    cfg.estimator.surface_k = {-0.05, 0, 0.05};
    cfg.estimator.max_quote_age_seconds = 30;
    te::EstimatorFeed feed;
    Require(feed.Begin(cfg).has_value(), "surface begin");
    const auto start = te::CalendarDays(20260611) * kSecond * 86400 + 36000 * kSecond;
    const auto original = "FCEU_20260616";
    for (int i = 0; i <= 5; ++i) {
        const auto now = start + i * 60 * kSecond;
        // The exact-maturity future arrives after the option has been pinned.
        auto books = Snapshot(i == 5 ? now - 31 * kSecond : now, 100, i == 2 ? kFuture : original);
        if (i == 1) books = {};
        Require(feed.OnTick(books, now).has_value(), "surface tick");
    }
    Require(feed.Finish(start + 300 * kSecond).has_value(), "surface finish");
    const auto dir = root / cfg.population_id / std::to_string(cfg.slot_id) / "estimator";
    const auto instruments = Read(dir / "instruments.tsv");
    Require(instruments.contains(original) && !instruments.contains(kFuture), "surface future replaced");
    const auto obs = Rows(dir / "observations.tsv");
    Require(obs.size() == 18 && obs.at(1).ends_with("\toutside_range") && obs.at(2).ends_with("\tok") &&
            obs.at(5).ends_with("\tmissing_instrument") && obs.at(8).ends_with("\tmissing_instrument") &&
            obs.at(11).ends_with("\tok") && obs.at(17).ends_with("\tstale_quote"), "surface gaps or recovery");
    const auto scores = Rows(dir / "scores.tsv");
    Require(scores.at(2).contains("\tmissing_target_node\t") && scores.at(11).contains("\tscored\t") &&
            scores.at(14).contains("\tmissing_target_node\t"), "surface used missing or stale fact");
    cfg.estimator.checkpoint_out = "unsupported.json";
    te::EstimatorFeed invalid;
    Require(!invalid.Begin(cfg) && Rows(dir / "scores.tsv") == scores, "invalid config erased surface scores");

    cfg.estimator.checkpoint_out.clear();
    cfg.estimator.max_quote_age_seconds = 120;
    cfg.population_id = "surface-open";
    cfg.market_time.open_minute = 10 * 60;
    cfg.market_time.close_minute = 17 * 60;
    te::EstimatorFeed opening;
    Require(opening.Begin(cfg).has_value(), "surface session begin");
    for (int i = 0; i < 3; ++i) {
        const auto now = start + i * 60 * kSecond;
        auto books = Snapshot(now, 100);
        for (auto& book : books.books) {
            if ((i == 0 && book.component_id != kFuture) || (i == 1 && book.component_id == kFuture))
                book.bid_time_ns = start - 60 * kSecond;
        }
        Require(opening.OnTick(books, now).has_value(), "surface opening tick");
    }
    Require(opening.Finish(start + 120 * kSecond).has_value(), "surface session finish");
    const auto recorded = Rows(root / cfg.population_id / std::to_string(cfg.slot_id) / "estimator/forecasts.tsv");
    Require(recorded.at(2).ends_with("\tprevious_session_quote") &&
            recorded.at(5).ends_with("\tprevious_session_quote") && recorded.at(8).ends_with("\tok"),
            "surface used quotes from before the session or failed to recover");
}

void CompareSegments(const std::filesystem::path& full, const std::filesystem::path& first,
                     const std::filesystem::path& second) {
    for (const std::string name : {"observations.tsv", "forecasts.tsv", "scores.tsv"}) {
        auto combined = Rows(first / name);
        const auto resumed = Rows(second / name);
        for (const auto& [id, row] : resumed) {
            auto [existing, inserted] = combined.try_emplace(id, row);
            if (inserted) continue;
            if (name == "scores.tsv") {
                Require(existing->second.contains("\tunfinished_horizon\t"), "settled forecast scored twice");
                existing->second = row;
            } else Require(existing->second == row, "changed carried row in " + name);
        }
        Require(combined == Rows(full / name), "different " + name + " after resume at " + second.string());
    }
}

enum class QuoteFrame { Empty, Seed, Update };

te::FeedResult ReplayQuotes(const te::Config& cfg, bool source_keyframes,
                            std::initializer_list<std::pair<std::uint64_t, QuoteFrame>> frames,
                            bool expect_rejection = false,
                            std::optional<std::uint64_t> source_time = {}) {
    const BusBookUpdate quote{kFuture, BusBookPatchKind::Keyframe, {{{100, 0}, 1}}, {{{101, 0}, 1}}, source_time};
    return te::test::RunFeedFixture(cfg, cfg.uds_path, cfg.population_id,
        [&](SpscBus& bus, const auto& receive, const auto& payload) {
            Require(receive() == BusMsgType::Open, "missing Open");
            BusOpen open;
            Require(DecodeBusOpen(payload.data(), payload.size(), open) &&
                    open.slot_observations == source_time.has_value(), "wrong slot observation negotiation");
            auto ack = MakeBusOpenOk(cfg.population_id, 1);
            if (source_keyframes) ack.message = "source_snapshot_keyframes=true";
            Require(bus.TrySend(BusMsgType::OpenAck, EncodeBusOpenAck(ack)), "OpenAck failed");
            if (expect_rejection) {
                Require(receive() == BusMsgType::Close, "feed mode changed without Close");
                return;
            }
            for (const auto& [now, frame] : frames) {
                BusTick tick{};
                tick.pop_ts_ns = now;
                tick.slots.push_back({.slot_id = cfg.slot_id, .books = {}, .trades = {}});
                if (frame == QuoteFrame::Seed) {
                    tick.books = {quote};
                    tick.n_books = 1;
                } else if (frame == QuoteFrame::Update) {
                    tick.slots.front().books = {quote};
                    tick.slots.front().n_books = 1;
                }
                Require(bus.TrySend(BusMsgType::Tick, EncodeBusTick(tick)), "Tick failed");
                Require(receive() == BusMsgType::Advance, "missing Advance");
            }
            Require(bus.TrySend(BusMsgType::End, {}), "End failed");
        }, source_time ? kSourceTimestamps : "");
}

void RejectWrongSourceTime(const std::filesystem::path& root, bool negotiated, bool shared) {
    const auto cfg = Config(root, negotiated ? "missing-source" : "unexpected-source");
    const auto result = te::test::RunFeedFixture(cfg, cfg.uds_path, cfg.population_id,
        [&](SpscBus& bus, const auto& receive, const auto&) {
            Require(receive() == BusMsgType::Open, "missing Open");
            Require(bus.TrySend(BusMsgType::OpenAck, EncodeBusOpenAck(MakeBusOpenOk(cfg.population_id, 1))),
                    "OpenAck failed");
            BusTick tick;
            tick.pop_ts_ns = 100 * kSecond;
            tick.slots.push_back({.slot_id = cfg.slot_id, .books = {}, .trades = {}});
            BusBookUpdate quote{kFuture, BusBookPatchKind::Keyframe, {{{100, 0}, 1}}, {{{101, 0}, 1}}};
            if (!negotiated) quote.source_ts_ns = 0;
            if (shared) {
                tick.n_books = 1;
                tick.books.push_back(quote);
            } else {
                tick.slots.front().n_books = 1;
                tick.slots.front().books.push_back(quote);
            }
            Require(bus.TrySend(BusMsgType::Tick, EncodeBusTick(tick)), "Tick failed");
            Require(receive() == BusMsgType::Close, "accepted a book with the wrong timestamp mode");
        }, negotiated ? kSourceTimestamps : "");
    Require(!result.ok && result.ticks == 0 && !result.books.Find(cfg.slot_id, kFuture) &&
            result.error.contains(negotiated ? "missing source_ts_ns" : "unexpected source_ts_ns"),
            "timestamp mismatch did not fail before applying the tick");
}

void CheckpointTimeVersions() {
    using te::checkpoint::Archive;
    auto legacy = Archive::Create(0);
    legacy.Match("source_timestamps", false);
    Require(!Archive::Parse(legacy.Dump()).SourceTimestamps(), "v1 rejected explicit delivery time");

    auto draft = Archive::Create(0);
    draft.Match("source_timestamps", true);
    for (const auto& invalid : {draft.Dump(), std::string{R"({"version":2})"},
                                std::string{R"({"version":2,"source_timestamps":false})"}}) {
        try {
            Archive::Parse(invalid);
        } catch (const std::runtime_error& error) {
            Require(std::string_view(error.what()).contains("incompatible version"), error.what());
            continue;
        }
        throw std::runtime_error("accepted inconsistent checkpoint version and timestamp mode");
    }
}

void OvernightQuoteAge(const std::filesystem::path& root) {
    auto cfg = Config(root, "overnight");
    cfg.delta_ns = 30'000'000;
    cfg.md_lag_ns = 60'000'000;
    cfg.step_ns = 100'000'000;
    constexpr auto before = 100 * kSecond + 80'000'000;
    constexpr auto morning = (100 + 8 * 3600) * kSecond;
    cfg.estimator.checkpoint_out = (root / "overnight.json").string();
    const auto saved = ReplayQuotes(cfg, true, {{morning, QuoteFrame::Update}}, false, before);
    Require(saved.ok, saved.error);
    auto source = te::checkpoint::Archive::Parse(Read(cfg.estimator.checkpoint_out));
    source.Match("version", 2);
    source.Match("source_timestamps", true);
    const auto* book = saved.books.Find(cfg.slot_id, kFuture);
    Require(book && book->ask_time_ns == before && !book->fresh(morning, 60 * kSecond),
            "delayed snapshot became fresh overnight");

    cfg.estimator.start = "resume";
    cfg.estimator.checkpoint_in = std::exchange(cfg.estimator.checkpoint_out, {});
    const auto resumed = ReplayQuotes(cfg, true, {{morning + kSecond, QuoteFrame::Empty}}, false, before);
    Require(resumed.ok, resumed.error);
    book = resumed.books.Find(cfg.slot_id, kFuture);
    Require(book && book->bid_time_ns == before && book->ask_time_ns == before,
            "checkpoint lost the source time");
    const auto legacy = ReplayQuotes(cfg, true, {}, true);
    Require(!legacy.ok && legacy.ticks == 0 && legacy.error.contains("source_timestamps"),
            "resumed a source-time checkpoint with delivery times");
}

void CheckpointQuoteAge(const std::filesystem::path& root) {
    constexpr auto first = 100 * kSecond, last = 240 * kSecond, max_age = 120 * kSecond;
    for (bool source_keyframes : {false, true}) {
        auto cfg = Config(root, source_keyframes ? "source-quotes" : "change-quotes");
        cfg.delta_ns = 1;
        cfg.md_lag_ns = 0;
        cfg.step_ns = -1;
        const auto second = source_keyframes ? QuoteFrame::Update : QuoteFrame::Empty;
        const auto continuous = ReplayQuotes(cfg, source_keyframes, {{first, QuoteFrame::Seed}, {last, second}});
        Require(continuous.ok, continuous.error);
        cfg.estimator.checkpoint_out = (root / "quotes.json").string();
        const auto saved = ReplayQuotes(cfg, source_keyframes, {{first, QuoteFrame::Seed}});
        Require(saved.ok, saved.error);
        auto legacy = te::checkpoint::Archive::Parse(Read(cfg.estimator.checkpoint_out));
        legacy.Match("version", 1);
        Require(!legacy.Has("source_timestamps"), "changed the legacy checkpoint layout");
        cfg.estimator.start = "resume";
        cfg.estimator.checkpoint_in = std::exchange(cfg.estimator.checkpoint_out, {});
        const auto resumed = ReplayQuotes(cfg, source_keyframes, {{last, QuoteFrame::Seed}});
        Require(resumed.ok, resumed.error);
        for (const auto* result : {&continuous, &resumed}) {
            const auto* book = result->books.Find(cfg.slot_id, kFuture);
            const auto expected = source_keyframes ? last : first;
            Require(book && book->bid_time_ns == expected && book->ask_time_ns == expected &&
                    book->fresh(last, max_age) == source_keyframes, "incorrect age of a repeated quote");
        }
        const auto rejected = ReplayQuotes(cfg, !source_keyframes, {}, true);
        Require(!rejected.ok && rejected.ticks == 0 && rejected.error.contains("source_snapshot_keyframes"),
                "resume accepted a different feed mode");
        const auto source = ReplayQuotes(cfg, source_keyframes, {}, true, first);
        Require(!source.ok && source.ticks == 0 && source.error.contains("source_timestamps"),
                "resumed a delivery-time checkpoint with source times");
    }
}

void LaggedResumeDoesNotRefreshOnEmptyTick(const std::filesystem::path& root) {
    auto cfg = Config(root, "lagged-quotes");
    cfg.delta_ns = 1;
    cfg.md_lag_ns = 20 * kSecond;
    cfg.step_ns = -1;
    constexpr auto boundary = 150 * kSecond, last = 300 * kSecond, max_age = 120 * kSecond;
    // The 150s snapshot first becomes visible on the 300s tick in a continuous session.
    const auto continuous = ReplayQuotes(cfg, true, {{100 * kSecond, QuoteFrame::Empty},
                                                      {130 * kSecond, QuoteFrame::Seed},
                                                      {boundary, QuoteFrame::Update}, {last, QuoteFrame::Update}});
    Require(continuous.ok, continuous.error);
    const auto* fresh = continuous.books.Find(cfg.slot_id, kFuture);
    Require(fresh && fresh->bid_time_ns == last && fresh->ask_time_ns == last && fresh->fresh(last, max_age),
            "newly visible quote did not refresh both sides");

    cfg.estimator.checkpoint_out = (root / "lagged-quotes.json").string();
    const auto saved = ReplayQuotes(cfg, true, {{100 * kSecond, QuoteFrame::Empty},
                                                {130 * kSecond, QuoteFrame::Seed}, {boundary, QuoteFrame::Update}});
    Require(saved.ok, saved.error);
    cfg.estimator.start = "resume";
    cfg.estimator.checkpoint_in = std::exchange(cfg.estimator.checkpoint_out, {});
    // A fresh venue has only the 300s snapshot, still hidden by the lag.
    const auto resumed = ReplayQuotes(cfg, true, {{last, QuoteFrame::Empty}});
    Require(resumed.ok, resumed.error);
    const auto* stale = resumed.books.Find(cfg.slot_id, kFuture);
    Require(stale && stale->bid_time_ns == boundary && stale->ask_time_ns == boundary &&
            !stale->fresh(last, max_age), "empty tick refreshed a restored quote");
}

void CheckpointReplay(const std::filesystem::path& root, const std::string& target, bool ensemble = false) {
    using te::checkpoint::Archive;
    const bool rv = target == "rv";
    const auto name = target + (ensemble ? "-mix" : "");
    auto cfg = Config(root, "checkpoint-" + name);
    cfg.estimator.target = target;
    cfg.estimator.max_quote_age_seconds = 45;
    cfg.estimator.horizons_seconds = {60, 120};
    // At 150s the shortest IV target is due, but the next sample (210s)
    // has not yet made it available. Only the continuation can settle it.
    if (!rv) cfg.estimator.horizons_seconds.push_back(30);
    cfg.estimator.forecast_seconds = 120;
    cfg.estimator.models = {{.id = target, .kind = rv ? "fast_slow" : "mean_reversion", .min_observations = 2}};
    if (ensemble) {
        cfg.estimator.models.push_back({.id = "ema", .kind = "ewma", .min_observations = 1});
        cfg.estimator.ensemble = te::EnsembleSettings{"mix", {{target, 2}, {"ema", 3}}};
    }
    const auto start = te::CalendarDays(20260611) * 86400 * kSecond + 36000 * kSecond;
    const auto time = [start](int seconds) { return start + seconds * kSecond; };
    const auto directory = [&] { return root / cfg.population_id / "1" / "estimator"; };
    const auto run = [&](te::EstimatorFeed& feed, int after, int until) {
        te::SlotBooks books;
        // A closer future arrives between samples. IV must stay on the
        // original maturity. RV must see the 150s books at the 180s sample.
        for (int sec : {0, 60, 120, 150, 210, 240, 300, 360, 420, 480, 540, 600}) {
            if (sec <= after || sec > until) continue;
            const auto stamp = time(sec == 300 ? 240 : sec);
            constexpr auto original = "FCEU_20260616";
            std::vector<std::string> ids{original, kCall, kPut};
            if (sec >= 150) ids.emplace_back(kFuture);
            te::Books frame;
            frame.Prepare(1, ids);
            books = frame.At(1);
            for (auto& book : books.books) {
                auto price = BusPrice{0, 10 + sec / 30};
                if (book.component_id == original) price = {100, sec / 30};
                if (book.component_id == kFuture) price = {120, 0};
                book.bids = book.asks = {{price, 5}};
                book.bid_time_ns = stamp - kSecond;
                book.ask_time_ns = stamp;
            }
            if (auto status = feed.OnTick(books, time(sec)); !status) throw std::runtime_error(status.error());
        }
        return books;
    };
    const auto full = directory();
    {
        te::EstimatorFeed feed;
        Require(feed.Begin(cfg).has_value(), "continuous begin");
        run(feed, -1, 600);
        Require(feed.Finish(time(600)).has_value(), "continuous finish");
    }
    Require(Read(full / "forecasts.tsv").contains("\tok\taccepted\t") &&
            Read(full / "observations.tsv").contains("\tstale_quote") &&
            Read(full / "scores.tsv").contains("\tscored\t"), "incomplete checkpoint test tape");
    if (ensemble) {
        const auto manifest = Read(full / "manifest.json");
        auto unfiltered = cfg;
        unfiltered.estimator.models.push_back({.id = "extra", .kind = "ewma"});
        te::EstimatorFeed invalid;
        Require(!invalid.Begin(unfiltered) && Read(full / "manifest.json") == manifest,
                "unfiltered ensemble catalog must be rejected before clearing the previous journal");
    }
    // Warmup, outstanding targets off-grid, ready state, stale gap and recovery.
    for (int split : {60, 150, 240, 300, 360}) {
        cfg.population_id = name + "-before-" + std::to_string(split);
        const auto first = directory();
        te::EstimatorFeed before;
        auto source = cfg;
        source.estimator.checkpoint_out = "state.json";
        Require(before.Begin(source).has_value(), "first begin");
        const auto books = run(before, -1, split);
        auto output = Archive::Create(time(split));
        before.Checkpoint(output, books);
        const auto saved = output.Dump();
        Require(before.Finish(time(split)).has_value(), "first finish");
        cfg.population_id = name + "-after-" + std::to_string(split);
        te::EstimatorFeed after;
        auto continuation = cfg;
        continuation.estimator.start = "resume";
        continuation.estimator.checkpoint_in = source.estimator.checkpoint_out;
        Require(after.Begin(continuation).has_value(), "second begin");
        auto input = Archive::Parse(saved);
        after.Checkpoint(input, books);
        auto roundtrip = Archive::Create(time(split));
        after.Checkpoint(roundtrip, books);
        Require(roundtrip.Dump() == saved, "restoring changed checkpoint state for " + cfg.population_id);
        Require(!after.OnTick(books, time(split) - 1), "accepted tick before checkpoint");
        // Off-grid continuation must rebuild visible prices from the
        // checkpoint alone. Other cases also exercise a repeated boundary.
        if (split != 150) Require(after.OnTick(books, time(split)).has_value(), "boundary replay");
        run(after, split, 600);
        Require(after.Finish(time(600)).has_value(), "second finish");
        CompareSegments(full, first, directory());

        if (split != 150) continue;
        cfg.population_id = name + "-foreign";
        te::EstimatorFeed foreign;
        Require(foreign.Begin(cfg).has_value(), "foreign begin");
        auto invalid = Archive::Parse(saved);
        bool rejected = false;
        try {
            foreign.Checkpoint(invalid, Snapshot(time(split), 100));
        } catch (const std::runtime_error&) {
            rejected = true;
        }
        Require(rejected, "missing original future accepted");
    }
}

void IvInputs(const std::filesystem::path& root) {
    auto cfg = Config(root, "typed-iv");
    cfg.estimator.max_quote_age_seconds = 10;
    const auto t = te::CalendarDays(20260612) * kSecond * 86400 + 36000 * kSecond;
    const Timestamp now{t + 45 * kSecond};
    const auto clock = [now] { return now; };
    Trace<IvObservation> a, b, time_only;
    EstimatorAdapter first(Probe<IvObservation>{a}, clock);
    EstimatorAdapter second(Probe<IvObservation>{b}, clock);
    EstimatorAdapter third(Probe<IvObservation>{time_only, false}, clock);
    te::EstimatorInputs inputs(cfg);
    const auto& times = inputs.Bind(kCall, first);
    inputs.Bind(kCall, second);
    inputs.Bind(kPut, third);
    try {
        inputs.Bind(kPut, first);
        Require(false, "same model bound to two contracts");
    } catch (const std::invalid_argument&) {}

    auto books = Snapshot(t, 100, "FCEU_20260616");
    books.books[0].bid_time_ns = t - 3 * kSecond;
    books.books[1].ask_time_ns = t - 10 * kSecond;
    Require(inputs.OnTick(books, t) && inputs.OnTick(books, t), "IV initial tick");
    Require(a.observations.size() == 1 && b.observations.size() == 1 && a.observations[0].iv_mid &&
            a.observations[0].iv_mid == b.observations[0].iv_mid && inputs.computations().iv_mid == 1,
            "shared IV or repeated tick computed twice");
    Require(time_only.observations.size() == 1 && !time_only.observations[0].iv_mid,
            "unrequested IV computed");

    using enum te::ConsumerStatus;
    for (const auto& result : {first.Forecast(5min), first.ForecastAt(now, 5min)}) {
        const auto ages = times.Check(result, 30s);
        Require(ages.observation == 45s && ages.option_quote == 55s && ages.future_quote == 48s,
                "age must use observation and oldest quote sides");
        Require(ages.status == TooOld && times.Check(result, 60s).status == Accepted &&
                times.Check(result, 45s).status == Accepted && times.Check(result, 30s).status == TooOld &&
                result.prediction && result.prediction->iv == 0.25, "consumer changed original result");
    }
    const auto overflow = times.Check(first.ForecastAt({t + (1ULL << 63)}, 5min), 30s);
    Require(!overflow.observation && !overflow.option_quote && !overflow.future_quote &&
            overflow.status == TooOld, "unrepresentable ages passed the consumer limit");
    const auto boundary = times.Check(first.ForecastAt({t + Duration::max().count()}, 5min), Duration::max());
    Require(boundary.observation == Duration::max() && !boundary.option_quote && !boundary.future_quote &&
            boundary.status == Accepted, "largest representable age rejected");
    a.stale = true;
    const auto refused = first.Forecast(5min);
    Require(times.Check(refused, 30s).status == ModelRefusal && times.Check(refused, 60s).status == ModelRefusal &&
            refused.prediction == std::unexpected(ForecastError::Stale) && a.gaps.empty() &&
            a.observations.size() == 1, "consumer overrode model refusal or triggered a gap");

    Require(inputs.OnTick(Snapshot(t + 60 * kSecond, 100), t + 60 * kSecond).has_value(), "IV pin");
    Require(a.observations.size() == 1 && a.gaps.size() == 1 && a.gaps[0].reason == GapReason::MissingData,
            "new maturity silently replaced the pinned future");
    const auto next = t + 120 * kSecond;
    auto stale = Snapshot(next, 100, "FCEU_20260616");
    stale.books[1].bid_time_ns = next - 10 * kSecond - 1;
    stale.books[0].ask_time_ns.reset();
    Require(inputs.OnTick(stale, next) && a.gaps.size() == 2 && a.gaps.back().reason == GapReason::StaleQuote,
            "stale quote must take precedence over missing data");
}

void SharedRvFeatures(const std::filesystem::path& root) {
    auto cfg = Config(root, "shared-rv-features");
    cfg.estimator.target = "rv";
    cfg.estimator.max_quote_age_seconds = 60;
    Trace<RvObservation> a, b, control;
    const auto clock = [] { return Timestamp{60 * kSecond}; };
    using Adapter = EstimatorAdapter<Probe<RvObservation>, decltype(clock)>;
    std::vector<EnsembleMember<RvObservation>> members;
    members.push_back({"ret", 1, std::make_unique<Adapter>(Probe<RvObservation>{a}, clock)});
    members.push_back({"both", 2, std::make_unique<Adapter>(Probe<RvObservation>{b, true, true}, clock)});
    auto mix = MakeRvEnsemble(std::move(members), clock);
    te::EstimatorInputs inputs(cfg), standalone(cfg);
    EstimatorAdapter only_return(Probe<RvObservation>{control}, clock);
    inputs.Bind(kFuture, *mix);
    standalone.Bind(kFuture, only_return);
    for (auto* stream : {&inputs, &standalone}) {
        auto prior = Snapshot(0, 100);
        prior.books.front().asks.front().price.whole = 102;
        // The arriving book has zero spread. The crossed sample must use the previous book.
        Require(stream->OnTick(prior, 0) && stream->OnTick(Snapshot(90 * kSecond, 120), 90 * kSecond),
                "RV ensemble sampling failed");
    }
    for (auto horizon : {1min, 2min}) {
        const auto result = mix->Forecast(horizon);
        Require(result.prediction && result.members.size() == 2, "missing ensemble forecasts");
    }
    Require(a.observations.size() == 1 && b.observations.size() == 1 && control.observations.size() == 1,
            "wrong number of updates per model");
    Require(a.observations[0].log_return == 0. && b.observations[0].log_return == 0. &&
            !a.observations[0].spread && b.observations[0].spread == 2. && !control.observations[0].spread,
            "wrong spread or return in typed observation");
    Require(inputs.computations().log_return == 1 && inputs.computations().spread == 1 &&
            standalone.computations().log_return == 1 && !standalone.computations().spread,
            "duplicate or unrequested RV features");
}

void RvInputs(const std::filesystem::path& root) {
    auto cfg = Config(root, "typed-rv");
    cfg.estimator.target = "rv";
    cfg.estimator.max_quote_age_seconds = 60;
    const auto run = [&](int recovery) {
        Trace<RvObservation> a, b;
        const auto clock = [] { return Timestamp{0}; };
        EstimatorAdapter first(Probe<RvObservation>{a}, clock);
        EstimatorAdapter second(Probe<RvObservation>{b}, clock);
        te::EstimatorInputs inputs(cfg);
        inputs.Bind(kFuture, first);
        inputs.Bind(kFuture, second);
        const auto tick = [&](int sec, int price) {
            const auto time = sec * kSecond;
            auto books = Snapshot(time, price);
            if (!price) books.books[0].asks.clear();
            Require(inputs.OnTick(books, time).has_value(), "typed RV tick");
        };
        tick(0, 100);
        tick(90, 110);
        tick(120, 121);
        tick(120, 121);
        tick(180, 0);
        tick(240, 0);
        tick(recovery, 80);
        tick(recovery + 60, 88);
        Require(a.observations.size() == 3 && b.observations.size() == 3 &&
                inputs.computations().log_return == 3 && !inputs.computations().iv_mid,
                "wrong number of RV updates or computations");
        Require(a.observations[0].time.ns == 60 * kSecond && a.observations[0].future_quote == Timestamp{0} &&
                a.observations[0].log_return == 0. && a.observations[1].log_return == std::log1p(0.21),
                "crossed grid point saw a future quote");
        Require(a.observations.back().time.ns == (recovery + 60) * kSecond &&
                a.observations.back().log_return == std::log1p(0.1), "did not rebase after gap");
        Require(a.gaps.size() == static_cast<std::size_t>((recovery - 120) / 60), "missing RV gap segments");
        for (std::size_t i = 0; i < a.gaps.size(); ++i) {
            const auto& gap = a.gaps[i];
            Require(gap.reason == GapReason::MissingData && gap.from.ns == (120 + 60 * i) * kSecond &&
                    gap.to.ns == gap.from.ns + 60 * kSecond, "gap overlaps or reveals future recovery");
        }
    };
    run(300);
    run(360);

    Trace<RvObservation> a;
    EstimatorAdapter model(Probe<RvObservation>{a}, [] { return Timestamp{0}; });
    te::EstimatorInputs inputs(cfg);
    inputs.Bind(kFuture, model);
    Require(inputs.OnTick(Snapshot(0, 100), 0) &&
            inputs.OnTick(Snapshot(90 * kSecond, 110), 90 * kSecond, true) &&
            inputs.OnTick(Snapshot(120 * kSecond, 121), 120 * kSecond) &&
            a.observations.size() == 1 && a.observations[0].log_return == 0. &&
            a.gaps.size() == 1 && a.gaps[0].reason == GapReason::TradingHalt && a.gaps[0].from.ns == 60 * kSecond,
            "halt between steps lost or leaked into earlier grid point");
    const auto halt = 180 * kSecond;
    const auto restart = 240 * kSecond;
    Require(inputs.OnTick(Snapshot(halt, 110), halt, true) && inputs.OnTick(Snapshot(halt, 110), halt, true) &&
            inputs.OnTick(Snapshot(restart, 100), restart) && inputs.OnTick(Snapshot(restart, 110), restart) &&
            inputs.OnTick(Snapshot(330 * kSecond, 121), 330 * kSecond) &&
            a.gaps.size() == 3 && a.gaps[1].reason == GapReason::TradingHalt &&
            a.gaps[2].reason == GapReason::MissingData && a.gaps[2].from.ns == halt && a.gaps[2].to.ns == restart &&
            a.observations.size() == 2 && a.observations.back().time.ns == 300 * kSecond &&
            a.observations.back().log_return == std::log1p(0.1), "halt replay or equal-time book update mishandled");
}

void CalendarGaps(const std::filesystem::path& root) {
    auto cfg = Config(root, "calendar");
    cfg.market_time.weekdays_only = true;
    cfg.market_time.open_minute = 9 * 60;
    cfg.market_time.close_minute = 17 * 60;
    cfg.estimator.target = "rv";
    cfg.estimator.sample_seconds = 86400;
    const auto thursday = te::CalendarDays(20260611) * kSecond * 86400 + 36000 * kSecond;
    const auto friday = thursday + 86400 * kSecond;
    Trace<RvObservation> rv;
    EstimatorAdapter model(Probe<RvObservation>{rv}, [] { return Timestamp{0}; });
    te::EstimatorInputs grid(cfg);
    grid.Bind(kFuture, model);
    Require(grid.OnTick(Snapshot(thursday, 100), thursday) && grid.OnTick(Snapshot(friday, 101), friday) &&
            rv.observations.empty() && rv.gaps.size() == 1 && rv.gaps[0].reason == GapReason::Overnight,
            "RV bridged an overnight close without intermediate ticks");

    cfg.estimator.target = "iv";
    cfg.estimator.sample_seconds = 60;
    cfg.market_time.option_close_minute = 16 * 60;
    Trace<IvObservation> iv;
    EstimatorAdapter option(Probe<IvObservation>{iv}, [] { return Timestamp{0}; });
    te::EstimatorInputs inputs(cfg);
    inputs.Bind(kCall, option);
    const auto close = friday + 6 * 3600 * kSecond;
    const auto monday = friday + 3 * 86400 * kSecond;
    const auto books = Snapshot(friday, 100);
    Require(inputs.OnTick(books, friday) && inputs.OnTick(books, close) &&
            inputs.OnTick(books, close + 60 * kSecond, true) && inputs.OnTick(books, close + 60 * kSecond, true) &&
            inputs.OnTick(Snapshot(monday, 100), monday),
            "calendar ticks");
    Require(iv.gaps.size() == 3 && iv.gaps[0].reason == GapReason::SessionBreak &&
            iv.gaps[1].reason == GapReason::TradingHalt && iv.gaps[2].reason == GapReason::Weekend &&
            iv.observations.size() == 2, "calendar, confirmed halt and stale quote priority");
}

void EmptyDumpDirectory(const std::filesystem::path& root) {
    auto cfg = Config(root, "iv-default-dump");
    cfg.dump_dir.clear();
    cfg.smile.dynamics.mode = "disabled";
    const auto previous = std::filesystem::current_path();
    struct RestoreDirectory {
        std::filesystem::path path;
        ~RestoreDirectory() { std::filesystem::current_path(path); }
    } restore{previous};
    std::filesystem::current_path(root);
    const auto result = te::test::RunFeedFixture(cfg, cfg.uds_path, cfg.population_id,
        [&](SpscBus& bus, const auto& receive, const auto&) {
            Require(receive() == BusMsgType::Open, "default dump Open");
            Require(bus.TrySend(BusMsgType::OpenAck, EncodeBusOpenAck(MakeBusOpenOk(cfg.population_id, 1))), "default dump OpenAck");
            BusTick tick{};
            tick.pop_ts_ns = kSecond;
            BusSlotTick slot{};
            slot.slot_id = 1;
            tick.slots.push_back(std::move(slot));
            Require(bus.TrySend(BusMsgType::Tick, EncodeBusTick(tick)), "default dump Tick");
            Require(receive() == BusMsgType::Advance, "default dump Advance");
            Require(bus.TrySend(BusMsgType::End, {}), "default dump End");
            Require(receive() == BusMsgType::Close, "default dump Close");
        });
    Require(result.ok, "empty dump_dir feed failed: " + result.error);
    const auto slot_dir = root / "dump" / cfg.population_id / "1";
    Require(std::filesystem::exists(slot_dir / "summary.txt") &&
            std::filesystem::exists(slot_dir / "estimator" / "manifest.json"),
            "estimator outputs must share the default locked dump directory");
    Require(!std::filesystem::exists(root / cfg.population_id), "journal escaped default dump directory");
    const auto replay = te::LoadPopulationConfig((slot_dir / "config.toml").string());
    Require(replay.slots.front().dump_dir == "dump", "written default-directory config is not replayable");
}

void OutputFailure(const std::filesystem::path& root) {
    const auto cfg = Config(root, "iv-output-error");
    const auto directory = root / cfg.population_id / "1" / "estimator" / "forecasts.tsv";
    std::filesystem::create_directories(directory);
    const auto result = te::test::RunFeedFixture(cfg, cfg.uds_path, cfg.population_id,
        [&](SpscBus&, const auto& receive, const auto&) {
            Require(receive() == BusMsgType::Close, "initialization error must close population before Open");
        });
    Require(!result.ok && result.error.find("forecasts.tsv") != std::string::npos,
            "journal output failure must fail the feed");
}

} // namespace

int main() {
    const auto root = std::filesystem::path("/tmp") / ("te-estimator-feed-" + std::to_string(getpid()));
    try {
        std::filesystem::create_directories(root);
        Replay(root);
        SurfaceFeed(root);
        IsolatedIvSlots(root);
        RvGridUsesOnlyVisibleQuotes(root);
        RvGapRecovery(root);
        CannotMixJournalModels(root);
        CompanionJournalPreservesOrders(root);
        CheckpointQuoteAge(root);
        OvernightQuoteAge(root);
        CheckpointTimeVersions();
        for (bool negotiated : {false, true})
            for (bool shared : {false, true}) RejectWrongSourceTime(root, negotiated, shared);
        LaggedResumeDoesNotRefreshOnEmptyTick(root);
        CheckpointReplay(root, "iv");
        CheckpointReplay(root, "rv");
        CheckpointReplay(root, "iv", true);
        CheckpointReplay(root, "rv", true);
        SharedRvFeatures(root);
        IvInputs(root);
        RvInputs(root);
        CalendarGaps(root);
        EmptyDumpDirectory(root);
        OutputFailure(root);
        std::filesystem::remove_all(root);
        std::cout << "ok\n";
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        std::filesystem::remove_all(root);
        return 1;
    }
}
