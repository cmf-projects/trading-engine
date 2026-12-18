#include "app/estimator_feed.hpp"

#include "estimator/checkpoint.hpp"
#include "estimator/ensemble.hpp"
#include "estimator/model.hpp"
#include "estimator/rv_model.hpp"
#include "strategy/gamma_scalping/black76.hpp"
#include "strategy/gamma_scalping/realized_vol.hpp"

#include <algorithm>
#include <filesystem>
#include <limits>
#include <map>
#include <numeric>
#include <sstream>
#include <stdexcept>
#include <vector>

#ifndef TE_SOURCE_REVISION
#define TE_SOURCE_REVISION "unknown"
#endif

namespace te {
namespace {

using Status = std::expected<void, std::string>;

std::optional<std::uint64_t> QuoteTime(const Book* book) {
    if (!book || !book->bid_time_ns || !book->ask_time_ns) return {};
    return std::min(*book->bid_time_ns, *book->ask_time_ns);
}

bool FutureTimestamp(const Book* book, std::uint64_t now) {
    return book && ((book->bid_time_ns && *book->bid_time_ns > now) ||
                    (book->ask_time_ns && *book->ask_time_ns > now));
}

bool Stale(std::optional<std::uint64_t> quote, std::uint64_t now, std::uint64_t max_age) {
    return quote && *quote <= now && now - *quote > max_age;
}

std::uint64_t NextIvSample(std::uint64_t now, std::uint64_t interval) {
    const auto remainder = interval - now % interval;
    constexpr auto max = std::numeric_limits<std::uint64_t>::max();
    return remainder <= max - now ? now + remainder : max;
}

struct Quote {
    std::optional<double> bid, ask;
    [[nodiscard]] bool valid(bool positive) const {
        return bid && ask && std::isfinite(*bid) && std::isfinite(*ask) &&
            (positive ? *bid > 0 : *bid >= 0) && *ask >= *bid;
    }
};

Quote Prices(const Book* book, double tick) {
    Quote result;
    if (!book) return result;
    if (!book->bids.empty()) result.bid = PriceToDouble(book->bids.front().price, tick);
    if (!book->asks.empty()) result.ask = PriceToDouble(book->asks.front().price, tick);
    return result;
}

std::uint64_t CommonClose(const MarketTime& clock, int option_expiry, int future_expiry, std::uint64_t now) {
    return std::min(clock.SessionEnd(option_expiry, true, now).value_or(now),
                    clock.SessionEnd(future_expiry, false, now).value_or(now));
}

EstimatorObservation Observe(const Leg& leg, const ExpiryNode* expiry, const MarketTime& clock,
                             std::uint64_t now, std::uint64_t max_age, std::uint64_t common_close,
                             bool need_iv, EstimatorInputs::Computations& computations) {
    EstimatorObservation sample;
    const auto* future = expiry ? expiry->future : nullptr;
    sample.instrument = {.option_id = leg.book->component_id, .symbol = leg.book->component_id,
        .underlying_id = future ? future->component_id : "", .expiry = leg.expiry, .strike = leg.strike,
        .right = leg.kind == LegKind::Call ? 'C' : 'P', .expiry_ns = clock.Expiry(leg.expiry)};
    sample.option_quote_ns = QuoteTime(leg.book);
    sample.underlying_quote_ns = QuoteTime(future);
    const auto option_quote = Prices(leg.book, leg.tick);
    const auto future_quote = Prices(future, expiry ? expiry->future_tick : 0);
    sample.option_bid = option_quote.bid;
    sample.option_ask = option_quote.ask;
    const double tenor = clock.Tenor(leg.expiry, now);
    sample.time_to_expiry = tenor;
    if (future_quote.valid(true)) sample.forward_mid = std::midpoint(*future_quote.bid, *future_quote.ask);
    if (now >= sample.instrument.expiry_ns || tenor <= 0) sample.status = "expired";
    else if (!future) sample.status = "missing_underlying";
    else if (!clock.CanTrade(leg.expiry, true, now) || !clock.CanTrade(expiry->future_expiry, false, now))
        sample.status = "session_closed";
    else if (FutureTimestamp(leg.book, now) || FutureTimestamp(future, now)) sample.status = "future_quote";
    else if (!sample.option_quote_ns || !sample.underlying_quote_ns) sample.status = "missing_timestamp";
    else if (now - *sample.option_quote_ns > max_age || now - *sample.underlying_quote_ns > max_age)
        sample.status = "stale_quote";
    else if (!option_quote.valid(false) || !future_quote.valid(true)) sample.status = "invalid_quote";
    if (sample.status != "ok") return sample;
    sample.valid_until_ns = common_close;
    if (!need_iv) return sample;
    ++computations.iv_mid;
    const auto side = leg.kind == LegKind::Call ? OptionRight::Call : OptionRight::Put;
    // The existing feed strategy uses unit discounting. Log the same raw Black-76
    // inversion, independently of Kalman/smile estimates and trading eligibility.
    sample.iv_bid = ImpliedVol(side, *sample.forward_mid, leg.strike, tenor, *option_quote.bid);
    sample.iv_ask = ImpliedVol(side, *sample.forward_mid, leg.strike, tenor, *option_quote.ask);
    sample.iv_mid = ImpliedVol(side, *sample.forward_mid, leg.strike, tenor,
                               std::midpoint(*option_quote.bid, *option_quote.ask));
    if (!sample.iv_bid || !sample.iv_mid || !sample.iv_ask || *sample.iv_ask < *sample.iv_bid)
        sample.status = "invalid_iv";
    return sample;
}

} // namespace

Status EstimatorFeed::Begin(const Config& cfg) {
    if (cfg.estimator.target == "surface") {
        if (cfg.run_task != "estimator") return std::unexpected("surface requires a research slot");
        if (auto status = ValidateEstimatorSettings(cfg.estimator); !status) return status;
    }
    if (cfg.estimator.ensemble) {
        if (cfg.run_task != "estimator") return std::unexpected("ensemble requires a research slot");
        if (auto status = ValidateEstimatorSettings(cfg.estimator); !status) return status;
        if (cfg.estimator.ensemble->weights.size() != cfg.estimator.models.size())
            return std::unexpected("ensemble slot requires only selected models, use LoadPopulationConfig");
    } else if (cfg.run_task == "estimator" && cfg.estimator.models.size() != 1) {
        return std::unexpected("research slot requires one selected estimator model");
    }
    const bool enabled = cfg.estimator.enabled || cfg.run_task == "estimator";
    if (enabled) inputs_.emplace(cfg);
    const auto directory = std::filesystem::path(cfg.dump_dir.empty() ? "dump" : cfg.dump_dir) / cfg.population_id /
        std::to_string(cfg.slot_id) / "estimator";
    std::error_code error;
    if (std::filesystem::is_symlink(directory, error))
        return std::unexpected("estimator output directory must not be a symlink: " + directory.string());
    if (error && error != std::errc::no_such_file_or_directory)
        return std::unexpected("inspect estimator output directory " + directory.string() + ": " + error.message());
    // Match the session dump's repeat-run convention while holding its lock.
    // Remove only our known outputs; do not recursively remove user files.
    for (const auto name : {"manifest.json", "instruments.tsv", "observations.tsv", "forecasts.tsv", "scores.tsv", "members.tsv",
                            "metrics_by_option.tsv", "metrics_by_future.tsv"}) {
        const auto file = directory / name;
        error.clear();
        if (std::filesystem::is_directory(file, error))
            return std::unexpected("estimator output is a directory: " + file.string());
        error.clear();
        std::filesystem::remove(file, error);
        if (error) return std::unexpected("remove old estimator output " + file.string() + ": " + error.message());
    }
    if (!enabled) return {};
    std::ostringstream provenance;
    provenance << "source_revision=" << TE_SOURCE_REVISION << '\n';
    if (cfg.estimator.target == "rv") provenance << "raw_rv_price=two_sided_futures_mid\n";
    else provenance << "raw_iv_model=Black76\ndiscount=1\n";
    WriteConfig(provenance, cfg);
    auto settings = cfg.estimator;
    settings.enabled = true;
    const auto begin = [&](auto& journal) { return journal.Begin(directory.string(), settings, provenance.str()); };
    Status status;
    if (settings.target == "surface") status = begin(surface_journal_.emplace());
    else if (settings.target == "rv") status = begin(rv_journal_.emplace());
    else status = begin(journal_);
    begun_ = status.has_value();
    return status;
}

Status EstimatorFeed::OnTick(const SlotBooks& books, std::uint64_t now) {
    if (!begun_) return {};
    auto* iv = rv_journal_ || surface_journal_ ? nullptr : &journal_;
    return inputs_->Tick(books, now, false, iv, rv_journal_ ? &*rv_journal_ : nullptr,
                         surface_journal_ ? &*surface_journal_ : nullptr);
}

EstimatorInputs::EstimatorInputs(const Config& cfg)
    : settings_(cfg.estimator), research_(cfg.run_task == "estimator"),
      weekdays_only_(cfg.market_time.weekdays_only), tick_size_(std::stod(cfg.tick_size)) {
    if (settings_.sample_seconds <= 0 || settings_.max_quote_age_seconds < 0)
        throw std::invalid_argument("invalid estimator sample interval or quote age");
    clock_.Configure(cfg.market_time);
    if (cfg.market_time.timezone != "UTC") zone_ = std::chrono::locate_zone(cfg.market_time.timezone);
}

template<class Model, class Journal>
Status EstimatorInputs::Attach(const std::string& id, Group<Model>& group, Journal& journal) {
    if (group.owned) return {};
    // Forecast after completing this sample, before advancing to the next grid
    // point. The arriving tick may be later than several RV sample times.
    const auto clock = [this] { return estimator::Timestamp{previous_sample_ns_.value()}; };
    if constexpr (std::same_as<Model, Iv>) {
        group.owned = settings_.ensemble ? estimator::MakeIvEnsemble(settings_, clock)
                                        : estimator::MakeIvEstimator(settings_.models.front(), clock);
        group.requested = group.owned->Requirements().iv_mid;
    } else {
        group.owned = settings_.ensemble ? estimator::MakeRvEnsemble(settings_, id, clock)
                                        : estimator::MakeRvEstimator(settings_.models.front(), settings_.sample_seconds, id, clock);
        group.requested = group.owned->Requirements().log_return;
    }
    const auto& times = group.models[group.owned.get()];
    return journal.Bind(id, *group.owned, [&times] {
        return estimator::SourceTimes{times.observation, times.option_quote, times.future_quote};
    });
}

const ObservationTimes& EstimatorInputs::Bind(const std::string& id, Iv& model) {
    if (last_tick_ns_ || id.empty() || settings_.target != "iv" || model.Requirements().log_return ||
        model.Requirements().spread ||
        !bound_.insert(&model).second)
        throw std::invalid_argument("invalid IV input binding");
    auto& group = iv_[id];
    group.requested |= model.Requirements().iv_mid;
    return group.models[&model];
}

const ObservationTimes& EstimatorInputs::Bind(const std::string& id, Rv& model) {
    if (last_tick_ns_ || id.empty() || settings_.target != "rv" || model.Requirements().iv_mid ||
        !bound_.insert(&model).second)
        throw std::invalid_argument("invalid RV input binding");
    auto& group = rv_[id];
    group.requested |= model.Requirements().log_return;
    return group.models[&model];
}

std::optional<estimator::GapEvent> EstimatorInputs::Gap(std::uint64_t now, bool option, bool missing, bool stale) const {
    using namespace std::chrono;
    using enum estimator::GapReason;
    if (!previous_sample_ns_ || *previous_sample_ns_ >= now) return {};
    const auto from = *previous_sample_ns_;
    auto reason = stale ? StaleQuote : MissingData;
    // Use recurring hours here. The end of a contract is not a session break.
    const auto closed = [&](bool is_option) { return !clock_.CanTrade(0, is_option, from, now - from); };
    if (halted_ || halt_since_sample_) reason = TradingHalt;
    else if (closed(false) || (option && closed(true))) {
        const auto day = [&](std::uint64_t ns) {
            const sys_time<nanoseconds> time{nanoseconds{ns}};
            return zone_ ? floor<days>(zone_->to_local(time)) : local_days{floor<days>(time).time_since_epoch()};
        };
        const auto start = day(from), end = day(now);
        reason = start == end ? SessionBreak : Overnight;
        if (weekdays_only_ && (weekday{start} == Sunday || Saturday - weekday{start} <= end - start))
            reason = Weekend;
    } else if (!missing && !stale) return {};
    return estimator::GapEvent{reason, {from}, {now}};
}

Status EstimatorInputs::OnTick(const SlotBooks& books, std::uint64_t now, bool halt) {
    return Tick(books, now, halt, nullptr, nullptr, nullptr);
}

void EstimatorInputs::UpdateHalt(std::uint64_t now, bool halt) {
    // A replay of the halt at the last sampled boundary is already accounted
    // for. A new snapshot at that timestamp can still change the visible book.
    if (halt && (!halted_ || previous_sample_ns_ != now)) halt_since_sample_ = true;
    halted_ = halt;
}

Status EstimatorInputs::Tick(const SlotBooks& books, std::uint64_t now, bool halt,
                             EstimatorJournal* journal, RvJournal* rv_journal, SurfaceJournal* surface_journal) {
    if (last_tick_ns_ && now < *last_tick_ns_)
        return std::unexpected("estimator feed clock moved backwards");
    last_tick_ns_ = now;
    if (settings_.target == "rv") return OnRvTick(books, now, halt, rv_journal);
    UpdateHalt(now, halt);
    if (next_sample_ns_ && now < *next_sample_ns_) return {};
    const auto interval = static_cast<std::uint64_t>(settings_.sample_seconds) * kNanosecondsPerSecond;
    next_sample_ns_ = NextIvSample(now, interval);
    std::vector<Leg> legs;
    legs.reserve(books.books.size());
    for (const auto& book : books.books) {
        if (const auto desc = DescribeEncoded(book.component_id, tick_size_))
            legs.push_back({&book, desc->tick, desc->kind, desc->expiry, desc->strike});
    }
    const auto chain = BuildChain(legs, true);
    std::vector<EstimatorObservation> observations;
    observations.reserve(legs.size());
    std::map<std::pair<int, int>, std::uint64_t> session_closes;
    const auto max_age = settings_.max_quote_age_seconds * kNanosecondsPerSecond;
    for (const auto& leg : legs) {
        if (leg.kind != LegKind::Call && leg.kind != LegKind::Put) continue;
        const auto group = iv_.find(leg.book->component_id);
        if (!journal && !surface_journal && group == iv_.end()) continue;
        const auto expiry = std::ranges::find(chain.expiries, leg.expiry, &ExpiryNode::expiry);
        ExpiryNode binding;
        if (expiry != chain.expiries.end()) {
            binding.expiry = expiry->expiry;
            binding.future = expiry->future;
            binding.future_tick = expiry->future_tick;
            binding.future_expiry = expiry->future_expiry;
        }
        // Keep the IV basis of this contract fixed once resolved. A later book
        // arrival must not silently substitute another futures maturity.
        const auto pinned = underlying_by_option_.find(leg.book->component_id);
        if (pinned != underlying_by_option_.end()) {
            binding.future = books.Find(pinned->second);
            const auto description = DescribeEncoded(pinned->second, tick_size_);
            binding.future_tick = description ? description->tick : 0;
            binding.future_expiry = description ? description->expiry : 0;
        } else if (binding.future) {
            underlying_by_option_.emplace(leg.book->component_id, binding.future->component_id);
        }
        std::uint64_t close = 0;
        if (binding.future) {
            const auto key = std::pair{leg.expiry, binding.future_expiry};
            auto [item, inserted] = session_closes.try_emplace(key);
            if (inserted) item->second = CommonClose(clock_, leg.expiry, binding.future_expiry, now);
            close = item->second;
        }
        observations.push_back(Observe(leg, &binding, clock_, now, max_age, close,
            journal || surface_journal || (!halted_ && group->second.requested), computations_));
        auto& row = observations.back();
        if (surface_journal && row.status == "ok") {
            const auto option = *row.option_quote_ns, future = *row.underlying_quote_ns;
            if (!clock_.CanTrade(leg.expiry, true, option, now - option) ||
                !clock_.CanTrade(binding.future_expiry, false, future, now - future))
                row.status = "previous_session_quote";
            else if (*row.iv_mid < *row.iv_bid || *row.iv_mid > *row.iv_ask)
                row.status = "invalid_iv";
        }
    }
    if (surface_journal) return SampleSurface(now, observations, *surface_journal);
    if (journal && !research_) return journal->OnSample(now, observations);
    std::unordered_map<std::string, const EstimatorObservation*> samples;
    for (const auto& row : observations) {
        const auto& id = row.instrument.option_id;
        if (journal) {
            if (auto status = Attach(id, iv_[id], *journal); !status) return status;
        }
        samples.emplace(id, &row);
    }
    for (auto& [id, group] : iv_) {
        const auto* row = samples[id];
        const bool stale = row && (Stale(row->option_quote_ns, now, max_age) ||
                                   Stale(row->underlying_quote_ns, now, max_age));
        const bool valid = !halted_ && row && (row->status == "ok" || row->status == "invalid_iv");
        // The journal requires the midpoint to be bracketed by both side IVs.
        // Keep this validity check only for models requesting IV.
        const bool valid_iv = valid && group.requested && row->status == "ok" &&
            *row->iv_bid <= *row->iv_mid && *row->iv_mid <= *row->iv_ask;
        for (auto& [model, times] : group.models) {
            const bool requested = model->Requirements().iv_mid;
            const bool missing = !(requested ? valid_iv : valid);
            if (const auto gap = Gap(now, true, missing, stale)) model->OnGap(*gap);
            if (missing) continue;
            const estimator::IvObservation obs{{now}, requested ? row->iv_mid : std::nullopt,
                estimator::Timestamp{*row->option_quote_ns}, estimator::Timestamp{*row->underlying_quote_ns}};
            if (model->Observe(obs)) times = {obs.time, obs.option_quote, obs.underlying_quote};
        }
    }
    previous_sample_ns_ = now;
    halt_since_sample_ = false;
    if (journal) return journal->OnSample(now, observations);
    return {};
}

Status EstimatorInputs::SampleSurface(std::uint64_t now, std::vector<EstimatorObservation>& rows, SurfaceJournal& journal) {
    std::map<SliceKey, std::vector<EstimatorObservation>> grouped;
    for (auto& row : rows) {
        const auto& instrument = row.instrument;
        if (instrument.underlying_id.empty() || instrument.expiry_ns <= now) continue;
        SliceKey key{instrument.underlying_id, instrument.expiry};
        auto [it, inserted] = surface_.try_emplace(key);
        if (inserted) {
            it->second.expiry_ns = instrument.expiry_ns;
            it->second.model = estimator::MakeSurfaceEstimator(settings_.models.front(), [this] {
                return estimator::Timestamp{previous_sample_ns_.value()};
            });
        }
        grouped[key].push_back(std::move(row));
    }
    // Keep an explicit empty slice when all its contracts disappear. A prior
    // valid surface must not become the fact for a later missing observation.
    std::vector<SurfaceSample> samples;
    samples.reserve(surface_.size());
    for (auto& [key, slice] : surface_) {
        if (slice.expiry_ns <= now) continue;
        estimator::SurfaceObservation snapshot{{now}, key.first, key.second, slice.expiry_ns, {}};
        if (const auto found = grouped.find(key); found != grouped.end() && !halted_) {
            try {
                snapshot = estimator::BuildSurface({now}, found->second, settings_.surface_k);
            } catch (const std::invalid_argument& error) {
                return std::unexpected("surface " + key.first + ": " + error.what());
            }
        } else {
            for (double k : settings_.surface_k)
                snapshot.nodes.push_back({k, {}, {}, 0, halted_ ? "trading_halt" : "missing_instrument"});
        }
        const bool available = std::ranges::any_of(snapshot.nodes, [](const auto& node) { return node.iv.has_value(); });
        const bool stale = !available && std::ranges::any_of(snapshot.nodes, [](const auto& node) {
            return node.status == "stale_quote";
        });
        if (auto gap = Gap(now, true, !available, stale)) slice.model->OnGap(*gap);
        if (available && !slice.model->Observe(snapshot))
            return std::unexpected("surface estimator rejected observation for " + key.first);
        samples.push_back({std::move(snapshot), slice.model.get()});
    }
    previous_sample_ns_ = now;
    halt_since_sample_ = false;
    return journal.OnSample(now, samples);
}

Status EstimatorInputs::SampleRv(std::uint64_t now, std::uint64_t interval, RvJournal* journal) {
    rv_sample_ = visible_futures_;
    for (auto& row : rv_sample_) {
        row.valid_until_ns = clock_.SessionEnd(row.expiry, false, now).value_or(0);
        if (row.valid_until_ns && row.quote_ns && *row.quote_ns <= now &&
            !clock_.CanTrade(row.expiry, false, *row.quote_ns, now - *row.quote_ns))
            row.status = "previous_session_quote";
    }
    if (!journal || research_) {
        std::unordered_map<std::string, RvObservation*> samples;
        for (auto& row : rv_sample_) {
            if (journal) {
                if (auto status = Attach(row.future_id, rv_[row.future_id], *journal); !status) return status;
            }
            samples.emplace(row.future_id, &row);
        }
        for (auto& [id, group] : rv_) {
            auto* row = samples[id];
            const bool stale = row && Stale(row->quote_ns, now, settings_.max_quote_age_seconds * kNanosecondsPerSecond);
            const bool valid = !halted_ && row && row->status == "ok" && row->valid_until_ns > now &&
                row->quote_ns && *row->quote_ns <= now && row->mid && !stale;
            const auto gap = Gap(now, false, !valid, stale);
            std::optional<double> ret;
            if (valid && group.previous_mid && !gap && group.requested) {
                ++computations_.log_return;
                ret = LogReturn(*group.previous_mid, *row->mid);
                row->prepared_log_return = ret;
            }
            group.previous_mid = valid ? row->mid : std::nullopt;
            std::optional<double> spread;
            for (auto& [model, times] : group.models) {
                const auto requirements = model->Requirements();
                const bool requested = requirements.log_return;
                if (gap) model->OnGap(*gap);
                else if (requested && !ret && previous_sample_ns_) {
                    model->OnGap({estimator::GapReason::MissingData, {*previous_sample_ns_}, {now}});
                }
                if (!valid || (requested && !ret)) continue;
                if (requirements.spread && !spread) {
                    const auto& contract = future_contracts_.at(id).value();
                    spread = contract.ask - contract.bid;
                    ++computations_.spread;
                }
                const estimator::RvObservation obs{{now}, requested ? ret : std::nullopt,
                    estimator::Timestamp{*row->quote_ns}, requirements.spread ? spread : std::nullopt};
                if (model->Observe(obs)) times = {obs.time, {}, obs.future_quote};
            }
        }
        previous_sample_ns_ = now;
        halt_since_sample_ = false;
    }
    if (journal) {
        if (auto status = journal->OnSample(now, rv_sample_); !status) return status;
    }
    if (now > std::numeric_limits<std::uint64_t>::max() - interval)
        return std::unexpected("RV sample timestamp overflow");
    next_sample_ns_ = now + interval;
    return {};
}

Status EstimatorInputs::OnRvTick(const SlotBooks& books, std::uint64_t now, bool halt, RvJournal* journal) {
    const auto interval = settings_.sample_seconds * kNanosecondsPerSecond;
    if (!next_sample_ns_) next_sample_ns_ = now;
    // Books already contains the arriving tick. Earlier grid points can only use
    // the snapshot saved from the preceding tick, including its missing sides.
    while (*next_sample_ns_ < now) {
        if (auto status = SampleRv(*next_sample_ns_, interval, journal); !status) return status;
    }
    UpdateHalt(now, halt);
    ReadFutures(books, now, journal != nullptr);
    if (*next_sample_ns_ == now) return SampleRv(now, interval, journal);
    return {};
}

void EstimatorInputs::ReadFutures(const SlotBooks& books, std::uint64_t now, bool all) {
    visible_futures_.clear();
    for (const auto& book : books.books) {
        if (!all && !rv_.contains(book.component_id)) continue;
        auto [it, inserted] = future_contracts_.try_emplace(book.component_id);
        if (inserted) {
            const auto desc = DescribeEncoded(book.component_id, tick_size_);
            if (desc && desc->kind == LegKind::Future) {
                const auto cutoff = clock_.LastTrade(desc->expiry, false);
                if (cutoff) it->second = FutureContract{desc->expiry, desc->tick, cutoff};
            }
        }
        if (!it->second || now >= it->second->last_trade_ns) continue;
        auto& contract = *it->second;
        const auto quote = Prices(&book, contract.tick);
        const auto mid = quote.valid(true) ? std::optional(std::midpoint(*quote.bid, *quote.ask)) : std::nullopt;
        if (mid) {
            contract.bid = *quote.bid;
            contract.ask = *quote.ask;
        }
        visible_futures_.push_back({.future_id = book.component_id, .expiry = contract.expiry,
            .last_trade_ns = contract.last_trade_ns, .mid = mid, .quote_ns = QuoteTime(&book),
            .status = FutureTimestamp(&book, now) ? "future_quote" : "ok"});
    }
}

template<class Model, class Journal>
void EstimatorInputs::CheckpointGroups(checkpoint::Archive& ar, const SlotBooks& books,
        std::unordered_map<std::string, Group<Model>>& groups, Journal& journal) {
    constexpr bool iv = std::same_as<Model, Iv>;
    // Models exist only for contracts seen on a sample. Other books may
    // have arrived between that sample and the checkpoint tick.
    std::vector<std::string> ids;
    if (!ar.Loading()) {
        for (const auto& [id, group] : groups) ids.push_back(id);
        std::ranges::sort(ids);
    }
    ar.Field("contracts", ids);
    ar.Require(std::ranges::is_sorted(ids) && std::ranges::adjacent_find(ids) == ids.end(),
               "invalid estimator contract list");
    auto models = ar.Object("models");
    for (const auto& id : ids) {
        ar.Require(books.Find(id) && !id.contains('\0'), "missing estimator book for " + id);
        auto& group = groups[id];
        if (ar.Loading()) {
            if (auto status = Attach(id, group, journal); !status) throw std::runtime_error(status.error());
        }
        auto state = models.Object(id.c_str());
        auto& times = group.models.at(group.owned.get());
        state.Field("observation", times.observation);
        if constexpr (iv) state.Field("option_quote", times.option_quote);
        else state.Field("previous_mid", group.previous_mid);
        state.Field("future_quote", times.future_quote);
        const auto valid_quote = [&](const auto& quote) {
            if (!times.observation) return !quote;
            return quote && *quote <= *times.observation &&
                times.observation->ns - quote->ns <= settings_.max_quote_age_seconds * kNanosecondsPerSecond;
        };
        state.Require((!times.observation || times.observation->ns <= *previous_sample_ns_) &&
                      valid_quote(times.future_quote) && (!iv || valid_quote(times.option_quote)),
                      "invalid estimator source times for " + id);
        if constexpr (!iv) {
            const auto interval = settings_.sample_seconds * kNanosecondsPerSecond;
            state.Require(!times.observation || (*previous_sample_ns_ - times.observation->ns) % interval == 0,
                          "RV observation outside sample grid for " + id);
        }
        auto history = state.Object("history");
        group.owned->Checkpoint(history);
        state.Match("ready", group.owned->Ready());
    }

    // Bind all callbacks before restoring pending forecasts. Validate the
    // decoded contracts against the independent metadata in the journal.
    auto data = ar.Object("journal");
    journal.Checkpoint(data);
    ar.Require(journal.LastSample() == previous_sample_ns_, "estimator journal sample time mismatch");
    for (const auto& id : ids) {
        if constexpr (iv) {
            const auto& instrument = journal.Instrument(id);
            const auto leg = DescribeEncoded(id, tick_size_);
            ar.Require(leg && (leg->kind == LegKind::Call || leg->kind == LegKind::Put) &&
                       instrument.symbol == id && leg->expiry == instrument.expiry &&
                       instrument.expiry_ns == clock_.Expiry(leg->expiry) && leg->strike == instrument.strike &&
                       instrument.right == (leg->kind == LegKind::Call ? 'C' : 'P'),
                       "IV option contract mismatch for " + id);
            const auto& underlying = instrument.underlying_id;
            if (underlying.empty()) continue;
            const auto future = DescribeEncoded(underlying, tick_size_);
            ar.Require(books.Find(underlying) && future && future->kind == LegKind::Future &&
                       std::abs(CalendarDays(future->expiry) - CalendarDays(leg->expiry)) <= 3,
                       "invalid IV underlying for " + id);
            if (ar.Loading()) underlying_by_option_.emplace(id, underlying);
            else ar.Require(underlying_by_option_.at(id) == underlying, "IV underlying mismatch for " + id);
        } else {
            const auto& contract = future_contracts_.at(id);
            ar.Require(contract && journal.MatchesFuture(id, contract->expiry, contract->last_trade_ns),
                       "RV future contract mismatch for " + id);
            const auto mid = groups.at(id).previous_mid;
            ar.Require((!mid || *mid > 0) && (halted_ || mid == journal.PreviousMid(id)),
                       "RV previous mid mismatch for " + id);
        }
    }
}

void EstimatorFeed::Checkpoint(checkpoint::Archive& ar, const SlotBooks& books) {
    ar.Require(!surface_journal_, "surface checkpoints are unsupported");
    ar.Require(begun_ && inputs_ && inputs_->research_, "checkpoint requires an active research slot");
    auto& inputs = *inputs_;
    ar.Require(!ar.Loading() || !inputs.last_tick_ns_, "cannot resume after the first tick");
    if (ar.Loading()) inputs.last_tick_ns_ = ar.Time();
    ar.Field("previous_sample_ns", inputs.previous_sample_ns_);
    ar.Field("next_sample_ns", inputs.next_sample_ns_);
    ar.Field("halted", inputs.halted_);
    ar.Field("halt_since_sample", inputs.halt_since_sample_);
    ar.Require(inputs.last_tick_ns_ == ar.Time() && inputs.previous_sample_ns_ &&
               *inputs.previous_sample_ns_ <= ar.Time() && inputs.next_sample_ns_ &&
               *inputs.next_sample_ns_ > ar.Time(), "invalid estimator checkpoint time");
    const auto interval = inputs.settings_.sample_seconds * kNanosecondsPerSecond;
    const auto previous = *inputs.previous_sample_ns_;
    if (rv_journal_) {
        ar.Require(*inputs.next_sample_ns_ - previous == interval, "invalid RV sample grid");
        // A later tick can cross several grid points. Recreate the prior
        // snapshot without advancing the grid or triggering a model update.
        if (ar.Loading()) inputs.ReadFutures(books, ar.Time(), true);
        inputs.CheckpointGroups(ar, books, inputs.rv_, *rv_journal_);
    } else {
        ar.Require(*inputs.next_sample_ns_ == NextIvSample(previous, interval), "invalid IV sample grid");
        inputs.CheckpointGroups(ar, books, inputs.iv_, journal_);
    }
}

Status EstimatorFeed::Finish(std::uint64_t now) {
    if (!begun_) return {};
    if (surface_journal_) return surface_journal_->Finish(now);
    if (rv_journal_) return rv_journal_->Finish();
    // A short horizon may end between the last IV sample and the final
    // tick. Leave it for the continuation, which will see the next sample.
    if (inputs_->research_ && !inputs_->settings_.checkpoint_out.empty())
        now = std::min(now, journal_.LastSample().value_or(now));
    return journal_.Finish(now);
}

} // namespace te
