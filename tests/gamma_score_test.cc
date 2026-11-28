#include "strategy/black76.hpp"
#include "strategy/gamma_score.hpp"
#include "strategy/smile.hpp"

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

void TestBasicScores() {
    te::StrikeAnalytics row;
    row.gamma = 0.015;
    row.gamma_effective = 0.018;
    CHECK(te::FillGammaScores(row, 100, -6, 1e-8, true));
    CHECK(row.gamma_score && Near(*row.gamma_score, 25, 1e-12));
    CHECK(row.gamma_effective_score && Near(*row.gamma_effective_score, 30, 1e-12));
}

void TestRanking() {
    te::StrikeAnalytics rows[3];
    const double strikes[] = {90, 100, 110};
    const double gamma[] = {0.015, 0.025, 0.018};
    const double effective[] = {0.018, 0.028, 0.012};
    const double theta[] = {-6, -8, -5};
    const double classic[] = {25, 31.25, 36};
    const double eff[] = {30, 35, 24};
    for (int i = 0; i < 3; ++i) {
        rows[i].strike = strikes[i];
        rows[i].gamma = gamma[i];
        rows[i].gamma_effective = effective[i];
        CHECK(te::FillGammaScores(rows[i], 100, theta[i], 1e-8, true));
        CHECK(Near(*rows[i].gamma_score, classic[i], 1e-12));
        CHECK(Near(*rows[i].gamma_effective_score, eff[i], 1e-12));
    }
    const std::vector<double> by_classic = te::RankLongGamma(rows, te::GammaRankKind::Classic);
    const std::vector<double> by_effective = te::RankLongGamma(rows, te::GammaRankKind::Effective);
    CHECK(by_classic.size() == 3 && by_classic[0] == 110 && by_classic[1] == 100 && by_classic[2] == 90);
    CHECK(by_effective.size() == 3 && by_effective[0] == 100 && by_effective[1] == 90 &&
          by_effective[2] == 110);
}

void TestBlack76Identity() {
    const double vols[] = {0.10, 0.20, 0.25, 0.30, 0.40, 0.50};
    const double want[] = {200, 50, 32, 22.222222, 12.5, 8};
    for (int i = 0; i < 6; ++i) {
        const te::Black76 spec{.forward = 100, .strike = 100, .vol = vols[i], .expiry = 0.5, .discount = 1};
        const te::Black76Greeks g = te::PriceGreeks(te::OptionRight::Call, spec);
        te::StrikeAnalytics row;
        row.gamma = g.gamma;
        row.gamma_effective = g.gamma;
        CHECK(te::FillGammaScores(row, spec.forward, g.theta, 1e-12, true));
        CHECK(row.gamma_score && Near(*row.gamma_score, want[i], 1e-6));
        CHECK(row.gamma_effective_score && Near(*row.gamma_effective_score, *row.gamma_score, 1e-12));
    }

    const std::vector<double> strikes = {80, 90, 100, 110, 120};
    const std::vector<double> iv(5, 0.20);
    te::CubicSplineSmile smile;
    te::SmileFit fit;
    fit.forward = 100;
    fit.expiry = 0.5;
    fit.strikes = strikes;
    fit.iv = iv;
    CHECK(smile.fit(fit));
    const std::optional<te::Black76Greeks> on_smile =
        te::GreeksOnSmile(te::OptionRight::Call, 100, 100, 0.5, 1, smile);
    CHECK(on_smile);
    te::StrikeAnalytics flat;
    flat.gamma = on_smile->gamma;
    flat.gamma_effective = on_smile->gamma_effective;
    CHECK(te::FillGammaScores(flat, 100, on_smile->theta, 1e-12, true));
    CHECK(flat.gamma_score && flat.gamma_effective_score);
    CHECK(Near(*flat.gamma_score, *flat.gamma_effective_score, 1e-9));
    CHECK(Near(*flat.gamma_score, 2.0 / (0.20 * 0.20), 1e-6));
}

