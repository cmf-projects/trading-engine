"""Run with python3 -B tests/estimator_report_test.py; no third-party packages."""

import csv
import importlib.util
import json
from pathlib import Path
import re
import shutil
import subprocess
import sys
from tempfile import TemporaryDirectory
import unittest


ROOT = Path(__file__).resolve().parents[1]
SPEC = importlib.util.spec_from_file_location("estimator_report", ROOT / "scripts/estimator_report.py")
report = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(report)
NS = 1_000_000_000
# Above JS safe integer precision: the script must preserve exact timestamps.
START = 1_780_000_000_000_000_007


def write_tsv(path, rows):
    with path.open("w", newline="", encoding="utf-8") as stream:
        writer = csv.DictWriter(stream, list(rows[0]), delimiter="\t", lineterminator="\n")
        writer.writeheader()
        writer.writerows(rows)


def fixture(directory, option="O"):
    (directory / "manifest.json").write_text(json.dumps({"schema_version": 1, "timezone": "Europe/Berlin"}))
    instruments = [{"option_id": option, "symbol": option, "underlying_id": "F", "expiry": "20260626",
                    "strike": "100", "right": "C", "expiry_ns": str(START + 10000 * NS)}]
    observations = [{"observation_id": str(i + 1), "ts_ns": str(START + i * 60 * NS), "option_id": option,
                     "option_bid": "1", "option_ask": "1.1", "forward_mid": "100", "time_to_expiry": ".1",
                     "iv_mid": iv, "iv_bid": str(float(iv) - .01), "iv_ask": str(float(iv) + .01),
                     "option_quote_age_ms": "1000", "underlying_quote_age_ms": "500",
                     "valid_until_ns": str(START + 10000 * NS), "status": "ok"}
                    for i, iv in enumerate((".20", ".24", ".22", ".23"))]
    forecasts, scores = [], []
    for model, predicted_values in (("a", (".22", ".23", ".21")), ("b", (".26", "", ".21"))):
        for i, predicted in enumerate(predicted_values):
            fid = f"{model}{i}"
            forecasts.append({"forecast_id": fid, "option_id": option, "estimator_id": model,
                              "model_revision": "1", "origin_ts_ns": str(START + i * 60 * NS),
                              "target_ts_ns": str(START + (i + 1) * 60 * NS), "horizon_seconds": "60",
                              "origin_observation_id": str(i + 1), "predicted_iv": predicted,
                              "status": "ok" if predicted else "warmup"})
            status = "model_not_ready" if not predicted else "missing_target_quote" if i == 2 else "scored"
            scored = status == "scored"
            actual = observations[i + 1]["iv_mid"] if scored else ""
            baseline = observations[i]["iv_mid"] if scored else ""
            error = float(predicted) - float(actual) if scored else ""
            scores.append({"forecast_id": fid, "target_observation_id": str(i + 2) if scored else "",
                           "actual_iv": actual, "error_iv": str(error), "abs_error_iv": abs(error) if scored else "",
                           "baseline_predicted_iv": baseline,
                           "baseline_abs_error_iv": abs(float(baseline) - float(actual)) if scored else "",
                           "score_status": status})
    for name, rows in (("instruments", instruments), ("observations", observations),
                       ("forecasts", forecasts), ("scores", scores)):
        write_tsv(directory / f"{name}.tsv", rows)
    return instruments, observations, forecasts, scores


