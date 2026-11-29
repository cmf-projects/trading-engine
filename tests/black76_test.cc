#include "strategy/gamma_scalping/black76.hpp"

#include <cmath>
#include <iostream>
#include <optional>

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

void TestPutCallParity() {
    const te::Black76 spec{.forward = 100, .strike = 110, .vol = 0.25, .expiry = 0.75, .discount = 0.97};
    const auto call = te::PriceGreeks(te::OptionRight::Call, spec);
    const auto put = te::PriceGreeks(te::OptionRight::Put, spec);
    const double parity = spec.discount * (spec.forward - spec.strike);
    CHECK(Near(call.price - put.price, parity, 1e-10));
}

void TestImpliedVolRoundTrip() {
    const double rate = 0.03;
    const double expiry = 0.5;
    const te::Black76 spec{
        .forward = 80,
        .strike = 90,
        .vol = 0.32,
        .expiry = expiry,
        .discount = std::exp(-rate * expiry),
    };
    for (const te::OptionRight right : {te::OptionRight::Call, te::OptionRight::Put}) {
        const double price = te::PriceGreeks(right, spec).price;
        const std::optional<double> vol =
            te::ImpliedVol(right, spec.forward, spec.strike, spec.expiry, price, spec.discount);
        CHECK(vol.has_value());
        if (vol) {
            CHECK(Near(*vol, spec.vol, 1e-8));
        }
    }
}

void TestGreeksMatchBumps() {
    const double rate = 0.02;
    const double expiry = 1;
    te::Black76 spec{
        .forward = 100,
        .strike = 100,
        .vol = 0.2,
        .expiry = expiry,
        .discount = std::exp(-rate * expiry),
    };
    const auto g = te::PriceGreeks(te::OptionRight::Call, spec);

    const double dF = 1e-4;
    te::Black76 up = spec;
    te::Black76 dn = spec;
    up.forward += dF;
    dn.forward -= dF;
    const double p_up = te::PriceGreeks(te::OptionRight::Call, up).price;
    const double p_dn = te::PriceGreeks(te::OptionRight::Call, dn).price;
    CHECK(Near((p_up - p_dn) / (2 * dF), g.delta, 1e-6));
    const double d_up = te::PriceGreeks(te::OptionRight::Call, up).delta;
    const double d_dn = te::PriceGreeks(te::OptionRight::Call, dn).delta;
    CHECK(Near((d_up - d_dn) / (2 * dF), g.gamma, 1e-6));

    const double dS = 1e-5;
    up = spec;
    dn = spec;
    up.vol += dS;
    dn.vol -= dS;
    CHECK(Near((te::PriceGreeks(te::OptionRight::Call, up).price -
                te::PriceGreeks(te::OptionRight::Call, dn).price) /
                   (2 * dS),
               g.vega, 1e-6));
    CHECK(Near((te::PriceGreeks(te::OptionRight::Call, up).delta -
                te::PriceGreeks(te::OptionRight::Call, dn).delta) /
                   (2 * dS),
               g.vanna, 1e-5));
    CHECK(Near((te::PriceGreeks(te::OptionRight::Call, up).vega -
                te::PriceGreeks(te::OptionRight::Call, dn).vega) /
                   (2 * dS),
               g.volga, 1e-4));

    const double dT = 1e-5;
    up = spec;
    dn = spec;
    up.expiry += dT;
    dn.expiry -= dT;
    up.discount = std::exp(-rate * up.expiry);
    dn.discount = std::exp(-rate * dn.expiry);
    const double theta = (te::PriceGreeks(te::OptionRight::Call, dn).price -
                          te::PriceGreeks(te::OptionRight::Call, up).price) /
                         (2 * dT);
    CHECK(Near(theta, g.theta, 1e-4));
}

void TestRejectsBelowIntrinsic() {
    const auto vol = te::ImpliedVol(te::OptionRight::Call, 100, 90, 1, 1.0, 1);
    CHECK(!vol.has_value());
}

}  // namespace

int main() {
    TestPutCallParity();
    TestImpliedVolRoundTrip();
    TestGreeksMatchBumps();
    TestRejectsBelowIntrinsic();
    if (g_failures != 0) {
        std::cerr << g_failures << " check(s) failed\n";
        return 1;
    }
    std::cout << "ok\n";
    return 0;
}
