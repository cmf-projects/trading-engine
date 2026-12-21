#!/usr/bin/env python3
"""EST-20 synthetic sessions. Start population_venue first and put its scripts on PYTHONPATH."""

import argparse
import csv
from datetime import datetime, timezone
import json
import math
import os
from pathlib import Path
import random
import re
from statistics import NormalDist
import subprocess
import tomllib

FUTURE = "FCEU_20260615"
CALL = "EUCO_20260615_C_100"
MINUTE = 60_000_000_000
TRAIN = datetime(2026, 6, 10, 10, tzinfo=timezone.utc)
TEST = datetime(2026, 6, 11, 10, tzinfo=timezone.utc)
# Default XEUR option expiry is 16:00 Europe/Berlin (summer time).
EXPIRY = datetime(2026, 6, 15, 14, tzinfo=timezone.utc)
TRAIN_SEED = 25
SCENARIOS = ("base", "iv_jump", "rv_jump", "gap")
HORIZONS = [300, 900, 1800]
IV = ("persistence", "iv_10m", "iv_30m", "iv_60m")
RV = ("rv_10m", "rv_30m", "har", "mix_20", "mix_40", "mix_60")
CDF = NormalDist().cdf


def ns(t):
    return int(t.timestamp()) * 10**9


def path(start, scenario, seed):
    """Keep both innovations and the latent path through missing quotes."""
    rng = random.Random(seed)
    forward = 100.0
    for i in range(240):
        sigma = 0.0006 if scenario == "rv_jump" and i >= 120 else 0.0003
        if i:
            forward *= math.exp(rng.gauss(0, sigma))
        iv = rng.gauss(0.20, 0.01)
        if scenario == "iv_jump" and i >= 120:
            iv += 0.08
        if scenario == "gap" and 120 <= i < 123:
            continue
        yield ns(start) + i * MINUTE, forward, iv


def call_price(t, forward, iv):
    # Unit-discount Black-76, ACT/365 as in MarketTime::Tenor.
    vol = iv * math.sqrt((ns(EXPIRY) - t) / (365 * 1440 * MINUTE))
    d1 = math.log(forward / 100) / vol + vol / 2
    return forward * CDF(d1) - 100 * CDF(d1 - vol)


def delivery(directory, start, scenario, seed):
    from gen_feather_fixture import write_day

    directory.mkdir(parents=True)
    futures, options = [], []
    for t, forward, iv in path(start, scenario, seed):
        price = call_price(t, forward, iv)
        futures.append((t, 1, forward - 0.001, 5, forward + 0.001, 5))
        options.append((t, 1, price - 0.001, 5, price + 0.001, 5))
    for kind, symbol, rows in (("fut", FUTURE, futures), ("opt", CALL, options)):
        write_day(directory / kind, start.strftime("%Y%m%d"),
                  dict(rows=rows, symbols={symbol: 1}, compression="uncompressed"))


def run_id(directory):
    if directory.name == "train":
        return "run-train"
    return f"run-{directory.parent.name}-{directory.name}"


def header(directory, socket):
    return f'''uds_path = {json.dumps(str(socket), ensure_ascii=False)}
population_id = "{run_id(directory)}"
fut_dataset = {json.dumps(str(directory / "fut"), ensure_ascii=False)}
opt_dataset = {json.dumps(str(directory / "opt"), ensure_ascii=False)}
class_code = "XEUR"
sec_code = "FCEU"
tick_size = "0.000000001"
step_ns = {MINUTE}

[run]
task = "estimator"
mode = "frozen"
dump_dir = {json.dumps(str(directory), ensure_ascii=False)}
workers = 1

[estimator]
start = "cold"
learning = "frozen"
sample_seconds = 60
forecast_seconds = 60
max_quote_age_seconds = 120
horizons_seconds = {HORIZONS}
'''


def har_model(coefficients, training=None):
    weights = ", ".join(f"{h} = {coefficients[str(h)]}" for h in HORIZONS)
    model = f'''id = "har"
kind = "har"
har_windows_seconds = [300, 900, 3600]
har_coefficients = {{ {weights} }}
'''
    if training:
        model += (f'training = {{ future_id = "{training["future_id"]}", '
                  f'sample_seconds = {training["sample_seconds"]}, '
                  f'from_ns = {training["from_ns"]}, until_ns = {training["until_ns"]} }}\n')
    return model


