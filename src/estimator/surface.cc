#include "estimator/surface.hpp"

#include "estimator/adapter.hpp"
#include "estimator/journal.hpp"

#include <algorithm>
#include <cmath>
#include <iterator>
#include <limits>
#include <map>
#include <numeric>
#include <stdexcept>
#include <string_view>
#include <utility>

namespace te::estimator {
namespace {

std::string_view InvalidReason(const EstimatorObservation& row, Timestamp now) {
    if (row.status.empty()) return "invalid_quote";
    if (row.status != "ok") return row.status;
    if (row.instrument.expiry_ns <= now.ns) return "expired";
    if (row.valid_until_ns && row.valid_until_ns <= now.ns) return "session_closed";
    if (!row.option_quote_ns || !row.underlying_quote_ns) return "missing_timestamp";
    if (*row.option_quote_ns > now.ns || *row.underlying_quote_ns > now.ns) return "future_quote";
    if (!row.iv_mid || !std::isfinite(*row.iv_mid) || *row.iv_mid < 0) return "invalid_iv";
    if (!row.forward_mid || !std::isfinite(*row.forward_mid) || *row.forward_mid <= 0 ||
        !std::isfinite(row.instrument.strike) || row.instrument.strike <= 0 ||
        (row.instrument.right != 'C' && row.instrument.right != 'P')) return "invalid_quote";
    return {};
}

// Multiple contracts on the same side must not increase that side's weight.
struct Side {
    double iv = 0;
    std::size_t count = 0;
    void Add(double value) { iv += (value - iv) / ++count; }
};

struct Strike {
    Side call, put;
    Timestamp quote;
    std::uint64_t valid_until_ns;

    double Iv() const {
        if (call.count && put.count) return std::midpoint(call.iv, put.iv);
        return call.count ? call.iv : put.iv;
    }
};

SurfaceNode Interpolate(double k, const std::map<double, Strike>& strikes, std::string_view missing) {
    if (strikes.empty()) return {k, {}, {}, 0, std::string(missing)};
    const auto right = strikes.lower_bound(k);
    // Decimal strike and tick-derived forward prices can round in opposite directions.
    auto nearest = right;
    if (right != strikes.begin()) {
        const auto left = std::prev(right);
        if (right == strikes.end() || k - left->first < right->first - k) nearest = left;
    }
    const double tolerance = 4 * std::numeric_limits<double>::epsilon() * std::max(1.0, std::abs(k));
    if (std::abs(nearest->first - k) <= tolerance) {
        const auto& strike = nearest->second;
        return {k, strike.Iv(), strike.quote, strike.valid_until_ns};
    }
    if (right == strikes.begin() || right == strikes.end()) return {k, {}, {}, 0, "outside_range"};
    const auto& [lo, left] = *std::prev(right);
    const auto& [hi, upper] = *right;
    const auto iv = std::lerp(left.Iv(), upper.Iv(), (k - lo) / (hi - lo));
    return {k, iv, std::min(left.quote, upper.quote), std::min(left.valid_until_ns, upper.valid_until_ns)};
}

class SurfacePersistence {
public:
    using Observation = SurfaceObservation;
    FeatureRequirements Requirements() const { return {.iv_mid = true}; }

    bool Observe(const Observation& obs) {
        if (obs.underlying_id.empty() || obs.expiry <= 0 || obs.time.ns >= obs.expiry_ns ||
            (last_ && obs.time <= *last_)) return false;
        // A gap invalidates the forecast but cannot rebind the model to another slice or grid.
        if (expiry_ns_ && (obs.underlying_id != snapshot_.underlying_id || obs.expiry != snapshot_.expiry ||
            obs.expiry_ns != expiry_ns_ || !std::ranges::equal(obs.nodes, snapshot_.nodes,
                std::equal_to{}, &SurfaceNode::k, &SurfaceNode::k))) return false;
        bool any = false;
        std::optional<double> previous;
        for (const auto& node : obs.nodes) {
            if (!std::isfinite(node.k) || (previous && node.k <= *previous)) return false;
            previous = node.k;
            if (!node.iv) {
                if (node.status.empty() || node.status == "ok" || node.quote) return false;
                continue;
            }
            if (node.status != "ok" || !std::isfinite(*node.iv) || *node.iv < 0 || !node.quote ||
                *node.quote > obs.time || node.valid_until_ns <= obs.time.ns) return false;
            any = true;
        }
        if (!any) return false;
        snapshot_ = {obs.underlying_id, obs.expiry, obs.nodes};
        expiry_ns_ = obs.expiry_ns;
        last_ = obs.time;
        return true;
    }

