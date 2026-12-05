#!/usr/bin/env python3
"""Run the XEUR portfolio acceptance matrix and reconcile each dump with its fills."""
import argparse
from collections import Counter
import concurrent.futures
import csv
from itertools import groupby
import json
import math
import os
from pathlib import Path
import re
import shutil
import subprocess
import tempfile
import time
import tomllib

ENGINE = Path(__file__).resolve().parents[1]
VENUE = ENGINE.parent / "backtest-engine"
METHODS = ("off", "analytical", "fast_monte_carlo", "monte_carlo")
POLICIES = ("episode", "rebalance", "rebalance-no-replacement")


def prepare_delivery(output, name, first, last):
    for kind in ("fut", "opt"):
        source = VENUE / "data-xeur/june" / kind
        destination = output / "deliveries" / name / kind
        for path in source.rglob("*"):
            relative = path.relative_to(source)
            if first <= relative.parts[0] <= last and path.is_file():
                target = destination / relative
                target.parent.mkdir(parents=True, exist_ok=True)
                if not target.exists():
                    shutil.copyfile(path, target)
    return output / "deliveries" / name


def config_for(job, socket, allocation, method, policy=None, delivery=None, legacy=False):
    source = (ENGINE / "options/engine-june.toml").read_text()
    replacements = {
        '"/tmp/cmf-population.sock"': json.dumps(str(socket)),
        '"6f1c2a40-7b3e-4d1a-9c55-2e8a0b7d4f11"': json.dumps(job.name),
        'md_lag_ns = 60000000': 'md_lag_ns = 100000000',
        'step_ns = 100000000': 'step_ns = 500000000',
        'holding_seconds = 3600': f'holding_seconds = {3600 if policy else 259200}',
        'qty = 1': f'qty = {20 if policy else 100}',
        'position_limit = 1': f'position_limit = {20 if policy else 100}',
        'approximation = "spline"': 'approximation = "svi"',
        'greeks_mode = "market"': 'greeks_mode = "effective"',
        'mode = "disabled"': 'mode = "train"',
    }
    if delivery:
        for kind in ("fut", "opt"):
            replacements[f'"data-xeur/june/{kind}"'] = json.dumps(str(delivery / kind))
    for before, after in replacements.items():
        source = source.replace(before, after)
    strategy = 'staged_entry = true' if legacy else f'entry_allocation = "{allocation}"'
    if policy:
        management = "episode" if policy == "episode" else "rebalance"
        strategy += f'\nexit_mode = "hold_vs_close"\nportfolio_management = "{management}"'
        if policy == "rebalance-no-replacement":
            strategy += '\nportfolio_allow_replacement = false'
    source = source.replace('entry_mode = "expected_pnl"', f'entry_mode = "expected_pnl"\n{strategy}')
    dump = f'dir = {json.dumps(str(job / "dump"))}\ndiagnostics = "brief"'
    if policy:
        dump += '\npnl_currency = "USD"\noption_multiplier = 100000\nfuture_multiplier = 100000'
        dump += '\noption_entry_commission = 0.30\noption_exit_commission = 0.30\nfutures_fee_per_contract = 0.30'
    source = source.replace('dir = "dump"', dump)
    enabled = str(method != "off").lower()
    forecast = "analytical" if method == "off" else method
    return source + f'''model_path = {json.dumps(str(job / "model.json"))}

[hedge_cost]
enabled = {enabled}
method = "{forecast}"

[hedge_cost.monte_carlo]
time_step_seconds = 14400
paths = 1000
seed = 42
'''


def read_fills(path):
    with path.open(newline="") as stream:
        for line in stream:
            if line.startswith("kind\t"):
                return list(csv.DictReader(stream, line.rstrip().split("\t"), delimiter="\t"))
    return []


