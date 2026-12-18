"""Validate IV surface snapshots and align forecasts by market coordinates."""

from bisect import bisect_left, bisect_right
from collections import Counter
from dataclasses import dataclass
from datetime import date
from itertools import groupby
from typing import NamedTuple
import json
import math


NS = 1_000_000_000
REQUIRED = {
    "instruments": {"underlying_id", "expiry", "expiry_ns"},
    "observations": {"observation_id", "ts_ns", "underlying_id", "expiry", "k", "iv", "quote_ts_ns",
                     "valid_until_ns", "status"},
    "forecasts": {"forecast_id", "underlying_id", "expiry", "k", "estimator_id", "origin_ts_ns",
                  "target_ts_ns", "horizon_seconds", "origin_observation_id", "predicted_iv", "status"},
    "scores": {"forecast_id", "target_observation_id", "actual_iv", "score_status", "fact_ts_ns",
               "fact_available_ts_ns"},
}


class Node(NamedTuple):
    observation_id: str
    status: str
    iv: float | None
    quote: int | None
    close: int


@dataclass(frozen=True, slots=True)
class Point:
    status: str
    score_status: str
    predicted: float | None = None
    actual: float | None = None
    fact: tuple | None = None


def iv_value(row, field):
    if not row["status"] or (row["status"] == "ok") != bool(row[field]):
        raise ValueError(f"inconsistent {field} and status")
    if row[field]:
        value = float(row[field])
        if not math.isfinite(value) or value < 0:
            raise ValueError(f"invalid {field}")
        return value
    return None


def coordinate(row, expiries, grid):
    contract = row["underlying_id"], row["expiry"]
    k = float(row["k"])
    if contract not in expiries or k not in grid:
        raise ValueError(f"unknown surface contract or coordinate: {contract}, k={k}")
    return contract, k


def snapshots(observations, expiries, grid, max_age):
    nodes, sizes, stamps = {}, Counter(), set()
    for oid, row in observations.items():
        contract, k = coordinate(row, expiries, grid)
        ts = int(row["ts_ns"])
        quote = int(row["quote_ts_ns"]) if row["quote_ts_ns"] else None
        close = int(row["valid_until_ns"])
        iv = iv_value(row, "iv")
        if ts < 0 or close < 0 or (quote is not None and not 0 <= quote <= ts):
            raise ValueError(f"observation {oid}: invalid surface time")
        if iv is not None and (quote is None or ts - quote > max_age or not ts < close <= expiries[contract]):
            raise ValueError(f"observation {oid}: stale or expired surface node")
        if (contract, k, ts) in nodes:
            raise ValueError(f"duplicate surface observation at {contract}, k={k}, ts={ts}")
        nodes[contract, k, ts] = Node(oid, row["status"], iv, quote, close)
        sizes[contract, ts] += 1
        stamps.add(ts)
    if any(size != len(grid) for size in sizes.values()):
        raise ValueError("incomplete surface observation grid")
    return nodes, sorted(stamps)


@dataclass
class History:
    nodes: dict
    stamps: list[int]
    expiries: dict
    max_age: int
    reached_ns: int

    def resolve(self, row, score, contract, k, origin, target):
        """The latest snapshot replaces every node, including missing ones."""
        fid = row["forecast_id"]
        start = self.nodes.get((contract, k, origin))
        if not start or row["origin_observation_id"] != start.observation_id:
            raise ValueError(f"forecast {fid}: invalid surface origin observation")
        predicted = iv_value(row, "predicted_iv")
        status, result = row["status"], score["score_status"]
        expired = target >= self.expiries[contract]
        if ((status == "expired_before_target") != expired or
                (not expired and start.status != "ok" and status != start.status)):
            raise ValueError(f"forecast {fid}: inconsistent surface expiry or origin status")
        if result != "scored" and any(score[name] for name in (
                "target_observation_id", "actual_iv", "fact_ts_ns", "fact_available_ts_ns")):
            raise ValueError(f"forecast {fid}: unexpected surface fact for {result}")
        if status != "ok":
            if result != status or result == "scored":
                raise ValueError(f"forecast {fid}: inconsistent rejected surface forecast")
            return Point(status, result)
        if result == "unfinished_horizon":
            if self.reached_ns >= target:
                raise ValueError(f"forecast {fid}: unfinished surface horizon already reached")
            return Point(status, result, predicted)

        stamp = self.stamps[bisect_right(self.stamps, target) - 1]
        node = self.nodes.get((contract, k, stamp))
        if node and (node.status == "session_closed" or (node.close and target >= node.close)):
            expected = "session_closed"
        elif not node or node.iv is None or target - node.quote > self.max_age:
            expected = "missing_target_node"
        else:
            expected = "scored"
        if result != expected:
            raise ValueError(f"forecast {fid}: expected {expected}, got {result}")
        if result != "scored":
            return Point(status, result, predicted)
        if score["target_observation_id"] != node.observation_id or float(score["actual_iv"]) != node.iv:
            raise ValueError(f"forecast {fid}: invalid surface target observation or fact")
        available = int(score["fact_available_ts_ns"])
        # The next sample settles a crossed target. After expiry an empty tick
        # can settle it before another slice appears. Finish can also settle it.
        pos = bisect_left(self.stamps, target)
        if (int(score["fact_ts_ns"]) != stamp or available < target or
                (pos < len(self.stamps) and available != self.stamps[pos] and
                 not self.expiries[contract] <= available < self.stamps[pos])):
            raise ValueError(f"forecast {fid}: invalid surface fact times")
        return Point(status, result, predicted, node.iv, (stamp, available, node.quote, node.close, node.iv))


