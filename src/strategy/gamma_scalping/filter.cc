#include "strategy/gamma_scalping/filter.hpp"

#include <cmath>

namespace te {

bool UpdateVol(VolFilter& filter, double iv_mid, double iv_width) {
    if (!std::isfinite(iv_mid) || !std::isfinite(iv_width) || iv_width < 0.0 ||
        !std::isfinite(filter.level) || !std::isfinite(filter.variance) || !(filter.process_var >= 0.0)) {
        return false;
    }
    const double predicted = filter.variance + filter.process_var;
    const double half = iv_width * 0.5;
    const double meas_var = half * half;
    const double denom = predicted + meas_var;
    if (!(denom > 0.0)) {
        filter.level = iv_mid;
        filter.variance = 0.0;
        return true;
    }
    const double gain = predicted / denom;
    filter.level += gain * (iv_mid - filter.level);
    filter.variance = (1.0 - gain) * predicted;
    return true;
}

}  // namespace te
