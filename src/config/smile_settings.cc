#include "config/smile_settings.hpp"
#include <cmath>
#include <stdexcept>
#include <string_view>

namespace te {
namespace {
template <class T> void Read(const toml::table& tab, const char* name, T& dest) {
    if (!tab.contains(name)) {
        return;
    }
    auto value = tab[name].value<T>();
    if constexpr (std::is_integral_v<T>) {
        if (!tab[name].is_integer()) {
            value.reset();
        }
    }
    if (!value) {
        throw std::runtime_error(std::string("invalid smile setting: ") + name);
    }
    dest = *value;
}
template <class Obj, class Visit> void FitFields(Obj& o, Visit visit) {
    visit("svi_grid_points", o.svi_grid_points);
    visit("svi_max_iterations", o.svi_max_iterations);
    visit("svi_variance_floor", o.svi_variance_floor);
    visit("svi_epsilon", o.svi_epsilon);
    visit("svi_max_iv_error", o.svi_max_iv_error);
    visit("svi_max_quote_age_ns", o.svi_max_quote_age_ns);
}
template <class Obj, class Visit> void DynamicsFields(Obj& o, Visit visit) {
    visit("mode", o.mode);
    visit("model_path", o.model_path);
    visit("initial_alpha", o.initial_alpha);
    visit("initial_beta", o.initial_beta);
    visit("alpha_min", o.alpha_min);
    visit("alpha_max", o.alpha_max);
    visit("beta_min", o.beta_min);
    visit("beta_max", o.beta_max);
    visit("forgetting_factor", o.forgetting_factor);
    visit("prior_variance", o.prior_variance);
    visit("variance_floor", o.variance_floor);
    visit("min_return", o.min_return);
    visit("max_condition", o.max_condition);
    visit("max_standard_error", o.max_standard_error);
    visit("min_strikes", o.min_strikes);
    visit("min_observations", o.min_observations);
    visit("max_gap_ns", o.max_gap_ns);
}
const toml::table& Section(const toml::table& t, const char* name) {
    static const toml::table empty;
    if (!t.contains(name)) {
        return empty;
    }
    const auto* sub = t[name].as_table();
    if (!sub) {
        throw std::runtime_error(std::string(name) + " must be a table");
    }
    return *sub;
}
} // namespace
void ValidateSmileSettings(const SmileSettings& s) {
    const auto& d = s.dynamics;
    auto require = [](bool ok, const char* why) {
        if (!ok) {
            throw std::runtime_error(why);
        }
    };
    require(s.approximation == "svi" || s.approximation == "spline",
            "smile.approximation must be spline or svi (smile_model)");
    require(s.greeks_mode == "market" || s.greeks_mode == "svi" || s.greeks_mode == "effective",
            "invalid smile.greeks_mode");
    require(d.mode == "train" || d.mode == "frozen" || d.mode == "adaptive" || d.mode == "disabled",
            "invalid smile.dynamics.mode");
    require(s.approximation == "svi" || (s.greeks_mode == "market" && d.mode == "disabled"),
            "selected greeks or dynamics requires smile_model=svi (smile.approximation=svi)");
    require(s.greeks_mode != "effective" || d.mode != "disabled",
            "effective greeks require train, frozen or adaptive dynamics");
    auto positive = [](double x) { return std::isfinite(x) && x > 0; };
    require(s.svi_grid_points >= 3 && s.svi_grid_points <= 100000, "invalid svi_grid_points");
    require(s.svi_max_iterations > 0, "invalid svi_max_iterations");
    require(positive(s.svi_variance_floor), "invalid svi_variance_floor");
    require(positive(s.svi_max_iv_error), "invalid svi_max_iv_error");
    require(std::isfinite(s.svi_epsilon) && s.svi_epsilon >= 0, "invalid svi_epsilon");
    require(s.svi_max_quote_age_ns > 0, "invalid svi_max_quote_age_ns");
    require(positive(d.forgetting_factor) && d.forgetting_factor <= 1, "forgetting_factor must be in (0,1]");
    require(positive(d.prior_variance) && positive(d.variance_floor) && positive(d.min_return) &&
                positive(d.max_standard_error) && positive(d.max_condition) && d.max_condition >= 1 &&
                d.min_strikes >= 2 && d.min_observations >= 2 && d.max_gap_ns > 0,
            "invalid dynamics uncertainty, movement, count or conditioning threshold");
    require(std::isfinite(d.alpha_min) && std::isfinite(d.alpha_max) && d.alpha_min < d.alpha_max &&
                d.initial_alpha >= d.alpha_min && d.initial_alpha <= d.alpha_max,
            "invalid alpha bounds or initial_alpha");
    require(std::isfinite(d.beta_min) && std::isfinite(d.beta_max) && d.beta_min < d.beta_max &&
                d.initial_beta >= d.beta_min && d.initial_beta <= d.beta_max,
            "invalid beta bounds or initial_beta");
    require(!d.model_path.empty(), "empty dynamics model_path");
}
SmileSettings ReadSmileSettings(const toml::table& root) {
    SmileSettings s;
    const auto& strategy = Section(root, "strategy");
    const auto& block = Section(root, "smile");
    if (strategy.contains("smile")) {
        throw std::runtime_error("use top-level [smile] instead of [strategy.smile]");
    }
    bool legacy = strategy.contains("smile_model") || strategy.contains("hedge_iv_source");
    FitFields(s, [&](auto name, auto&) { legacy |= strategy.contains(name); });
    if (root.contains("smile") && legacy) {
        throw std::runtime_error("cannot mix [smile] and legacy strategy smile settings");
    }
    if (legacy) {
        Read(strategy, "smile_model", s.approximation);
        std::string source = "kalman";
        Read(strategy, "hedge_iv_source", source);
        if (source != "kalman" && source != "svi") {
            throw std::runtime_error("invalid hedge_iv_source");
        }
        s.greeks_mode = source == "kalman" ? "market" : "svi";
    }
    Read(block, "approximation", s.approximation);
    Read(block, "greeks_mode", s.greeks_mode);
    FitFields(s, [&](auto name, auto& v) { Read(legacy ? strategy : block, name, v); });
    const auto& dyn = Section(block, "dynamics");
    DynamicsFields(s.dynamics, [&](auto name, auto& v) { Read(dyn, name, v); });
    ValidateSmileSettings(s);
    return s;
}
void WriteSmileSettings(std::ostream& out, const SmileSettings& s) {
    toml::table block, dyn;
    block.insert("approximation", s.approximation);
    block.insert("greeks_mode", s.greeks_mode);
    FitFields(s, [&](auto name, const auto& v) { block.insert(name, v); });
    DynamicsFields(s.dynamics, [&](auto name, const auto& v) { dyn.insert(name, v); });
    block.insert("dynamics", std::move(dyn));
    out << '\n' << toml::table{{"smile", std::move(block)}} << '\n';
}
} // namespace te
