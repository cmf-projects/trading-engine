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


def slot_manifest(kind, model, **overrides):
    iv = kind in ("iv", "surface")
    tags = "raw_iv_model=Black76\ndiscount=1" if iv else "raw_rv_price=two_sided_futures_mid"
    provenance = f"""source_revision=test
{tags}
fut_dataset = 'future'
opt_dataset = 'option'
class_code = 'TQBR'
sec_code = 'SBER'
tick_size = '0.01'
md_lag_ns = 0
delta_ns = 30000000
step_ns = 60000000000
[market_time]
timezone = 'UTC'
open_minute = 0
close_minute = 1440
weekdays_only = false
closed_dates = []
[run]
task = 'estimator'
[estimator]
target = '{kind}'
"""
    rules = (dict(iv_units="fraction", horizon_clock="calendar_seconds",
                  target_matching="latest observation at or before target; sample and both quote ages bounded",
                  invalid_observation_policy="reset model warmup; do not reuse previous valid quote") if iv else
             dict(units="squared_log_return",
                  grid="fixed calendar seconds from first feed tick; visible quotes as of grid time",
                  session_policy="both endpoints and all returns inside one futures session",
                  gap_policy="invalidate targets crossing a missing return; state policy recorded per model"))
    return dict(schema_version=1, target="same_option_future_iv" if iv else "future_integrated_variance",
                timestamp_units="unix_nanoseconds", sample_seconds=60, forecast_seconds=60,
                max_quote_age_seconds=120, horizons_seconds=[60, 120], models=[{"id": model}],
                provenance=provenance, **rules) | overrides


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


def iv_slot(directory, *, offset=0, crossed=False):
    """Two scored requests and two refusals, or the crossed targets from 6.5."""
    directory.mkdir(exist_ok=True)
    instruments, observations, _, _ = fixture(directory)
    if crossed:
        seconds, horizon = (0, 120, 210, 330), 90
        candidates, predictions = (1, 3, 3, 4), (".20", ".24", ".22", ".23")
        manifest = slot_manifest("iv", "a", sample_seconds=30, forecast_seconds=30,
                                 horizons_seconds=[90], max_quote_age_seconds=90)
    else:
        seconds, horizon = (0, 60, 120, 180), 60
        candidates, predictions = (2, 3, None, None), (".23", ".25", "", "")
        manifest = slot_manifest("iv", "a")
    (directory / "manifest.json").write_text(json.dumps(manifest))
    for i, row in enumerate(observations):
        row.update(underlying_id="F", ts_ns=START + offset + seconds[i] * NS,
                   option_quote_age_ms=0 if crossed else 45000,
                   underlying_quote_age_ms=.000001 if crossed and i == 2 else 0)
    forecasts, scores = [], []
    for i, (row, candidate, predicted) in enumerate(zip(observations, candidates, predictions)):
        origin = row["ts_ns"]
        target = origin + horizon * NS
        model = "stale" if not predicted and i == 2 else "ok"
        consumer = "accepted" if predicted else "model_refusal" if model == "stale" else "interval_mismatch"
        status = model if consumer != "interval_mismatch" else consumer
        age = 0 if predicted else 30 * NS
        forecasts.append(dict(forecast_id=i + 1, option_id="O", estimator_id="a", model_revision=1,
                              origin_ts_ns=origin, target_ts_ns=target, horizon_seconds=horizon,
                              origin_observation_id=i + 1, predicted_iv=predicted, status=status,
                              request_ts_ns=origin, last_observation_ts_ns=origin - age,
                              model_origin_ts_ns=origin - age, model_target_ts_ns=target - age,
                              observation_age_ns=age, model_status=model, consumer_status=consumer,
                              model_prediction=(predicted or ".23") if model == "ok" else ""))
        matched = candidate is not None and not (crossed and i == 2)
        observation = observations[candidate - 1] if matched else None
        scores.append(dict(forecast_id=i + 1, target_observation_id=candidate or "",
                           baseline_predicted_iv=row["iv_mid"], actual_iv=observation["iv_mid"] if matched else "",
                           score_status="scored" if matched else "missing_target_quote" if candidate else status,
                           reused_origin=int(candidate == i + 1) if matched else "",
                           fact_ts_ns=observation["ts_ns"] if matched else "",
                           fact_available_ts_ns=observations[1]["ts_ns"] if crossed and i == 0 else target if matched else ""))
    for name, rows in (("observations", observations), ("forecasts", forecasts), ("scores", scores)):
        write_tsv(directory / f"{name}.tsv", rows)
    return instruments, observations, forecasts, scores


