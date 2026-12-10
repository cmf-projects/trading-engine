#include "strategy/gamma_scalping/smile_dynamics.hpp"
#include <filesystem>
#include <fstream>
#include <iostream>
#include <unistd.h>

namespace {
int failures = 0;
#define CHECK(x)                                                                                                  \
    do {                                                                                                          \
        if (!(x)) {                                                                                               \
            std::cerr << "failed line " << __LINE__ << " " << #x << "\n";                                         \
            ++failures;                                                                                           \
        }                                                                                                         \
    } while (false)
constexpr int date = 20260612;
const te::RawSvi base{0.026, 0.074, -0.45, 0.03, 0.15};
struct Stream {
    std::uint64_t now = 100;
    double f = 100, t = .5;
    te::RawSvi shape = base;
    std::vector<double> strikes, iv, var, cov;
    std::vector<std::uint64_t> stamps;
    Stream() {
        for (int i = 0; i < 17; ++i) {
            strikes.push_back(85 + i * 2);
        }
        iv.resize(strikes.size());
        var.assign(iv.size(), 1e-7);
        stamps.resize(iv.size());
        sample();
    }
    void sample() {
        for (std::size_t i = 0; i < iv.size(); ++i) {
            iv[i] = shape.impliedVolatility(std::log(strikes[i] / f), t);
        }
        std::fill(stamps.begin(), stamps.end(), now);
    }
    te::SmileFit fit() const { return {f, t, strikes, iv, cov, var}; }
    void tick(te::SmileDynamicsModel& m, int id = date) const { m.Observe(id, now, &shape, fit(), stamps); }
    void advance(double a, double b, bool noise = false) {
        const double old = f, old_t = t, r = now % 2 ? .0007 : -.0009;
        f *= std::exp(r);
        t -= 0.000001;
        ++now;
        sample();
        for (std::size_t i = 0; i < iv.size(); ++i) {
            const double k = std::log(strikes[i] / old);
            iv[i] = shape.impliedVolatility(k - a * r, old_t) + b * r + (noise ? 1e-5 * std::sin(i + now) : 0);
        }
    }
};
te::SmileSettings Settings() {
    te::SmileSettings s;
    s.approximation = "svi";
    s.greeks_mode = "effective";
    s.dynamics.mode = "train";
    return s;
}
void Numerics() {
    Stream s;
    te::RawSviSmile smile;
    CHECK(smile.fit(s.fit()));
    for (const auto right : {te::OptionRight::Call, te::OptionRight::Put}) {
        for (auto [a, b] : {std::pair{0., 0.}, {1., 0.}, {.65, -.22}}) {
            const double k = std::log(105. / 100);
            auto g = te::GreeksOnSmile(right, 100, 105, s.t, .97, smile, a, b);
            CHECK(g);
            if (!g) {
                continue;
            }
            auto vol = [&](double f) {
                const double r = std::log(f / 100);
                return *smile.iv(k - a * r) + b * r;
            };
            auto price = [&](double f) { return te::PriceGreeks(right, {f, 105, vol(f), s.t, .97}).price; };
            const double h = .005;
            CHECK(std::abs(g->div_df - (vol(100 + h) - vol(100 - h)) / (2 * h)) < 1e-8);
            CHECK(std::abs(g->d2iv_df2 - (vol(100 + h) + vol(100 - h) - 2 * vol(100)) / (h * h)) < 1e-8);
            CHECK(std::abs(g->delta_effective - (price(100 + h) - price(100 - h)) / (2 * h)) < 1e-7);
            CHECK(std::abs(g->gamma_effective - (price(100 + h) + price(100 - h) - 2 * price(100)) / (h * h)) <
                  1e-7);
            auto standard = te::PriceGreeks(right, {100, 105, vol(100), s.t, .97});
            CHECK(g->theta == standard.theta && g->vega == standard.vega && g->vanna == standard.vanna &&
                  g->volga == standard.volga);
            if (a == 0) {
                CHECK(g->gamma_effective == standard.gamma && g->delta_effective == standard.delta);
            }
            if (a == 1) {
                CHECK(g->delta_effective == te::GreeksOnSmile(right, 100, 105, s.t, .97, smile)->delta_effective);
            }
        }
    }
}
void Learning() {
    auto cfg = Settings();
    cfg.dynamics.model_path =
        (std::filesystem::temp_directory_path() / ("smile-dynamics-" + std::to_string(getpid()) + ".json"))
            .string();
    te::SmileDynamicsModel m;
    m.Initialize(cfg);
    Stream s;
    te::RawSviSmile fit;
    CHECK(fit.fit(s.fit()));
    te::Black76 spec{100, 100, .2, .5, 1};
    CHECK(m.Greeks(date, te::OptionRight::Put, spec, &fit).fallback == "untrained");
    CHECK(m.Greeks(date, te::OptionRight::Put, spec, nullptr).mode == "market");
    s.tick(m);
    s.tick(m);
    CHECK(m.slices().at(date).last.status == "duplicate_time");
    ++s.now;
    s.sample();
    s.tick(m);
    CHECK(m.slices().at(date).last.status == "small_move");
    s.advance(.67, -.21);
    s.tick(m);
    const auto& slice = m.slices().at(date);
    CHECK(slice.last.prediction_rmse == slice.last.strike_rmse); // first forecast preceded the update
    for (int i = 0; i < 700; ++i) {
        s.advance(.67, -.21, true);
        s.tick(m);
    }
    CHECK(slice.state.trained && std::abs(slice.state.coefficients[0] - .67) < .01 &&
          std::abs(slice.state.coefficients[1] + .21) < .01);
    CHECK(m.Greeks(date, te::OptionRight::Put, spec, &fit).mode == "effective");
    s.tick(m, date + 1);
    CHECK(m.slices().at(date + 1).state.observations == 0);
    auto count = slice.state.observations;
    s.advance(.67, -.21);
    std::fill(s.stamps.begin(), s.stamps.end(), s.now - 1);
    s.tick(m);
    CHECK(slice.state.observations == count && slice.last.status == "too_few_new_quotes");
    ++s.now;
    m.Observe(date, s.now, nullptr, s.fit(), s.stamps);
    CHECK(!slice.previous && slice.state.observations == count);
    s.tick(m);
    // Full covariance including nonzero off-diagonals.
    std::size_t n = s.iv.size();
    s.cov.assign(n * n, 1e-8);
    for (std::size_t i = 0; i < n; ++i) {
        s.cov[i * n + i] = 2e-7;
    }
    for (int i = 0; i < 500; ++i) {
        s.advance(-.3, .1, true);
        s.tick(m);
    }
    CHECK(std::abs(slice.state.coefficients[0] + .3) < .02 && std::abs(slice.state.coefficients[1] - .1) < .02);
    m.Save();
    cfg.dynamics.mode = "frozen";
    te::SmileDynamicsModel frozen;
    frozen.Initialize(cfg);
    auto& loaded = frozen.slices().at(date);
    CHECK(!loaded.previous && loaded.state.coefficients == slice.state.coefficients &&
          loaded.state.covariance == slice.state.covariance);
    s.tick(frozen);
    s.advance(.3, .3);
    s.tick(frozen);
    CHECK(loaded.last.status == "frozen" && loaded.last.scored == n &&
          loaded.state.observations == slice.state.observations &&
          loaded.state.coefficients == slice.state.coefficients);
    cfg.dynamics.mode = "adaptive";
    te::SmileDynamicsModel adaptive;
    adaptive.Initialize(cfg);
    s.tick(adaptive);
    s.advance(.3, .3);
    s.tick(adaptive);
    CHECK(adaptive.slices().at(date).state.observations == slice.state.observations + static_cast<int>(n));
    {
        std::ofstream legacy(cfg.dynamics.model_path, std::ios::trunc);
        legacy << R"({"version":1,"model":"raw_svi_iv_rls","variance_roll":"fixed_total_variance"})";
    }
    cfg.dynamics.mode = "frozen";
    bool rejected_legacy = false;
    try {
        frozen.Initialize(cfg);
    } catch (const std::runtime_error& e) {
        rejected_legacy = std::string_view(e.what()).find("retrain") != std::string_view::npos;
    }
    CHECK(rejected_legacy);
    std::filesystem::remove(cfg.dynamics.model_path);
    cfg.dynamics.mode = "disabled";
    cfg.greeks_mode = "market";
    m.Initialize(cfg);
    s.tick(m);
    CHECK(m.slices().empty());
}
void Degenerate() {
    auto cfg = Settings();
    Stream s;
    te::SmileDynamicsModel m;
    m.Initialize(cfg);
    s.shape = {.02, 0, 0, 0, .1};
    s.sample();
    s.tick(m);
    s.advance(1, 0);
    s.tick(m);
    CHECK(m.slices().at(date).last.status == "ill_conditioned");
    s.shape = base;
    s.sample();
    m.Initialize(cfg);
    s.tick(m);
    // Changing T alone at each new anchor must not create alpha or beta.
    for (int i = 0; i < 40; ++i) {
        s.advance(0, 0);
        s.tick(m);
    }
    CHECK(m.slices().at(date).state.coefficients.norm() < 1e-10);
    s.advance(0, 0);
    s.cov.assign(s.iv.size() * s.iv.size(), -1);
    s.tick(m);
    CHECK(m.slices().at(date).last.status == "invalid_covariance");
}
} // namespace
int main() {
    Numerics();
    Learning();
    Degenerate();
    return failures ? 1 : 0;
}
