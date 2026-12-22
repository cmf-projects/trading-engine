#pragma once
#include "config/smile_settings.hpp"
#include "strategy/gamma_scalping/svi.hpp"
#include <Eigen/Core>
#include <map>
#include <limits>
#include <string_view>

namespace te {
struct DynamicsState {
    Eigen::Vector2d coefficients = Eigen::Vector2d::Zero();
    Eigen::Matrix2d covariance = Eigen::Matrix2d::Identity();
    std::int64_t observations = 0;
    bool trained = false;
};
struct DynamicsDiagnostics {
    std::string_view status = "initial";
    std::uint64_t skipped = 0;
    std::size_t scored = 0;
    double prediction_rmse = NAN, strike_rmse = NAN, moneyness_rmse = NAN, elapsed_us = 0;
};
struct DynamicsSlice {
    DynamicsState state;
    DynamicsDiagnostics last;
    // Session-local anchor. Checkpoints contain only DynamicsState.
    struct Anchor {
        RawSvi smile;
        double forward;
        double expiry;
        std::uint64_t time;
    };
    std::optional<Anchor> previous;
};
struct SelectedGreeks {
    std::optional<Black76Greeks> value;
    std::string_view mode = "none", fallback = "no_quote";
    double elapsed_us = 0;
    double delta() const;
    double gamma() const;
};

class SmileDynamicsModel {
public:
    // Zero for delivery-time feeds, otherwise the slot's market data lag.
    void Initialize(const SmileSettings&, std::uint64_t source_lag_ns = 0);
    void Save() const;
    void ForgetSnapshot(int date);
    void Observe(int expiry_date, std::uint64_t time, const RawSvi* valid_smile, const SmileFit&,
                 std::span<const std::uint64_t> quote_times);
    SelectedGreeks Greeks(int expiry_date, OptionRight, Black76 market, const RawSviSmile* valid_smile) const;
    const std::map<int, DynamicsSlice>& slices() const { return slices_; }
    const SmileSettings& settings() const { return settings_; }

private:
    SmileSettings settings_;
    std::uint64_t source_lag_ns_ = 0;
    std::map<int, DynamicsSlice> slices_;
};
std::map<int, DynamicsState> LoadDynamics(const DynamicsOptions&);
void SaveDynamics(const DynamicsOptions&, const std::map<int, DynamicsSlice>&);
} // namespace te
