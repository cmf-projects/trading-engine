#include "strategy/gamma_scalping/smile_dynamics.hpp"
#include <json-c/json.h>
#include <charconv>
#include <filesystem>
#include <memory>
#include <stdexcept>
#include <unistd.h>

namespace te {
namespace {
using Json = std::unique_ptr<json_object, decltype(&json_object_put)>;
json_object* Field(json_object* o, const char* name, json_type type) {
    json_object* v = nullptr;
    if (!json_object_object_get_ex(o, name, &v) || !json_object_is_type(v, type)) {
        throw std::runtime_error(std::string("invalid dynamics checkpoint field: ") + name);
    }
    return v;
}
double Number(json_object* row, const char* key) {
    json_object* v = nullptr;
    if (!json_object_object_get_ex(row, key, &v) ||
        (!json_object_is_type(v, json_type_double) && !json_object_is_type(v, json_type_int))) {
        throw std::runtime_error(std::string("missing numeric checkpoint field: ") + key);
    }
    const double x = json_object_get_double(v);
    if (!std::isfinite(x)) {
        throw std::runtime_error("nonfinite dynamics checkpoint");
    }
    return x;
}
} // namespace
std::map<int, DynamicsState> LoadDynamics(const DynamicsOptions& d) {
    Json doc(json_object_from_file(d.model_path.c_str()), json_object_put);
    if (!doc || json_object_get_int(Field(doc.get(), "version", json_type_int)) != 2 ||
        std::string_view(json_object_get_string(Field(doc.get(), "model", json_type_string))) !=
            "raw_svi_iv_rls" ||
        std::string_view(json_object_get_string(Field(doc.get(), "variance_roll", json_type_string))) !=
            "fixed_anchor_iv") {
        throw std::runtime_error("missing or incompatible dynamics checkpoint (retrain with fixed anchor IV): " + d.model_path);
    }
    auto rows = Field(doc.get(), "expiries", json_type_object);
    std::map<int, DynamicsState> states;
    json_object_object_foreach(rows, key, row) {
        std::string_view date(key);
        int id = 0;
        auto [end, err] = std::from_chars(date.begin(), date.end(), id);
        if (err != std::errc() || end != date.end() || date.size() != 8 ||
            !json_object_is_type(row, json_type_object)) {
            throw std::runtime_error("invalid dynamics expiry");
        }
        DynamicsState s;
        s.coefficients << Number(row, "alpha"), Number(row, "beta");
        auto& p = s.covariance;
        p(0, 0) = Number(row, "p00");
        p(1, 1) = Number(row, "p11");
        p(1, 0) = p(0, 1) = Number(row, "p01");
        s.observations = json_object_get_int64(Field(row, "observations", json_type_int));
        s.trained = json_object_get_boolean(Field(row, "trained", json_type_boolean));
        if (!(p(0, 0) > 0 && p(1, 1) > 0 && p(0, 0) * p(1, 1) > p(0, 1) * p(0, 1)) || s.observations < 0 ||
            s.coefficients[0] < d.alpha_min || s.coefficients[0] > d.alpha_max || s.coefficients[1] < d.beta_min ||
            s.coefficients[1] > d.beta_max) {
            throw std::runtime_error("inadmissible dynamics checkpoint state");
        }
        states.emplace(id, s);
    }
    return states;
}
void SaveDynamics(const DynamicsOptions& d, const std::map<int, DynamicsSlice>& states) {
    Json root(json_object_new_object(), json_object_put);
    json_object_object_add(root.get(), "version", json_object_new_int(2));
    json_object_object_add(root.get(), "model", json_object_new_string("raw_svi_iv_rls"));
    json_object_object_add(root.get(), "variance_roll", json_object_new_string("fixed_anchor_iv"));
    auto rows = json_object_new_object();
    json_object_object_add(root.get(), "expiries", rows);
    for (const auto& [date, slice] : states) {
        const auto& s = slice.state;
        auto row = json_object_new_object();
        json_object_object_add(rows, std::to_string(date).c_str(), row);
        auto number = [&](auto key, double v) { json_object_object_add(row, key, json_object_new_double(v)); };
        number("alpha", s.coefficients[0]);
        number("beta", s.coefficients[1]);
        number("p00", s.covariance(0, 0));
        number("p01", s.covariance(0, 1));
        number("p11", s.covariance(1, 1));
        json_object_object_add(row, "observations", json_object_new_int64(s.observations));
        json_object_object_add(row, "trained", json_object_new_boolean(s.trained));
    }
    std::string tmp = d.model_path + ".XXXXXX";
    int fd = mkstemp(tmp.data());
    if (fd < 0) {
        throw std::runtime_error("cannot create checkpoint beside " + d.model_path);
    }
    const bool written = json_object_to_fd(fd, root.get(), JSON_C_TO_STRING_PRETTY) == 0;
    const bool closed = close(fd) == 0;
    if (!written || !closed || std::rename(tmp.c_str(), d.model_path.c_str()) != 0) {
        std::filesystem::remove(tmp);
        throw std::runtime_error("cannot save dynamics checkpoint " + d.model_path);
    }
}
} // namespace te
