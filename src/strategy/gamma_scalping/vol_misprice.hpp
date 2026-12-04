#pragma once
#include <unordered_map>
#include "strategy/gamma_scalping/smile_dynamics.hpp"

// Vol mispricing. One future and one option.
//
// Each OnTick with a two-sided future stores implied vol of every strike on
// that expiry. Call and put are separate. All three vols use that tick's
// futures mid as the forward. Bid and ask vols come from those premiums.
// The mid vol is implied from the mid premium, (bid + ask) / 2, not from
// the average of the bid and ask vols. It is set only when both sides exist.
// A zero bid, a missing side, or a premium Black-76 cannot solve leaves that
// vol empty. Empty is not stored as zero.
//
// Observation noise of a strike is
//   R = max(R_min, ((IV_ask - IV_bid) / 2)^2)
// with vol in absolute units (0.30 is 30%). A wider book is trusted less.
// R_min keeps a zero-width book from a zero variance. The diagonal of R is
// obs_r, one entry per strike that has both a bid and an ask vol. The call
// is used when it has both; otherwise the put. Off-diagonal entries are zero
// and are not stored. This variance is a heuristic until it is fit on history.
//
// Process noise Q is the full symmetric matrix on those same strikes:
//   Q_ij = q^2 * dt * exp(-(k_i - k_j)^2 / (2 l^2)),  k = ln(K / F).
// q is the IV standard deviation per second. l is four neighbouring steps of
// the strike grid, measured in log-moneyness. Closer strikes move together.
// dt is folded into Q once. predict() adds that Q and does not scale it again.
// correct() then applies each new mid IV on its own. q and l are provisional.
//
// The filter state x starts as those strikes' mid IVs. P starts as R, so the
// initial errors are independent. The transition is the identity: without an
// observation the IV has no drift. x and P stay put while the strike set is
// unchanged. A new set of strikes initializes them again.
//
// While the option position is flat, OnTick walks every two-sided call and
// put on the expiry (expiry_date 0 means the chain has one expiry). Each side
// keeps its own Kalman level. The side whose level sits farthest outside
// edge_in of fair_vol becomes strike and right, and that is the option traded.
// An open option position stays on that contract until edge_out flattens it.
// Deeper levels stay on the book. The option bid, ask, and mid become implied
// vol. The mid and the width IV(ask)-IV(bid) go into that side's Kalman filter.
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
// |option * delta + future| exceeds the hedge band, the future target becomes
// -option * delta. In Fixed spread mode, a positive hedge_band sets that band
// in futures. Otherwise the band is recomputed each tick as
//   max(0.5, hedge_multiple * cost_ticks * |option| * gamma * tick)
// using the configured cost or the selected futures spread in ticks,
// so the euro must move several round-trip costs before a one-future
// adjustment is worth paying. Gamma is the bet and is not hedged. A future's vanna and
// volga are zero, so one future cannot take them off. A one-sided book or an
// unsolvable premium leaves the option target unchanged.

#include "strategy/gamma_scalping/black76.hpp"
#include "strategy/gamma_scalping/filter.hpp"
#include "strategy/gamma_scalping/svi.hpp"
#include <map>
#include "strategy/strategy.hpp"
#include "config/config.hpp"
#include "strategy/gamma_scalping/expected_pnl.hpp"

#include <array>
#include <cstdint>
#include <deque>
#include <string>
#include <optional>
#include <span>
#include <vector>

