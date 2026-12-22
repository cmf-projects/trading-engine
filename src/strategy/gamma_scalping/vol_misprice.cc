#include "strategy/gamma_scalping/vol_misprice.hpp"

#include "book/book.hpp"
#include "strategy/gamma_scalping/numeric.hpp"

#include <algorithm>
#include <cmath>
#include <limits>
#include <optional>
#include <numeric>

namespace te {
namespace {

std::uint64_t HoldingNanoseconds(double seconds) {
    constexpr auto max = std::numeric_limits<std::uint64_t>::max();
    const double ns = std::ceil(seconds * kNanosecondsPerSecond);
    if (!(ns > 0)) {
        return 0;
    }
    return ns >= static_cast<double>(max) ? max : static_cast<std::uint64_t>(ns);
}

std::uint64_t HoldingEnd(const Position& position, std::uint64_t first_fill, double holding_seconds) {
    const auto duration = position.entry_horizon ? position.entry_horizon->holding_ns
                                                : HoldingNanoseconds(holding_seconds);
    return first_fill + std::min(duration, std::numeric_limits<std::uint64_t>::max() - first_fill);
}

int QuantityAtAsk(const Book& book, int remaining) {
    return static_cast<int>(std::min<std::uint64_t>(book.asks.front().qty, remaining));
}

struct Touch {
    double bid = 0;
    double ask = 0;
};

[[nodiscard]] const ExpiryNode* ActiveExpiry(const Chain& chain, int expiry_date) {
    if (expiry_date == 0) {
        return chain.expiries.size() == 1 ? &chain.expiries.front() : nullptr;
    }
    const auto found = std::ranges::find(chain.expiries, expiry_date, &ExpiryNode::expiry);
    return found == chain.expiries.end() ? nullptr : &*found;
}

[[nodiscard]] std::optional<double> TopPrice(const std::vector<Level>& levels, double tick_size) {
    if (levels.empty() || levels.front().qty == 0) {
        return std::nullopt;
    }
    const std::optional<double> price = PriceToDouble(levels.front().price, tick_size);
    if (!price || !(*price > 0.0)) {
        return std::nullopt;
    }
    return price;
}

bool HasCloseTouch(const Book* book, double tick, double position, std::uint64_t now, std::uint64_t age) {
    if (!book || position == 0) return false;
    const auto time = position < 0 ? book->ask_time_ns : book->bid_time_ns;
    return time && *time <= now && now - *time <= age &&
           TopPrice(position < 0 ? book->asks : book->bids, tick).has_value();
}

// Both sides of the touch, the bid positive and not above the ask.
[[nodiscard]] std::optional<Touch> Best(const Book* book, double tick_size) {
    if (book == nullptr) {
        return std::nullopt;
    }
    const std::optional<double> bid = TopPrice(book->bids, tick_size);
    const std::optional<double> ask = TopPrice(book->asks, tick_size);
    if (!bid || !ask || !(*ask >= *bid)) {
        return std::nullopt;
    }
    return Touch{*bid, *ask};
}

}  // namespace

double VolMisprice::EstimateHedgeCostTicks(double current_ticks, const std::string& component,
                                          std::uint64_t time_ns) {
    if (hedge_spread_mode == HedgeSpreadMode::Fixed) {
        return hedge_cost_ticks;
    }
    if (hedge_spread_mode == HedgeSpreadMode::Current) {
        return current_ticks;
    }

    constexpr std::uint64_t kMinuteNs = 60'000'000'000ULL;
    const std::uint64_t minute = time_ns / kMinuteNs;
    if (spread_component_ != component || (spread_minute_ && minute < *spread_minute_)) {
        spread_history_ = {};
        spread_minute_.reset();
        spread_component_ = component;
    }
    if (spread_minute_ != minute) {
        const std::uint64_t window_minutes = hedge_spread_window_days * (24 * 60ULL);
        auto& samples = spread_history_[(minute / 60) % 24];
        while (!samples.empty() && minute - samples.front().minute > window_minutes) {
            samples.pop_front();
        }
        historical_spread_ticks_.reset();
        if (!samples.empty()) {
            std::vector<double> sorted;
            sorted.reserve(samples.size());
            for (const SpreadSample& sample : samples) {
                sorted.push_back(sample.ticks);
            }
            std::sort(sorted.begin(), sorted.end());
            const std::size_t n = sorted.size();
            if (hedge_spread_mode == HedgeSpreadMode::Median) {
                historical_spread_ticks_ = 0.5 * (sorted[(n - 1) / 2] + sorted[n / 2]);
            } else {
                // Nearest rank: ceil(0.9 * n), converted to a zero-based index.
                historical_spread_ticks_ = sorted[(9 * n - 1) / 10];
            }
        }
        // The current minute becomes eligible only on a later minute.
        samples.push_back({minute, current_ticks});
        spread_minute_ = minute;
    }
    return historical_spread_ticks_.value_or(current_ticks);
}

void VolMisprice::InitializeSmile(const SmileSettings& s, std::uint64_t source_lag_ns) {
    dynamics.Initialize(s, source_lag_ns);
    svi_expiries.clear();
    use_svi = s.approximation == "svi";
    svi_options.grid_points = s.svi_grid_points;
    svi_options.max_iterations = s.svi_max_iterations;
    svi_options.epsilon = s.svi_epsilon;
    svi_options.variance_floor = s.svi_variance_floor;
    svi_options.max_iv_error = s.svi_max_iv_error;
    svi_max_quote_age_ns = s.svi_max_quote_age_ns;
}

void VolMisprice::Reset() {
    gap_close_sign_ = 0;
    option_component_id_.clear();
    staged_entry_.reset();
    ResetPortfolio();
    diagnostic_filters_.clear();
    exit_decision.reset();
    entry_decisions.clear();
    candidate_greeks_.clear();
    observed_iv_.clear();
    for (const auto& entry : svi_expiries) {
        dynamics.ForgetSnapshot(entry.first);
    }
    svi_expiries.clear();
    spread_history_ = {};
    spread_component_.clear();
    spread_minute_.reset();
    historical_spread_ticks_.reset();
    filter = {};
    fair_vol = 0.0;
    validation_totals = {};
    restricted_ticks = 0;
    blocked_option_targets = 0;
    adaptive_entry_stats = {};
    sides_.clear();
    has_mid_ = false;
    last_mid_ = 0.0;
    last_bar_ns_ = 0;
    rv_window_ = {};
    adaptive_exit_variance_ = {};
    sumsq_ = 0.0;
    n_bars_ = 0;
    observed_seconds_ = 0;
    last_rv_quote_ns_ = 0;
}

void VolMisprice::BindExpiry(const Chain& chain, int day, std::uint64_t now) {
    const auto eligible = [&](int date) {
        return now != 0 ? clock.Expiry(date, UsesOptionExpiry()) > now : date >= day;
    };
    if (expiry_date != 0 && eligible(expiry_date)) {
        return;
    }
    if (expiry_date != 0) {
        expiry_date = 0;
        expiry = 0;
        strike = 0;
        option_component_id_.clear();
        staged_entry_.reset();
        ResetPortfolio();
        right = OptionRight::Call;
        filter = {};
        sides_.clear();
        fair_vol = 0;
        has_mid_ = false;
        last_mid_ = 0;
        last_bar_ns_ = 0;
        rv_window_ = {};
        adaptive_exit_variance_ = {};
        sumsq_ = 0;
        n_bars_ = 0;
        observed_seconds_ = 0;
        last_rv_quote_ns_ = 0;
        live_hedge_band = UsesFixedHedgeBand() ? hedge_band : 0.5;
    }
    for (const auto& node : chain.expiries) {
        if (eligible(node.expiry) && node.future && !node.strikes.empty()) {
            expiry_date = node.expiry;
            break;
        }
    }
}

bool SameStrike(double left, double right) noexcept {
    const double scale = std::max(1.0, std::max(std::abs(left), std::abs(right)));
    return std::abs(left - right) <= 1e-6 * scale;
}

VolMisprice::SideLevel& VolMisprice::FindSide(std::string_view component_id, double strike_k, OptionRight side) {
    for (SideLevel& row : sides_) {
        if (row.component_id == component_id &&
            (!component_id.empty() || (row.right == side &&
                (entry.entry_mode == EntryMode::ExpectedPnl ? row.strike == strike_k : SameStrike(row.strike, strike_k))))) {
            return row;
        }
    }
    SideLevel created;
    created.component_id = component_id;
    created.strike = strike_k;
    created.right = side;
    if (!(created.filter.level > 0.0) && fair_vol > 0.0) {
        created.filter.level = fair_vol;
    }
    sides_.push_back(std::move(created));
    return sides_.back();
}

namespace {
constexpr int kAdaptiveRecentReturns = 60;
constexpr double kAdaptiveLongVarianceHalfLife = 24 * 3600;
constexpr double kAdaptiveForwardHalfLife = 4 * 3600;
}

void VolMisprice::RvWindow::Push(double log_return, double elapsed, int capacity) {
    if (returns.expected_count() != capacity) {
        returns.ConfigureGrowingCount(capacity);
        durations.clear();
        seconds = 0;
    }
    if (returns.count() == capacity) {
        seconds -= durations.front();
        durations.pop_front();
    }
    // Count windows ignore timestamps. Annualize using the actual adjacent intervals.
    returns.Push(0, log_return);
    durations.push_back(elapsed);
    seconds += elapsed;
}

void VolMisprice::AdaptiveExitVariance::Observe(double log_return, double elapsed, std::uint64_t now,
                                                bool measure_error) {
    const double observed_variance = log_return * log_return / elapsed;
    if (!NonNeg(observed_variance)) return;
    if (recent.returns.count() == 0) {
        slow_variance_per_second = observed_variance;
    } else {
        const double weight = -std::expm1(-std::log(2.0) * elapsed / kAdaptiveLongVarianceHalfLife);
        slow_variance_per_second = std::lerp(slow_variance_per_second, observed_variance, weight);
    }
    recent.Push(log_return, elapsed, kAdaptiveRecentReturns);
    last_return_ns = now;

    if (!measure_error || recent.returns.count() < kAdaptiveRecentReturns) return;
    if (pending_forecasts.size() == kAdaptiveRecentReturns) {
        // Its next 60 observed returns are now available and comprise the entire recent window.
        const double actual_rate = recent.Rate();
        const double overprediction = std::max(0.0, pending_forecasts.front() - actual_rate);
        const double weight = -std::expm1(-std::log(2.0) * elapsed / kAdaptiveLongVarianceHalfLife);
        overprediction_per_second = std::lerp(overprediction_per_second.value_or(overprediction),
                                              overprediction, weight);
        pending_forecasts.pop_front();
    }
    pending_forecasts.push_back(ForecastVarianceRate(recent.seconds));
}

double VolMisprice::AdaptiveExitVariance::ForecastVarianceRate(double horizon_trading_seconds) const {
    return AverageMeanRevertingVariance(recent.Rate(), slow_variance_per_second, horizon_trading_seconds,
                                        kAdaptiveForwardHalfLife);
}

std::optional<double> VolMisprice::AdaptiveExitVariance::ForecastRv(
    std::uint64_t now, std::uint64_t bar_ns, double horizon_trading_seconds, double annual_seconds) const {
    if (recent.returns.count() < kAdaptiveRecentReturns || bar_ns == 0 || now < last_return_ns ||
        (now - last_return_ns) / bar_ns >= 2 || !Pos(horizon_trading_seconds, recent.seconds, annual_seconds)) {
        return {};
    }
    const double variance = ForecastVarianceRate(horizon_trading_seconds) * annual_seconds;
    return NonNeg(variance) ? std::optional{std::sqrt(variance)} : std::nullopt;
}

void VolMisprice::NoteFuture(double mid, std::uint64_t time_ns, std::uint64_t quote_ns) {
    if (!Pos(mid) || bar_ns == 0 || rv_bars <= 0) {
        return;
    }
    if (has_mid_ && (time_ns < last_bar_ns_ || time_ns - last_bar_ns_ < bar_ns ||
                     quote_ns <= last_rv_quote_ns_)) {
        return;
    }
    const auto interval = time_ns - last_bar_ns_;
    const bool adjacent = has_mid_ && interval / bar_ns == 1 && clock.SameSession(last_bar_ns_, time_ns);
    const auto r = adjacent ? LogReturn(last_mid_, mid) : std::nullopt;
    has_mid_ = true;
    last_mid_ = mid;
    last_bar_ns_ = time_ns;
    last_rv_quote_ns_ = quote_ns;
    if (!r) {
        return;
    }
    const double elapsed = static_cast<double>(interval) / kNanosecondsPerSecond;
    if (entry.portfolio_adaptive_exit) {
        adaptive_exit_variance_.Observe(*r, elapsed, time_ns,
            entry.adaptive_exit_min_gain && entry.adaptive_exit_error_multiplier > 0);
    }
    double variance_rate;
    if (rv_window_bars > 0) {
        rv_window_.Push(*r, elapsed, rv_window_bars);
        if (rv_window_.returns.count() < rv_bars) return;
        variance_rate = rv_window_.Rate();
    } else {
        sumsq_ += *r * *r;
        observed_seconds_ += elapsed;
        if (++n_bars_ < rv_bars) return;
        variance_rate = sumsq_ / observed_seconds_;
    }
    const bool ready = fair_vol > 0;
    fair_vol = std::sqrt(variance_rate * clock.AnnualTradingSeconds());
    if (!ready && !(filter.level > 0.0)) {
        filter.level = fair_vol;
    }
}

void ApplyGap(VolMisprice& strategy, Target& target, double gap) {
    const int size = std::max(strategy.qty, 0);
    if (gap >= strategy.edge_in) {
        target.option = -size;
    } else if (gap <= -strategy.edge_in) {
        target.option = size;
    } else if (std::abs(gap) <= strategy.edge_out) {
        target.option = 0;
    }
    const int limit = std::max(strategy.position_limit, 0);
    target.option = std::clamp(target.option, -limit, limit);
}

namespace {
struct SviNodes {
    std::vector<double> strikes, iv, variances;
    std::vector<OptionRight> rights;
    void Add(double strike, double forward, std::optional<VolFilter> call, std::optional<VolFilter> put) {
        // A single IV per strike. Prefer the OTM quote, then the other fresh side.
        const auto& preferred = strike < forward ? put : call;
        const auto& other = strike < forward ? call : put;
        const auto& chosen = preferred ? preferred : other;
        if (!chosen) {
            return;
        }
        strikes.push_back(strike);
        const bool chose_put = put && (strike < forward || !call);
        rights.push_back(chose_put ? OptionRight::Put : OptionRight::Call);
        iv.push_back(chosen->level);
        variances.push_back(chosen->variance);
    }
    void Fit(VolMisprice& strategy, int date, std::uint64_t now, double forward, double t, double option_tick,
             const SmileGridReport* raw = nullptr) const {
        auto& smile = strategy.svi_expiries[date].smile;
        smile.options = strategy.svi_options;
        smile.discount = strategy.discount;
        const SmileFit data{forward, t, strikes, iv, {}, variances};
        const bool valid = smile.fit(data, raw ? *raw : ValidateSmileNodes(data, strategy.discount), option_tick);
        if (strategy.dynamics.settings().dynamics.mode != "disabled") {
            std::vector<std::uint64_t> stamps;
            for (std::size_t i = 0; i < strikes.size(); ++i) {
                const auto& quote = strategy.svi_expiries.at(date).filters.at({strikes[i], rights[i]});
                stamps.push_back(std::max(*quote.bid_time, *quote.ask_time));
            }
            strategy.dynamics.Observe(date, now, valid ? &*smile.diagnostics.candidate : nullptr, data, stamps);
        }
    }
};

const VolMisprice::QuoteVolFilter* FilteredQuote(VolMisprice::QuoteVolFilter& sample, OptionRight side,
        double strike, const Book& book, const Touch& touch, double forward, double t,
        const VolMisprice& strategy, std::uint64_t now) {
    if (!Pos(t) || (sample.last_prediction_ns && now < *sample.last_prediction_ns)) {
        return nullptr;
    }
    // The initial level prior has one minute of process uncertainty.
    const double elapsed = sample.last_prediction_ns
        ? static_cast<double>(now - *sample.last_prediction_ns) / kNanosecondsPerSecond : 60.;
    const double process_rate = strategy.q * strategy.q;
    if (!PredictVol(sample, process_rate * elapsed)) {
        return nullptr;
    }
    const bool first = !sample.last_prediction_ns;
    sample.last_prediction_ns = now;
    if (!first && sample.bid_time == book.bid_time_ns && sample.ask_time == book.ask_time_ns &&
        sample.bid == touch.bid && sample.ask == touch.ask) {
        return sample.usable ? &sample : nullptr;
    }
    sample.bid_time = book.bid_time_ns;
    sample.ask_time = book.ask_time_ns;
    sample.bid = touch.bid;
    sample.ask = touch.ask;
    sample.usable = false;
    const double discount = strategy.discount;
    const auto iv_bid = ImpliedVol(side, forward, strike, t, touch.bid, discount);
    const auto iv_ask = ImpliedVol(side, forward, strike, t, touch.ask, discount);
    const auto iv_mid = ImpliedVol(side, forward, strike, t, std::midpoint(touch.bid, touch.ask), discount);
    if (!iv_bid || !iv_ask || !iv_mid || *iv_ask < *iv_bid) {
        return nullptr;
    }
    if (!(sample.level > 0)) {
        sample.level = strategy.fair_vol > 0 ? strategy.fair_vol : *iv_mid;
    }
    const auto oldest = std::min({now, book.bid_time_ns.value_or(now), book.ask_time_ns.value_or(now)});
    const double age = static_cast<double>(now - oldest) / kNanosecondsPerSecond;
    const double half_width = .5 * (*iv_ask - *iv_bid);
    const double variance = std::max(strategy.kalman_r_floor, half_width * half_width) + process_rate * age;
    sample.usable = CorrectVol(sample, *iv_mid, variance);
    return sample.usable ? &sample : nullptr;
}

void FitOtherExpiry(VolMisprice& strategy, const ExpiryNode& node, std::uint64_t now, double t,
                    std::unordered_map<const Book*, double>& observations) {
    SviNodes nodes;
    const auto future = Best(node.future, node.future_tick);
    const double forward = future ? std::midpoint(future->bid, future->ask) : 0;
    auto& state = strategy.svi_expiries[node.expiry];
    double option_tick = std::numeric_limits<double>::infinity();
    if (future && node.future->fresh(now, strategy.svi_max_quote_age_ns) && Pos(t)) {
        for (const StrikeNode& row : node.strikes) {
            const auto observe = [&](OptionRight side, const Book* book, double tick) -> std::optional<VolFilter> {
                if (!book || !book->fresh(now, strategy.svi_max_quote_age_ns)) {
                    return {};
                }
                const auto quote = Best(book, tick);
                if (!quote) {
                    return {};
                }
                const auto* slot = FilteredQuote(state.filters[{row.strike, side}], side, row.strike, *book,
                                                 *quote, forward, t, strategy, now);
                if (!slot) {
                    return {};
                }
                observations[book] = slot->level;
                option_tick = std::min(option_tick, tick);
                return *slot;
            };
            const auto call = observe(OptionRight::Call, row.call, row.call_tick);
            const auto put = observe(OptionRight::Put, row.put, row.put_tick);
            nodes.Add(row.strike, forward, call, put);
        }
    }
    nodes.Fit(strategy, node.expiry, now, forward, t, option_tick);
}
} // namespace

std::vector<GammaQuote> VolMisprice::GammaQuotes(const Market& market) {
    std::vector<GammaQuote> rows;
    const auto now = market.time_ns;
    std::erase_if(diagnostic_filters_, [&](const auto& entry) { return clock.Tenor(entry.first, now) <= 0; });
    for (const auto& node : market.chain.expiries) {
        const auto future = Best(node.future, node.future_tick);
        const double f = future && node.future->fresh(now, svi_max_quote_age_ns)
                             ? std::midpoint(future->ask, future->bid)
                             : NAN;
        for (const auto& strike_node : node.strikes) {
            const double k = strike_node.strike;
            const int date = strike_node.option_expiry ? strike_node.option_expiry : node.expiry;
            const double t = clock.Tenor(date, now);
            if (!Pos(t, k)) {
                continue;
            }
            const auto slice = svi_expiries.find(date);
            const auto* smile = use_svi && slice != svi_expiries.end() ? &slice->second.smile : nullptr;
            const auto collect = [&](OptionRight side, const Book* book, double tick) {
                if (!book || !book->ask_time_ns || *book->ask_time_ns > now ||
                    now - *book->ask_time_ns > svi_max_quote_age_ns) {
                    return;
                }
                const auto ask = TopPrice(book->asks, tick);
                if (!ask) {
                    return;
                }
                const bool two_sided = book->fresh(now, svi_max_quote_age_ns);
                const auto bid = TopPrice(book->bids, tick);
                if (two_sided && bid && *bid > *ask) {
                    return;
                }
                double market_iv = NAN;
                if (two_sided && bid && Pos(f)) {
                    if (const auto it = observed_iv_.find(book); it != observed_iv_.end()) {
                        market_iv = it->second;
                    } else if (!use_svi) {
                        auto& saved = diagnostic_filters_[date][{k, side}];
                        const auto* filtered =
                            FilteredQuote(saved, side, k, *book, {*bid, *ask}, f, t, *this, now);
                        if (filtered) {
                            market_iv = filtered->level;
                        }
                    }
                }
                const Black76 spec{f, k, market_iv, t, discount};
                const auto cached = candidate_greeks_.find(book);
                const auto matches = [&](const CandidateGreeks& c) {
                    return c.expiry_date == date && c.right == side && c.smile == smile &&
                           c.spec.forward == spec.forward && c.spec.strike == spec.strike &&
                           c.spec.vol == spec.vol && c.spec.expiry == spec.expiry &&
                           c.spec.discount == spec.discount;
                };
                const auto g = cached != candidate_greeks_.end() && matches(cached->second)
                                   ? cached->second.greeks
                                   : dynamics.Greeks(date, side, spec, smile);
                const double iv = g.mode == "market"
                                      ? market_iv
                                      : (g.value && smile ? smile->iv(std::log(k / f)).value_or(NAN) : NAN);
                rows.push_back({book, date, side, k, f, *ask, iv, g});
            };
            collect(OptionRight::Call, strike_node.call, strike_node.call_tick);
            collect(OptionRight::Put, strike_node.put, strike_node.put_tick);
        }
    }
    return rows;
}

std::uint64_t VolMisprice::CloseDeadline(int option_expiry, int future_expiry) const {
    const auto option_cutoff = option_expiry ? clock.LastTrade(option_expiry) : 0;
    const auto option_deadline = option_cutoff ? ioc_timing.CloseDeadline(option_cutoff)
                                               : std::numeric_limits<std::uint64_t>::max();
    const auto future_cutoff = future_expiry ? clock.LastTrade(future_expiry, false) : 0;
    if (!future_cutoff) {
        return option_deadline;
    }
    // The first tick that reports the option fill can also send the futures close.
    return std::min(option_deadline, ioc_timing.CloseDeadline(future_cutoff, 2));
}

bool VolMisprice::EntryDeltaAllowed(double futures_per_delta, DeltaGamma greeks, double filled_futures,
                                    const ExpiryNode& node, const HedgeForecastMarket& market) const {
    const auto percent = entry.entry_max_residual_delta_pct;
    const double relative_limit = percent ? std::abs(greeks.delta * futures_per_delta) * (*percent / 100) : 0;
    if (entry.entry_require_hedge_resolution && !(relative_limit >= .5)) return false;
    if (!hedge_max_residual_delta && !percent) return true;

    const auto hedge = DecideDeltaHedge(*this, futures_per_delta, greeks, filled_futures,
                                        market.tick, market.cost_ticks);
    int executable = hedge.order;
    if (percent && hedge.order != 0) {
        const auto& touch = hedge.order > 0 ? node.future->asks : node.future->bids;
        const bool can_trade = clock.CanTrade(node.future_expiry, false, market.time_ns, ioc_timing.match_delay_ns);
        const auto depth = can_trade && !touch.empty() ? touch.front().qty : 0;
        const auto quantity = std::min<std::uint64_t>(depth, std::abs(hedge.order));
        executable = (hedge.order > 0 ? 1 : -1) * static_cast<int>(quantity);
    }
    const double residual = std::abs(hedge.residual + executable);
    return (!hedge_max_residual_delta || residual <= *hedge_max_residual_delta) &&
           (!percent || residual <= relative_limit);
}

std::optional<VolMisprice::OptionChoice> VolMisprice::ChooseLongOption(
    const ExpiryNode& node, std::uint64_t now, const HedgeForecastMarket& inputs,
    const RawSviSmile* smile, bool restricted, bool full_diagnostics) {
    auto market = inputs;
    const double forward = market.forward;
    const int size = EntryQuantity();
    if (size == 0 || !Pos(forward, fair_vol, market.holding_seconds, expiry) ||
        !node.future->fresh(now, svi_max_quote_age_ns) ||
        !clock.CanLiquidate(node.expiry, node.future_expiry, now, ioc_timing.match_delay_ns)) {
        return {};
    }
    const bool manages_exit = entry.exit_mode == ExitMode::HoldVsClose;
    // An entry can accumulate a futures hedge at later reviews even if its initial hedge is zero.
    const auto deadline = CloseDeadline(node.expiry, manages_exit ? node.future_expiry : 0);
    if (now >= deadline || ioc_timing.match_delay_ns >= deadline - now) {
        return {};
    }
    const auto available_ns = deadline - now - ioc_timing.match_delay_ns;
    const auto requested_ns = HoldingNanoseconds(market.holding_seconds);
    if (!manages_exit && requested_ns > available_ns) {
        return {};
    }
    const auto holding_ns = std::min(requested_ns, available_ns);
    market.holding_seconds = double(holding_ns) / kNanosecondsPerSecond;
    const double years = market.holding_seconds / kSecondsPerYear;
    if (years > expiry) {
        return {};
    }
    const double risk_years = clock.TradingSeconds(now, market.holding_seconds) / clock.AnnualTradingSeconds();
    if (!(risk_years > 0)) {
        return {};
    }
    std::vector<OptionChoice> choices;
    std::vector<HedgeContract> contracts;
    double best_pnl = 0;
    std::optional<OptionChoice> winner;
    // The chain is sorted by strike. Visit call first and keep the first exact tie.
    for (const auto& level : node.strikes) {
        if (level.option_expiry && level.option_expiry != node.expiry) {
            continue;
        }
        const auto consider = [&](OptionRight side, const Book* book, double tick) {
            if (!book || book->asks.empty() || book->asks.front().qty == 0 ||
                (entry.entry_allocation != EntryAllocation::Staged && book->asks.front().qty < static_cast<unsigned>(size))) {
                return;
            }
            const auto quote = OptionSpreadAt(*book, tick, now, svi_max_quote_age_ns);
            const auto& id = book->component_id;
            const double scale = entry.OptionPointValue(id);
            const auto cost = EstimateOptionCost(quote, size, scale, entry.option_entry_commission,
                                                 entry.OptionExitCommission(id));
            if (!cost) {
                return;
            }
            const auto observed = observed_iv_.find(book);
            const double market_iv = observed == observed_iv_.end() ? NAN : observed->second;
            const bool gap_allowed = EntryRvIvGapAllowed(market_iv);
            if (!full_diagnostics && !gap_allowed) return;
            const Black76 spec{forward, level.strike, market_iv, expiry, discount};
            const auto greeks = dynamics.Greeks(node.expiry, side, spec, smile);
            if (full_diagnostics) {
                candidate_greeks_.emplace(book, CandidateGreeks{node.expiry, side, spec, smile, greeks});
            }
            if (!greeks.value || !Pos(greeks.value->gamma)) {
                return;
            }
            const double gamma = greeks.value->gamma * (size * scale);
            const double theta = greeks.value->theta * (size * scale);
            const auto pnl = PriceLongOption(forward, gamma, theta, fair_vol, years, cost->total, risk_years);
            // Futures hedge costs only reduce the candidate's net PnL.
            if (!pnl || (!full_diagnostics && !(pnl->net() > entry.entry_pnl_buffer))) {
                return;
            }
            const auto rv = BreakEvenWithCost(gamma, forward, theta, cost->total, years, risk_years);
            if (!rv) {
                return;
            }
            auto& decision = entry_decisions.emplace(
                book, EntryDecision{*pnl, *rv, "outscored", {}, NAN, market.cost_per_contract,
                                    market.holding_seconds, {holding_ns, deadline}}).first->second;
            if (!gap_allowed) {
                decision.result = "below_entry_rv_iv_gap";
                return;
            }
            const double futures_per_delta = entry.FuturesPerDelta(id, size);
            const auto initial_quantity = entry.entry_max_residual_delta_pct &&
                entry.entry_allocation == EntryAllocation::Staged ? QuantityAtAsk(*book, size) : size;
            if (!EntryDeltaAllowed(entry.FuturesPerDelta(id, initial_quantity), {greeks.delta(), greeks.gamma()},
                                   0, node, market)) {
                decision.result = "initial_delta_limit";
                return;
            }
            choices.push_back({book, level.strike, side, tick, node.expiry});
            contracts.push_back(MakeHedgeContract(spec, side, node.expiry, futures_per_delta, greeks, smile));
        };
        consider(OptionRight::Call, level.call, level.call_tick);
        consider(OptionRight::Put, level.put, level.put_tick);
    }
    const auto detail = full_diagnostics ? HedgeForecastDetail::Full : HedgeForecastDetail::CostsOnly;
    const auto forecasts = ForecastHedges(contracts, market, *this, entry.hedge_cost, detail);
    for (size_t i = 0; i < choices.size(); ++i) {
        auto& d = entry_decisions.at(choices[i].book);
        d.hedge = forecasts[i];
        if (entry.hedge_cost.enabled && !d.hedge) {
            d.result = "invalid_hedge_forecast";
            continue;
        }
        d.expected_net_pnl = d.pnl.net() - (d.hedge ? d.hedge->total() : 0);
        if (!(d.expected_net_pnl > 0 && fair_vol > d.break_even_rv)) {
            d.result = "nonpositive";
        } else if (d.expected_net_pnl <= entry.entry_pnl_buffer) {
            d.result = "below_entry_buffer";
        } else if (d.expected_net_pnl > best_pnl) {
            best_pnl = d.expected_net_pnl;
            winner = choices[i];
        }
    }
    if (winner) {
        entry_decisions.at(winner->book).result = restricted ? "blocked_smile" : "selected";
    }
    return winner;
}

HedgeContract VolMisprice::MakeHedgeContract(Black76 spec, OptionRight side, int date, double futures_per_delta,
                                            const SelectedGreeks& greeks, const RawSviSmile* smile) const {
    HedgeContract contract{spec, side, futures_per_delta, greeks.delta(), greeks.gamma(), {}};
    if (entry.hedge_cost.enabled && greeks.mode != "market" && smile) {
        contract.option.vol = smile->iv(std::log(spec.strike / spec.forward)).value_or(NAN);
        if (greeks.mode == "effective") {
            const auto& params = dynamics.slices().at(date).state.coefficients;
            contract.dynamics = FrozenSmileDynamics{*smile->diagnostics.candidate, params[0], params[1]};
        }
    }
    return contract;
}

void VolMisprice::EvaluateLongExit(Target& target, const Market& market, Position filled,
                                  const ChainQuote& quote, const HedgeForecastMarket& inputs,
                                  const RawSviSmile* smile, bool smile_restricted) {
    auto& decision = exit_decision.emplace();
    if (quote.option) {
        decision.instrument = quote.option->component_id;
    }
    const auto first_fill = filled.first_long_fill_ns;
    if (!first_fill || *first_fill > market.time_ns) {
        return;
    }
    const auto* node = ActiveExpiry(market.chain, expiry_date);
    const int date = node ? node->expiry : expiry_date;
    const int maturity = quote.option_expiry ? quote.option_expiry : date;
    const int future_maturity = node && (filled.future != 0 || market.future_order_pending) ? node->future_expiry : 0;
    const auto horizon_end = HoldingEnd(filled, *first_fill, entry.holding_seconds);
    const auto close_deadline = filled.LimitCloseDeadline(CloseDeadline(maturity, future_maturity));
    decision.deadline_ns = std::min(horizon_end, close_deadline);
    const bool due = market.time_ns >= *decision.deadline_ns;
    decision.remaining_seconds = due ? 0 : (*decision.deadline_ns - market.time_ns) / 1e9;
    if (market.option_order_pending) {
        decision.reason = "option_ioc_pending";
        return;
    }
    if (!clock.CanTrade(maturity, true, market.time_ns)) {
        decision.reason = "option_session_ended";
        return;
    }
    if (!clock.CanTrade(maturity, true, market.time_ns, ioc_timing.match_delay_ns)) {
        decision.reason = clock.BeforeLastTrade(maturity, true, market.time_ns, ioc_timing.match_delay_ns)
            ? "option_session_ended" : "option_close_window_missed";
        return;
    }
    const auto reduce = [&](std::string_view reason) {
        if (smile_restricted && !allow_reduce_on_invalid_smile) {
            decision.reason = "blocked_smile";
            ++blocked_option_targets;
        } else {
            decision.reason = reason;
            target.option = 0;
        }
    };
    const auto bid_time = quote.option ? quote.option->bid_time_ns : std::nullopt;
    if (!bid_time || *bid_time > market.time_ns || market.time_ns - *bid_time > svi_max_quote_age_ns ||
        !TopPrice(quote.option->bids, quote.option_tick)) {
        decision.reason = "missing_or_stale_bid";
        return;
    }
    if (due) {
        reduce("close_deadline");
        return;
    }
    if (market.future_order_pending) {
        decision.reason = "future_ioc_pending";
        return;
    }
    if (!clock.CanLiquidate(maturity, node ? node->future_expiry : 0, market.time_ns, ioc_timing.match_delay_ns)) {
        decision.reason = "liquidation_session_closed";
        return;
    }
    const auto option = OptionSpreadAt(*quote.option, quote.option_tick, market.time_ns, svi_max_quote_age_ns);
    const double scale = entry.OptionPointValue(quote.option->component_id);
    const auto option_cost = EstimateOptionCost(option, filled.option, scale, 0,
                                                entry.OptionExitCommission(quote.option->component_id));
    if (!option_cost) {
        decision.reason = option.status == "ok" ? "invalid_option_cost" : option.status;
        return;
    }
    if (!Pos(inputs.forward)) {
        decision.reason = "missing_or_stale_future";
        return;
    }
    if (!Pos(inputs.rv)) {
        decision.reason = "missing_forecast_rv";
        return;
    }
    const auto observed = observed_iv_.find(quote.option);
    const double iv = observed == observed_iv_.end() ? NAN : observed->second;
    const Black76 spec{inputs.forward, strike, iv, expiry, discount};
    const auto greeks = dynamics.Greeks(date, right, spec, smile);
    const double position_scale = filled.option * scale;
    const double holding_seconds = std::min(decision.remaining_seconds, expiry * kSecondsPerYear);
    const double years = holding_seconds / kSecondsPerYear;
    const double risk_years = clock.TradingSeconds(market.time_ns, holding_seconds) / clock.AnnualTradingSeconds();
    const auto option_pnl = greeks.value
        ? PriceLongOption(inputs.forward, greeks.value->gamma * position_scale, greeks.value->theta * position_scale,
                          inputs.rv, years, 0, risk_years)
        : std::nullopt;
    if (!option_pnl) {
        decision.reason = "missing_or_invalid_greeks";
        return;
    }
    HedgeForecast hedge;
    double unwind = 0;
    if (entry.hedge_cost.enabled) {
        const double futures_per_delta = entry.FuturesPerDelta(quote.option->component_id, filled.option);
        auto contract = MakeHedgeContract(spec, right, date, futures_per_delta, greeks, smile);
        contract.starting_position = filled.future;
        auto horizon = inputs;
        horizon.holding_seconds = holding_seconds;
        const auto detail = market.full_diagnostics ? HedgeForecastDetail::Full : HedgeForecastDetail::CostsOnly;
        const auto forecast = ForecastHedges(std::span(&contract, 1), horizon, *this, entry.hedge_cost, detail);
        if (!forecast.front()) {
            decision.reason = "invalid_hedge_forecast";
            return;
        }
        hedge = *forecast.front();
        // A buy at ask and a sell at bid cost the same half-spread from mid.
        unwind = std::abs(filled.future) * inputs.cost_per_contract;
    }
    const double liquidation = option_cost->exit_spread + option_cost->exit_commission;
    const OptionExitPnL pnl{option_pnl->gamma_pnl, -option_pnl->theta_pnl, liquidation, unwind,
                            hedge.initial, hedge.rebalance, liquidation, hedge.closing};
    if (!Finite(pnl.close_now(), pnl.hold(), pnl.advantage())) {
        decision.reason = "invalid_exit_pnl";
        return;
    }
    decision.pnl = pnl;
    if (pnl.should_close(entry.exit_pnl_buffer)) {
        reduce("close_pnl");
    } else {
        decision.reason = "hold_pnl";
    }
}

Target VolMisprice::OnTick(const Market& market, Position position) {
    exit_decision.reset();
    entry_decisions.clear();
    candidate_greeks_.clear();
    observed_iv_.clear();
    quoted_ = false;
    hedge_greeks = {};
    hedge_residual = position.option == 0 ? position.future : NAN;
    const Position accounted = market.accounted_position.value_or(position);
    Target target;
    target.option = accounted.option;
    target.future = accounted.future;
    target.quote = FindQuote(market.chain, expiry_date, strike, right == OptionRight::Call, option_component_id_);
    auto& quote = target.quote;
    const ExpiryNode* node = ActiveExpiry(market.chain, expiry_date);
    const bool pnl_entry = entry.entry_mode == EntryMode::ExpectedPnl;
    const bool pnl_exit = pnl_entry && entry.exit_mode == ExitMode::HoldVsClose;
    const bool evaluate_exit = pnl_exit && position.option > 0;
    const auto liquidate_from = entry.liquidate_from_ns;
    const bool scheduled_liquidation = liquidate_from && market.time_ns >= *liquidate_from;
    const bool undersized_short = entry.iv_gap_short_only && position.option < 0 &&
                                  position.option > -EntryQuantity() && !market.option_order_pending;
    if (scheduled_liquidation || undersized_short) {
        if (!market.option_order_pending &&
            clock.CanTrade(quote.option_expiry, true, market.time_ns, ioc_timing.match_delay_ns) &&
            HasCloseTouch(quote.option, quote.option_tick, position.option, market.time_ns, svi_max_quote_age_ns)) {
            target.option = 0;
        }
        if (position.option == 0 && !market.option_order_pending && !market.future_order_pending &&
            clock.CanTrade(node ? node->future_expiry : 0, false, market.time_ns, ioc_timing.match_delay_ns) &&
            HasCloseTouch(quote.future, quote.future_tick, position.future, market.time_ns, svi_max_quote_age_ns)) {
            const auto hedge = DecideDeltaHedge(*this, 0, {}, position.future, quote.future_tick, 0, HedgeAction::Flatten);
            target.future = position.future + hedge.order;
        }
        return target;
    }
    const auto future = node ? Best(node->future, node->future_tick) : std::nullopt;
    const bool fresh_forward = future && node->future->fresh(market.time_ns, svi_max_quote_age_ns);
    const bool update_market = future && (!pnl_entry || fresh_forward);
    const bool can_choose = position.option == 0 && position.future == 0 &&
                            !market.option_order_pending && !market.future_order_pending &&
                            (!liquidate_from || ioc_timing.match_delay_ns < *liquidate_from - market.time_ns);
    if (can_choose) {
        gap_close_sign_ = 0;
    }
    if (can_choose || position.option >= EntryQuantity() || position.option_partially_closed ||
        market.option_sell_pending) {
        staged_entry_.reset();
    }
    const bool managing = position.option != 0 && strike > 0.0;
    const double forward = future ? 0.5 * (future->bid + future->ask) : 0.0;
    double cost_ticks = hedge_cost_ticks;
    const auto apply_hedge = [&](double futures_per_delta, DeltaGamma greeks, HedgeAction action) {
        const auto decision = DecideDeltaHedge(*this, futures_per_delta, greeks, position.future,
                                               node->future_tick, cost_ticks, action);
        hedge_residual = decision.residual;
        live_hedge_band = decision.band;
        // Preserve the hedge until the initial close fills. Once a reduction fills,
        // protect the option quantity that remains.
        const bool awaiting_first_close_fill = pnl_exit && position.option > 0 &&
            !position.option_partially_closed && (target.option == 0 || market.option_sell_pending);
        const bool too_late_to_start_hedging = pnl_exit && position.option > 0 && position.future == 0 &&
            market.time_ns >= CloseDeadline(quote.option_expiry ? quote.option_expiry : node->expiry, node->future_expiry);
        if (!market.future_order_pending && !awaiting_first_close_fill && !too_late_to_start_hedging &&
            clock.CanTrade(node->future_expiry, false, market.time_ns, ioc_timing.match_delay_ns)) {
            target.future = position.future + decision.order;
        }
    };
    if (update_market) {
        if (hedge_spread_mode != HedgeSpreadMode::Fixed && node->future_tick > 0.0) {
            cost_ticks = EstimateHedgeCostTicks((future->ask - future->bid) / node->future_tick,
                                                node->future->component_id, market.time_ns);
        }
        // A fully closed option contributes zero delta even without an IV or RV estimate.
        if (fresh_forward && position.option == 0 && position.future != 0 && !market.option_order_pending) {
            apply_hedge(0, {}, HedgeAction::Flatten);
        }
        if (fresh_forward || !node->future->bid_time_ns || !node->future->ask_time_ns) {
            NoteFuture(forward, market.time_ns, std::max(node->future->bid_time_ns.value_or(market.time_ns),
                                                       node->future->ask_time_ns.value_or(market.time_ns)));
        }
    }
    if (use_svi) {
        std::erase_if(svi_expiries, [&](const auto& entry) {
            const bool missing = !std::ranges::any_of(market.chain.expiries,
                                                      [&](const auto& e) { return e.expiry == entry.first; });
            if (missing) {
                dynamics.ForgetSnapshot(entry.first);
            }
            return missing;
        });
        for (const auto& other : market.chain.expiries) {
            if (&other == node && update_market && fair_vol > 0) {
                continue;
            }
            const double t = &other == node ? expiry : clock.Tenor(other.expiry, market.time_ns);
            FitOtherExpiry(*this, other, market.time_ns, t, observed_iv_);
        }
    }
    const auto forecast_market = [&] {
        const auto trade = fresh_forward
            ? MakeFuturesTradeCost({forward, future->bid, future->ask, entry.FuturePointValue(),
                                    entry.futures_fee_per_contract, 0, true})
            : std::nullopt;
        return HedgeForecastMarket{fresh_forward ? forward : NAN, fair_vol, entry.holding_seconds,
                                   node ? node->future_tick : NAN, cost_ticks, trade ? trade->cost_per_contract : NAN,
                                   &clock, market.time_ns, market.workers};
    };
    const bool portfolio = entry.entry_allocation == EntryAllocation::Portfolio;
    const bool portfolio_market_ready = !portfolio || (node && fresh_forward && fair_vol > 0);
    const auto evaluate = [&](const RawSviSmile* smile, bool restricted) {
        if (evaluate_exit) {
            EvaluateLongExit(target, market, position, quote, forecast_market(), smile, restricted);
            if (target.option < position.option) {
                staged_entry_.reset();
            }
        }
    };
    // A held spline option can use the last two-sided forward to observe its exit signal.
    if (!future || !(fair_vol > 0.0) || !portfolio_market_ready || (!update_market && (use_svi || !managing))) {
        if (portfolio) {
            ManagePortfolio(target, market, position, node, forecast_market(), nullptr, true);
            return target;
        }
        evaluate(nullptr, true);
        return target;
    }

    // Calls and puts have independent signal filters. Validate each side using
    // the other side only at strikes where the preferred quote is missing.
    struct SmileQuotes {
        std::vector<double> strikes, call_iv, put_iv;
    };
    SmileQuotes active;
    active.strikes.reserve(node->strikes.size());
    active.call_iv.reserve(node->strikes.size());
    active.put_iv.reserve(node->strikes.size());
    std::map<int, SmileQuotes> nearby;
    const auto option_tenor = [&](int date) {
        const bool option_expiry = UsesOptionExpiry();
        if (date == 0 || (option_expiry && date == node->expiry)) {
            return expiry;
        }
        return expiry + (clock.Tenor(date, 0) - clock.Tenor(node->expiry, 0, option_expiry));
    };
    double option_tick = std::numeric_limits<double>::infinity();
    bool touched_current = false;
    double best_gap = 0;
    std::optional<OptionChoice> winner;
    std::vector<std::pair<OptionChoice, double>> gap_candidates;
    const bool gap_risk = !pnl_entry && entry.entry_max_residual_delta_pct.has_value();
    const auto rank_gap = [&](const OptionChoice& choice, double gap) {
        const bool closer_strike = winner && std::abs(std::abs(gap) - std::abs(best_gap)) <= 1e-15 &&
                                   (choice.strike < winner->strike ||
                                    (SameStrike(choice.strike, winner->strike) && choice.right == OptionRight::Call &&
                                     winner->right == OptionRight::Put));
        if (!winner || std::abs(gap) > std::abs(best_gap) + 1e-15 || closer_strike) {
            best_gap = gap;
            winner = choice;
        }
    };
    SviNodes svi_nodes;
    const auto minute = market.time_ns / (60 * kNanosecondsPerSecond);
    const bool sample_iv = entry.adaptive_iv_forecast && portfolio_iv_review_minute_ != minute &&
                           clock.CanTrade(node->expiry, true, market.time_ns);
    if (sample_iv) portfolio_iv_review_minute_ = minute;
    auto* slice = use_svi ? &svi_expiries[node->expiry] : nullptr;
    const auto consider = [&](OptionRight side, const Book* book, double tick,
                              double strike_k, int date) -> std::optional<VolFilter> {
        const std::optional<Touch> option = Best(book, tick);
        if (!option) {
            return std::nullopt;
        }
        const bool current = book == quote.option;
        const bool fresh = (!use_svi && !pnl_entry) ||
                           ((!use_svi || fresh_forward) && book->fresh(market.time_ns, svi_max_quote_age_ns));
        if (!fresh) {
            return std::nullopt;
        }
        auto& sample = slice ? slice->filters[{strike_k, side}]
                             : current ? filter : FindSide(book->component_id, strike_k, side).filter;
        const auto* slot = FilteredQuote(sample, side, strike_k, *book, *option, forward,
                                         option_tenor(date), *this, market.time_ns);
        if (!slot) {
            return std::nullopt;
        }
        observed_iv_[book] = slot->level;
        if (sample_iv && date == node->expiry && slot->bid_time && slot->ask_time && Pos(slot->level)) {
            ObservePortfolioIv(book->component_id, slot->level, std::max(*slot->bid_time, *slot->ask_time));
        }
        if (current) {
            if (slice) {
                filter = *slot;
            }
            touched_current = true;
        }
        option_tick = std::min(option_tick, tick);
        const double gap = slot->level - fair_vol;
        const bool qualifying_gap = (entry.iv_gap_short_only ? gap : std::abs(gap)) >= edge_in;
        if (pnl_entry || !can_choose || !qualifying_gap ||
            !clock.CanLiquidate(date, node->future_expiry, market.time_ns, ioc_timing.match_delay_ns)) {
            return *slot;
        }
        const OptionChoice choice{book, strike_k, side, tick, date};
        if (gap_risk) {
            const auto& touch = gap > 0 ? book->bids : book->asks;
            if (fresh_forward && book->fresh(market.time_ns, svi_max_quote_age_ns) && EntryQuantity() > 0 &&
                touch.front().qty >= static_cast<std::uint64_t>(EntryQuantity())) {
                gap_candidates.emplace_back(choice, gap);
            }
        } else {
            rank_gap(choice, gap);
        }
        return *slot;
    };
    for (const StrikeNode& level : node->strikes) {
        const int date = level.option_expiry ? level.option_expiry : node->expiry;
        const auto call = consider(OptionRight::Call, level.call, level.call_tick, level.strike, date);
        const auto put = consider(OptionRight::Put, level.put, level.put_tick, level.strike, date);
        if (call || put) {
            auto& quotes = date == node->expiry ? active : nearby[date];
            quotes.strikes.push_back(level.strike);
            quotes.call_iv.push_back((call ? *call : *put).level);
            quotes.put_iv.push_back((put ? *put : *call).level);
            if (use_svi) {
                svi_nodes.Add(level.strike, forward, call, put);
            }
        }
    }
    const auto hedge = [&](const RawSviSmile* smile) {
        const Black76 spec{forward, strike, filter.level, option_tenor(quote.option_expiry), discount};
        hedge_greeks = dynamics.Greeks(node->expiry, right, spec, smile);
        if (!touched_current && !winner && hedge_greeks.value && hedge_greeks.mode == "market") {
            hedge_greeks.mode = "emergency";
            hedge_greeks.fallback = "last_known_market_iv";
        }
        if (hedge_greeks.value && (quote.option || !option_component_id_.empty())) {
            const auto& component = quote.option ? quote.option->component_id : option_component_id_;
            const double futures_per_delta = entry.FuturesPerDelta(component, position.option);
            apply_hedge(futures_per_delta, {hedge_greeks.delta(), hedge_greeks.gamma()}, HedgeAction::Rebalance);
        }
    };
    if (active.strikes.empty() && nearby.empty() && !use_svi && !portfolio) {
        evaluate(nullptr, true);
        if ((pnl_entry || market.option_order_pending) && managing && fresh_forward) {
            hedge(nullptr);
        }
        return target;
    }
    const auto validate = [&](const SmileQuotes& quotes, double tenor) {
        SmileValidation report;
        const auto validate_side = [&](const std::vector<double>& iv) {
            const SmileFit data{forward, tenor, quotes.strikes, iv, {}};
            if (use_svi) {
                report.nodes.Merge(ValidateSmileNodes(data, discount));
            } else {
                report.Merge(ValidateSmile(data, discount));
            }
        };
        validate_side(quotes.call_iv);
        if (quotes.put_iv != quotes.call_iv) {
            validate_side(quotes.put_iv);
        }
        return report;
    };
    SmileValidation validation;
    if (use_svi || !active.strikes.empty()) {
        validation = validate(active, expiry);
    }
    for (const auto& [date, quotes] : nearby) {
        validation.Merge(validate(quotes, option_tenor(date)));
    }
    if (use_svi) {
        svi_nodes.Fit(*this, node->expiry, market.time_ns, forward, expiry, option_tick, &validation.nodes);
        auto& d = svi_expiries.at(node->expiry).smile.diagnostics;
        validation.spline = d.prices;
        if (!d.valid()) {
            ++validation.spline.invalid;
        }
    }
    validation_totals.Merge(validation);
    const bool restricted = validation.BlocksEntry(option_tick);
    if (restricted) {
        ++restricted_ticks;
    }

    if (portfolio) {
        ManagePortfolio(target, market, position, node, forecast_market(),
                        slice && !restricted ? &slice->smile : nullptr, restricted);
        return target;
    }

    if (pnl_entry && can_choose) {
        winner = ChooseLongOption(*node, market.time_ns, forecast_market(),
                                  slice ? &slice->smile : nullptr, restricted, market.full_diagnostics);
        if (winner && restricted) {
            ++blocked_option_targets;
            winner.reset();
        }
    }
    if (!gap_candidates.empty()) {
        const auto model = slice && !restricted ? &slice->smile : nullptr;
        const auto forecast = forecast_market();
        for (const auto& [choice, gap] : gap_candidates) {
            const Black76 spec{forward, choice.strike, observed_iv_.at(choice.book), option_tenor(choice.expiry), discount};
            const auto greeks = dynamics.Greeks(node->expiry, choice.right, spec, model);
            const int quantity = gap > 0 ? -EntryQuantity() : EntryQuantity();
            if (greeks.value && EntryDeltaAllowed(entry.FuturesPerDelta(choice.book->component_id, quantity),
                    {greeks.delta(), greeks.gamma()}, 0, *node, forecast)) {
                rank_gap(choice, gap);
            }
        }
    }

    if (winner) {
        if (slice) {
            const auto saved = slice->filters.find({winner->strike, winner->right});
            filter = saved == slice->filters.end() ? QuoteVolFilter{} : saved->second;
        } else if (winner->book != quote.option) {
            if (strike > 0.0) {
                FindSide(option_component_id_, strike, right).filter = filter;
            }
            filter = FindSide(winner->book->component_id, winner->strike, winner->right).filter;
        }
        strike = winner->strike;
        right = winner->right;
        option_component_id_ = winner->book->component_id;
        quote.option = winner->book;
        quote.option_tick = winner->tick;
        quote.option_expiry = winner->expiry;
    }
    const auto* hedge_smile = slice && !restricted ? &slice->smile : nullptr;
    evaluate(hedge_smile, restricted);
    if (!winner && !touched_current) {
        // With a missing/stale option touch leave its target alone. The held
        // contract can still be delta-hedged against a fresh futures book.
        if ((use_svi || pnl_entry || market.option_order_pending) && managing && fresh_forward) {
            hedge(hedge_smile);
        }
        return target;
    }
    quoted_ = true;
    if (pnl_entry && winner) {
        target.option = EntryQuantity();
        target.entry_horizon = entry_decisions.at(winner->book).horizon;
        if (entry.entry_allocation == EntryAllocation::Staged) {
            const auto& book = *winner->book;
            target.option = QuantityAtAsk(book, target.option);
            staged_entry_ = StagedEntry{*TopPrice(book.asks, quote.option_tick), *book.ask_update()};
        }
    } else if (!pnl_exit && !market.option_order_pending && (winner || managing) &&
               clock.CanLiquidate(quote.option_expiry, node->future_expiry, market.time_ns, ioc_timing.match_delay_ns)) {
        ApplyGap(*this, target, filter.level - fair_vol);
        if (pnl_entry) {
            target.option = std::clamp(target.option, std::min(0, position.option), std::max(0, position.option));
        }
        const bool reversing = !pnl_entry && ((position.option > 0 && target.option < 0) ||
                                               (position.option < 0 && target.option > 0));
        const int position_sign = (position.option > 0) - (position.option < 0);
        if (reversing || (gap_close_sign_ != 0 && gap_close_sign_ == position_sign)) {
            target.option = 0;
        }
        if (!pnl_entry && (entry.iv_gap_short_only || gap_risk) && position.option != 0) {
            target.option = std::clamp(target.option, std::min(0, position.option), std::max(0, position.option));
        }
        if (restricted) {
            const int requested = target.option;
            target.option = allow_reduce_on_invalid_smile
                ? std::clamp(requested, std::min(0, position.option), std::max(0, position.option))
                : position.option;
            blocked_option_targets += target.option != requested;
        }
        if (reversing && target.option == 0) {
            gap_close_sign_ = position_sign;
        }
    }
    if (target.option < position.option) {
        staged_entry_.reset();
    }
    if (staged_entry_ && managing && position.option > 0 && touched_current && fresh_forward && !restricted &&
        EntryRvIvGapAllowed(filter.level) && !market.option_order_pending && !market.future_order_pending && position.first_long_fill_ns &&
        (!pnl_exit || exit_decision->reason == "hold_pnl")) {
        const auto holding_end = HoldingEnd(position, *position.first_long_fill_ns, entry.holding_seconds);
        const auto deadline = position.LimitCloseDeadline(
            std::min(holding_end, CloseDeadline(quote.option_expiry, pnl_exit ? node->future_expiry : 0)));
        const auto& book = *quote.option;
        const auto ask = TopPrice(book.asks, quote.option_tick);
        const auto ask_update = book.ask_update();
        if (market.time_ns < deadline && ioc_timing.match_delay_ns < deadline - market.time_ns && ask &&
            clock.CanLiquidate(quote.option_expiry, node->future_expiry, market.time_ns, ioc_timing.match_delay_ns) &&
            *ask <= staged_entry_->limit && ask_update && *ask_update > staged_entry_->last_ask_ns) {
            const int remaining = EntryQuantity() - accounted.option;
            if (remaining > 0) {
                const int next = accounted.option + QuantityAtAsk(book, remaining);
                if (!entry.entry_max_residual_delta_pct) {
                    target.option = next;
                } else {
                    const Black76 spec{forward, strike, filter.level, option_tenor(quote.option_expiry), discount};
                    const auto greeks = dynamics.Greeks(node->expiry, right, spec, hedge_smile);
                    if (greeks.value && EntryDeltaAllowed(entry.FuturesPerDelta(book.component_id, next),
                            {greeks.delta(), greeks.gamma()}, position.future, *node, forecast_market())) {
                        target.option = next;
                    }
                }
                staged_entry_->last_ask_ns = *ask_update;
            }
        }
    }
    if (managing && (!pnl_entry || fresh_forward)) {
        hedge(hedge_smile);
    }
    return target;
}

}  // namespace te
