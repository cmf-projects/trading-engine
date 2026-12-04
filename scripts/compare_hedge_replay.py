"""Compare entry forecasts, historical review grids and actual venue fills for a one-lot market-IV replay."""

import argparse
import csv
from collections import defaultdict
from datetime import datetime, timezone
from math import isfinite
from pathlib import Path
from statistics import mean, median
import subprocess
import tomllib


def rows(path, skip=0):
    with path.open() as stream:
        for _ in range(skip):
            next(stream)
        yield from csv.DictReader(stream, delimiter="\t")


def episodes(trades, future_point_value, fee):
    episode = None
    futures = 0
    for fill in trades:
        qty = int(fill["qty"])
        signed = int(fill["sign"]) * qty
        if fill["right"] in ("C", "P"):
            if episode is None and futures == 0 and signed == 1:
                episode = {"entry": fill, "exit": None, "actual": 0., "lots": 0}
            elif episode is not None and signed == -1 and episode["exit"] is None:
                episode["exit"] = fill
            else:
                raise ValueError("expected a single option lot and flat inventory between entries")
        else:
            futures += signed
            if episode is not None:
                episode["actual"] += signed * (float(fill["price"]) - float(fill["decision_mid"])) * future_point_value
                episode["actual"] += qty * fee
                episode["lots"] += qty
        if episode is not None and episode["exit"] is not None and futures == 0:
            yield episode
            episode = None


def replay(slot, binary, band):
    with (slot / "config.toml").open("rb") as stream:
        config = tomllib.load(stream)
    strategy = config["strategy"]
    dump = strategy["dump"]
    if strategy["qty"] != 1 or config["smile"]["greeks_mode"] != "market":
        raise ValueError("expected a one-lot replay with market IV")
    future_value = dump.get("future_multiplier", 1.) * dump.get("future_fx_to_pnl", 1.)
    sample = list(episodes(rows(slot / f'trades_{strategy["mode"]}.tsv', 3),
                           future_value, dump.get("futures_fee_per_contract", 0.)))
    if not sample:
        raise ValueError("no episodes with both legs closed")
    wanted = {x["entry"]["decision_time_ns"]: x["entry"]["instrument"] for x in sample}
    snapshots = {}
    unit_cost = {}
    for row in rows(slot / "gamma_scores.tsv"):
        clock = row["time_ns"]
        if clock not in wanted:
            continue
        if row["instrument"] == wanted[clock]:
            snapshots[clock] = row
        volume = float(row["expected_hedge_volume"])
        if volume > 0:
            unit_cost[clock] = float(row["expected_rebalance_cost"]) / volume

    risk = [(int(row["time_ns"]), float(row["residual_delta"]) - float(row["future_qty"]))
            for row in rows(slot / "hedge_risk.tsv") if int(row["option_qty"]) == 1]
    start_cursor = 0
    arguments = []
    included = {}
    excluded = 0
    for episode in sample:
        start = int(episode["entry"]["time_ns"])
        end = int(episode["exit"]["time_ns"])
        clock = episode["entry"]["decision_time_ns"]
        snapshot = snapshots.get(clock)
        while start_cursor < len(risk) and risk[start_cursor][0] < start:
            start_cursor += 1
        observations = []
        while start_cursor < len(risk) and risk[start_cursor][0] < end:
            timestamp, delta = risk[start_cursor]
            if isfinite(delta):
                observations.append(((timestamp - start) / 1e9, delta))
            start_cursor += 1
        if clock not in unit_cost or not snapshot or not observations or not isfinite(episode["actual"]):
            excluded += 1
            continue
        expiry = datetime.strptime(snapshot["expiry"], "%Y%m%d").replace(tzinfo=timezone.utc).timestamp()
        tenor = (expiry - int(clock) / 1e9) / (365 * 86400)
        opt_fx = dump.get("option_fx_overrides", {}).get(snapshot["instrument"], dump.get("option_fx_to_pnl", 1.))
        scale = float(snapshot["multiplier"]) * opt_fx / future_value
        arguments.append(" ".join(map(str, (start, snapshot["right"], snapshot["strike"], snapshot["iv"], tenor,
                                            scale, band, snapshot["forward"], snapshot["forecast_rv"],
                                            (end - start) / 1e9, config["tick_size"], strategy["hedge_cost_ticks"],
                                            len(observations)))))
        arguments.extend(f"{elapsed} {delta}" for elapsed, delta in observations)
        included[str(start)] = (episode["actual"], episode["lots"], unit_cost[clock],
                                float(snapshot["expected_hedge_cost"]), (end - start) / 1e9)
    if not included:
        raise ValueError("no completed episodes with usable decision and execution data")

    run = subprocess.run([str(binary.resolve()), "--replay"], input="\n".join(arguments) + "\n",
                         text=True, capture_output=True, check=True)
    estimates = defaultdict(list)
    for row in csv.DictReader(run.stdout.splitlines(), delimiter="\t"):
        actual, _, unit, _, _ = included[row["episode"]]
        lots = sum(float(row[field]) for field in ("initial_lots", "rebalance_lots", "closing_lots"))
        expected = lots * unit
        estimates[(int(row["step_seconds"]), row["method"])].append((expected, abs(expected - actual), lots))
    print(f"episodes={len(included)} excluded={excluded} "
          f"median_holding_seconds={median(x[4] for x in included.values()):.8g} "
          f"actual_cost={sum(x[0] for x in included.values()):.8g} "
          f"actual_lots={sum(x[1] for x in included.values())} "
          f"original_entry_forecast={sum(x[3] for x in included.values()):.8g}")
    print("step_seconds\tmethod\ttotal_cost\tMAE_per_episode\ttotal_lots")
    for (step, method), values in sorted(estimates.items(), reverse=True):
        print(f"{step}\t{method}\t{sum(x[0] for x in values):.8g}\t{mean(x[1] for x in values):.8g}"
              f"\t{sum(x[2] for x in values):.8g}")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("slot", type=Path, help="directory with the full-diagnostics venue replay dump")
    parser.add_argument("--binary", type=Path, default=Path("build/hedge_forecast_bench"))
    parser.add_argument("--band", type=float, default=.5, help="fixed band for comparisons on identical positions")
    args = parser.parse_args()
    replay(args.slot, args.binary, args.band)
