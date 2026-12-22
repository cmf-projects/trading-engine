#pragma once
#include <unordered_map>
#include "strategy/gamma_scalping/realized_vol.hpp"
#include "strategy/gamma_scalping/smile_dynamics.hpp"
#include "strategy/gamma_scalping/hedge_forecast.hpp"

// Vol mispricing. One future and one option.
//
// While the option position is flat, OnTick walks every two-sided call and
// put on the expiry (expiry_date 0 means the chain has one expiry). Each side
// keeps its own Kalman level. The side whose level sits farthest outside
// edge_in of fair_vol becomes strike and right, and that is the option traded.
// An open option position stays on that contract until edge_out flattens it.
// Deeper levels stay on the book. The option bid, ask, and mid become implied
// vol. The mid and the width IV(ask)-IV(bid) go into that side's Kalman filter.
// The remembered level is compared with realized vol of the futures mid.
// Adjacent fresh minute samples within a session contribute a squared return.
// Annualization uses the observed elapsed trading time and the configured trading year.
// The remembered level is compared with that fair_vol:
//   level >= fair + edge_in  -> target -qty options
//   level <= fair - edge_in  -> target +qty options
//   |level - fair| <= edge_out -> target flat
//   otherwise the current option position is kept.
// The target is clamped to +/- position_limit. edge_out must be below edge_in.
// Delta of the filled options is converted to futures contracts using both point values.
// A residual outside the band is hedged with the nearest whole-contract trade.
// In Fixed spread mode, a positive hedge_band sets that band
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

struct GammaQuote {
    const Book* book;
    int expiry;
    OptionRight right;
    double strike, forward, ask, iv;
    SelectedGreeks greeks;
};

