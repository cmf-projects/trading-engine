"""Compare entry forecasts, historical review grids and actual venue fills for a one-lot market-IV replay."""

import argparse
from bisect import bisect_left
import csv
from collections import Counter, defaultdict
from datetime import datetime, timedelta, timezone
from math import ceil, isfinite, sqrt
from pathlib import Path
from statistics import mean, median
import subprocess
import tomllib
from zoneinfo import ZoneInfo


NS = 10**9
DEFAULT_STEP_NS = 100_000_000
DEFAULT_IOC_DELAY_NS = 30_000_000
SESSION_GAP_NS = 3_600 * NS  # Venue jumps over gaps longer than one hour.
SECONDS_PER_YEAR = 365 * 86400
COMPONENTS = ("initial", "rebalance", "closing")
FORECAST_COSTS = ("initial_hedge_cost", "expected_rebalance_cost", "expected_closing_hedge_cost")


def rows(path, skip=0):
    with path.open() as stream:
        for _ in range(skip):
            next(stream)
        yield from csv.DictReader(stream, delimiter="\t")


def decision_time(fill):
    return int(fill.get("decision_time_ns") or 0) or int(fill["time_ns"])


def expiry_timestamp(row, clock=None):
    date = row.get("expiry")
    if date and date not in ("0", "-"):
        zone = ZoneInfo(clock["timezone"]) if clock else timezone.utc
        minute = clock["option_expiry_minute"] if clock else 0
        expiry = datetime.strptime(date, "%Y%m%d") + timedelta(minutes=minute)
        return int(expiry.replace(tzinfo=zone).timestamp()) * NS
    return None


def settle_episode(episode, fills, future_point_value, fee, clock=None):
    expiry = expiry_timestamp(episode["entry"], clock)
    entry_fill = int(episode["entry"]["time_ns"])
    exit_fill = int(episode["exit"]["time_ns"]) if episode["exit"] else None
    last_fill = exit_fill
    costs = dict.fromkeys(COMPONENTS, 0.)
    inventory = Counter()
    lots = 0
    after_expiry_cost = 0.
    after_expiry_lots = 0
    for fill in fills:
        qty = int(fill["qty"])
        signed = int(fill["sign"]) * qty
        inventory[fill.get("instrument")] += signed
        lots += qty
        decision = decision_time(fill)
        if decision <= entry_fill:
            component = "initial"
        elif exit_fill is not None and decision >= exit_fill:
            component = "closing"
        else:
            component = "rebalance"
        cost = signed * (float(fill["price"]) - float(fill["decision_mid"])) * future_point_value + qty * fee
        costs[component] += cost
        fill_time = int(fill["time_ns"])
        if last_fill is not None:
            last_fill = max(last_fill, fill_time)
        if expiry is not None and fill_time > expiry:
            after_expiry_cost += cost
            after_expiry_lots += qty
    future_flat = not any(inventory.values())
    return dict(episode, actual=sum(costs.values()), costs=costs, lots=lots, expiry=expiry,
                future_flat=future_flat, closed_ns=last_fill if future_flat else None, after_expiry_cost=after_expiry_cost,
                after_expiry_lots=after_expiry_lots)


def episodes(trades, future_point_value, fee, clock=None):
    episode = None
    futures = []
    for fill in trades:
        if fill["right"] not in ("C", "P"):
            futures.append(fill)
            continue
        signed = int(fill["sign"]) * int(fill["qty"])
        if signed == 1 and (episode is None or episode["exit"] is not None):
            # The new entry waits for the previous IOCs. Its own futures Fill
            # may appear before its option Fill within the same tick.
            start = decision_time(fill)
            if episode is not None:
                yield settle_episode(episode, (f for f in futures if decision_time(f) < start),
                                     future_point_value, fee, clock)
            futures = [f for f in futures if decision_time(f) >= start]
            episode = {"entry": fill, "exit": None}
        elif (signed == -1 and episode is not None and episode["exit"] is None
              and fill["instrument"] == episode["entry"]["instrument"]):
            episode["exit"] = fill
        else:
            raise ValueError("expected a single option lot and flat inventory between entries")
    if episode is not None:
        yield settle_episode(episode, futures, future_point_value, fee, clock)


def number(row, field):
    return float(row.get(field) or "nan")


