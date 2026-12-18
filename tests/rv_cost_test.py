"""Run with python3 -B tests/rv_cost_test.py PATH_TO_RV_COST_BENCH."""

import csv
import json
from pathlib import Path
import subprocess
import sys
from tempfile import TemporaryDirectory
import unittest


ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "scripts"))
import rv_cost


def rows(path):
    with path.open(newline="", encoding="utf-8") as file:
        return list(csv.DictReader(file, delimiter="\t"))


class CostTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        tmp = TemporaryDirectory()
        cls.addClassCleanup(tmp.cleanup)
        cls.output = Path(tmp.name) / "results"
        cls.model = "ewma_30m"
        subprocess.run([sys.executable, "-B", rv_cost.__file__, f"./{BENCH.name}", cls.output,
                        "--model", cls.model, "--repeats", "2"], check=True, cwd=BENCH.parent)
        cls.measured = cls.output / cls.model / "measured"
        cls.control, cls.issued, _ = rv_cost.read_journal(cls.output / cls.model / "control", cls.model)

    def test_summary(self):
        self.assertEqual({p.name for p in self.measured.parent.iterdir()}, {"control", "measured"})
        raw = rows(self.output / "runs.tsv")
        summary = rows(self.output / "summary.tsv")
        self.assertEqual(len(raw), 18)
        self.assertEqual(len(summary), 9)
        self.assertGreater(self.issued, 0)
        self.assertLess(self.issued, 5760)
        expected = {"decode": 480, "apply": 480, "observe": 1916, "forecast": 5760,
                    "cycle": 1920, "inputs": 480, "slot": 480, "clock": 5760}
        self.assertEqual({r["stage"] for r in summary}, set(expected) | {"write"})
        for result in summary:
            stage = result["stage"]
            samples = [r for r in raw if r["stage"] == stage]
            self.assertEqual([r["repeat"] for r in samples], ["1", "2"])
            self.assertEqual((result["model_id"], result["repeats"], int(result["issued"])),
                             (self.model, "2", self.issued))
            for sample in samples:
                ops = int(sample["operations"])
                if stage != "write":
                    self.assertEqual(ops, expected[stage])
                self.assertAlmostEqual(float(sample["ns_per_op"]), int(sample["total_ns"]) / ops)
            for key in ("operations", "total_ns", "ns_per_op", "rss_before_kib", "rss_peak_kib"):
                low, high = sorted(float(r[key]) for r in samples)
                self.assertEqual(float(result[key + "_min"]), low)
                self.assertEqual(float(result[key + "_max"]), high)
                self.assertEqual(float(result[key + "_median"]), (low + high) / 2)

    def check_run(self):
        rv_cost.checked_run(self.measured, self.model, self.control)

    def test_journal_changes(self):
        directory = self.measured / rv_cost.JOURNAL
        for name in ("instruments.tsv", "observations.tsv", "forecasts.tsv", "scores.tsv"):
            path = directory / name
            data = path.read_bytes()
            header, first, rest = data.split(b"\n", 2)
            try:
                with self.subTest(file=name), self.assertRaisesRegex(ValueError, "differs from control"):
                    path.write_bytes(b"\n".join((header, b"X" + first[1:], rest)))
                    self.check_run()
                if name == "forecasts.tsv":
                    fields = first.split(b"\t")
                    timer = header.split(b"\t").index(b"forecast_compute_ns")
                    fields[timer] = b"8" * len(fields[timer]) if fields[timer].startswith(b"9") else b"9" * len(fields[timer])
                    path.write_bytes(b"\n".join((header, b"\t".join(fields), rest)))
                    self.check_run()
            finally:
                path.write_bytes(data)

        path = directory / "manifest.json"
        data = path.read_bytes()
        try:
            for field in ("grid", "provenance"):
                manifest = json.loads(data)
                manifest[field] = "changed" + manifest[field]
                path.write_text(json.dumps(manifest), encoding="utf-8")
                with self.subTest(field=field), self.assertRaisesRegex(ValueError, "differs from control"):
                    self.check_run()
        finally:
            path.write_bytes(data)

    def test_metrics_changes(self):
        path = self.measured / "metrics.tsv"
        data = path.read_bytes()
        try:
            for stage in ("observe", "write"):
                records = rows(path)
                row = next(r for r in records if r["stage"] == stage)
                row["operations"] = str(int(row["operations"]) + 1)
                rv_cost.write_table(self.output / "bad.tsv", records)
                (self.output / "bad.tsv").replace(path)
                with self.subTest(stage=stage), self.assertRaisesRegex(ValueError, "inconsistent metrics"):
                    self.check_run()
                path.write_bytes(data)
        finally:
            path.write_bytes(data)


if __name__ == "__main__":
    BENCH = Path(sys.argv.pop(1)).resolve()
    unittest.main()