void TestBreakEven() {
    te::StrikeAnalytics row;
    row.gamma = 0.015;
    row.gamma_effective = 0.018;
    CHECK(te::FillGammaScores(row, 100, -6, 1e-8, true));
    CHECK(row.break_even_rv && Near(*row.break_even_rv, 0.2828427125, 1e-9));
    CHECK(row.break_even_rv_effective && Near(*row.break_even_rv_effective, 0.2581988897, 1e-9));
    const double direct = std::sqrt(-2.0 * -6.0 / (0.015 * 100.0 * 100.0));
    CHECK(Near(*row.break_even_rv, direct, 1e-12));
    CHECK(Near(*row.break_even_rv, std::sqrt(2.0 / *row.gamma_score), 1e-12));

    te::StrikeAnalytics rows[3];
    const double strikes[] = {90, 100, 110};
    const double gamma[] = {0.015, 0.025, 0.018};
    const double effective[] = {0.018, 0.028, 0.012};
    const double theta[] = {-6, -8, -5};
    const double classic_rv[] = {0.2828427125, 0.2529822128, 0.2357022604};
    const double effective_rv[] = {0.2581988897, 0.2390457219, 0.2886751346};
    for (int i = 0; i < 3; ++i) {
        rows[i].strike = strikes[i];
        rows[i].gamma = gamma[i];
        rows[i].gamma_effective = effective[i];
        CHECK(te::FillGammaScores(rows[i], 100, theta[i], 1e-8, true));
        CHECK(Near(*rows[i].break_even_rv, classic_rv[i], 1e-9));
        CHECK(Near(*rows[i].break_even_rv_effective, effective_rv[i], 1e-9));
    }
    const std::vector<double> by_classic = te::RankBreakEven(rows, te::GammaRankKind::Classic);
    const std::vector<double> by_effective = te::RankBreakEven(rows, te::GammaRankKind::Effective);
    CHECK(by_classic.size() == 3 && by_classic[0] == 110 && by_classic[1] == 100 && by_classic[2] == 90);
    CHECK(by_effective.size() == 3 && by_effective[0] == 100 && by_effective[1] == 90 &&
          by_effective[2] == 110);
    const std::vector<double> by_score = te::RankLongGamma(rows, te::GammaRankKind::Classic);
    CHECK(by_score == by_classic);

    const double vols[] = {0.10, 0.20, 0.25, 0.30, 0.40, 0.50};
    for (const double vol : vols) {
        const te::Black76 spec{.forward = 100, .strike = 100, .vol = vol, .expiry = 0.5, .discount = 1};
        const te::Black76Greeks g = te::PriceGreeks(te::OptionRight::Call, spec);
        te::StrikeAnalytics priced;
        priced.gamma = g.gamma;
        priced.gamma_effective = g.gamma;
        CHECK(te::FillGammaScores(priced, spec.forward, g.theta, 1e-12, true));
        CHECK(priced.break_even_rv && Near(*priced.break_even_rv, vol, 1e-6));
        CHECK(priced.break_even_rv_effective &&
              Near(*priced.break_even_rv_effective, *priced.break_even_rv, 1e-12));
    }

    te::StrikeAnalytics bad;
    bad.gamma = 0;
    bad.gamma_effective = 0.018;
    CHECK(te::FillGammaScores(bad, 100, -6, 1e-8, true));
    CHECK(bad.gamma_score && *bad.gamma_score == 0.0);
    CHECK(!bad.break_even_rv);
    bad.gamma = -0.015;
    bad.gamma_effective = -0.01;
    CHECK(te::FillGammaScores(bad, 100, -6, 1e-8, true));
    CHECK(bad.gamma_score && *bad.gamma_score < 0.0);
    CHECK(!bad.break_even_rv);
    CHECK(!bad.break_even_rv_effective);
    bad.gamma = 0.015;
    bad.gamma_effective = -0.01;
    CHECK(te::FillGammaScores(bad, 100, -6, 1e-8, true));
    CHECK(bad.break_even_rv && !bad.break_even_rv_effective);
    CHECK(te::FillGammaScores(bad, 100, -6, 1e-8, false));
    CHECK(bad.break_even_rv && !bad.break_even_rv_effective);
    CHECK(!te::FillGammaScores(bad, 100, 0, 1e-8, true));
    CHECK(!bad.break_even_rv);
    CHECK(!te::FillGammaScores(bad, 100, 4, 1e-8, true));
    CHECK(!te::FillGammaScores(bad, 100, std::numeric_limits<double>::infinity(), 1e-8, true));
}

void TestRejectedAndTies() {
    te::StrikeAnalytics row;
    row.gamma = 0.015;
    row.gamma_effective = -0.01;
    CHECK(!te::FillGammaScores(row, 100, 0, 1e-8, true));
    CHECK(!row.gamma_score);
    CHECK(!te::FillGammaScores(row, 100, -1e-12, 1e-8, true));
    CHECK(!te::FillGammaScores(row, 100, 6, 1e-8, true));
    CHECK(!te::FillGammaScores(row, 0, -6, 1e-8, true));
    CHECK(!te::FillGammaScores(row, 100, std::numeric_limits<double>::quiet_NaN(), 1e-8, true));
    row.gamma = std::numeric_limits<double>::infinity();
    CHECK(!te::FillGammaScores(row, 100, -6, 1e-8, true));

    row.gamma = 0.015;
    row.gamma_effective = -0.01;
    CHECK(te::FillGammaScores(row, 100, -6, 1e-8, true));
    CHECK(row.gamma_effective_score && *row.gamma_effective_score < 0.0);
    const double kept_classic = *row.gamma_score;
    const double kept_effective = *row.gamma_effective_score;
    CHECK(te::FillGammaScores(row, 100, -6, 1e-8, false));
    CHECK(row.gamma_score && !row.gamma_effective_score);

    te::StrikeAnalytics scaled = row;
    scaled.gamma_effective = -0.01;
    scaled.gamma = 0.015 * 10;
    scaled.gamma_effective = -0.01 * 10;
    CHECK(te::FillGammaScores(scaled, 100, -6 * 10, 1e-8, true));
    CHECK(Near(*scaled.gamma_score, kept_classic, 1e-12));
    CHECK(Near(*scaled.gamma_effective_score, kept_effective, 1e-12));

    te::StrikeAnalytics tied[3];
    tied[0].strike = 90;
    tied[1].strike = 100;
    tied[2].strike = 110;
    for (te::StrikeAnalytics& item : tied) {
        item.gamma = 0.02;
        item.gamma_effective = 0.02;
        CHECK(te::FillGammaScores(item, 100, -5, 1e-8, true));
    }
    tied[2].gamma = -0.01;
    tied[2].gamma_score = -4;
    const std::vector<double> order = te::RankLongGamma(tied, te::GammaRankKind::Classic);
    CHECK(order.size() == 2 && order[0] == 90 && order[1] == 100);
    const std::vector<double> effective = te::RankLongGamma(tied, te::GammaRankKind::Effective);
    CHECK(effective.size() == 3);
}

}  // namespace

int main() {
    TestBasicScores();
    TestRanking();
    TestBlack76Identity();
    TestBreakEven();
    TestRejectedAndTies();
    if (g_failures != 0) {
        std::cerr << g_failures << " check(s) failed\n";
        return 1;
    }
    std::cout << "ok\n";
    return 0;
}
