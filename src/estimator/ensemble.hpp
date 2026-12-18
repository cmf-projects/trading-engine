#pragma once

#include "estimator/contract.hpp"
#include "estimator/settings.hpp"

#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace te::estimator {

// As for single estimators, Checkpoint transfers runtime state. Before restoring
// any ensemble the caller must match the full effective settings, including
// member parameters, as SlotCheckpoint::Restore does for research slots.

// Validated research slot, with the catalog narrowed to the selected members.
[[nodiscard]] std::unique_ptr<IEstimator<IvObservation, IvPrediction>>
MakeIvEnsemble(const EstimatorSettings&, std::function<Timestamp()> clock);

[[nodiscard]] std::unique_ptr<IEstimator<RvObservation, RvPrediction>>
MakeRvEnsemble(const EstimatorSettings&, std::string future_id, std::function<Timestamp()> clock);

// For externally supplied estimators. All members must refer to the same instrument
// and use the same engine clock. Ownership and updates belong to the ensemble.
template<class Observation>
struct EnsembleMember {
    std::string id;
    double weight;
    std::unique_ptr<IEstimator<Observation, typename Observation::Prediction>> model;
};

[[nodiscard]] std::unique_ptr<IEstimator<IvObservation, IvPrediction>>
MakeIvEnsemble(std::vector<EnsembleMember<IvObservation>> members, std::function<Timestamp()> clock);

[[nodiscard]] std::unique_ptr<IEstimator<RvObservation, RvPrediction>>
MakeRvEnsemble(std::vector<EnsembleMember<RvObservation>> members, std::function<Timestamp()> clock);

}  // namespace te::estimator
