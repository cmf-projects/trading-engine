#pragma once

#include <array>
#include <string>

namespace te::dump_files {

inline constexpr char config[] = "config.toml";
inline constexpr char index[] = "strategies.tsv";
inline constexpr char summary[] = "summary.txt";
inline constexpr char model[] = "model.toml";

inline std::string Trades(const std::string& mode) {
    return "trades_" + (mode.empty() ? "train" : mode) + ".tsv";
}

inline constexpr char svi[] = "svi_fits.tsv";
inline constexpr char risk[] = "hedge_risk.tsv";
inline constexpr char gamma[] = "gamma_scores.tsv";
inline constexpr char spreads[] = "option_spread_estimates.tsv";
inline constexpr char exit[] = "gamma_exit.tsv";
inline constexpr char portfolio[] = "portfolio_decisions.tsv";
inline constexpr char portfolio_orders[] = "portfolio_orders.tsv";
inline constexpr std::array diagnostics{svi, risk, gamma, spreads, exit, portfolio, portfolio_orders};
inline constexpr char estimator_dir[] = "estimator";
inline constexpr std::array estimator{
    "manifest.json", "instruments.tsv", "observations.tsv", "forecasts.tsv", "scores.tsv",
    "members.tsv", "metrics_by_option.tsv", "metrics_by_future.tsv",
};

} // namespace te::dump_files
