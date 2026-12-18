import math
from pathlib import Path
import random
import re
import subprocess
import sys
import tempfile
import tomllib


def main(executable, learning_test=None):
    with tempfile.TemporaryDirectory() as temp:
        root = Path(temp)
        config = root / "rv.toml"
        config.write_text("""
uds_path = "/tmp/rv-fit-test.sock"
population_id = "rv-fit-test"
fut_dataset = "future"
opt_dataset = "option"

[run]
task = "estimator"

[estimator]
target = "rv"
horizons_seconds = [60, 120]

[[estimator.models]]
id = "garch"
kind = "garch11"
garch_omega = 1e-9
garch_alpha = 0.1
garch_beta = 0.85

[[estimator.models]]
id = "har"
kind = "har"
har_windows_seconds = [120, 300, 600]
har_coefficients = { 60 = [0, 1, 0, 0], 120 = [0, 0, 1, 0] }

[[estimator.models]]
id = "heston"
kind = "heston"
heston_theta = 1e-8
heston_kappa = 0.1
heston_relative_variance = 0.5

[[estimator.models]]
id = "hw"
kind = "hull_white"
hull_white_initial_variance = 1e-8
hull_white_xi = 0.1

[[estimator.models]]
id = "scott"
kind = "scott"
scott_theta = 1e-8
scott_kappa = 0.1
scott_log_variance_var = 0.5
""")
        step = 60_000_000_000
        observations = root / "observations.tsv"
        rng = random.Random(312)
        returns = [rng.gauss(0, 0.001 * (1 + 0.4 * math.sin(index / 9))) for index in range(160)]

        def fit(start, stop, *, outside=0.01, other=0.01, check=True):
            with observations.open("w") as stream:
                stream.write("future_id\tts_ns\tstatus\tlog_return\n")
                for index in range(200):
                    value = returns[index] if start <= index < stop else outside
                    stream.write(f"future\t{index * step}\tok\t{value}\n")
                    stream.write(f"other\t{index * step}\tok\t{other}\n")
            source = config.read_bytes()
            result = subprocess.run([executable, config, observations, "future", str(start * step), str(stop * step)],
                                    check=check, text=True, capture_output=True)
            assert config.read_bytes() == source, "fit_rv modified the input configuration"
            return result

        def fit_isolated(start, stop):
            output = fit(start, stop).stdout
            assert output == fit(start, stop, outside=99).stdout, "returns outside training affected the fit"
            assert output == fit(start, stop, other=99).stdout, "another contract affected the fit"
            return output

        fitted = fit_isolated(0, 160)
        models = tomllib.loads(fitted)["estimator"]["models"]
        garch, har, heston, hw, scott = models
        assert garch["garch_omega"] > 0 and garch["garch_alpha"] + garch["garch_beta"] < 1
        assert set(har["har_coefficients"]) == {"60", "120"}
        assert har["har_coefficients"]["60"] != [0, 1, 0, 0]
        assert heston["heston_theta"] > 0 and heston["heston_theta"] != 1e-8
        assert -math.log(0.995) <= heston["heston_kappa"] <= 1
        assert 0 <= heston["heston_relative_variance"] <= 1
        assert hw["hull_white_initial_variance"] > 0 and hw["hull_white_initial_variance"] != 1e-8
        assert 0 <= hw["hull_white_xi"] <= 1
        assert scott["scott_theta"] > 0 and scott["scott_theta"] != 1e-8
        assert -math.log(0.995) <= scott["scott_kappa"] <= 1
        assert 0 <= scott["scott_log_variance_var"] <= 2
        for model in models:
            assert model["training"] == {"future_id": "future", "from_ns": 0, "until_ns": 160 * step,
                                         "sample_seconds": 60}

        if learning_test:
            trained = root / "trained.toml"
            trained.write_text(fitted)
            subprocess.run([learning_test, trained], check=True)
            return

        def request_horizons(output, horizons):
            updated, count = re.subn(r"(?m)^horizons_seconds\s*=\s*\[[^]]*\]",
                                     f"horizons_seconds = {horizons}", output)
            assert count == 1
            config.write_text(updated)

        # Move the cutoff earlier so that retaining 120s could leak future data.
        request_horizons(fitted, [60])
        partial = fit_isolated(20, 120)
        settings = tomllib.loads(partial)["estimator"]
        assert settings["horizons_seconds"] == [60]
        refit = settings["models"][1]
        assert refit["training"] == {"future_id": "future", "from_ns": 20 * step, "until_ns": 120 * step,
                                     "sample_seconds": 60}
        assert set(refit["har_coefficients"]) == {"60"}
        assert refit["har_coefficients"]["60"] != har["har_coefficients"]["60"]

        # The partial output is valid only for the horizon it trained.
        config.write_text(partial)
        assert tomllib.loads(fit(20, 120).stdout)["estimator"]["models"][1] == refit
        request_horizons(partial, [60, 120])
        rejected = fit(20, 120, check=False)
        assert rejected.returncode == 1 and not rejected.stdout
        assert "HAR requires coefficients for every configured horizon" in rejected.stderr

        # Refit both horizons from the original full configuration on the same interval.
        config.write_text(fitted)
        restored = tomllib.loads(fit(20, 120).stdout)["estimator"]
        assert restored["horizons_seconds"] == [60, 120]
        full = restored["models"][1]
        assert full["training"] == refit["training"]
        assert set(full["har_coefficients"]) == {"60", "120"}
        assert full["har_coefficients"]["60"] == refit["har_coefficients"]["60"]
        assert full["har_coefficients"]["120"] != har["har_coefficients"]["120"]
        for result in (har, refit, full):
            print("HAR", result["training"], result["har_coefficients"])


if __name__ == "__main__":
    main(*sys.argv[1:])
