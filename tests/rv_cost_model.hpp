#pragma once

#include "rv_cost.hpp"

#include "app/estimator_feed.hpp"
#include "common/time.hpp"
#include "estimator/rv_model.hpp"
#include "strategy/gamma_scalping/realized_vol.hpp"

#include <cmath>
#include <memory>
#include <stdexcept>
#include <utility>

namespace rv_cost {

inline Predictions MeasureModels(const te::Config& cfg, const std::vector<Frame>& frames, Metrics& metrics) {
    using te::estimator::Timestamp;
    const auto& settings = cfg.estimator;
    const auto& books = frames.at(0).books.books;
    const auto tick = std::stod(cfg.tick_size);
    std::vector<Ns> horizons;
    for (int seconds : settings.horizons_seconds) horizons.push_back(std::chrono::seconds{seconds});

    // Prepare the same returns as EstimatorInputs on this continuous, zero-spread tape.
    // The first price sets the baseline but still triggers every forecast request.
    std::vector<te::estimator::RvObservation> observations;
    observations.reserve((frames.size() - 1) * books.size());
    std::vector<double> previous(books.size());
    auto expected_time = frames.front().time;
    for (const auto& frame : frames) {
        if (frame.time != expected_time || frame.books.books.size() != books.size())
            throw std::runtime_error("unexpected RV sample grid or book count");
        expected_time += settings.sample_seconds * te::kNanosecondsPerSecond;
        for (std::size_t i = 0; i < books.size(); ++i) {
            const auto& book = frame.books.books[i];
            const auto mid = te::PriceToDouble(book.bids.at(0).price, tick).value();
            if (book.component_id != books[i].component_id || book.bid_time_ns != frame.time ||
                book.ask_time_ns != frame.time || te::PriceToDouble(book.asks.at(0).price, tick) != mid)
                throw std::runtime_error("unexpected RV book order, quote time or spread");
            if (frame.time != frames.front().time)
                observations.push_back({{frame.time}, te::LogReturn(previous[i], mid).value(), Timestamp{frame.time}});
            previous[i] = mid;
        }
    }

    // Reuse storage across passes. Compare intervals, refusals and values after timing.
    std::vector<te::estimator::ForecastResult<te::estimator::RvPrediction>> results(
        frames.size() * books.size() * horizons.size());
    Predictions reference;
    reference.reserve(results.size());
    enum class Pass { Control, Calls, Cycle, Inputs };
    const auto run = [&]<Pass pass>() {
        Timestamp now{};
        std::vector<std::unique_ptr<te::EstimatorInputs::Rv>> models;
        std::optional<te::EstimatorInputs> inputs;
        if constexpr (pass == Pass::Inputs) inputs.emplace(cfg);
        for (const auto& book : books) {
            models.push_back(te::estimator::MakeRvEstimator(settings.models.at(0), settings.sample_seconds,
                book.component_id, [&now] { return now; }));
            if constexpr (pass == Pass::Inputs) inputs->Bind(book.component_id, *models.back());
        }

        Ns observe{}, forecast{};
        std::size_t updates = 0, requests = 0;
        Clock::time_point start;
        if constexpr (pass == Pass::Cycle || pass == Pass::Inputs) start = Clock::now();
        for (const auto& frame : frames) {
            now = {frame.time};
            if constexpr (pass == Pass::Inputs) {
                if (auto status = inputs->OnTick(frame.books, frame.time); !status)
                    throw std::runtime_error(status.error());
            }
            for (const auto& model : models) {
                if constexpr (pass != Pass::Inputs) {
                    if (frame.time != frames.front().time) {
                        const auto& obs = observations[updates++];
                        if constexpr (pass == Pass::Calls) start = Clock::now();
                        const bool accepted = model->Observe(obs);
                        if constexpr (pass == Pass::Calls) observe += Clock::now() - start;
                        if (!accepted) throw std::runtime_error("RV observation rejected");
                    }
                }
                for (auto horizon : horizons) {
                    if constexpr (pass == Pass::Calls) start = Clock::now();
                    auto result = model->Forecast(horizon);
                    if constexpr (pass == Pass::Calls) forecast += Clock::now() - start;
                    results[requests++] = std::move(result);
                }
            }
        }
        if constexpr (pass == Pass::Calls) {
            metrics.push_back({"observe", updates, observe});
            metrics.push_back({"forecast", requests, forecast});
        } else if constexpr (pass == Pass::Cycle) {
            const auto elapsed = Clock::now() - start;
            metrics.push_back({"cycle", frames.size() * models.size(), elapsed});
        } else if constexpr (pass == Pass::Inputs) {
            const auto elapsed = Clock::now() - start;
            metrics.push_back({"inputs", frames.size(), elapsed});
            if (inputs->computations().log_return != observations.size())
                throw std::runtime_error("RV return count mismatch");
        }
        if (requests != results.size()) throw std::runtime_error("RV request count mismatch");

        std::size_t index = 0;
        for (const auto& frame : frames) {
            const bool first = frame.time == frames.front().time;
            const Timestamp request{frame.time};
            const auto origin = first ? std::nullopt : std::optional{request};
            for (const auto& book : books) {
                for (int seconds : settings.horizons_seconds) {
                    const auto& result = results[index];
                    const Timestamp target{frame.time + seconds * te::kNanosecondsPerSecond};
                    if (result.now != request || result.last_observation != origin || result.origin != origin ||
                        (first ? result.target.has_value() : result.target != target))
                        throw std::runtime_error("RV forecast interval mismatch");
                    std::optional<double> variance;
                    if (result.prediction) {
                        variance = result.prediction->variance;
                        if (first || !std::isfinite(*variance) || *variance < 0)
                            throw std::runtime_error("invalid RV prediction");
                    } else if (result.prediction.error() != te::estimator::ForecastError::Warmup) {
                        throw std::runtime_error("unexpected RV forecast refusal");
                    }
                    if constexpr (pass == Pass::Control)
                        reference.push_back({frame.time, book.component_id, seconds, variance});
                    else if (reference[index].variance != variance)
                        throw std::runtime_error("RV forecast mismatch at request " + std::to_string(index));
                    ++index;
                }
            }
        }
    };
    run.template operator()<Pass::Control>();
    run.template operator()<Pass::Calls>();
    run.template operator()<Pass::Cycle>();
    run.template operator()<Pass::Inputs>();
    return reference;
}

}  // namespace rv_cost
