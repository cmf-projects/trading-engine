"""Compare futures RV estimators on common scored intervals of the replay."""

import argparse
from bisect import bisect_right
from collections import Counter, defaultdict
import csv
from dataclasses import dataclass
import json
import math
from pathlib import Path
from statistics import fmean
import sys

from estimator_report import (
    COMPARISON_COLUMNS, NS, ComparisonPoint, add_comparison_arguments, compare_slots, horizon_seconds, indexed,
    integer, nonnegative, number, read_rows,
)


REQUIRED = {
    "instruments": {"future_id", "expiry", "last_trade_ns"},
    "forecasts": {"forecast_id", "future_id", "estimator_id", "origin_ts_ns", "target_ts_ns",
                  "horizon_seconds", "predicted_variance", "status", "forecast_compute_ns"},
    "scores": {"forecast_id", "actual_variance", "score_status"},
}
COMPARISON_REQUIRED = {
    "instruments": REQUIRED["instruments"],
    "observations": {"observation_id", "future_id", "ts_ns", "valid_until_ns", "status", "log_return",
                     "quote_age_ms"},
    "forecasts": (REQUIRED["forecasts"] - {"forecast_compute_ns"}) | COMPARISON_COLUMNS | {"origin_observation_id"},
    "scores": REQUIRED["scores"] | {"target_observation_id", "fact_ts_ns", "fact_available_ts_ns"},
}
ISSUED_SCORES = {"scored", "gap_in_target", "unfinished_horizon"}
FIELDS = [
    "future_id", "estimator_id", "horizon_seconds", "n_forecasts", "n_issued", "n_scored", "valid_fraction",
    "n_common", "mae_variance", "rmse_variance", "bias_variance", "n_common_qlike", "qlike",
    "mean_forecast_ns", "score_status_counts",
]


@dataclass(frozen=True)
class Forecast:
    predicted: float | None
    actual: float | None
    status: str
    compute_ns: int | None

    def qlike(self):
        if self.actual is None or not self.predicted:
            return None
        loss = math.log(self.predicted) + self.actual / self.predicted
        return loss if math.isfinite(loss) else None


def forecast_scores(directory, required):
    forecasts = indexed(read_rows(directory, "forecasts", required), "forecast_id", "forecasts")
    scores = indexed(read_rows(directory, "scores", required), "forecast_id", "scores")
    if scores.keys() != forecasts.keys():
        raise ValueError("scores and forecasts must have the same forecast IDs")
    return forecasts, scores


def load_groups(directory, future_id=None, horizon=None, estimators=None, from_ns=None, until_ns=None):
    with (directory / "manifest.json").open(encoding="utf-8") as stream:
        manifest = json.load(stream)
    if (not isinstance(manifest, dict) or manifest.get("schema_version") != 1
            or manifest.get("target") != "future_integrated_variance"):
        raise ValueError("expected a version 1 RV estimator manifest")
    instruments = indexed(read_rows(directory, "instruments", REQUIRED), "future_id", "instruments")
    if future_id is not None and future_id not in instruments:
        raise ValueError(f"unknown future_id: {future_id}")
    forecasts, scores = forecast_scores(directory, REQUIRED)
    available = [model["id"] for model in manifest["models"]]
    models = list(dict.fromkeys(estimators or available))
    if unknown := set(models) - set(available):
        raise ValueError("unknown estimator IDs: " + ", ".join(sorted(unknown)))

    groups = defaultdict(lambda: defaultdict(dict))
    for fid, row in forecasts.items():
        future, model = row["future_id"], row["estimator_id"]
        if future not in instruments or model not in available:
            raise ValueError(f"forecast {fid}: unknown future or model")
        seconds = integer(row["horizon_seconds"], "horizon_seconds", 1)
        if (future_id is not None and future != future_id) or (horizon is not None and seconds != horizon):
            continue
        if model not in models:
            continue
        origin = integer(row["origin_ts_ns"], "origin_ts_ns")
        target = integer(row["target_ts_ns"], "target_ts_ns")
        if origin + seconds * NS != target:
            raise ValueError(f"forecast {fid}: target disagrees with horizon")
        if (from_ns is not None and origin < from_ns) or (until_ns is not None and target >= until_ns):
            continue
        score = scores[fid]
        predicted = nonnegative(row["predicted_variance"])
        actual = nonnegative(score["actual_variance"])
        status = score["score_status"]
        if (row["status"] == "ok") != (predicted is not None):
            raise ValueError(f"forecast {fid}: forecast status disagrees with predicted variance")
        if (actual is not None) != (status == "scored") or (actual is not None and predicted is None):
            raise ValueError(f"forecast {fid}: inconsistent score")
        compute_ns = integer(row["forecast_compute_ns"], "forecast_compute_ns") if row["forecast_compute_ns"] else None
        series = groups[future, seconds][model]
        if origin in series:
            raise ValueError(f"forecast {fid}: duplicate origin for model and horizon")
        series[origin] = Forecast(predicted, actual, status, compute_ns)
    return models, groups