def original_window(episode, expiry_ns, holding_ns, step_ns, delay_ns=0, exit_events=()):
    if episode["exit"] is None:
        return "open_option"
    if not episode["future_flat"]:
        return "open_future"
    end = int(episode["exit"]["time_ns"])
    if expiry_ns is not None and episode["closed_ns"] > expiry_ns:
        return "after_expiry"
    if holding_ns is None:
        return "missing_entry_horizon"
    start = int(episode["entry"]["time_ns"])
    deadline = start + holding_ns
    close_decision = int(episode["exit"].get("decision_time_ns") or 0)
    if not close_decision or (step_ns != -1 and step_ns <= 0):
        return "unknown_timing"
    match_after = close_decision + max(1, delay_ns)
    if end < match_after:
        return "unknown_timing"
    if close_decision < deadline:
        return "early_exit"

    # Exit diagnostics record every tick while the option is held. The exit
    # Fill marks the final tick of that history, when the option is already flat.
    due = bisect_left(exit_events, deadline)
    eligible = bisect_left(exit_events, match_after)
    if ((due < len(exit_events) and exit_events[due] < close_decision)
            or (eligible < len(exit_events) and exit_events[eligible] < end)):
        return "late_exit"
    decision_tick = bisect_left(exit_events, close_decision)
    has_history = (exit_events and exit_events[0] == start and decision_tick < len(exit_events)
                   and exit_events[decision_tick] == close_decision)
    if has_history:
        if end - deadline - max(1, delay_ns) > SESSION_GAP_NS:
            return "market_gap"
        return "comparable"

    # Without a tick log, use the fixed grid only over spans too short for a
    # venue clock jump. An exact deadline or minimum latency proves timeliness
    # even without a grid.
    decision_known = close_decision == deadline
    match_known = end == match_after
    if step_ns > 0:
        if close_decision - start <= SESSION_GAP_NS:
            first_due = start + ((holding_ns + step_ns - 1) // step_ns) * step_ns
            if close_decision > first_due:
                return "late_exit"
            decision_known = close_decision == first_due
        if end - close_decision <= SESSION_GAP_NS:
            match_delay = max(1, (delay_ns + step_ns - 1) // step_ns) * step_ns
            if end > close_decision + match_delay:
                return "late_exit"
            match_known = end == close_decision + match_delay
    return "comparable" if decision_known and match_known else "unknown_timing"


def entry_holding_ns(snapshot, strategy):
    exact = snapshot.get("holding_ns")
    if exact:
        return int(exact)
    seconds = number(snapshot, "holding_seconds")
    if isfinite(seconds):
        # Legacy snapshots represented an integer venue duration as decimal seconds.
        return round(seconds * NS)
    seconds = number(strategy, "holding_seconds")
    return ceil(seconds * NS) if isfinite(seconds) else None


def compare_original(entries):
    print("entry_method\tcomponent\tepisodes\tactual_cost\tforecast_cost\tbias_per_episode\tMAE_per_episode"
          "\tP90_coverage\tP90_episodes\tRMSE_per_episode\tP95_coverage\tP95_episodes")
    for method, pairs in sorted(entries.items()):
        for component, column in zip((*COMPONENTS, "total"), (*FORECAST_COSTS, "expected_hedge_cost")):
            priced = [(actual[component], number(snapshot, column), number(snapshot, "hedge_cost_p90"),
                       number(snapshot, "hedge_cost_p95"))
                      for actual, snapshot in pairs if isfinite(number(snapshot, column))]
            if not priced:
                continue
            errors = [expected - actual for actual, expected, _, _ in priced]
            p90 = [actual <= limit for actual, _, limit, _ in priced
                   if method == "monte_carlo" and component == "total" and isfinite(limit)]
            p95 = [actual <= limit for actual, _, _, limit in priced
                   if method == "monte_carlo" and component == "total" and isfinite(limit)]
            print(f"{method}\t{component}\t{len(priced)}\t{sum(x[0] for x in priced):.8g}\t"
                  f"{sum(x[1] for x in priced):.8g}\t{mean(errors):.8g}\t{mean(map(abs, errors)):.8g}\t"
                  f"{mean(p90) if p90 else float('nan'):.8g}\t{len(p90)}\t"
                  f"{sqrt(mean(error**2 for error in errors)):.8g}\t"
                  f"{mean(p95) if p95 else float('nan'):.8g}\t{len(p95)}")


def replay(slot, binary, band):
    with (slot / "config.toml").open("rb") as stream:
        config = tomllib.load(stream)
    market_time = config.get("market_time")
    strategy = config["strategy"]
    dump = strategy["dump"]
    if strategy["qty"] != 1 or config["smile"]["greeks_mode"] != "market":
        raise ValueError("expected a one-lot replay with market IV")
    future_value = dump.get("future_multiplier", 1.) * dump.get("future_fx_to_pnl", 1.)
    sample = list(episodes(rows(slot / f'trades_{strategy["mode"]}.tsv', 3),
                           future_value, dump.get("futures_fee_per_contract", 0.), market_time))
    wanted = {(str(decision_time(x["entry"])), x["entry"]["instrument"]) for x in sample}
    clocks = {clock for clock, _ in wanted}
    snapshots = {}
    legacy_rates = {}
    if sample:
        for row in rows(slot / "gamma_scores.tsv"):
            clock = row["time_ns"]
            if clock not in clocks:
                continue
            key = (clock, row["instrument"])
            if key in wanted:
                snapshots[key] = row
            # Legacy dumps only imply the unit rate on ticks with forecast turnover.
            if "hedge_cost_per_contract" not in row:
                volume = number(row, "expected_hedge_volume")
                cost = number(row, "expected_rebalance_cost")
                if isfinite(volume) and volume > 0 and isfinite(cost) and cost >= 0:
                    legacy_rates[clock] = cost / volume

    risk_path = slot / "hedge_risk.tsv"
    risk = [(int(row["time_ns"]), float(row["residual_delta"]) - float(row["future_qty"]))
            for row in rows(risk_path) if int(row["option_qty"]) == 1] if sample and risk_path.exists() else []
    cursor = 0
    arguments = []
    included = {}
    windows = Counter()
    original = defaultdict(list)
    exclusions = Counter()
    step_ns = config.get("step_ns", DEFAULT_STEP_NS)
    delay_ns = config.get("delta_ns", DEFAULT_IOC_DELAY_NS)
    exit_events = defaultdict(list)
    exit_path = slot / "gamma_exit.tsv"
    if sample and exit_path.exists():
        for row in rows(exit_path):
            if row.get("first_fill_ns"):
                exit_events[int(row["first_fill_ns"])].append(int(row["time_ns"]))
    for index, episode in enumerate(sample, 1):
        entry = episode["entry"]
        clock = str(decision_time(entry))
        snapshot = snapshots.get((clock, entry["instrument"]))
        expiry_ns = episode["expiry"] or expiry_timestamp(snapshot or {}, market_time)
        events = exit_events.get(int(entry["time_ns"]), ())
        window = original_window(episode, expiry_ns, entry_holding_ns(snapshot or {}, strategy),
                                 step_ns, delay_ns, events)
        windows[window] += 1
        start = int(entry["time_ns"])
        if window == "comparable" and snapshot and isfinite(episode["actual"]):
            if isfinite(number(snapshot, "expected_hedge_cost")):
                original[snapshot.get("hedge_cost_method", "unknown")].append(
                    (dict(episode["costs"], total=episode["actual"]), snapshot))
        if window in ("after_expiry", "open_option", "open_future"):
            extra = ""
            if window == "after_expiry":
                extra = (f" post_expiry_seconds={(episode['closed_ns'] - expiry_ns) / NS:.8g}"
                         f" post_expiry_cost={episode['after_expiry_cost']:.8g}"
                         f" post_expiry_lots={episode['after_expiry_lots']}")
            exclusions[window] += 1
            print(f"excluded_episode={start} reason={window}{extra} actual_cost={episode['actual']:.8g}"
                  f" actual_lots={episode['lots']}")
            continue
        if not snapshot or expiry_ns is None:
            reason = "missing_entry_snapshot"
        elif not isfinite(episode["actual"]):
            reason = "missing_execution_cost"
        else:
            unit = number(snapshot, "hedge_cost_per_contract")
            if "hedge_cost_per_contract" not in snapshot:
                unit = legacy_rates.get(clock, float("nan"))
            reason = "missing_hedge_cost_per_contract" if not isfinite(unit) or unit < 0 else None
        if reason:
            exclusions[reason] += 1
            print(f"excluded_episode={start} reason={reason}")
            continue

        end = int(episode["exit"]["time_ns"])
        observations = []
        while cursor < len(risk) and risk[cursor][0] < end:
            timestamp, delta = risk[cursor]
            if timestamp >= start and isfinite(delta):
                observations.append(((timestamp - start) / NS, delta))
            cursor += 1
        tenor = (expiry_ns - int(clock)) / (NS * SECONDS_PER_YEAR)
        opt_fx = dump.get("option_fx_overrides", {}).get(snapshot["instrument"], dump.get("option_fx_to_pnl", 1.))
        scale = float(snapshot["multiplier"]) * opt_fx / future_value
        duration = (end - start) / NS
        forecast_duration = (end - int(clock)) / NS if market_time else duration
        inputs = (number(snapshot, "strike"), number(snapshot, "iv"), tenor, scale, band,
                  number(snapshot, "forward"), number(snapshot, "forecast_rv"), forecast_duration,
                  float(config["tick_size"]), strategy["hedge_cost_ticks"])
        if not all(map(isfinite, inputs)):
            exclusions["invalid_snapshot"] += 1
            print(f"excluded_episode={start} reason=invalid_snapshot")
            continue
        clock_inputs = (clock, start, duration) if market_time else ()
        arguments.append(" ".join(map(str, (index, snapshot["right"], *inputs, len(observations), *clock_inputs))))
        arguments.extend(f"{elapsed} {delta}" for elapsed, delta in observations)
        included[str(index)] = (episode, unit, duration)

    print("entry_windows " + " ".join(f"{name}={windows[name]}" for name in
          ("comparable", "early_exit", "late_exit", "after_expiry", "open_option", "open_future", "market_gap",
           "missing_entry_horizon", "unknown_timing")))
    compare_original(original)

    estimates = defaultdict(list)
    priced_episodes = set()
    if arguments:
        command = [str(binary.resolve()), "--replay"]
        if market_time:
            command.append(str(slot / "config.toml"))
        run = subprocess.run(command, input="\n".join(arguments) + "\n",
                             text=True, capture_output=True, check=True)
        for row in csv.DictReader(run.stdout.splitlines(), delimiter="\t"):
            episode, unit, _ = included[row["episode"]]
            if row.get("status", "ok") != "ok":
                print(f"excluded_forecast_episode={episode['entry']['time_ns']} step_seconds={row['step_seconds']}"
                      f" method={row['method']} reason={row['status']}")
                continue
            lots = sum(float(row[field]) for field in ("initial_lots", "rebalance_lots", "closing_lots"))
            expected = lots * unit
            p90, p95 = (number(row, name) * unit for name in ("p90", "p95"))
            estimates[(int(row["step_seconds"]), row["method"])].append((expected, episode["actual"], lots, p90, p95))
            if row["method"] != "historical_grid":
                priced_episodes.add(row["episode"])
    actuals = [value for key, value in included.items() if key in priced_episodes]
    unpriceable = len(included) - len(actuals)
    if unpriceable:
        exclusions["unpriceable_replay"] = unpriceable
    excluded = len(sample) - len(actuals)
    print(f"episodes={len(actuals)} excluded={excluded} "
          f"median_holding_seconds={median(x[2] for x in actuals) if actuals else float('nan'):.8g} "
          f"actual_cost={sum(x[0]['actual'] for x in actuals):.8g} "
          f"actual_lots={sum(x[0]['lots'] for x in actuals)}")
    if exclusions:
        print("exclusion_reasons " + " ".join(f"{reason}={n}" for reason, n in sorted(exclusions.items())))
    print("step_seconds\tmethod\ttotal_cost\tMAE_per_episode\ttotal_lots\tepisodes\tactual_cost"
          "\tbias_per_episode\tRMSE_per_episode\tP90_coverage\tP90_episodes\tP95_coverage\tP95_episodes")
    for (step, method), values in sorted(estimates.items(), reverse=True):
        errors = [expected - actual for expected, actual, _, _, _ in values]
        p90 = [actual <= bound for _, actual, _, bound, _ in values if isfinite(bound)]
        p95 = [actual <= bound for _, actual, _, _, bound in values if isfinite(bound)]
        print(f"{step}\t{method}\t{sum(x[0] for x in values):.8g}\t{mean(abs(x[0] - x[1]) for x in values):.8g}"
              f"\t{sum(x[2] for x in values):.8g}\t{len(values)}\t{sum(x[1] for x in values):.8g}\t"
              f"{mean(errors):.8g}\t{sqrt(mean(error**2 for error in errors)):.8g}\t"
              f"{mean(p90) if p90 else float('nan'):.8g}\t{len(p90)}\t"
              f"{mean(p95) if p95 else float('nan'):.8g}\t{len(p95)}")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("slot", type=Path, help="directory with the full-diagnostics venue replay dump")
    parser.add_argument("--binary", type=Path, default=Path("build/hedge_forecast_bench"))
    parser.add_argument("--band", type=float, default=.5, help="fixed band for comparisons on identical positions")
    args = parser.parse_args()
    replay(args.slot, args.binary, args.band)