namespace te {

// Row-major process-noise matrix. k is log-moneyness ln(K/F).
// Q_ij = q^2 * dt * exp(-(k_i-k_j)^2 / (2 l^2)). q is the IV std dev per
// second, dt is the filter step in seconds. Off-diagonal is zero when l is
// not positive.
[[nodiscard]] std::vector<double> ProcessNoise(std::span<const double> k, double q, double l,
                                               double dt);

// Implied vol of one option side. Empty when that premium is missing or
// Black-76 has no non-negative solution.
struct QuoteVol {
    std::optional<double> bid;
    std::optional<double> ask;
    std::optional<double> mid;
    // max(R_min, ((ask - bid) / 2)^2). Empty when either wing vol is missing.
    std::optional<double> r;
};

struct StrikeVol {
    double strike = 0;
    QuoteVol call;
    QuoteVol put;
    // Diagonal entry for this strike: the call noise, or the put if the call
    // has no spread. Empty when neither side has both wing vols.
    std::optional<double> r;
};

struct GammaQuote {
    const Book* book;
    int expiry;
    OptionRight right;
    double strike, forward, ask, iv;
    SelectedGreeks greeks;
};

enum class HedgeSpreadMode { Fixed, Current, Median, P90 };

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
    OptionEntrySettings entry;
    struct EntryDecision {
        OptionPnL pnl;
        double break_even_rv;
        std::string_view result;
    };
    std::unordered_map<const Book*, EntryDecision> entry_decisions;
    [[nodiscard]] int EntryQuantity() const { return std::max(0, std::min(qty, position_limit)); }
    bool use_svi = false;
    void InitializeSmile(const SmileSettings&);
    SmileDynamicsModel dynamics;
    SelectedGreeks hedge_greeks;
    // A snapshot immediately after OnTick, independent of order generation.
    std::vector<GammaQuote> GammaQuotes(const Market&);
    SviOptions svi_options;
    std::uint64_t svi_max_quote_age_ns = 60'000'000'000ULL;
    struct SviQuoteFilter {
        VolFilter filter;
        std::optional<std::uint64_t> bid_time, ask_time;
        double bid = 0, ask = 0, forward = 0;
    };
    struct ExpiryFit {
        RawSviSmile smile;
        // Independent scalar Kalman histories by strike and right.
        std::map<std::pair<double, OptionRight>, SviQuoteFilter> filters;
    };
    std::map<int, ExpiryFit> svi_expiries;
    bool allow_reduce_on_invalid_smile = true;
    // Positive in Fixed spread mode: fixed band in futures.
    double hedge_band = 0.2;
    // Round-trip cost in price ticks for the dynamic band in Fixed spread mode.
    double hedge_cost_ticks = 1;
    HedgeSpreadMode hedge_spread_mode = HedgeSpreadMode::Fixed;
    std::uint32_t hedge_spread_window_days = 7;
    // How many round trips the euro move must be worth before a rehedge.
    double hedge_multiple = 12;
    std::optional<double> hedge_max_residual_pct;
    // Band used on the last hedge decision.
    double live_hedge_band = 0.2;
    OptionRight right = OptionRight::Call;
    double strike = 0;
    // YYYYMMDD of the expiry node. Zero selects the chain when it has one expiry.
    int expiry_date = 0;
    double expiry = 0;
    double discount = 1;
    // Floor of the observation variance. A zero bid-ask vol spread still
    // reports this, not zero.
    double r_min = 1e-8;
    // Standard deviation of IV per second, in absolute vol. 0.001 is 0.1
    // percentage point per second.
    double q = 0.001;
    // Fixed filter step in seconds. Folded into Q once, not inside predict().
    double dt = 1;
    VolFilter filter;
    SmileValidation validation_totals;
    std::uint64_t restricted_ticks = 0;
    std::uint64_t blocked_option_targets = 0;
    // Rebuilt every OnTick. One row per strike of the active expiry.
    std::vector<StrikeVol> strike_vols;
    // Diagonal of R, in strike order, skipping strikes with no noise.
    std::vector<double> obs_r;
    // Row-major Q, size N*N, same strike order as obs_r. Symmetric.
    std::vector<double> obs_q;
    // Log-moneyness length used for Q this tick. Zero when the grid has one strike.
    double obs_l = 0;
    // State x: IV mid of the strikes in obs_r. Kept across ticks.
    std::vector<double> state_x;
    // Row-major P. Starts as diag(R). The transition is the identity.
    std::vector<double> state_p;

    // Clears the accumulated returns, fair_vol, the filter, and strike vols.
    void Reset();

    [[nodiscard]] Target OnTick(const Market& market, Position position) override;

    // Random-walk prediction. x stays. P += Q. No market observation is read.
    void predict();

    // Scalar correction of strike i by one mid IV. r is R_ii. Neighbours move
    // only through the covariance column. Invalid input leaves x and P as they are.
    void correct(std::size_t index, double iv, double r);

    // True when the last OnTick updated the filter from a two-sided book.
    [[nodiscard]] bool quoted() const noexcept { return quoted_; }

    [[nodiscard]] bool UsesFixedHedgeBand() const noexcept {
        return hedge_spread_mode == HedgeSpreadMode::Fixed && hedge_band > 0.0;
    }

private:
    std::optional<std::pair<double, OptionRight>> ChooseLongOption(const ExpiryNode&, std::uint64_t now,
            double forward, const RawSviSmile*, bool restricted);
    // The historical estimate uses one observation per minute, grouped by UTC hour.
    double EstimateHedgeCostTicks(double current_ticks, const std::string& component, std::uint64_t time_ns);
    struct SpreadSample {
        std::uint64_t minute;
        double ticks;
    };
    std::array<std::deque<SpreadSample>, 24> spread_history_;
    std::string spread_component_;
    std::optional<std::uint64_t> spread_minute_;
    std::optional<double> historical_spread_ticks_;

    void NoteFuture(double mid, std::uint64_t time_ns);
    void FillStrikeVols(const ExpiryNode* expiry, double forward);
    void FillProcessNoise(const ExpiryNode* expiry, double forward);
    void InitFilter();

    // Strikes currently inside state_x. A change rebuilds x and P.
    std::vector<double> state_strikes_;
    // Saved covariance column and Kalman gain. Sized with the state so
    // correct() does not allocate.
    std::vector<double> kalman_col_;
    std::vector<double> kalman_gain_;

    // Kalman level of a call or put that is not the contract in `filter`.
    // `filter` itself is the level of strike/right once one has been chosen.
    struct SideLevel {
        double strike = 0;
        OptionRight right = OptionRight::Call;
        VolFilter filter;
    };
    std::vector<SideLevel> sides_;
    // Read by GammaQuotes immediately after this tick. Keys refer to slot-owned books.
    std::unordered_map<const Book*, double> observed_iv_;
    // Quotes outside the legacy trading filter (warm-up and inactive expiries).
    std::map<int, std::map<std::pair<double, OptionRight>, SviQuoteFilter>> diagnostic_filters_;
    [[nodiscard]] SideLevel& FindSide(double strike, OptionRight side);

    bool quoted_ = false;
    bool has_mid_ = false;
    double last_mid_ = 0;
    std::uint64_t last_bar_ns_ = 0;
    double sumsq_ = 0;
    double n_bars_ = 0;
};

}  // namespace te
