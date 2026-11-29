#include "strategy/gamma_scalping/vol_misprice.hpp"

#include "book/book.hpp"
#include "strategy/gamma_scalping/numeric.hpp"

#include <Eigen/Dense>

#include <algorithm>
#include <cmath>
#include <optional>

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

void VolMisprice::Reset() {
    filter.level = 0.0;
    filter.variance = 0.0;
    fair_vol = 0.0;
    Clear(strike_vols, obs_r, obs_q, state_x, state_p, state_strikes_, kalman_col_, kalman_gain_);
    obs_l = 0;
    has_mid_ = false;
    last_mid_ = 0.0;
    last_bar_ns_ = 0;
    sumsq_ = 0.0;
    n_bars_ = 0.0;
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

Target VolMisprice::OnTick(const Market& market, Position position) {
    quoted_ = false;
    Target target;
    target.option = position.option;
    target.future = position.future;
    const ChainQuote quote = FindQuote(market.chain, expiry_date, strike, right == OptionRight::Call);
    const std::optional<Touch> future = Best(quote.future, quote.future_tick);
    const double forward = future ? 0.5 * (future->bid + future->ask) : 0.0;
    if (future) {
        NoteFuture(forward, market.time_ns);
        FillStrikeVols(ActiveExpiry(market.chain, expiry_date), forward);
    } else {
        Clear(strike_vols, obs_r, obs_q, state_x, state_p, state_strikes_, kalman_col_, kalman_gain_);
        obs_l = 0;
    }
    const std::optional<Touch> option = Best(quote.option, quote.option_tick);
    if (!future || !option || !(fair_vol > 0.0)) {
        return target;
    }

    const double mid = 0.5 * (option->bid + option->ask);
    const auto iv_bid = ImpliedVol(right, forward, strike, expiry, option->bid, discount);
    const auto iv_ask = ImpliedVol(right, forward, strike, expiry, option->ask, discount);
    const auto iv_mid = ImpliedVol(right, forward, strike, expiry, mid, discount);
    if (!iv_bid || !iv_ask || !iv_mid || !(*iv_ask >= *iv_bid) || !UpdateVol(filter, *iv_mid, *iv_ask - *iv_bid)) {
        return target;
    }

    quoted_ = true;
    const double gap = filter.level - fair_vol;
    const int size = std::max(qty, 0);
    if (gap >= edge_in) {
        target.option = -size;
    } else if (gap <= -edge_in) {
        target.option = size;
    } else if (std::abs(gap) <= edge_out) {
        target.option = 0;
    }
    const int limit = std::max(position_limit, 0);
    target.option = std::clamp(target.option, -limit, limit);

    if (!(filter.level > 0.0)) {
        return target;
    }
    const Black76 spec{.forward = forward, .strike = strike, .vol = filter.level, .expiry = expiry, .discount = discount};
    const double delta = PriceGreeks(right, spec).delta;
    const double net = position.option * delta + position.future;
    if (std::abs(net) > hedge_band) {
        target.future = -position.option * delta;
    }
    return target;
}

}  // namespace te
