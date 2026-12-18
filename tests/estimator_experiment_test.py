"""Run with python3 -B tests/estimator_experiment_test.py."""

import json
import math
from pathlib import Path
import shutil
import sys
import tempfile
import unittest
from unittest.mock import patch

from estimator_report_test import START, iv_slot, slot_manifest, write_tsv
from rv_report_test import rv_slot

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "scripts"))
import estimator_experiment as experiment


class ExperimentTest(unittest.TestCase):
    def setUp(self):
        root = Path(self.enterContext(tempfile.TemporaryDirectory()))
        self.run = root / "base/1/run-base-1"
        self.reference = experiment.Reference()

    def journals(self, kind):
        # Reuse the EST-18 journals on a short grid straddling a period boundary.
        count, start, instrument = (4, 119, "O") if kind == "iv" else (2, 149, "F")
        self.enterContext(patch.multiple(
            experiment, HORIZONS=[60], GRID={START + i * experiment.MINUTE for i in range(count)},
            INSTRUMENT={kind: instrument}, START=START - start * experiment.MINUTE,
            SLOTS={kind: {1: kind + "_10m", 2: kind + "_30m"}}))
        for slot, model in experiment.SLOTS[kind].items():
            directory = self.run / str(slot) / "estimator"
            directory.mkdir(parents=True)
            if kind == "iv":
                _, observations, forecasts, scores = iv_slot(directory)
            else:
                tables = rv_slot(directory, permute=slot == 2)
                observations, forecasts, scores = (tables[k] for k in ("observations", "forecasts", "scores"))
            for forecast in forecasts:
                forecast["estimator_id"] = model
            write_tsv(directory / "forecasts.tsv", forecasts)
            manifest = slot_manifest(kind, model, horizons_seconds=[60])
            manifest["models"][0].update(kind="ewma", half_life_seconds=600 if slot == 1 else 1800,
                                         min_observations=15)
            source = manifest["provenance"].replace("'future'", "'base/1/fut'").replace("'option'", "'base/1/opt'")
            source = source.replace("[market_time]", "population_id = 'run-base-1'\n[market_time]")
            source = source.replace("[run]", "[run]\nmode = 'frozen'")
            manifest["provenance"] = source + "learning = 'frozen'\n"
            (directory / "manifest.json").write_text(json.dumps(manifest))
        return directory, observations, scores

    def periods(self, kind):
        return {period: rows for _, period, rows, series in experiment.load_session(self.run, kind, self.reference)}

    def test_iv_periods_and_fact_mismatch(self):
        directory, observations, scores = self.journals("iv")
        rows = self.periods("iv")
        self.assertEqual([rows[p][0]["n_common"] for p in ("all", "first", "second", "transition")], [2, 1, 1, 1])
        self.assertAlmostEqual(rows["first"][0]["mae_iv_pp"], 1)
        self.assertAlmostEqual(rows["second"][0]["mae_iv_pp"], 3)
        empty = experiment.accuracy("iv", [rows["late"][0]])
        self.assertEqual(empty["n_common"], 0)
        self.assertIsNone(empty["mae"])
        self.assertIsNone(empty["persistence_mae_no_reuse"])
        observations[1]["iv_mid"] = scores[0]["actual_iv"] = scores[1]["baseline_predicted_iv"] = ".241"
        write_tsv(directory / "observations.tsv", observations)
        write_tsv(directory / "scores.tsv", scores)
        with self.assertRaisesRegex(ValueError, "different facts"):
            self.periods("iv")

    def test_rv_periods_qlike_and_fact_mismatch(self):
        directory, _, scores = self.journals("rv")
        rows = self.periods("rv")
        self.assertEqual([rows[p][0]["n_common"] for p in ("second", "transition", "late")], [2, 1, 1])
        self.assertIsNone(rows["transition"][0]["qlike"])
        summary = experiment.accuracy("rv", [rows["all"][0]])
        self.assertEqual((summary["n_zero_actual"], summary["n_qlike"]), (1, 1))
        self.assertAlmostEqual(summary["qlike"], math.log(.1))
        scores[0]["actual_variance"] = 1
        write_tsv(directory / "scores.tsv", scores)
        with self.assertRaisesRegex(ValueError, "different facts"):
            self.periods("rv")

    def test_grid_and_provenance(self):
        directory, _, _ = self.journals("rv")
        with patch.object(experiment, "GRID", {START}), self.assertRaisesRegex(ValueError, "request grid"):
            self.periods("rv")
        path = self.run / "1/estimator/manifest.json"
        path.write_text(path.read_text().replace("base/1/fut", "base/2/fut"))
        with self.assertRaisesRegex(ValueError, "incompatible EST-20"):
            self.periods("rv")

    def test_across_sessions(self):
        self.journals("rv")
        self.periods("rv")
        second = self.run.parents[1] / "2/run-base-2"
        shutil.copytree(self.run, second)
        self.run = second
        for path in self.run.glob("*/estimator/manifest.json"):
            path.write_text(path.read_text().replace("base/1/", "base/2/").replace("run-base-1", "run-base-2"))
        self.periods("rv")  # The dataset paths must change.
        for path in self.run.glob("*/estimator/manifest.json"):
            path.write_text(path.read_text().replace("source_revision=test", "source_revision=other"))
        with self.assertRaisesRegex(ValueError, "source_revision"):
            self.periods("rv")
        for path in self.run.glob("*/estimator/manifest.json"):
            path.write_text(path.read_text().replace("source_revision=other", "source_revision=test"))
        for path in self.run.glob("*/estimator/instruments.tsv"):
            path.write_text(path.read_text().replace("20260626", "20260627"))
        with self.assertRaisesRegex(ValueError, "contract changed"):
            self.periods("rv")

    def test_har_and_weight_checks(self):
        start = experiment.ns(experiment.TRAIN)
        training = dict(from_ns=start, until_ns=start + 240 * experiment.MINUTE,
                        future_id=experiment.FUTURE, sample_seconds=60)
        har = dict(id="har", kind="har", parameter_source="fitted", training=training,
                   har_windows_seconds=[300, 900, 3600], har_coefficients={str(h): [0.] * 4 for h in experiment.HORIZONS})
        ewma = dict(id="rv_30m", kind="ewma", min_observations=15, half_life_seconds=1800)
        mix = dict(id="mix_40", kind="ensemble", aggregation="weighted_mean", availability="require_all",
                   members=[dict(har, weight=.6), dict(ewma, weight=.4)])
        models = {}
        experiment.check_model(mix, "mix_40", models)
        experiment.check_model(har, "har", models)
        with self.assertRaisesRegex(ValueError, "parameters changed"):
            experiment.check_model(dict(har, har_coefficients={str(h): [1.] * 4 for h in experiment.HORIZONS}),
                                   "har", models)
        mix["members"][0]["weight"] = .4
        with self.assertRaisesRegex(ValueError, "weight"):
            experiment.check_model(mix, "mix_40", {})
        training["until_ns"] = experiment.START + 1
        with self.assertRaisesRegex(ValueError, "training"):
            experiment.check_model(har, "har", {})

    def test_h3_common_sample_and_loss_order(self):
        def sample(values):
            return {i: experiment.report.ComparisonPoint((), i, 900, 0,
                    dict(model_status="ok", consumer_status="accepted"), dict(score_status="scored"),
                    value, 2, ()) for i, value in enumerate(values)}

        names = ["rv_30m", "har", "mix_40", "rv_10m"]
        series = [sample([1, 3, 5]), sample([3, 4, 1]), sample([2.2, 3.6, 2.6]), sample([3, 3])]
        rows = list(experiment.report.comparison_rows("rv", list(enumerate(names)), "F", 900, "all", "all", series))
        pair = experiment.paired_losses("H3", 1, rows, series)
        self.assertEqual((pair["n_common"], pair["n_opposite"]), (2, 1))
        self.assertAlmostEqual(pair["delta"], 1.3 - 1)
        self.assertAlmostEqual(pair["delta_vs_har"], 1.3 - 2.5)

    def test_paired_session_bootstrap_and_decision(self):
        rows = [dict(seed=i, n_common=i, delta=-i, n_opposite=None, delta_vs_har=None) for i in range(1, 25)]
        result = experiment.inference("H1", rows)
        self.assertEqual(result, experiment.inference("H1", rows[::-1]))
        self.assertEqual((result["delta"], result["n_common"], result["verdict"]), (-12.5, 300, "supported"))
        self.assertEqual((result["seeds_1_12"], result["seeds_13_24"]), (-6.5, -18.5))
        self.assertAlmostEqual(result["lower"], -15.916666666666666)
        self.assertAlmostEqual(result["upper"], -8.985763888888888)
        for row in rows[:12]:
            row["delta"] = 0
        result = experiment.inference("H1", rows)
        self.assertLess(result["upper"], 0)
        self.assertEqual(result["verdict"], "not_supported")
        for row in rows:
            row.update(delta=None, n_common=0)
        empty = experiment.inference("H1", rows)
        self.assertEqual((empty["delta"], empty["upper"], empty["verdict"]), (None, None, "incomplete"))


if __name__ == "__main__":
    unittest.main()