def population(directory, socket, har):
    config = "[population]\n" + header(directory, socket)
    for target, names, first in (("iv", IV, 1), ("rv", RV, 5)):
        group = f"strategies.{target}"
        config += f'\n[{group}]\nmd_lag_ns = 0\nestimator.target = "{target}"\n'
        for name in names:
            if name.startswith("mix_"):
                continue
            config += f'\n[[{group}.estimator.models]]\n'
            if name == "har":
                config += har
            elif name == "persistence":
                config += 'id = "persistence"\nkind = "persistence"\nmin_observations = 1\n'
            else:
                minutes = int(name.split("_")[1][:-1])
                config += (f'id = "{name}"\nkind = "ewma"\nhalf_life_seconds = {minutes * 60}\n'
                           'min_observations = 15\n')
        for slot, name in enumerate(names, first):
            config += f'\n[{group}.variants.{name}]\nslot_id = {slot}\n'
            if name.startswith("mix_"):
                percent = int(name.split("_")[1])
                config += (f'estimator.ensemble.id = "{name}"\n'
                           f'estimator.ensemble.weights = {{ rv_30m = {percent/100}, har = {(100-percent)/100} }}\n')
            else:
                config += f'estimator.model_id = "{name}"\n'
    return config


def check_run(directory, log, names):
    if not re.search(r"\bticks=240 trades=0\b", log):
        raise RuntimeError(f"{directory}: unexpected ticks or trades\n{log}")
    run = directory / run_id(directory)
    if len(names) > 1:
        with (run / "strategies.tsv").open() as f:
            rows = csv.DictReader(f, delimiter="\t")
            actual = [(int(r["slot_id"]), r["variant"], r["status"], r["fills"]) for r in rows]
        if actual != [(i, name, "ok", "0") for i, name in enumerate(names, 1)]:
            raise RuntimeError(f"{directory}: unexpected slot results {actual}")
    for i in range(1, len(names) + 1):
        slot = run / str(i)
        summary = (slot / "summary.txt").read_text().splitlines()
        cfg = tomllib.loads((slot / "config.toml").read_text())
        if cfg["run"]["task"] != "estimator" or not {"fills 0", "open_positions 0"} <= set(summary):
            raise RuntimeError(f"{slot}: unexpected trading state")


def listen(build, directory, config, names):
    source = directory / "session.toml"
    source.write_text(config)
    result = subprocess.run([build / "listen"], env=dict(os.environ, CONFIG=str(source)),
                            stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
    (directory / "listen.log").write_text(result.stdout)
    if result.returncode:
        raise RuntimeError(f"{source}: listen failed\n{result.stdout}")
    check_run(directory, result.stdout, names)
    print(f"{directory}: ticks=240 trades=0 slots={len(names)}", flush=True)


def train(build, directory, socket):
    delivery(directory, TRAIN, "rv_jump", TRAIN_SEED)
    # The catalog requires initial values. Only observations enter fit_rv.
    initial = har_model({str(h): [0.0, 0.5, 0.3, 0.2] for h in HORIZONS})
    config = ("md_lag_ns = 0\n" + header(directory, socket) +
              'target = "rv"\nmodel_id = "har"\n\n[[estimator.models]]\n' + initial)
    listen(build, directory, config, ("har",))
    start = ns(TRAIN)
    end = start + 240 * MINUTE
    observations = directory / run_id(directory) / "1/estimator/observations.tsv"
    result = subprocess.run([build / "fit_rv", directory / "session.toml", observations,
                             FUTURE, str(start), str(end)], check=True, text=True, stdout=subprocess.PIPE)
    (directory / "fitted.toml").write_text(result.stdout)
    model, = tomllib.loads(result.stdout)["estimator"]["models"]
    period = dict(future_id=FUTURE, sample_seconds=60, from_ns=start, until_ns=end)
    if model["training"] != period or end > ns(TEST):
        raise RuntimeError("unexpected HAR training period")
    return har_model(model["har_coefficients"], period)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--root", type=Path, required=True)
    parser.add_argument("--build", type=Path, required=True)
    parser.add_argument("--socket", type=Path, required=True)
    parser.add_argument("--seeds", type=int, default=24, choices=range(1, 25))
    args = parser.parse_args()
    root = args.root.resolve()
    build = args.build.resolve()
    socket = args.socket.resolve()
    if root.exists() and any(root.iterdir()):
        parser.error("--root must be empty")
    har = train(build, root / "train", socket)
    for scenario in SCENARIOS:
        for seed in range(1, args.seeds + 1):
            directory = root / scenario / str(seed)
            delivery(directory, TEST, scenario, seed)
            listen(build, directory, population(directory, socket, har), IV + RV)


if __name__ == "__main__":
    main()