class IvComparisonTests(unittest.TestCase):
    def setUp(self):
        temp = TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        root = Path(temp.name)
        self.a, self.b, self.output = root / "1", root / "2", root / "comparison.tsv"
        iv_slot(self.a)
        self.tables = iv_slot(self.b)

    def compare(self, *args, error=None, third=None):
        slots = [self.a, self.b] + ([third] if third else [])
        result = subprocess.run([sys.executable, "-B", str(ROOT / "scripts/estimator_report.py"),
                                 "--compare", *slots, "--output", self.output, *args],
                                text=True, capture_output=True)
        if error:
            self.assertNotEqual(result.returncode, 0, result.stderr)
            self.assertRegex(result.stderr, error)
            self.assertNotIn("Traceback", result.stderr)
            return
        self.assertEqual(result.returncode, 0, result.stderr)
        with self.output.open(newline="") as stream:
            return list(csv.DictReader(stream, delimiter="\t"))

    @staticmethod
    def buckets(rows, slot="1"):
        return {r["age_bucket"]: r for r in rows if r["slot"] == slot and r["session"] == "all"}

    def test_scored_errors_and_separate_refusals(self):
        rows = self.compare()
        self.assertEqual({(r["slot"], r["estimator_id"]) for r in rows}, {("1", "a"), ("2", "a")})
        self.assertEqual({r["session"] for r in rows}, {"all", "2026-05-28"})
        groups = self.buckets(rows)
        total, scored, refusals = groups["all"], groups["0"], groups["(0,30]"]
        self.assertEqual([total[k] for k in ("n_forecasts", "n_available", "n_issued", "n_scored", "n_common")],
                         ["4", "3", "2", "2", "2"])
        self.assertEqual([float(total[k]) for k in ("available_fraction", "issued_fraction", "valid_fraction")],
                         [.75, .5, .5])
        self.assertEqual(scored["n_common"], "2")
        self.assertAlmostEqual(float(scored["mae_iv_pp"]), 2)
        self.assertAlmostEqual(float(scored["rmse_iv_pp"]), 5 ** .5)
        self.assertAlmostEqual(float(scored["bias_iv_pp"]), 1)
        self.assertEqual([refusals[k] for k in ("n_forecasts", "n_available", "n_model_refusals",
                                                 "n_consumer_refusals", "n_scored", "n_common")],
                         ["2", "1", "1", "1", "0", "0"])
        self.assertEqual(json.loads(refusals["model_refusals"]), {"stale": 1})
        self.assertEqual(json.loads(refusals["consumer_refusals"]), {"interval_mismatch": 1})
        for field in ("mae_iv_pp", "rmse_iv_pp", "bias_iv_pp", "baseline_mae_iv_pp", "reused_fraction"):
            self.assertEqual(refusals[field], "")

    def test_persistence_crossed_targets_and_local_ids(self):
        iv_slot(self.a, crossed=True)
        tables = iv_slot(self.b, crossed=True)
        original = self.compare()
        for slot in ("1", "2"):
            row = self.buckets(original, slot)["all"]
            self.assertEqual([row[k] for k in ("n_forecasts", "n_scored", "n_common", "n_reused", "n_common_no_reuse")],
                             ["4", "3", "3", "2", "1"])
            self.assertAlmostEqual(float(row["reused_fraction"]), 2 / 3)
            self.assertEqual(json.loads(row["score_status_counts"]), {"scored": 3, "missing_target_quote": 1})
            for name in ("mae_iv_pp", "baseline_mae_iv_pp"):
                self.assertAlmostEqual(float(row[name]), 2 / 3)
                self.assertAlmostEqual(float(row[name + "_no_reuse"]), 2)
        for name, rows in zip(("instruments", "observations", "forecasts", "scores"), tables):
            for row in rows:
                if "option_id" in row:
                    row["option_id"] = "local_option"
                for field in ("observation_id", "origin_observation_id", "target_observation_id", "forecast_id"):
                    if row.get(field):
                        row[field] = 5 - int(row[field])
            write_tsv(self.b / f"{name}.tsv", rows[::-1])
        self.assertEqual(self.compare(), original)

    def test_missing_underlying_retains_rejections_and_other_options(self):
        original = self.compare()
        instruments, observations, forecasts, scores = self.tables
        instruments.append(dict(instruments[0], option_id="P", symbol="P", right="P", underlying_id=""))
        observations.append(dict(observations[0], observation_id=5, option_id="P", underlying_id="",
                                 iv_bid="", iv_mid="", iv_ask="", forward_mid="", underlying_quote_age_ms="",
                                 valid_until_ns=0, status="missing_underlying"))
        forecasts.append(dict(forecasts[0], forecast_id=5, origin_observation_id=5, option_id="P",
                              predicted_iv="", status="invalid_observation", model_status="missing_data",
                              model_origin_ts_ns="", model_target_ts_ns="", last_observation_ts_ns="",
                              observation_age_ns="", consumer_status="invalid_observation", model_prediction=""))
        scores.append(dict(scores[2], forecast_id=5, baseline_predicted_iv="", score_status="invalid_observation"))
        for directory in (self.a, self.b):
            for name, rows in zip(("instruments", "observations", "forecasts", "scores"), self.tables):
                write_tsv(directory / f"{name}.tsv", rows)
        together = self.compare()
        self.assertEqual(self.compare("--option-id", "O"), original)
        self.assertEqual([r for r in together if r["instrument"] == "O"], original)
        missing = [r for r in together if r["instrument"] == "P"]
        for slot in ("1", "2"):
            total = self.buckets(missing, slot)["all"]
            self.assertEqual((total["n_forecasts"], total["n_available"], total["n_common"]), ("1", "0", "0"))
            self.assertEqual(json.loads(total["score_status_counts"]), {"invalid_observation": 1})
        observations[-1]["status"] = "ok"
        write_tsv(self.b / "observations.tsv", observations)
        self.compare(error="underlying")

    def test_crossed_target_requires_first_following_snapshot_or_finish(self):
        iv_slot(self.a, crossed=True)
        _, _, _, scores = iv_slot(self.b, crossed=True)
        scores[0]["fact_available_ts_ns"] = START + 90 * NS
        write_tsv(self.b / "scores.tsv", scores)
        self.compare(error="fact times")
        # A final Finish after the target is valid in the absence of another sample.
        scores[0]["fact_available_ts_ns"] = START + 120 * NS
        scores[-1]["fact_available_ts_ns"] = START + 450 * NS
        for directory in (self.a, self.b):
            write_tsv(directory / "scores.tsv", scores)
        self.assertEqual(self.buckets(self.compare())["all"]["n_scored"], "3")

    def test_reached_iv_horizon_cannot_be_unfinished(self):
        instruments, observations, forecasts, scores = self.tables
        scores[0].update(score_status="unfinished_horizon", target_observation_id="", actual_iv="",
                         reused_origin="", fact_ts_ns="", fact_available_ts_ns="")
        write_tsv(self.b / "scores.tsv", scores)
        self.compare(error="unfinished IV horizon")
        # Only the other option is still present when the target is reached.
        instruments.append(dict(instruments[0], option_id="P", symbol="P", right="P"))
        observations[1].update(ts_ns=START + 30 * NS, status="missing_instrument", iv_mid="")
        observations[2].update(ts_ns=START + 60 * NS, option_id="P")
        for name, rows in zip(("instruments", "observations", "forecasts", "scores"),
                              (instruments, observations[:3], forecasts[:1], scores[:1])):
            write_tsv(self.b / f"{name}.tsv", rows)
        self.compare(error="unfinished IV horizon")

    def test_match_iv_requires_real_reason_for_missing_fact(self):
        iv_slot(self.a, crossed=True)
        _, observations, _, scores = iv_slot(self.b, crossed=True)
        last = scores[-1]
        last.update(actual_iv="", reused_origin="", fact_ts_ns="", fact_available_ts_ns="")
        for status in ("missing_target_quote", "session_closed"):
            last["score_status"] = status
            write_tsv(self.b / "scores.tsv", scores)
            self.compare(error="expected scored")
        observations[-1]["valid_until_ns"] = START + 420 * NS
        write_tsv(self.b / "observations.tsv", observations)
        total = self.buckets(self.compare(), "2")["all"]
        self.assertEqual(json.loads(total["score_status_counts"]),
                         {"scored": 2, "missing_target_quote": 1, "session_closed": 1})
        last["score_status"] = "missing_target_quote"
        write_tsv(self.b / "scores.tsv", scores)
        self.compare(error="expected session_closed")
        last["target_observation_id"] = ""
        write_tsv(self.b / "scores.tsv", scores)
        self.compare(error="invalid IV target observation")

    def test_age_bounds_and_independent_overall_intersection(self):
        forecasts = self.tables[2]
        for row, age in zip(forecasts, (30 * NS + 1, 120 * NS, None, 120 * NS + 1)):
            row["observation_age_ns"] = age if age is not None else ""
            row["last_observation_ts_ns"] = row["request_ts_ns"] - age if age is not None else ""
        write_tsv(self.b / "forecasts.tsv", forecasts)
        default = self.buckets(self.compare(), "2")
        for group in ("(30,60]", "(60,120]", "unknown", ">120"):
            self.assertEqual(default[group]["n_forecasts"], "1")
            self.assertEqual(default[group]["n_common"], "0")
            self.assertEqual(default[group]["mae_iv_pp"], "")
        self.assertEqual(default["all"]["n_common"], "2")
        custom = self.buckets(self.compare("--age-bounds", "15", "120"), "2")
        self.assertEqual(custom["(15,120]"]["n_forecasts"], "2")
        self.assertEqual(custom["all"], default["all"])
        for row, age in zip(forecasts, (60 * NS, 60 * NS + 1)):
            row.update(observation_age_ns=age, last_observation_ts_ns=row["request_ts_ns"] - age)
        for directory in (self.a, self.b):
            write_tsv(directory / "forecasts.tsv", forecasts)
        groups = self.buckets(self.compare())
        self.assertAlmostEqual(float(groups["(30,60]"]["mae_iv_pp"]), 1)
        self.assertAlmostEqual(float(groups["(60,120]"]["mae_iv_pp"]), 3)

    def test_session_uses_market_date(self):
        for directory in (self.a, self.b):
            path = directory / "manifest.json"
            path.write_text(path.read_text().replace("'UTC'", "'Asia/Tokyo'"))
        self.assertEqual({row["session"] for row in self.compare()}, {"all", "2026-05-29"})

    def test_reject_duplicate_coordinates_and_invalid_bounds(self):
        self.compare("--age-bounds", "30", "30", error="age-bounds")
        self.compare("--age-bounds", "0", error="age-bounds")
        _, _, forecasts, scores = self.tables
        for name, rows in (("forecasts", forecasts), ("scores", scores)):
            rows.append(dict(rows[0], forecast_id=9))
            write_tsv(self.b / f"{name}.tsv", rows)
        self.compare(error="duplicate")

    def test_nanosecond_shift_leaves_no_common_error(self):
        iv_slot(self.b, offset=1)
        for row in self.compare():
            self.assertEqual(row["n_common"], "0")
            for name in ("mae_iv_pp", "rmse_iv_pp", "bias_iv_pp", "baseline_mae_iv_pp", "mae_iv_pp_no_reuse"):
                self.assertEqual(row[name], "")

    def test_reject_different_facts_even_if_another_slot_refused(self):
        third = self.a.parent / "3"
        _, _, forecasts, scores = iv_slot(third)
        forecasts[0].update(status="stale", model_status="stale", consumer_status="model_refusal",
                            predicted_iv="", model_prediction="")
        scores[0].update(target_observation_id="", score_status="stale", actual_iv="", reused_origin="",
                         fact_ts_ns="", fact_available_ts_ns="")
        write_tsv(third / "forecasts.tsv", forecasts)
        write_tsv(third / "scores.tsv", scores)
        result = self.compare(third=third)
        first, last = (self.buckets(result, slot)["all"] for slot in ("1", "3"))
        self.assertEqual((first["n_scored"], last["n_scored"]), ("2", "1"))
        for row in (first, last):
            self.assertEqual(row["n_common"], "1")
            self.assertAlmostEqual(float(row["mae_iv_pp"]), 3)
        _, observations, _, scores = self.tables
        observations[1]["iv_mid"] = scores[0]["actual_iv"] = scores[1]["baseline_predicted_iv"] = ".241"
        write_tsv(self.b / "observations.tsv", observations)
        write_tsv(self.b / "scores.tsv", scores)
        self.compare(third=third, error="different facts")

    def test_reject_incompatible_conditions(self):
        manifest = slot_manifest("iv", "a")
        for old, new in (("'future'", "'other'"), ("md_lag_ns = 0", "md_lag_ns = 1"),
                         ("delta_ns = 30000000", "delta_ns = 1"), ("open_minute = 0", "open_minute = 5")):
            with self.subTest(field=old):
                changed = dict(manifest, provenance=manifest["provenance"].replace(old, new))
                (self.b / "manifest.json").write_text(json.dumps(changed))
                self.compare(error="incompatible")
        (self.b / "manifest.json").write_text(json.dumps(manifest))
        instruments = self.tables[0]
        instruments[0]["strike"] = "101"
        write_tsv(self.b / "instruments.tsv", instruments)
        self.compare(error="incompatible")

    def test_consumer_restriction_alongside_model_refusal(self):
        _, _, forecasts, scores = self.tables
        forecasts[2].update(consumer_status="invalid_observation", status="invalid_observation")
        scores[2].update(score_status="invalid_observation")
        write_tsv(self.b / "forecasts.tsv", forecasts)
        write_tsv(self.b / "scores.tsv", scores)
        row = self.buckets(self.compare(), "2")["(0,30]"]
        self.assertEqual(json.loads(row["model_refusals"]), {"stale": 1})
        self.assertEqual(json.loads(row["consumer_refusals"]), {"interval_mismatch": 1})
        self.assertEqual(json.loads(row["consumer_status_counts"]), {"invalid_observation": 1, "interval_mismatch": 1})
        self.assertEqual((row["n_forecasts"], row["n_available"], row["n_issued"]), ("2", "1", "0"))

    def test_reject_inconsistent_request_metadata(self):
        forecasts = self.tables[2]
        for field, value, reason in (
                ("request_ts_ns", START + 1, "request_ts_ns"),
                ("model_target_ts_ns", START + 60 * NS + 1, "model forecast interval"),
                ("model_prediction", ".24", "accepted prediction"),
                ("consumer_status", "model_refusal", "forecast status"),
                ("observation_age_ns", 1, "observation age")):
            with self.subTest(field=field):
                rows = [dict(forecasts[0], **{field: value}), *forecasts[1:]]
                write_tsv(self.b / "forecasts.tsv", rows)
                self.compare(error=reason)

    def test_reject_incomplete_or_incompatible_manifest(self):
        for overrides, reason in (
                ({"schema_version": True}, "schema"),
                ({"iv_units": "percent"}, "units"),
                ({"target_matching": "nearest"}, "target_matching"),
                ({"horizons_seconds": [120]}, "target time"),
                ({"models": [{"id": "a"}, {"id": "b"}]}, "one research model"),
                ({"provenance": ""}, "provenance")):
            with self.subTest(overrides=overrides):
                manifest = slot_manifest("iv", "a", **overrides)
                (self.b / "manifest.json").write_text(json.dumps(manifest))
                self.compare(error=reason)

    def test_reject_malformed_iv_journals(self):
        for table, index, field, value, reason in (
                ("scores", 0, "reused_origin", "1", "reused_origin"),
                ("scores", 0, "fact_ts_ns", START + 60 * NS - 1, "fact times"),
                ("scores", 0, "fact_available_ts_ns", START + 60 * NS - 1, "fact times"),
                ("scores", 0, "fact_available_ts_ns", START + 60 * NS + 1, "fact times"),
                ("scores", 0, "target_observation_id", 1, "target observation"),
                ("scores", 0, "baseline_predicted_iv", ".201", "baseline"),
                ("scores", 0, "actual_iv", "NaN", "fact"),
                ("scores", 2, "score_status", "scored", "score status"),
                ("observations", 1, "underlying_quote_age_ms", "120000.000001", "fact"),
                ("observations", 1, "valid_until_ns", START + 60 * NS, "fact"),
                ("observations", 1, "underlying_id", "G", "underlying"),
                ("forecasts", 1, "origin_observation_id", 1, "origin observation")):
            with self.subTest(field=field):
                rows = iv_slot(self.b)[("instruments", "observations", "forecasts", "scores").index(table)]
                rows[index][field] = value
                write_tsv(self.b / f"{table}.tsv", rows)
                with self.assertRaisesRegex(ValueError, reason):
                    list(report.iv_points(self.b, slot_manifest("iv", "a")))


