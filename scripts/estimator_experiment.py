"""EST-20. Compare the fixed synthetic matrix using the EST-18 journal checks and metrics."""

import argparse
from collections import Counter, defaultdict
import csv
from dataclasses import dataclass, field
import json
import math
from pathlib import Path
import random
from statistics import fmean, stdev
import tomllib

import estimator_report as report
from estimator_sessions import CALL, FUTURE, HORIZONS, IV, MINUTE, RV, SCENARIOS, TEST, TRAIN, ns, run_id
from rv_report import rv_points


SEEDS = range(1, 25)
START = ns(TEST)
GRID = {START + i * MINUTE for i in range(240)}
INSTRUMENT = {"iv": CALL, "rv": FUTURE}
SLOTS = {"iv": dict(enumerate(IV, 1)), "rv": dict(enumerate(RV, 5))}
WEIGHTS = {"mix_20": .2, "mix_40": .4, "mix_60": .6}
HALF_LIFE = {"iv_10m": 600, "iv_30m": 1800, "iv_60m": 3600, "rv_10m": 600, "rv_30m": 1800}
PERIODS = {"first": (0, 120), "second": (120, 240), "transition": (120, 150), "late": (150, 240)}
# Scenario, origin period, loss, first slot, reference slot. Only these three tests are confirmatory.
PRIMARY = {
    "H1": ("base", "all", "mae_iv_pp", "iv_30m", "persistence"),
    "H2": ("rv_jump", "transition", "mae_variance", "rv_10m", "rv_30m"),
    "H3": ("rv_jump", "all", "mse_variance", "mix_40", "rv_30m"),
}


def check_model(model, expected, models):
    if model["id"] != expected:
        raise ValueError(f"expected model {expected}")
    if expected in WEIGHTS:
        members = {m["id"]: m.copy() for m in model["members"]}
        if (model["kind"] != "ensemble" or model["aggregation"] != "weighted_mean" or
                model["availability"] != "require_all" or len(model["members"]) != 2 or
                members.keys() != {"har", "rv_30m"}):
            raise ValueError("incompatible ensemble")
        for name, member in members.items():
            w = WEIGHTS[expected]
            if not math.isclose(member.pop("weight"), w if name == "rv_30m" else 1 - w, rel_tol=1e-14):
                raise ValueError("incompatible weight")
            check_model(member, name, models)
    elif expected == "har":
        training = model["training"]
        if (model["kind"] != "har" or model["parameter_source"] != "fitted" or
                model["har_windows_seconds"] != [300, 900, 3600] or
                set(model["har_coefficients"]) != set(map(str, HORIZONS)) or
                training["future_id"] != INSTRUMENT["rv"] or training["sample_seconds"] != 60 or
                training["from_ns"] != ns(TRAIN) or training["until_ns"] != ns(TRAIN) + 240 * MINUTE or
                training["until_ns"] > START):
            raise ValueError("incompatible HAR training or windows")
    elif expected == "persistence":
        if model["kind"] != "persistence" or model["min_observations"] != 1:
            raise ValueError("incompatible persistence")
    elif (model["kind"] != "ewma" or model["half_life_seconds"] != HALF_LIFE[expected] or
          model["min_observations"] != 15):
        raise ValueError("incompatible EWMA")
    if models.setdefault(expected, model) != model:
        raise ValueError(f"parameters changed across sessions or ensemble members: {expected}")


@dataclass
class Reference:
    """Fields shared across sessions, including scenarios with different datasets."""
    settings: dict = field(default_factory=dict)
    contracts: dict = field(default_factory=dict)
    models: dict = field(default_factory=dict)


