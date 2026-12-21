#include "estimator_comparison.hpp"
#include "feed_fixture.hpp"
#include "book/chain.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <iostream>
#include <set>

namespace {
using namespace transport;
using namespace te::test::comparison;
using te::test::Require;
using Path = std::filesystem::path;

constexpr std::uint64_t kMinute = 60'000'000'000;
constexpr int kTicks = 11;

enum class Tape { Basic, MultiStrike, RvWarmup };

std::vector<BusBookUpdate> Snapshot(int minute, Tape tape) {
    if (minute < 0 || minute == 5) return {};  // Leave the previous quotes stale.
    const auto quote = [](const char* id, BusPrice price) {
        return BusBookUpdate{id, BusBookPatchKind::Keyframe, {{price, 5}}, {{price, 5}}};
    };
    if (tape == Tape::RvWarmup) {
        constexpr std::array<BusPrice, 4> prices{{{100, 0}, {100, 500}, {100, 500}, {100, 501}}};
        return {quote("FCEU_20260615", prices.at(minute))};
    }
    std::vector<BusBookUpdate> books{
        quote("FCEU_20260615", {100, 2 * minute}),
        quote("FCEU_20260616", {95, minute * 7}),
        quote("EUCO_20260615_C_100", {1, minute * 4}),
        quote("EUCO_20260615_P_100", {2, minute * 3})};
    if (tape == Tape::MultiStrike) {
        books.push_back(quote("EUCO_20260615_P_90", {0, 20}));
        books.push_back(quote("EUCO_20260615_C_110", {0, 30}));
        books.push_back(quote("EUCO_20260616_P_85", {0, 40}));
        books.push_back(quote("EUCO_20260616_C_95", {2, minute * 3}));
        books.push_back(quote("EUCO_20260616_C_105", {0, 25}));
    }
    return books;
}

using Run = std::map<std::string, Journal>;

Run Replay(const Path& root, const std::string& id, const std::vector<std::string>& variants, bool delayed = false,
           int first_tick = 0, int end_tick = kTicks, Tape tape = Tape::Basic) {
    te::PopulationConfig population;
    population.multi = variants.size() > 1;
    population.workers = variants.size();
    for (const auto& variant : variants) {
        te::Config cfg;
        cfg.population_id = id;
        cfg.slot_id = population.slots.size() + 1;
        if (population.multi) {
            cfg.strategy_name = "comparison";
            cfg.variant_name = variant;
        }
        cfg.uds_path = (root / "venue.sock").string();
        cfg.dump_dir = root.string();
        cfg.fut_dataset = "future";
        cfg.opt_dataset = "option";
        cfg.tick_size = tape == Tape::RvWarmup ? "0.001" : "0.01";
        cfg.step_ns = kMinute;
        cfg.md_lag_ns = delayed ? kMinute : 0;
        cfg.run_task = "estimator";
        cfg.estimator.enabled = true;
        cfg.estimator.target = variant == "iv" ? "iv" : "rv";
        cfg.estimator.horizons_seconds = {60, 120};
        cfg.estimator.max_quote_age_seconds = 10;
        cfg.estimator.models = {{.id = variant, .kind = variant == "rv" ? "rolling" : "ewma", .min_observations = 2}};
        if (tape == Tape::RvWarmup) {
            cfg.estimator.models = {{.id = variant, .kind = "rolling", .window_seconds = 120,
                                     .min_observations = variant == "early" ? 1 : 2}};
            if (variant == "late") cfg.estimator.horizons_seconds = {60};
        } else if (variant == "surface") {
            cfg.estimator.target = "surface";
            cfg.estimator.models = {{.id = variant, .kind = "surface_persistence", .min_observations = 1}};
        } else if (variant == "ewma" || variant == "har" || variant == "mix") {
            cfg.estimator.models = {
                {.id = "ewma", .kind = "ewma", .min_observations = 1},
                {.id = "har", .kind = "har", .har_windows_seconds = {60, 120, 180},
                 .har_coefficients = {{60, {1e-8, .2, .3, .5}}, {120, {2e-8, .4, .3, .3}}}}};
            if (variant == "mix") {
                cfg.estimator.ensemble = te::EnsembleSettings{"mix", {{"ewma", 2}, {"har", 3}}};
                const auto checkpoint = (root / "mix.json").string();
                if (end_tick < kTicks) cfg.estimator.checkpoint_out = checkpoint;
                if (first_tick) {
                    cfg.estimator.start = "resume";
                    cfg.estimator.checkpoint_in = checkpoint;
                }
            } else cfg.estimator.model_id = variant;
        }
        population.slots.push_back(cfg);
    }
    const auto config = root / (id + ".toml");
    std::ofstream output(config);
    te::WritePopulationConfig(output, population);
    output.close();
    Require(output.good(), "could not write test config");
    population = te::LoadPopulationConfig(config.string());
    Require(population.slots.size() == variants.size() && population.multi == (variants.size() > 1),
            "wrong population after config load");
    const auto serve = [&](SpscBus& bus, const auto& receive, const auto& payload) {
        BusOpen open;
        Require(receive() == BusMsgType::Open && DecodeBusOpen(payload.data(), payload.size(), open) &&
                open.slots.size() == population.slots.size() && open.components.size() == 2, "wrong Open");
        for (const auto& cfg : population.slots) {
            const auto slot = std::ranges::find(open.slots, cfg.slot_id, &BusSlotConfig::slot_id);
            Require(slot != open.slots.end() && slot->md_lag_ns == cfg.md_lag_ns, "wrong slot visibility");
        }
        Require(bus.TrySend(BusMsgType::OpenAck, EncodeBusOpenAck(MakeBusOpenOk(id, open.slots.size()))), "OpenAck");
        const auto start = (te::CalendarDays(20260611) * 1440 + 600) * kMinute;
        for (int i = first_tick; i < end_tick; ++i) {
            BusTick tick{};
            tick.pop_ts_ns = start + i * kMinute;
            for (const auto& slot : open.slots) {
                auto& frame = tick.slots.emplace_back();
                frame.slot_id = slot.slot_id;
                frame.books = Snapshot(i - static_cast<int>(slot.md_lag_ns / kMinute), tape);
                frame.n_books = frame.books.size();
            }
            Require(bus.TrySend(BusMsgType::Tick, EncodeBusTick(tick)) && receive() == BusMsgType::Advance,
                    "research feed failed or emitted an order");
        }
        Require(bus.TrySend(BusMsgType::End, {}) && receive() == BusMsgType::Close, "missing Close");
    };
    const auto& first = population.slots.front();
    const auto result = te::test::RunFeedFixture(population, first.uds_path, id, serve);
    Require(result.ok && result.ticks == end_tick - first_tick && !result.orders && !result.trades, "research run " + id + result.error);
    Run run;
    for (const auto& cfg : population.slots)
        run.emplace(cfg.estimator.ensemble ? cfg.estimator.ensemble->id : cfg.estimator.models.at(0).id,
                    Read(root / id / std::to_string(cfg.slot_id) / "estimator"));
    return run;
}

void CheckCoverage(const Journal& journal, bool iv, std::size_t ticks = kTicks) {
    Require(journal.instruments.size() == 2 && journal.observations.size() == 2 * ticks &&
            journal.forecasts.size() == 4 * ticks && journal.scores.size() == journal.forecasts.size(),
            "incomplete standalone journal");
    std::set<std::pair<std::string, std::string>> scored;
    bool warmup = false, stale = false, unfinished = false;
    for (const auto& row : journal.forecasts) {
        warmup |= row.at("model_status") == "warmup";
        stale |= row.at("status") == "invalid_observation";
        if (row.at("consumer_status") == "accepted")
            Require(!row.at(iv ? "predicted_iv" : "predicted_variance").empty() &&
                    !row.at("model_prediction").empty(), "missing accepted forecast value");
    }
    for (const auto& row : journal.scores) {
        unfinished |= row.at("score_status") == "unfinished_horizon";
        if (row.at("score_status") != "scored") continue;
        const auto forecast = std::ranges::find_if(journal.forecasts, [&](const Row& item) {
            return item.at("forecast_id") == row.at("forecast_id");
        });
        Require(forecast != journal.forecasts.end() && forecast->at("consumer_status") == "accepted" &&
                !row.at(iv ? "actual_iv" : "actual_variance").empty() &&
                !row.at(iv ? "error_iv" : "error_variance").empty(), "missing scored value");
        scored.emplace(forecast->at(iv ? "option_id" : "future_id"), forecast->at("horizon_seconds"));
    }
    Require(scored.size() == 4 && warmup && stale && unfinished, "missing coverage for a contract, horizon or status");
}

void ExpectMismatch(const Journal& reference, const Journal& changed, std::string_view reason) {
    try {
        Compare(reference, changed);
    } catch (const std::runtime_error& error) {
        Require(std::string_view(error.what()).contains(reason), error.what());
        return;
    }
    throw std::runtime_error("comparison missed " + std::string(reason));
}

void Controls(const Journal& journal) {
    auto copy = journal;
    for (auto* rows : {&copy.instruments, &copy.observations, &copy.forecasts, &copy.scores}) {
        std::ranges::reverse(*rows);
        for (auto& row : *rows) {
            for (const auto* key : {"option_id", "observation_id", "forecast_id", "origin_observation_id",
                                    "target_observation_id"}) {
                auto it = row.find(key);
                if (it != row.end() && !it->second.empty()) it->second = "9" + it->second;
            }
            if (row.contains("forecast_compute_ns")) row.at("forecast_compute_ns") = "42";
        }
    }
    Compare(journal, copy);
    copy.scores.push_back(copy.scores.front());
    ExpectMismatch(journal, copy, "duplicate key");
    copy.scores.pop_back();
    const auto id = copy.scores.back().at("forecast_id");
    copy.scores.pop_back();
    ExpectMismatch(journal, copy, "missing score");
    std::erase_if(copy.forecasts, [&](const Row& row) { return row.at("forecast_id") == id; });
    ExpectMismatch(journal, copy, "missing row");
    ExpectMismatch(copy, journal, "extra rows");
    copy = journal;
    const auto score = std::ranges::find_if(copy.scores, [](const Row& r) { return r.at("score_status") == "scored"; });
    score->at("target_observation_id") = copy.observations.front().at("observation_id");
    ExpectMismatch(journal, copy, "different values at score");
}

void CheckEnsemble(const Path& root) {
    // HAR warms up again at minute nine. Allow its two-minute target to close.
    constexpr int ticks = kTicks + 1;
    const auto slots = Replay(root, "ensemble", {"ewma", "har", "mix"}, false, 0, ticks);
    const auto permuted = Replay(root, "ensemble-permuted", {"mix", "ewma", "har"}, false, 0, ticks);
    for (const auto* name : {"ewma", "har", "mix"}) {
        const auto& journal = slots.at(name);
        Compare(journal, permuted.at(name));
        for (const auto* status : {"gap_in_target", "unfinished_horizon"})
            Require(std::ranges::any_of(journal.scores, [&](const Row& row) {
                return row.at("score_status") == status;
            }), std::string(name) + " missing " + status);
    }
    const auto& mix = slots.at("mix");
    const auto single = Replay(root, "ensemble-alone", {"mix"}, false, 0, ticks).at("mix");
    Compare(mix, single);
    CheckCoverage(mix, false, ticks);
    const auto ewma = IndexRows(slots.at("ewma"));
    const auto har = IndexRows(slots.at("har"));
    const auto combined = IndexRows(mix);
    Require(ewma.size() == combined.size() && har.size() == combined.size(), "incomplete ensemble population");
    const auto diagnostics = ReadRows(root / "ensemble/3/estimator/members.tsv");
    Require(diagnostics.size() == mix.forecasts.size() * 2 &&
            !std::filesystem::exists(root / "ensemble/1/estimator/members.tsv"), "member output not isolated");
    // Resolve local forecast IDs before comparing diagnostics across runs.
    const auto index_members = [](const Journal& journal, const Rows& rows) {
        std::map<std::string, std::string> keys;
        for (const auto& row : journal.forecasts)
            keys.emplace(row.at("forecast_id"), "forecast\t" + row.at("future_id") + '\t' + row.at("origin_ts_ns") +
                         '\t' + row.at("horizon_seconds") + '\t' + row.at("target_ts_ns"));
        Index members;
        for (auto row : rows) {
            const auto key = keys.at(row.at("forecast_id")) + '\t' + row.at("member_id");
            row.erase("forecast_id");
            Require(members.emplace(key, row).second, "duplicate member diagnostic");
        }
        return members;
    };
    const auto members = index_members(mix, diagnostics);
    const auto reordered = ReadRows(root / "ensemble-permuted/1/estimator/members.tsv");
    Require(members == index_members(permuted.at("mix"), reordered), "member diagnostics changed with slot order");
    std::size_t accepted = 0, warming = 0;
    for (const auto& [key, row] : combined) {
        if (!key.starts_with("forecast\t")) continue;
        const auto& a = ewma.at(key).at("predicted_variance");
        const auto& b = har.at(key).at("predicted_variance");
        const auto& result = row.at("predicted_variance");
        Require(row.at("estimator_id") == "mix", "member leaked into ensemble journal");
        if (a.empty() || b.empty()) {
            Require(result.empty(), "forecast issued with a missing member");
            if (!a.empty() && b.empty()) ++warming;
        } else {
            const auto manual = (2 * std::stod(a) + 3 * std::stod(b)) / 5;
            Require(std::abs(std::stod(result) - manual) < 1e-18, "weighted RV forecast mismatch");
            ++accepted;
        }
        // A missing aggregate may still have a ready EWMA. Check each member
        // against its own slot, including requests during the second warmup.
        for (const auto* model : {&ewma.at(key), &har.at(key)}) {
            const auto& member = members.at(key + '\t' + model->at("estimator_id"));
            for (const auto field : {"model_status", "model_prediction"})
                Require(member.at(field) == model->at(field), "member diagnostic differs from standalone");
        }
    }
    Require(accepted && warming, "missing common or partial availability");
    const auto prefix = Replay(root, "mix-prefix", {"mix"}, false, 0, 4);
    const auto suffix = Replay(root, "mix-suffix", {"mix"}, false, 4, ticks);
    auto resumed = ReadRows(root / "mix-prefix/1/estimator/members.tsv");
    const auto tail = ReadRows(root / "mix-suffix/1/estimator/members.tsv");
    resumed.insert(resumed.end(), tail.begin(), tail.end());
    Require(resumed == diagnostics, "resumed member diagnostics differ from continuous run");
    auto joined = IndexRows(prefix.at("mix"));
    for (const auto& [key, row] : IndexRows(suffix.at("mix"))) {
        if (joined.contains(key) && key.starts_with("score\t"))
            Require(joined.at(key).at("score_status") == "unfinished_horizon", "duplicate ensemble score");
        joined.insert_or_assign(key, row);
    }
    Require(joined == combined, "resumed EWMA + HAR differs from continuous run");
}

void CheckSurface(const Path& root) {
    const auto replay = [&](const std::string& id, const std::vector<std::string>& variants) {
        return Replay(root, id, variants, false, 0, kTicks, Tape::MultiStrike);
    };
    const auto single = replay("surface-alone", {"surface"}).at("surface");
    const auto reference = replay("surface-control", {"iv", "rv"});
    const auto population = replay("surface-pop", {"iv", "surface", "rv"});
    const auto permuted = replay("surface-first", {"surface", "rv", "iv"});
    for (const auto* run : {&population, &permuted}) {
        Compare(reference.at("iv"), run->at("iv"));
        Compare(reference.at("rv"), run->at("rv"));
        const auto& slot = run->at("surface");
        Require(slot.manifest == single.manifest && slot.instruments == single.instruments &&
                slot.observations == single.observations && slot.forecasts == single.forecasts &&
                slot.scores == single.scores, "surface changed with population order");
    }
    constexpr int nodes = 2 * 5;  // Two option expiries and five k coordinates.
    Require(single.instruments.size() == 2 && single.observations.size() == nodes * kTicks &&
            single.forecasts.size() == nodes * kTicks * 2 && single.scores.size() == single.forecasts.size(),
            "incomplete surface tape");
    std::map<std::string, Row> observations, forecasts;
    for (const auto& row : single.observations)
        Require(observations.emplace(row.at("observation_id"), row).second, "duplicate surface observation");
    for (const auto& row : single.forecasts) {
        const auto& origin = observations.at(row.at("origin_observation_id"));
        Require(forecasts.emplace(row.at("forecast_id"), row).second &&
                row.at("underlying_id") == origin.at("underlying_id") && row.at("expiry") == origin.at("expiry") &&
                row.at("k") == origin.at("k") && row.at("predicted_iv") == origin.at("iv"),
                "surface persistence changed a node or its basis");
    }
    std::set<std::pair<std::string, std::string>> scored;
    bool missing = false, outside = false;
    for (const auto& row : single.scores) {
        const auto& forecast = forecasts.at(row.at("forecast_id"));
        const auto& status = row.at("score_status");
        missing |= status == "missing_target_node";
        outside |= status == "outside_range";
        if (status != "scored") continue;
        const auto& target = observations.at(row.at("target_observation_id"));
        Require(target.at("ts_ns") == forecast.at("target_ts_ns") && target.at("k") == forecast.at("k") &&
                target.at("expiry") == forecast.at("expiry") && target.at("underlying_id") == forecast.at("underlying_id") &&
                target.at("iv") == row.at("actual_iv"), "different surface target");
        scored.emplace(target.at("underlying_id"), forecast.at("horizon_seconds"));
    }
    Require(scored.size() == 4 && missing && outside, "missing surface coverage, gap or out-of-range node");
}

void CheckRvWarmup(const Path& root) {
    const auto run = Replay(root, "rv-warmup", {"early", "late"}, false, 0, 4, Tape::RvWarmup);
    const auto reversed = Replay(root, "rv-reversed", {"late", "early"}, false, 0, 4, Tape::RvWarmup);
    for (const auto& [id, journal] : run) Compare(journal, reversed.at(id));

    // The large first return precedes the shared interval. It must not affect
    // even the last digit reported for the small final return.
    const auto early = IndexRows(run.at("early"));
    int compared = 0;
    for (const auto& [key, score] : IndexRows(run.at("late"))) {
        if (!key.starts_with("score\t") || score.at("score_status") != "scored") continue;
        const auto& actual = score.at("actual_variance");
        Require(std::stod(actual) > 0 && actual == early.at(key).at("actual_variance"),
                "RV fact depends on model warmup or other horizons");
        ++compared;
    }
    Require(compared == 1, "missing shared RV interval");
}

void CheckPopulation(const Path& root) {
    const auto iv = Replay(root, "single-iv", {"iv"}).at("iv");
    const auto rv = Replay(root, "single-rv", {"rv"}).at("rv");
    CheckCoverage(iv, true);
    CheckCoverage(rv, false);
    const auto population = Replay(root, "population", {"iv", "rv", "neighbor"});
    const auto permuted = Replay(root, "permuted", {"neighbor", "iv", "rv"});
    for (const auto* run : {&population, &permuted}) {
        Compare(iv, run->at("iv"));
        Compare(rv, run->at("rv"));
    }
    Compare(population.at("neighbor"), permuted.at("neighbor"));
    const auto delayed = Replay(root, "delayed", {"iv", "rv"}, true);
    Require(delayed.at("iv").observations.size() == iv.observations.size() - 2 &&
            delayed.at("rv").observations.size() == rv.observations.size() - 2,
            "delayed slots observed the initial tick");
    ExpectMismatch(iv, delayed.at("iv"), "incompatible inputs");
    ExpectMismatch(rv, delayed.at("rv"), "incompatible inputs");
    Controls(iv);
    Controls(rv);
}
} // namespace

int main(int argc, char** argv) {
    try {
        Require(argc <= 2, "usage: estimator_population_test [new-output-directory]");
        const Path root = argc == 2 ? Path(argv[1]) : Path("/tmp") / ("te-est-pop-" + std::to_string(getpid()));
        Require(std::filesystem::create_directory(root), "output directory already exists");
        CheckPopulation(root);
        CheckRvWarmup(root);
        CheckEnsemble(root);
        CheckSurface(root);
        std::filesystem::remove(root / "venue.sock");
        if (argc == 1) std::filesystem::remove_all(root);
        std::cout << "ok\n";
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
