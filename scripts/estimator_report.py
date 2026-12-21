"""Report per-option IV or IV surface forecasts from estimator TSV journals.

Example: python3 scripts/estimator_report.py --run dump/run/1/estimator \
    --option-id OPTION_X --horizon 30m --output reports/option.html

The main metrics compare the selected models on identical scored origins/targets.
Coverage and all-sample MAE remain separate. IV levels are fractions in journals;
reported errors are percentage points. Times in the report are explicitly UTC.
"""

import argparse
from collections import Counter, defaultdict
import csv
from dataclasses import dataclass
from datetime import datetime
import html
import json
import math
from pathlib import Path
import statistics
import sys
from zoneinfo import ZoneInfo


NS = 1_000_000_000
METRIC_FIELDS = [
    "option_id", "estimator_id", "horizon_seconds", "n_forecasts", "n_scored",
    "valid_fraction", "n_common", "mae_iv_pp", "rmse_iv_pp", "bias_iv_pp",
    "p95_abs_error_iv_pp", "baseline_mae_iv_pp", "skill_vs_baseline",
    "all_mae_iv_pp", "score_status_counts",
]
REQUIRED = {
    "instruments": {"option_id", "symbol", "underlying_id", "expiry", "strike", "right"},
    "observations": {"observation_id", "ts_ns", "option_id", "iv_mid", "iv_bid", "iv_ask",
                     "option_quote_age_ms", "underlying_quote_age_ms", "status"},
    "forecasts": {"forecast_id", "option_id", "estimator_id", "model_revision", "origin_ts_ns",
                  "target_ts_ns", "horizon_seconds", "origin_observation_id", "predicted_iv", "status"},
    "scores": {"forecast_id", "target_observation_id", "actual_iv", "baseline_predicted_iv", "score_status"},
}


def read_rows(directory, name, required=REQUIRED):
    path = directory / f"{name}.tsv"
    with path.open(encoding="utf-8", newline="") as stream:
        reader = csv.DictReader(stream, delimiter="\t")
        fields = reader.fieldnames or []
        missing = required[name] - set(fields)
        if missing:
            raise ValueError(f"{path}: missing columns: {', '.join(sorted(missing))}")
        if len(fields) != len(set(fields)):
            raise ValueError(f"{path}: duplicate column names")
        rows = list(reader)
    if any(None in row or any(value is None for value in row.values()) for row in rows):
        raise ValueError(f"{path}: malformed TSV row")
    return rows


def number(value):
    if value is None or value == "":
        return None
    try:
        result = float(value)
    except (TypeError, ValueError):
        return None
    return result if math.isfinite(result) else None


def nonnegative(value):
    result = number(value)
    return result if result is not None and result >= 0 else None


def integer(value, label, minimum=0):
    try:
        result = int(value)
    except (TypeError, ValueError) as error:
        raise ValueError(f"{label}: expected an integer, got {value!r}") from error
    if result < minimum:
        raise ValueError(f"{label}: must be at least {minimum}")
    return result


def indexed(rows, key, name):
    result = {}
    for row in rows:
        value = row[key]
        if not value or value in result:
            raise ValueError(f"{name}: empty or duplicate {key}: {value!r}")
        result[value] = row
    return result


def horizon_seconds(value):
    suffixes = {"s": 1, "m": 60, "h": 3600}
    try:
        scale = suffixes.get(value[-1:], 1)
        numeric = value[:-1] if value[-1:] in suffixes else value
        return integer(numeric, "horizon", 1) * scale
    except ValueError as error:
        raise argparse.ArgumentTypeError("use a positive duration, e.g. 300, 5m or 1h") from error


def load_iv_tables(directory, required=REQUIRED):
    instruments = indexed(read_rows(directory, "instruments", required), "option_id", "instruments")
    observations = indexed(read_rows(directory, "observations", required), "observation_id", "observations")
    forecasts = indexed(read_rows(directory, "forecasts", required), "forecast_id", "forecasts")
    scores = indexed(read_rows(directory, "scores", required), "forecast_id", "scores")
    unknown_scores = scores.keys() - forecasts.keys()
    if unknown_scores:
        raise ValueError(f"scores reference unknown forecasts: {next(iter(unknown_scores))}")
    for observation in observations.values():
        observation["ts_ns"] = integer(observation["ts_ns"], "observation ts_ns")
        if observation["option_id"] not in instruments:
            raise ValueError(f"observation references unknown option: {observation['option_id']}")
        for key in ("iv_mid", "iv_bid", "iv_ask", "option_quote_age_ms", "underlying_quote_age_ms"):
            observation[key] = nonnegative(observation[key])
    return instruments, observations, forecasts, scores


COMPARISON_COLUMNS = {
    "request_ts_ns", "last_observation_ts_ns", "observation_age_ns", "model_origin_ts_ns",
    "model_target_ts_ns", "model_status", "consumer_status", "model_prediction",
}


@dataclass(frozen=True)
class ComparisonPoint:
    contract: tuple
    origin: int
    horizon: int
    target: int
    forecast: dict
    score: dict
    predicted: float | None
    actual: float | None
    fact: tuple | None
    baseline: float | None = None
    reused: bool = False


def add_comparison_arguments(parser):
    source = parser.add_mutually_exclusive_group(required=True)
    source.add_argument("--run", type=Path, help="single estimator journal directory")
    source.add_argument("--compare", nargs="+", type=Path, metavar="DIR",
                        help="compare two or more research journals in argument order; --output selects a TSV")
    parser.add_argument("--age-bounds", nargs="+", type=int, metavar="SECONDS",
                        help="inclusive positive upper bounds for observation age (default: 30 60 120); zero is separate")


def comparison_settings(manifest, kind):
    """Match the Open inputs and fact policy, ignoring paths of outputs and model-specific parameters."""
    import tomllib
    if (type(manifest["schema_version"]) is not int or manifest["schema_version"] != 1 or
            manifest["timestamp_units"] != "unix_nanoseconds"):
        raise ValueError("incompatible schema or timestamp units")
    iv = kind in ("iv", "surface")
    target = {"iv": "same_option_future_iv", "surface": "iv_surface", "rv": "future_integrated_variance"}[kind]
    units = "fraction" if iv else "squared_log_return"
    if manifest["target"] != target or manifest["iv_units" if iv else "units"] != units:
        raise ValueError(f"incompatible target or units for {kind}")
    if len(manifest["models"]) != 1 or not manifest["models"][0]["id"]:
        raise ValueError("expected one research model or ensemble per slot")
    rules = (("horizon_clock", "target_matching", "invalid_observation_policy") if iv else
             ("grid", "session_policy", "gap_policy"))
    fields = (*rules, "sample_seconds", "forecast_seconds", "max_quote_age_seconds")
    settings = {name: manifest[name] for name in fields}
    if not all(settings[name] for name in rules):
        raise ValueError("missing fact policy")
    for field in ("sample_seconds", "forecast_seconds", "max_quote_age_seconds"):
        if type(settings[field]) is not int or settings[field] < (0 if field == "max_quote_age_seconds" else 1):
            raise ValueError(f"invalid {field}")
    horizons = manifest["horizons_seconds"]
    if not isinstance(horizons, list) or not horizons or any(type(h) is not int or h <= 0 for h in horizons):
        raise ValueError("invalid horizons_seconds")
    # EstimatorFeed writes unquoted metadata lines followed by effective TOML.
    source = manifest["provenance"]
    for tag in (("source_revision", "raw_iv_model", "discount") if iv else ("source_revision", "raw_rv_price")):
        line, _, source = source.partition("\n")
        key, _, value = line.partition("=")
        if key != tag or not value:
            raise ValueError(f"incompatible provenance: missing {tag}")
        settings[tag] = value
    config = tomllib.loads(source)
    if config["run"]["task"] != "estimator" or config["estimator"]["target"] != kind:
        raise ValueError("incompatible run.task or estimator.target")
    for name in ("fut_dataset", "opt_dataset", "class_code", "tick_size", "step_ns", "md_lag_ns",
                 "delta_ns", "market_time"):
        settings[name] = config[name]
    if not settings["fut_dataset"] or not settings["opt_dataset"]:
        raise ValueError("missing dataset source")
    for name in ("timezone", "open_minute", "close_minute", "weekdays_only", "closed_dates"):
        if name not in settings["market_time"]:
            raise ValueError(f"missing market_time.{name}")
    start = config["estimator"].get("start", "cold")
    if start not in ("cold", "resume"):
        raise ValueError("invalid estimator.start")
    if kind == "surface":
        if start != "cold" or config["estimator"].get("learning", "frozen") != "frozen":
            raise ValueError("expected cold, frozen surface estimator")
        settings["surface_k"] = manifest["surface_k"]
        if config["estimator"].get("surface_k", settings["surface_k"]) != settings["surface_k"]:
            raise ValueError("surface_k disagrees with provenance")
    return settings, start == "resume"


