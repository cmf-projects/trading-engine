#pragma once

#include "estimator/contract.hpp"

#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <vector>

namespace te {

struct EstimatorModelSettings;
struct EstimatorObservation;

namespace estimator {

struct SurfaceNode {
    double k;
    std::optional<double> iv;
    std::optional<Timestamp> quote;  // Oldest quote used by this node.
    std::uint64_t valid_until_ns = 0;  // Exclusive end of the common session.
    std::string status = "ok";
};

struct SurfacePrediction {
    std::string underlying_id;
    int expiry;
    std::vector<SurfaceNode> nodes;
};

struct SurfaceObservation {
    using Prediction = SurfacePrediction;
    Timestamp time;
    std::string underlying_id;
    int expiry;
    std::uint64_t expiry_ns;
    std::vector<SurfaceNode> nodes;
};

using SurfaceView = IEstimator<SurfaceObservation, SurfacePrediction>;

[[nodiscard]] std::unique_ptr<SurfaceView> MakeSurfaceEstimator(
    const EstimatorModelSettings&, std::function<Timestamp()> clock);

// The feed supplies a nonempty snapshot of one future and option expiry.
[[nodiscard]] SurfaceObservation BuildSurface(Timestamp now, std::span<const EstimatorObservation> rows,
                                              std::span<const double> grid);

}  // namespace estimator
}  // namespace te
