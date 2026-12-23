"""Figures of demo/README.md from the results of demo/run_demo.py (tmp/demo/climb.csv).

    python demo/make_figures.py [--csv tmp/demo/climb.csv] [--output demo/images]
"""

import argparse
import csv
from pathlib import Path

import matplotlib

matplotlib.use("Agg")
import matplotlib.pyplot as plt  # noqa: E402
import numpy as np  # noqa: E402

DEMO = Path(__file__).resolve().parent
CLIMB_RATE = 50.0              # m/s, parameter of Flight
FORECAST_PERIOD = 20.0         # s, parameter of Flight
PROFILE = (0.0, 2000.0, 4000.0, 6000.0)
SYNC = "#1f77b4"
ASYNC = "#d62728"
GREY = "#7f7f7f"


def read(filename):
    with open(filename) as file:
        rows = list(csv.reader(file))
    return {name: np.array([float(r[i]) for r in rows[1:]]) for i, name in enumerate(rows[0])}


def responses(data):
    """Times and forecast profiles of the asynchronous responses (when Forecast.responses increments)."""
    count = data["Atmosphere.Forecast.responses"]
    index = np.flatnonzero(np.diff(count) > 0) + 1
    temperatures = np.column_stack([data[f"Atmosphere.Forecast.response.temperatures[{i}]"] for i in range(4)])
    return data["time"][index], temperatures[index]


def style(ax):
    ax.grid(True, color="#dddddd", linewidth=0.8)
    for side in ("top", "right"):
        ax.spines[side].set_visible(False)


def results(data, filename):
    t = data["time"]
    altitude = CLIMB_RATE * t
    times, profiles = responses(data)
    # No value before the first response (first tick at 1 s).
    answered = data["Atmosphere.GetConditions.responses"] > 0
    for name in ("Atmosphere.GetConditions.response.temperature", "Atmosphere.GetConditions.response.pressure"):
        data[name] = np.where(answered, data[name], np.nan)

    fig, axes = plt.subplots(3, 1, figsize=(10, 9), sharex=True, gridspec_kw={"height_ratios": [1, 1.4, 1]})
    tropopause = 11000.0 / CLIMB_RATE

    ax = axes[0]
    ax.plot(t, altitude / 1000, color="black", linewidth=1.5, label="altitude (Flight.altitude)")
    ax.set_ylabel("altitude (km)")
    ax.set_title("Climb at 50 m/s through the ISA atmosphere", loc="left", fontsize=12, fontweight="bold")

    ax = axes[1]
    ax.step(t, data["Atmosphere.GetConditions.response.temperature"], where="post", color=SYNC, linewidth=1.5,
            label="GetConditions (synchronous, every 1 s): temperature at the aircraft")
    for k, (time, profile) in enumerate(zip(times, profiles)):
        request = np.floor(time / FORECAST_PERIOD) * FORECAST_PERIOD
        ax.plot([request, time], [profile[0]] * 2, color=ASYNC, linewidth=0.8, alpha=0.6)
        ax.scatter([time] * 4, profile, color=ASYNC, s=[28, 20, 14, 9], zorder=3,
                   label="Forecast (asynchronous, every 20 s): profile at +0, +2, +4, +6 km" if k == 0 else None)
    ax.set_ylabel("temperature (K)")
    ax.set_ylim(205, 292)

    ax = axes[2]
    ax.plot(t, data["Atmosphere.GetConditions.response.pressure"] / 1000, color=SYNC, linewidth=1.5,
            label="GetConditions: pressure")
    ax.set_ylabel("pressure (kPa)")
    ax.set_xlabel("simulated time (s)")

    for ax in axes:
        ax.axvline(tropopause, color=GREY, linestyle="--", linewidth=1)
        style(ax)
        ax.legend(loc="upper right", fontsize=9, frameon=False)
    axes[0].text(tropopause + 3, 1, "tropopause (11 km)", color=GREY, fontsize=9)
    axes[2].set_xlim(0, t[-1])
    fig.tight_layout()
    fig.savefig(filename, dpi=110, facecolor="white")
    plt.close(fig)


def latency(data, filename, start=15.0, stop=50.0):
    t = data["time"]
    window = (t >= start) & (t <= stop)
    times, _ = responses(data)

    fig, axes = plt.subplots(2, 1, figsize=(10, 5), sharex=True)
    ax = axes[0]
    ax.step(t[window], data["Atmosphere.GetConditions.responses"][window], where="post", color=SYNC, linewidth=1.5,
            label="GetConditions.responses (one per tick, in the event of the request)")
    ax.set_ylabel("responses")
    ax.set_title("Synchronous and asynchronous calls in the container", loc="left", fontsize=12, fontweight="bold")

    ax = axes[1]
    ax.step(t[window], data["Atmosphere.Forecast.pending"][window], where="post", color=ASYNC, linewidth=1.5,
            label="Forecast.pending")
    ax.step(t[window], data["Atmosphere.Forecast.responses"][window], where="post", color=ASYNC, linewidth=1.5,
            linestyle=":", label="Forecast.responses")
    for request in np.arange(FORECAST_PERIOD, stop, FORECAST_PERIOD):
        if request < start:
            continue
        back = times[times > request][0]
        for a in axes:
            a.axvline(request, color=GREY, linestyle="--", linewidth=1)
        ax.annotate("", xy=(back, 1.6), xytext=(request, 1.6),
                    arrowprops=dict(arrowstyle="->", color=ASYNC, linewidth=1.2))
        ax.text((request + back) / 2, 1.75, f"{back - request:.1f} s", color=ASYNC, ha="center", fontsize=9)
        axes[0].text(request + 0.3, axes[0].get_ylim()[0] + 1, "forecast_tick", color=GREY, fontsize=8)
    ax.set_ylim(-0.2, 2.3)
    ax.set_ylabel("count")
    ax.set_xlabel("simulated time (s)")
    for a in axes:
        style(a)
        a.legend(loc="upper left", fontsize=9, frameon=False)
    fig.tight_layout()
    fig.savefig(filename, dpi=110, facecolor="white")
    plt.close(fig)


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--csv", type=Path, default=DEMO.parent / "tmp" / "demo" / "climb.csv")
    parser.add_argument("--output", type=Path, default=DEMO / "images")
    args = parser.parse_args()
    args.output.mkdir(parents=True, exist_ok=True)
    data = read(args.csv)
    results(data, args.output / "results.png")
    latency(data, args.output / "latency.png")
    print(f"figures in {args.output}")


if __name__ == "__main__":
    main()