def check_request(point, model, horizons):
    row = point.forecast
    if (row["estimator_id"] != model or point.horizon not in horizons or
            point.origin + point.horizon * NS != point.target):
        raise ValueError("incompatible estimator ID or target time")
    request = integer(row["request_ts_ns"], "request_ts_ns")
    if request != point.origin:
        raise ValueError("request_ts_ns disagrees with journal origin")
    last = row["last_observation_ts_ns"]
    age = row["observation_age_ns"]
    if bool(last) != bool(age) or (last and request - integer(last, "last_observation_ts_ns") !=
                                  integer(age, "observation_age_ns")):
        raise ValueError("inconsistent observation age")
    available = row["model_status"] == "ok"
    accepted = row["consumer_status"] == "accepted"
    if not row["model_status"] or not row["consumer_status"] or not row["status"]:
        raise ValueError("missing forecast status")
    if available != (nonnegative(row["model_prediction"]) is not None) or (
            accepted != (row["status"] == "ok") or accepted != (point.predicted is not None)):
        raise ValueError("inconsistent forecast status or model prediction")
    if accepted:
        if not available or float(row["model_prediction"]) != point.predicted:
            raise ValueError("inconsistent accepted prediction")
        if (integer(row["model_origin_ts_ns"], "model_origin_ts_ns") != point.origin or
                integer(row["model_target_ts_ns"], "model_target_ts_ns") != point.target):
            raise ValueError("incompatible model forecast interval")
    elif row["consumer_status"] == "model_refusal":
        if available or row["status"] != row["model_status"]:
            raise ValueError("inconsistent model refusal")
    elif row["status"] != row["consumer_status"]:
        raise ValueError("inconsistent consumer refusal")


def age_bucket(row, bounds):
    if not row["observation_age_ns"]:
        return "unknown"
    age = int(row["observation_age_ns"])
    if age == 0:
        return "0"
    lower = 0
    for upper in bounds:
        if age <= upper * NS:
            return f"({lower},{upper}]"
        lower = upper
    return f">{lower}"


def error_metrics(points, kind):
    scale, suffix = (100, "iv_pp") if kind == "iv" else (1, "variance")
    errors = [(p.predicted - p.actual) * scale for p in points]
    # Squaring an already small variance error can underflow even if its
    # root mean square is representable. Normalize before squaring.
    peak = max(map(abs, errors), default=None)
    rmse = peak * math.sqrt(statistics.fmean((e / peak) ** 2 for e in errors)) if peak else peak
    return {
        f"mae_{suffix}": statistics.fmean(map(abs, errors)) if errors else None,
        f"rmse_{suffix}": rmse,
        f"bias_{suffix}": statistics.fmean(errors) if errors else None,
    }


def iv_comparison(points):
    def baseline(sample):
        return statistics.fmean(abs(p.baseline - p.actual) * 100 for p in sample) if sample else None

    fresh = [p for p in points if not p.reused]
    return {
        "baseline_mae_iv_pp": baseline(points),
        "n_reused": len(points) - len(fresh),
        "reused_fraction": (len(points) - len(fresh)) / len(points) if points else None,
        "n_common_no_reuse": len(fresh),
        **{f"{key}_no_reuse": value for key, value in error_metrics(fresh, "iv").items()},
        "baseline_mae_iv_pp_no_reuse": baseline(fresh),
    }


def rv_comparison(points, qlike_indices):
    return {
        "n_zero_actual": sum(p.actual == 0 for p in points),
        "n_common_qlike": len(qlike_indices),
        "qlike": statistics.fmean(math.log(points[i].predicted) + points[i].actual / points[i].predicted
                                  for i in qlike_indices) if qlike_indices else None,
    }


def comparison_rows(kind, slots, instrument, horizon, session, bucket, samples):
    # Compute membership once for the whole selection, before reporting any slot.
    scored = [{key for key, p in sample.items() if p.actual is not None} for sample in samples]
    common = sorted(set.intersection(*scored))
    qlike_indices = []
    if kind == "rv":
        for i, key in enumerate(common):
            if all(s[key].predicted > 0 and math.isfinite(s[key].actual / s[key].predicted) for s in samples):
                qlike_indices.append(i)

    for index, ((directory, model), sample) in enumerate(zip(slots, samples, strict=True)):
        n = len(sample)
        model_losses = Counter(p.forecast["model_status"] for p in sample.values()
                               if p.forecast["model_status"] != "ok")
        consumer_losses = Counter(p.forecast["consumer_status"] for p in sample.values()
                                  if p.forecast["model_status"] == "ok" and p.predicted is None)
        # A consumer restriction can also coincide with a model refusal.
        consumers = Counter(p.forecast["consumer_status"] for p in sample.values())
        scores = Counter(p.score["score_status"] for p in sample.values())
        available = n - model_losses.total()
        issued = available - consumer_losses.total()
        checked = len(scored[index])
        points = [sample[key] for key in common]
        yield {
            "slot": index + 1, "journal": str(directory), "estimator_id": model,
            "instrument": instrument, "horizon_seconds": horizon, "session": session, "age_bucket": bucket,
            "n_forecasts": n, "n_available": available, "n_issued": issued, "n_scored": checked,
            "available_fraction": available / n if n else None, "issued_fraction": issued / n if n else None,
            "valid_fraction": checked / n if n else None,
            "n_model_refusals": model_losses.total(), "n_consumer_refusals": consumer_losses.total(),
            "model_refusals": json.dumps(model_losses, sort_keys=True),
            "consumer_refusals": json.dumps(consumer_losses, sort_keys=True),
            "consumer_status_counts": json.dumps(consumers, sort_keys=True),
            "score_status_counts": json.dumps(scores, sort_keys=True),
            "n_common": len(common),
            **error_metrics(points, kind),
            **(iv_comparison(points) if kind == "iv" else rv_comparison(points, qlike_indices)),
        }


def check_comparison(args):
    if len(args.compare) < 2 or len(set(d.resolve() for d in args.compare)) != len(args.compare):
        raise ValueError("--compare requires at least two distinct journal directories")
    if args.estimators:
        raise ValueError("select slots by directory with --compare, without --estimators")


