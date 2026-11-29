#pragma once

// Opening and then accompanying a long-gamma book on the existing order/fill path.
// The target is frozen when the entry checks pass. Fills update the actual
// position. A new book tick does not send the same option order again and
// does not rerun the optimizer.
// ACTIVE hedges with the dynamic threshold. CLOSING sells options first and
// only then flattens the leftover future. Greeks and the continuation value
// are supplied by the caller.
//
// Actual is fill-only. Pending is what live orders still owe.
// Projected is actual plus pending. The hedge uses the delta of filled
// options, and projected futures so a working hedge is not sent twice.
// Market time is the venue clock. No orders leave this machine by themselves.

#include "strategy/gamma_scalping/discrete_hedge.hpp"
#include "transport/bus_messages.hpp"

#include <cstdint>
#include <string>
#include <vector>

namespace te {

enum class OpenState : std::uint8_t { Idle, Opening, Hedging, Active, Closing, Aborting, Error };

enum class CloseReason : std::uint8_t {
    None,
    Horizon,
    Remaining,
    StopLoss,
    TakeProfit,
    Drawdown,
    Risk,
    Expiry,
    Session,
    StaleData,
    Delta
};

enum class EntryBlock : std::uint8_t {
    Ok,
    Empty,
    Pnl,
    RvEdge,
    Risk,
    StaleQuote,
    StaleForecast,
    Liquidity,
    PositionExists,
    PendingExists,
    NotIdle
};

enum class AbortCause : std::uint8_t { None, StaleQuote, Economics, Liquidity, Risk, Delta, Timeout };

enum class OpenReportKind : std::uint8_t { Fill, Cancel, Reject };

struct OpenConfig {
    double min_conservative_pnl = 0;
    double min_rv_margin = 0;
    double max_quote_age_s = 1e9;
    double max_forecast_age_s = 1e9;
    // Hedge during OPENING only when |actual net delta| is outside this band.
    double opening_delta_limit = 0.5;
    // ACTIVE requires |actual net delta| inside this band.
    double active_delta_limit = 0.5;
    // Wider than the hedge band. Outside it, opening stops.
    double critical_delta_limit = 1e9;
    double open_timeout_s = 30;
    bool cancel_supported = true;
    LotRules lot{};
    // Dynamic hedge. Multiplier 0 keeps the opening band and does not hedge ACTIVE.
    double threshold_multiplier = 0;
    double futures_slippage = 0;
    double futures_fee_per_contract = 0;
    double futures_multiplier = 1;
    double min_delta_threshold = 0;
    double max_delta_threshold = 1e12;
    double close_fee_per_contract = 0;
    // Exit switches. All off until set, so an open book is not closed by a default.
    bool exit_horizon = false;
    double horizon_s = 0;
    bool exit_remaining = false;
    double min_remaining_edge = 0;
    bool exit_stop = false;
    double stop_loss = 0;
    bool exit_take = false;
    double take_profit = 0;
    bool exit_drawdown = false;
    double max_drawdown = 0;
    bool exit_risk = false;
    bool exit_expiry = false;
    double min_time_to_expiry_s = 0;
    bool exit_session = false;
    bool allow_overnight = true;
    bool exit_stale = false;
    double max_stale_s = 0;
    // Economic signals must persist this long. Critical risk does not wait.
    double confirm_s = 0;
    // Folder or a .tsv file. Default is the project-root dump folder.
    // A folder receives trades_<mode>.tsv and summary_<mode>.txt when the trade closes.
    // Empty string turns the dump off.
    std::string fill_dump = "dump";
    // Written into the trades file so a chart can tell this run from train, frozen or adaptive.
    std::string run_mode = "book";
};

struct OpenLeg {
    int instrument_id = 0;
    std::string component_id;
    double target_qty = 0;
    // Futures-equivalent delta of one filled contract.
    double delta_in_futures = 0;
    double gamma_in_futures = 0;
    // Money per contract: vega per unit IV, theta per year.
    double vega = 0;
    double vanna = 0;
    double volga = 0;
    double theta = 0;
    double multiplier = 1;
    double ask_qty = 0;
    double ask_price = 0;
    double bid_price = 0;
    std::uint64_t quote_time_ns = 0;
};

// A decision already produced by the optimizer and the risk module.
struct OpenIntent {
    bool valid = false;
    double conservative_pnl = 0;
    double conservative_rv = 0;
    double break_even_rv = 0;
    bool risk_ok = false;
    double expected_pnl = 0;
    double entry_iv = 0;
    bool forecast_fresh = false;
    std::uint64_t forecast_time_ns = 0;
    double future_bid = 0;
    double future_ask = 0;
    std::vector<OpenLeg> legs;
};

struct OpenMarket {
    std::uint64_t time_ns = 0;
    bool quotes_ok = true;
    bool forecast_fresh = true;
    bool economics_ok = true;
    bool risk_ok = true;
    bool liquidity_ok = true;
    double future_bid = 0;
    double future_ask = 0;
    int delta_instrument = 0;
    double delta_in_futures = 0;
    bool has_delta = false;
    double forward = 0;
    double iv = 0;
    double realized_rv = 0;
    // Zero updates every leg. A nonzero id updates that leg only.
    int quote_instrument = 0;
    double option_bid = 0;
    double option_ask = 0;
    // Greeks of quote_instrument, from the model chosen outside this machine.
    bool has_greeks = false;
    double gamma_in_futures = 0;
    double vega = 0;
    double vanna = 0;
    double volga = 0;
    double theta = 0;
    double time_to_expiry_s = 1e18;
    bool session_ending = false;
    // Continuation value, sunk open costs excluded. Compared with closing now.
    bool has_hold = false;
    double remaining_pnl = 0;
    bool has_immediate = false;
    double immediate_pnl = 0;
};

struct OpenCommand {
    bool cancel = false;
    std::uint64_t client_order_id = 0;
    int instrument_id = 0;
    bool option = true;
    int sign = 0;
    std::uint64_t qty = 0;
    double price = 0;
    std::string component_id;
};

struct OpenReport {
    std::uint64_t order_id = 0;
    OpenReportKind kind = OpenReportKind::Fill;
    std::uint64_t qty = 0;
    std::uint64_t leaves = 0;
    double price = 0;
    double fee = 0;
    // Zero derives a key from the order, the kind, the qty and the leaves.
    std::uint64_t exec_key = 0;
    std::uint64_t time_ns = 0;
};

struct OpenFill {
    std::uint64_t order_id = 0;
    int instrument_id = 0;
    double qty = 0;
    double price = 0;
    double fee = 0;
    std::uint64_t time_ns = 0;
    int sign = 0;
    bool option = true;
};

struct PnlParts {
    double delta = 0;
    double gamma = 0;
    double theta = 0;
    double vega = 0;
    double vanna = 0;
    double volga = 0;
    double futures = 0;
    double costs = 0;
    double unexplained = 0;
};

struct BookPnl {
    double realized_option = 0;
    double unrealized_option = 0;
    double realized_futures = 0;
    double unrealized_futures = 0;
    double fees = 0;
    double net = 0;
    double liquidation = 0;
    int hedge_count = 0;
    double hedge_turnover = 0;
    double max_drawdown = 0;
};

struct ClosedTrade {
    bool set = false;
    std::uint64_t open_ns = 0;
    std::uint64_t close_ns = 0;
    double hold_s = 0;
    double entry_expected_pnl = 0;
    double entry_conservative_pnl = 0;
    double net_pnl = 0;
    double forecast_rv = 0;
    double realized_rv = 0;
    double iv_change = 0;
    int hedge_count = 0;
    double hedge_turnover = 0;
    double fees = 0;
    double max_drawdown = 0;
    CloseReason reason = CloseReason::None;
    PnlParts parts{};
    std::vector<int> instruments;
    std::vector<double> quantities;
};

struct OpenStep {
    OpenState state = OpenState::Idle;
    EntryBlock block = EntryBlock::Ok;
    AbortCause abort = AbortCause::None;
    CloseReason close = CloseReason::None;
    std::vector<OpenCommand> orders;
};

// Target is frozen for the whole open. Fills are applied once.
class OpenBook {
public:
    explicit OpenBook(OpenConfig config);

