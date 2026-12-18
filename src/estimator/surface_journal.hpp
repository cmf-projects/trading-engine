#pragma once

#include "estimator/settings.hpp"
#include "estimator/surface.hpp"

#include <cstdint>
#include <expected>
#include <memory>
#include <span>
#include <string>

namespace te {

struct SurfaceSample {
    estimator::SurfaceObservation observation;
    const estimator::SurfaceView* model;
};

// The feed supplies a complete snapshot, including gaps, after updating each
// model and its clock. Models are borrowed only for the duration of OnSample.
class SurfaceJournal {
public:
    SurfaceJournal();
    ~SurfaceJournal();
    SurfaceJournal(const SurfaceJournal&) = delete;
    SurfaceJournal& operator=(const SurfaceJournal&) = delete;

    [[nodiscard]] std::expected<void, std::string> Begin(const std::string& directory,
        const EstimatorSettings& settings, const std::string& provenance = {});
    [[nodiscard]] std::expected<void, std::string> OnSample(std::uint64_t now_ns,
        std::span<const SurfaceSample> samples);
    [[nodiscard]] std::expected<void, std::string> Finish(std::uint64_t now_ns);

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace te
