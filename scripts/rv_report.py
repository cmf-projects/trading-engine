"""Compare futures RV estimators on common scored intervals of the replay."""

import argparse
from collections import Counter, defaultdict
import csv
from dataclasses import dataclass
import json
import math
from pathlib import Path
from statistics import fmean
import sys

from estimator_report import NS, horizon_seconds, indexed, integer, nonnegative, read_rows


REQUIRED = {
    "instruments": {"future_id", "expiry", "last_trade_ns"},
    "forecasts": {"forecast_id", "future_id", "estimator_id", "origin_ts_ns", "target_ts_ns",
                  "horizon_seconds", "predicted_variance", "status", "forecast_compute_ns"},
    "scores": {"forecast_id", "actual_variance", "score_status"},
}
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


def load_groups(directory, future_id=None, horizon=None, estimators=None, from_ns=None, until_ns=None):
    with (directory / "manifest.json").open(encoding="utf-8") as stream:
        manifest = json.load(stream)
    if (not isinstance(manifest, dict) or manifest.get("schema_version") != 1
            or manifest.get("target") != "future_integrated_variance"):
        raise ValueError("expected a version 1 RV estimator manifest")
    instruments = indexed(read_rows(directory, "instruments", REQUIRED), "future_id", "instruments")
    if future_id is not None and future_id not in instruments:
        raise ValueError(f"unknown future_id: {future_id}")
    forecasts = indexed(read_rows(directory, "forecasts", REQUIRED), "forecast_id", "forecasts")
    scores = indexed(read_rows(directory, "scores", REQUIRED), "forecast_id", "scores")
    if scores.keys() != forecasts.keys():
        raise ValueError("scores and forecasts must have the same forecast IDs")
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


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--run", required=True, type=Path)
    parser.add_argument("--output", type=Path, help="TSV path, default: metrics_by_future.tsv in the journal")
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