def metrics(models, groups):
    for (future, horizon), series in sorted(groups.items()):
        scored = {model: {origin for origin, point in series[model].items() if point.actual is not None}
                  for model in models}
        common = sorted(set.intersection(*(origins for origins in scored.values())))
        common_qlike = []
        for origin in common:
            points = [series[model][origin] for model in models]
            if any(point.actual != points[0].actual for point in points[1:]):
                raise ValueError(f"{future}, {horizon}s, origin {origin}: models disagree on actual variance")
            losses = [point.qlike() for point in points]
            if all(loss is not None for loss in losses):
                common_qlike.append(losses)

        for index, model in enumerate(models):
            points = series[model]
            errors = [points[origin].predicted - points[origin].actual for origin in common]
            times = [point.compute_ns for point in points.values() if point.compute_ns is not None]
            yield {
                "future_id": future, "estimator_id": model, "horizon_seconds": horizon,
                "n_forecasts": len(points), "n_issued": sum(point.predicted is not None for point in points.values()),
                "n_scored": len(scored[model]), "valid_fraction": len(scored[model]) / len(points) if points else None,
                "n_common": len(common), "mae_variance": fmean(map(abs, errors)) if errors else None,
                "rmse_variance": math.sqrt(fmean(error * error for error in errors)) if errors else None,
                "bias_variance": fmean(errors) if errors else None,
                "n_common_qlike": len(common_qlike),
                "qlike": fmean(losses[index] for losses in common_qlike) if common_qlike else None,
                "mean_forecast_ns": fmean(times) if times else None,
                "score_status_counts": json.dumps(Counter(point.status for point in points.values()), sort_keys=True),
            }


def rv_resume_bound(observations, forecasts):
    # Only origins of pending, issued forecasts are replayed. Every target
    # and every rejected request is strictly after the checkpoint.
    bound = min((integer(row["target_ts_ns"], "target_ts_ns") for row in forecasts.values()), default=0)
    issued = set()
    for row in forecasts.values():
        if row["status"] == "ok":
            issued.add(row["origin_observation_id"])
        else:
            bound = min(bound, integer(row["origin_ts_ns"], "origin_ts_ns"))
    for oid, row in observations.items():
        if oid not in issued:
            bound = min(bound, row["ts_ns"])
    return bound


def rv_observations(directory, contracts, max_age_ms, sample_ns, resumed, forecasts):
    observations = indexed(read_rows(directory, "observations", COMPARISON_REQUIRED), "observation_id", "observations")
    for row in observations.values():
        row["ts_ns"] = integer(row["ts_ns"], "observation ts_ns")
    bound = rv_resume_bound(observations, forecasts) if resumed else 0
    latest, gaps = {}, defaultdict(list)
    for row in sorted(observations.values(), key=lambda obs: obs["ts_ns"]):
        future = row["future_id"]
        if future not in contracts:
            raise ValueError(f"unknown future in observations: {future}")
        stamp = row["ts_ns"]
        prior = latest.get(future)
        step = stamp - prior["ts_ns"] if prior else sample_ns
        if not step:
            raise ValueError(f"duplicate observation for {future} at {stamp}")
        row["valid_until_ns"] = integer(row["valid_until_ns"], "valid_until_ns")
        age = nonnegative(row["quote_age_ms"])
        row["valid_return"] = (row["status"] == "ok" and stamp < row["valid_until_ns"]
                               and number(row["log_return"]) is not None
                               and age is not None and age <= max_age_ms)
        # A checkpoint can omit whole grid steps, but every break that
        # closes pending forecasts is written before RvTargets::Advance.
        if not row["valid_return"]:
            gaps[future].append(stamp)
        if step % sample_ns:
            row["last_missing_ns"] = stamp
        elif step > sample_ns and stamp - sample_ns >= bound:
            row["last_missing_ns"] = stamp - sample_ns
        else:
            row["last_missing_ns"] = prior["last_missing_ns"] if prior else None
        latest[future] = row
    # OnSample advances pending targets even for a missing future.
    feed_end = max((row["ts_ns"] for row in latest.values()), default=0)
    return observations, feed_end, gaps


