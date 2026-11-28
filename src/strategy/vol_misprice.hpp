#pragma once

// Vol mispricing. One future and one option.
//
// OnTick reads its strike from the chain (expiry_date 0 means the chain has
// one expiry). Deeper levels stay on the book. The option bid, ask, and mid become
// implied vol. The mid and the width IV(ask)-IV(bid) go into the Kalman filter.
// The remembered level is compared with realized vol of the futures mid.
// Each step of at least one bar adds r^2 to the sum and the elapsed bars to
// the count, including a gap. Nothing is dropped. fair_vol =
// sqrt(sum(r^2) / bars * bars_per_year) once at least rv_bars bars have
// elapsed. 1230 * 365 is a year of trading minutes.
// The remembered level is compared with that fair_vol:
//   level >= fair + edge_in  -> target -qty options
//   level <= fair - edge_in  -> target +qty options
//   |level - fair| <= edge_out -> target flat
//   otherwise the current option position is kept.
// The target is clamped to +/- position_limit. edge_out must be below edge_in.
// Delta of the option already held is hedged with the future: when
// |option * delta + future| exceeds hedge_band, the future target becomes
// -option * delta. Gamma is the bet and is not hedged. A future's vanna and
// volga are zero, so one future cannot take them off. A one-sided book or an
// unsolvable premium leaves the option target unchanged.

#include "strategy/black76.hpp"
#include "strategy/filter.hpp"
#include "strategy/strategy.hpp"

#include <cstdint>

namespace te {

class VolMisprice final : public Strategy {
public:
    // Last realized vol. Zero until at least rv_bars bars have been accumulated.
    double fair_vol = 0;
    int rv_bars = 15;
    std::uint64_t bar_ns = 60'000'000'000ULL;
    double bars_per_year = 1230.0 * 365.0;
    double edge_in = 0.01;
    double edge_out = 0.003;
    int qty = 1;
    int position_limit = 1;
    double hedge_band = 0.2;
    OptionRight right = OptionRight::Call;
    double strike = 0;
    // YYYYMMDD of the expiry node. Zero selects the chain when it has one expiry.
    int expiry_date = 0;
    double expiry = 0;
    double discount = 1;
    VolFilter filter;

    // Clears the accumulated returns, fair_vol, and the filter.
    void Reset();

    [[nodiscard]] Target OnTick(const Market& market, Position position) override;

    // True when the last OnTick updated the filter from a two-sided book.
    [[nodiscard]] bool quoted() const noexcept { return quoted_; }

private:
    void NoteFuture(double mid, std::uint64_t time_ns);

    bool quoted_ = false;
    bool has_mid_ = false;
    double last_mid_ = 0;
    std::uint64_t last_bar_ns_ = 0;
    double sumsq_ = 0;
    double n_bars_ = 0;
};

}  // namespace te
