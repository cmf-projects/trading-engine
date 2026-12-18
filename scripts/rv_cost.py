"""Run independent RV cost measurements and check each journal against a control."""

import argparse
import csv
import json
from pathlib import Path
import re
from statistics import median
import subprocess
import tempfile
import tomllib


CATALOG = Path(__file__).resolve().parents[1] / "options/estimator-rv.example.toml"
JOURNAL = Path("rv-cost/1/estimator")
ROWS = {"instruments.tsv": 4, "observations.tsv": 1920, "forecasts.tsv": 5760, "scores.tsv": 5760}
OPERATIONS = {"decode": 480, "apply": 480, "observe": 1916, "forecast": 5760,
              "cycle": 1920, "inputs": 480, "slot": 480, "clock": 5760}
METRICS = ["model_id", "stage", "operations", "total_ns", "rss_before_kib", "rss_peak_kib", "issued"]


def read_journal(root, model):
    directory = root / JOURNAL
    if {p.name for p in directory.iterdir()} != set(ROWS) | {"manifest.json"}:
        raise ValueError(f"{directory}: unexpected journal files")
    manifest = json.loads((directory / "manifest.json").read_bytes())
    # The provenance includes a revision and source description before the TOML.
    manifest["provenance"], count = re.subn(
        r"(?m)^[ \t]*dump_dir[ \t]*=.*$", "dump_dir = ''", manifest["provenance"])
    if count != 1:
        raise ValueError(f"{directory}: expected one dump_dir in provenance")
    journal = {"manifest.json": manifest}
    size = 0
    for name, count in ROWS.items():
        data = (directory / name).read_bytes()
        if data.count(b"\n") != count + 1 or not data.endswith(b"\n"):
            raise ValueError(f"{directory / name}: expected {count} rows")
        journal[name] = data
        size += len(data)

    header, *lines = journal["forecasts.tsv"].splitlines(keepends=True)
    fields = header.rstrip().split(b"\t")
    timer = fields.index(b"forecast_compute_ns")
    estimator = fields.index(b"estimator_id")
    status = fields.index(b"status")
    normalized = [header]
    issued = 0
    for i, line in enumerate(lines, start=2):
        row = line.split(b"\t")
        if len(row) != len(fields) or row[estimator] != model.encode() or not row[timer].isdigit():
            raise ValueError(f"{directory}/forecasts.tsv:{i}: invalid forecast")
        issued += row[status] == b"ok"
        row[timer] = b""
        normalized.append(b"\t".join(row))
    journal["forecasts.tsv"] = b"".join(normalized)
    return journal, issued, size


def checked_run(root, model, control):
    journal, issued, size = read_journal(root, model)
    for name, expected in control.items():
        if journal[name] != expected:
            raise ValueError(f"{root / JOURNAL / name}: differs from control")

    expected_ops = {**OPERATIONS, "write": size}
    stages = {}
    with (root / "metrics.tsv").open(newline="", encoding="utf-8") as file:
        reader = csv.DictReader(file, delimiter="\t")
        if reader.fieldnames != METRICS:
            raise ValueError(f"{root}: unexpected metrics header")
        for row in reader:
            stage = row["stage"]
            if row["model_id"] != model or stage in stages or None in row or None in row.values():
                raise ValueError(f"{root}: invalid metrics row for {stage}")
            for key in METRICS[2:]:
                row[key] = int(row[key])
            if (row["operations"] != expected_ops.get(stage) or row["total_ns"] < 0
                    or row["issued"] != issued or not 0 < row["rss_before_kib"] <= row["rss_peak_kib"]):
                raise ValueError(f"{root}: inconsistent metrics for {stage}")
            row["ns_per_op"] = row["total_ns"] / row["operations"]
            stages[stage] = row
    if stages.keys() != expected_ops.keys():
        raise ValueError(f"{root}: incomplete metrics")
    if len({(r["rss_before_kib"], r["rss_peak_kib"]) for r in stages.values()}) != 1:
        raise ValueError(f"{root}: inconsistent process RSS")
    return stages


def summarize(rows):
    result = {key: rows[0][key] for key in ("model_id", "stage", "issued")}
    result["repeats"] = len(rows)
    for field in ("operations", "total_ns", "ns_per_op", "rss_before_kib", "rss_peak_kib"):
        values = [row[field] for row in rows]
        for aggregate in (median, min, max):
            result[f"{field}_{aggregate.__name__}"] = aggregate(values)
    return result


def write_table(path, rows):
    with path.open("x", encoding="utf-8", newline="") as file:
        writer = csv.DictWriter(file, fieldnames=rows[0].keys(), delimiter="\t", lineterminator="\n")
        writer.writeheader()
        writer.writerows(rows)


def run(args):
    with args.catalog.open("rb") as file:
        catalog = [entry["id"] for entry in tomllib.load(file)["estimator"]["models"]]
    models = args.model or catalog
    if (not models or len(set(models)) != len(models)
            or any(m not in catalog or not m or m == ".." or Path(m).name != m for m in models)):
        raise ValueError("expected distinct model IDs from the catalog usable as directory names")
    args.output.mkdir(parents=True)
    raw, summary = [], []
    tape = None
    for model in models:
        path = args.output / model
        path.mkdir()
        command = [args.bench, args.catalog, model]
        subprocess.run([*command, path / "control", "--control"], check=True)
        control, _, _ = read_journal(path / "control", model)
        inputs = control["instruments.tsv"], control["observations.tsv"]
        if tape is not None and inputs != tape:
            raise ValueError(f"{model}: input differs from {models[0]}")
        tape = inputs

        samples = []
        for repeat in range(args.repeats + 1):
            # Repeat zero warms up the full benchmark. Keep only the first measured journal.
            with tempfile.TemporaryDirectory(dir=path) as tmp:
                root = path / "measured" if repeat == 1 else Path(tmp) / "run"
                subprocess.run([*command, root], check=True)
                stages = checked_run(root, model, control)
                if repeat:
                    samples.append(stages)
                    raw.extend({"repeat": repeat, **row} for row in stages.values())
        for stage in samples[0]:
            summary.append(summarize([sample[stage] for sample in samples]))
    write_table(args.output / "runs.tsv", raw)
    write_table(args.output / "summary.tsv", summary)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("bench")
    parser.add_argument("output", type=Path, help="new directory for results")
    parser.add_argument("--catalog", type=Path, default=CATALOG)
    parser.add_argument("--model", action="append", help="repeat to select catalog IDs (default: all)")
    parser.add_argument("--repeats", type=int, default=7)
    args = parser.parse_args()
    if args.repeats <= 0:
        parser.error("--repeats must be positive")
    try:
        run(args)
    except (OSError, ValueError, KeyError, subprocess.CalledProcessError) as error:
        parser.error(str(error))


if __name__ == "__main__":
    main()
