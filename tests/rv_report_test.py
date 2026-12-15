import csv
import json
import math
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest


SCRIPT = Path(__file__).resolve().parents[1] / "scripts" / "rv_report.py"


class RvReportTest(unittest.TestCase):
    def test_common_targets_and_zero_variance(self):
        with tempfile.TemporaryDirectory() as temporary:
            directory = Path(temporary)
            manifest = {"schema_version": 1, "target": "future_integrated_variance",
                        "models": [{"id": "rolling"}, {"id": "garch"}]}
            (directory / "manifest.json").write_text(json.dumps(manifest))
            (directory / "instruments.tsv").write_text("future_id\texpiry\tlast_trade_ns\nf\t20300101\t1200000000000\n")
            (directory / "forecasts.tsv").write_text(
                "forecast_id\tfuture_id\testimator_id\torigin_ts_ns\ttarget_ts_ns\thorizon_seconds\tpredicted_variance"
                "\tstatus\tforecast_compute_ns\n"
                "1\tf\trolling\t0\t60000000000\t60\t0.0\tok\t20\n"
                "2\tf\tgarch\t0\t60000000000\t60\t0.2\tok\t30\n"
                "3\tf\trolling\t60000000000\t120000000000\t60\t0.1\tok\t40\n"
                "4\tf\tgarch\t60000000000\t120000000000\t60\t0.4\tok\t50\n"
                "5\tf\trolling\t120000000000\t180000000000\t60\t0.5\tok\t60\n"
                "6\tf\tgarch\t120000000000\t180000000000\t60\t\twarmup\t10\n"
            )
            (directory / "scores.tsv").write_text(
                "forecast_id\tactual_variance\tscore_status\n"
                "1\t0.1\tscored\n2\t0.1\tscored\n3\t0\tscored\n4\t0\tscored\n5\t0.2\tscored\n6\t\tmodel_not_ready\n"
            )
            subprocess.run([sys.executable, "-B", SCRIPT, "--run", directory], check=True, capture_output=True)
            with (directory / "metrics_by_future.tsv").open() as stream:
                rolling, garch = csv.DictReader(stream, delimiter="\t")
            self.assertEqual((rolling["n_scored"], garch["n_scored"]), ("3", "2"))
            self.assertEqual((rolling["n_common"], garch["n_common"]), ("2", "2"))
            self.assertEqual((rolling["n_common_qlike"], garch["n_common_qlike"]), ("1", "1"))
            self.assertAlmostEqual(float(rolling["mae_variance"]), .1)
            self.assertAlmostEqual(float(garch["mae_variance"]), .25)
            self.assertAlmostEqual(float(rolling["qlike"]), math.log(.1))
            self.assertAlmostEqual(float(garch["qlike"]), math.log(.4))

            subprocess.run([sys.executable, "-B", SCRIPT, "--run", directory,
                            "--from-ns", "60000000000", "--until-ns", "180000000000"],
                           check=True, capture_output=True)
            with (directory / "metrics_by_future.tsv").open() as stream:
                clipped = list(csv.DictReader(stream, delimiter="\t"))
            self.assertTrue(all(row["n_forecasts"] == row["n_common"] == "1" for row in clipped))


if __name__ == "__main__":
    unittest.main()