class VolMisprice final : public Strategy, public HedgeBandPolicy {
public:
    // Last realized vol. Zero until at least rv_bars bars have been accumulated.
    double fair_vol = 0;
    int rv_bars = 15;
    // Zero retains all observed returns. Otherwise keep the last N eligible returns.
    int rv_window_bars = 0;
    std::uint64_t bar_ns = 60 * kNanosecondsPerSecond;
    MarketTime clock;
    IocTiming ioc_timing;
    [[nodiscard]] std::uint64_t CloseDeadline(int option_expiry, int future_expiry = 0) const;
    double edge_in = 0.01;
    double edge_out = 0.003;
    int qty = 1;
    int position_limit = 1;
    OptionEntrySettings entry;
    struct EntryDecision {
        OptionPnL pnl;
        double break_even_rv;
        std::string_view result;
        std::optional<HedgeForecast> hedge;
        double expected_net_pnl = NAN;
        double hedge_cost_per_contract = NAN;
        double holding_seconds = NAN;
        EntryHorizon horizon;
    };
    std::unordered_map<const Book*, EntryDecision> entry_decisions;
    struct ExitDecision {
        std::string_view instrument;
        std::string_view reason = "missing_first_fill";
        std::optional<std::uint64_t> deadline_ns;
        double remaining_seconds = NAN;
        std::optional<OptionExitPnL> pnl;
        std::optional<double> forecast_rv;
        std::optional<double> forecast_error_cost;
        std::optional<double> opening_gain_before_futures;
        double delta_risk_cost = 0;
        double post_hedge_delta = NAN;
        [[nodiscard]] double ConservativeGain() const {
            return pnl ? pnl->advantage() - forecast_error_cost.value_or(0) - delta_risk_cost : NAN;
        }
    };
    std::optional<ExitDecision> exit_decision;
    struct PortfolioDecision {
        const Book* buy;
        const Book* sell;
        int buy_qty, sell_qty;
        double ask, bid, holding_seconds;
        double option_pnl, execution_cost;
        double hedge_before, hedge_after, improvement, buffer;
        std::string_view result;
        std::uint64_t replacement_ns;
        double adaptive_entry_gain = NAN;
        double adaptive_entry_seconds = NAN;
    };
    struct AdaptiveEntryStats {
        std::uint64_t checked = 0, rejected = 0;
        std::optional<double> best_gain_before_futures;
    };
    AdaptiveEntryStats adaptive_entry_stats;
    std::vector<PortfolioDecision> portfolio_decisions;
    std::string_view portfolio_status;
    std::uint64_t portfolio_replacement_ns = 0;
    std::optional<std::uint64_t> portfolio_deadline_ns;
    [[nodiscard]] int EntryQuantity() const { return std::max(0, std::min(qty, position_limit)); }
    bool use_svi = false;
    void InitializeSmile(const SmileSettings&, std::uint64_t source_lag_ns = 0);
    SmileDynamicsModel dynamics;
    SelectedGreeks hedge_greeks;
    double hedge_residual = NAN;
    // A snapshot immediately after OnTick, independent of order generation.
    std::vector<GammaQuote> GammaQuotes(const Market&);
    SviOptions svi_options;
    std::uint64_t svi_max_quote_age_ns = 60'000'000'000ULL;
    struct QuoteVolFilter : VolFilter {
        std::optional<std::uint64_t> last_prediction_ns, bid_time, ask_time;
        double bid = 0, ask = 0;
        bool usable = false;
    };
    struct ExpiryFit {
        RawSviSmile smile;
        // Independent scalar Kalman histories by strike and right.
        std::map<std::pair<double, OptionRight>, QuoteVolFilter> filters;
    };
    std::map<int, ExpiryFit> svi_expiries;
    bool allow_reduce_on_invalid_smile = true;
    // Round-trip cost in price ticks for the dynamic band in Fixed spread mode.
    double hedge_cost_ticks = 1;
    std::uint32_t hedge_spread_window_days = 7;
    // Band used on the last hedge decision.
    double live_hedge_band = 0.2;
    OptionRight right = OptionRight::Call;
    double strike = 0;
    // YYYYMMDD of the expiry node. Zero selects the chain when it has one expiry.
    int expiry_date = 0;
    double expiry = 0;
    double discount = 1;
    // Standard deviation of IV per second, in absolute vol. 0.001 is 0.1
    // percentage point per second.
    double q = 0.001;
    double kalman_r_floor = kDefaultKalmanRFloor;
    QuoteVolFilter filter;
    SmileValidation validation_totals;
    std::uint64_t restricted_ticks = 0;
    std::uint64_t blocked_option_targets = 0;
    // Clears the accumulated returns, fair_vol, and the filter.
    void Reset();
    [[nodiscard]] bool UsesOptionExpiry() const {
        return use_svi || entry.entry_mode == EntryMode::ExpectedPnl || entry.iv_gap_short_only;
    }
    // Called only after positions and orders on the old expiry are flat.
    void BindExpiry(const Chain&, int day, std::uint64_t now = 0);

    [[nodiscard]] Target OnTick(const Market& market, Position position) override;

    // True when the last OnTick updated the filter from a two-sided book.
    [[nodiscard]] bool quoted() const noexcept { return quoted_; }

private:
    struct OptionChoice {
        const Book* book;
        double strike;
        OptionRight right;
        double tick;
        int expiry;
    };
    std::optional<OptionChoice> ChooseLongOption(const ExpiryNode&, std::uint64_t now,
            const HedgeForecastMarket&, const RawSviSmile*, bool restricted, bool full_diagnostics);
    [[nodiscard]] bool EntryRvIvGapAllowed(double iv) const {
        return entry.entry_min_rv_iv_gap == 0 || fair_vol - iv >= entry.entry_min_rv_iv_gap;
    }
    bool EntryDeltaAllowed(double futures_per_delta, DeltaGamma, double filled_futures,
                           const ExpiryNode&, const HedgeForecastMarket&) const;
    HedgeContract MakeHedgeContract(Black76, OptionRight, int date, double futures_per_delta,
                                    const SelectedGreeks&, const RawSviSmile*) const;
    void EvaluateLongExit(Target&, const Market&, Position filled, const ChainQuote&,
                          const HedgeForecastMarket&, const RawSviSmile*, bool smile_restricted);
    void ManagePortfolio(Target&, const Market&, const Position&, const ExpiryNode*,
                         HedgeForecastMarket, const RawSviSmile*, bool restricted);
    struct PortfolioExitExposure {
        double gamma = 0, annual_theta = 0, option_liquidation = 0, iv_reversion_pnl = 0;
    };
    ExitDecision SelectAdaptivePortfolioHorizon(const PortfolioExitExposure&, std::span<const HedgeContract>,
                                                 const std::vector<HedgeLegQuantity>&, int futures,
                                                 HedgeForecastMarket, std::uint64_t deadline,
                                                 std::optional<double> opening_cost = {}) const;
    void ResetPortfolio();
    void ObservePortfolioIv(const std::string& component, double iv, std::uint64_t quote_ns);
    struct AdaptiveReview {
        std::uint64_t minute;
        int option;
        double future;
        bool pending_option, pending_future;
        bool operator==(const AdaptiveReview&) const = default;
    };
    std::optional<AdaptiveReview> portfolio_adaptive_review_;
    bool portfolio_entry_minimum_reached_ = false;

