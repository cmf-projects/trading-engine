#include "estimator_comparison.hpp"
#include "feed_fixture.hpp"
#include "book/chain.hpp"

#include <algorithm>
#include <iostream>
#include <set>

namespace {
using namespace transport;
using namespace te::test::comparison;
using te::test::Require;
using Path = std::filesystem::path;

constexpr std::uint64_t kMinute = 60'000'000'000;
constexpr int kTicks = 11;

std::vector<BusBookUpdate> Snapshot(int minute) {
    if (minute < 0 || minute == 5) return {};  // Leave the previous quotes stale.
    const auto quote = [](const char* id, BusPrice price) {
        return BusBookUpdate{id, BusBookPatchKind::Keyframe, {{price, 5}}, {{price, 5}}};
    };
    return {quote("FCEU_20260615", {100, 2 * minute}),
            quote("FCEU_20260616", {95, minute * 7}),
            quote("EUCO_20260615_C_100", {1, minute * 4}),
            quote("EUCO_20260615_P_100", {2, minute * 3})};
}

using Run = std::map<std::string, Journal>;

Run Replay(const Path& root, const std::string& id, const std::vector<std::string>& variants, bool delayed = false) {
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
        cfg.tick_size = "0.01";
        cfg.step_ns = kMinute;
        cfg.md_lag_ns = delayed ? kMinute : 0;
        cfg.run_task = "estimator";
        cfg.estimator.enabled = true;
        cfg.estimator.target = variant == "iv" ? "iv" : "rv";
        cfg.estimator.horizons_seconds = {60, 120};
        cfg.estimator.max_quote_age_seconds = 10;
        cfg.estimator.models = {{.id = variant, .kind = variant == "rv" ? "rolling" : "ewma", .min_observations = 2}};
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
        for (int i = 0; i < kTicks; ++i) {
            BusTick tick{};
            tick.pop_ts_ns = start + i * kMinute;
            for (const auto& slot : open.slots) {
                auto& frame = tick.slots.emplace_back();
                frame.slot_id = slot.slot_id;
                frame.books = Snapshot(i - static_cast<int>(slot.md_lag_ns / kMinute));
                frame.n_books = frame.books.size();
            }
            Require(bus.TrySend(BusMsgType::Tick, EncodeBusTick(tick)) && receive() == BusMsgType::Advance,
                    "research feed failed or emitted an order");
        }
        Require(bus.TrySend(BusMsgType::End, {}) && receive() == BusMsgType::Close, "missing Close");
    };
    const auto& first = population.slots.front();
    const auto result = te::test::RunFeedFixture(population, first.uds_path, id, serve);
    Require(result.ok && result.ticks == kTicks && !result.orders && !result.trades, "research run " + id + result.error);
    Run run;
    for (const auto& cfg : population.slots)
        run.emplace(cfg.estimator.models.at(0).id, Read(root / id / std::to_string(cfg.slot_id) / "estimator"));
    return run;
}

void CheckCoverage(const Journal& journal, bool iv) {
    Require(journal.instruments.size() == 2 && journal.observations.size() == 2 * kTicks &&
            journal.forecasts.size() == 4 * kTicks && journal.scores.size() == journal.forecasts.size(),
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
        std::filesystem::remove(root / "venue.sock");
        if (argc == 1) std::filesystem::remove_all(root);
        std::cout << "ok\n";
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
