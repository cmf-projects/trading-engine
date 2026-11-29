#include "strategy/gamma_scalping/vol_misprice.hpp"

#include "book/book.hpp"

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
    for (const ExpiryNode& expiry : chain.expiries) {
        if (expiry.expiry == expiry_date) {
            return &expiry;
        }
    }
    return nullptr;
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

// A solved vol of zero is the Black-76 boundary, not a quote. Keep it absent.
void KeepPositive(std::optional<double>& slot, std::optional<double> vol) {
    if (vol && *vol > 0.0) {
        slot = *vol;
    }
}

[[nodiscard]] QuoteVol Imply(OptionRight right, const Book* book, double tick_size, double forward,
                             double strike, double expiry, double discount) {
    QuoteVol out;
    if (book == nullptr) {
        return out;
    }
    // A zero bid is not a premium. TopPrice already drops non-positive prices.
    const std::optional<double> bid = TopPrice(book->bids, tick_size);
    const std::optional<double> ask = TopPrice(book->asks, tick_size);
    if (bid) {
        KeepPositive(out.bid, ImpliedVol(right, forward, strike, expiry, *bid, discount));
    }
    if (ask) {
        KeepPositive(out.ask, ImpliedVol(right, forward, strike, expiry, *ask, discount));
    }
    // Mid vol is the vol of the mid premium, not the average of the two vols.
    // The forward is the same futures mid passed in for bid, ask, and mid.
    if (bid && ask && *ask >= *bid) {
        const double mid_price = 0.5 * (*bid + *ask);
        KeepPositive(out.mid, ImpliedVol(right, forward, strike, expiry, mid_price, discount));
    }
    return out;
}

[[nodiscard]] std::optional<double> ObsNoise(const QuoteVol& quote, double r_min) {
    if (!quote.bid || !quote.ask || !(*quote.ask >= *quote.bid) || !(r_min >= 0.0)) {
        return std::nullopt;
    }
    const double half = 0.5 * (*quote.ask - *quote.bid);
    const double noise = half * half;
    if (!std::isfinite(noise)) {
        return std::nullopt;
    }
    return std::max(r_min, noise);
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
    std::vector<double> spans;
    if (n >= 5) {
        spans.reserve(n - 4);
        for (std::size_t i = 0; i + 4 < n; ++i) {
            spans.push_back(log_k[i + 4] - log_k[i]);
        }
    } else {
        spans.reserve(n - 1);
        for (std::size_t i = 0; i + 1 < n; ++i) {
            spans.push_back(4.0 * (log_k[i + 1] - log_k[i]));
        }
    }
    std::sort(spans.begin(), spans.end());
    const std::size_t mid = spans.size() / 2;
    if (spans.size() % 2 == 1) {
        return spans[mid];
    }
    return 0.5 * (spans[mid - 1] + spans[mid]);
}

[[nodiscard]] std::optional<Touch> Best(const Book* book, double tick_size) {
    if (book == nullptr || book->bids.empty() || book->asks.empty()) {
        return std::nullopt;
    }
    const Level& bid_level = book->bids.front();
    const Level& ask_level = book->asks.front();
    if (bid_level.qty == 0 || ask_level.qty == 0) {
        return std::nullopt;
    }
    const std::optional<double> bid = PriceToDouble(bid_level.price, tick_size);
    const std::optional<double> ask = PriceToDouble(ask_level.price, tick_size);
    if (!bid || !ask || !(*bid > 0.0) || !(*ask >= *bid)) {
        return std::nullopt;
    }
    return Touch{*bid, *ask};
}

}  // namespace

std::vector<double> ProcessNoise(std::span<const double> k, double q, double l, double dt) {
    const std::size_t n = k.size();
    if (n == 0 || !std::isfinite(q) || !std::isfinite(l) || !(dt > 0.0) || !std::isfinite(dt)) {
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
    const std::size_t n = moneyness.size();
    if (n == 0) {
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
    if (n <= 0 || state_p.size() != static_cast<std::size_t>(n * n)) {
        return;
    }
    if (index >= static_cast<std::size_t>(n)) {
        return;
    }
    if (!std::isfinite(iv) || !(iv > 0.0) || !std::isfinite(r) || !(r > 0.0)) {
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
    if (!(variance > 0.0) || !std::isfinite(variance)) {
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
    strike_vols.clear();
    obs_r.clear();
    obs_q.clear();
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
        const bool call_ok = row.call.r && row.call.mid;
        const bool put_ok = row.put.r && row.put.mid;
        if (call_ok) {
            row.r = row.call.r;
        } else if (put_ok) {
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
    strike_vols.clear();
    obs_r.clear();
    obs_q.clear();
    obs_l = 0;
    state_x.clear();
    state_p.clear();
    state_strikes_.clear();
    kalman_col_.clear();
    kalman_gain_.clear();
    has_mid_ = false;
    last_mid_ = 0.0;
    last_bar_ns_ = 0;
    sumsq_ = 0.0;
    n_bars_ = 0.0;
}

void VolMisprice::NoteFuture(double mid, std::uint64_t time_ns) {
    if (!(mid > 0.0) || !std::isfinite(mid)) {
        return;
    }
    if (!has_mid_) {
        last_mid_ = mid;
        last_bar_ns_ = time_ns;
        has_mid_ = true;
        return;
    }
    if (bar_ns == 0 || time_ns < last_bar_ns_) {
        return;
    }
    const std::uint64_t dt = time_ns - last_bar_ns_;
    if (dt < bar_ns) {
        return;
    }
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
    if (future) {
        const double forward = 0.5 * (future->bid + future->ask);
        NoteFuture(forward, market.time_ns);
        FillStrikeVols(ActiveExpiry(market.chain, expiry_date), forward);
    } else {
        strike_vols.clear();
        obs_r.clear();
        obs_q.clear();
        obs_l = 0;
        state_x.clear();
        state_p.clear();
        state_strikes_.clear();
        kalman_col_.clear();
        kalman_gain_.clear();
    }
    const std::optional<Touch> option = Best(quote.option, quote.option_tick);
    if (!future || !option || !(fair_vol > 0.0)) {
        return target;
    }

    const double forward = 0.5 * (future->bid + future->ask);
    const double mid = 0.5 * (option->bid + option->ask);
    const auto iv_bid = ImpliedVol(right, forward, strike, expiry, option->bid, discount);
    const auto iv_ask = ImpliedVol(right, forward, strike, expiry, option->ask, discount);
    const auto iv_mid = ImpliedVol(right, forward, strike, expiry, mid, discount);
    if (!iv_bid || !iv_ask || !iv_mid || !(*iv_ask >= *iv_bid)) {
        return target;
    }
    if (!UpdateVol(filter, *iv_mid, *iv_ask - *iv_bid)) {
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
    const Black76 spec{
        .forward = forward,
        .strike = strike,
        .vol = filter.level,
        .expiry = expiry,
        .discount = discount,
    };
    const double delta = PriceGreeks(right, spec).delta;
    const double net = position.option * delta + position.future;
    if (std::abs(net) > hedge_band) {
        target.future = -position.option * delta;
    }
    return target;
}

}  // namespace te
