import os
import sys

import pytest

from fmu_grpc.fmu import runtimes

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
DEMO = os.path.join(ROOT, "demo")
sys.path.insert(0, DEMO)
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))

needs_runtime = pytest.mark.skipif(not runtimes(), reason="runtime not built (cmake --build build --target fmu_grpc)")


@pytest.fixture(scope="session")
def server():
    import server as demo_server

    grpc_server, port = demo_server.serve()
    yield f"localhost:{port}"
    grpc_server.stop(grace=None)


@pytest.fixture(scope="session")
def proto():
    return os.path.join(DEMO, "atmosphere.proto")