def surface_slot(directory, origin=(.2, .2, .2), targets=((.21, .21, .21),),
                 contracts=(("F", "20260626"),), offset=0):
    directory.mkdir(exist_ok=True)
    grid = [-.1, 0, .1]
    horizons = [60 * i for i in range(1, len(targets) + 1)]
    manifest = slot_manifest("surface", "a", target="iv_surface", surface_k=grid, horizons_seconds=horizons,
                             models=[dict(id="a", kind="surface_persistence")],
                             target_matching="latest_surface_as_of", invalid_observation_policy="no_carry")
    (directory / "manifest.json").write_text(json.dumps(manifest))
    instruments, observations, forecasts, scores = [], [], [], []
    start = START + offset
    for underlying, expiry in contracts:
        contract = dict(underlying_id=underlying, expiry=expiry)
        close = START + 10_000 * NS
        instruments.append(dict(contract, expiry_ns=close))
        for index, k in enumerate(grid):
            node = dict(contract, k=k)
            for duration, values in zip([0, *horizons], (origin, *targets)):
                ts, oid, iv = start + duration * NS, len(observations) + 1, values[index]
                status = "ok" if iv is not None else "outside_range"
                observations.append(dict(node, observation_id=oid, ts_ns=ts, iv=iv, status=status,
                                         quote_ts_ns=ts if iv is not None else "",
                                         valid_until_ns=close if iv is not None else 0))
                if not duration:
                    source, prediction, reason = oid, iv, status
                    continue
                fid = len(forecasts) + 1
                forecasts.append(dict(node, forecast_id=fid, estimator_id="a", origin_ts_ns=start, target_ts_ns=ts,
                                      horizon_seconds=duration, origin_observation_id=source, predicted_iv=prediction,
                                      status=reason))
                result = reason if prediction is None else "missing_target_node" if iv is None else "scored"
                scored = result == "scored"
                scores.append(dict(forecast_id=fid, score_status=result, target_observation_id=oid if scored else "",
                                   actual_iv=iv if scored else "", fact_ts_ns=ts if scored else "",
                                   fact_available_ts_ns=ts if scored else ""))
    tables = dict(instruments=instruments, observations=observations, forecasts=forecasts, scores=scores)
    for name, rows in tables.items():
        write_tsv(directory / f"{name}.tsv", rows)
    return tables


