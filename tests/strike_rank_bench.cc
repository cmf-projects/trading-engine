#include "strategy/gamma_scalping/strike_rank.hpp"

#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <iostream>
#include <new>
#include <vector>

namespace {

std::uint64_t g_allocs = 0;

}  // namespace

__attribute__((noinline)) void* operator new(std::size_t n) {
    ++g_allocs;
    if (void* ptr = std::malloc(n == 0 ? 1 : n)) {
        return ptr;
    }
    throw std::bad_alloc();
}

void* operator new[](std::size_t n) { return operator new(n); }

__attribute__((noinline)) void operator delete(void* ptr) noexcept { std::free(ptr); }

__attribute__((noinline)) void operator delete[](void* ptr) noexcept { std::free(ptr); }

__attribute__((noinline)) void operator delete(void* ptr, std::size_t) noexcept { operator delete(ptr); }

__attribute__((noinline)) void operator delete[](void* ptr, std::size_t) noexcept { operator delete[](ptr); }

int main() {
    constexpr int kRows = 10000;
    constexpr int kPareto = 200;
    std::vector<te::StrikeCandidate> rows(static_cast<std::size_t>(kRows));
    std::vector<int> ids(static_cast<std::size_t>(kRows));
    for (int i = 0; i < kRows; ++i) {
        te::StrikeCandidate& row = rows[static_cast<std::size_t>(i)];
        row.instrument_id = i;
        row.strike = 50.0 + (i % 50);
        row.option_type = i % 2 == 0 ? 1 : -1;
        row.option_quantity = 1;
        row.option_premium_paid = 100.0 + (i % 50);
        row.expected_net_pnl = 40.0 - (i % 17);
        row.conservative_expected_pnl = 20.0 - (i % 13);
        row.forecast_rv = 0.40;
        row.break_even_rv_with_boundary_costs = 0.20 + 0.001 * (i % 10);
        row.holding_seconds = 7.0 * 86400.0;
        row.residual_delta_stress_loss = i % 23;
        row.quotes_present = true;
        row.quotes_fresh = true;
        row.bid_valid = true;
        row.ask_valid = true;
        row.iv_ok = true;
        row.greeks_ok = true;
        row.gamma_positive = true;
        row.forecast_ok = true;
        row.horizon_ok = true;
        row.quantity_ok = true;
        row.pnl_ok = true;
        row.conservative_ok = true;
        row.sized_within_ask = true;
        if (i % 47 == 0) {
            row.forecast_ok = false;
        }
        ids[static_cast<std::size_t>(i)] = i;
        te::FillStrikeScores(row);
    }

    te::StrikeFilter filter;
    const auto filter_start = std::chrono::steady_clock::now();
    g_allocs = 0;
    int eligible = 0;
    for (te::StrikeCandidate& row : rows) {
        te::ApplyStrikeFilter(row, filter);
        if (row.is_eligible) {
            ++eligible;
        }
    }
    const auto filter_stop = std::chrono::steady_clock::now();
    const std::uint64_t filter_allocs = g_allocs;

    g_allocs = 0;
    double score_sink = 0;
    const auto score_start = std::chrono::steady_clock::now();
    for (te::StrikeCandidate& row : rows) {
        te::FillStrikeScores(row);
        if (row.strike_score) {
            score_sink += *row.strike_score;
        }
    }
    const auto score_stop = std::chrono::steady_clock::now();
    const std::uint64_t score_allocs = g_allocs;

    std::vector<int> order;
    order.reserve(static_cast<std::size_t>(kRows));
    for (int i = 0; i < kRows; ++i) {
        if (rows[static_cast<std::size_t>(i)].is_eligible) {
            order.push_back(i);
        }
    }
    std::vector<int> top = order;
    std::vector<int> top10 = order;
    const std::span<const te::StrikeCandidate> view(rows);
    g_allocs = 0;
    const auto sort_start = std::chrono::steady_clock::now();
    te::SortCandidateIds(view, te::RankKey::StrikeScore, order);
    const auto sort_stop = std::chrono::steady_clock::now();
    te::PartialSortCandidateIds(view, te::RankKey::StrikeScore, top, 5);
    const auto top5_stop = std::chrono::steady_clock::now();
    te::PartialSortCandidateIds(view, te::RankKey::StrikeScore, top10, 10);
    const auto top10_stop = std::chrono::steady_clock::now();
    const std::uint64_t sort_allocs = g_allocs;

    std::vector<int> pareto_ids(static_cast<std::size_t>(kPareto));
    for (int i = 0; i < kPareto; ++i) {
        pareto_ids[static_cast<std::size_t>(i)] = i;
    }
    g_allocs = 0;
    const auto pareto_start = std::chrono::steady_clock::now();
    te::MarkPareto(rows, pareto_ids);
    const auto pareto_stop = std::chrono::steady_clock::now();
    const std::uint64_t pareto_allocs = g_allocs;
    int frontier = 0;
    for (const int id : pareto_ids) {
        if (rows[static_cast<std::size_t>(id)].is_pareto_optimal) {
            ++frontier;
        }
    }

    const std::span<const double> horizons = te::DefaultHoldingSeconds();
    const std::span<const double> multipliers = te::DefaultHedgeMultipliers();
    const std::span<const double> haircuts = te::DefaultForecastHaircuts();
    constexpr int kStrikes = 50;
    constexpr int kSizes = 10;
    constexpr int kModels = 3;
    const double sizes[kSizes] = {1, 2, 3, 5, 8, 10, 15, 20, 50, 100};
    if (horizons.size() != 8 || multipliers.size() != 6 || haircuts.size() != 5) {
        std::cerr << "research grid changed\n";
        return 1;
    }

    g_allocs = 0;
    double research_sink = 0;
    std::uint64_t research_n = 0;
    const auto research_start = std::chrono::steady_clock::now();
    for (int strike = 0; strike < kStrikes; ++strike) {
        for (int right = 0; right < 2; ++right) {
            for (const double horizon : horizons) {
                for (const double threshold_multiplier : multipliers) {
                    for (int size = 0; size < kSizes; ++size) {
                        for (int model = 0; model < kModels; ++model) {
                            for (int greeks = 0; greeks < 2; ++greeks) {
                                const double quantity = sizes[size];
                                const double rv = 0.25 + 0.05 * model;
                                te::ExpectedPnLInput input;
                                input.instrument_id = strike + 1000 * right;
                                input.option_type = right == 0 ? 1 : -1;
                                input.greeks_model = greeks == 0 ? te::DeltaHedgeModel::Standard
                                                                 : te::DeltaHedgeModel::StickyMoneyness;
                                input.forecast_model = static_cast<te::VolModel>(model);
                                input.holding_seconds = horizon;
                                input.forecast_horizon_seconds = horizon;
                                input.option_quantity = quantity;
                                input.threshold_multiplier = threshold_multiplier;
                                input.delta_threshold = 0.05 * threshold_multiplier;
                                input.forward = 100;
                                const double gamma_scale = greeks == 0 ? 1.0 : 1.4;
                                input.position_gamma = 0.4 * quantity * gamma_scale;
                                input.position_theta = -8.0 * quantity;
                                input.gamma_in_futures = input.position_gamma / 50.0;
                                input.option_round_trip = 2.0 * quantity;
                                input.hedge_cost_per_contract = 2.5;
                                input.hedge_unit_cost = 0.05;
                                input.initial_hedge_cost = 2.5;
                                input.estimated_final_hedge_cost = 2.5;
                                input.option_premium = 3.0 * quantity * 100.0;
                                input.forecast_rv = rv;
                                input.forecast_valid = true;
                                input.expiry_years = 2;
                                input.quotes_fresh = true;
                                te::PnLStatus status = te::PnLStatus::InvalidInput;
                                const te::PnLFactors factors = te::PrepareExpectedPnL(input, status);
                                const double integrated = rv * rv * (horizon / te::kSecondsPerYear);
                                for (const double haircut : haircuts) {
                                    const std::optional<double> score = te::ConservativeStrikeScore(
                                        factors, integrated, rv, haircut, input.option_premium);
                                    if (score) {
                                        research_sink += *score;
                                        ++research_n;
                                    }
                                }
                            }
                        }
                    }
                }
            }
        }
    }
    const auto research_stop = std::chrono::steady_clock::now();
    const std::uint64_t research_allocs = g_allocs;

    const auto us = [](auto start, auto stop) {
        return std::chrono::duration<double, std::micro>(stop - start).count();
    };
    std::cout << "filter n=" << kRows << " eligible=" << eligible << " us=" << us(filter_start, filter_stop)
              << " allocs=" << filter_allocs << "\nscore us=" << us(score_start, score_stop)
              << " allocs=" << score_allocs << " sink=" << score_sink
              << "\nsort n=" << order.size() << " us=" << us(sort_start, sort_stop)
              << " top5 us=" << us(sort_stop, top5_stop) << " top10 us=" << us(top5_stop, top10_stop)
              << " allocs=" << sort_allocs << "\npareto n=" << kPareto << " frontier=" << frontier
              << " us=" << us(pareto_start, pareto_stop) << " allocs=" << pareto_allocs
              << "\nresearch 1440000 us=" << us(research_start, research_stop) << " allocs=" << research_allocs
              << " n=" << research_n << " sink=" << research_sink << "\n";
    if (filter_allocs != 0 || score_allocs != 0 || sort_allocs != 0 || pareto_allocs != 0 || research_allocs != 0 ||
        research_n != 1440000 || order.empty() || frontier <= 0) {
        return 1;
    }
    return 0;
}