def load_points(manifest, contracts, instruments, observations, forecasts, scores):
    grid = manifest["surface_k"]
    if (not isinstance(grid, list) or not grid or
            any(type(k) not in (int, float) or not math.isfinite(k) for k in grid) or sorted(set(grid)) != grid):
        raise ValueError("surface_k must be finite and strictly increasing")
    if (manifest["horizon_clock"] != "calendar_seconds" or manifest["target_matching"] != "latest_surface_as_of"
            or manifest["invalid_observation_policy"] != "no_carry"
            or manifest["models"][0]["kind"] != "surface_persistence"):
        raise ValueError("incompatible surface model or fact policy")
    if forecasts.keys() != scores.keys():
        raise ValueError("scores and forecasts must have the same forecast IDs")
    expiries = {}
    for row in instruments:
        contract = row["underlying_id"], row["expiry"]
        expiry = int(row["expiry_ns"])
        if not contract[0] or len(contract[1]) != 8 or expiry <= 0 or contract in expiries:
            raise ValueError(f"invalid or duplicate surface contract: {contract}")
        date.fromisoformat(contract[1])
        if contracts.setdefault(contract, expiry) != expiry:
            raise ValueError(f"incompatible surface contract: {contract}")
        expiries[contract] = expiry

    max_age = manifest["max_quote_age_seconds"] * NS
    grid = set(grid)
    nodes, stamps = snapshots(observations, expiries, grid, max_age)
    # Finish may settle forecasts after the last recorded observation.
    last_fact = max((int(row["fact_available_ts_ns"]) for row in scores.values()
                     if row["score_status"] == "scored"), default=0)
    history = History(nodes, stamps, expiries, max_age, max(stamps[-1] if stamps else 0, last_fact))
    horizons = manifest["horizons_seconds"]
    points, sizes = {}, Counter()
    for fid, row in forecasts.items():
        contract, k = coordinate(row, expiries, grid)
        origin, target, horizon = map(int, (row["origin_ts_ns"], row["target_ts_ns"], row["horizon_seconds"]))
        if (row["estimator_id"] != manifest["models"][0]["id"] or horizon not in horizons
                or origin + horizon * NS != target or origin >= expiries[contract]):
            raise ValueError(f"forecast {fid}: incompatible estimator ID or target time")
        key = horizon, *contract, k, origin, target
        if key in points:
            raise ValueError(f"duplicate surface forecast at {key}")
        points[key] = history.resolve(row, scores[fid], contract, k, origin, target)
        sizes[contract, origin] += 1
    # Each (k, horizon) pair was checked for membership and uniqueness above.
    for (contract, origin), size in sizes.items():
        if size != len(grid) * len(horizons):
            raise ValueError(f"incomplete surface forecast grid for {contract} at {origin}")
    return points


def groups(keys):
    # Sort once by horizon, underlying, expiry, k, origin, target. Each
    # aggregate pools individual nodes, so sparse slices get no extra weight.
    yield "all", (), keys
    for scope, length in (("horizon", 1), ("expiry", 3), ("node", 4)):
        for prefix, rows in groupby(keys, key=lambda key: key[:length]):
            yield scope, prefix, list(rows)


def summary_rows(slots, horizon):
    keys = sorted({key for _, _, sample in slots for key in sample if horizon is None or key[0] == horizon})
    if horizon is not None and not keys:
        raise ValueError("no forecasts for the selected surface")
    common = set()
    for key in keys:
        facts = [sample[key].fact for _, _, sample in slots if key in sample and sample[key].fact is not None]
        if len(set(facts)) > 1:
            raise ValueError(f"different facts at {key}")
        if len(facts) == len(slots):
            common.add(key)

    for scope, prefix, subset in groups(keys):
        duration, underlying, expiry, k = prefix + (None,) * (4 - len(prefix))
        shared = [key for key in subset if key in common]
        for index, (directory, model, sample) in enumerate(slots, 1):
            forecasts = Counter(sample[key].status for key in subset if key in sample)
            scores = Counter(sample[key].score_status for key in subset if key in sample)
            n, issued, scored = forecasts.total(), forecasts["ok"], scores["scored"]
            yield {
                "slot": index, "journal": str(directory), "estimator_id": model,
                "scope": scope, "underlying_id": underlying, "expiry": expiry, "k": k, "horizon_seconds": duration,
                "n_forecasts": n, "n_issued": issued, "n_scored": scored, "n_common": len(shared),
                "issued_fraction": issued / n if n else None, "valid_fraction": scored / n if n else None,
                "common_fraction": len(shared) / n if n else None,
                "forecast_status_counts": json.dumps(forecasts, sort_keys=True),
                "score_status_counts": json.dumps(scores, sort_keys=True),
            }, [sample[key] for key in shared]