    [[nodiscard]] OpenState state() const noexcept { return state_; }
    [[nodiscard]] double actual_qty(int instrument_id) const;
    [[nodiscard]] double actual_future() const noexcept { return actual_future_; }
    [[nodiscard]] double pending_qty(int instrument_id) const;
    [[nodiscard]] double pending_future() const;
    [[nodiscard]] double target_qty(int instrument_id) const;
    [[nodiscard]] double actual_net_delta() const;
    [[nodiscard]] double projected_net_delta() const;
    [[nodiscard]] const std::vector<OpenFill>& fills() const noexcept { return fills_; }
    [[nodiscard]] std::uint64_t opened_at_ns() const noexcept { return opened_at_ns_; }
    [[nodiscard]] AbortCause abort_cause() const noexcept { return abort_; }
    [[nodiscard]] CloseReason close_reason() const noexcept { return close_reason_; }
    [[nodiscard]] BookPnl pnl() const;
    [[nodiscard]] const PnlParts& parts() const noexcept { return parts_; }
    [[nodiscard]] const ClosedTrade& closed() const noexcept { return closed_; }
    [[nodiscard]] double delta_threshold() const noexcept { return last_threshold_; }
    // Fills and the PnL marks collected while fill_dump is set. Safe to call before the book is flat.
    void WriteFillDump() const;

