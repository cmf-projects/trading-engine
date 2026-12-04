#include "strategy/gamma_scalping/vol_misprice.hpp"

#include "book/book.hpp"
#include "strategy/gamma_scalping/numeric.hpp"

#include <Eigen/Dense>

#include <algorithm>
#include <cmath>
#include <limits>
#include <optional>
#include <numeric>

namespace te {
namespace {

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

[[nodiscard]] QuoteVol Imply(OptionRight right, const Book* book, double tick_size, double forward,
                             double strike, double expiry, double discount) {
    QuoteVol out;
    if (book == nullptr) {
        return out;
    }
    // A solved vol of zero is the Black-76 boundary, not a quote. Keep it absent.
    const auto solve = [&](std::optional<double>& slot, double premium) {
        const std::optional<double> vol = ImpliedVol(right, forward, strike, expiry, premium, discount);
        if (vol && *vol > 0.0) {
            slot = *vol;
        }
    };
    // A zero bid is not a premium. TopPrice already drops non-positive prices.
    const std::optional<double> bid = TopPrice(book->bids, tick_size);
    const std::optional<double> ask = TopPrice(book->asks, tick_size);
    if (bid) {
        solve(out.bid, *bid);
    }
    if (ask) {
        solve(out.ask, *ask);
    }
    // Mid vol is the vol of the mid premium, not the average of the two vols.
    // The forward is the same futures mid passed in for bid, ask, and mid.
    if (bid && ask && *ask >= *bid) {
        solve(out.mid, 0.5 * (*bid + *ask));
    }
    return out;
}

[[nodiscard]] std::optional<double> ObsNoise(const QuoteVol& quote, double r_min) {
    if (!quote.bid || !quote.ask || !(*quote.ask >= *quote.bid) || !(r_min >= 0.0)) {
        return std::nullopt;
    }
    const double half = 0.5 * (*quote.ask - *quote.bid);
    const double noise = half * half;
    return Finite(noise) ? std::optional<double>(std::max(r_min, noise)) : std::nullopt;
}

// Four grid steps in log-moneyness. F cancels, so plain log strike is enough.
// Fewer than five strikes: four times the median one-step gap.
[[nodiscard]] double FourStepLength(const ExpiryNode& node) {
    std::vector<double> log_k;
    log_k.reserve(node.strikes.size());
    for (const StrikeNode& level : node.strikes) {
        if (level.strike > 0.0) {
            log_k.push_back(std::log(level.strike));
        }
    }
    const std::size_t n = log_k.size();
    if (n < 2) {
        return 0;
    }
    // The spans overwrite the log strikes they are taken from.
    const std::size_t step = n >= 5 ? 4 : 1;
    const double scale = n >= 5 ? 1.0 : 4.0;
    for (std::size_t i = 0; i + step < n; ++i) {
        log_k[i] = scale * (log_k[i + step] - log_k[i]);
    }
    log_k.resize(n - step);
    std::sort(log_k.begin(), log_k.end());
    const std::size_t mid = log_k.size() / 2;
    return log_k.size() % 2 == 1 ? log_k[mid] : 0.5 * (log_k[mid - 1] + log_k[mid]);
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

void Clear(auto&... list) { (list.clear(), ...); }

}  // namespace

std::vector<double> ProcessNoise(std::span<const double> k, double q, double l, double dt) {
    const std::size_t n = k.size();
    if (n == 0 || !Finite(q, l) || !Pos(dt)) {
        return {};
    }
    const double q2 = q * q * dt;
    const double denom = 2.0 * l * l;
    std::vector<double> out(n * n, 0.0);
    for (std::size_t i = 0; i < n; ++i) {
        out[i * n + i] = q2;
        for (std::size_t j = i + 1; j < n; ++j) {
            double cov = 0;
            if (denom > 0.0) {
                const double dk = k[i] - k[j];
                cov = q2 * std::exp(-(dk * dk) / denom);
            }
            out[i * n + j] = cov;
            out[j * n + i] = cov;
        }
    }
    return out;
}

void VolMisprice::FillProcessNoise(const ExpiryNode* node, double forward) {
    obs_q.clear();
    obs_l = 0;
    if (node == nullptr || !(forward > 0.0) || !std::isfinite(q)) {
        return;
    }
    std::vector<double> moneyness;
    moneyness.reserve(obs_r.size());
    for (const StrikeVol& row : strike_vols) {
        if (!row.r || !(row.strike > 0.0)) {
            continue;
        }
        moneyness.push_back(std::log(row.strike / forward));
    }
    if (moneyness.empty()) {
        return;
    }
    obs_l = FourStepLength(*node);
    obs_q = ProcessNoise(moneyness, q, obs_l, dt);
}

void VolMisprice::predict() {
    const Eigen::Index n = static_cast<Eigen::Index>(state_x.size());
    if (n <= 0 || state_p.size() != static_cast<std::size_t>(n * n) ||
        obs_q.size() != static_cast<std::size_t>(n * n)) {
        return;
    }
    using RowMajor = Eigen::Matrix<double, Eigen::Dynamic, Eigen::Dynamic, Eigen::RowMajor>;
    Eigen::Map<RowMajor> cov(state_p.data(), n, n);
    Eigen::Map<const RowMajor> process(obs_q.data(), n, n);
    cov.noalias() += process;
}

void VolMisprice::correct(std::size_t index, double iv, double r) {
    const Eigen::Index n = static_cast<Eigen::Index>(state_x.size());
    if (n <= 0 || state_p.size() != static_cast<std::size_t>(n * n) || index >= static_cast<std::size_t>(n) ||
        !Pos(iv, r)) {
        return;
    }
    if (kalman_col_.size() != static_cast<std::size_t>(n)) {
        kalman_col_.resize(static_cast<std::size_t>(n));
        kalman_gain_.resize(static_cast<std::size_t>(n));
    }
    using RowMajor = Eigen::Matrix<double, Eigen::Dynamic, Eigen::Dynamic, Eigen::RowMajor>;
    Eigen::Map<Eigen::VectorXd> state(state_x.data(), n);
    Eigen::Map<RowMajor> cov(state_p.data(), n, n);
    Eigen::Map<Eigen::VectorXd> column(kalman_col_.data(), n);
    Eigen::Map<Eigen::VectorXd> gain(kalman_gain_.data(), n);
    const Eigen::Index i = static_cast<Eigen::Index>(index);
    column = cov.col(i);
    const double innovation = iv - state(i);
    const double variance = column(i) + r;
    if (!Pos(variance)) {
        return;
    }
    gain = column / variance;
    state.noalias() += gain * innovation;
    const double inv_s = 1.0 / variance;
    for (Eigen::Index row = 0; row < n; ++row) {
        const double left = column(row);
        for (Eigen::Index col = row; col < n; ++col) {
            const double delta = left * column(col) * inv_s;
            cov(row, col) -= delta;
            if (row != col) {
                cov(col, row) -= delta;
            }
        }
    }
}

void VolMisprice::FillStrikeVols(const ExpiryNode* node, double forward) {
    Clear(strike_vols, obs_r, obs_q);
    obs_l = 0;
    if (node == nullptr || !(forward > 0.0) || !(expiry > 0.0)) {
        return;
    }
    strike_vols.reserve(node->strikes.size());
    for (const StrikeNode& level : node->strikes) {
        StrikeVol row;
        row.strike = level.strike;
        row.call = Imply(OptionRight::Call, level.call, level.call_tick, forward, level.strike, expiry,
                         discount);
        row.put = Imply(OptionRight::Put, level.put, level.put_tick, forward, level.strike, expiry,
                        discount);
        row.call.r = ObsNoise(row.call, r_min);
        row.put.r = ObsNoise(row.put, r_min);
        if (row.call.r && row.call.mid) {
            row.r = row.call.r;
        } else if (row.put.r && row.put.mid) {
            row.r = row.put.r;
        }
        if (row.r) {
            obs_r.push_back(*row.r);
        }
        strike_vols.push_back(std::move(row));
    }
    FillProcessNoise(node, forward);
    InitFilter();
}

void VolMisprice::InitFilter() {
    std::vector<double> strikes;
    std::vector<double> mids;
    strikes.reserve(obs_r.size());
    mids.reserve(obs_r.size());
    for (const StrikeVol& row : strike_vols) {
        if (!row.r) {
            continue;
        }
        const QuoteVol& quote = (row.call.r && row.call.mid) ? row.call : row.put;
        if (!quote.mid) {
            continue;
        }
        strikes.push_back(row.strike);
        mids.push_back(*quote.mid);
    }
    if (strikes == state_strikes_ && state_x.size() == mids.size() &&
        state_p.size() == mids.size() * mids.size()) {
        return;
    }
    state_strikes_ = std::move(strikes);
    state_x = std::move(mids);
    const std::size_t n = state_x.size();
    state_p.assign(n * n, 0.0);
    for (std::size_t i = 0; i < n && i < obs_r.size(); ++i) {
        state_p[i * n + i] = obs_r[i];
    }
    kalman_col_.assign(n, 0.0);
    kalman_gain_.assign(n, 0.0);
}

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

void VolMisprice::InitializeSmile(const SmileSettings& s) {
    dynamics.Initialize(s);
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
    diagnostic_filters_.clear();
    entry_decisions.clear();
    observed_iv_.clear();
    for (const auto& entry : svi_expiries) {
        dynamics.ForgetSnapshot(entry.first);
    }
    svi_expiries.clear();
    spread_history_ = {};
    spread_component_.clear();
    spread_minute_.reset();
    historical_spread_ticks_.reset();
    filter.level = 0.0;
    filter.variance = 0.0;
    fair_vol = 0.0;
    validation_totals = {};
    restricted_ticks = 0;
    blocked_option_targets = 0;
    Clear(strike_vols, obs_r, obs_q, state_x, state_p, state_strikes_, kalman_col_, kalman_gain_, sides_);
    obs_l = 0;
    has_mid_ = false;
    last_mid_ = 0.0;
    last_bar_ns_ = 0;
    sumsq_ = 0.0;
    n_bars_ = 0.0;
}

bool SameStrike(double left, double right) noexcept {
    const double scale = std::max(1.0, std::max(std::abs(left), std::abs(right)));
    return std::abs(left - right) <= 1e-6 * scale;
}

VolMisprice::SideLevel& VolMisprice::FindSide(double strike_k, OptionRight side) {
    for (SideLevel& row : sides_) {
        if (row.right == side && (entry.entry_mode == EntryMode::ExpectedPnl ? row.strike == strike_k : SameStrike(row.strike, strike_k))) {
            return row;
        }
    }
    SideLevel created;
    created.strike = strike_k;
    created.right = side;
    if (!(created.filter.level > 0.0) && fair_vol > 0.0) {
        created.filter.level = fair_vol;
    }
    sides_.push_back(std::move(created));
    return sides_.back();
}

void VolMisprice::NoteFuture(double mid, std::uint64_t time_ns) {
    if (!Pos(mid)) {
        return;
    }
    if (!has_mid_) {
        last_mid_ = mid;
        last_bar_ns_ = time_ns;
        has_mid_ = true;
        return;
    }
    if (bar_ns == 0 || time_ns < last_bar_ns_ || time_ns - last_bar_ns_ < bar_ns) {
        return;
    }
    const std::uint64_t dt = time_ns - last_bar_ns_;
    const double r = std::log(mid / last_mid_);
    const double bars = static_cast<double>(dt / bar_ns);
    last_mid_ = mid;
    last_bar_ns_ = time_ns;
    if (!std::isfinite(r) || !(bars > 0.0) || rv_bars <= 0 || !(bars_per_year > 0.0)) {
        return;
    }
    const bool ready = fair_vol > 0.0;
    sumsq_ += r * r;
    n_bars_ += bars;
    if (n_bars_ < static_cast<double>(rv_bars)) {
        return;
    }
    fair_vol = std::sqrt(std::max(sumsq_, 0.0) / n_bars_ * bars_per_year);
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

void Hedge(VolMisprice& strategy, Target& target, Position position, double tick, double cost_ticks,
           double option_delta, double gamma) {
    strategy.live_hedge_band = strategy.Band(position.option * gamma, option_delta, tick, cost_ticks);
    target.future = FuturesHedgeTarget(option_delta, position.future, strategy.live_hedge_band);
}

// False when this touch has no usable mid vol. Updates `slot` when it does.
bool Observe(VolFilter& slot, OptionRight side, double strike_k, const Touch& option, double forward,
             double expiry, double discount, bool initialize_from_mid = false) {
    const double mid = 0.5 * (option.bid + option.ask);
    const auto iv_bid = ImpliedVol(side, forward, strike_k, expiry, option.bid, discount);
    const auto iv_ask = ImpliedVol(side, forward, strike_k, expiry, option.ask, discount);
    const auto iv_mid = ImpliedVol(side, forward, strike_k, expiry, mid, discount);
    if (!iv_bid || !iv_ask || !iv_mid || !(*iv_ask >= *iv_bid)) {
        return false;
    }
    if (initialize_from_mid && !(slot.level > 0.0)) {
        slot.level = *iv_mid;
    }
    return UpdateVol(slot, *iv_mid, *iv_ask - *iv_bid);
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

// A still-fresh book is usable for the fit, but an unchanged measurement
// cannot further reduce the Kalman uncertainty. A changed forward reprices IV.
const VolFilter* FilteredQuote(VolMisprice::SviQuoteFilter& sample, OptionRight side, double strike,
                               const Book& book, const Touch& touch, double forward, double t, double discount,
                               double prior) {
    if (sample.forward != forward || sample.bid_time != book.bid_time_ns || sample.ask_time != book.ask_time_ns ||
        sample.bid != touch.bid || sample.ask != touch.ask) {
        auto updated = sample.filter;
        if (updated.level == 0) {
            updated.level = prior;
        }
        if (!Observe(updated, side, strike, touch, forward, t, discount, true)) {
            return nullptr;
        }
        sample.filter = updated;
        sample.bid_time = book.bid_time_ns;
        sample.ask_time = book.ask_time_ns;
        sample.bid = touch.bid;
        sample.ask = touch.ask;
        sample.forward = forward;
    }
    return &sample.filter;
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
                                                 *quote, forward, t, strategy.discount, strategy.fair_vol);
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
    std::erase_if(diagnostic_filters_, [&](const auto& entry) { return YearFraction(entry.first, now) <= 0; });
    for (const auto& node : market.chain.expiries) {
        const auto future = Best(node.future, node.future_tick);
        const double f = future && node.future->fresh(now, svi_max_quote_age_ns)
                             ? std::midpoint(future->ask, future->bid)
                             : NAN;
        for (const auto& strike_node : node.strikes) {
            const double k = strike_node.strike;
            const int date = strike_node.option_expiry ? strike_node.option_expiry : node.expiry;
            const double t = YearFraction(date, now);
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
                            FilteredQuote(saved, side, k, *book, {*bid, *ask}, f, t, discount, fair_vol);
                        if (filtered) {
                            market_iv = filtered->level;
                        }
                    }
                }
                const Black76 spec{f, k, market_iv, t, discount};
                auto g = dynamics.Greeks(date, side, spec, smile);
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

std::optional<std::pair<double, OptionRight>> VolMisprice::ChooseLongOption(
    const ExpiryNode& node, std::uint64_t now, const HedgeForecastMarket& market,
    const RawSviSmile* smile, bool restricted) {
    const double forward = market.forward;
    const int size = EntryQuantity();
    const double years = entry.holding_seconds / kSecondsPerYear;
    if (size == 0 || !Pos(forward, fair_vol, years, expiry) || years > expiry ||
        !node.future->fresh(now, svi_max_quote_age_ns)) {
        return {};
    }
    std::vector<const Book*> books;
    std::vector<HedgeContract> contracts;
    const double point_value = entry.future_multiplier * entry.future_fx_to_pnl;
    const Book* best = nullptr;
    double best_pnl = 0;
    std::pair<double, OptionRight> winner;
    // The chain is sorted by strike. Visit call first and keep the first exact tie.
    for (const auto& level : node.strikes) {
        if (level.option_expiry && level.option_expiry != node.expiry) {
            continue;
        }
        const auto consider = [&](OptionRight side, const Book* book, double tick) {
            if (!book || book->asks.empty() ||
                book->asks.front().qty < static_cast<unsigned>(size)) {
                return;
            }
            const auto quote = OptionSpreadAt(*book, tick, now, svi_max_quote_age_ns);
            const auto& id = book->component_id;
            const double scale = entry.OptionMultiplier(id) * entry.OptionFx(id);
            const auto cost = EstimateOptionCost(quote, size, scale, entry.option_entry_commission,
                                                 entry.OptionExitCommission(id));
            if (!cost) {
                return;
            }
            const auto observed = observed_iv_.find(book);
            const double market_iv = observed == observed_iv_.end() ? NAN : observed->second;
            const Black76 spec{forward, level.strike, market_iv, expiry, discount};
            const auto greeks = dynamics.Greeks(node.expiry, side, spec, smile);
            if (!greeks.value || !Pos(greeks.value->gamma)) {
                return;
            }
            const double gamma = greeks.value->gamma * (size * scale);
            const double theta = greeks.value->theta * (size * scale);
            const auto pnl = PriceLongOption(forward, gamma, theta, fair_vol, years, cost->total);
            const auto rv = BreakEvenWithCost(gamma, forward, theta, cost->total, years);
            if (!pnl || !rv) {
                return;
            }
            entry_decisions.emplace(book, EntryDecision{*pnl, *rv, "outscored", {}, NAN});
            books.push_back(book);
            HedgeContract contract{spec, side, size * scale / point_value, greeks.delta(), greeks.gamma(), {}};
            if (entry.hedge_cost.enabled && greeks.mode != "market") {
                contract.option.vol = smile->iv(std::log(level.strike / forward)).value_or(NAN);
                if (greeks.mode == "effective") {
                    const auto& params = dynamics.slices().at(node.expiry).state.coefficients;
                    contract.dynamics = FrozenSmileDynamics{*smile->diagnostics.candidate, params[0], params[1]};
                }
            }
            contracts.push_back(contract);
        };
        consider(OptionRight::Call, level.call, level.call_tick);
        consider(OptionRight::Put, level.put, level.put_tick);
    }
    const auto forecasts = ForecastHedges(contracts, market, *this, entry.hedge_cost);
    for (size_t i = 0; i < books.size(); ++i) {
        auto& d = entry_decisions.at(books[i]);
        d.hedge = forecasts[i];
        if (entry.hedge_cost.enabled && !d.hedge) {
            d.result = "invalid_hedge_forecast";
            continue;
        }
        d.expected_net_pnl = d.pnl.net() - (d.hedge ? d.hedge->total() : 0);
        if (!(d.expected_net_pnl > 0 && fair_vol > d.break_even_rv)) {
            d.result = "nonpositive";
        } else if (d.expected_net_pnl > best_pnl) {
            best_pnl = d.expected_net_pnl;
            best = books[i];
            winner = {contracts[i].option.strike, contracts[i].right};
        }
    }
    if (!best) {
        return {};
    }
    entry_decisions.at(best).result = restricted ? "blocked_smile" : "selected";
    return winner;
}

Target VolMisprice::OnTick(const Market& market, Position position) {
    entry_decisions.clear();
    observed_iv_.clear();
    quoted_ = false;
    hedge_greeks = {};
    Target target;
    target.option = position.option;
    target.future = position.future;
    const ExpiryNode* node = ActiveExpiry(market.chain, expiry_date);
    const bool pnl_entry = entry.entry_mode == EntryMode::ExpectedPnl;
    const auto future = node ? Best(node->future, node->future_tick) : std::nullopt;
    const bool fresh_forward = future && node->future->fresh(market.time_ns, svi_max_quote_age_ns);
    const bool update_market = future && (!pnl_entry || fresh_forward);
    const bool managing = position.option != 0 && strike > 0.0;
    const double forward = future ? 0.5 * (future->bid + future->ask) : 0.0;
    double cost_ticks = hedge_cost_ticks;
    if (update_market) {
        if (hedge_spread_mode != HedgeSpreadMode::Fixed && node->future_tick > 0.0) {
            cost_ticks = EstimateHedgeCostTicks((future->ask - future->bid) / node->future_tick,
                                                node->future->component_id, market.time_ns);
        }
        // A fully closed option contributes zero delta even without an IV or RV estimate.
        if (pnl_entry && !use_svi && position.option == 0 && position.future != 0 && !market.option_order_pending) {
            Hedge(*this, target, position, node->future_tick, cost_ticks, 0.0, 0.0);
        }
        NoteFuture(forward, market.time_ns);
        FillStrikeVols(node, forward);
    } else {
        Clear(strike_vols, obs_r, obs_q, state_x, state_p, state_strikes_, kalman_col_, kalman_gain_);
        obs_l = 0;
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
            const double t = &other == node ? expiry : YearFraction(other.expiry, market.time_ns);
            FitOtherExpiry(*this, other, market.time_ns, t, observed_iv_);
        }
    }
    // A held spline option can use the last two-sided forward to observe its exit signal.
    if (!future || !(fair_vol > 0.0) || (!update_market && (use_svi || !managing))) {
        return target;
    }

    // Calls and puts have independent signal filters. Validate each side using
    // the other side only at strikes where the preferred quote is missing.
    std::vector<double> strikes;
    std::vector<double> call_iv;
    std::vector<double> put_iv;
    strikes.reserve(node->strikes.size());
    call_iv.reserve(node->strikes.size());
    put_iv.reserve(node->strikes.size());
    double option_tick = std::numeric_limits<double>::infinity();
    bool touched_current = false;
    bool any = false;
    double best_gap = 0;
    double best_strike = 0;
    OptionRight best_right = OptionRight::Call;
    SviNodes svi_nodes;
    auto* slice = use_svi ? &svi_expiries[node->expiry] : nullptr;
    const auto consider = [&](OptionRight side, const Book* book, double tick,
                              double strike_k) -> std::optional<VolFilter> {
        const std::optional<Touch> option = Best(book, tick);
        if (!option) {
            return std::nullopt;
        }
        const bool current = strike > 0.0 && side == right && (pnl_entry ? strike == strike_k : SameStrike(strike, strike_k));
        const bool fresh = (!use_svi && !pnl_entry) ||
                           ((!use_svi || fresh_forward) && book->fresh(market.time_ns, svi_max_quote_age_ns));
        if (!fresh) {
            return std::nullopt;
        }
        const VolFilter* slot;
        if (slice) {
            slot = FilteredQuote(slice->filters[{strike_k, side}], side, strike_k, *book, *option, forward, expiry,
                                 discount, fair_vol);
            if (!slot) {
                return std::nullopt;
            }
        } else {
            auto& signal = current ? filter : FindSide(strike_k, side).filter;
            if (!Observe(signal, side, strike_k, *option, forward, expiry, discount)) {
                return std::nullopt;
            }
            slot = &signal;
        }
        observed_iv_[book] = slot->level;
        if (current) {
            if (slice) {
                filter = *slot;
            }
            touched_current = true;
        }
        option_tick = std::min(option_tick, tick);
        const double gap = slot->level - fair_vol;
        if (pnl_entry || managing || std::abs(gap) < edge_in) {
            return *slot;
        }
        const bool closer_strike = any && std::abs(std::abs(gap) - std::abs(best_gap)) <= 1e-15 &&
                                   (strike_k < best_strike ||
                                    (SameStrike(strike_k, best_strike) && side == OptionRight::Call &&
                                     best_right == OptionRight::Put));
        if (!any || std::abs(gap) > std::abs(best_gap) + 1e-15 || closer_strike) {
            any = true;
            best_gap = gap;
            best_strike = strike_k;
            best_right = side;
        }
        return *slot;
    };
    for (const StrikeNode& level : node->strikes) {
        const auto call = consider(OptionRight::Call, level.call, level.call_tick, level.strike);
        const auto put = consider(OptionRight::Put, level.put, level.put_tick, level.strike);
        if (call || put) {
            strikes.push_back(level.strike);
            call_iv.push_back((call ? *call : *put).level);
            put_iv.push_back((put ? *put : *call).level);
            if (use_svi) {
                svi_nodes.Add(level.strike, forward, call, put);
            }
        }
    }
    const auto hedge = [&](const RawSviSmile* smile) {
        const Black76 spec{forward, strike, filter.level, expiry, discount};
        hedge_greeks = dynamics.Greeks(node->expiry, right, spec, smile);
        if (!touched_current && !any && hedge_greeks.value && hedge_greeks.mode == "market") {
            hedge_greeks.mode = "emergency";
            hedge_greeks.fallback = "last_known_market_iv";
        }
        if (hedge_greeks.value) {
            Hedge(*this, target, position, node->future_tick, cost_ticks,
                  position.option * hedge_greeks.delta(), hedge_greeks.gamma());
        }
    };
    if (strikes.empty() && !use_svi) {
        if (pnl_entry && managing && fresh_forward) {
            hedge(nullptr);
        }
        return target;
    }
    const auto validate = [&](const std::vector<double>& iv) {
        const SmileFit data{forward, expiry, strikes, iv, {}};
        if (!use_svi) {
            return ValidateSmile(data, discount);
        }
        SmileValidation report;
        report.nodes = ValidateSmileNodes(data, discount);
        return report;
    };
    SmileValidation validation = validate(call_iv);
    if (put_iv != call_iv) {
        validation.Merge(validate(put_iv));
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

    if (pnl_entry && position.option == 0 && !market.option_order_pending) {
        const auto trade = MakeFuturesTradeCost({forward, future->bid, future->ask,
            entry.future_multiplier * entry.future_fx_to_pnl, entry.futures_fee_per_contract, 0, true});
        const HedgeForecastMarket inputs{forward, fair_vol, entry.holding_seconds, node->future_tick,
                                         cost_ticks, trade ? trade->cost_per_contract : NAN};
        const auto winner = ChooseLongOption(*node, market.time_ns, inputs, slice ? &slice->smile : nullptr, restricted);
        if (winner && restricted) {
            ++blocked_option_targets;
        } else if (winner) {
            any = true;
            best_strike = winner->first;
            best_right = winner->second;
        }
    }

    if (any) {
        const bool same_contract = right == best_right &&
                                   (pnl_entry ? strike == best_strike : SameStrike(strike, best_strike));
        if (slice) {
            const auto saved = slice->filters.find({best_strike, best_right});
            filter = saved == slice->filters.end() ? VolFilter{} : saved->second.filter;
        } else if (!same_contract) {
            if (strike > 0.0) {
                FindSide(strike, right).filter = filter;
            }
            filter = FindSide(best_strike, best_right).filter;
        }
        strike = best_strike;
        right = best_right;
    }
    const auto* hedge_smile = slice && !restricted ? &slice->smile : nullptr;
    if (!any && !touched_current) {
        // With a missing/stale option touch leave its target alone. The held
        // contract can still be delta-hedged against a fresh futures book.
        if ((use_svi || pnl_entry) && (managing || position.future != 0) && fresh_forward) {
            hedge(hedge_smile);
        }
        return target;
    }
    quoted_ = true;
    if (pnl_entry && any) {
        target.option = EntryQuantity();
    } else if ((!pnl_entry && any) || (managing && !(pnl_entry && market.option_order_pending))) {
        ApplyGap(*this, target, filter.level - fair_vol);
        if (pnl_entry) {
            target.option = std::clamp(target.option, std::min(0, position.option), std::max(0, position.option));
        }
        if (restricted) {
            const int requested = target.option;
            target.option = allow_reduce_on_invalid_smile
                ? std::clamp(requested, std::min(0, position.option), std::max(0, position.option))
                : position.option;
            blocked_option_targets += target.option != requested;
        }
    }
    if (!pnl_entry || fresh_forward) {
        hedge(hedge_smile);
    }
    return target;
}

}  // namespace te
