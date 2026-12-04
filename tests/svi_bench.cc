#include "strategy/gamma_scalping/svi.hpp"
#include <algorithm>
#include <cmath>
#include <iostream>
#include <vector>

int main() {
    for (int n : {30, 40, 50}) {
        for (bool warm : {false, true}) {
            std::vector<double> strikes(n), iv(n), variances(n, 1e-6), times;
            te::RawSviSmile model;
            for (int sample = 0; sample <= 100; ++sample) {
                if (!warm) {
                    model = {};
                }
                const te::RawSvi source{0.02 + 0.001 * std::sin(sample * 0.1), 0.09, -0.4, 0.02, 0.14};
                for (int i = 0; i < n; ++i) {
                    const double k = -0.4 + 0.8 * i / (n - 1);
                    strikes[i] = 100 * std::exp(k);
                    iv[i] = source.impliedVolatility(k, 0.5);
                }
                if (!model.fit({100, 0.5, strikes, iv, {}, variances})) {
                    return 1;
                }
                if (sample) {
                    times.push_back(model.diagnostics.fit_us);
                }
            }
            std::sort(times.begin(), times.end());
            std::cout << "strikes=" << n << " warm=" << warm << " samples=" << times.size()
                      << " p50_us=" << times[49] << " p95_us=" << times[94] << " p99_us=" << times[98] << '\n';
        }
    }
}
