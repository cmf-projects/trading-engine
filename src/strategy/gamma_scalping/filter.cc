#include "strategy/gamma_scalping/filter.hpp"

#include <cmath>

namespace te {

bool PredictVol(VolFilter& filter, double variance_increment) {
    const double predicted = filter.variance + variance_increment;
    if (!(variance_increment >= 0 && filter.variance >= 0) || !std::isfinite(predicted)) {
        return false;
    }
    filter.variance = predicted;
    return true;
}

bool CorrectVol(VolFilter& filter, double iv_mid, double measurement_variance) {
    const double denom = filter.variance + measurement_variance;
    if (!std::isfinite(iv_mid) || !std::isfinite(filter.level) || !std::isfinite(denom) ||
        !(filter.variance >= 0 && measurement_variance >= 0)) {
        return false;
    }
    if (denom == 0) {
        filter.level = iv_mid;
        return true;
    }
    filter.level += (filter.variance / denom) * (iv_mid - filter.level);
    filter.variance *= measurement_variance / denom;
    return true;
}

bool UpdateVol(VolFilter& filter, double iv_mid, double iv_width) {
    if (!(iv_width >= 0)) {
        return false;
    }
    const double half = iv_width * .5;
    auto updated = filter;
    if (!PredictVol(updated, filter.process_var) || !CorrectVol(updated, iv_mid, half * half)) {
        return false;
    }
    filter = updated;
    return true;
}

}  // namespace te
