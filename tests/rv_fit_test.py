import math
from pathlib import Path
import random
import subprocess
import sys
import tempfile
import tomllib


def main(executable):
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
        until_ns = 160 * step
        observations = root / "observations.tsv"
        rng = random.Random(312)
        returns = [rng.gauss(0, 0.001 * (1 + 0.4 * math.sin(index / 9))) for index in range(160)]

        def fit(outside):
            with observations.open("w") as stream:
                stream.write("future_id\tts_ns\tstatus\tlog_return\n")
                for index, value in enumerate(returns + [outside] * 40):
                    stream.write(f"future\t{index * step}\tok\t{value}\n")
                    stream.write(f"other\t{index * step}\tok\t{outside}\n")
            result = subprocess.run([executable, config, observations, "future", "0", str(until_ns)],
                                    check=True, text=True, capture_output=True)
            return result.stdout

        fitted = fit(0.01)
        assert fitted == fit(99), "returns outside the training interval or contract changed the coefficients"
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
            assert model["training"] == {"future_id": "future", "from_ns": 0, "until_ns": until_ns,
                                         "sample_seconds": 60}


if __name__ == "__main__":
    main(sys.argv[1])