def load_session(directory, kind, reference):
    """Retain the same points validated by compare_journals for the origin slices."""
    slots = [(directory / str(slot) / "estimator", model) for slot, model in SLOTS[kind].items()]
    args = argparse.Namespace(compare=[d for d, _ in slots], estimators=None, age_bounds=None,
                              option_id=None, future_id=None, horizon=None, from_ns=None, until_ns=None)
    samples = {h: [{} for _ in slots] for h in HORIZONS}

    def collect(path, manifest, *, resumed):
        index = args.compare.index(path)
        config = tomllib.loads(manifest["provenance"].split("\n", 3 if kind == "iv" else 2)[-1])
        if (resumed or config["estimator"]["learning"] != "frozen" or config["run"]["mode"] != "frozen" or
                config["population_id"] != directory.name or config["md_lag_ns"] != 0 or config["step_ns"] != MINUTE or
                manifest["sample_seconds"] != 60 or manifest["forecast_seconds"] != 60 or
                manifest["max_quote_age_seconds"] != 120 or manifest["horizons_seconds"] != HORIZONS):
            raise ValueError("incompatible EST-20 session")
        if index == 0:  # EST-18 compares the remaining slots against this one within the session.
            settings, _ = report.comparison_settings(manifest, kind)
            for name in ("fut", "opt"):
                dataset = Path(settings.pop(name + "_dataset"))
                if dataset.parts[-3:] != (*directory.parent.parts[-2:], name):
                    raise ValueError("incompatible EST-20 dataset")
            original = reference.settings.setdefault(kind, settings)
            if changed := [k for k in original if original[k] != settings[k]]:
                raise ValueError("conditions changed across sessions: " + ", ".join(changed))
        check_model(manifest["models"][0], slots[index][1], reference.models)
        loader = report.iv_points if kind == "iv" else rv_points
        for p in loader(path, manifest, resumed=resumed):
            if p.contract[0] != INSTRUMENT[kind] or p.horizon not in HORIZONS:
                raise ValueError("unexpected instrument or horizon")
            if reference.contracts.setdefault(kind, p.contract) != p.contract:
                raise ValueError("contract changed across sessions or slots")
            samples[p.horizon][index][p.origin] = p
            yield p
        if any(series[index].keys() != GRID for series in samples.values()):
            raise ValueError("incomplete or shifted EST-20 request grid")

    rows = list(report.compare_journals(args, kind, collect))
    for horizon, series in samples.items():
        full = [r for r in rows if r["horizon_seconds"] == horizon and r["session"] == r["age_bucket"] == "all"]
        yield horizon, "all", full, series
        for period, (start, end) in PERIODS.items():
            subset = [{t: p for t, p in sample.items() if START + start * MINUTE <= t < START + end * MINUTE}
                      for sample in series]
            sliced = report.comparison_rows(kind, slots, INSTRUMENT[kind], horizon, "all", "all", subset)
            yield horizon, period, list(sliced), subset


def mean(values):
    sample = [v for v in values if v is not None]
    return fmean(sample) if sample else None


def accuracy(kind, rows):
    """Give each nonempty session equal weight, also for the restricted samples."""
    units = "iv_pp" if kind == "iv" else "variance"
    mae = [r[f"mae_{units}"] for r in rows if r["n_common"]]
    result = dict(n_sessions=len(mae), n_common=sum(r["n_common"] for r in rows),
                  mae=mean(mae), sd_session_mae=stdev(mae) if len(mae) > 1 else None,
                  rmse=None, bias=mean(r[f"bias_{units}"] for r in rows))
    if mae:
        result["rmse"] = math.hypot(*(r[f"rmse_{units}"] for r in rows if r["n_common"])) / math.sqrt(len(mae))
    if kind == "iv":
        reused = sum(r["n_reused"] for r in rows)
        result.update(n_reused=reused, reused_fraction=reused / result["n_common"] if mae else None,
                      n_no_reuse=result["n_common"] - reused,
                      mae_no_reuse=mean(r["mae_iv_pp_no_reuse"] for r in rows),
                      persistence_mae=mean(r["baseline_mae_iv_pp"] for r in rows),
                      persistence_mae_no_reuse=mean(r["baseline_mae_iv_pp_no_reuse"] for r in rows))
    else:
        result.update(n_zero_actual=sum(r["n_zero_actual"] for r in rows),
                      n_qlike=sum(r["n_common_qlike"] for r in rows), qlike=mean(r["qlike"] for r in rows))
    return dict(result, units=units)


def coverage(rows):
    counts = {k: sum(r[k] for r in rows) for k in ("n_forecasts", "n_available", "n_issued", "n_scored", "n_common")}
    for label in ("available", "issued", "scored", "common"):
        counts[label + "_fraction"] = counts["n_" + label] / counts["n_forecasts"]
    for field in ("ages", "model_refusals", "consumer_refusals", "consumer_status_counts", "score_status_counts"):
        total = Counter()
        for r in rows:
            total.update(r[field] if field == "ages" else json.loads(r[field]))
        counts[field] = ",".join(f"{key}={total[key]}" for key in sorted(total))
    return counts


def paired_losses(name, seed, rows, series):
    _, _, metric, left, right = PRIMARY[name]
    by_id = {row["estimator_id"]: row for row in rows}
    n = by_id[left]["n_common"]
    result = dict(hypothesis=name, seed=seed, loss=None, reference_loss=None, delta=None,
                  delta_vs_har=None, n_opposite=None, n_common=n)
    if n:
        if metric == "mse_variance":
            losses = {key: row["rmse_variance"] ** 2 for key, row in by_id.items()}
            result["delta_vs_har"] = losses[left] - losses["har"]
            # Use every member of the RV comparison to define the denominator, even for this diagnostic.
            common = set.intersection(*({t for t, p in s.items() if p.actual is not None} for s in series))
            samples = dict(zip(by_id, series, strict=True))
            result["n_opposite"] = sum((samples["har"][t].predicted - samples["har"][t].actual) *
                                       (samples[right][t].predicted - samples[right][t].actual) < 0 for t in common)
        else:
            losses = {key: row[metric] for key, row in by_id.items()}
        result.update(loss=losses[left], reference_loss=losses[right], delta=losses[left] - losses[right])
    return result