    [[nodiscard]] OpenStep TryEnter(const OpenIntent& intent, std::uint64_t time_ns);
    [[nodiscard]] OpenStep OnMarket(const OpenMarket& market);
    [[nodiscard]] OpenStep OnReport(const OpenReport& report);
    // Fee is not on the venue trade. Pass it beside the report.
    [[nodiscard]] OpenStep OnVenueTrade(const transport::BusTrade& trade, std::uint64_t time_ns, double tick_size,
                                       double fee);

private:
    struct Leg {
        OpenLeg spec;
        double actual = 0;
        double avg = 0;
        double realized = 0;
        double fees = 0;
    };
    struct Live {
        std::uint64_t id = 0;
        int instrument_id = 0;
        bool option = true;
        int sign = 0;
        std::uint64_t original = 0;
        std::uint64_t leaves = 0;
        std::uint64_t filled = 0;
        double price = 0;
        std::string component_id;
        std::vector<std::uint64_t> seen;
    };

    [[nodiscard]] EntryBlock Gate(const OpenIntent& intent, std::uint64_t time_ns) const;
    [[nodiscard]] bool TimedOut(std::uint64_t time_ns) const noexcept;
    [[nodiscard]] Leg* Find(int instrument_id);
    [[nodiscard]] const Leg* Find(int instrument_id) const;
    [[nodiscard]] double Pending(int instrument_id, int sign) const;
    void BeginAbort(AbortCause cause, std::uint64_t time_ns, OpenStep& step);
    void Refresh(const OpenMarket& market, OpenStep& step);
    void EmitOptions(OpenStep& step);
    void EmitHedge(OpenStep& step);
    void EmitLiquidation(OpenStep& step);
    void EmitDynamicHedge(OpenStep& step, bool flatten);
    void ConsiderState(std::uint64_t time_ns, OpenStep& step);
    void Manage(std::uint64_t time_ns, OpenStep& step);
    void Accrue(std::uint64_t time_ns, double marked_net);
    void UpdatePnl();
    [[nodiscard]] double NetPnl() const;
    [[nodiscard]] double LiquidationPnl() const;
    void NoteSignal(CloseReason reason, bool critical, std::uint64_t time_ns, OpenStep& step);
    void BeginClose(CloseReason reason, std::uint64_t time_ns, OpenStep& step);
    void FinishTrade(std::uint64_t time_ns);
    void NoteMark(std::uint64_t time_ns);
    [[nodiscard]] double Threshold() const;
    void SetState(OpenState next);
    [[nodiscard]] OpenCommand MakeOrder(int instrument_id, bool option, int sign, std::uint64_t qty, double price,
                                        const std::string& component);

    OpenConfig config_;
    OpenState state_ = OpenState::Idle;
    AbortCause abort_ = AbortCause::None;
    CloseReason close_reason_ = CloseReason::None;
    CloseReason signal_ = CloseReason::None;
    std::uint64_t signal_since_ns_ = 0;
    std::uint64_t stale_since_ns_ = 0;
    std::uint64_t started_ns_ = 0;
    bool started_ = false;
    std::uint64_t opened_at_ns_ = 0;
    bool opened_ = false;
    std::uint64_t next_id_ = 1;
    double future_bid_ = 0;
    double future_ask_ = 0;
    double actual_future_ = 0;
    bool quotes_ok_ = true;
    bool forecast_fresh_ = true;
    bool economics_ok_ = true;
    bool risk_ok_ = true;
    bool liquidity_ok_ = true;
    std::vector<Leg> legs_;
    std::vector<Live> live_;
    std::vector<OpenFill> fills_;
    struct PnlMark {
        std::uint64_t time_ns = 0;
        double realized = 0;
        double net = 0;
    };
    std::vector<PnlMark> marks_;
    double future_avg_ = 0;
    double future_realized_ = 0;
    double total_fees_ = 0;
    int hedge_count_ = 0;
    double hedge_turnover_ = 0;
    double peak_pnl_ = 0;
    double max_drawdown_ = 0;
    double last_threshold_ = 0;
    double entry_expected_ = 0;
    double entry_conservative_ = 0;
    double entry_rv_ = 0;
    double entry_iv_ = 0;
    double last_rv_ = 0;
    double seen_forward_ = 0;
    double seen_iv_ = 0;
    double last_forward_ = 0;
    double last_iv_ = 0;
    double last_net_ = 0;
    std::uint64_t last_mark_ns_ = 0;
    bool have_mark_ = false;
    double time_to_expiry_s_ = 1e18;
    bool session_ending_ = false;
    bool has_hold_ = false;
    double remaining_pnl_ = 0;
    bool has_immediate_ = false;
    double immediate_pnl_ = 0;
    PnlParts parts_{};
    ClosedTrade closed_{};
};

}  // namespace te
