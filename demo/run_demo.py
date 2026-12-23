"""Demo of fmu-grpc: a container of the FMU Manipulation Toolbox, simulated by FMPy.

    Flight.fmu ──altitude──────────────▶ Atmosphere.GetConditions.request.meters
               ──tick (1 s)────────────▶ Atmosphere.GetConditions.request        (synchronous)
               ──profile[4], count─────▶ Atmosphere.Forecast.request.altitudes
               ──forecast_tick (20 s)──▶ Atmosphere.Forecast.request             (asynchronous, 300 ms)

The script starts the demo server, packages Flight.fmu (built by CMake), generates the gateway Atmosphere.fmu from
the reflection of the server, builds the container Climb.fmu (fmucontainer, demo/container.json) and simulates it
with FMPy. Flight paces the simulation at 20 simulated seconds per second: the forecasts, answered after 300 ms of
wall clock, come back about 6 simulated seconds after their request.

    python demo/run_demo.py [--stop-time 300] [--port 50051] [--output tmp/demo] [--plot]
"""

import argparse
import csv
import os
import subprocess
import sys
import zipfile
from pathlib import Path

os.environ.setdefault("GRPC_VERBOSITY", "ERROR")     # no notice of gRPC when fmucontainer is forked

from fmpy import simulate_fmu

DEMO = Path(__file__).resolve().parent
sys.path.insert(0, str(DEMO))
sys.path.insert(0, str(DEMO.parent))

import server                                     # noqa: E402
from fmu_grpc import Options, build, from_reflection, write  # noqa: E402

OUTPUTS = [
    "Atmosphere.GetConditions.response.temperature",
    "Atmosphere.GetConditions.response.pressure",
    "Atmosphere.GetConditions.response.density",
    "Atmosphere.GetConditions.response.layer",
    "Atmosphere.GetConditions.responses",
    "Atmosphere.GetConditions.status",
    "Atmosphere.Forecast.responses",
    "Atmosphere.Forecast.pending",
    "Atmosphere.Forecast.status",
    "Atmosphere.Forecast.response.temperatures",     # array of 4: forecasts at 0, 2, 4 and 6 km above
]


def package_flight(directory):
    flight = DEMO / "flight"
    binaries = sorted((flight / "binaries").glob("*/Flight.*"))
    if not binaries:
        sys.exit("Flight is not built: cmake --build build --target flight")
    filename = directory / "Flight.fmu"
    with zipfile.ZipFile(filename, "w", zipfile.ZIP_DEFLATED) as fmu:
        fmu.write(flight / "modelDescription.xml", "modelDescription.xml")
        for library in binaries:
            fmu.write(library, f"binaries/{library.parent.name}/{library.name}")
    return filename


def build_container(directory):
    fmucontainer = Path(sys.executable).parent / "fmucontainer"
    description = directory / "container.json"
    description.write_text((DEMO / "container.json").read_text())
    subprocess.run([str(fmucontainer), "-container", str(description), "-fmu-directory", str(directory), "-fmi", "3"],
                   check=True)
    return directory / "Climb.fmu"


def write_csv(result, filename):
    """Results in CSV, one column per element of the arrays (name[i])."""
    names = []
    for name in result.dtype.names:
        shape = result.dtype[name].shape
        names += [f"{name}[{i}]" for i in range(shape[0])] if shape else [name]
    with open(filename, "w", newline="") as file:
        writer = csv.writer(file)
        writer.writerow(names)
        for row in result.tolist():
            writer.writerow([x for value in row for x in (list(value) if getattr(value, "ndim", 0) or isinstance(value, (list, tuple)) else [value])])


def run(directory, stop_time=300.0, port=50051):
    """Starts the demo server, builds the FMUs and the container in `directory`, simulates it; FMPy result."""
    directory.mkdir(parents=True, exist_ok=True)
    grpc_server, port = server.serve(port)
    target = f"localhost:{port}"
    print(f"demo server on {target}")
    try:
        package_flight(directory)
        gateway = build(from_reflection(target), Options(target=target, asynchronous=["Atmosphere.Forecast"],
                                                         array_size=4))
        write(gateway, directory / "Atmosphere.fmu")
        container = build_container(directory)

        print(f"simulating {container.name} for {stop_time:g} s ...")
        # validate=False: the modelDescription.xml of the container written by the toolbox 2.1 does not pass the XSD
        # (<Start> elements on numeric arrays).
        return simulate_fmu(container, stop_time=stop_time, output_interval=0.1, output=OUTPUTS, validate=False)
    finally:
        grpc_server.stop(grace=None)


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--stop-time", type=float, default=300.0)
    parser.add_argument("--port", type=int, default=50051)
    parser.add_argument("--output", type=Path, default=DEMO.parent / "tmp" / "demo")
    parser.add_argument("--plot", action="store_true", help="plot the results (needs matplotlib)")
    args = parser.parse_args()
    result = run(args.output, args.stop_time, args.port)

    filename = args.output / "climb.csv"
    write_csv(result, filename)
    print(f"results: {filename}")

    # One line when a forecast is requested and when it comes back.
    previous = None
    print(f"{'time':>7} {'altitude':>9} {'T (K)':>8} {'p (Pa)':>9} {'calls':>6} {'forecasts':>10} {'pending':>8}")
    for row in result:
        key = (row["Atmosphere.Forecast.responses"], row["Atmosphere.Forecast.pending"])
        if key != previous or row["time"] % 50 < 1e-6:
            print(f"{row['time']:7.1f} {50 * row['time']:9.0f} "
                  f"{row['Atmosphere.GetConditions.response.temperature']:8.2f} "
                  f"{row['Atmosphere.GetConditions.response.pressure']:9.0f} "
                  f"{row['Atmosphere.GetConditions.responses']:6d} {row['Atmosphere.Forecast.responses']:10d} "
                  f"{row['Atmosphere.Forecast.pending']:8d}")
        previous = key

    if args.plot:
        from fmpy.util import plot_result
        plot_result(result, names=OUTPUTS[:3] + ["Atmosphere.Forecast.responses", "Atmosphere.Forecast.pending"])


if __name__ == "__main__":
    main()