def compare_journals(args, kind, load_points):
    check_comparison(args)
    bounds = args.age_bounds or [30, 60, 120]
    if bounds[0] <= 0 or sorted(set(bounds)) != bounds:
        raise ValueError("--age-bounds requires strictly increasing positive seconds")
    selected = args.option_id if kind == "iv" else args.future_id
    slots, contracts, facts = [], {}, {}
    samples = defaultdict(lambda: [{} for _ in args.compare])
    for index, directory in enumerate(args.compare):
        try:
            manifest = read_manifest(directory)
            settings, resumed = comparison_settings(manifest, kind)
            if index == 0:
                reference = settings
                zone = ZoneInfo(settings["market_time"]["timezone"])
            elif differences := [name for name in reference if reference[name] != settings[name]]:
                raise ValueError("incompatible conditions: " + ", ".join(differences))
            model = manifest["models"][0]["id"]
            slots.append((directory, model))
            for p in load_points(directory, manifest, resumed=resumed):
                instrument = p.contract[0]
                if (selected is not None and instrument != selected) or (args.horizon and p.horizon != args.horizon):
                    continue
                if kind == "rv" and ((args.from_ns is not None and p.origin < args.from_ns) or
                                     (args.until_ns is not None and p.target >= args.until_ns)):
                    continue
                if contracts.setdefault(instrument, p.contract) != p.contract:
                    raise ValueError(f"incompatible contract for {instrument}")
                check_request(p, model, manifest["horizons_seconds"])
                key = (instrument, p.horizon, p.origin, p.target)
                sample = samples[instrument, p.horizon][index]
                if p.origin in sample:
                    raise ValueError(f"duplicate forecast at {key}")
                sample[p.origin] = p
                if p.actual is not None:
                    # Even when a third slot has no score, two conflicting facts are an error.
                    fact = (p.fact, p.actual, p.baseline, p.reused)
                    if facts.setdefault(key, fact) != fact:
                        raise ValueError(f"different facts at {key}")
        except (KeyError, ValueError, TypeError, IndexError, AttributeError) as error:
            raise ValueError(f"{directory}: {error}") from error
    if not samples:
        raise ValueError("no forecasts for the selected comparison")

    for (instrument, horizon), series in sorted(samples.items()):
        yield from comparison_rows(kind, slots, instrument, horizon, "all", "all", series)
        slices = defaultdict(lambda: [{} for _ in slots])
        for i, sample in enumerate(series):
            for origin, point in sample.items():
                day = datetime.fromtimestamp(origin // NS, zone).date().isoformat()
                slices[day, "all"][i][origin] = point
                slices["all", age_bucket(point.forecast, bounds)][i][origin] = point
        for (day, age), subset in sorted(slices.items()):
            yield from comparison_rows(kind, slots, instrument, horizon, day, age, subset)


def write_summary(output, rows):
    output.parent.mkdir(parents=True, exist_ok=True)
    with output.open("w", encoding="utf-8", newline="") as stream:
        writer = csv.DictWriter(stream, fieldnames=list(rows[0]), delimiter="\t", lineterminator="\n")
        writer.writeheader()
        writer.writerows(rows)


def compare_slots(args, kind, load_points):
    output = args.output or Path(f"{kind}_comparison.tsv")
    try:
        rows = list(compare_journals(args, kind, load_points))
        write_summary(output, rows)
    except (OSError, ValueError, csv.Error, OverflowError) as error:
        print(f"error: {error}", file=sys.stderr)
        return 1
    print(f"{kind.upper()} comparison: {output} ({len(rows)} rows)")
    return 0


def read_manifest(directory):
    with (directory / "manifest.json").open(encoding="utf-8") as stream:
        manifest = json.load(stream)
    if not isinstance(manifest, dict):
        raise ValueError("manifest.json must contain an object")
    return manifest


def surface_rows(args, first_manifest):
    from surface_report import REQUIRED as surface_columns, load_points, summary_rows

    if args.compare:
        check_comparison(args)
    if args.option_id is not None or args.age_bounds is not None or args.estimators:
        raise ValueError("--option-id, --age-bounds and --estimators do not apply to surfaces")
    slots, contracts = [], {}
    for directory in args.compare or [args.run]:
        try:
            manifest = read_manifest(directory) if slots else first_manifest
            settings, _ = comparison_settings(manifest, "surface")
            if not slots:
                reference = settings
            elif differences := [name for name in reference if reference[name] != settings[name]]:
                raise ValueError("incompatible conditions: " + ", ".join(differences))
            tables = {name: read_rows(directory, name, surface_columns) for name in surface_columns}
            for name, key in (("observations", "observation_id"), ("forecasts", "forecast_id"), ("scores", "forecast_id")):
                tables[name] = indexed(tables[name], key, name)
            sample = load_points(manifest, contracts, **tables)
            slots.append((directory, manifest["models"][0]["id"], sample))
        except (KeyError, ValueError, TypeError, IndexError, AttributeError) as error:
            raise ValueError(f"{directory}: {error}") from error
    for row, points in summary_rows(slots, args.horizon):
        yield {**row, **error_metrics(points, "iv")}


def load_run(directory, option_id=None, horizon=None, estimators=None, *, manifest=None):
    if manifest is None:
        manifest = read_manifest(directory)
    if type(manifest.get("schema_version")) is not int or manifest["schema_version"] != 1:
        raise ValueError("unsupported estimator manifest schema_version; expected 1")
    instruments, observations, forecasts, scores = load_iv_tables(directory)
    available_models = sorted({row["estimator_id"] for row in forecasts.values()})
    models = list(dict.fromkeys(estimators or available_models))
    if estimators and set(models) - set(available_models):
        raise ValueError("unknown estimators: " + ", ".join(sorted(set(models) - set(available_models))))
    if option_id is not None and option_id not in instruments:
        raise ValueError(f"unknown option_id: {option_id}")
    points = []
    seen = set()
    for forecast in forecasts.values():
        option = forecast["option_id"]
        if option not in instruments:
            raise ValueError(f"forecast references unknown option: {option}")
        origin = integer(forecast["origin_ts_ns"], "origin_ts_ns")
        target = integer(forecast["target_ts_ns"], "target_ts_ns")
        duration = integer(forecast["horizon_seconds"], "horizon_seconds", 1)
        if target - origin != duration * NS:
            raise ValueError(f"forecast {forecast['forecast_id']}: target does not match origin + horizon")
        key = (option, forecast["estimator_id"], origin, target)
        if key in seen:
            raise ValueError(f"duplicate forecast coordinate: {key}")
        seen.add(key)
        if ((option_id is not None and option != option_id) or
                (horizon is not None and duration != horizon) or forecast["estimator_id"] not in models):
            continue
        predicted = nonnegative(forecast["predicted_iv"])
        score = scores.get(forecast["forecast_id"], {})
        status = score.get("score_status", "unscored")
        origin_observation = observations.get(forecast["origin_observation_id"])
        target_observation = observations.get(score.get("target_observation_id", ""))
        if origin_observation is None:
            raise ValueError(f"forecast {forecast['forecast_id']}: unknown origin observation")
        if origin_observation["option_id"] != option or origin_observation["ts_ns"] > origin:
            raise ValueError(f"forecast {forecast['forecast_id']}: invalid origin observation")
        actual = nonnegative(score.get("actual_iv"))
        baseline = nonnegative(score.get("baseline_predicted_iv"))
        if status == "scored":
            if target_observation is None:
                raise ValueError(f"forecast {forecast['forecast_id']}: unknown target observation")
            if target_observation["option_id"] != option or target_observation["ts_ns"] > target:
                raise ValueError(f"forecast {forecast['forecast_id']}: target observation is another option or in the future")
            origin_iv = origin_observation["iv_mid"]
            target_iv = target_observation["iv_mid"]
            valid = (forecast["status"] == "ok" and target_observation["status"] == "ok" and
                     origin_observation["status"] == "ok" and
                     all(value is not None for value in (predicted, actual, baseline, origin_iv, target_iv)))
            if not valid:
                status = "invalid_score"
            elif not (math.isclose(actual, target_iv, rel_tol=1e-10, abs_tol=1e-12) and
                      math.isclose(baseline, origin_iv, rel_tol=1e-10, abs_tol=1e-12)):
                raise ValueError(f"forecast {forecast['forecast_id']}: score does not match market observations")
        point = dict(forecast)
        point.update(origin_ts_ns=origin, target_ts_ns=target, horizon_seconds=duration,
                     predicted_iv=predicted, actual_iv=actual, baseline_predicted_iv=baseline,
                     score_status=status, target_observation_id=score.get("target_observation_id", ""),
                     actual_observation_ts_ns=target_observation["ts_ns"] if target_observation else None,
                     error_iv_pp=(predicted - actual) * 100 if status == "scored" else None,
                     baseline_abs_error_iv_pp=abs(baseline - actual) * 100 if status == "scored" else None)
        points.append(point)
    points.sort(key=lambda p: (p["option_id"], p["horizon_seconds"], p["target_ts_ns"], p["estimator_id"]))
    selected_options = {point["option_id"] for point in points}
    if option_id is not None:
        selected_options.add(option_id)
    market = [row for row in observations.values() if row["option_id"] in selected_options]
    market.sort(key=lambda row: (row["option_id"], row["ts_ns"]))
    return {"manifest": manifest, "instruments": [instruments[key] for key in sorted(selected_options)],
            "observations": market, "points": points, "models": models}


def iv_fresh(row, target, max_age):
    remaining = max_age - (target - row["ts_ns"])
    close = integer(row["valid_until_ns"], "valid_until_ns")
    return (row["status"] == "ok" and row["iv_mid"] is not None and (not close or target < close)
            and all(row[name] is not None and row[name] <= remaining / 1_000_000
                    for name in ("option_quote_age_ms", "underlying_quote_age_ms")))


def iv_points(directory, manifest, *, resumed=False):
    """Resolve journal-local identifiers and validate the latest IV at each target."""
    required = {
        "instruments": REQUIRED["instruments"] | {"expiry_ns"},
        "observations": REQUIRED["observations"] | {"underlying_id", "valid_until_ns"},
        "forecasts": REQUIRED["forecasts"] | COMPARISON_COLUMNS,
        "scores": REQUIRED["scores"] | {"reused_origin", "fact_ts_ns", "fact_available_ts_ns"},
    }
    instruments, observations, forecasts, scores = load_iv_tables(directory, required)
    if scores.keys() != forecasts.keys():
        raise ValueError("scores and forecasts must have the same forecast IDs")
    contracts = {}
    for option, row in instruments.items():
        strike = nonnegative(row["strike"])
        if not row["symbol"] or not strike or row["right"] not in ("C", "P"):
            raise ValueError(f"invalid IV contract metadata for {option}")
        contracts[option] = (row["symbol"], row["underlying_id"], integer(row["expiry"], "expiry", 1),
                             strike, row["right"], integer(row["expiry_ns"], "expiry_ns", 1))

    # Invalid snapshots also supersede the previous measurement.
    previous = None
    # Settle runs for all options even after one disappeared from the feed.
    latest = max((row["ts_ns"] for row in observations.values()), default=0)
    for row in sorted(observations.values(), key=lambda obs: (obs["option_id"], obs["ts_ns"])):
        option = row["option_id"]
        underlying = row["underlying_id"]
        if (row["status"] == "ok" and not underlying) or (underlying and underlying != contracts[option][1]):
            raise ValueError(f"invalid underlying in IV observation {row['observation_id']}")
        if previous and previous["option_id"] == option:
            if previous["ts_ns"] == row["ts_ns"]:
                raise ValueError(f"duplicate observation for {option} at {row['ts_ns']}")
            previous["next_ns"] = row["ts_ns"]
        previous = row

    max_age = manifest["max_quote_age_seconds"] * NS
    for fid, row in forecasts.items():
        option = row["option_id"]
        origin = integer(row["origin_ts_ns"], "origin_ts_ns")
        target = integer(row["target_ts_ns"], "target_ts_ns")
        horizon = integer(row["horizon_seconds"], "horizon_seconds", 1)
        start = observations.get(row["origin_observation_id"])
        if not start or start["option_id"] != option or start["ts_ns"] != origin:
            raise ValueError(f"forecast {fid}: invalid IV origin observation")
        contract = contracts[option]
        predicted = nonnegative(row["predicted_iv"])
        score = scores[fid]
        status = score["score_status"]
        baseline = nonnegative(score["baseline_predicted_iv"])
        if row["status"] == "ok":
            if predicted is None or status not in {"scored", "missing_target_quote", "session_closed",
                                                   "unfinished_horizon"}:
                raise ValueError(f"forecast {fid}: inconsistent issued IV forecast or score status")
            if target >= contract[-1] or not iv_fresh(start, origin, max_age) or baseline != start["iv_mid"]:
                raise ValueError(f"forecast {fid}: invalid IV expiry, origin observation or baseline")
        else:
            expected = "model_not_ready" if row["status"] == "warmup" else row["status"]
            if row["predicted_iv"] or status != expected:
                raise ValueError(f"forecast {fid}: inconsistent rejected IV forecast or score status")

        # Settle records the latest candidate even when MatchIv rejects it.
        candidate = observations.get(score["target_observation_id"])
        if status == "unfinished_horizon" and latest >= target:
            raise ValueError(f"forecast {fid}: unfinished IV horizon already reached")
        if row["status"] == "ok" and status != "unfinished_horizon":
            if (not candidate or candidate["option_id"] != option or candidate["ts_ns"] > target
                    or candidate.get("next_ns", target + 1) <= target):
                raise ValueError(f"forecast {fid}: invalid IV target observation")
            close = integer(candidate["valid_until_ns"], "valid_until_ns")
            if close and target >= close:
                expected = "session_closed"
            elif iv_fresh(candidate, target, max_age):
                expected = "scored"
            else:
                expected = "missing_target_quote"
            if status != expected:
                raise ValueError(f"forecast {fid}: invalid IV fact status {status}, expected {expected}")
        elif score["target_observation_id"] or status == "scored":
            raise ValueError(f"forecast {fid}: unexpected IV target observation")
        actual = fact = None
        reused = False
        if status == "scored":
            actual = nonnegative(score["actual_iv"])
            if actual != candidate["iv_mid"]:
                raise ValueError(f"forecast {fid}: invalid IV fact or target observation")
            stamp = integer(score["fact_ts_ns"], "fact_ts_ns")
            available = integer(score["fact_available_ts_ns"], "fact_available_ts_ns")
            # Finish can settle the last horizon without a subsequent snapshot.
            settled = target if stamp == target else candidate.get("next_ns")
            if stamp != candidate["ts_ns"] or available < target or (settled is not None and available != settled):
                raise ValueError(f"forecast {fid}: invalid IV fact times")
            reused = row["origin_observation_id"] == score["target_observation_id"]
            if score["reused_origin"] != str(int(reused)):
                raise ValueError(f"forecast {fid}: inconsistent reused_origin")
            fact = (actual, stamp, available)
        elif any(score[field] for field in ("actual_iv", "reused_origin", "fact_ts_ns", "fact_available_ts_ns")):
            raise ValueError(f"forecast {fid}: unexpected IV fact for {status}")
        yield ComparisonPoint(contract, origin, horizon, target, row, score, predicted, actual, fact, baseline, reused)


def percentile(values, quantile):
    ordered = sorted(values)
    index = (len(ordered) - 1) * quantile
    lower = math.floor(index)
    upper = math.ceil(index)
    return ordered[lower] + (ordered[upper] - ordered[lower]) * (index - lower)


def compute_metrics(points, models):
    grouped = defaultdict(list)
    cohorts = set()
    for point in points:
        group = (point["option_id"], point["horizon_seconds"])
        cohorts.add(group)
        grouped[(*group, point["estimator_id"])].append(point)
    result = []
    for option, horizon in sorted(cohorts):
        valid = {}
        for model in models:
            valid[model] = {(p["origin_ts_ns"], p["target_ts_ns"]): p
                            for p in grouped[option, horizon, model] if p["score_status"] == "scored"}
        common = set.intersection(*(set(valid[model]) for model in models)) if models else set()
        # A common timestamp must also refer to the same market measurement.
        for key in common:
            identities = {valid[model][key]["target_observation_id"] for model in models}
            if len(identities) != 1:
                raise ValueError("models were scored against different observations at a common target")
        for model in models:
            forecasts = grouped[option, horizon, model]
            scored = list(valid[model].values())
            shared = [valid[model][key] for key in sorted(common)]
            errors = [p["error_iv_pp"] for p in shared]
            absolute = [abs(error) for error in errors]
            mae = statistics.mean(absolute) if absolute else None
            baseline = statistics.mean(p["baseline_abs_error_iv_pp"] for p in shared) if shared else None
            result.append({
                "option_id": option, "estimator_id": model, "horizon_seconds": horizon,
                "n_forecasts": len(forecasts), "n_scored": len(scored),
                "valid_fraction": len(scored) / len(forecasts) if forecasts else None,
                "n_common": len(common), "mae_iv_pp": mae,
                "rmse_iv_pp": math.sqrt(statistics.mean(e * e for e in errors)) if errors else None,
                "bias_iv_pp": statistics.mean(errors) if errors else None,
                "p95_abs_error_iv_pp": percentile(absolute, .95) if absolute else None,
                "baseline_mae_iv_pp": baseline,
                "skill_vs_baseline": 1 - mae / baseline if baseline is not None and baseline > 0 else None,
                "all_mae_iv_pp": statistics.mean(abs(p["error_iv_pp"]) for p in scored) if scored else None,
                "score_status_counts": dict(sorted(Counter(p["score_status"] for p in forecasts).items())),
            })
    return result


def write_metrics(path, metrics):
    with path.open("w", encoding="utf-8", newline="") as stream:
        writer = csv.DictWriter(stream, METRIC_FIELDS, delimiter="\t", lineterminator="\n")
        writer.writeheader()
        for row in metrics:
            writer.writerow({**row, "score_status_counts": json.dumps(row["score_status_counts"], ensure_ascii=False)})


def browser_payload(run, metrics):
    # Never transport nanosecond timestamps as JS numbers (epoch ns exceed 2**53).
    def point(row):
        result = dict(row)
        for key in ("origin_ts_ns", "target_ts_ns", "actual_observation_ts_ns"):
            value = row[key]
            result[key] = str(value) if value is not None else None
            result[key.removesuffix("_ns") + "_ms"] = value // 1_000_000 if value is not None else None
        return result
    observations = []
    for row in run["observations"]:
        observations.append({**row, "ts_ns": str(row["ts_ns"]), "ts_ms": row["ts_ns"] // 1_000_000})
    return {**run, "observations": observations, "points": [point(row) for row in run["points"]], "metrics": metrics}


HTML = r'''<!doctype html>
<html lang="ru"><head><meta charset="utf-8"><meta name="viewport" content="width=device-width, initial-scale=1">
<title>IV — отчёт по прогнозам</title>
<style>
:root{color-scheme:light dark;--bg:#f8fafc;--fg:#172033;--muted:#526174;--grid:#d4dce7;--surface:#fff;--actual:#1f2937;--band:#64748b26;--bad:#b42318}
@media(prefers-color-scheme:dark){:root{--bg:#10151d;--fg:#e4eaf3;--muted:#abb7c8;--grid:#39465a;--surface:#192231;--actual:#ecf2fa;--band:#94a3b826;--bad:#ff9d96}}
*{box-sizing:border-box}body{margin:0;background:var(--bg);color:var(--fg);font:15px/1.5 system-ui,sans-serif}main{max-width:1280px;margin:auto;padding:24px}h1{font-size:25px;margin:0 0 8px}h2{font-size:19px;margin:26px 0 8px}p{margin:8px 0}.muted{color:var(--muted)}.toolbar{display:flex;flex-wrap:wrap;gap:16px;margin:20px 0}label{display:flex;flex-direction:column;gap:4px}select,button{font:inherit;background:var(--surface);color:var(--fg);border:1px solid var(--grid);border-radius:5px;padding:7px}button{cursor:pointer}button:focus-visible,select:focus-visible,a:focus-visible{outline:3px solid #768dce}a{color:inherit}.scroll{overflow:auto}table{border-collapse:collapse;width:100%;font-size:13px}th,td{padding:8px;border-bottom:1px solid var(--grid);text-align:right;white-space:nowrap}th:first-child,td:first-child,th:nth-child(2),td:nth-child(2){text-align:left}th button{border:0;background:none;padding:0}.chart{width:100%;height:260px;display:block;background:var(--surface)}.chart text{fill:var(--muted);font:12px system-ui,sans-serif}.legend{display:flex;gap:16px;flex-wrap:wrap;margin:10px 0}.legend label{display:inline-flex;flex-direction:row;align-items:center;gap:6px}fieldset{border:0;padding:0;margin:16px 0}legend{font-weight:500}.swatch{width:22px;height:3px;display:inline-block}.detail{padding:12px;background:var(--surface);min-height:75px;overflow-wrap:anywhere}details{margin-top:16px}pre{white-space:pre-wrap;overflow-wrap:anywhere;font-size:12px}.status{color:var(--bad)}.sample-control{max-width:100%}.sample-control select{max-width:100%}#cohort-note{font-weight:500}#empty{padding:16px;background:var(--surface)}[hidden]{display:none!important}@media(max-width:600px){main{padding:12px}h1{font-size:21px}.toolbar{display:grid;grid-template-columns:minmax(0,1fr)}select{max-width:100%}}
</style></head><body><main>
<h1>Прогноз IV по опционам</h1>
<p class="muted">__RUN_LABEL__ · Все даты и время на графиках — UTC. IV — %, ошибки — процентные пункты.</p>
<p>Прогнозы стоят в целевом времени. Рыночная IV рассчитывается из котировок; полоса bid–ask показывает спред, а не доверительный интервал.</p>
<fieldset id="model-controls"><legend>Модели для сравнения</legend><div id="legend" class="legend"></div></fieldset>
<p id="empty" hidden>Нет прогнозов для выбранных условий. Метрики недоступны; это не нулевая ошибка модели.</p>
<details id="overview"><summary id="overview-summary">Метрики по контрактам</summary>
<p class="muted">Основные ошибки рассчитаны на общих проверенных моментах всех выбранных моделей. «Все MAE» и покрытие используют собственные наблюдения модели. Нет общих точек — нет рейтинга. Перекрывающиеся горизонты не являются независимыми проверками.</p>
<div class="scroll"><table id="metrics"><thead><tr>
<th><button data-sort="option_id">Опцион</button></th><th><button data-sort="estimator_id">Модель</button></th><th><button data-sort="horizon_seconds">Горизонт, с</button></th>
<th>Проверено / выпущено</th><th><button data-sort="valid_fraction">Покрытие</button></th><th><button data-sort="n_common">Общих</button></th>
<th><button data-sort="mae_iv_pp">MAE</button></th><th><button data-sort="rmse_iv_pp">RMSE</button></th><th><button data-sort="bias_iv_pp">Bias</button></th><th>P95</th><th>Baseline MAE</th><th>Улучшение</th><th>Все MAE</th><th>Статусы</th>
</tr></thead><tbody></tbody></table></div></details>
<div class="toolbar"><label>Опцион<select id="option"></select></label><label>Горизонт<select id="horizon"></select></label></div>
<section id="charts"><p id="instrument" class="muted"></p><p id="cohort-note"></p>
<h2>Прогноз и фактическая IV</h2><svg id="iv-chart" class="chart" role="img" aria-label="Рыночная IV и прогнозы в целевом времени"></svg>
<p class="muted">Сплошная нейтральная линия — рыночные наблюдения; точки — факты, использованные при проверке. Если факт взят as-of, его исходное время видно в деталях.</p>
<h2>Ошибка прогноза</h2><svg id="error-chart" class="chart" role="img" aria-label="Прогноз минус фактическая IV, процентные пункты"></svg>
<h2>Качество котировок</h2><svg id="quality-chart" class="chart" role="img" aria-label="Возраст опционных котировок и пропущенные наблюдения"></svg>
<p class="muted">Возраст опционной котировки — секунды; крестики внизу — непригодные наблюдения. IV-спред и возраст фьючерса доступны в деталях.</p>
<label class="sample-control">Прогноз для разбора<select id="sample"></select></label><div id="detail" class="detail" aria-live="polite"></div>
<h2>Крупнейшие промахи на выбранном опционе</h2><div class="scroll"><table id="worst"><thead><tr><th>Модель</th><th>Прогноз выпущен, UTC</th><th>Цель, UTC</th><th>Прогноз IV</th><th>Факт IV</th><th>Ошибка, п.п.</th><th>Baseline |ошибка|</th></tr></thead><tbody></tbody></table></div>
</section><details><summary>Конфигурация и источник данных</summary><pre id="manifest"></pre></details>
<script type="application/json" id="report-data">__PAYLOAD__</script>
<script>
"use strict";
const data = JSON.parse(document.getElementById("report-data").textContent);
const element = id => document.getElementById(id);
const palette = ["#2674d9","#d97706","#16826b","#a855d8","#dd4d75","#6e75bb","#63820b"];
const modelColor = model => palette[data.models.indexOf(model) % palette.length];
const finite = value => typeof value === "number" && Number.isFinite(value);
const fmt = (value,digits=3) => finite(value) ? value.toFixed(digits) : "—";
const time = value => finite(value) ? new Date(value).toISOString().replace("T"," ").replace(".000Z","") : "—";
const shortTime = value => new Date(value).toISOString().slice(11,19);
const formatPct = value => finite(value) ? fmt(value*100,1)+"%" : "—";
function cell(row,value){const td=document.createElement("td");td.textContent=value;row.append(td);return td;}
function selectOption(select,value,label){const option=document.createElement("option");option.value=value;option.textContent=label;select.append(option);}
const observationById = new Map(data.observations.map(row=>[row.observation_id,row]));
// BEGIN METRICS_FUNCTION
function metricsForModels(points, models) {
 const selected = new Set(models), cohorts = new Map();
 for (const point of points) {
  if (!selected.has(point.estimator_id)) continue;
  const key = JSON.stringify([point.option_id, point.horizon_seconds]);
  if (!cohorts.has(key)) cohorts.set(key, new Map(models.map(model => [model, []])));
  cohorts.get(key).get(point.estimator_id).push(point);
 }
 const mean = values => values.length ? values.reduce((sum, value) => sum + value, 0) / values.length : null;
 const percentile95 = values => {
  if (!values.length) return null;
  const sorted = [...values].sort((a, b) => a - b), index = (sorted.length - 1) * .95;
  return sorted[Math.floor(index)] + (sorted[Math.ceil(index)] - sorted[Math.floor(index)]) * (index - Math.floor(index));
 };
 const result = [];
 for (const [key, group] of cohorts) {
  const [option, horizon] = JSON.parse(key), valid = new Map();
  for (const model of models) valid.set(model, new Map(group.get(model)
   .filter(point => point.score_status === "scored")
   .map(point => [JSON.stringify([point.origin_ts_ns, point.target_ts_ns]), point])));
  const common = models.length ? [...valid.get(models[0]).keys()]
   .filter(coordinate => models.every(model => valid.get(model).has(coordinate))) : [];
  for (const coordinate of common) {
   if (new Set(models.map(model => valid.get(model).get(coordinate).target_observation_id)).size !== 1)
    throw new Error("Models were scored against different observations at a common target");
  }
  for (const model of models) {
   const forecasts = group.get(model), scored = [...valid.get(model).values()];
   const shared = common.map(coordinate => valid.get(model).get(coordinate));
   const errors = shared.map(point => point.error_iv_pp), absolute = errors.map(Math.abs);
   const mae = mean(absolute), baseline = mean(shared.map(point => point.baseline_abs_error_iv_pp));
   const counts = new Map();
   for (const point of forecasts) counts.set(point.score_status, (counts.get(point.score_status) || 0) + 1);
   result.push({option_id: option, estimator_id: model, horizon_seconds: horizon,
    n_forecasts: forecasts.length, n_scored: scored.length,
    valid_fraction: forecasts.length ? scored.length / forecasts.length : null,
    n_common: common.length, mae_iv_pp: mae,
    rmse_iv_pp: errors.length ? Math.sqrt(mean(errors.map(value => value * value))) : null,
    bias_iv_pp: mean(errors), p95_abs_error_iv_pp: percentile95(absolute),
    baseline_mae_iv_pp: baseline,
    skill_vs_baseline: baseline !== null && baseline > 0 ? 1 - mae / baseline : null,
    all_mae_iv_pp: mean(scored.map(point => Math.abs(point.error_iv_pp))),
    score_status_counts: Object.fromEntries([...counts].sort(([a], [b]) => a.localeCompare(b)))});
  }
 }
 return result;
}
// END METRICS_FUNCTION
let activeModels=[...data.models], activeMetrics=data.metrics;
let metricSort="mae_iv_pp", sortAscending=true, selectedPoints=[], selectedObservations=[];
function renderMetrics(){
 const rows=[...activeMetrics].sort((a,b)=>{const av=a[metricSort],bv=b[metricSort];if(av===null)return bv===null?0:1;if(bv===null)return -1;return (typeof av==="number"?av-bv:String(av).localeCompare(String(bv)))*(sortAscending?1:-1);});
 element("overview-summary").textContent=`Метрики по контрактам · строк: ${activeMetrics.length}`;
 const body=element("metrics").querySelector("tbody");body.replaceChildren();
 for(const item of rows){const row=document.createElement("tr");const td=cell(row,"");const button=document.createElement("button");button.textContent=item.option_id;button.addEventListener("click",()=>{element("option").value=item.option_id;populateHorizons(item.horizon_seconds);renderSelected();element("overview").open=false;element("iv-chart").scrollIntoView({block:"center"});});td.append(button);
 cell(row,item.estimator_id);cell(row,item.horizon_seconds);cell(row,`${item.n_scored} / ${item.n_forecasts}`);cell(row,formatPct(item.valid_fraction));cell(row,item.n_common);
 for(const key of ["mae_iv_pp","rmse_iv_pp","bias_iv_pp","p95_abs_error_iv_pp","baseline_mae_iv_pp"])cell(row,fmt(item[key]));cell(row,formatPct(item.skill_vs_baseline));cell(row,fmt(item.all_mae_iv_pp));cell(row,Object.entries(item.score_status_counts).map(([key,count])=>`${key}: ${count}`).join(", ")||"нет прогнозов");body.append(row);}
}
element("metrics").querySelectorAll("[data-sort]").forEach(button=>button.addEventListener("click",()=>{const key=button.dataset.sort;sortAscending=key===metricSort?!sortAscending:true;metricSort=key;renderMetrics();}));
function populateHorizons(preferred){const select=element("horizon");const old=preferred??Number(select.value);select.replaceChildren();const values=[...new Set(data.points.filter(p=>p.option_id===element("option").value).map(p=>p.horizon_seconds))].sort((a,b)=>a-b);for(const value of values)selectOption(select,String(value),value%60===0?`${value/60} мин`:`${value} с`);if(values.includes(old))select.value=String(old);}
const nsSvg="http://www.w3.org/2000/svg";
function svgNode(tag,attrs={},text){const node=document.createElementNS(nsSvg,tag);for(const [key,value]of Object.entries(attrs))node.setAttribute(key,value);if(text!==undefined)node.textContent=text;return node;}
function linePath(rows,x,y,xf,yf){let path="",open=false;for(const row of rows){const vx=xf(row),vy=yf(row);if(!finite(vx)||!finite(vy)){open=false;continue;}path+=(open?"L":"M")+x(vx).toFixed(2)+","+y(vy).toFixed(2);open=true;}return path;}
function drawChart(id,kind){
 const svg=element(id),width=Math.max(svg.clientWidth,280),height=260,left=50,right=12,top=20,bottom=43;
 svg.replaceChildren();svg.setAttribute("viewBox",`0 0 ${width} ${height}`);
 if(!selectedPoints.length){svg.append(svgNode("text",{x:20,y:45},"Нет прогнозов"));return;}
 const times=selectedPoints.map(p=>p.target_ts_ms),xmin=times.reduce((a,b)=>Math.min(a,b),Infinity),xmax=times.reduce((a,b)=>Math.max(a,b),-Infinity),x=v=>left+(v-xmin)/(xmax-xmin||1)*(width-left-right);
 const visible=selectedObservations.filter(p=>p.ts_ms>=xmin&&p.ts_ms<=xmax);
 let values=[];
 if(kind==="iv"){values=visible.flatMap(p=>p.status==="ok"?[p.iv_bid,p.iv_mid,p.iv_ask]:[]).concat(selectedPoints.flatMap(p=>[p.status==="ok"?p.predicted_iv:null,p.score_status==="scored"?p.actual_iv:null])).filter(finite).map(v=>v*100);}
 else if(kind==="error")values=selectedPoints.map(p=>p.error_iv_pp).filter(finite).concat([0]);
 else values=visible.map(p=>finite(p.option_quote_age_ms)?p.option_quote_age_ms/1000:null).filter(finite).concat([0]);
 let ymin=values.length?values.reduce((a,b)=>Math.min(a,b),Infinity):0,ymax=values.length?values.reduce((a,b)=>Math.max(a,b),-Infinity):1;
 const padding=(ymax-ymin||Math.abs(ymax)*.1||1)*.12;ymin=kind==="quality"?0:ymin-padding;ymax+=padding;
 const y=v=>height-bottom-(v-ymin)/(ymax-ymin||1)*(height-top-bottom);
 const fg=getComputedStyle(document.documentElement).getPropertyValue("--actual").trim(),grid=getComputedStyle(document.documentElement).getPropertyValue("--grid").trim();
 for(let i=0;i<=4;i++){const value=ymin+(ymax-ymin)*i/4;svg.append(svgNode("line",{x1:left,y1:y(value),x2:width-right,y2:y(value),stroke:grid}));svg.append(svgNode("text",{x:left-7,y:y(value)+4,"text-anchor":"end"},value.toFixed(kind==="quality"?0:1)));}
 const ticks=width<500?2:4;for(let i=0;i<=ticks;i++){const value=xmin+(xmax-xmin)*i/ticks;svg.append(svgNode("text",{x:x(value),y:height-22,"text-anchor":i===0?"start":i===ticks?"end":"middle"},shortTime(value)));}
 svg.append(svgNode("text",{x:left,y:height-5},new Date(xmin).toISOString().slice(0,10)+(new Date(xmax).toISOString().slice(0,10)!==new Date(xmin).toISOString().slice(0,10)?" … "+new Date(xmax).toISOString().slice(0,10):"")+" · UTC"));
 function path(rows,xf,yf,color,dash){svg.append(svgNode("path",{d:linePath(rows,x,y,xf,yf),fill:"none",stroke:color,"stroke-width":1.8,...(dash?{"stroke-dasharray":dash}:{})}));}
 if(kind==="iv"){
  let segment=[];function band(){if(segment.length){const a=segment.map(p=>`${x(p.ts_ms)},${y(p.iv_bid*100)}`),b=[...segment].reverse().map(p=>`${x(p.ts_ms)},${y(p.iv_ask*100)}`);svg.append(svgNode("polygon",{points:[...a,...b].join(" "),fill:"var(--band)"}));segment=[];}}
  for(const row of visible){if(row.status==="ok"&&finite(row.iv_bid)&&finite(row.iv_ask))segment.push(row);else band();}band();
  path(visible,p=>p.ts_ms,p=>p.status==="ok"&&finite(p.iv_mid)?p.iv_mid*100:null,fg);
  const facts=new Map(selectedPoints.filter(p=>p.score_status==="scored").map(p=>[p.target_ts_ns,p]));for(const p of facts.values())svg.append(svgNode("circle",{cx:x(p.target_ts_ms),cy:y(p.actual_iv*100),r:3,fill:fg}));
 }
 if(kind==="quality"){
  path(visible,p=>p.ts_ms,p=>finite(p.option_quote_age_ms)?p.option_quote_age_ms/1000:null,fg);
  for(const p of visible.filter(p=>p.status!=="ok")){const px=x(p.ts_ms),py=height-bottom-3;svg.append(svgNode("path",{d:`M${px-3},${py-3}L${px+3},${py+3}M${px-3},${py+3}L${px+3},${py-3}`,stroke:"var(--bad)",fill:"none"}));}
 }else for(const model of activeModels){const rows=selectedPoints.filter(p=>p.estimator_id===model);path(rows,p=>p.target_ts_ms,p=>kind==="iv"?(p.status==="ok"&&finite(p.predicted_iv)?p.predicted_iv*100:null):p.error_iv_pp,modelColor(model),model==="persistence"?"5 3":null);}
 svg.onpointermove=event=>{const box=svg.getBoundingClientRect(),px=(event.clientX-box.left)*width/box.width;let best=null,distance=Infinity;for(const p of selectedPoints){const d=Math.abs(x(p.target_ts_ms)-px);if(d<distance){distance=d;best=p;}}if(best){element("sample").value=best.forecast_id;showDetail(best);}};
}
function showDetail(point){
 const box=element("detail");box.replaceChildren();if(!point){box.textContent="Нет прогнозов для разбора.";return;}
 const observation=observationById.get(point.target_observation_id),age=observation&&finite(observation.option_quote_age_ms)?observation.option_quote_age_ms/1000:null;
 const lines=[`${point.estimator_id} · forecast_id=${point.forecast_id} · ${point.score_status}`,
 `Выпущен: ${time(point.origin_ts_ms)} → цель: ${time(point.target_ts_ms)} UTC`,
 `Прогноз: ${formatPct(point.predicted_iv)} · факт: ${point.score_status==="scored"?formatPct(point.actual_iv):"—"} · ошибка: ${fmt(point.error_iv_pp)} п.п. · baseline: ${formatPct(point.baseline_predicted_iv)}`,
 `Фактическое наблюдение: ${time(point.actual_observation_ts_ms)} UTC · возраст котировки в наблюдении: ${fmt(age,1)} с · сдвиг as-of: ${finite(point.actual_observation_ts_ms)?fmt((point.target_ts_ms-point.actual_observation_ts_ms)/1000,1):"—"} с`,
 `IV bid–ask: ${observation?formatPct(observation.iv_bid)+" – "+formatPct(observation.iv_ask):"—"} · возраст фьючерса: ${observation&&finite(observation.underlying_quote_age_ms)?fmt(observation.underlying_quote_age_ms/1000,1):"—"} с`];
 for(const line of lines){const p=document.createElement("div");p.textContent=line;box.append(p);}
}
function renderSelected(){
 const option=element("option").value,horizon=Number(element("horizon").value);
 selectedPoints=data.points.filter(p=>p.option_id===option&&p.horizon_seconds===horizon&&activeModels.includes(p.estimator_id));selectedObservations=data.observations.filter(p=>p.option_id===option);
 const instrument=data.instruments.find(row=>row.option_id===option);element("instrument").textContent=instrument?`${instrument.symbol||instrument.option_id} · ${instrument.right} · strike ${instrument.strike} · expiry ${instrument.expiry} · underlying ${instrument.underlying_id}`:"";
 const metric=activeMetrics.find(row=>row.option_id===option&&row.horizon_seconds===horizon);element("cohort-note").textContent=metric&&metric.n_common?`Общих проверенных моментов: ${metric.n_common}.` : "Нет общих проверенных моментов: сравнение моделей недоступно.";
 const sample=element("sample"),old=sample.value;sample.replaceChildren();for(const p of selectedPoints)selectOption(sample,p.forecast_id,`${time(p.target_ts_ms)} · ${p.estimator_id} · ${p.score_status}`);if(selectedPoints.some(p=>p.forecast_id===old))sample.value=old;
 element("empty").hidden=selectedPoints.length>0;
 element("empty").textContent=activeModels.length ? "Нет прогнозов для выбранных условий. Метрики недоступны; это не нулевая ошибка модели." : "Выберите хотя бы одну модель. Пока модели не выбраны, сравнение и графики недоступны.";
 element("charts").hidden=selectedPoints.length===0;
 showDetail(selectedPoints.find(p=>p.forecast_id===sample.value));
 const body=element("worst").querySelector("tbody");body.replaceChildren();for(const p of selectedPoints.filter(p=>p.score_status==="scored").sort((a,b)=>Math.abs(b.error_iv_pp)-Math.abs(a.error_iv_pp)).slice(0,20)){const row=document.createElement("tr"),td=cell(row,"");const button=document.createElement("button");button.textContent=p.estimator_id;button.addEventListener("click",()=>{sample.value=p.forecast_id;showDetail(p);element("detail").scrollIntoView({block:"center"});});td.append(button);cell(row,time(p.origin_ts_ms));cell(row,time(p.target_ts_ms));cell(row,formatPct(p.predicted_iv));cell(row,formatPct(p.actual_iv));cell(row,fmt(p.error_iv_pp));cell(row,fmt(p.baseline_abs_error_iv_pp));body.append(row);}
 drawAll();
}
function drawAll(){drawChart("iv-chart","iv");drawChart("error-chart","error");drawChart("quality-chart","quality");}
for(const row of data.instruments)selectOption(element("option"),row.option_id,row.symbol&&row.symbol!==row.option_id?`${row.symbol} (${row.option_id})`:row.option_id);
for(const model of data.models){
 const label=document.createElement("label"),checkbox=document.createElement("input"),swatch=document.createElement("i");
 checkbox.type="checkbox";checkbox.checked=true;checkbox.dataset.estimator=model;
 swatch.className="swatch";swatch.style.background=modelColor(model);swatch.setAttribute("aria-hidden","true");
 label.append(checkbox,swatch,document.createTextNode(model));element("legend").append(label);
 checkbox.addEventListener("change",()=>{
  activeModels=[...element("model-controls").querySelectorAll("input:checked")].map(input=>input.dataset.estimator);
  activeMetrics=metricsForModels(data.points,activeModels);
  renderMetrics();renderSelected();
 });
}
element("option").addEventListener("change",()=>{populateHorizons();renderSelected();});element("horizon").addEventListener("change",renderSelected);element("sample").addEventListener("change",()=>showDetail(selectedPoints.find(p=>p.forecast_id===element("sample").value)));
element("manifest").textContent=JSON.stringify(data.manifest,null,2);
element("empty").hidden=data.points.length>0;element("charts").hidden=data.points.length===0;
renderMetrics();populateHorizons();renderSelected();
if(typeof ResizeObserver!=="undefined")new ResizeObserver(drawAll).observe(element("iv-chart"));else window.addEventListener("resize",drawAll);
</script></main></body></html>
'''


def write_report(path, run, metrics, run_label):
    payload = json.dumps(browser_payload(run, metrics), ensure_ascii=False, allow_nan=False,
                         separators=(",", ":"))
    for char, escaped in (("&", "\\u0026"), ("<", "\\u003c"), (">", "\\u003e"),
                          ("\u2028", "\\u2028"), ("\u2029", "\\u2029")):
        payload = payload.replace(char, escaped)
    document = HTML.replace("__RUN_LABEL__", html.escape(run_label)).replace("__PAYLOAD__", payload)
    path.write_text(document, encoding="utf-8")


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    add_comparison_arguments(parser)
    parser.add_argument("--option-id", help="exact option_id; default: all options with forecasts")
    parser.add_argument("--horizon", type=horizon_seconds, help="forecast horizon, e.g. 5m, 30m, 1h or seconds")
    parser.add_argument("--estimators", nargs="+", help="model IDs; common cohort uses exactly these models")
    parser.add_argument("--output", type=Path, help="surface/comparison TSV or offline per-option HTML")
    args = parser.parse_args(argv)
    try:
        manifest = read_manifest(args.compare[0] if args.compare else args.run)
        if manifest.get("target") == "iv_surface":
            output = args.output or (Path("surface_comparison.tsv") if args.compare else
                                     args.run / "report/metrics_by_surface.tsv")
            rows = list(surface_rows(args, manifest))
            write_summary(output, rows)
            print(f"Surface report: {output} ({len(rows)} rows)")
            return 0
        if args.compare is not None:
            return compare_slots(args, "iv", iv_points)
        if args.age_bounds is not None:
            parser.error("--age-bounds requires --compare")
        output = args.output or args.run / "report/index.html"
        run = load_run(args.run, args.option_id, args.horizon, args.estimators, manifest=manifest)
        metrics = compute_metrics(run["points"], run["models"])
        output.parent.mkdir(parents=True, exist_ok=True)
        write_metrics(output.parent / "metrics_by_option.tsv", metrics)
        write_report(output, run, metrics, str(args.run))
    except (OSError, ValueError, csv.Error, OverflowError) as error:
        parser.exit(2, f"estimator_report: {error}\n")
    print(f"Report: {output}\nMetrics: {output.parent / 'metrics_by_option.tsv'}")
    print(f"Forecasts: {len(run['points'])}; options: {len(run['instruments'])}; models: {len(run['models'])}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