def reconcile(job, elapsed, ticks):
    slot = job / "dump" / job.name / "1"
    fills = read_fills(slot / "trades_train.tsv")
    summary = {}
    expected = {}
    for line in (slot / "summary.txt").read_text().splitlines():
        field, value = line.split(" ", 1)
        if field == "open":
            instrument, qty, *_ = value.split()
            expected[instrument] = int(float(qty))
        summary[field] = value
    cfg = tomllib.loads((slot / "config.toml").read_text())
    settings = cfg["strategy"]["dump"]
    target = min(cfg["strategy"]["qty"], cfg["strategy"]["position_limit"])
    order_path = slot / "portfolio_orders.tsv"
    orders = {}
    if order_path.exists():
        with order_path.open(newline="") as stream:
            orders = {row["order_id"]: row for row in csv.DictReader(stream, delimiter="\t") if row["event"] == "send"}
    actual = Counter()
    options = Counter()
    strikes = {}
    add_on_orders = set()
    standalone_orders = set()
    eps = []
    current = None
    opt_volume = fut_volume = missing_mid = 0
    hedge_cost = 0.0
    replacements_sold, replacements_bought = set(), set()
    for now, group in groupby(fills, key=lambda fill: int(fill["time_ns"])):
        for row in group:
            instrument = row["instrument"]
            qty = int(row["qty"])
            sign = int(row["sign"])
            actual[instrument] += qty * sign
            if row["right"] in ("C", "P"):
                before = sum(options.values())
                if current is None and sign > 0:
                    current = {"first_buy_ns": now, "max_qty": 0}
                strikes[instrument] = row["strike"]
                if sign > 0 and before and all(strikes[id] != row["strike"] for id, held in options.items() if held):
                    add_on_orders.add(row["id"])
                options[instrument] += qty * sign
                opt_volume += qty
                order = orders.get(row["id"], {})
                reason = order.get("reason")
                if reason == "sell":
                    standalone_orders.add(row["id"])
                elif reason == "replacement_sell":
                    replacements_sold.add(order["replacement_ns"])
                elif reason == "replacement_buy":
                    replacements_bought.add(order["replacement_ns"])
                if sign < 0 and current is not None:
                    current.setdefault("reduction", reason or cfg["strategy"]["exit_mode"])
            else:
                fut_volume += qty
                try:
                    mid = float(row["decision_mid"])
                except ValueError:
                    mid = math.nan
                if math.isfinite(mid):
                    scale = settings["future_multiplier"] * settings["future_fx_to_pnl"]
                    hedge_cost += qty * (sign * (float(row["price"]) - mid) * scale + settings["futures_fee_per_contract"])
                else:
                    missing_mid += 1
        if current:
            total = sum(options.values())
            if total > target or any(qty < 0 for qty in options.values()):
                raise ValueError(f"{job.name} breached option limit at {now}")
            if total > current["max_qty"]:
                current["max_qty"] = total
                current["composition"] = +options
            if total == target:
                current.setdefault("seconds_to_target", (now - current["first_buy_ns"]) / 1e9)
            if not total and not any(actual[id] for id in actual if id not in options):
                current["end"] = current.get("reduction", "flat")
                eps.append(current)
                current = None
    if current:
        current["end"] = current.get("reduction", "End")
        eps.append(current)
    if {id: qty for id, qty in actual.items() if qty} != expected:
        raise ValueError(f"Fill inventory differs from summary for {job.name}")
    return dict(job=job.name, ticks=ticks, seconds=elapsed, episodes=eps, open=expected,
                opt_volume=opt_volume, fut_volume=fut_volume, missing_mid=missing_mid,
                hedge_cost=None if missing_mid else hedge_cost, new_strike=len(add_on_orders),
                standalone_sells=len(standalone_orders), replacements=len(replacements_bought & replacements_sold),
                replacement_sell_only=len(replacements_sold - replacements_bought),
                **{k: summary[k] for k in ("pnl", "realized_pnl", "hypothetical_close_pnl")})


