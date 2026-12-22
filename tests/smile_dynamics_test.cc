#include "strategy/gamma_scalping/smile_dynamics.hpp"
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>

namespace {
namespace fs = std::filesystem;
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
te::SmileSettings Settings(const fs::path& path) {
    te::SmileSettings s;
    s.approximation = "svi";
    s.greeks_mode = "effective";
    s.dynamics.mode = "train";
    s.dynamics.model_path = path.string();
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
te::DynamicsState Learning(const fs::path& path) {
    auto cfg = Settings(path);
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
    const auto trained = slice.state;
    cfg.dynamics.mode = "disabled";
    cfg.greeks_mode = "market";
    m.Initialize(cfg);
    CHECK(m.slices().empty());
    s.tick(m);
    CHECK(m.slices().empty());
    return trained;
}
std::string Contents(const fs::path& path) {
    std::ifstream file(path, std::ios::binary);
    CHECK(file);
    return {std::istreambuf_iterator<char>(file), {}};
}
bool RejectsCheckpoint(const te::SmileSettings& cfg) {
    te::SmileDynamicsModel model;
    try {
        model.Initialize(cfg);
    } catch (const std::runtime_error& e) {
        CHECK(std::string_view(e.what()).find("retrain") != std::string_view::npos);
        return true;
    }
    return false;
}
void CheckState(const te::DynamicsState& actual, const te::DynamicsState& expected) {
    CHECK(actual.coefficients == expected.coefficients);
    CHECK(actual.covariance == expected.covariance);
    CHECK(actual.observations == expected.observations && actual.trained == expected.trained);
}
void CheckRestored(const te::DynamicsSlice& slice, const te::DynamicsState& expected) {
    CheckState(slice.state, expected);
    CHECK(!slice.previous && slice.last.status == "initial" && !slice.last.scored && !slice.last.skipped);
}
void CheckTicks(te::SmileDynamicsModel& model, const te::DynamicsState& initial, bool learns) {
    Stream s;
    s.tick(model);
    const auto& slice = model.slices().at(date);
    CheckState(slice.state, initial);
    CHECK(slice.previous && slice.previous->time == s.now && slice.last.status == "initial");
    s.advance(.3, .3);
    s.tick(model);
    CHECK(slice.previous && slice.previous->time == s.now && slice.previous->forward == s.f);
    CHECK(slice.last.status == (learns ? "updated" : "frozen"));
    CHECK(slice.last.scored == s.iv.size() && std::isfinite(slice.last.prediction_rmse));
    if (learns) {
        CHECK(slice.state.observations == initial.observations + static_cast<int>(s.iv.size()));
        CHECK(slice.state.trained == initial.trained); // one batch is below min_observations
        CHECK(slice.state.coefficients != initial.coefficients);
        CHECK(slice.state.covariance != initial.covariance);
    } else {
        CheckState(slice.state, initial);
    }
}
void Modes(const fs::path& dir) {
    const auto seed = dir / "seed.json";
    const auto trained = Learning(seed);
    CHECK(trained.trained);
    // Make even a rewrite with identical parameters visible in the byte comparison.
    std::ofstream(seed, std::ios::app) << '\n';
    const auto input = Contents(seed);
    CHECK(input.ends_with('\n'));
    for (const std::string mode : {"disabled", "train", "frozen", "adaptive"}) {
        const auto path = dir / (mode + ".json");
        auto cfg = Settings(path);
        cfg.dynamics.mode = mode;
        if (mode == "disabled") {
            cfg.greeks_mode = "market";
        }
        const bool loads = mode == "frozen" || mode == "adaptive";
        const bool learns = mode == "train" || mode == "adaptive";
        CHECK(RejectsCheckpoint(cfg) == loads); // missing file
        fs::copy_file(seed, path);
        te::SmileDynamicsModel model;
        model.Initialize(cfg);
        if (loads) {
            CheckRestored(model.slices().at(date), trained);
        } else {
            CHECK(model.slices().empty());
        }
        if (mode == "disabled") {
            Stream s;
            s.tick(model);
            s.advance(.3, .3);
            s.tick(model);
            CHECK(model.slices().empty());
        } else {
            te::DynamicsState prior;
            prior.covariance *= cfg.dynamics.prior_variance;
            CheckTicks(model, loads ? trained : prior, learns);
        }
        CHECK(Contents(path) == input);
        model.Save();
        CHECK((Contents(path) != input) == learns);
        cfg.dynamics.mode = "frozen";
        te::SmileDynamicsModel restored;
        restored.Initialize(cfg);
        CheckRestored(restored.slices().at(date), learns ? model.slices().at(date).state : trained);
    }
    auto cfg = Settings(dir / "legacy.json");
    cfg.dynamics.mode = "frozen";
    std::ofstream(cfg.dynamics.model_path)
        << R"({"version":1,"model":"raw_svi_iv_rls","variance_roll":"fixed_total_variance"})";
    CHECK(RejectsCheckpoint(cfg));
}
void LaggedQuotes(const fs::path& path) {
    auto cfg = Settings(path);
    constexpr std::uint64_t ms = 1'000'000;
    cfg.dynamics.max_gap_ns = 60 * ms;
    cfg.svi_max_quote_age_ns = 100 * ms;
    te::SmileDynamicsModel model;
    model.Initialize(cfg, 60 * ms);
    Stream s;
    s.now = 1'000 * ms;
    s.sample();
    const auto tick = [&] {
        std::fill(s.stamps.begin(), s.stamps.end(), s.now - 60 * ms);
        s.tick(model);
    };
    tick();
    const auto& slice = model.slices().at(date);
    for (int i = 1; i <= 100; ++i) {
        s.advance(.67, -.21, true);
        s.now = (1'000 + i * 50) * ms;
        tick();
        CHECK(slice.last.status == "updated");
    }
    CHECK(slice.state.observations == 1700);

    // A new decision alone cannot refresh a strike. Reject repeated, older,
    // future and expired observations, even with a moving forward.
    const auto anchor = s.now;
    s.advance(.67, -.21);
    s.now = anchor + 50 * ms;
    std::fill(s.stamps.begin(), s.stamps.end(), anchor - 60 * ms);
    s.stamps[0] = anchor - 61 * ms;
    s.stamps[1] = s.now + ms;
    s.stamps[2] = anchor - 55 * ms;
    s.tick(model);
    CHECK(slice.last.status == "too_few_new_quotes" && slice.state.observations == 1700);

    // Only these three strikes advanced, all before the previous decision.
    for (int i = 3; i < 6; ++i) s.stamps[i] = s.now - 60 * ms;
    s.tick(model);
    CHECK(slice.last.scored == 3);
    s.advance(.67, -.21);
    s.now += 61 * ms;
    tick();
    CHECK(slice.last.status == "gap");

    // Selecting a different option at the same strike must not make its
    // already visible quote new. Resetting to a legacy feed also clears lag.
    for (std::uint64_t lag : {0ULL, 60ULL * ms}) {
        if (lag) model.Initialize(cfg, lag);
        else model.Initialize(cfg);
        s.now = 1'000 * ms;
        s.sample();
        std::fill(s.stamps.begin(), s.stamps.end(), s.now - lag - 20 * ms);
        s.tick(model);
        s.advance(.67, -.21);
        s.now = 1'050 * ms;
        std::fill(s.stamps.begin(), s.stamps.end(), 1'000 * ms - lag - 5 * ms);
        s.tick(model);
        CHECK(model.slices().at(date).last.status == "too_few_new_quotes");
    }
}

void Degenerate(const fs::path& path) {
    auto cfg = Settings(path);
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
    auto pattern = (fs::temp_directory_path() / "smile-dynamics-XXXXXX").string();
    if (!mkdtemp(pattern.data())) {
        throw std::runtime_error("cannot create temporary directory for smile dynamics");
    }
    const fs::path dir(pattern);
    Modes(dir);
    LaggedQuotes(dir / "lagged.json");
    Degenerate(dir / "degenerate.json");
    fs::remove_all(dir);
    return failures ? 1 : 0;
}
