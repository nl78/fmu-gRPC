"""Generated gateway FMUs against the demo server, driven through FMI 3.0 (Event Mode and clocks)."""

import json
import zipfile

import grpc
import pytest

from conftest import needs_runtime
from fmu_grpc import Options, build, from_proto, from_reflection, write
from fmu_grpc.descriptors import GeneratorError
from fmu_grpc.fmu import describe

import server as demo

GET = "Atmosphere.GetConditions"
FORECAST = "Atmosphere.Forecast"


def generate(tmp_path, descriptor_set, **options):
    options.setdefault("array_size", 4)
    gateway = build(descriptor_set, Options(**options))
    return write(gateway, tmp_path / "Gateway.fmu")


# ---------------------------------------------------------------------------------------------------------------------
# Generator
# ---------------------------------------------------------------------------------------------------------------------

def test_reflection_matches_proto(server, proto):
    from_file = describe(build(from_proto([proto]), Options()))
    from_server = describe(build(from_reflection(server), Options()))
    assert from_file == from_server


def test_selection(proto):
    gateway = build(from_proto([proto]), Options(methods=[FORECAST], asynchronous=["all"]))
    assert [m.name for m in gateway.methods] == [FORECAST]
    assert gateway.methods[0].asynchronous
    with pytest.raises(GeneratorError):
        build(from_proto([proto]), Options(methods=["Atmosphere.Watch"]))      # streaming


def test_array_sizes(proto):
    gateway = build(from_proto([proto]),
                    Options(array_size=8, array_sizes={f"{FORECAST}.response.points": 2}))
    sizes = {v.name: v.size for v in gateway.variables}
    assert sizes[f"{FORECAST}.request.altitudes"] == 8
    assert sizes[f"{FORECAST}.response.points.x"] == sizes[f"{FORECAST}.response.points.y"] == 2


@needs_runtime
def test_model_description(tmp_path, proto):
    from fmpy import read_model_description

    filename = generate(tmp_path, from_proto([proto]), asynchronous=[FORECAST])
    description = read_model_description(filename, validate=True)       # XSD and FMPy checks
    assert description.fmiVersion == "3.0"
    assert description.coSimulation.hasEventMode
    variables = {v.name: v for v in description.modelVariables}
    assert variables[f"{GET}.request"].type == "Clock"
    assert variables[f"{GET}.response"].causality == "output"
    assert variables[f"{GET}.response.layer"].declaredType.name == "demo.Layer"
    with zipfile.ZipFile(filename) as fmu:
        names = fmu.namelist()
        config = json.loads(fmu.read("resources/config.json"))
    assert any(n.startswith("binaries/") and "/Gateway." in n for n in names)
    assert config["instantiationToken"] == description.guid


# ---------------------------------------------------------------------------------------------------------------------
# Runtime
# ---------------------------------------------------------------------------------------------------------------------

@pytest.fixture
def gateway(tmp_path, server):
    from driver import Driver

    filename = generate(tmp_path, from_reflection(server), target=server, asynchronous=[FORECAST])
    driver = Driver(filename)
    yield driver
    driver.close()


@needs_runtime
def test_synchronous(gateway):
    gateway.set(f"{GET}.request.meters", 1000.0)
    assert gateway.get(f"{GET}.status") == -1
    assert gateway.event(GET) == [GET]                     # response in the event of the request
    temperature, pressure, density, layer = demo.isa(1000.0)
    assert gateway.get(f"{GET}.response.temperature") == pytest.approx(temperature)
    assert gateway.get(f"{GET}.response.pressure") == pytest.approx(pressure)
    assert gateway.get(f"{GET}.response.density") == pytest.approx(density)
    assert gateway.get(f"{GET}.response.layer") == layer
    assert gateway.get(f"{GET}.response.source.model") == "ISA 1976"
    assert gateway.get(f"{GET}.status") == 0
    assert gateway.get(f"{GET}.responses") == 1
    assert gateway.get(f"{GET}.pending") == 0

    # No request: no tick, the outputs keep their values.
    assert not gateway.step()
    assert gateway.event() == []
    gateway.set(f"{GET}.request.meters", 15000.0)
    gateway.set(f"{GET}.request.temperature_offset", 10.0)
    assert gateway.event(GET) == [GET]
    assert gateway.get(f"{GET}.response.temperature") == pytest.approx(demo.isa(15000.0, 10.0)[0])
    assert gateway.get(f"{GET}.response.layer") == demo.protos.STRATOSPHERE
    assert gateway.get(f"{GET}.response.source.request_id") > 1        # Int64 from the server counter