    struct PortfolioQuoteState {
        std::optional<std::uint64_t> bought_ask, sold_bid;
        double last_iv = NAN;
        std::optional<std::uint64_t> iv_sample_minute;
        double iv_reference = 0;
        int iv_samples = 0;
    };
    std::unordered_map<std::string, PortfolioQuoteState> portfolio_quotes_;
    std::optional<std::uint64_t> portfolio_iv_review_minute_;
    std::string_view portfolio_close_reason_;
    struct Replacement {
        std::string sold;
        int quantity_before;
        std::uint64_t decision_ns;
    };
    std::optional<Replacement> replacement_;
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

    void NoteFuture(double mid, std::uint64_t time_ns, std::uint64_t quote_ns);
    // Kalman level of a call or put that is not the contract in `filter`.
    // `filter` itself is the level of strike/right once one has been chosen.
    struct SideLevel {
        std::string component_id;
        double strike = 0;
        OptionRight right = OptionRight::Call;
        QuoteVolFilter filter;
    };
    std::vector<SideLevel> sides_;
    std::string option_component_id_;
    struct StagedEntry {
        double limit;
        std::uint64_t last_ask_ns;
    };
    std::optional<StagedEntry> staged_entry_;
    // Read by GammaQuotes immediately after this tick. Keys refer to slot-owned books.
    std::unordered_map<const Book*, double> observed_iv_;
    struct CandidateGreeks {
        int expiry_date;
        OptionRight right;
        Black76 spec;
        const RawSviSmile* smile;
        SelectedGreeks greeks;
    };
    std::unordered_map<const Book*, CandidateGreeks> candidate_greeks_;
    // Quotes outside the legacy trading filter (warm-up and inactive expiries).
    std::map<int, std::map<std::pair<double, OptionRight>, QuoteVolFilter>> diagnostic_filters_;
    [[nodiscard]] SideLevel& FindSide(std::string_view component_id, double strike, OptionRight side);

    // Complete the close across partial fills and IOC retries before choosing again.
    int gap_close_sign_ = 0;
    bool quoted_ = false;
    bool has_mid_ = false;
    double last_mid_ = 0;
    std::uint64_t last_bar_ns_ = 0;
    struct RvWindow {
        RollingVariance returns;
        std::deque<double> durations;
        double seconds = 0;

        void Push(double log_return, double elapsed, int capacity);
        [[nodiscard]] double Rate() const { return returns.sum_squares() / seconds; }
    };
    struct AdaptiveExitVariance {
        RvWindow recent;
        double slow_variance_per_second = 0;
        std::uint64_t last_return_ns = 0;

        std::deque<double> pending_forecasts;
        std::optional<double> overprediction_per_second;

        void Observe(double log_return, double elapsed, std::uint64_t now, bool measure_error);
        [[nodiscard]] double ForecastVarianceRate(double horizon_trading_seconds) const;
        [[nodiscard]] std::optional<double> ForecastRv(std::uint64_t now, std::uint64_t bar_ns,
                                                        double horizon_trading_seconds, double annual_seconds) const;
    };
    AdaptiveExitVariance adaptive_exit_variance_;
    RvWindow rv_window_;
    double sumsq_ = 0;
    double observed_seconds_ = 0;
    int n_bars_ = 0;
    std::uint64_t last_rv_quote_ns_ = 0;
};

}  // namespace te
