"""The demo container (FMU Manipulation Toolbox) of Flight and a gateway, simulated by FMPy."""

import importlib.util
import os

import pytest

from conftest import DEMO, needs_runtime

needs_toolbox = pytest.mark.skipif(importlib.util.find_spec("fmu_manipulation_toolbox") is None,
                                   reason="fmu-manipulation-toolbox not installed")
needs_flight = pytest.mark.skipif(not os.path.isdir(os.path.join(DEMO, "flight", "binaries")),
                                  reason="Flight not built (cmake --build build --target flight)")


@needs_runtime
@needs_toolbox
@needs_flight
def test_demo_container(tmp_path):
    import run_demo
    import server

    result = run_demo.run(tmp_path, stop_time=45.0, port=0)    # 20 simulated s per s: about 2.5 s
    last = result[-1]
    # Synchronous: one call per tick (1 s), the conditions of the altitude of the tick.
    assert last["Atmosphere.GetConditions.responses"] == 45
    assert last["Atmosphere.GetConditions.status"] == 0
    assert last["Atmosphere.GetConditions.response.temperature"] == pytest.approx(server.isa(50.0 * 45)[0])
    # Asynchronous: forecasts requested at 20 s and 40 s, the first one back during the simulation.
    assert last["Atmosphere.Forecast.responses"] >= 1
    assert last["Atmosphere.Forecast.status"] == 0
    first = next(row["time"] for row in result if row["Atmosphere.Forecast.responses"] == 1)
    assert 20.0 < first < 40.0