@needs_runtime
def test_error_status(gateway):
    gateway.set(f"{GET}.request.meters", 500.0)
    gateway.event(GET)
    temperature = gateway.get(f"{GET}.response.temperature")
    gateway.step()
    gateway.set(f"{GET}.request.meters", -1.0)
    assert gateway.event(GET) == [GET]                     # an error is a response
    assert gateway.get(f"{GET}.status") == grpc.StatusCode.INVALID_ARGUMENT.value[0]
    assert "negative altitude" in gateway.get(f"{GET}.message")
    assert gateway.get(f"{GET}.response.temperature") == temperature
    assert any(status == 1 and "negative altitude" in message for status, _, message in gateway.messages)


@needs_runtime
def test_asynchronous_queue(gateway):
    gateway.set(f"{FORECAST}.request.altitudes", [0.0, 5000.0, 15000.0, 0.0])
    gateway.set(f"{FORECAST}.request.altitudes.count", 3)
    gateway.set(f"{FORECAST}.request.delay_ms", 200)
    gateway.set(f"{FORECAST}.request.tag", b"\x01\x02\x03")
    for label in ("one", "two", "three"):                  # three requests in flight
        gateway.set(f"{FORECAST}.request.label", label)
        assert gateway.event(FORECAST) == []               # no response in the event of the request
        assert not gateway.step()
    assert gateway.get(f"{FORECAST}.pending") == 3

    labels = []
    for expected_pending in (2, 1, 0):                     # one response per event, in order of arrival
        gateway.wait(FORECAST)
        labels.append(gateway.get(f"{FORECAST}.response.label"))
        assert gateway.get(f"{FORECAST}.pending") == expected_pending
    assert sorted(labels) == ["ONE", "THREE", "TWO"]
    assert gateway.get(f"{FORECAST}.responses") == 3
    assert gateway.get(f"{FORECAST}.status") == 0

    expected = [demo.isa(h)[0] for h in (0.0, 5000.0, 15000.0)]
    assert gateway.get(f"{FORECAST}.response.temperatures.count") == 3
    assert gateway.get(f"{FORECAST}.response.temperatures")[:3] == pytest.approx(expected)
    assert gateway.get(f"{FORECAST}.response.temperatures")[3] == 0.0
    assert gateway.get(f"{FORECAST}.response.points.count") == 3
    assert gateway.get(f"{FORECAST}.response.points.x")[:3] == [0.0, 5000.0, 15000.0]
    assert gateway.get(f"{FORECAST}.response.points.y")[:3] == pytest.approx(expected)
    count = gateway.get(f"{FORECAST}.response.counters.count")
    counters = dict(zip(gateway.get(f"{FORECAST}.response.counters.key")[:count],
                        gateway.get(f"{FORECAST}.response.counters.value")[:count]))
    assert counters == {"altitudes": 3, "delay_ms": 200}
    assert gateway.get(f"{FORECAST}.response.tag") == b"\x03\x02\x01"
    assert gateway.get(f"{FORECAST}.response.complete") is True


@needs_runtime
def test_unreachable_server(tmp_path, proto):
    from driver import Driver

    filename = generate(tmp_path, from_proto([proto]), target="localhost:1", deadline=1.0)
    driver = Driver(filename)
    try:
        assert driver.event(GET) == [GET]
        assert driver.get(f"{GET}.status") in (grpc.StatusCode.UNAVAILABLE.value[0],
                                               grpc.StatusCode.DEADLINE_EXCEEDED.value[0])
    finally:
        driver.close()


@needs_runtime
def test_target_parameter(tmp_path, server, proto):
    from driver import Driver

    filename = generate(tmp_path, from_proto([proto]), target="localhost:1")
    driver = Driver(filename, parameters={"grpc.target": server})   # set before the channel opens
    try:
        driver.set(f"{GET}.request.meters", 0.0)
        assert driver.event(GET) == [GET]
        assert driver.get(f"{GET}.status") == 0
        assert driver.get(f"{GET}.response.pressure") == pytest.approx(101325.0)
    finally:
        driver.close()
