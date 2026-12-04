#pragma once

#include "book/chain.hpp"
#include "strategy/gamma_scalping/black76.hpp"

#include <optional>
#include <span>
#include <vector>

namespace te {

// Row-major process-noise matrix. k is log-moneyness ln(K/F).
// Q_ij = q^2 * dt * exp(-(k_i-k_j)^2 / (2 l^2)). q is the IV std dev per
// second, dt is the filter step in seconds. Off-diagonal is zero when l is
// not positive.
[[nodiscard]] std::vector<double> ProcessNoise(std::span<const double> k, double q, double l,
                                               double dt);

// Implied vol of one option side. Empty when that premium is missing or
// Black-76 has no non-negative solution.
struct QuoteVol {
    std::optional<double> bid;
    std::optional<double> ask;
    std::optional<double> mid;
    // max(R_min, ((ask - bid) / 2)^2). Empty when either wing vol is missing.
    std::optional<double> r;
};

struct StrikeVol {
    double strike = 0;
    QuoteVol call;
    QuoteVol put;
    // Diagonal entry for this strike: the call noise, or the put if the call
    // has no spread. Empty when neither side has both wing vols.
    std::optional<double> r;
};

class VectorFilter {
public:
    double r_min = 1e-8;
    double q = 0.001;
    double dt = 1;

    // Rebuilt on Observe. One row per strike of the active expiry.
    std::vector<StrikeVol> strike_vols;
    // Diagonal of R, in strike order, skipping strikes with no noise.
    std::vector<double> obs_r;
    // Row-major Q, size N*N, same strike order as obs_r. Symmetric.
    std::vector<double> obs_q;
    // Log-moneyness length used for Q this tick. Zero when the grid has one strike.
    double obs_l = 0;
    // State x: IV mid of the strikes in obs_r. Kept across ticks.
    std::vector<double> state_x;
    // Row-major P. Starts as diag(R). The transition is the identity.
    std::vector<double> state_p;

    // Build observations for the supplied slice and retain state on the same strike grid.
    void Observe(const ExpiryNode*, double forward, double expiry, double discount = 1);

    // Random-walk prediction. x stays. P += Q. No market observation is read.
    void predict();

    // Scalar correction of strike i by one mid IV. r is R_ii. Neighbours move
    // only through the covariance column. Invalid input leaves x and P as they are.
    void correct(std::size_t index, double iv, double r);

private:
    void FillProcessNoise(const ExpiryNode* expiry, double forward);
    void InitFilter();

    // Strikes currently inside state_x. A change rebuilds x and P.
    std::vector<double> state_strikes_;
    // Saved covariance column and Kalman gain. Sized with the state so
    // correct() does not allocate.
    std::vector<double> kalman_col_;
    std::vector<double> kalman_gain_;
};

}  // namespace te