    void OnGap(const GapEvent&) { last_.reset(); }
    void Reset() { *this = {}; }
    bool Ready() const { return last_.has_value(); }
    std::optional<Timestamp> LastObservation() const { return last_; }

    std::expected<SurfacePrediction, ForecastError> Forecast(const ForecastRequest& request) const {
        if (request.origin != last_) return std::unexpected(ForecastError::UnsupportedOrigin);
        if (request.origin.ns + static_cast<std::uint64_t>(request.horizon.count()) >= expiry_ns_)
            return std::unexpected(ForecastError::UnsupportedHorizon);
        if (std::ranges::any_of(snapshot_.nodes, [&](const SurfaceNode& node) {
                return node.iv && node.valid_until_ns <= request.now.ns;
            })) return std::unexpected(ForecastError::Stale);
        return snapshot_;
    }

private:
    std::optional<Timestamp> last_;
    std::uint64_t expiry_ns_ = 0;
    SurfacePrediction snapshot_{};
};

}  // namespace

SurfaceObservation BuildSurface(Timestamp now, std::span<const EstimatorObservation> rows,
                                std::span<const double> grid) {
    if (rows.empty() || rows.front().instrument.underlying_id.empty())
        throw std::invalid_argument("surface requires a nonempty slice with a bound future");
    const auto& key = rows.front().instrument;
    SurfaceObservation result{now, key.underlying_id, key.expiry, key.expiry_ns, {}};
    std::map<double, Strike> strikes;
    std::optional<double> forward;
    std::string_view missing;
    for (const auto& row : rows) {
        const auto& leg = row.instrument;
        if (leg.underlying_id != key.underlying_id || leg.expiry != key.expiry || leg.expiry_ns != key.expiry_ns)
            throw std::invalid_argument("surface cannot mix futures or expiries");
        if (const auto reason = InvalidReason(row, now); !reason.empty()) {
            missing = missing.empty() || missing == reason ? reason : "no_valid_quotes";
            continue;
        }
        if (forward && forward != row.forward_mid) throw std::invalid_argument("inconsistent surface forward");
        forward = row.forward_mid;
        const double k = std::log(leg.strike / *forward);
        if (!std::isfinite(k)) throw std::invalid_argument("invalid surface log moneyness");
        const auto quote = Timestamp{std::min(*row.option_quote_ns, *row.underlying_quote_ns)};
        const auto until = row.valid_until_ns ? std::min(row.valid_until_ns, key.expiry_ns) : key.expiry_ns;
        auto& strike = strikes.try_emplace(k, Strike{{}, {}, quote, until}).first->second;
        (leg.right == 'C' ? strike.call : strike.put).Add(*row.iv_mid);
        strike.quote = std::min(strike.quote, quote);
        strike.valid_until_ns = std::min(strike.valid_until_ns, until);
    }
    result.nodes.reserve(grid.size());
    for (const double k : grid) result.nodes.push_back(Interpolate(k, strikes, missing));
    return result;
}

std::unique_ptr<SurfaceView> MakeSurfaceEstimator(const EstimatorModelSettings& settings,
                                                  std::function<Timestamp()> clock) {
    if (settings.kind != "surface_persistence")
        throw std::invalid_argument("unknown surface model kind: " + settings.kind);
    if (!clock) throw std::invalid_argument("surface estimator requires a clock");
    using Adapter = EstimatorAdapter<SurfacePersistence, std::function<Timestamp()>>;
    return std::make_unique<Adapter>(SurfacePersistence{}, std::move(clock));
}

}  // namespace te::estimator
