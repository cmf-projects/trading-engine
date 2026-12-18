import math
from pathlib import Path
import sys
import tempfile
import tomllib
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "scripts"))
import estimator_sessions as sessions


class SessionsTest(unittest.TestCase):
    def test_paired_scenarios(self):
        for seed in range(1, 25):
            base, iv, rv, gap = [list(sessions.path(sessions.TEST, s, seed))
                                 for s in ("base", "iv_jump", "rv_jump", "gap")]
            self.assertEqual(len(base), 240)
            self.assertEqual(base[:120], iv[:120])
            self.assertEqual(base[:120], rv[:120])
            self.assertEqual(base[:120] + base[123:], gap)
            self.assertEqual(base[120][0], 1781179200000000000)  # 12:00 UTC
            for i, (t, forward, vol) in enumerate(base):
                self.assertEqual(t, base[0][0] + i * 60_000_000_000)
                self.assertEqual(iv[i][:2], (t, forward))
                self.assertEqual((rv[i][0], rv[i][2]), (t, vol))
                if i >= 120:
                    self.assertAlmostEqual(iv[i][2] - vol, 0.08)
                    self.assertAlmostEqual(math.log(rv[i][1] / rv[i - 1][1]),
                                           2 * math.log(forward / base[i - 1][1]), places=14)

    def test_black76(self):
        # At the strike with exactly 100 hours to expiry, C = F erf(sigma sqrt(T/8)).
        atm = 100 * math.erf(0.20 * math.sqrt(100 / (365 * 24 * 8)))
        self.assertAlmostEqual(sessions.call_price(sessions.ns(sessions.TEST), 100, 0.20), atm, places=12)

    def test_training_and_population(self):
        self.assertNotIn(sessions.TRAIN_SEED, range(1, 25))
        start = sessions.ns(sessions.TRAIN)
        period = dict(future_id=sessions.FUTURE, sample_seconds=60,
                      from_ns=start, until_ns=start + 240 * sessions.MINUTE)
        self.assertLess(period["until_ns"], sessions.ns(sessions.TEST))
        coefficients = {str(h): [h * 1e-10, 0.7, -0.3, 0.5] for h in (300, 900, 1800)}
        har = sessions.har_model(coefficients, period)
        cfg = tomllib.loads(sessions.population(Path("/tmp/base/1"), "/tmp/test.sock", har))
        self.assertEqual(cfg["population"]["population_id"], "run-base-1")
        self.assertEqual(cfg["population"]["step_ns"], sessions.MINUTE)
        self.assertEqual(cfg["run"]["task"], "estimator")
        self.assertEqual(cfg["estimator"], dict(start="cold", learning="frozen", sample_seconds=60,
                                              forecast_seconds=60, max_quote_age_seconds=120,
                                              horizons_seconds=[300, 900, 1800]))
        slots = {}
        for target, group in cfg["strategies"].items():
            self.assertEqual(group["md_lag_ns"], 0)
            self.assertEqual(group["estimator"]["target"], target)
            for name, variant in group["variants"].items():
                slots[variant["slot_id"]] = name
            for model in group["estimator"]["models"]:
                if model["kind"] == "ewma":
                    self.assertEqual(model["min_observations"], 15)
        self.assertEqual([slots[i] for i in range(1, 11)], [
            "persistence", "iv_10m", "iv_30m", "iv_60m", "rv_10m", "rv_30m", "har", "mix_20", "mix_40", "mix_60"])
        rv = cfg["strategies"]["rv"]
        fitted = next(m for m in rv["estimator"]["models"] if m["kind"] == "har")
        self.assertEqual(fitted["har_coefficients"], coefficients)
        self.assertEqual(fitted["training"], period)
        self.assertEqual(fitted["har_windows_seconds"], [300, 900, 3600])
        for name, weight in (("mix_20", 0.2), ("mix_40", 0.4), ("mix_60", 0.6)):
            mix = rv["variants"][name]["estimator"]["ensemble"]
            self.assertEqual(mix["weights"], {"rv_30m": weight, "har": 1 - weight})

    def test_reject_bad_run(self):
        with tempfile.TemporaryDirectory() as tmp:
            directory = Path(tmp) / "train"
            slot = directory / "run-train/1"
            slot.mkdir(parents=True)
            (slot / "config.toml").write_text('run.task = "estimator"\n')
            summary = slot / "summary.txt"
            summary.write_text("fills 0\nopen_positions 0\n")
            sessions.check_run(directory, "ticks=240 trades=0", ("har",))
            for log in ("ticks=239 trades=0", "ticks=240 trades=1"):
                with self.assertRaises(RuntimeError):
                    sessions.check_run(directory, log, ("har",))
            summary.write_text("fills 1\nopen_positions 0\n")
            with self.assertRaises(RuntimeError):
                sessions.check_run(directory, "ticks=240 trades=0", ("har",))


if __name__ == "__main__":
    unittest.main()
