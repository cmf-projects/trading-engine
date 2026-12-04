#include "strategy/gamma_scalping/strike_rank.hpp"

#include <cmath>
#include <iostream>
#include <limits>
#include <vector>

namespace {

int g_failures = 0;

void Check(bool cond, const char* expr, int line) {
    if (!cond) {
        std::cerr << "FAIL " << line << ": " << expr << "\n";
        ++g_failures;
    }
}

#define CHECK(cond) Check(static_cast<bool>(cond), #cond, __LINE__)

bool Near(double got, double want, double tol) { return std::abs(got - want) <= tol; }

constexpr double kWeek = 7.0 * 86400.0;

void PassGates(te::StrikeCandidate& row) {
    row.quotes_present = true;
    row.quotes_fresh = true;
    row.bid_valid = true;
    row.ask_valid = true;
    row.book_crossed = false;
    row.iv_ok = true;
    row.greeks_ok = true;
    row.gamma_positive = true;
    row.forecast_ok = true;
    row.horizon_ok = true;
    row.effective_model_ok = true;
    row.haircut_ok = true;
    row.quantity_ok = true;
    row.setup_ok = true;
    row.hedge_checked = false;
    row.initial_hedge_within_risk = true;
    row.pnl_ok = true;
    row.conservative_ok = true;
    row.sized_within_ask = true;
    row.option_quantity = 1;
    row.option_premium_paid = 100;
    row.expected_net_pnl = 10;
    row.conservative_expected_pnl = 5;
    row.forecast_rv = 0.40;
    row.break_even_rv_with_boundary_costs = 0.20;
    row.holding_seconds = kWeek;
    row.time_to_expiration = 40.0 / 365.0;
    row.quote_age = 0;
    row.relative_option_spread = 0.01;
    row.instrument_id = 1;
    te::FillStrikeScores(row);
}

void ExpectOnly(const te::StrikeCandidate& row, te::RejectReason reason) {
    CHECK(!row.is_eligible);
    CHECK(row.status == te::StrikeStatus::Rejected);
    CHECK(row.rank == 0);
    CHECK(row.rejection_count == 1);
    CHECK(te::HasRejectReason(row, reason));
}

te::FuturesBook Book() {
    te::FuturesBook book;
    book.forward = 100;
    book.bid = 99.95;
    book.ask = 100.05;
    book.multiplier = 50;
    book.fee_per_contract = 0.5;
    book.slippage = 0;
    book.quotes_fresh = true;
    return book;
}

te::StrikeOffer Option(double strike, double bid, double ask) {
    te::StrikeOffer offer;
    offer.instrument_id = static_cast<int>(strike);
    offer.expiration = 40.0 / 365.0;
    offer.strike = strike;
    offer.option_type = 1;
    offer.time_to_expiration = 40.0 / 365.0;
    offer.forward = 100;
    offer.bid = bid;
    offer.ask = ask;
    offer.quotes_fresh = true;
    offer.iv_ok = true;
    offer.greeks_ok = true;
    offer.smile_ok = true;
    offer.delta = 0.52;
    offer.gamma = 0.02;
    offer.theta = -6;
    offer.vega = 10;
    offer.vanna = 0.1;
    offer.volga = 0.2;
    offer.delta_effective = 0.50;
    offer.gamma_effective = 0.03;
    offer.forecast_rv = 1.0;
    offer.forecast_valid = true;
    offer.forecast_horizon_seconds = kWeek;
    offer.forecast_model = te::VolModel::Rolling;
    offer.greeks_model = te::DeltaHedgeModel::Standard;
    offer.option_multiplier = 100;
    offer.futures = Book();
    return offer;
}

te::RankPolicy Policy() {
    te::RankPolicy policy;
    policy.option_quantity = 20;
    policy.quantity_step = 1;
    policy.forecast_haircut = 0.20;
    policy.holding_seconds = kWeek;
    policy.threshold_multiplier = 2;
    policy.stress_move_fraction = 0.02;
    policy.snapshot_timestamp = 1'000;
    policy.lot = *te::MakeLotRules(1, 1);
    policy.band = *te::MakeDeltaThresholdBand(0.0001, 100);
    policy.top_k = 5;
    policy.keep_rejected = true;
    return policy;
}

void TestOptionSpreadStrikeChoice() {
    auto policy = Policy();
    policy.holding_seconds = 86400;
    policy.option_quantity = 1;

    // A signed effective gamma drives hedge turnover. Standard gamma earns cash PnL.
    auto effective = Option(100, 10, 10);
    effective.forecast_horizon_seconds = policy.holding_seconds;
    effective.greeks_model = te::DeltaHedgeModel::StickyMoneyness;
    te::RankResult positive, negative;
    te::RankOffers(std::span(&effective, 1), policy, positive);
    effective.gamma_effective *= -1;
    te::RankOffers(std::span(&effective, 1), policy, negative);
    CHECK(positive.candidates[0].pnl_ok && negative.candidates[0].pnl_ok);
    CHECK(Near(positive.candidates[0].expected_net_pnl, negative.candidates[0].expected_net_pnl, 1e-12));

    const double gamma[] = {.015, .020, .017};
    const double daily_theta[] = {-.80, -1., -.85};
    const double gross[] = {1.049, 1.466, 1.246};
    const double net[] = {.749, -.534, .846};
    const double break_even[] = {.2314, .3309, .2317};
    for (auto model : {te::DeltaHedgeModel::Standard, te::DeltaHedgeModel::StickyMoneyness}) {
        for (int right : {1, -1}) {
            te::StrikeOffer chain[] = {Option(950, 60, 60.3), Option(1000, 29, 31), Option(1050, 11.8, 12.2)};
            for (int i = 0; i < 3; ++i) {
                auto& offer = chain[i];
                offer.option_type = right;
                offer.greeks_model = model;
                offer.forward = offer.futures.forward = 1000;
                offer.option_multiplier = 1;
                offer.forecast_rv = .30;
                offer.forecast_horizon_seconds = policy.holding_seconds;
                offer.gamma = gamma[i];
                offer.theta = 365 * daily_theta[i];
            }
            te::RankResult result;
            te::RankOffers(chain, policy, result);
            CHECK(result.candidates.size() == 3);
            if (result.candidates.size() != 3) return;
            const te::StrikeCandidate* best_gross = nullptr;
            const te::StrikeCandidate* best_net = nullptr;
            for (int i = 0; i < 3; ++i) {
                const auto& row = result.candidates[i];
                CHECK(row.option_pnl && row.option_break_even_rv);
                if (!row.option_pnl || !row.option_break_even_rv) return;
                const auto& pnl = *row.option_pnl;
                CHECK(Near(pnl.gamma_pnl, gross[i] - daily_theta[i], .0005));
                CHECK(Near(pnl.theta_pnl, daily_theta[i], 1e-12));
                CHECK(Near(pnl.round_trip_cost, chain[i].ask - chain[i].bid, 1e-12));
                CHECK(Near(pnl.gross(), gross[i], .0005));
                CHECK(Near(pnl.net(), net[i], .0005));
                CHECK(Near(*row.option_break_even_rv, break_even[i], .00005));
                if (!best_gross || pnl.gross() > best_gross->option_pnl->gross()) best_gross = &row;
                if (!best_net || pnl.net() > best_net->option_pnl->net()) best_net = &row;
            }
            CHECK(best_gross->strike == 1000 && best_net->strike == 1050);
        }
    }
}

void TestOptionSpreadInputs() {
    auto policy = Policy();
    policy.option_quantity = 3;
    policy.holding_seconds = 86400;
    auto offer = Option(1000, 30, 30);
    offer.forward = 1000;
    offer.option_multiplier = 5 * 2;  // five units per contract, FX of two
    offer.forecast_rv = .30;
    offer.forecast_horizon_seconds = policy.holding_seconds;
    offer.theta = 365;  // the diagnostic treats either sign as a cost
    offer.quote_timestamp = policy.snapshot_timestamp;
    const auto price = [&] {
        te::RankResult result;
        te::RankOffers(std::span(&offer, 1), policy, result);
        return result.candidates.at(0);
    };
    auto free = price();
    CHECK(free.option_pnl && free.option_break_even_rv);
    if (!free.option_pnl || !free.option_break_even_rv) return;
    CHECK(free.option_pnl->round_trip_cost == 0);
    CHECK(Near(free.option_pnl->net(), 30 * (900. / 365 - 1), 1e-10));

    offer.bid = 1;
    offer.ask = 101;
    offer.round_trip_fee_per_contract = .5 + 1.;
    auto wide = price();
    CHECK(wide.option_pnl && wide.option_break_even_rv);
    if (!wide.option_pnl || !wide.option_break_even_rv) return;
    CHECK(wide.option_pnl->round_trip_cost == 3004.5);
    CHECK(Near(free.option_pnl->net() - wide.option_pnl->net(), 3004.5, 1e-10));
    CHECK(*wide.option_break_even_rv > *free.option_break_even_rv);
    offer.forecast_rv = *wide.option_break_even_rv;
    auto at_root = price();
    CHECK(at_root.option_pnl && Near(at_root.option_pnl->net(), 0, 1e-9));
    offer.forecast_rv = .30;
    policy.holding_seconds *= 2;
    offer.forecast_horizon_seconds = policy.holding_seconds;
    auto longer = price();
    CHECK(longer.option_pnl && longer.option_break_even_rv);
    if (!longer.option_pnl || !longer.option_break_even_rv) return;
    CHECK(Near(longer.option_pnl->gross(), 2 * wide.option_pnl->gross(), 1e-10));
    CHECK(longer.option_pnl->round_trip_cost == wide.option_pnl->round_trip_cost);
    CHECK(*longer.option_break_even_rv < *wide.option_break_even_rv);

    offer.gamma = 0;
    const auto zero = price();
    CHECK(zero.option_pnl && Near(zero.option_pnl->net(), -3064.5, 1e-10));
    CHECK(!zero.option_break_even_rv);
    offer.gamma = .02;
    const auto valid = offer;
    const auto invalid = [&] {
        auto row = price();
        CHECK(!row.option_pnl && !row.option_break_even_rv);
        offer = valid;
    };
    offer.quotes_fresh = false;
    invalid();
    policy.filter.max_quote_age = 10;
    offer.quote_timestamp -= 11;
    invalid();
    offer.quote_timestamp += 1;
    invalid();
    offer.bid = std::numeric_limits<double>::quiet_NaN();
    invalid();
    offer.ask = 0;
    invalid();
    offer.bid = offer.ask + 1;
    invalid();
    offer.bid_quantity = 0;
    invalid();
}

struct Oracle {
    te::ExpectedPnLResult pnl;
    te::ExpectedPnLResult conservative;
    te::DiscreteHedge hedge;
    te::InitialHedge initial;
    double premium = 0;
};

Oracle PriceByHand(const te::StrikeOffer& offer, const te::RankPolicy& policy, double quantity) {
    Oracle out;
    te::OptionExposure leg;
    leg.quantity = quantity;
    leg.multiplier = offer.option_multiplier;
    leg.delta = offer.delta;
    leg.gamma = offer.gamma;
    leg.theta = offer.theta;
    leg.vega = offer.vega;
    leg.delta_effective = offer.delta_effective;
    leg.gamma_effective = offer.gamma_effective;
    leg.effective_ok = true;
    const te::PositionExposure position = te::ExposureOf(leg);
    const te::FuturesExposure futures = *te::ToFutures(position, offer.futures.multiplier);
    const te::FuturesTradeCost trade = *te::MakeFuturesTradeCost(offer.futures);
    const te::HedgeMultiplier multiplier = *te::MakeHedgeMultiplier(policy.threshold_multiplier);
    te::FillDiscreteHedge(offer.greeks_model, position, policy.futures_position, offer.futures, trade, multiplier,
                          policy.band, policy.lot, out.hedge);
    out.initial = te::PlanInitialHedge(out.hedge.delta_in_futures, policy.futures_position, policy.lot,
                                       trade.cost_per_contract);
    const te::OptionRoundTrip round_trip =
        *te::MakeOptionRoundTrip(quantity, offer.option_multiplier, offer.bid, offer.ask,
                                 quantity * offer.round_trip_fee_per_contract);
    out.premium = quantity * offer.option_multiplier * offer.ask;

    te::ExpectedPnLInput input;
    input.instrument_id = offer.instrument_id;
    input.expiration = offer.expiration;
    input.strike = offer.strike;
    input.option_type = offer.option_type;
    input.greeks_model = offer.greeks_model;
    input.forecast_model = offer.forecast_model;
    input.holding_seconds = policy.holding_seconds;
    input.option_quantity = quantity;
    input.threshold_multiplier = policy.threshold_multiplier;
    input.delta_threshold = out.hedge.dynamic_delta_threshold;
    input.forward = offer.forward;
    const bool sticky = offer.greeks_model == te::DeltaHedgeModel::StickyMoneyness;
    input.position_gamma = position.gamma;
    input.position_theta = position.theta;
    input.gamma_in_futures = sticky ? futures.gamma_effective : futures.gamma;
    input.option_round_trip = round_trip.round_trip;
    input.hedge_cost_per_contract = trade.cost_per_contract;
    input.hedge_unit_cost = trade.unit_cost;
    input.initial_hedge_cost = out.initial.cost;
    input.estimated_final_hedge_cost = std::abs(out.initial.futures_position) * trade.cost_per_contract;
    input.option_premium = out.premium;
    input.forecast_rv = offer.forecast_rv;
    input.forecast_valid = true;
    input.forecast_horizon_seconds = policy.holding_seconds;
    input.expiry_years = offer.time_to_expiration;
    input.quotes_fresh = true;
    te::FillExpectedPnL(input, out.pnl);
    te::PnLStatus status = te::PnLStatus::InvalidInput;
    const te::PnLFactors factors = te::PrepareExpectedPnL(input, status);
    const double years = policy.holding_seconds / te::kSecondsPerYear;
    const te::ConservativeForecast cut =
        te::MakeConservativeForecast(offer.forecast_rv, policy.forecast_haircut, years, offer.forecast_rv * offer.forecast_rv * years,
                                     true);
    te::EvaluateExpectedPnL(factors, cut.conservative_integrated_variance, cut.conservative_rv, out.conservative);
    return out;
}

void TestAbsoluteAndReturn() {
    te::StrikeCandidate rows[3];
    const double premium[] = {1000, 500, 200};
    const double net[] = {120, 100, 60};
    const double conservative[] = {60, 50, 10};
    const double strikes[] = {90, 100, 110};
    for (int i = 0; i < 3; ++i) {
        rows[i].instrument_id = static_cast<int>(strikes[i]);
        rows[i].strike = strikes[i];
        rows[i].option_premium_paid = premium[i];
        rows[i].expected_net_pnl = net[i];
        rows[i].conservative_expected_pnl = conservative[i];
        te::FillStrikeScores(rows[i]);
    }
    CHECK(rows[0].expected_return_on_premium && Near(*rows[0].expected_return_on_premium, 0.12, 1e-12));
    CHECK(rows[1].expected_return_on_premium && Near(*rows[1].expected_return_on_premium, 0.20, 1e-12));
    CHECK(rows[2].expected_return_on_premium && Near(*rows[2].expected_return_on_premium, 0.30, 1e-12));
    CHECK(rows[0].strike_score && Near(*rows[0].strike_score, 0.06, 1e-12));
    CHECK(rows[1].strike_score && Near(*rows[1].strike_score, 0.10, 1e-12));
    CHECK(rows[2].strike_score && Near(*rows[2].strike_score, 0.05, 1e-12));
    CHECK(Near(*rows[1].strike_score, rows[1].conservative_expected_pnl / rows[1].option_premium_paid, 0.0));

    const std::span<const te::StrikeCandidate> view(rows, 3);
    int ids[] = {0, 1, 2};
    te::SortCandidateIds(view, te::RankKey::NetPnl, ids);
    CHECK(rows[ids[0]].strike == 90 && rows[ids[1]].strike == 100 && rows[ids[2]].strike == 110);
    te::SortCandidateIds(view, te::RankKey::ReturnOnPremium, ids);
    CHECK(rows[ids[0]].strike == 110 && rows[ids[1]].strike == 100 && rows[ids[2]].strike == 90);
    te::SortCandidateIds(view, te::RankKey::StrikeScore, ids);
    CHECK(rows[ids[0]].strike == 100 && rows[ids[1]].strike == 90 && rows[ids[2]].strike == 110);
    CHECK(rows[ids[0]].strike != rows[0].strike);
    int top[] = {0, 1, 2};
    te::PartialSortCandidateIds(view, te::RankKey::StrikeScore, top, 2);
    CHECK(rows[top[0]].strike == 100 && rows[top[1]].strike == 90);

    rows[0].break_even_rv_with_boundary_costs = 0.30;
    rows[1].break_even_rv_with_boundary_costs = 0.10;
    rows[2].break_even_rv_with_boundary_costs = 0.20;
    te::SortCandidateIds(view, te::RankKey::BreakEven, ids);
    CHECK(rows[ids[0]].strike == 100 && rows[ids[1]].strike == 110 && rows[ids[2]].strike == 90);
}

void TestVolMargin() {
    const te::VolMargin margin = te::MeasureVolMargin(0.40, 0.30);
    CHECK(margin.volatility_edge && Near(*margin.volatility_edge, 0.10, 1e-12));
    CHECK(margin.variance_edge && Near(*margin.variance_edge, 0.07, 1e-12));
    CHECK(margin.relative_variance_edge && Near(*margin.relative_variance_edge, 0.777777778, 1e-9));
    CHECK(margin.relative_volatility_edge && Near(*margin.relative_volatility_edge, 0.333333333, 1e-9));
    CHECK(margin.forecast_tolerance && Near(*margin.forecast_tolerance, 0.25, 1e-12));

    const te::VolMargin flat = te::MeasureVolMargin(0.0, 0.30);
    CHECK(flat.volatility_edge && Near(*flat.volatility_edge, -0.30, 1e-12));
    CHECK(flat.relative_variance_edge && Near(*flat.relative_variance_edge, -1.0, 1e-12));
    CHECK(!flat.forecast_tolerance);
    CHECK(!te::MeasureVolMargin(0.40, 0.0).volatility_edge);
}

void TestConservativeForecast() {
    const double years = 7.0 / 365.0;
    const te::ConservativeForecast cut = te::MakeConservativeForecast(0.40, 0.20, years, 0.0, false);
    CHECK(cut.ok);
    CHECK(Near(cut.conservative_rv, 0.32, 1e-12));
    CHECK(Near(cut.forecast_annualized_variance, 0.16, 1e-12));
    CHECK(Near(cut.conservative_annualized_variance, 0.1024, 1e-12));
    CHECK(Near(cut.conservative_integrated_variance, 0.1024 * years, 1e-12));
    CHECK(Near((cut.forecast_annualized_variance - cut.conservative_annualized_variance) /
                   cut.forecast_annualized_variance,
               0.36, 1e-12));
    const te::ConservativeForecast same = te::MakeConservativeForecast(0.40, 0.0, years, 0.0, false);
    CHECK(Near(same.conservative_annualized_variance, same.forecast_annualized_variance, 1e-15));
    CHECK(!te::MakeConservativeForecast(0.40, 1.2, years, 0.0, false).ok);
    CHECK(!te::MakeConservativeForecast(0.40, -0.1, years, 0.0, false).ok);
}

void TestCallPut() {
    const double call_gamma = 0.02;
    const double put_gamma = 0.02;
    CHECK(call_gamma == put_gamma);
    te::StrikeCandidate call;
    te::StrikeCandidate put;
    PassGates(call);
    PassGates(put);
    call.instrument_id = 1;
    call.strike = 100;
    call.option_type = 1;
    call.option_premium_paid = 300;
    call.expected_net_pnl = 250;
    call.conservative_expected_pnl = 80;
    put.instrument_id = 2;
    put.strike = 100;
    put.option_type = -1;
    put.option_premium_paid = 320;
    put.expected_net_pnl = -50;
    put.conservative_expected_pnl = -80;
    te::FillStrikeScores(call);
    te::FillStrikeScores(put);
    te::StrikeFilter filter;
    te::ApplyStrikeFilter(call, filter);
    te::ApplyStrikeFilter(put, filter);
    CHECK(call.is_eligible);
    ExpectOnly(put, te::RejectReason::NetPnlBelowMinimum);
    CHECK(call.expected_net_pnl > put.expected_net_pnl);
    te::StrikeCandidate rows[] = {put, call};
    int ids[] = {0, 1};
    te::SortCandidateIds(std::span<const te::StrikeCandidate>(rows, 2), te::RankKey::NetPnl, ids);
    CHECK(rows[ids[0]].option_type == 1);
}

void TestLiquidity() {
    const te::Liquidity book = te::MeasureLiquidity(2.80, 3.00, 2.90, 20, 30, 10);
    CHECK(book.quotes_ok);
    CHECK(Near(book.spread, 0.20, 1e-12));
    CHECK(Near(book.relative_spread, 0.20 / 2.90, 1e-12));
    CHECK(book.entry_coverage && Near(*book.entry_coverage, 0.5, 1e-12));
    CHECK(book.exit_coverage && Near(*book.exit_coverage, 1.5, 1e-12));
    CHECK(book.combined_coverage && Near(*book.combined_coverage, 0.5, 1e-12));

    te::StrikeCandidate thin;
    PassGates(thin);
    thin.option_quantity = 20;
    thin.ask_quantity = 10;
    thin.bid_quantity = 30;
    thin.entry_liquidity_coverage = book.entry_coverage;
    thin.exit_liquidity_coverage = book.exit_coverage;
    thin.combined_liquidity_coverage = book.combined_coverage;
    thin.sized_within_ask = false;
    te::StrikeFilter filter;
    filter.min_entry_coverage = 1;
    te::ApplyStrikeFilter(thin, filter);
    CHECK(!thin.is_eligible);
    CHECK(te::HasRejectReason(thin, te::RejectReason::EntryCoverage));
    CHECK(te::HasRejectReason(thin, te::RejectReason::AskSize));

    const te::Liquidity missing = te::MeasureLiquidity(2.80, 3.00, 2.90, 20, std::nullopt, std::nullopt);
    CHECK(missing.quotes_ok);
    CHECK(!missing.entry_coverage);
    CHECK(!missing.exit_coverage);
    CHECK(!missing.combined_coverage);
    te::StrikeCandidate unknown;
    PassGates(unknown);
    unknown.option_quantity = 20;
    te::ApplyStrikeFilter(unknown, filter);
    CHECK(unknown.is_eligible);
    CHECK(!te::HasRejectReason(unknown, te::RejectReason::EntryCoverage));

    const te::Liquidity posted_zero = te::MeasureLiquidity(2.80, 3.00, 2.90, 20, 0.0, 0.0);
    CHECK(posted_zero.entry_coverage && *posted_zero.entry_coverage == 0.0);

    te::StrikeOffer offer = Option(100, 2.90, 3.00);
    offer.ask_quantity = 10;
    offer.bid_quantity = 30;
    te::RankPolicy policy = Policy();
    policy.option_quantity = 20;
    policy.filter.min_entry_coverage = 1;
    te::RankResult ranked;
    te::RankOffers(std::span<const te::StrikeOffer>(&offer, 1), policy, ranked);
    CHECK(ranked.candidates.size() == 1);
    CHECK(!ranked.candidates[0].is_eligible);
    CHECK(ranked.groups[0].by_strike_score.empty());
    CHECK(te::HasRejectReason(ranked.candidates[0], te::RejectReason::EntryCoverage));
    CHECK(te::HasRejectReason(ranked.candidates[0], te::RejectReason::AskSize));
    CHECK(ranked.candidates[0].entry_liquidity_coverage &&
          Near(*ranked.candidates[0].entry_liquidity_coverage, 0.5, 1e-12));
    CHECK(ranked.candidates[0].exit_liquidity_coverage &&
          Near(*ranked.candidates[0].exit_liquidity_coverage, 1.5, 1e-12));
}

void TestBudget() {
    const te::PremiumSize bare_90 = te::SizeForPremiumBudget(10000, 5.00, 100, 1, 0, std::nullopt, true);
    const te::PremiumSize bare_100 = te::SizeForPremiumBudget(10000, 2.50, 100, 1, 0, std::nullopt, true);
    const te::PremiumSize bare_110 = te::SizeForPremiumBudget(10000, 1.00, 100, 1, 0, std::nullopt, true);
    CHECK(bare_90.ok && bare_90.quantity == 20 && bare_90.premium_per_contract == 500);
    CHECK(bare_100.ok && bare_100.quantity == 40 && bare_100.premium_per_contract == 250);
    CHECK(bare_110.ok && bare_110.quantity == 100 && bare_110.premium_per_contract == 100);
    CHECK(bare_90.spent <= 10000 && bare_100.spent <= 10000 && bare_110.spent <= 10000);

    const te::PremiumSize fee = te::SizeForPremiumBudget(10000, 5.00, 100, 1, 10, std::nullopt, true);
    CHECK(fee.ok && fee.quantity == 19);
    CHECK(fee.spent <= 10000);
    CHECK(20 * (500 + 10) > 10000);

    const te::PremiumSize stepped = te::SizeForPremiumBudget(10000, 5.00, 100, 5, 10, std::nullopt, true);
    CHECK(stepped.ok && stepped.quantity == 15);

    const te::PremiumSize capped = te::SizeForPremiumBudget(10000, 5.00, 100, 1, 0, 10.0, true);
    CHECK(capped.ok && capped.capped_by_ask && capped.quantity == 10);
    const te::PremiumSize missing_size = te::SizeForPremiumBudget(10000, 5.00, 100, 1, 0, std::nullopt, true);
    CHECK(missing_size.quantity == 20 && !missing_size.capped_by_ask);

    te::StrikeOffer chain[] = {Option(90, 4.90, 5.00), Option(100, 2.40, 2.50), Option(110, 0.90, 1.00)};
    te::RankPolicy policy = Policy();
    policy.quantity_mode = te::StrikeQuantityMode::PremiumBudget;
    policy.option_premium_budget = 10000;
    te::RankResult ranked;
    te::RankOffers(chain, policy, ranked);
    CHECK(ranked.candidates.size() == 3);
    CHECK(ranked.candidates[0].option_quantity == 20);
    CHECK(ranked.candidates[1].option_quantity == 40);
    CHECK(ranked.candidates[2].option_quantity == 100);
    CHECK(ranked.candidates[0].strike == 90 && ranked.candidates[2].strike == 110);
    for (const te::StrikeCandidate& row : ranked.candidates) {
        CHECK(row.option_premium_paid <= 10000 + 1e-6);
        CHECK(row.is_eligible);
        CHECK(row.pnl_ok);
    }

    const te::StrikeOffer sample = chain[0];
    const Oracle hand = PriceByHand(sample, policy, 20);
    CHECK(hand.pnl.is_valid);
    CHECK(hand.hedge.status == te::DiscreteHedgeStatus::Valid);
    CHECK(Near(ranked.candidates[0].dynamic_delta_threshold, hand.hedge.dynamic_delta_threshold, 1e-12));
    CHECK(Near(ranked.candidates[0].initial_residual_delta, hand.initial.residual_delta, 1e-12));
    CHECK(Near(ranked.candidates[0].expected_net_pnl, hand.pnl.expected_net_pnl, 1e-8));
    CHECK(Near(ranked.candidates[0].conservative_expected_pnl, hand.conservative.expected_net_pnl, 1e-8));
    CHECK(Near(ranked.candidates[0].option_premium_paid, hand.premium, 1e-8));
    CHECK(ranked.candidates[0].strike_score &&
          Near(*ranked.candidates[0].strike_score,
               ranked.candidates[0].conservative_expected_pnl / ranked.candidates[0].option_premium_paid, 1e-12));

    te::RankPolicy one = policy;
    one.quantity_mode = te::StrikeQuantityMode::Fixed;
    one.option_quantity = 1;
    te::StrikeOffer single[] = {sample};
    te::RankResult small;
    te::RankResult large;
    te::RankOffers(single, one, small);
    one.option_quantity = 20;
    te::RankOffers(single, one, large);
    CHECK(small.candidates.size() == 1 && large.candidates.size() == 1);
    CHECK(std::abs(large.candidates[0].expected_net_pnl - 20.0 * small.candidates[0].expected_net_pnl) > 1.0);
    CHECK(std::abs(large.candidates[0].initial_residual_delta - 20.0 * small.candidates[0].initial_residual_delta) >
          0.1);
    CHECK(std::abs(large.candidates[0].dynamic_delta_threshold - small.candidates[0].dynamic_delta_threshold) > 0.01);
    const Oracle one_lot = PriceByHand(sample, one, 1);
    CHECK(Near(small.candidates[0].expected_net_pnl, one_lot.pnl.expected_net_pnl, 1e-8));
    CHECK(Near(large.candidates[0].initial_residual_delta, -0.2, 1e-9));
    CHECK(Near(small.candidates[0].initial_residual_delta, 0.04, 1e-9));

    te::RankPolicy fee_policy = one;
    fee_policy.option_quantity = 20;
    te::StrikeOffer charged = sample;
    charged.round_trip_fee_per_contract = 1;
    te::StrikeOffer charged_row[] = {charged};
    te::RankResult with_fee;
    te::RankOffers(charged_row, fee_policy, with_fee);
    CHECK(Near(large.candidates[0].expected_net_pnl - with_fee.candidates[0].expected_net_pnl, 20.0, 1e-6));

    te::StrikeOffer entry = sample;
    entry.entry_fee_per_contract = 10;
    te::StrikeOffer entry_row[] = {entry};
    te::RankResult entry_fixed;
    te::RankOffers(entry_row, fee_policy, entry_fixed);
    CHECK(Near(entry_fixed.candidates[0].expected_net_pnl, large.candidates[0].expected_net_pnl, 1e-8));

    te::RankPolicy budget = policy;
    budget.quantity_mode = te::StrikeQuantityMode::PremiumBudget;
    budget.option_premium_budget = 10000;
    te::StrikeOffer fee_chain[] = {entry};
    te::RankResult fee_budget;
    te::RankOffers(fee_chain, budget, fee_budget);
    CHECK(fee_budget.candidates[0].option_quantity == 19);
    CHECK(19 * 500 + 19 * 10 <= 10000);

    te::StrikeOffer thin = sample;
    thin.ask_quantity = 10;
    te::StrikeOffer thin_row[] = {thin};
    te::RankResult thin_budget;
    te::RankOffers(thin_row, budget, thin_budget);
    CHECK(thin_budget.candidates[0].option_quantity == 10);
    CHECK(thin_budget.candidates[0].sized_within_ask);
}

void TestDeltaStress() {
    const te::DeltaStress stress = te::ResidualDeltaStress(0.4, 50, 100, 0.02);
    CHECK(stress.ok);
    CHECK(Near(stress.residual_delta_monetary, 20, 1e-12));
    CHECK(Near(stress.stress_price_move, 2, 1e-12));
    CHECK(Near(stress.residual_delta_stress_loss, 40, 1e-12));

    te::StrikeCandidate row;
    PassGates(row);
    row.hedge_checked = true;
    row.initial_residual_delta = 0.4;
    row.residual_delta_stress_loss = stress.residual_delta_stress_loss;
    te::StrikeFilter filter;
    filter.max_residual_delta_stress_loss = 30;
    te::ApplyStrikeFilter(row, filter);
    ExpectOnly(row, te::RejectReason::ResidualDeltaStress);

    filter.max_residual_delta_stress_loss = 40;
    te::ApplyStrikeFilter(row, filter);
    CHECK(row.is_eligible);
}

void TestPareto() {
    te::StrikeCandidate rows[4];
    const char* names[] = {"A", "B", "C", "D"};
    const double pnl[] = {100, 80, 120, 70};
    const double premium[] = {500, 600, 800, 300};
    const double stress[] = {20, 30, 25, 10};
    for (int i = 0; i < 4; ++i) {
        rows[i].instrument_id = i + 1;
        rows[i].strike = names[i][0];
        rows[i].conservative_expected_pnl = pnl[i];
        rows[i].option_premium_paid = premium[i];
        rows[i].residual_delta_stress_loss = stress[i];
    }
    CHECK(te::DominatesCandidate(rows[0], rows[1]));
    CHECK(!te::DominatesCandidate(rows[1], rows[0]));
    CHECK(!te::DominatesCandidate(rows[0], rows[2]));
    CHECK(!te::DominatesCandidate(rows[0], rows[3]));
    CHECK(!te::DominatesCandidate(rows[2], rows[1]));
    CHECK(!te::DominatesCandidate(rows[3], rows[1]));
    CHECK(!te::DominatesCandidate(rows[0], rows[0]));
    const int ids[] = {0, 1, 2, 3};
    te::MarkPareto(rows, ids);
    CHECK(rows[0].is_pareto_optimal);
    CHECK(!rows[1].is_pareto_optimal);
    CHECK(rows[2].is_pareto_optimal);
    CHECK(rows[3].is_pareto_optimal);
}

void TestRejections() {
    te::StrikeFilter filter;

    te::StrikeCandidate forecast;
    PassGates(forecast);
    forecast.forecast_ok = false;
    te::ApplyStrikeFilter(forecast, filter);
    ExpectOnly(forecast, te::RejectReason::InvalidForecast);

    te::StrikeCandidate gamma;
    PassGates(gamma);
    gamma.gamma_positive = false;
    te::ApplyStrikeFilter(gamma, filter);
    ExpectOnly(gamma, te::RejectReason::NonPositiveGamma);

    te::StrikeCandidate loss;
    PassGates(loss);
    loss.expected_net_pnl = -50;
    te::FillStrikeScores(loss);
    te::ApplyStrikeFilter(loss, filter);
    ExpectOnly(loss, te::RejectReason::NetPnlBelowMinimum);

    te::StrikeCandidate conservative;
    PassGates(conservative);
    conservative.conservative_expected_pnl = -5;
    te::FillStrikeScores(conservative);
    te::ApplyStrikeFilter(conservative, filter);
    CHECK(conservative.is_eligible);
    CHECK(!conservative.has_positive_conservative_pnl);
    CHECK(!te::HasRejectReason(conservative, te::RejectReason::NegativeConservativePnl));
    filter.reject_non_positive_conservative = true;
    te::ApplyStrikeFilter(conservative, filter);
    ExpectOnly(conservative, te::RejectReason::NegativeConservativePnl);
    filter.reject_non_positive_conservative = false;

    te::StrikeCandidate stale;
    PassGates(stale);
    stale.quotes_fresh = false;
    te::ApplyStrikeFilter(stale, filter);
    ExpectOnly(stale, te::RejectReason::StaleQuotes);

    te::StrikeCandidate aged;
    PassGates(aged);
    aged.quote_age = 100;
    filter.max_quote_age = 10;
    te::ApplyStrikeFilter(aged, filter);
    ExpectOnly(aged, te::RejectReason::QuoteTooOld);
    filter.max_quote_age.reset();

    te::StrikeCandidate thin;
    PassGates(thin);
    thin.entry_liquidity_coverage = 0.5;
    thin.sized_within_ask = true;
    filter.min_entry_coverage = 1;
    te::ApplyStrikeFilter(thin, filter);
    ExpectOnly(thin, te::RejectReason::EntryCoverage);
    filter.min_entry_coverage.reset();

    te::StrikeCandidate stress;
    PassGates(stress);
    stress.hedge_checked = true;
    stress.residual_delta_stress_loss = 40;
    filter.max_residual_delta_stress_loss = 30;
    te::ApplyStrikeFilter(stress, filter);
    ExpectOnly(stress, te::RejectReason::ResidualDeltaStress);
    filter.max_residual_delta_stress_loss.reset();

    te::StrikeCandidate smile;
    PassGates(smile);
    smile.greeks_model = te::DeltaHedgeModel::StickyMoneyness;
    smile.effective_model_ok = false;
    smile.gamma_positive = false;
    te::ApplyStrikeFilter(smile, filter);
    ExpectOnly(smile, te::RejectReason::InvalidEffectiveSmile);

    te::StrikeCandidate standard;
    PassGates(standard);
    standard.greeks_model = te::DeltaHedgeModel::Standard;
    standard.effective_model_ok = true;
    te::ApplyStrikeFilter(standard, filter);
    CHECK(standard.is_eligible);

    te::StrikeCandidate no_break_even;
    PassGates(no_break_even);
    no_break_even.break_even_rv_with_boundary_costs.reset();
    te::FillStrikeScores(no_break_even);
    te::ApplyStrikeFilter(no_break_even, filter);
    ExpectOnly(no_break_even, te::RejectReason::MissingBreakEven);

    te::StrikeCandidate wide;
    PassGates(wide);
    wide.relative_option_spread = 0.2;
    filter.max_relative_spread = 0.05;
    te::ApplyStrikeFilter(wide, filter);
    ExpectOnly(wide, te::RejectReason::SpreadTooWide);
    filter.max_relative_spread.reset();

    te::StrikeOffer bad = Option(100, 2.9, 3.0);
    bad.forecast_valid = false;
    te::RankPolicy policy = Policy();
    te::RankResult kept;
    te::RankOffers(std::span<const te::StrikeOffer>(&bad, 1), policy, kept);
    CHECK(kept.candidates.size() == 1);
    CHECK(!kept.candidates[0].is_eligible);
    CHECK(te::HasRejectReason(kept.candidates[0], te::RejectReason::InvalidForecast));
    CHECK(kept.groups.size() == 1);
    CHECK(kept.groups[0].eligible.empty());
    CHECK(kept.groups[0].by_strike_score.empty());
    CHECK(kept.groups[0].top.empty());

    policy.keep_rejected = false;
    te::RankResult dropped;
    te::RankOffers(std::span<const te::StrikeOffer>(&bad, 1), policy, dropped);
    CHECK(dropped.candidates.empty());
    CHECK(dropped.groups.empty());
}

void TestChain() {
    te::StrikeOffer chain[] = {Option(110, 0.90, 1.00), Option(90, 4.90, 5.00), Option(100, 2.40, 2.50)};
    chain[2].expiration = 80.0 / 365.0;
    chain[2].time_to_expiration = 80.0 / 365.0;
    chain[2].forecast_model = te::VolModel::Ewma;
    te::RankPolicy policy = Policy();
    policy.quantity_mode = te::StrikeQuantityMode::Fixed;
    policy.option_quantity = 20;
    policy.mode = te::RankMode::Working;
    te::RankResult working;
    te::RankOffers(chain, policy, working);
    CHECK(working.candidates.size() == 3);
    CHECK(working.candidates[0].strike == 110);
    CHECK(working.candidates[1].strike == 90);
    CHECK(working.candidates[2].strike == 100);
    CHECK(working.groups.size() == 2);
    CHECK(working.groups[0].pareto.empty());
    CHECK(working.candidates[0].is_eligible && working.candidates[1].is_eligible && working.candidates[2].is_eligible);
    CHECK(working.groups[0].by_strike_score.size() == 2);
    CHECK(working.candidates[working.groups[0].by_strike_score[0]].rank == 1);
    CHECK(working.candidates[working.groups[0].by_strike_score[1]].rank == 2);
    CHECK(working.groups[1].by_strike_score.size() == 1);
    CHECK(working.candidates[working.groups[1].by_strike_score[0]].rank == 1);
    CHECK(!working.candidates[0].is_pareto_optimal);

    policy.mode = te::RankMode::Research;
    te::RankResult research;
    te::RankOffers(chain, policy, research);
    CHECK(!research.groups[0].pareto.empty());
    CHECK(research.candidates[research.groups[0].pareto[0]].is_pareto_optimal);

    const te::StrikeCandidate& priced = working.candidates[0];
    CHECK(priced.total_scenario_count == 5);
    CHECK(priced.positive_scenario_count >= 1);
    CHECK(priced.worst_scenario_pnl <= priced.base_expected_pnl + 1e-8);
    CHECK(Near(priced.base_expected_pnl, priced.expected_net_pnl, 1e-8));
    CHECK(Near(priced.position_vega, 20.0 * 100.0 * 10.0, 1e-9));
    CHECK(priced.vega_pnl_per_vol_point && Near(*priced.vega_pnl_per_vol_point, 200.0, 1e-9));
    CHECK(Near(priced.position_vanna, 200.0, 1e-9));
    CHECK(Near(priced.position_volga, 400.0, 1e-9));
    const std::optional<double> per_point = te::VegaPnlPerVolPoint(priced.position_vega, true);
    CHECK(per_point && Near(*per_point, priced.position_vega, 1e-12));

    te::StrikeOffer smile_chain[] = {Option(100, 2.90, 3.00), Option(100, 2.90, 3.00)};
    smile_chain[0].instrument_id = 11;
    smile_chain[1].instrument_id = 12;
    smile_chain[1].greeks_model = te::DeltaHedgeModel::StickyMoneyness;
    smile_chain[1].smile_ok = false;
    te::RankPolicy smile_policy = Policy();
    smile_policy.mode = te::RankMode::Working;
    te::RankResult smile;
    te::RankOffers(smile_chain, smile_policy, smile);
    CHECK(smile.candidates[0].is_eligible);
    CHECK(smile.candidates[0].greeks_model == te::DeltaHedgeModel::Standard);
    ExpectOnly(smile.candidates[1], te::RejectReason::InvalidEffectiveSmile);
    CHECK(smile.groups.size() == 2);

    te::StrikeOffer expired = Option(100, 2.90, 3.00);
    expired.time_to_expiration = 1.0 / 365.0;
    te::RankResult past;
    te::RankOffers(std::span<const te::StrikeOffer>(&expired, 1), smile_policy, past);
    ExpectOnly(past.candidates[0], te::RejectReason::HorizonPastExpiry);

    te::StrikeOffer same[] = {Option(100, 2.90, 3.00), Option(100, 2.90, 3.00)};
    same[0].instrument_id = 2;
    same[1].instrument_id = 7;
    same[1].forecast_model = te::VolModel::Rolling;
    te::RankResult ties;
    te::RankOffers(same, smile_policy, ties);
    CHECK(ties.groups.size() == 1);
    CHECK(ties.groups[0].by_strike_score.size() == 2);
    CHECK(ties.candidates[ties.groups[0].by_strike_score[0]].instrument_id == 2);
    CHECK(ties.candidates[ties.groups[0].by_strike_score[1]].instrument_id == 7);
}

void TestTieBreak() {
    te::StrikeCandidate rows[2];
    PassGates(rows[0]);
    PassGates(rows[1]);
    rows[0].instrument_id = 5;
    rows[0].option_premium_paid = 1000;
    rows[0].conservative_expected_pnl = 100;
    rows[0].expected_net_pnl = 50;
    rows[1].instrument_id = 1;
    rows[1].option_premium_paid = 500;
    rows[1].conservative_expected_pnl = 50;
    rows[1].expected_net_pnl = 80;
    te::FillStrikeScores(rows[0]);
    te::FillStrikeScores(rows[1]);
    CHECK(Near(*rows[0].strike_score, *rows[1].strike_score, 1e-12));
    int ids[] = {0, 1};
    const std::span<const te::StrikeCandidate> view(rows, 2);
    te::SortCandidateIds(view, te::RankKey::StrikeScore, ids);
    CHECK(ids[0] == 0);

    rows[1].conservative_expected_pnl = 100;
    rows[1].option_premium_paid = 1000;
    rows[1].expected_net_pnl = 50;
    te::FillStrikeScores(rows[1]);
    rows[0].volatility_edge = 0.01;
    rows[1].volatility_edge = 0.05;
    te::SortCandidateIds(view, te::RankKey::StrikeScore, ids);
    CHECK(ids[0] == 1);

    rows[0].expected_net_pnl = 50;
    rows[1].expected_net_pnl = 50;
    rows[0].volatility_edge = 0.05;
    rows[1].volatility_edge = 0.05;
    te::SortCandidateIds(view, te::RankKey::StrikeScore, ids);
    CHECK(ids[0] == 1);
    CHECK(rows[ids[0]].instrument_id == 1);
}

void TestHaircutScore() {
    te::ExpectedPnLInput input;
    input.holding_seconds = kWeek;
    input.option_quantity = 10;
    input.threshold_multiplier = 2;
    input.delta_threshold = 0.5;
    input.forward = 100;
    input.position_gamma = 20;
    input.position_theta = -6000;
    input.gamma_in_futures = 0.4;
    input.option_round_trip = 100;
    input.hedge_cost_per_contract = 2;
    input.hedge_unit_cost = 0.04;
    input.initial_hedge_cost = 10;
    input.estimated_final_hedge_cost = 10;
    input.option_premium = 500;
    input.forecast_rv = 0.40;
    input.forecast_valid = true;
    input.forecast_horizon_seconds = kWeek;
    input.expiry_years = 1;
    input.quotes_fresh = true;
    te::PnLStatus status = te::PnLStatus::InvalidInput;
    const te::PnLFactors factors = te::PrepareExpectedPnL(input, status);
    const double years = kWeek / te::kSecondsPerYear;
    const double integrated = 0.16 * years;
    const std::optional<double> score = te::ConservativeStrikeScore(factors, integrated, 0.40, 0.20, 500);
    te::ExpectedPnLResult conservative;
    const te::ConservativeForecast cut = te::MakeConservativeForecast(0.40, 0.20, years, integrated, true);
    te::EvaluateExpectedPnL(factors, cut.conservative_integrated_variance, cut.conservative_rv, conservative);
    CHECK(score && conservative.is_valid);
    CHECK(Near(*score, conservative.expected_net_pnl / 500.0, 1e-12));
    CHECK(Near(cut.conservative_integrated_variance, integrated * 0.64, 1e-12));
    const std::optional<double> base = te::ConservativeStrikeScore(factors, integrated, 0.40, 0.0, 500);
    te::ExpectedPnLResult full;
    te::FillExpectedPnL(input, full);
    CHECK(base && Near(*base, full.expected_net_pnl / 500.0, 1e-12));
    CHECK(!te::ConservativeStrikeScore(factors, integrated, 0.40, 1.5, 500));
}

}  // namespace

int main() {
    TestOptionSpreadStrikeChoice();
    TestOptionSpreadInputs();
    TestAbsoluteAndReturn();
    TestVolMargin();
    TestConservativeForecast();
    TestCallPut();
    TestLiquidity();
    TestBudget();
    TestDeltaStress();
    TestPareto();
    TestRejections();
    TestChain();
    TestTieBreak();
    TestHaircutScore();
    if (g_failures != 0) {
        std::cerr << g_failures << " check(s) failed\n";
        return 1;
    }
    std::cout << "ok\n";
    return 0;
}
