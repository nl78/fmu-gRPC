"""Minimal FMI 3.0 Co-Simulation importer with Event Mode and clocks, on the low-level API of FMPy."""

import time

from fmpy import extract, read_model_description
from fmpy.fmi3 import FMU3Slave


class Driver:
    def __init__(self, filename, parameters=None):
        self.description = read_model_description(filename, validate=True)
        self.variables = {v.name: v for v in self.description.modelVariables}
        self.messages = []
        self.fmu = FMU3Slave(guid=self.description.guid, unzipDirectory=extract(filename),
                             modelIdentifier=self.description.coSimulation.modelIdentifier, instanceName="gateway")
        self.fmu.instantiate(eventModeUsed=True, logMessage=self._log)
        for name, value in (parameters or {}).items():
            self.set(name, value)
        self.fmu.enterInitializationMode(startTime=0.0)
        self.fmu.exitInitializationMode()      # Event Mode
        self.time = 0.0
        self.output_clocks = [v for v in self.description.modelVariables
                              if v.type == "Clock" and v.causality == "output"]

    def _log(self, environment, status, category, message):
        self.messages.append((status, category.decode(), message.decode()))

    def _size(self, v):
        size = 1
        for dimension in v.dimensions:
            size *= int(dimension.start)
        return size

    def get(self, name):
        v = self.variables[name]
        n = self._size(v)
        getter = {"Float32": self.fmu.getFloat32, "Float64": self.fmu.getFloat64, "Int32": self.fmu.getInt32,
                  "Int64": self.fmu.getInt64, "UInt32": self.fmu.getUInt32, "UInt64": self.fmu.getUInt64,
                  "Boolean": self.fmu.getBoolean, "String": self.fmu.getString, "Binary": self.fmu.getBinary,
                  "Enumeration": self.fmu.getInt64}[v.type]
        values = list(getter([v.valueReference], n))
        return values if v.dimensions else values[0]

    def set(self, name, value):
        v = self.variables[name]
        values = list(value) if v.dimensions else [value]
        setter = {"Float32": self.fmu.setFloat32, "Float64": self.fmu.setFloat64, "Int32": self.fmu.setInt32,
                  "Int64": self.fmu.setInt64, "UInt32": self.fmu.setUInt32, "UInt64": self.fmu.setUInt64,
                  "Boolean": self.fmu.setBoolean, "String": self.fmu.setString, "Binary": self.fmu.setBinary,
                  "Enumeration": self.fmu.setInt64}[v.type]
        setter([v.valueReference], values)

    def event(self, *requests):
        """In Event Mode: activates the request clocks of the methods; returns the methods whose response ticked."""
        if requests:
            self.fmu.setClock([self.variables[f"{m}.request"].valueReference for m in requests], [True] * len(requests))
        self.fmu.updateDiscreteStates()
        ticks = self.fmu.getClock([v.valueReference for v in self.output_clocks])
        return [v.name[:-len(".response")] for v, tick in zip(self.output_clocks, ticks) if tick]

    def step(self, h=0.01):
        """Step Mode for one step, back to Event Mode; True if the FMU asked for an event."""
        self.fmu.enterStepMode()
        needed, _, _, _ = self.fmu.doStep(self.time, h)
        self.time += h
        self.fmu.enterEventMode()
        return needed

    def wait(self, method, timeout=5.0, h=0.01):
        """Steps (in wall time) until the response of an asynchronous method ticks; number of steps."""
        steps, deadline = 0, time.monotonic() + timeout
        while time.monotonic() < deadline:
            needed = self.step(h)
            steps += 1
            ticks = self.event()
            if method in ticks:
                assert needed
                return steps
            time.sleep(h)
        raise TimeoutError(f"no response of {method}")

    def close(self):
        self.fmu.enterStepMode()
        self.fmu.terminate()
        self.fmu.freeInstance()
