"""Demo gRPC server of fmu-grpc (demo/atmosphere.proto), with the reflection service.

    python demo/server.py [--port 50051]
"""

import argparse
import itertools
import math
import os
import sys
import time
from concurrent import futures

import grpc
from grpc_reflection.v1alpha import reflection

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
protos, services = grpc.protos_and_services("atmosphere.proto")

G = 9.80665          # m/s2
R = 287.05287        # J/(kg K)
T0, P0 = 288.15, 101325.0
L = 0.0065           # K/m
H_TROPOPAUSE = 11000.0
T_TROPOPAUSE = T0 - L * H_TROPOPAUSE
P_TROPOPAUSE = P0 * (T_TROPOPAUSE / T0) ** (G / (L * R))


def isa(meters, temperature_offset=0.0):
    """(temperature K, pressure Pa, density kg/m3, layer) of the ISA atmosphere up to 20 km."""
    if meters <= H_TROPOPAUSE:
        standard = T0 - L * meters
        pressure = P0 * (standard / T0) ** (G / (L * R))
        layer = protos.TROPOSPHERE
    else:
        standard = T_TROPOPAUSE
        pressure = P_TROPOPAUSE * math.exp(-G / (R * T_TROPOPAUSE) * (meters - H_TROPOPAUSE))
        layer = protos.STRATOSPHERE
    temperature = standard + temperature_offset
    return temperature, pressure, pressure / (R * temperature), layer


class Atmosphere(services.AtmosphereServicer):
    def __init__(self):
        self.requests = itertools.count(1)

    def GetConditions(self, request, context):
        if request.meters < 0:
            context.abort(grpc.StatusCode.INVALID_ARGUMENT, f"negative altitude {request.meters}")
        temperature, pressure, density, layer = isa(request.meters, request.temperature_offset)
        return protos.Conditions(temperature=temperature, pressure=pressure, density=density, layer=layer,
                                 source=protos.Source(model="ISA 1976", request_id=next(self.requests)))

    def Forecast(self, request, context):
        time.sleep(request.delay_ms / 1000.0)
        temperatures = [isa(h)[0] for h in request.altitudes]
        return protos.ForecastReply(
            temperatures=temperatures,
            points=[protos.Point(x=h, y=t) for h, t in zip(request.altitudes, temperatures)],
            counters={"altitudes": len(request.altitudes), "delay_ms": request.delay_ms},
            label=request.label.upper(), tag=bytes(reversed(request.tag)), complete=True)

    def Watch(self, request, context):
        for _ in range(3):
            yield self.GetConditions(request, context)


def serve(port=0, workers=8):
    """Started server and its port (0: any free port)."""
    server = grpc.server(futures.ThreadPoolExecutor(max_workers=workers))
    services.add_AtmosphereServicer_to_server(Atmosphere(), server)
    names = (protos.DESCRIPTOR.services_by_name["Atmosphere"].full_name, reflection.SERVICE_NAME)
    reflection.enable_server_reflection(names, server)
    port = server.add_insecure_port(f"localhost:{port}")
    server.start()
    return server, port


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--port", type=int, default=50051)
    args = parser.parse_args()
    server, port = serve(args.port)
    print(f"demo.Atmosphere listening on localhost:{port}")
    server.wait_for_termination()


if __name__ == "__main__":
    main()
