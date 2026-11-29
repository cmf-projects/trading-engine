#include "strategy/gamma_scalping/filter.hpp"

#include <cmath>
#include <iostream>
#include <limits>

namespace {

int g_failures = 0;

void Check(bool cond, const char* expr, int line) {
    if (!cond) {
        std::cerr << "FAIL " << line << ": " << expr << "\n";
        ++g_failures;
    }
}

#define CHECK(cond) Check(static_cast<bool>(cond), #cond, __LINE__)

bool Near(double got, double want, double tol) {
    return std::abs(got - want) <= tol;
}

void TestWideTickBarelyMoves() {
    te::VolFilter filter;
    filter.level = 0.20;
    CHECK(UpdateVol(filter, 0.23, 0.10));
    CHECK(Near(filter.level, 0.20047, 1e-4));
}

void TestTightTickFollows() {
    te::VolFilter filter;
    filter.level = 0.20;
    CHECK(UpdateVol(filter, 0.23, 0.10));
    CHECK(UpdateVol(filter, 0.212, 0.004));
    CHECK(Near(filter.level, 0.2114, 1e-3));
}

void TestZeroWidthTakesTheMid() {
    te::VolFilter filter;
    filter.level = 0.20;
    filter.process_var = 1e-4;
    CHECK(UpdateVol(filter, 0.25, 0.0));
    CHECK(Near(filter.level, 0.25, 1e-15));
    CHECK(Near(filter.variance, 0.0, 1e-15));
}

void TestBadObservationLeavesLevel() {
    te::VolFilter filter;
    filter.level = 0.20;
    const double nan = std::numeric_limits<double>::quiet_NaN();
    CHECK(!UpdateVol(filter, nan, 0.01));
    CHECK(!UpdateVol(filter, 0.21, -0.01));
    CHECK(Near(filter.level, 0.20, 1e-15));
}

}  // namespace

int main() {
    TestWideTickBarelyMoves();
    TestTightTickFollows();
    TestZeroWidthTakesTheMid();
    TestBadObservationLeavesLevel();
    if (g_failures != 0) {
        std::cerr << g_failures << " check(s) failed\n";
        return 1;
    }
    std::cout << "ok\n";
    return 0;
}
