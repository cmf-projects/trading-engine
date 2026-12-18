import csv
import json
import math
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest

from estimator_report_test import NS, START, slot_manifest, write_tsv


SCRIPT = Path(__file__).resolve().parents[1] / "scripts" / "rv_report.py"


class RvReportTest(unittest.TestCase):
    def test_common_targets_and_zero_variance(self):
        with tempfile.TemporaryDirectory() as temporary:
            directory = Path(temporary)
            manifest = {"schema_version": 1, "target": "future_integrated_variance",
                        "models": [{"id": "rolling"}, {"id": "garch"}]}
            (directory / "manifest.json").write_text(json.dumps(manifest))
            (directory / "instruments.tsv").write_text("future_id\texpiry\tlast_trade_ns\nf\t20300101\t1200000000000\n")
            forecasts = (
                "forecast_id\tfuture_id\testimator_id\torigin_ts_ns\ttarget_ts_ns\thorizon_seconds\tpredicted_variance"
                "\tstatus\tforecast_compute_ns\n"
                "1\tf\trolling\t0\t60000000000\t60\t{first}\tok\t20\n"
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

            def report(first, *args):
                (directory / "forecasts.tsv").write_text(forecasts.format(first=first))
                subprocess.run([sys.executable, "-B", SCRIPT, "--run", directory, *args],
                               check=True, capture_output=True)
                with (directory / "metrics_by_future.tsv").open() as stream:
                    return list(csv.DictReader(stream, delimiter="\t"))

            # The zero forecast is scored, but excludes its origin from QLIKE for both models.
            rolling, garch = report(0.0)
            self.assertEqual((rolling["n_scored"], garch["n_scored"]), ("3", "2"))
            self.assertEqual((float(rolling["valid_fraction"]), float(garch["valid_fraction"])), (1, 2 / 3))
            self.assertEqual((rolling["n_common"], garch["n_common"]), ("2", "2"))
            self.assertEqual((rolling["n_common_qlike"], garch["n_common_qlike"]), ("1", "1"))
            self.assertAlmostEqual(float(rolling["mae_variance"]), .1)
            self.assertAlmostEqual(float(garch["mae_variance"]), .25)
            self.assertAlmostEqual(float(rolling["qlike"]), math.log(.1))
            self.assertAlmostEqual(float(garch["qlike"]), math.log(.4))

            clipped = report(0.0, "--from-ns", "60000000000", "--until-ns", "180000000000")
            self.assertTrue(all(row["n_forecasts"] == row["n_common"] == "1" for row in clipped))

            # A real small return from TestRollingZeroWindow still qualifies for QLIKE.
            predicted = (2 ** -36) ** 2 / 3
            small = report(predicted)
            for row, baseline in zip(small, (rolling, garch), strict=True):
                for field in ("n_forecasts", "n_issued", "n_scored", "valid_fraction"):
                    self.assertEqual(row[field], baseline[field])
                self.assertEqual((row["n_common"], row["n_common_qlike"]), ("2", "2"))
            # The second origin has zero actual variance, so only its log term remains.
            rolling, garch = small
            expected = (math.log(predicted) + .1 / predicted + math.log(.1)) / 2
            self.assertTrue(math.isclose(float(rolling["qlike"]), expected))
            self.assertAlmostEqual(float(garch["qlike"]), (math.log(.2) + .1 / .2 + math.log(.4)) / 2)


def resume_rv_slot(directory):
    manifest = slot_manifest("rv", "same")
    manifest["provenance"] = manifest["provenance"].replace("[estimator]", "[estimator]\nstart = 'resume'")
    (directory / "manifest.json").write_text(json.dumps(manifest))


def rv_slot(directory, predictions=(0, .1), *, offset=0, permute=False):
    directory.mkdir(exist_ok=True)
    (directory / "manifest.json").write_text(json.dumps(slot_manifest("rv", "same")))
    instruments = [dict(future_id="F", expiry=20260626, last_trade_ns=START + 10000 * NS)]
    observations, forecasts, scores = [], [], []
    for i, ret in enumerate((.01, math.sqrt(.1), 0)):
        observations.append(dict(observation_id=3 - i if permute else i + 1, future_id="F",
                                 ts_ns=START + offset + i * 60 * NS, valid_until_ns=START + 300 * NS,
                                 status="ok", log_return=ret, quote_age_ms=45000))
    for i, (predicted, actual) in enumerate(zip(predictions, (.1, 0), strict=True)):
        fid = 2 - i if permute else i + 1
        origin, target = observations[i]["ts_ns"], observations[i + 1]["ts_ns"]
        forecasts.append(dict(forecast_id=fid, future_id="F", estimator_id="same", model_revision=1,
                              origin_ts_ns=origin, target_ts_ns=target, horizon_seconds=60,
                              origin_observation_id=observations[i]["observation_id"], predicted_variance=predicted,
                              status="ok", forecast_compute_ns=15, request_ts_ns=origin, last_observation_ts_ns=origin,
                              model_origin_ts_ns=origin, model_target_ts_ns=target, observation_age_ns=0,
                              future_quote_age_ns=45 * NS, model_status="ok", consumer_status="accepted",
                              model_prediction=predicted))
        scores.append(dict(forecast_id=fid, score_status="scored", actual_variance=actual,
                           target_observation_id=observations[i + 1]["observation_id"],
                           fact_ts_ns=target, fact_available_ts_ns=target))
    if permute:
        scores.reverse()
    tables = dict(instruments=instruments, observations=observations, forecasts=forecasts, scores=scores)
    for name, rows in tables.items():
        write_tsv(directory / f"{name}.tsv", rows)
    return tables


class RvComparisonTest(unittest.TestCase):
    def setUp(self):
        root = Path(self.enterContext(tempfile.TemporaryDirectory()))
        self.left, self.right, self.output = root / "1", root / "2", root / "comparison.tsv"
        rv_slot(self.left)
        rv_slot(self.right, (.2, .4))

    def compare(self, *args, error=None):
        process = subprocess.run([sys.executable, "-B", SCRIPT, "--compare", self.left, self.right, *args,
                                  "--output", self.output], capture_output=True, text=True)
        if error:
            self.assertNotEqual(process.returncode, 0)
            self.assertIn(error, process.stderr)
            self.assertNotIn("Traceback", process.stderr)
            return
        self.assertEqual(process.returncode, 0, process.stderr)
        with self.output.open() as stream:
            return [row for row in csv.DictReader(stream, delimiter="\t")
                    if row["session"] == "all" and row["age_bucket"] == "all"]

    def test_qlike_zero_and_small_positive_forecasts(self):
        original = self.compare()
        rv_slot(self.right, (.2, .4), permute=True)
        self.assertEqual(original, self.compare())
        for i, row in enumerate(original, 1):
            self.assertEqual((row["slot"], row["estimator_id"], row["instrument"]), (str(i), "same", "F"))
            self.assertEqual((row["n_common"], row["n_common_qlike"], row["n_zero_actual"]), ("2", "1", "1"))
        left, right = original
        self.assertAlmostEqual(float(left["mae_variance"]), .1)
        self.assertAlmostEqual(float(right["mae_variance"]), .25)
        self.assertAlmostEqual(float(left["qlike"]), math.log(.1))
        self.assertAlmostEqual(float(right["qlike"]), math.log(.4))
        # 6.3: the first forecast now has a genuine small squared return.
        tiny = (2 ** -36) ** 2 / 3
        rv_slot(self.left, (tiny, .1))
        left, right = self.compare()
        for row in (left, right):
            self.assertEqual((row["n_common"], row["n_common_qlike"], row["n_zero_actual"]), ("2", "2", "1"))
        self.assertTrue(math.isclose(float(left["qlike"]), (math.log(tiny) + .1 / tiny + math.log(.1)) / 2))
        self.assertAlmostEqual(float(right["qlike"]), (math.log(.2) + .1 / .2 + math.log(.4)) / 2)

    def test_minimum_positive_forecast_against_zero(self):
        tiny = (2 ** -537) ** 2
        rv_slot(self.left, (0, tiny))
        left, _ = self.compare("--from-ns", str(START + 60 * NS))
        self.assertEqual((left["n_common"], left["n_zero_actual"], left["n_common_qlike"]), ("1", "1", "1"))
        self.assertEqual(float(left["rmse_variance"]), tiny)
        self.assertAlmostEqual(float(left["qlike"]), math.log(tiny))

    def test_scored_window_rejects_recorded_gap_but_allows_checkpoint(self):
        target = START + 120 * NS
        for directory in (self.left, self.right):
            tables = rv_slot(directory)
            forecast, score = tables["forecasts"][0], tables["scores"][0]
            forecast.update(horizon_seconds=120, target_ts_ns=target, model_target_ts_ns=target)
            score.update(target_observation_id=3, fact_ts_ns=target, fact_available_ts_ns=target)
            write_tsv(directory / "forecasts.tsv", [forecast])
            write_tsv(directory / "scores.tsv", [score])
        original = self.compare()
        self.assertEqual([row["n_common"] for row in original], ["1", "1"])
        observations = tables["observations"]
        write_tsv(self.right / "observations.tsv", observations[::2])
        self.compare(error="gap in scored RV interval")
        resume_rv_slot(self.right)
        self.assertEqual(self.compare(), original)
        observations[1].update(status="stale_quote", log_return="")
        write_tsv(self.right / "observations.tsv", observations)
        self.compare(error="gap in scored RV interval")
        # A broken return closes the pending window immediately, even
        # when this is the last sample in the resumed segment.
        score.update(score_status="gap_in_target", actual_variance="", target_observation_id="",
                     fact_ts_ns="", fact_available_ts_ns="")
        write_tsv(self.right / "scores.tsv", [score])
        write_tsv(self.right / "observations.tsv", observations[:2])
        left, right = self.compare()
        self.assertEqual((left["n_scored"], right["n_scored"], right["n_common"]), ("1", "0", "0"))
        score["score_status"] = "unfinished_horizon"
        write_tsv(self.right / "scores.tsv", [score])
        self.compare(error="unfinished_horizon")

    def test_scored_window_cannot_be_relabelled_as_lost(self):
        tables = rv_slot(self.right)
        score = tables["scores"][0]
        score.update(actual_variance="", target_observation_id="", fact_ts_ns="", fact_available_ts_ns="")
        for reason in ("unfinished_horizon", "gap_in_target"):
            with self.subTest(reason=reason):
                score["score_status"] = reason
                write_tsv(self.right / "scores.tsv", [score])
                write_tsv(self.right / "forecasts.tsv", tables["forecasts"][:1])
                self.compare(error=reason)
        score["score_status"] = "unfinished_horizon"
        write_tsv(self.right / "scores.tsv", [score])
        write_tsv(self.right / "observations.tsv", tables["observations"][::2])
        self.compare(error="unfinished_horizon")

    def test_unfinished_horizon_uses_feed_clock_across_futures(self):
        tables = rv_slot(self.right)
        tables["scores"][1].update(score_status="unfinished_horizon", actual_variance="", target_observation_id="",
                                   fact_ts_ns="", fact_available_ts_ns="")
        tables["instruments"].append(dict(tables["instruments"][0], future_id="G"))
        tables["observations"][-1]["future_id"] = "G"
        for name in ("instruments", "observations", "scores"):
            write_tsv(self.right / f"{name}.tsv", tables[name])
        self.compare(error="unfinished_horizon")

    def test_resume_cannot_skip_samples_after_first_score(self):
        tables = rv_slot(self.right)
        resume_rv_slot(self.right)
        # The first score at 60s proves that 120s is in the new segment,
        # even though its 60s observation is itself another forecast origin.
        target = START + 180 * NS
        tables["observations"][-1]["ts_ns"] = target
        tables["forecasts"][1].update(horizon_seconds=120, target_ts_ns=target, model_target_ts_ns=target)
        tables["scores"][1].update(fact_ts_ns=target, fact_available_ts_ns=target)
        for name in ("observations", "forecasts", "scores"):
            write_tsv(self.right / f"{name}.tsv", tables[name])
        self.compare(error="gap in scored RV interval")

    def test_refusals_and_empty_intersection(self):
        tables = rv_slot(self.right, (.2, .4))
        first, second = tables["forecasts"]
        first.update(status="stale", predicted_variance="", model_status="stale", model_prediction="",
                     consumer_status="model_refusal")
        second.update(status="interval_mismatch", predicted_variance="", consumer_status="interval_mismatch",
                      last_observation_ts_ns=START, observation_age_ns=60 * NS, model_origin_ts_ns=START,
                      model_target_ts_ns=START + 60 * NS)
        for score, forecast in zip(tables["scores"], tables["forecasts"], strict=True):
            score.update(score_status=forecast["status"], actual_variance="", target_observation_id="",
                         fact_ts_ns="", fact_available_ts_ns="")
        for name in ("scores", "forecasts"):
            write_tsv(self.right / f"{name}.tsv", tables[name])
        left, right = self.compare()
        self.assertEqual((left["n_scored"], right["n_scored"]), ("2", "0"))
        self.assertEqual((right["n_forecasts"], right["n_available"], right["n_issued"]), ("2", "1", "0"))
        self.assertEqual((right["n_model_refusals"], right["n_consumer_refusals"]), ("1", "1"))
        for row in (left, right):
            self.assertEqual((row["n_common"], row["n_common_qlike"]), ("0", "0"))
            for key in ("qlike", "mae_variance", "rmse_variance", "bias_variance"):
                self.assertEqual(row[key], "")

    def test_unfinished_forecast_and_date_filter(self):
        tables = rv_slot(self.right, (.2, .4))
        tables["scores"][1].update(score_status="unfinished_horizon", actual_variance="", target_observation_id="",
                                   fact_ts_ns="", fact_available_ts_ns="")
        write_tsv(self.right / "scores.tsv", tables["scores"])
        write_tsv(self.right / "observations.tsv", tables["observations"][:-1])
        left, right = self.compare("--from-ns", str(START + 1), "--future-id", "F", "--horizon", "1m")
        self.assertEqual((left["n_scored"], right["n_issued"], right["n_scored"]), ("1", "1", "0"))
        self.assertEqual(json.loads(right["score_status_counts"]), {"unfinished_horizon": 1})
        self.assertEqual((left["n_common"], left["mae_variance"], right["qlike"]), ("0", "", ""))

    def test_rv_fact_policy(self):
        for field in ("units", "grid", "gap_policy", "session_policy"):
            with self.subTest(field=field):
                manifest = slot_manifest("rv", "same", **{field: "different"})
                (self.right / "manifest.json").write_text(json.dumps(manifest))
                self.compare(error="incompatible")

    def test_exact_grid_and_journal_consistency(self):
        rv_slot(self.right, offset=1)
        self.assertEqual([row["n_common"] for row in self.compare()], ["0", "0"])
        for table, field, value, error in (
                ("instruments", "last_trade_ns", START + 10000 * NS + 1, "incompatible"),
                ("instruments", "expiry", 20260627, "incompatible"),
                ("forecasts", "origin_observation_id", 2, "origin observation"),
                ("forecasts", "horizon_seconds", 61, "sample grid"),
                ("scores", "target_observation_id", 1, "target observation"),
                ("scores", "fact_available_ts_ns", START + 60 * NS + 1, "fact times"),
                ("scores", "fact_ts_ns", START + 60 * NS - 1, "fact times"),
                ("scores", "actual_variance", -.1, "actual_variance"),
                ("scores", "actual_variance", .10000000000000002, "different facts"),
                ("scores", "score_status", "gap_in_target", "unexpected RV fact"),
                ("observations", "quote_age_ms", 120000.000001, "invalid RV return"),
                ("observations", "valid_until_ns", START + 60 * NS, "outside futures session")):
            with self.subTest(table=table, field=field, value=value):
                rows = rv_slot(self.right)[table]
                rows[0][field] = value
                write_tsv(self.right / f"{table}.tsv", rows)
                self.compare(error=error)


if __name__ == "__main__":
    unittest.main()
