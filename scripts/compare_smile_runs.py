"""Compare existing listen dumps for one common TEST session; no order simulation."""
import argparse
import csv
import itertools
import math
import statistics
from collections import Counter
from pathlib import Path


def records(path):
    with path.open() as f:
        yield from csv.DictReader(f, delimiter="\t")


def option_fills(path):
    with path.open() as f:
        rows = csv.DictReader(itertools.islice(f, 3, None), delimiter="\t")
        return [tuple(row[k] for k in ("time_ns", "instrument", "sign", "qty", "price"))
                for row in rows if row["right"] != "-"]


def rms(values):
    return math.sqrt(statistics.mean(x * x for x in values)) if values else math.nan


def fitted_vol(row, k, tenor):
    x = k - float(row["m"])
    w = float(row["a"]) + float(row["b"]) * (float(row["rho"]) * x + math.hypot(x, float(row["s"])))
    return math.sqrt(w / tenor)


def forecast(previous, current):
    old, fit = previous
    r = math.log(float(current["forward"]) / float(old["forward"]))
    if abs(r) < 1e-5:
        return None
    prediction = float(old["market_iv"])
    if old["actual"] in {"svi", "effective"}:
        if not fit or fit["status"] != "ok":
            return None
        alpha, beta = (float(fit["alpha"]), float(fit["beta"])) if old["actual"] == "effective" else (0, 0)
        k = math.log(float(old["strike"]) / float(old["forward"]))
        prediction = fitted_vol(fit, k - alpha * r, float(current["tenor"])) + beta * r
    return prediction - float(current["market_iv"])


def metrics(path, market_reference):
    fits_path = path / "svi_fits.tsv"
    fits = iter(records(fits_path)) if fits_path.exists() else iter(())
    fit = next(fits, None)
    previous = {}
    forecast_errors, residuals, common_residuals, increments = [], [], [], []
    actual = Counter()
    last_equity = peak = drawdown = 0.
    for row in records(path / "hedge_risk.tsv"):
        ts = int(row["time_ns"])
        key = (row["expiry"], row["strike"], row["right"])
        while fit and (int(fit["time_ns"]) < ts or (int(fit["time_ns"]) == ts and fit["expiry"] != key[0])):
            fit = next(fits, None)
        current_fit = fit if fit and int(fit["time_ns"]) == ts else None
        position = int(row["option_qty"])
        residual = float(row["residual_delta"])
        if position:
            actual[row["actual"]] += 1
            if math.isfinite(residual):
                residuals.append(residual)
            reference = market_reference.get(ts)
            if reference and reference[0] == key and reference[1] == position:
                common_residuals.append(reference[2] + float(row["future_qty"]))
        equity = float(row["equity"])
        if math.isfinite(equity):
            if math.isfinite(last_equity):
                increments.append(equity - last_equity)
            peak = max(peak, equity)
            drawdown = max(drawdown, peak - equity)
        last_equity = equity
        if row["actual"] not in {"market", "svi", "effective"} or int(row["quote_ns"]) == 0:
            continue
        old = previous.get(key)
        if old:
            start = int(old[0]["time_ns"])
            if int(row["quote_ns"]) <= start:
                continue
            if ts - start <= 300_000_000_000:
                error = forecast(old, row)
                if error is None:
                    continue
                forecast_errors.append(error)
        previous[key] = row, current_fit
    return {"net_pnl": last_equity, "hedge_cost": float(row["hedge_cost"]), "fills": int(row["hedge_fills"]),
            "volume": int(row["hedge_volume"]), "pnl_sd": statistics.pstdev(increments),
            "max_drawdown": drawdown, "delta_rms": rms(residuals), "common_delta_rms": rms(common_residuals),
            "common_ticks": len(common_residuals), "iv_rmse": rms(forecast_errors), "iv_count": len(forecast_errors),
            "actual": dict(actual)}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("dump", type=Path, help="directory containing spline, market, svi and effective runs")
    args = parser.parse_args()
    ref = {}
    for row in records(args.dump / "market/1/hedge_risk.tsv"):
        option = int(row["option_qty"])
        delta = float(row["residual_delta"])
        if option and math.isfinite(delta):
            ref[int(row["time_ns"])] = ((row["expiry"], row["strike"], row["right"]), option,
                                         delta - float(row["future_qty"]))
    baseline = option_fills(args.dump / "market/1/trades_train.tsv")
    for label in ("spline", "market", "svi", "effective"):
        path = args.dump / label / "1"
        print(label, metrics(path, ref), "identical option fills", option_fills(path / "trades_train.tsv") == baseline)
    errors = [0., 0., 0.]
    n = 0
    for row in records(args.dump / "effective/1/svi_fits.tsv"):
        count = int(row["scored"])
        if count:
            for j, key in enumerate(("rmse_prediction", "rmse_sticky_strike", "rmse_sticky_moneyness")):
                errors[j] += count * float(row[key]) ** 2
            n += count
    print("common frozen forecasts", n, [math.sqrt(x / n) for x in errors] if n else [])


if __name__ == "__main__":
    main()
