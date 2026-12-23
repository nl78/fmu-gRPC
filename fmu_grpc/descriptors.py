"""Descriptors of the services: from .proto files (grpc_tools) or from the reflection of a live server."""

import importlib.resources
import os
import tempfile

from google.protobuf import descriptor_pb2


class GeneratorError(Exception):
    pass


def from_proto(files, include_dirs=()):
    """FileDescriptorSet (with the imports) of .proto files, compiled by the protoc of grpc_tools."""
    from grpc_tools import protoc

    includes = list(include_dirs) or sorted({os.path.dirname(os.path.abspath(f)) for f in files})
    well_known = str(importlib.resources.files("grpc_tools") / "_proto")
    with tempfile.TemporaryDirectory() as tmp:
        output = os.path.join(tmp, "descriptors.pb")
        args = ["protoc", f"--descriptor_set_out={output}", "--include_imports"]
        args += [f"-I{d}" for d in includes] + [f"-I{well_known}"]
        args += [os.path.abspath(f) for f in files]
        if protoc.main(args) != 0:
            raise GeneratorError(f"protoc failed on {' '.join(files)}")
        with open(output, "rb") as file:
            descriptor_set = descriptor_pb2.FileDescriptorSet.FromString(file.read())
    return descriptor_set


def from_reflection(target, tls=False, timeout=10.0):
    """FileDescriptorSet of the services of a live server, from its reflection service."""
    import grpc
    from grpc_reflection.v1alpha.proto_reflection_descriptor_database import ProtoReflectionDescriptorDatabase

    channel = grpc.secure_channel(target, grpc.ssl_channel_credentials()) if tls else grpc.insecure_channel(target)
    try:
        grpc.channel_ready_future(channel).result(timeout=timeout)
    except grpc.FutureTimeoutError:
        raise GeneratorError(f"no server at {target}") from None
    try:
        database = ProtoReflectionDescriptorDatabase(channel)
        files = {}

        def add(file_proto):
            if file_proto.name in files:
                return
            for dependency in file_proto.dependency:
                add(database.FindFileByName(dependency))
            files[file_proto.name] = file_proto      # after its dependencies

        services = [s for s in database.get_services() if not s.startswith("grpc.reflection.")]
        for service in services:
            add(database.FindFileContainingSymbol(service))
    except grpc.RpcError as e:
        raise GeneratorError(f"reflection of {target} failed: {e.details()}") from None
    finally:
        channel.close()
    return descriptor_pb2.FileDescriptorSet(file=list(files.values()))


def sorted_files(descriptor_set):
    """Files of a FileDescriptorSet, each one after its dependencies."""
    by_name = {f.name: f for f in descriptor_set.file}
    done, ordered = set(), []

    def visit(name):
        if name in done or name not in by_name:
            return
        done.add(name)
        for dependency in by_name[name].dependency:
            visit(dependency)
        ordered.append(by_name[name])

    for name in by_name:
        visit(name)
    return ordered