class ReportTests(unittest.TestCase):
    def test_persistence_with_and_without_reused_observations(self):
        # Mirror CrossedTargetUsesPastOnly. The stale candidate also has the
        # origin ID, but only scored forecasts belong in the denominator.
        with TemporaryDirectory() as temporary:
            path = Path(temporary)
            _, observations, _, _ = fixture(path)
            forecasts, scores = [], []
            for row, seconds, target_id in zip(observations, (0, 120, 210, 330), ("1", "3", "3", "4")):
                fid = row["observation_id"]
                origin = START + seconds * NS
                row.update(ts_ns=origin, option_quote_age_ms=0, underlying_quote_age_ms=.000001 if fid == "3" else 0)
                forecasts.append(dict(forecast_id=fid, option_id="O", estimator_id="persistence", model_revision=1,
                                      origin_ts_ns=origin, target_ts_ns=origin + 90 * NS, horizon_seconds=90,
                                      origin_observation_id=fid, predicted_iv=row["iv_mid"], status="ok"))
                scores.append(dict(forecast_id=fid, target_observation_id=target_id, baseline_predicted_iv=row["iv_mid"],
                                   actual_iv="" if fid == "3" else observations[int(target_id) - 1]["iv_mid"],
                                   score_status="missing_target_quote" if fid == "3" else "scored"))
            write_tsv(path / "observations.tsv", observations)
            write_tsv(path / "forecasts.tsv", forecasts)
            write_tsv(path / "scores.tsv", scores)
            run = report.load_run(path)

        points, models = run["points"], run["models"]

        def reused(point):
            return (point["score_status"] == "scored" and
                    point["origin_observation_id"] == point["target_observation_id"])

        full, = report.compute_metrics(points, models)
        filtered, = report.compute_metrics([p for p in points if not reused(p)], models)
        repeats = sum(map(reused, points))
        self.assertEqual(repeats, 2)
        self.assertEqual((full["n_scored"], filtered["n_scored"]), (3, 1))
        self.assertEqual(repeats / full["n_scored"], 2 / 3)
        self.assertEqual(filtered["n_forecasts"], 2)
        self.assertAlmostEqual(full["baseline_mae_iv_pp"], 2 / 3)
        self.assertAlmostEqual(filtered["baseline_mae_iv_pp"], 2)

        # A run with only reused and unavailable targets has no residual score.
        subset = [p for p in points if p["forecast_id"] != "2"]
        empty, = report.compute_metrics([p for p in subset if not reused(p)], models)
        self.assertEqual(empty["n_scored"], 0)
        self.assertIsNone(empty["baseline_mae_iv_pp"])

    def test_common_cohort_metrics_coverage_and_statuses(self):
        with TemporaryDirectory() as temporary:
            path = Path(temporary)
            fixture(path)
            run = report.load_run(path)
            metrics = report.compute_metrics(run["points"], run["models"])
        a, b = metrics
        self.assertEqual(a["n_forecasts"], 3)
        self.assertEqual(a["n_scored"], 2)
        self.assertAlmostEqual(a["valid_fraction"], 2 / 3)
        self.assertEqual(a["n_common"], 1)
        self.assertAlmostEqual(a["mae_iv_pp"], 2)
        self.assertAlmostEqual(a["rmse_iv_pp"], 2)
        self.assertAlmostEqual(a["bias_iv_pp"], -2)
        self.assertAlmostEqual(a["p95_abs_error_iv_pp"], 2)
        self.assertAlmostEqual(a["baseline_mae_iv_pp"], 4)
        self.assertAlmostEqual(a["skill_vs_baseline"], .5)
        self.assertAlmostEqual(a["all_mae_iv_pp"], 1.5)
        self.assertAlmostEqual(b["bias_iv_pp"], 2)
        self.assertEqual(b["score_status_counts"], {"missing_target_quote": 1, "model_not_ready": 1, "scored": 1})

    def test_single_model_selection_recomputes_common_cohort(self):
        with TemporaryDirectory() as temporary:
            path = Path(temporary)
            fixture(path)
            run = report.load_run(path, option_id="O", horizon=60, estimators=["a"])
            a, = report.compute_metrics(run["points"], run["models"])
        self.assertEqual(a["n_common"], 2)
        self.assertAlmostEqual(a["mae_iv_pp"], 1.5)
        self.assertAlmostEqual(a["p95_abs_error_iv_pp"], 1.95)

    def test_zero_baseline_and_empty_common_are_unavailable(self):
        with TemporaryDirectory() as temporary:
            path = Path(temporary)
            _, observations, _, scores = fixture(path)
            observations[1]["iv_mid"] = ".20"
            write_tsv(path / "observations.tsv", observations)
            for score in scores:
                if score["forecast_id"].endswith("0"):
                    score["actual_iv"] = ".20"
                elif score["forecast_id"] == "a1":
                    score["baseline_predicted_iv"] = ".20"
            write_tsv(path / "scores.tsv", scores)
            run = report.load_run(path)
            metrics = report.compute_metrics(run["points"], run["models"])
            self.assertEqual(metrics[0]["baseline_mae_iv_pp"], 0)
            self.assertIsNone(metrics[0]["skill_vs_baseline"])
            for point in run["points"]:
                if point["estimator_id"] == "b":
                    point["score_status"] = "missing_target_quote"
            metrics = report.compute_metrics(run["points"], run["models"])
        self.assertEqual(metrics[0]["n_common"], 0)
        self.assertIsNone(metrics[0]["mae_iv_pp"])
        self.assertIsNotNone(metrics[0]["all_mae_iv_pp"])

    def test_nonfinite_scored_values_are_not_ranked(self):
        with TemporaryDirectory() as temporary:
            path = Path(temporary)
            _, _, forecasts, _ = fixture(path)
            forecasts[0]["predicted_iv"] = "NaN"
            write_tsv(path / "forecasts.tsv", forecasts)
            run = report.load_run(path)
            metrics = report.compute_metrics(run["points"], run["models"])
        self.assertEqual(metrics[0]["n_common"], 0)
        self.assertEqual(metrics[0]["score_status_counts"]["invalid_score"], 1)

    def test_reject_future_or_cross_option_target_observation(self):
        with TemporaryDirectory() as temporary:
            path = Path(temporary)
            _, observations, _, _ = fixture(path)
            observations[1]["ts_ns"] = str(START + 60 * NS + 1)
            write_tsv(path / "observations.tsv", observations)
            with self.assertRaisesRegex(ValueError, "in the future"):
                report.load_run(path)

    def test_reject_inconsistent_actual_and_duplicate_forecast(self):
        with TemporaryDirectory() as temporary:
            path = Path(temporary)
            _, _, forecasts, scores = fixture(path)
            scores[0]["actual_iv"] = ".9"
            write_tsv(path / "scores.tsv", scores)
            with self.assertRaisesRegex(ValueError, "does not match"):
                report.load_run(path)
            fixture(path)
            forecasts.append({**forecasts[0], "forecast_id": "duplicate"})
            write_tsv(path / "forecasts.tsv", forecasts)
            with self.assertRaisesRegex(ValueError, "duplicate forecast coordinate"):
                report.load_run(path)

    def test_no_future_exact_ns_loss_and_target_alignment(self):
        with TemporaryDirectory() as temporary:
            path = Path(temporary)
            fixture(path)
            run = report.load_run(path)
            payload = report.browser_payload(run, report.compute_metrics(run["points"], run["models"]))
        point = payload["points"][0]
        self.assertEqual(point["origin_ts_ns"], str(START))
        self.assertEqual(point["target_ts_ns"], str(START + 60 * NS))
        self.assertEqual(point["target_ts_ms"], (START + 60 * NS) // 1_000_000)
        self.assertGreater(point["target_ts_ms"], point["origin_ts_ms"])
        self.assertIn("p=>p.target_ts_ms", report.HTML)
        self.assertNotIn("p=>p.origin_ts_ms", report.HTML)

    def test_cli_self_contained_html_and_tsv_escaping(self):
        with TemporaryDirectory() as temporary:
            path = Path(temporary)
            option = 'O"\t</script><script>alert("x")</script>&'
            fixture(path, option)
            output = path / "report/view.html"
            result = subprocess.run([sys.executable, "-B", str(ROOT / "scripts/estimator_report.py"),
                                     "--run", str(path), "--option-id", option, "--horizon", "1m",
                                     "--output", str(output)], text=True, capture_output=True)
            self.assertEqual(result.returncode, 0, result.stderr)
            document = output.read_text()
            self.assertNotIn('</script><script>alert("x")</script>', document)
            self.assertNotRegex(document, r'<(?:script|link)[^>]*(?:src|href)="https?://')
            self.assertNotIn("fetch(", document)
            raw = re.search(r'<script type="application/json" id="report-data">(.*?)</script>', document, re.S).group(1)
            payload = json.loads(raw)
            self.assertEqual(payload["points"][0]["option_id"], option)
            with (output.parent / "metrics_by_option.tsv").open(newline="") as stream:
                metrics = list(csv.DictReader(stream, delimiter="\t"))
            self.assertEqual(metrics[0]["option_id"], option)
            self.assertEqual(payload["manifest"]["timezone"], "Europe/Berlin")

    def test_no_data_and_unknown_filters(self):
        with TemporaryDirectory() as temporary:
            path = Path(temporary)
            fixture(path)
            run = report.load_run(path, horizon=300)
            self.assertEqual(run["points"], [])
            self.assertEqual(report.compute_metrics(run["points"], run["models"]), [])
            with self.assertRaisesRegex(ValueError, "unknown option_id"):
                report.load_run(path, option_id="other")
            with self.assertRaisesRegex(ValueError, "unknown estimators"):
                report.load_run(path, estimators=["other"])
            (path / "observations.tsv").write_text("wrong\theader\n")
            with self.assertRaisesRegex(ValueError, "missing columns"):
                report.load_run(path)

    @unittest.skipUnless(shutil.which("node"), "Node is required for Python/browser metric parity")
    def test_browser_metrics_match_python_for_selected_models(self):
        with TemporaryDirectory() as temporary:
            path = Path(temporary)
            fixture(path)
            run = report.load_run(path)
            payload = report.browser_payload(run, report.compute_metrics(run["points"], run["models"]))
            snapshots = []
            for models in (["a", "b"], ["a"], ["b"], []):
                points = [point for point in run["points"] if point["estimator_id"] in models]
                snapshots.append({"points": payload["points"], "models": models,
                                  "expected": report.compute_metrics(points, models)})
            # No common timestamps, differing by a single ns even though their
            # millisecond drawing coordinates coincide.
            unmatched = [dict(point) for point in payload["points"]]
            for point in unmatched:
                if point["estimator_id"] == "b":
                    point["origin_ts_ns"] = str(int(point["origin_ts_ns"]) + 1)
                    point["target_ts_ns"] = str(int(point["target_ts_ns"]) + 1)
            snapshots.append({"points": unmatched, "models": ["a", "b"],
                              "expected": report.compute_metrics(unmatched, ["a", "b"])})
            zero_baseline = [dict(point, baseline_abs_error_iv_pp=0) for point in payload["points"]]
            snapshots.append({"points": zero_baseline, "models": ["a", "b"],
                              "expected": report.compute_metrics(zero_baseline, ["a", "b"])})
            algorithm = report.HTML.split("// BEGIN METRICS_FUNCTION\n")[1].split("// END METRICS_FUNCTION")[0]
            code = algorithm + "\nconst items=JSON.parse(require('fs').readFileSync(0,'utf8'));" + \
                "process.stdout.write(JSON.stringify(items.map(item=>metricsForModels(item.points,item.models))));"
            result = subprocess.run([shutil.which("node"), "-e", code], input=json.dumps(snapshots),
                                    text=True, capture_output=True, check=True)
            actual_snapshots = json.loads(result.stdout)
        for snapshot, actual in zip(snapshots, actual_snapshots):
            expected = snapshot["expected"]
            self.assertEqual(len(expected), len(actual))
            for wanted, got in zip(expected, actual):
                self.assertEqual(wanted.keys(), got.keys())
                for key, value in wanted.items():
                    if isinstance(value, float):
                        self.assertAlmostEqual(value, got[key], places=12, msg=key)
                    else:
                        self.assertEqual(value, got[key], key)

    def test_manifest_version_and_interactive_model_controls(self):
        with TemporaryDirectory() as temporary:
            path = Path(temporary)
            fixture(path)
            for version in (None, 2, True, "1"):
                (path / "manifest.json").write_text(json.dumps({"schema_version": version}))
                with self.assertRaisesRegex(ValueError, "schema_version"):
                    report.load_run(path)
        self.assertIn('id="model-controls"', report.HTML)
        self.assertIn('<details id="overview">', report.HTML)
        self.assertNotIn('<details id="overview" open', report.HTML)
        self.assertIn('checkbox.dataset.estimator=model', report.HTML)
        self.assertIn('activeMetrics=metricsForModels(data.points,activeModels)', report.HTML)
        self.assertIn('activeModels.includes(p.estimator_id)', report.HTML)

    def test_missing_scores_remain_visible(self):
        with TemporaryDirectory() as temporary:
            path = Path(temporary)
            _, _, _, scores = fixture(path)
            write_tsv(path / "scores.tsv", scores[1:])
            run = report.load_run(path)
            a, _ = report.compute_metrics(run["points"], run["models"])
        self.assertEqual(a["n_forecasts"], 3)
        self.assertEqual(a["score_status_counts"]["unscored"], 1)


if __name__ == "__main__":
    unittest.main()
