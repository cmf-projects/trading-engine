"""Run chronological training and four out-of-sample comparisons using venue and listen."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import subprocess
import sys
import time
import tomllib


def dump_toml(table, section=""):
    lines = [f"[{section}]"] if section else []
    for key, value in table.items():
        if not isinstance(value, dict):
            lines.append(f"{key} = {json.dumps(value, ensure_ascii=False)}")
    for key, value in table.items():
        if isinstance(value, dict):
            lines.extend(["", dump_toml(value, f"{section}.{key}" if section else key)])
    return "\n".join(lines)


def replay(args, label, date, approximation, greeks, dynamics):
    with args.config.open("rb") as f:
        cfg = tomllib.load(f)
    sock = args.output / f"{label}.sock"
    cfg.update(uds_path=str(sock), population_id=label, step_ns=1_000_000_000)
    for side in ("opt", "fut"):
        delivery = args.dataset / side / date
        if not delivery.is_dir():
            raise ValueError(f"missing delivery {delivery}")
        cfg[f"{side}_dataset"] = str(delivery)
    cfg["strategy"].update(mode="train", qty=10, position_limit=10)
    cfg["strategy"]["dump"]["dir"] = str(args.output / "dump")
    cfg["smile"].update(approximation=approximation, greeks_mode=greeks)
    cfg["smile"]["dynamics"].update(mode=dynamics, model_path=str(args.output / "trained.json"),
                                    forgetting_factor=1.0)
    config = args.output / (label + ".toml")
    config.write_text(dump_toml(cfg) + "\n")
    with (args.output / f"{label}.venue.log").open("w") as v, (args.output / f"{label}.listen.log").open("w") as l:
        venue = subprocess.Popen([args.venue], cwd=args.venue.parent.parent,
                                 env={**os.environ, "POPULATION_UDS": str(sock)}, stdout=v, stderr=subprocess.STDOUT)
        try:
            deadline = time.monotonic() + 10
            while not sock.is_socket():
                if time.monotonic() > deadline or venue.poll() is not None:
                    raise RuntimeError(f"venue failed to start for {label}")
                time.sleep(.05)
            subprocess.run([args.listen], cwd=args.output, env={**os.environ, "CONFIG": str(config)},
                           stdout=l, stderr=subprocess.STDOUT, check=True, timeout=600)
        finally:
            if venue.poll() is None:
                venue.terminate()
            venue.wait(timeout=10)


def main():
    repo = Path(__file__).resolve().parents[1]
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("output", type=Path, help="new directory for checkpoints, diagnostics and configurations")
    parser.add_argument("--listen", type=Path, default=repo / "build/listen")
    parser.add_argument("--venue", type=Path, default=repo.parent / "backtest-engine/build/population_venue")
    parser.add_argument("--dataset", type=Path, default=repo.parent / "backtest-engine/data-xeur/june")
    parser.add_argument("--config", type=Path, default=repo / "options/engine-june.toml")
    parser.add_argument("--train", nargs="+", default=["20260309", "20260310", "20260311", "20260312", "20260313"])
    parser.add_argument("--test", default="20260316")
    args = parser.parse_args()
    if args.train != sorted(set(args.train)) or args.test <= args.train[-1]:
        parser.error("TRAIN dates must increase strictly and precede TEST")
    for name in ("output", "listen", "venue", "dataset", "config"):
        setattr(args, name, getattr(args, name).resolve())
    args.output.mkdir(parents=True, exist_ok=False)
    for i, day in enumerate(args.train):
        replay(args, "train" + day, day, "svi", "market", "adaptive" if i else "train")
    model = args.output / "trained.json"
    digest = hashlib.sha256(model.read_bytes()).digest()
    for label, approx, greeks in [("spline", "spline", "market"), ("market", "svi", "market"),
                                  ("svi", "svi", "svi"), ("effective", "svi", "effective")]:
        replay(args, label, args.test, approx, greeks, "disabled" if approx == "spline" else "frozen")
        if hashlib.sha256(model.read_bytes()).digest() != digest:
            raise RuntimeError(f"{label} changed the TRAIN checkpoint")
    subprocess.run([sys.executable, Path(__file__).with_name("compare_smile_runs.py"), args.output / "dump"], check=True)


if __name__ == "__main__":
    main()
