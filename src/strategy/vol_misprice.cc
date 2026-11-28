#include "strategy/vol_misprice.hpp"

#include "book/book.hpp"

#include <algorithm>
#include <cmath>
#include <optional>

namespace te {
namespace {

struct Touch {
    double bid = 0;
    double ask = 0;
};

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

void VolMisprice::Reset() {
    filter.level = 0.0;
    filter.variance = 0.0;
    fair_vol = 0.0;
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
        NoteFuture(0.5 * (future->bid + future->ask), market.time_ns);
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