def rv_points(directory, manifest, *, resumed=False):
    """Resolve local journal references before comparing physical RV intervals."""
    sample = integer(manifest["sample_seconds"], "sample_seconds", 1)
    instruments = indexed(read_rows(directory, "instruments", COMPARISON_REQUIRED), "future_id", "instruments")
    contracts = {future: (future, integer(row["expiry"], "expiry", 1),
                          integer(row["last_trade_ns"], "last_trade_ns", 1))
                 for future, row in instruments.items()}
    forecasts, scores = forecast_scores(directory, COMPARISON_REQUIRED)
    observations, feed_end, gaps = rv_observations(
        directory, contracts, manifest["max_quote_age_seconds"] * 1000, sample * NS, resumed, forecasts)
    for fid, row in forecasts.items():
        future = row["future_id"]
        origin = integer(row["origin_ts_ns"], "origin_ts_ns")
        target = integer(row["target_ts_ns"], "target_ts_ns")
        horizon = integer(row["horizon_seconds"], "horizon_seconds", 1)
        if horizon % sample:
            raise ValueError(f"forecast {fid}: horizon off the RV sample grid")
        start = observations.get(row["origin_observation_id"])
        if not start or start["future_id"] != future or start["ts_ns"] != origin:
            raise ValueError(f"forecast {fid}: invalid RV origin observation")
        contract = contracts[future]
        close = min(start["valid_until_ns"], contract[2])
        if origin >= close:
            raise ValueError(f"forecast {fid}: RV origin outside futures session")
        predicted = nonnegative(row["predicted_variance"])
        score = scores[fid]
        status = score["score_status"]
        if row["status"] == "ok":
            if predicted is None or status not in ISSUED_SCORES:
                raise ValueError(f"forecast {fid}: inconsistent issued RV forecast or score status")
            if not start["valid_return"] or target >= close:
                raise ValueError(f"forecast {fid}: invalid RV return or target outside futures session")
        else:
            expected = "model_not_ready" if row["status"] == "warmup" else row["status"]
            if row["predicted_variance"] or status != expected or status in ISSUED_SCORES:
                raise ValueError(f"forecast {fid}: inconsistent rejected RV forecast or score status")

        stamps = gaps[future]
        i = bisect_right(stamps, origin)
        has_gap = i < len(stamps) and stamps[i] <= target
        actual = fact = None
        if status == "scored":
            actual = nonnegative(score["actual_variance"])
            if actual is None:
                raise ValueError(f"forecast {fid}: invalid actual_variance")
            end = observations.get(score["target_observation_id"])
            if (not end or end["future_id"] != future or end["ts_ns"] != target or not end["valid_return"]
                    or end["valid_until_ns"] != start["valid_until_ns"]):
                raise ValueError(f"forecast {fid}: invalid RV target observation")
            missing = end["last_missing_ns"]
            if has_gap or (missing is not None and missing > origin):
                raise ValueError(f"forecast {fid}: gap in scored RV interval at {stamps[i] if has_gap else missing}")
            stamp = integer(score["fact_ts_ns"], "fact_ts_ns")
            available = integer(score["fact_available_ts_ns"], "fact_available_ts_ns")
            if stamp != target or available != target:
                raise ValueError(f"forecast {fid}: RV fact times must match target")
            fact = (stamp, available, start["valid_until_ns"])
        elif any(score[field] for field in ("actual_variance", "target_observation_id", "fact_ts_ns",
                                             "fact_available_ts_ns")):
            raise ValueError(f"forecast {fid}: unexpected RV fact for {status}")
        elif status == "unfinished_horizon" and (has_gap or feed_end >= target):
            raise ValueError(f"forecast {fid}: unfinished_horizon after RV interval closed")
        elif status == "gap_in_target" and not has_gap:
            raise ValueError(f"forecast {fid}: gap_in_target without a recorded RV gap")
        yield ComparisonPoint(contract, origin, horizon, target, row, score, predicted, actual, fact)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    add_comparison_arguments(parser)
    parser.add_argument("--output", type=Path,
                        help="TSV path (default: metrics_by_future.tsv in the journal or rv_comparison.tsv for --compare)")
    parser.add_argument("--future-id")
    parser.add_argument("--horizon", type=horizon_seconds)
    parser.add_argument("--estimators", nargs="+")
    parser.add_argument("--from-ns", type=lambda value: integer(value, "from-ns"),
                        help="include origins at or after this Unix timestamp in nanoseconds")
    parser.add_argument("--until-ns", type=lambda value: integer(value, "until-ns"),
                        help="include only targets strictly before this Unix timestamp in nanoseconds")
    args = parser.parse_args()
    if args.from_ns is not None and args.until_ns is not None and args.from_ns >= args.until_ns:
        parser.error("--from-ns must be earlier than --until-ns")
    if args.compare is not None:
        return compare_slots(args, "rv", rv_points)
    if args.age_bounds is not None:
        parser.error("--age-bounds requires --compare")
    output = args.output or args.run / "metrics_by_future.tsv"
    try:
        models, groups = load_groups(args.run, args.future_id, args.horizon, args.estimators, args.from_ns, args.until_ns)
        rows = list(metrics(models, groups))
        output.parent.mkdir(parents=True, exist_ok=True)
        with output.open("w", encoding="utf-8", newline="") as stream:
            writer = csv.DictWriter(stream, fieldnames=FIELDS, delimiter="\t", lineterminator="\n")
            writer.writeheader()
            writer.writerows(rows)
    except (OSError, ValueError, TypeError, KeyError) as error:
        print(f"error: {error}", file=sys.stderr)
        return 1
    print(f"RV metrics: {output} ({len(rows)} rows)")
    return 0


if __name__ == "__main__":
    sys.exit(main())