def replay(output, listen, venue_bin, name, allocation, method, policy, delivery, input_config=None, legacy=False):
    job = output / name
    job.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(prefix="te-replay-") as socket_dir:
        socket = Path(socket_dir) / "venue.sock"
        engine_toml = job / "engine.toml"
        venue_toml = job / "venue.toml"
        if input_config:
            original = input_config.read_text()
            for key, value in (("uds_path", socket), ("population_id", name),
                               ("dir", job / "dump"), ("model_path", job / "model.json")):
                original, count = re.subn(rf'(?m)^ *{key}\s*=\s*["\'][^"\']+["\']',
                                          lambda _: f"{key} = {json.dumps(str(value))}", original)
                if count != 1:
                    raise ValueError(f"expected one {key} in {input_config}")
            engine_toml.write_text(original)
        else:
            engine_toml.write_text(config_for(job, socket, allocation, method, policy, delivery, legacy))
        venue_toml.write_text(f'uds_path = "{socket}"\ndrain_timeout_ms = 120000\n')
        with (job / "venue.log").open("w") as venue_log, (job / "listen.log").open("w") as engine_log:
            venue = subprocess.Popen([venue_bin], cwd=VENUE, env={**os.environ, "CONFIG": str(venue_toml)},
                                     stdout=venue_log, stderr=subprocess.STDOUT)
            try:
                for _ in range(200):
                    if socket.is_socket() or venue.poll() is not None:
                        break
                    time.sleep(.025)
                if not socket.is_socket():
                    raise RuntimeError(f"{name}: venue could not open its Unix socket")
                start = time.monotonic()
                subprocess.run([listen], cwd=ENGINE, env={**os.environ, "CONFIG": str(engine_toml)},
                               stdout=engine_log, stderr=subprocess.STDOUT, check=True)
                elapsed = time.monotonic() - start
            finally:
                if venue.poll() is None:
                    venue.terminate()
                venue.wait(timeout=30)
    log = (job / "listen.log").read_text()
    ticks = int(re.findall(r"\bticks=(\d+)", log)[-1])
    summary = reconcile(job, elapsed, ticks)
    (job / "result.json").write_text(json.dumps(summary, indent=2) + "\n")
    print(f"{name}: {ticks:,} ticks in {elapsed:.1f}s", flush=True)
    return summary


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--output", required=True, type=Path)
    parser.add_argument("--listen", type=Path, default=ENGINE / "build/listen")
    parser.add_argument("--venue", type=Path, default=VENUE / "build/population_venue")
    parser.add_argument("--parallel", type=int, default=4)
    parser.add_argument("--suite", choices=("matrix", "policies", "holdout", "legacy", "effective"), default="matrix")
    parser.add_argument("--effective-from", type=Path)
    parser.add_argument("--only", nargs="+", help="run only these job names from the selected suite")
    args = parser.parse_args()
    output, listen, venue_bin = (p.resolve() for p in (args.output, args.listen, args.venue))
    output.mkdir(parents=True, exist_ok=True)
    if args.suite == "matrix":
        jobs = [(f"{mode}-{method}", mode, method, None, None)
                for mode in ("staged", "portfolio") for method in METHODS]
    elif args.suite == "policies":
        jobs = [(f"full-{policy}", "portfolio", "analytical", policy, None) for policy in POLICIES]
    elif args.suite == "holdout":
        periods = (("march", "20260309", "20260331"), ("april", "20260401", "20260408"))
        jobs = [(f"{name}-{policy}", "portfolio", "analytical", policy, delivery)
                for name, first, last in periods for delivery in [prepare_delivery(output, name, first, last)]
                for policy in POLICIES]
    elif args.suite == "effective":
        if not args.effective_from:
            parser.error("--effective-from is required for the effective suite")
        jobs = [("staged-effective", "staged", "off", None, None)]
    else:
        jobs = [("staged-legacy", "staged", "off", None, None)]
    if args.only:
        unknown = set(args.only) - {job[0] for job in jobs}
        if unknown:
            parser.error("unknown jobs for this suite: " + ", ".join(sorted(unknown)))
        jobs = [job for job in jobs if job[0] in args.only]
    with concurrent.futures.ThreadPoolExecutor(max_workers=args.parallel) as pool:
        work = [pool.submit(replay, output, listen, venue_bin, *job,
                            input_config=args.effective_from, legacy=args.suite == "legacy") for job in jobs]
        failures = []
        for future in concurrent.futures.as_completed(work):
            if error := future.exception():
                failures.append(str(error))
                print(error, flush=True)
        if failures:
            raise SystemExit(1)


if __name__ == "__main__":
    main()