class SurfaceTests(unittest.TestCase):
    def setUp(self):
        temp = TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        root = Path(temp.name)
        self.a, self.b = root / "1", root / "2"
        surface_slot(self.a)
        self.tables = surface_slot(self.b)

    def report(self, *args, single=False, error=None):
        output = self.a / "report/metrics_by_surface.tsv" if single else self.a.parent / "surface_comparison.tsv"
        source = ["--run", self.a] if single else ["--compare", self.a, self.b]
        result = subprocess.run([sys.executable, "-B", ROOT / "scripts/estimator_report.py", *source, *args],
                                text=True, capture_output=True, cwd=self.a.parent)
        if error:
            self.assertNotEqual(result.returncode, 0, result.stderr)
            self.assertRegex(result.stderr, error)
            self.assertNotIn("Traceback", result.stderr)
            return
        self.assertEqual(result.returncode, 0, result.stderr)
        with output.open(newline="") as stream:
            return list(csv.DictReader(stream, delimiter="\t"))

    def test_copy_and_shift_in_percentage_points(self):
        surface_slot(self.a, targets=((.2, .2, .2), (.21, .21, .21)),
                     contracts=(("F", "20260626"), ("F", "20260724"), ("G", "20260626")))
        rows = self.report(single=True)
        self.assertEqual(rows[0]["scope"], "all")
        self.assertEqual(rows[0]["n_common"], "18")
        self.assertAlmostEqual(float(rows[0]["rmse_iv_pp"]), .5 ** .5)
        for row in rows[1:]:
            shift = 0 if row["horizon_seconds"] == "60" else 1
            self.assertAlmostEqual(float(row["mae_iv_pp"]), shift)
            self.assertAlmostEqual(float(row["rmse_iv_pp"]), shift)
            self.assertAlmostEqual(float(row["bias_iv_pp"]), -shift)
        self.assertEqual(len([r for r in rows if r["scope"] == "expiry"]), 6)
        self.assertEqual(len([r for r in rows if r["scope"] == "node"]), 18)
        self.assertEqual(self.report("--horizon", "1m", single=True)[0]["n_scored"], "9")

    def test_missing_nodes_and_empty_common_sample(self):
        surface_slot(self.a, origin=(None, .2, .2), targets=((.21, .21, None),))
        surface_slot(self.b, origin=(0, .2, .4))
        first, second = self.report()[:2]
        self.assertEqual([first[key] for key in ("n_forecasts", "n_issued", "n_scored", "n_common")],
                         ["3", "2", "1", "1"])
        self.assertEqual([float(first[key]) for key in ("issued_fraction", "valid_fraction", "common_fraction")],
                         [2 / 3, 1 / 3, 1 / 3])
        self.assertEqual(json.loads(first["forecast_status_counts"]), {"ok": 2, "outside_range": 1})
        self.assertEqual(json.loads(first["score_status_counts"]),
                         {"scored": 1, "outside_range": 1, "missing_target_node": 1})
        self.assertEqual((second["n_scored"], second["n_common"]), ("3", "1"))
        self.assertAlmostEqual(float(second["mae_iv_pp"]), 1)
        for settings in (dict(origin=(.2, None, .2)), dict(offset=1), dict(contracts=(("G", "20260626"),))):
            surface_slot(self.b, **settings)
            for row in self.report():
                self.assertEqual(row["n_common"], "0")
                for name in ("mae_iv_pp", "rmse_iv_pp", "bias_iv_pp"):
                    self.assertEqual(row[name], "")
                if not int(row["n_forecasts"]):
                    self.assertEqual(row["valid_fraction"], "")

    def test_whole_horizon_missing_for_one_surface(self):
        tables = surface_slot(self.a, targets=((.21, .21, .21), (.3, .3, .3)),
                              contracts=(("F", "20260626"), ("G", "20260626")))
        lost = {row["forecast_id"] for row in tables["forecasts"]
                if row["underlying_id"] == "F" and row["horizon_seconds"] == 120}
        for name in ("forecasts", "scores"):
            write_tsv(self.a / f"{name}.tsv", [row for row in tables[name] if row["forecast_id"] not in lost])
        self.report(single=True, error="incomplete surface forecast grid")

    def test_as_of_settlement_respects_sessions_quote_age_and_finish(self):
        tables = surface_slot(self.a, targets=((.21, .21, .21), (.3, .3, .3)))
        # Move the first target's observation back by 1 ns. Only the next
        # snapshot can settle it. One node expires and another becomes stale.
        stamp = START + 60 * NS - 1
        for obs, score in zip(tables["observations"][1::3], tables["scores"][::2]):
            obs.update(ts_ns=stamp, quote_ts_ns=stamp)
            score.update(fact_ts_ns=stamp, fact_available_ts_ns=START + 120 * NS)
        tables["observations"][4]["valid_until_ns"] = stamp + 1
        tables["observations"][7]["quote_ts_ns"] = stamp - 120 * NS
        for score, status in zip(tables["scores"][2::2], ("session_closed", "missing_target_node")):
            score.update(target_observation_id="", actual_iv="", score_status=status,
                         fact_ts_ns="", fact_available_ts_ns="")
        for name in ("observations", "scores"):
            write_tsv(self.a / f"{name}.tsv", tables[name])
        total = self.report(single=True)[0]
        self.assertEqual(json.loads(total["score_status_counts"]),
                         {"scored": 4, "session_closed": 1, "missing_target_node": 1})
        tables["scores"][0]["fact_available_ts_ns"] = stamp + 1
        write_tsv(self.a / "scores.tsv", tables["scores"])
        self.report(single=True, error="fact times")
        # With no later sample, Finish settles the first horizon and leaves
        # the second one unfinished.
        tables["scores"][0]["fact_available_ts_ns"] = START + 120 * NS
        for score in tables["scores"][1::2]:
            score.update(target_observation_id="", actual_iv="", score_status="unfinished_horizon",
                         fact_ts_ns="", fact_available_ts_ns="")
        write_tsv(self.a / "scores.tsv", tables["scores"])
        self.report(single=True, error="already reached")
        # Finish at 120 s still proves the target was reached even if no
        # observation was recorded after the first target.
        write_tsv(self.a / "observations.tsv", [obs for obs in tables["observations"] if obs["ts_ns"] <= stamp])
        self.report(single=True, error="already reached")
        tables["scores"][0]["fact_available_ts_ns"] = START + 90 * NS
        write_tsv(self.a / "scores.tsv", tables["scores"])
        total = self.report(single=True)[0]
        self.assertEqual((total["n_common"], json.loads(total["score_status_counts"])["unfinished_horizon"]), ("1", 3))

    def test_local_ids_and_row_order_are_immaterial(self):
        reference = self.report()
        for name, rows in self.tables.items():
            for row in rows:
                for key in ("observation_id", "origin_observation_id", "target_observation_id", "forecast_id"):
                    if key in row:
                        row[key] = 100 - row[key]
            write_tsv(self.b / f"{name}.tsv", rows[::-1])
        self.assertEqual(self.report(), reference)

    def test_reject_incompatible_conditions_and_facts(self):
        path = self.b / "manifest.json"
        manifest = json.loads(path.read_text())
        for change in (dict(iv_units="percent"), dict(target="same_option_future_iv"), dict(surface_k=[-.2, 0, .1]),
                       dict(provenance=manifest["provenance"].replace("md_lag_ns = 0", "md_lag_ns = 1"))):
            path.write_text(json.dumps(manifest | change))
            self.report(error="incompatible")
        surface_slot(self.b, targets=((.21, .22, .21),))
        self.report(error="different facts")
        for table, field, value, reason in (
                ("instruments", "expiry_ns", START + 10_001 * NS, "incompatible surface contract"),
                ("observations", "quote_ts_ns", START + 1, "surface time"),
                ("forecasts", "k", -.10000000000001, "coordinate"),
                ("forecasts", "origin_observation_id", 3, "origin observation"),
                ("forecasts", "target_ts_ns", START + 60 * NS + 1, "target time"),
                ("scores", "fact_available_ts_ns", START + 60 * NS + 1, "fact times"),
                ("scores", "target_observation_id", 4, "target observation"),
                ("scores", "actual_iv", ".22", "fact")):
            with self.subTest(field=field):
                rows = surface_slot(self.b)[table]
                rows[0][field] = value
                write_tsv(self.b / f"{table}.tsv", rows)
                self.report(error=reason)


if __name__ == "__main__":
    unittest.main()
