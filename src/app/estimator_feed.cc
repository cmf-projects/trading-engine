#include "app/estimator_feed.hpp"

#include "strategy/gamma_scalping/black76.hpp"

#include <algorithm>
#include <filesystem>
#include <limits>
#include <map>
#include <numeric>
#include <sstream>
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

// CanTrade's delay is measured within the session containing now. Unlike a
// lookup at now + delay, it is monotonic even across overnight closures.
std::uint64_t CommonClose(const MarketTime& clock, int option_expiry, int future_expiry, std::uint64_t now) {
    if (!clock.CanTrade(option_expiry, true, now) || !clock.CanTrade(future_expiry, false, now)) return now;
    const auto deadline = std::min(clock.LastTrade(option_expiry), clock.LastTrade(future_expiry, false));
    if (deadline <= now) return now;
    std::uint64_t low = 0, high = deadline - now;
    while (high - low > 1) {
        const auto middle = low + (high - low) / 2;
        if (clock.CanTrade(option_expiry, true, now, middle) && clock.CanTrade(future_expiry, false, now, middle))
            low = middle;
        else
            high = middle;
    }
    return now + high;
}

EstimatorObservation Observe(const Leg& leg, const ExpiryNode* expiry, const MarketTime& clock,
                             std::uint64_t now, std::uint64_t max_age, std::uint64_t common_close) {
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
    config_ = cfg;
    const bool enabled = cfg.estimator.enabled || cfg.run_task == "estimator";
    if (enabled) clock_.Configure(cfg.market_time);
    const auto directory = std::filesystem::path(cfg.dump_dir.empty() ? "dump" : cfg.dump_dir) / cfg.population_id /
        std::to_string(cfg.slot_id) / "estimator";
    std::error_code error;
    if (std::filesystem::is_symlink(directory, error))
        return std::unexpected("estimator output directory must not be a symlink: " + directory.string());
    if (error && error != std::errc::no_such_file_or_directory)
        return std::unexpected("inspect estimator output directory " + directory.string() + ": " + error.message());
    // Match the session dump's repeat-run convention while holding its lock.
    // Remove only our known outputs; do not recursively remove user files.
    for (const auto name : {"manifest.json", "instruments.tsv", "observations.tsv", "forecasts.tsv", "scores.tsv",
                            "metrics_by_option.tsv"}) {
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
    provenance << "source_revision=" << TE_SOURCE_REVISION << "\nraw_iv_model=Black76\ndiscount=1\n";
    WriteConfig(provenance, cfg);
    auto settings = cfg.estimator;
    settings.enabled = true;
    auto status = journal_.Begin(directory.string(), settings, provenance.str());
    begun_ = status.has_value();
    return status;
}

Status EstimatorFeed::OnTick(const SlotBooks& books, std::uint64_t now) {
    if (!begun_) return {};
    if (last_tick_ns_ && now < *last_tick_ns_)
        return std::unexpected("estimator feed clock moved backwards");
    last_tick_ns_ = now;
    if (next_sample_ns_ && now < *next_sample_ns_) return {};
    const auto interval = static_cast<std::uint64_t>(config_.estimator.sample_seconds) * kNanosecondsPerSecond;
    const auto remainder = interval - now % interval;
    next_sample_ns_ = remainder <= std::numeric_limits<std::uint64_t>::max() - now
        ? now + remainder : std::numeric_limits<std::uint64_t>::max();
    std::vector<Leg> legs;
    legs.reserve(books.books.size());
    const double tick_size = std::stod(config_.tick_size);
    for (const auto& book : books.books) {
        if (const auto desc = DescribeEncoded(book.component_id, tick_size))
            legs.push_back({&book, desc->tick, desc->kind, desc->expiry, desc->strike});
    }
    const auto chain = BuildChain(legs, true);
    std::vector<EstimatorObservation> observations;
    observations.reserve(legs.size());
    std::map<std::pair<int, int>, std::uint64_t> session_closes;
    for (const auto& leg : legs) {
        if (leg.kind != LegKind::Call && leg.kind != LegKind::Put) continue;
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
            const auto description = DescribeEncoded(pinned->second, tick_size);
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
        observations.push_back(Observe(leg, &binding, clock_, now,
            static_cast<std::uint64_t>(config_.estimator.max_quote_age_seconds) * kNanosecondsPerSecond, close));
    }
    std::ranges::sort(observations, {}, [](const auto& observation) { return observation.instrument.option_id; });
    return journal_.OnSample(now, observations);
}

Status EstimatorFeed::Finish(std::uint64_t now) {
    if (!begun_) return {};
    return journal_.Finish(now);
}

} // namespace te
