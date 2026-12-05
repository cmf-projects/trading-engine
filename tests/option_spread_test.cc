#include "app/session_dump.hpp"
#include "strategy/gamma_scalping/option_spread.hpp"
#include <algorithm>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <sstream>
#include <unistd.h>

namespace {
int failures = 0;
#define CHECK(x)                                                                                                  \
    do {                                                                                                          \
        if (!(x)) {                                                                                               \
            std::cerr << "line " << __LINE__ << ": " << #x << "\n";                                               \
            ++failures;                                                                                           \
        }                                                                                                         \
    } while (false)

te::Book MakeBook(int bid, int ask) {
    te::Book b;
    b.bids.push_back({{bid, 0}, 10});
    b.asks.push_back({{ask, 0}, 10});
    b.bid_time_ns = b.ask_time_ns = 100;
    return b;
}
void TestExpected() {
    auto b = MakeBook(8, 12);
    auto quote = [&] { return te::OptionSpreadAt(b, 1, 110, 10); };
    for (double multiplier : {1., 5., 100.}) {
        for (std::uint64_t qty : {1, 3, 12}) {
            auto q = quote();
            auto c = te::EstimateOptionCost(q, qty, multiplier * 2, .5, 1);
            CHECK(q.mid == 10 && c);
            if (c) {
                CHECK(c->entry_spread == 4 * multiplier * qty && c->exit_spread == 4 * multiplier * qty);
                CHECK(c->entry_commission == .5 * qty && c->exit_commission == qty);
                CHECK(c->total == qty * (8 * multiplier + 1.5));
            }
        }
    }
    CHECK(te::EstimateOptionCost(quote(), 0, 10, .5, 1)->total == 0);
    b = MakeBook(10, 10);
    CHECK(te::EstimateOptionCost(quote(), 3, 10, 0, 0)->total == 0);
    CHECK(te::EstimateOptionCost(quote(), 3, 10, 1, 2)->total == 9);
    b = MakeBook(1, 101);
    CHECK(te::EstimateOptionCost(quote(), 2, 10, 0, 0)->total == 2000);
    auto invalid = [&](std::string_view reason) {
        auto q = quote();
        CHECK(q.status == reason && !q.mid);
        CHECK(!te::EstimateOptionCost(q, 1, 1, 0, 0));
    };
    b.asks.clear();
    invalid("missing_ask");
    b = MakeBook(8, 12);
    b.bids.clear();
    invalid("missing_bid");
    b = MakeBook(20, 10);
    invalid("invalid_quote");
    b = MakeBook(-1, 10);
    invalid("invalid_quote");
    b = MakeBook(8, 12);
    b.bid_time_ns = 99;
    invalid("stale");
    b.bid_time_ns = 111;
    invalid("stale");
    b.bid_time_ns.reset();
    invalid("stale");
}
void TestFill() {
    const auto rev = te::MeasureOptionFill(-2, 1, 5, 10, 11, 10, .5, 2);
    CHECK(rev.opening_qty == 3 && rev.closing_qty == 2 && rev.commission == 5.5 && rev.spread == -50);
    const auto missing = te::MeasureOptionFill(3, -1, 2, 8, NAN, 10, .5, 2);
    CHECK(missing.opening_qty == 0 && missing.closing_qty == 2 && missing.commission == 4 && !missing.spread);
}
std::string Read(const std::filesystem::path& p) {
    std::ifstream file(p);
    std::ostringstream content;
    content << file.rdbuf();
    return content.str();
}
void UpdateBook(te::Books& books, const std::string& id, int bid, int ask, std::uint64_t time = 100) {
    transport::BusBookUpdate update{
        .component_id = id, .kind = transport::BusBookPatchKind::Keyframe,
        .bids = {{.price = {.whole = bid}, .qty = 1}}, .asks = {},
    };
    if (ask > 0) {
        update.asks.push_back({.price = {.whole = ask}, .qty = 1});
    }
    transport::BusTick tick;
    tick.pop_ts_ns = time;
    tick.slots.push_back({.slot_id = 1, .n_books = 1, .books = {update}, .trades = {}});
    books.Apply(tick);
}

void TestLedger() {
    char dir[] = "/tmp/option-spread-test-XXXXXX";
    CHECK(mkdtemp(dir));
    te::Config cfg;
    cfg.dump_dir = dir;
    cfg.population_id = "sample";
    cfg.qty = 3;
    cfg.future_multiplier = 5;
    cfg.future_fx_to_pnl = 2;
    cfg.futures_fee_per_contract = .75;
    cfg.smile.svi_max_quote_age_ns = 10;
    cfg.pnl_currency = "EUR";
    cfg.option_multiplier = 1;
    cfg.option_fx_to_pnl = 7;
    cfg.option_entry_commission = .5;
    cfg.option_exit_commission = .25;
    const std::string id = "EUCO_SI_20260612_PS_EU_C_1p1700_0";
    cfg.option_exit_commissions[id] = 1;
    cfg.option_multipliers[id] = 5;
    cfg.option_fx_overrides[id] = 2;
    const auto path = std::filesystem::path(dir) / "sample" / "1";
    {
        te::SessionDump dump(cfg, 1);
        auto book = MakeBook(8, 12);
        book.component_id = id;
        te::Books books;
        UpdateBook(books, id, 8, 12);
        const te::LegDesc leg{id, 1, te::LegKind::Call, 20260612, 1.170};
        books.Bind(1, std::span(&leg, 1));
        const auto& slot = books.slots().front();
        dump.NoteOptionSpreads(slot, 100);
        dump.NoteFill(1, 101, 1, id, 1, {12, 0},
                      {.option = true, .sign = 1, .decision_mid = 10, .decision_time_ns = 100});
        dump.NoteFill(1, 102, 1, id, 2, {12, 0},
                      {.option = true, .sign = 1, .decision_mid = 10, .decision_time_ns = 100});
        te::VolMisprice strategy;
        dump.NoteRisk(slot, 102, strategy, te::Position{.option = 3}, {});
        dump.NoteFill(1, 110, 2, id, 3, {8, 0},
                      {.option = true, .sign = -1, .decision_mid = 10, .decision_time_ns = 100});
        dump.NoteRisk(slot, 110, strategy, {}, {});
        dump.NoteOptionSpreads(slot, 111);
        // Record a nonzero hypothetical hedge, then book a futures round trip.
        te::HedgeForecast forecast;
        forecast.initial = 75;
        forecast.rebalance = 25;
        forecast.closing = 75;
        strategy.entry_decisions.emplace(&book, te::VolMisprice::EntryDecision{
            {202, -2, 5}, .2, "selected", forecast, 20, 1.25, 8.3, {8'300'000'000, 10'000'000'000}});
        const te::GammaQuote q{&book, 20260612, te::OptionRight::Call, 100, 100, 12, .2, {}};
        dump.NoteGamma(1, 112, std::span(&q, 1), strategy);
        dump.NoteFill(1, 120, 3, "future", 2, {11, 0}, {.option=false, .sign=1, .decision_mid=10});
        dump.NoteFill(1, 130, 4, "future", 2, {9, 0}, {.option=false, .sign=-1, .decision_mid=10});
        CHECK(dump.Finish(strategy));
    }
    const auto summary = Read(path / "summary.txt");
    CHECK(summary.find("actual_option_spread_cost 120\n") != summary.npos);
    CHECK(summary.find("option_commission 4.5\n") != summary.npos);
    for (auto key : {"cash", "realized_pnl", "pnl", "hypothetical_close_pnl"}) {
        CHECK(summary.find(std::string("\n") + key + " -167.5\n") != summary.npos);
    }
    const auto gamma = Read(path / "gamma_scores.tsv");
    CHECK(gamma.find("hedge_cost_per_contract\tholding_ns\n") != gamma.npos);
    CHECK(gamma.ends_with("\t1.25\t8300000000\n"));
    CHECK(gamma.find("\tselected\tanalytical\t0\t0\t75\t25\t75\t175\t195\t") != gamma.npos);
    auto risk = Read(path / "hedge_risk.tsv");
    CHECK(risk.find("\t-61.5\t") != risk.npos && risk.find("\t-124.5\t") != risk.npos);
    auto expected = Read(path / "option_spread_estimates.tsv");
    CHECK(expected.find("\t8\t12\t10\t3\t5\t2\tEUR\t60\t60\t1.5\t3\t124.5\n") != expected.npos);
    CHECK(expected.find("\tstale\t8\t12\tnan\t") != expected.npos);
    auto actual = Read(path / "trades_train.tsv");
    CHECK(actual.find("\t10\t0\t3\t60\t3\t63\tEUR\n") != actual.npos);
    std::filesystem::remove_all(path.parent_path().parent_path());
}
void TestLedgerBatchesAndReversal() {
    char dir[] = "/tmp/option-ledger-test-XXXXXX";
    CHECK(mkdtemp(dir));
    te::Config cfg;
    cfg.dump_dir = dir;
    cfg.population_id = "reversal";
    cfg.dump_batch_trades = 1;
    cfg.option_multiplier = 10;
    cfg.future_multiplier = 2;
    cfg.option_entry_commission = 0.5;
    cfg.option_exit_commission = 1;
    const auto path = std::filesystem::path(dir) / cfg.population_id / "1";
    const auto trades = path / "trades_train.tsv";
    // Let the first write fail and confirm that its fill is written with the next batch.
    std::filesystem::create_directories(trades);
    const std::string opt = "EUCO_SI_20260612_PS_EU_C_1p1700_0";
    const std::string fut = "FCEU_SI_20260615_PS";
    te::SessionDump dump(cfg, 1);
    dump.NoteFill(1, 100, 1, opt, 3, {10, 0}, {.option = true, .sign = 1, .decision_mid = 9});
    std::filesystem::remove(trades);
    dump.NoteFill(1, 101, 2, fut, 1, {20, 0}, {.sign = 1, .decision_mid = 19});
    dump.NoteFill(1, 102, 3, opt, 1, {12, 0}, {.option = true, .sign = -1, .decision_mid = 13});
    dump.NoteFill(1, 103, 4, opt, 3, {8, 0}, {.option = true, .sign = -1});
    te::Books books;
    UpdateBook(books, opt, 8, 10);
    dump.NoteBooks(books.slots().front());
    UpdateBook(books, opt, 8, 0);
    dump.NoteBooks(books.slots().front());
    CHECK(dump.Finish(te::VolMisprice{}));

    const auto summary = Read(path / "summary.txt");
    CHECK(summary.find("\nfills 4\n") != summary.npos);
    CHECK(summary.find("\nrealized_pnl -25\n") != summary.npos);
    CHECK(summary.find("\noption_commission 5\n") != summary.npos);
    CHECK(summary.find("\npeak_long_option_premium 300\n") != summary.npos);
    CHECK(summary.find("\npnl -\nnote open_unmarked\n") != summary.npos);
    CHECK(summary.find("\nhypothetical_close_pnl -\n") != summary.npos);
    const auto option_line = summary.find("open " + opt + " -1 8 9\n");
    const auto future_line = summary.find("open " + fut + " 1 20 -\n");
    CHECK(option_line < future_line && future_line != summary.npos);
    const auto rows = Read(trades);
    const auto first = rows.find("fill\t100\t1\t");
    CHECK(first != rows.npos && rows.find("fill\t100\t1\t", first + 1) == rows.npos);
    CHECK(rows.find("\tnan\t1\t2\tnan\t2.5\tnan\tQUOTE\n") != rows.npos);
    std::filesystem::remove_all(dir);
}

void TestFlatInstrumentKeepsUpdatingItsMark() {
    char dir[] = "/tmp/flat-mark-test-XXXXXX";
    CHECK(mkdtemp(dir));
    te::Config cfg;
    cfg.dump_dir = dir;
    const std::string fut = "FUT";
    te::Books books;
    te::SessionDump dump(cfg, 1);
    dump.NoteFill(1, 100, 1, fut, 1, {100, 0}, {.sign = 1, .decision_mid = 100});
    UpdateBook(books, fut, 99, 101);
    dump.NoteBooks(books.slots().front());
    dump.NoteFill(1, 101, 2, fut, 1, {101, 0}, {.sign = -1, .decision_mid = 101});
    UpdateBook(books, fut, 109, 111);
    dump.NoteBooks(books.slots().front());
    UpdateBook(books, fut, 109, 0);
    dump.NoteFill(1, 102, 3, fut, 1, {109, 0}, {.sign = -1});
    dump.NoteBooks(books.slots().front());
    CHECK(dump.Finish(te::VolMisprice{}));
    const auto summary = Read(std::filesystem::path(dir) / cfg.population_id / "1" / "summary.txt");
    CHECK(summary.find("\nrealized_pnl 1\n") != summary.npos);
    CHECK(summary.find("\npnl 0\n") != summary.npos);
    CHECK(summary.find("\nhypothetical_close_pnl -1\n") != summary.npos);
    CHECK(summary.find("open FUT -1 109 110\n") != summary.npos);
    std::filesystem::remove_all(dir);
}

void TestHypotheticalCloseUsesAvailableDepth() {
    char dir[] = "/tmp/close-pnl-test-XXXXXX";
    CHECK(mkdtemp(dir));
    te::Config cfg;
    cfg.dump_dir = dir;
    cfg.full_diagnostics = false;
    cfg.option_multiplier = 5;
    cfg.option_fx_to_pnl = 2;
    cfg.option_entry_commission = .5;
    cfg.option_exit_commissions["call"] = 1.5;
    cfg.future_multiplier = 5;
    cfg.futures_fee_per_contract = .25;

    for (bool thin : {false, true}) {
        cfg.population_id = thin ? "thin" : "full-depth";
        te::SessionDump dump(cfg, 1);
        dump.NoteFill(1, 100, 1, "call", 3, {10, 0}, {.option = true, .sign = 1});
        dump.NoteFill(1, 100, 2, "future", 2, {100, 0}, {.sign = -1});
        te::Books books;
        transport::BusTick tick;
        tick.pop_ts_ns = 101;
        tick.slots.push_back({.slot_id = 1, .n_books = 2, .books = {
            {.component_id = "call", .kind = transport::BusBookPatchKind::Keyframe,
             .bids = {{{9, 0}, 1}, {{8, 0}, 2}}, .asks = {}},
            {.component_id = "future", .kind = transport::BusBookPatchKind::Keyframe,
             .bids = {}, .asks = {{{101, 0}, 2}}},
        }, .trades = {}});
        books.Apply(tick);
        dump.NoteBooks(books.slots().front());
        if (thin) {
            // A newer side supersedes the old depth even when it cannot fill the holding.
            UpdateBook(books, "call", 11, 0, 102);
            dump.NoteBooks(books.slots().front());
        }
        CHECK(dump.Finish(te::VolMisprice{}));
        const auto summary = Read(std::filesystem::path(dir) / cfg.population_id / "1" / "summary.txt");
        CHECK(summary.find("\nfills 2\n") != summary.npos);
        CHECK(summary.find("\nopen_positions 2\n") != summary.npos);
        CHECK(summary.find("\npnl -\n") != summary.npos);
        // Cash 698, option sale +245.5, futures buyback -1010.5.
        CHECK(summary.find(thin ? "\nhypothetical_close_pnl -\n" : "\nhypothetical_close_pnl -67\n")
              != summary.npos);
    }
    std::filesystem::remove_all(dir);
}

void TestHedgeRiskUsesExecutedPosition() {
    char dir[] = "/tmp/hedge-risk-test-XXXXXX";
    CHECK(mkdtemp(dir));
    te::Config cfg;
    cfg.dump_dir = dir;
    cfg.population_id = "risk";
    cfg.option_multipliers["call"] = 4;
    cfg.option_fx_overrides["call"] = 2;
    cfg.future_multiplier = cfg.future_fx_to_pnl = 2;
    te::SlotBooks slot;
    slot.slot_id = 1;
    slot.books = {MakeBook(99, 101), MakeBook(8, 8)};
    slot.books[0].component_id = "future";
    slot.books[1].component_id = "call";
    const te::Leg legs[] = {
        {&slot.books[0], 1, te::LegKind::Future, 20260612, 0},
        {&slot.books[1], 1, te::LegKind::Call, 20260612, 100},
    };
    slot.chain = te::BuildChain(legs);
    te::VolMisprice strategy;
    strategy.entry = cfg;
    strategy.expiry = 1;
    strategy.strike = 100;
    strategy.fair_vol = .35;
    const te::Position filled{.option = 5, .future = -2};
    te::Market market{slot.chain, 100};
    market.option_order_pending = market.future_order_pending = true;
    market.accounted_position = te::Position{.option = 10, .future = -10};
    const auto target = strategy.OnTick(market, filled);
    CHECK(strategy.hedge_greeks.value.has_value());
    const double expected = 10 * strategy.hedge_greeks.delta() - 2;
    {
        te::SessionDump dump(cfg, 1);
        dump.NoteRisk(slot, market.time_ns, strategy, filled, target.quote);
        CHECK(dump.Finish(strategy));
    }
    std::istringstream risk(Read(std::filesystem::path(dir) / "risk" / "1" / "hedge_risk.tsv"));
    std::string row;
    std::getline(risk, row);
    std::getline(risk, row);
    std::istringstream fields(row);
    for (int i = 0; i < 5; ++i) {
        std::getline(fields, row, '\t');
    }
    int option = 0;
    double future = 0, residual = 0;
    CHECK(static_cast<bool>(fields >> option >> future >> residual));
    CHECK(option == 5 && future == -2 && std::abs(residual - expected) < 1e-12);
    std::filesystem::remove_all(dir);
}

void TestDeltaPnlIncludesUnchangedMid() {
    char dir[] = "/tmp/option-risk-test-XXXXXX";
    CHECK(mkdtemp(dir));
    te::Config cfg;
    cfg.dump_dir = dir;
    cfg.population_id = "delta_pnl";
    te::SlotBooks slot;
    slot.slot_id = 1;
    te::Book future;
    future.component_id = "future";
    te::ChainQuote quote;
    quote.future = &future;
    quote.future_tick = 1;
    te::VolMisprice strategy;
    strategy.hedge_residual = 1;
    {
        te::SessionDump dump(cfg, 1);
        std::uint64_t now = 0;
        // After a missing quote, the new mid starts a new sequence.
        for (int mid : {100, 100, 101, 101, 0, 104}) {
            future = mid ? MakeBook(mid, mid) : te::Book{};
            future.component_id = "future";
            future.bid_time_ns = future.ask_time_ns = ++now;
            dump.NoteRisk(slot, now, strategy, {.future = 1}, quote);
        }
        CHECK(dump.Finish(strategy));
    }
    const auto summary = Read(std::filesystem::path(dir) / cfg.population_id / "1" / "summary.txt");
    CHECK(summary.find("residual_delta_pnl 1\n") != std::string::npos);
    CHECK(summary.find("residual_delta_pnl_increments 3\n") != std::string::npos);
    const std::string label = "residual_delta_pnl_increment_variance ";
    const auto at = summary.find(label);
    CHECK(at != std::string::npos);
    if (at != std::string::npos)
        CHECK(std::abs(std::stod(summary.substr(at + label.size())) - 1. / 3) < 1e-6);
    std::filesystem::remove_all(dir);
}

void TestDumpReuseAndFinalFailure() {
    char dir[] = "/tmp/option-dump-test-XXXXXX";
    CHECK(mkdtemp(dir));
    te::Config cfg;
    cfg.dump_dir = dir;
    cfg.population_id = "repeated";
    const auto path = std::filesystem::path(dir) / cfg.population_id / "1";
    const auto trades = path / "trades_train.tsv";
    te::SlotBooks slot;
    slot.slot_id = 1;
    te::VolMisprice strategy;
    {
        te::SessionDump dump(cfg, 1);
        CHECK(dump.Begin(1));
        te::SessionDump competing(cfg, 1);
        CHECK(!competing.Begin(1));
        dump.NoteRisk(slot, 100, strategy, {}, {});
        dump.NoteSvi(1, 100, strategy);
        dump.NoteGamma(1, 100, {}, strategy);
        dump.NoteOptionSpreads(slot, 100);
        CHECK(dump.Finish(strategy));
        CHECK(std::filesystem::exists(path / "svi_fits.tsv"));
    }
    {
        te::SessionDump dump(cfg, 1);
        dump.NoteRisk(slot, 200, strategy, {}, {});
        CHECK(dump.Finish(strategy));
        CHECK(!std::filesystem::exists(path / "svi_fits.tsv"));
        CHECK(Read(path / "hedge_risk.tsv").find("\n200\t") != std::string::npos);
    }
    cfg.full_diagnostics = false;
    {
        te::SessionDump dump(cfg, 1);
        CHECK(dump.Finish(strategy));
        CHECK(!std::filesystem::exists(path / "hedge_risk.tsv"));
        CHECK(!std::filesystem::exists(path / "gamma_scores.tsv"));
        CHECK(!std::filesystem::exists(path / "option_spread_estimates.tsv"));
        CHECK(std::filesystem::exists(trades));
    }
    std::filesystem::remove(trades);
    std::filesystem::create_directory(trades);
    {
        te::SessionDump dump(cfg, 1);
        dump.NoteFill(1, 300, 1, "future", 1, {10, 0}, {.sign = 1});
        const auto status = dump.Finish(strategy);
        CHECK(!status);
        if (!status) {
            CHECK(status.error().find(trades.string()) != std::string::npos);
            CHECK(status.error().find(std::make_error_code(std::errc::is_a_directory).message()) != std::string::npos);
        }
        CHECK(!std::filesystem::exists(path / "summary.txt"));
    }
    std::filesystem::remove_all(dir);
}

void TestPopulationDumpAndRestart() {
    char dir[] = "/tmp/population-dump-test-XXXXXX";
    CHECK(mkdtemp(dir));
    const auto root = std::filesystem::path(dir) / "comparison";
    const auto config = root / "config.toml";
    const auto index = root / "strategies.tsv";
    std::filesystem::create_directories(root);
    // Exercise the case where the input is the very file that Begin will replace.
    std::ofstream(config) << "[population]\npopulation_id='comparison'\nuds_path='/tmp/test.sock'\n"
                          << "fut_dataset='futures'\nopt_dataset='options'\n"
                          << "[run]\nmode='train'\ndump_dir='" << dir << "'\n"
                          << "[strategies.sample.variants.traded]\nslot_id=7\nstrategy.dump.batch_trades=2\n"
                          << "[strategies.sample.variants.idle]\nslot_id=8\n";
    const auto population = te::LoadPopulationConfig(config.string());
    const te::PopulationConfig legacy{{population.slots.front()}, false};
    {
        te::PopulationDump dump(population);
        CHECK(dump.Begin());
        CHECK(!std::filesystem::exists(index));
        CHECK(!te::PopulationDump(population).Begin());
        CHECK(!te::PopulationDump(legacy).Begin());
        std::vector<te::SlotDumpResult> rows;
        te::VolMisprice strategy;
        for (const auto& cfg : population.slots) {
            te::SessionDump slot(cfg, 1);
            CHECK(slot.Begin(cfg.slot_id));
            if (cfg.slot_id == 7) {
                slot.NoteFill(7, 100, 1, "future", 2, {10, 0}, {.sign = 1, .decision_mid = 10});
                slot.NoteFill(7, 101, 2, "future", 1, {12, 0}, {.sign = -1, .decision_mid = 12});
                slot.NoteFill(7, 102, 3, "future", 1, {13, 0}, {.sign = -1, .decision_mid = 13});
            }
            CHECK(slot.Finish(strategy));
            rows.push_back({cfg.slot_id, "ok", {}, slot.Metrics(cfg.slot_id)});
        }
        std::ranges::reverse(rows);  // Finalization order need not match config order.
        CHECK(dump.Finish(rows));
    }
    const auto saved = te::LoadPopulationConfig(config.string());
    CHECK(saved.multi && saved.slots.size() == 2);
    CHECK(Read(index).find("sample\ttraded\t7\t7/\tok\t3\t5\t5\t5\tQUOTE\t\n") != std::string::npos);
    CHECK(Read(index).find("sample\tidle\t8\t8/\tok\t0\t0\t0\t0\tQUOTE\t\n") != std::string::npos);
    CHECK(Read(root / "7" / "summary.txt").find("\nfills 3\n") != std::string::npos);
    CHECK(Read(root / "7" / "trades_train.tsv").find("\nfill\t102\t3\t") != std::string::npos);
    CHECK(Read(root / "8" / "trades_train.tsv").find("\nfill\t") == std::string::npos);
    CHECK(Read(root / "8" / "summary.txt").find("\nfills 0\n") != std::string::npos);
    {
        auto unrelated = legacy;
        unrelated.slots.front().slot_id = 42;
        te::PopulationDump other(unrelated);
        CHECK(other.Begin() && std::filesystem::exists(index));
        te::PopulationDump single(legacy);
        CHECK(single.Begin());
        CHECK(!std::filesystem::exists(index));
        CHECK(!te::PopulationDump(saved).Begin());
        CHECK(single.Finish({}));
    }
    {
        te::PopulationDump restart(saved);
        CHECK(restart.Begin());
        CHECK(!std::filesystem::exists(index));
        CHECK(te::LoadPopulationConfig(config.string()).slots.size() == 2);
        const te::SlotDumpResult interrupted[] = {
            {7, "incomplete", "transport\tfailed\nat tick", {}}, {8, "error", "failed checkpoint", {}}};
        // Prevent the rename. Its temporary file is cleaned up and the index can be retried.
        std::filesystem::create_directory(index);
        CHECK(!restart.Finish(interrupted));
        CHECK(std::filesystem::remove(index));
        CHECK(restart.Finish(interrupted));
        CHECK(Read(index).find("\tQUOTE\ttransport failed at tick\n") != std::string::npos);
        CHECK(Read(index).find("8\t8/\terror\t0\t0\t0\t0\tQUOTE\tfailed checkpoint\n") != std::string::npos);
        for (const auto& entry : std::filesystem::directory_iterator(root))
            CHECK(!entry.path().filename().string().starts_with("strategies.tsv."));
    }
    std::filesystem::remove_all(dir);
}
} // namespace
int main() {
    TestExpected();
    TestFill();
    TestLedger();
    TestLedgerBatchesAndReversal();
    TestFlatInstrumentKeepsUpdatingItsMark();
    TestHypotheticalCloseUsesAvailableDepth();
    TestHedgeRiskUsesExecutedPosition();
    TestDeltaPnlIncludesUnchangedMid();
    TestDumpReuseAndFinalFailure();
    TestPopulationDumpAndRestart();
    return failures ? 1 : 0;
}