def inference(name, rows):
    scenario, period, metric, left, right = PRIMARY[name]
    paired = sorted((r["seed"], r["delta"]) for r in rows if r["delta"] is not None)
    deltas = [delta for _, delta in paired]
    first = mean(d for seed, d in paired if seed <= 12)
    last = mean(d for seed, d in paired if seed > 12)
    lo = hi = None
    verdict = "incomplete"
    if [seed for seed, _ in paired] == list(SEEDS):
        # Same seed order and random draws for all hypotheses. One draw is a whole paired session.
        rng = random.Random(20)
        draws = [fmean(rng.choices(deltas, k=len(deltas))) for _ in range(2000)]
        tail = .05 / (2 * len(PRIMARY))
        lo, hi = report.percentile(draws, tail), report.percentile(draws, 1 - tail)
        verdict = "supported" if hi < 0 and first < 0 and last < 0 else "not_supported"
    return dict(hypothesis=name, scenario=scenario, period=period, horizon_s=900, metric=metric,
                model=left, reference=right, n_sessions=len(paired), n_common=sum(r["n_common"] for r in rows),
                delta=mean(deltas), seeds_1_12=first, seeds_13_24=last, lower=lo, upper=hi,
                delta_vs_har=mean(r["delta_vs_har"] for r in rows),
                opposite_fraction=mean(r["n_opposite"] / r["n_common"] for r in rows
                                       if r["n_opposite"] is not None), verdict=verdict)


def analyze(root):
    reference = Reference()
    groups, times, pairs = defaultdict(list), defaultdict(list), defaultdict(list)
    for scenario in SCENARIOS:
        for seed in SEEDS:
            session = root / scenario / str(seed)
            directory = session / run_id(session)
            for kind in SLOTS:
                for h, period, rows, series in load_session(directory, kind, reference):
                    for row, sample in zip(rows, series, strict=True):
                        model = row["estimator_id"]
                        if period == "all":
                            row["ages"] = Counter(report.age_bucket(p.forecast, [30, 60, 120]) for p in sample.values())
                            if kind == "rv":
                                times[model, h].extend(report.integer(p.forecast["forecast_compute_ns"], "time")
                                                       for p in sample.values())
                        groups[kind, scenario, period, h, model].append(row)
                        if period in ("first", "second"):
                            groups[kind, "pooled", period, h, model].append(row)
                    if h == 900:
                        for name, (case, window, _, model, _) in PRIMARY.items():
                            if case == scenario and window == period and model in SLOTS[kind].values():
                                pairs[name].append(paired_losses(name, seed, rows, series))

    with (root / "train" / "fitted.toml").open("rb") as stream:
        fitted, = tomllib.load(stream)["estimator"]["models"]
    if any(fitted[k] != reference.models["har"][k] for k in ("training", "har_coefficients", "har_windows_seconds")):
        raise ValueError("HAR differs from train/fitted.toml")

    tables = defaultdict(list)
    for (kind, scenario, period, h, model), rows in groups.items():
        key = dict(scenario=scenario, horizon_s=h, model=model)
        if period == "all":
            tables["coverage"].append(dict(key, **coverage(rows)))
        tables[kind].append(dict(key, period=period, **accuracy(kind, rows)))
    for name in PRIMARY:
        tables["sessions"].extend(pairs[name])
        tables["effects"].append(inference(name, pairs[name]))
    for (model, h), values in times.items():
        tables["timing"].append(dict(model=model, horizon_s=h, n=len(values), mean_ns=fmean(values),
                                     median_ns=report.percentile(values, .5), p95_ns=report.percentile(values, .95)))
    return tables


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--root", type=Path, required=True)
    parser.add_argument("--output", type=Path, required=True)
    args = parser.parse_args()
    try:
        for name, rows in analyze(args.root).items():
            formatted = [{k: format(v, ".12g") if isinstance(v, float) else v for k, v in row.items()} for row in rows]
            report.write_summary(args.output / (name + ".tsv"), formatted)
    except (OSError, ValueError, csv.Error, KeyError, TypeError, OverflowError) as error:
        parser.error(str(error))


if __name__ == "__main__":
    main()
