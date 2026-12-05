"""Run with python3 tests/compare_hedge_replay_test.py [build/hedge_forecast_bench] [build/feed_exit_test]."""

import csv
import importlib.util
from pathlib import Path
import subprocess
import sys
from tempfile import TemporaryDirectory
import unittest


ROOT = Path(__file__).resolve().parents[1]
BINARY = Path(sys.argv.pop(1)).resolve() if len(sys.argv) > 1 else ROOT / "build/hedge_forecast_bench"
FEED_BINARY = Path(sys.argv.pop(1)).resolve() if len(sys.argv) > 1 else None
NS = 10**9
EXPIRY = 1767312000  # 2026-01-02 UTC


def fill(time, sign, right, decision, price):
    return {
        "time_ns": time * NS, "decision_time_ns": decision * NS, "sign": sign, "qty": 1,
        "instrument": "F" if right == "-" else "O", "right": right, "expiry": "20260102",
        "price": price, "decision_mid": 100,
    }


def write_tsv(path, values, preamble=""):
    with path.open("w") as stream:
        stream.write(preamble)
        writer = csv.DictWriter(stream, values[0].keys(), delimiter="\t")
        writer.writeheader()
        writer.writerows(values)


class ReplayTest(unittest.TestCase):
    def test_fill_matching_windows_and_zero_turnover(self):
        with TemporaryDirectory() as path:
            slot = Path(path)
            (slot / "config.toml").write_text(
                'step_ns = 1000000000\ntick_size = "0.01"\n'
                '[strategy]\nqty = 1\nmode = "train"\nholding_seconds = 2\nhedge_cost_ticks = 1\n'
                '[strategy.dump]\n[smile]\ngreeks_mode = "market"\n')
            t = EXPIRY - 60
            write_tsv(slot / "trades_train.tsv", [
                fill(t, 1, "C", t - 1, 5),
                fill(t + 3, -1, "C", t + 2, 5),
                fill(t + 3, -1, "-", t, 99),  # Entry hedge delivered after option exit.
                fill(t + 4, 1, "-", t + 3, 101),
                fill(t + 9, -1, "-", t + 8, 100),  # New hedge delivered before new option.
                fill(t + 9, 1, "C", t + 8, 5),
                fill(t + 11, -1, "C", t + 10, 5),
                fill(t + 12, 1, "-", t + 11, 100),
                fill(t + 20, 1, "C", t + 19, 5),
                fill(t + 23, -1, "C", t + 22, 5),
                fill(EXPIRY - 2, 1, "C", EXPIRY - 3, 5),
                fill(EXPIRY - 1, -1, "-", EXPIRY - 2, 99),
                fill(EXPIRY - 1, -1, "C", EXPIRY - 1, 5),
                fill(EXPIRY + 2, 1, "-", EXPIRY + 1, 101),
                fill(EXPIRY + 10, 1, "C", EXPIRY + 9, 5),
            ], "mode\ttrain\npopulation\tsample\nslot\t1\n")
            write_tsv(slot / "gamma_scores.tsv", [
                {
                    "time_ns": clock * NS, "instrument": "O", "expiry": "20260102", "strike": 99, "right": "C",
                    "iv": .2, "forecast_rv": .3, "multiplier": 1, "forward": 100, "holding_seconds": 2,
                    "hedge_cost_method": "monte_carlo", "hedge_cost_per_contract": cost, "expected_hedge_volume": 0,
                    "initial_hedge_cost": cost, "expected_rebalance_cost": 0, "expected_closing_hedge_cost": cost,
                    "expected_hedge_cost": 2 * cost, "hedge_cost_p90": 2 * cost,
                } for clock, cost in ((t - 1, 1), (t + 8, 0), (t + 19, 0), (EXPIRY - 3, 1))
            ])
            result = subprocess.run([sys.executable, str(ROOT / "scripts/compare_hedge_replay.py"),
                                     path, "--binary", str(BINARY)],
                                    text=True, capture_output=True, check=True).stdout
        self.assertIn("reason=after_expiry post_expiry_seconds=2 post_expiry_cost=1 post_expiry_lots=1", result)
        self.assertIn("reason=open_option", result)
        self.assertIn("entry_windows comparable=2 early_exit=1 late_exit=0 after_expiry=1 open_option=1", result)
        self.assertIn("monte_carlo\tinitial\t2\t1\t1\t0\t0", result)
        self.assertIn("monte_carlo\tclosing\t2\t1\t1\t0\t0", result)
        self.assertIn("monte_carlo\ttotal\t2\t2\t2\t0\t0\t1\t2", result)
        self.assertIn("episodes=3 excluded=2", result)
        self.assertIn("actual_cost=2 actual_lots=4", result)
        self.assertIn("600\tanalytical\t2\t0\t6\t3\t2", result)

    def test_future_liquidation_at_expiry_boundary(self):
        spec = importlib.util.spec_from_file_location("replay", ROOT / "scripts/compare_hedge_replay.py")
        replay = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(replay)
        for offset, expected in ((-1, "comparable"), (0, "comparable"), (2, "after_expiry")):
            with self.subTest(offset=offset):
                trades = [
                    fill(EXPIRY - 5, 1, "C", EXPIRY - 6, 5),
                    fill(EXPIRY - 4, -1, "-", EXPIRY - 5, 99),
                    fill(EXPIRY - 1, -1, "C", EXPIRY - 2, 5),
                    fill(EXPIRY + offset, 1, "-", EXPIRY - 1, 101),
                ]
                episode, = replay.episodes(trades, 1, 0)
                self.assertEqual(replay.original_window(episode, EXPIRY * NS, 3 * NS, NS), expected)
                self.assertEqual(episode["after_expiry_cost"], int(offset > 0))

    def test_market_time_cutoff_and_forecast_clock(self):
        with TemporaryDirectory() as path:
            slot = Path(path)
            (slot / "config.toml").write_text(
                'uds_path="/tmp/unused"\npopulation_id="test"\nstep_ns=1000000000\ntick_size="0.01"\n'
                '[market_time]\ntimezone="Europe/Berlin"\nopen_minute=60\nclose_minute=1380\n'
                'option_expiry_minute=900\nweekdays_only=true\nsessions_per_year=252\n'
                '[strategy]\nqty=1\nmode="train"\nholding_seconds=2\nhedge_cost_ticks=1\n'
                '[strategy.dump]\n[smile]\ngreeks_mode="market"\n')
            t = EXPIRY + 13 * 3600
            write_tsv(slot / "trades_train.tsv", [fill(t, 1, "C", t - 1, 5), fill(t + 3, -1, "C", t + 2, 5)],
                      "mode\ttrain\npopulation\tsample\nslot\t1\n")
            write_tsv(slot / "gamma_scores.tsv", [{
                "time_ns": (t - 1) * NS, "instrument": "O", "expiry": "20260102", "strike": 99, "right": "C",
                "iv": .2, "forecast_rv": .3, "multiplier": 1, "forward": 100, "holding_seconds": 2,
                "hedge_cost_method": "monte_carlo", "hedge_cost_per_contract": 0,
                "initial_hedge_cost": 0, "expected_rebalance_cost": 0, "expected_closing_hedge_cost": 0,
                "expected_hedge_cost": 0, "hedge_cost_p90": 0, "hedge_cost_p95": 0,
            }])
            result = subprocess.run([sys.executable, str(ROOT / "scripts/compare_hedge_replay.py"),
                                     path, "--binary", str(BINARY)],
                                    text=True, capture_output=True, check=True).stdout
        self.assertIn("entry_windows comparable=1", result)
        self.assertIn("episodes=1 excluded=0", result)
        self.assertIn("monte_carlo\ttotal\t1\t0\t0\t0\t0\t1\t1\t0\t1\t1", result)

    def test_original_windows_follow_venue_clocks_and_exact_horizons(self):
        t = (EXPIRY - 10_800) * NS
        gap = 7_200 * NS
        cases = (
            ("fixed delayed", NS, 1_500_000_000, "3", None, 3 * NS, 2 * NS, (), "comparable"),
            ("fixed late fill", NS, 1_500_000_000, "3", None, 3 * NS, 3 * NS, (), "late_exit"),
            ("event at deadline", -1, 30_000_000, "3", None, 3 * NS, 600_000_000, (0, 3 * NS), "comparable"),
            ("fixed gap after decision", NS, 1_500_000_000, "3", None, 3 * NS, gap, (0, NS, 2 * NS, 3 * NS), "market_gap"),
            ("event gap after decision", -1, 1_500_000_000, "3", None, 3 * NS, gap, (0, NS, 2 * NS, 3 * NS), "market_gap"),
            ("fixed gap before decision", NS, 1_500_000_000, "3", None, gap, 2 * NS, (0, NS, gap), "market_gap"),
            ("event gap before decision", -1, 1_500_000_000, "3", None, gap, 2 * NS, (0, NS, gap), "market_gap"),
            ("fixed missed decision before gap", NS, 1_500_000_000, "3", None, gap, 2 * NS, (0, NS, 2 * NS, 3 * NS, gap), "late_exit"),
            ("fixed missed match before gap", NS, 1_500_000_000, "3", None, 3 * NS, gap, (0, NS, 2 * NS, 3 * NS, 5 * NS), "late_exit"),
            ("event missed match before gap", -1, 1_500_000_000, "3", None, 3 * NS, gap, (0, NS, 2 * NS, 3 * NS, 5 * NS), "late_exit"),
            ("fixed gap unknown", NS, 1_500_000_000, "3", None, 3 * NS, gap, (), "unknown_timing"),
            ("event gap unknown", -1, 1_500_000_000, "3", None, 3 * NS, gap, (), "unknown_timing"),
            ("first event after deadline", -1, 30_000_000, "3", None, 4 * NS, NS, (0, NS, 4 * NS), "comparable"),
            ("missed event", -1, 30_000_000, "3", None, 4 * NS, NS, (0, 3 * NS, 4 * NS), "late_exit"),
            ("first event unknown", -1, 30_000_000, "3", None, 4 * NS, NS, (), "unknown_timing"),
            ("legacy shortened", NS // 10, 30_000_000, "8.3", None, 8_300_000_000, NS // 10, (), "comparable"),
            ("exact shortened", NS // 10, 30_000_000, "8.300000001", 8_300_000_000, 8_300_000_000,
             NS // 10, (), "comparable"),
            ("one ns early", NS // 10, 30_000_000, "8.3", 8_300_000_001, 8_300_000_000,
             NS // 10, (), "early_exit"),
        )
        for name, step, delay, holding, exact, close, latency, events, expected in cases:
            with self.subTest(name=name), TemporaryDirectory() as path:
                slot = Path(path)
                (slot / "config.toml").write_text(
                    f'step_ns={step}\ndelta_ns={delay}\ntick_size="0.01"\n'
                    '[strategy]\nqty=1\nmode="train"\nholding_seconds=60\nhedge_cost_ticks=1\n'
                    '[strategy.dump]\n[smile]\ngreeks_mode="market"\n')
                write_tsv(slot / "trades_train.tsv", [
                    dict(fill(0, 1, "C", 0, 5), time_ns=t, decision_time_ns=t - NS),
                    dict(fill(0, -1, "C", 0, 5), time_ns=t + close + latency, decision_time_ns=t + close),
                ], "mode\ttrain\npopulation\tsample\nslot\t1\n")
                snapshot = {
                    "time_ns": t - NS, "instrument": "O", "expiry": "20260102", "strike": 99, "right": "C",
                    "iv": .2, "forecast_rv": .3, "multiplier": 1, "forward": 100, "holding_seconds": holding,
                    "hedge_cost_method": "monte_carlo", "hedge_cost_per_contract": 0,
                    "expected_hedge_cost": 0, "hedge_cost_p90": 0, "hedge_cost_p95": 0,
                }
                if exact is not None:
                    snapshot["holding_ns"] = exact
                write_tsv(slot / "gamma_scores.tsv", [snapshot])
                if events:
                    write_tsv(slot / "gamma_exit.tsv", [
                        {"time_ns": t + event, "first_fill_ns": t, "instrument": "O"} for event in events
                    ])
                result = subprocess.run([sys.executable, str(ROOT / "scripts/compare_hedge_replay.py"),
                                         path, "--binary", str(BINARY)],
                                        text=True, capture_output=True, check=True).stdout
                windows = next(line for line in result.splitlines() if line.startswith("entry_windows "))
                self.assertIn(f"{expected}=1", windows)
                self.assertEqual("monte_carlo\ttotal\t1\t0\t0\t0\t0\t1\t1\t0\t1\t1" in result,
                                 expected == "comparable")

    @unittest.skipUnless(FEED_BINARY, "requires the feed exit test executable")
    def test_shortened_entry_is_comparable_after_actual_strategy_exit(self):
        with TemporaryDirectory() as path:
            subprocess.run([str(FEED_BINARY), path], text=True, capture_output=True, check=True)
            slot = Path(path) / "unhedged" / "1"
            with (slot / "gamma_scores.tsv").open() as stream:
                snapshot = next(row for row in csv.DictReader(stream, delimiter="\t")
                                if row["entry_result"] == "selected")
            self.assertEqual(snapshot["holding_ns"], str(8 * NS))
            result = subprocess.run([sys.executable, str(ROOT / "scripts/compare_hedge_replay.py"),
                                     str(slot), "--binary", str(BINARY)],
                                    text=True, capture_output=True, check=True).stdout
            self.assertIn("entry_windows comparable=1 early_exit=0 late_exit=0", result)
            self.assertIn("monte_carlo\ttotal\t1\t0\t0\t0\t0\t1\t1\t0\t1\t1", result)

    def test_unpriceable_episode_does_not_interrupt_benchmark(self):
        result = subprocess.run([str(BINARY), "--replay"], text=True, capture_output=True, check=True, input=(
            "expired C 99.44 .2 .0000019 1 .55 100 .3 61 .01 1 0\n"
            "valid C 99.44 .2 .082 1 .55 100 .3 61 .01 1 0\n")).stdout
        values = list(csv.DictReader(result.splitlines(), delimiter="\t"))
        expired = [r for r in values if r["episode"] == "expired"]
        valid = [r for r in values if r["episode"] == "valid" and r["method"] != "historical_grid"]
        self.assertEqual(len(expired), 20)
        self.assertEqual(len(valid), 15)
        self.assertTrue(all(r["status"] == "after_expiry" for r in expired))
        self.assertTrue(all(r["status"] == "ok" for r in valid))


if __name__ == "__main__":
    unittest.main()
