"""Variables of a gateway FMU, from the descriptors of the services."""

import logging
from dataclasses import dataclass, field
from typing import Optional

from google.protobuf import descriptor_pool
from google.protobuf.descriptor import FieldDescriptor

from .descriptors import GeneratorError, sorted_files

logger = logging.getLogger("fmu_grpc")

TYPES = {
    FieldDescriptor.TYPE_DOUBLE: "Float64",
    FieldDescriptor.TYPE_FLOAT: "Float32",
    FieldDescriptor.TYPE_INT32: "Int32",
    FieldDescriptor.TYPE_SINT32: "Int32",
    FieldDescriptor.TYPE_SFIXED32: "Int32",
    FieldDescriptor.TYPE_INT64: "Int64",
    FieldDescriptor.TYPE_SINT64: "Int64",
    FieldDescriptor.TYPE_SFIXED64: "Int64",
    FieldDescriptor.TYPE_UINT32: "UInt32",
    FieldDescriptor.TYPE_FIXED32: "UInt32",
    FieldDescriptor.TYPE_UINT64: "UInt64",
    FieldDescriptor.TYPE_FIXED64: "UInt64",
    FieldDescriptor.TYPE_BOOL: "Boolean",
    FieldDescriptor.TYPE_STRING: "String",
    FieldDescriptor.TYPE_BYTES: "Binary",
    FieldDescriptor.TYPE_ENUM: "Enumeration",
}


@dataclass
class Variable:
    name: str
    type: str                        # Float64, ..., Enumeration, Clock
    causality: str                   # input, output, parameter
    variability: str = "discrete"    # discrete, fixed
    start: object = None             # scalar (arrays: same value for every element)
    size: int = 0                    # 0: scalar, else number of elements of the array
    declared_type: Optional[str] = None
    description: Optional[str] = None
    vr: int = 0


@dataclass
class Binding:
    variable: Variable
    path: list                       # field names from the message of the method
    count: Optional[Variable] = None  # request arrays: number of elements to send
    is_count: bool = False           # response: number of elements of the repeated field ending path
    capacity: int = 0


@dataclass
class Method:
    name: str                        # Service.Method
    path: str                        # /package.Service/Method
    input: str
    output: str
    asynchronous: bool
    request_clock: Variable = None
    response_clock: Variable = None
    status: Variable = None
    message: Variable = None
    responses: Variable = None
    pending: Variable = None
    asynchronous_parameter: Variable = None
    request: list = field(default_factory=list)
    response: list = field(default_factory=list)


@dataclass
class Gateway:
    descriptor_set: object
    variables: list = field(default_factory=list)
    methods: list = field(default_factory=list)
    enumerations: dict = field(default_factory=dict)   # full name -> [(item, value)]
    target: Variable = None
    deadline: Variable = None
    tls: Variable = None

    def add(self, variable):
        variable.vr = len(self.variables) + 1     # 0 is time
        self.variables.append(variable)
        return variable


@dataclass
class Options:
    target: str = "localhost:50051"
    deadline: float = 5.0
    tls: bool = False
    services: list = field(default_factory=list)       # names (short or full); empty: all
    methods: list = field(default_factory=list)        # Service.Method or package.Service.Method; empty: all
    asynchronous: list = field(default_factory=list)   # methods, or "all"
    array_size: int = 16
    array_sizes: dict = field(default_factory=dict)    # name of the variable of a repeated field -> size
    depth: int = 4                                      # maximum nesting of the messages


def _matches(names, *candidates):
    return any(c in names for c in candidates)


def build(descriptor_set, options: Options) -> Gateway:
    pool = descriptor_pool.DescriptorPool()
    for file_proto in sorted_files(descriptor_set):
        pool.Add(file_proto)

    gateway = Gateway(descriptor_set)
    gateway.target = gateway.add(Variable("grpc.target", "String", "parameter", "fixed", options.target,
                                          description="Address of the gRPC server (host:port)"))
    gateway.deadline = gateway.add(Variable("grpc.deadline", "Float64", "parameter", "fixed", options.deadline,
                                            description="Deadline of a call in seconds (0: none)"))
    gateway.tls = gateway.add(Variable("grpc.tls", "Boolean", "parameter", "fixed", options.tls,
                                       description="Secure channel (TLS, default roots)"))
    names = set(v.name for v in gateway.variables)
    selected = set()

    for file_proto in descriptor_set.file:
        for service_proto in file_proto.service:
            full = f"{file_proto.package}.{service_proto.name}" if file_proto.package else service_proto.name
            if full.startswith("grpc.reflection.") or full.startswith("grpc.health."):
                continue
            if options.services and not _matches(options.services, full, service_proto.name):
                continue
            service = pool.FindServiceByName(full)
            for method in service.methods:
                short = f"{service.name}.{method.name}"
                if options.methods and not _matches(options.methods, short, f"{full}.{method.name}"):
                    continue
                if method.client_streaming or method.server_streaming:
                    logger.warning("%s: streaming method skipped (unary methods only)", short)
                    continue
                selected.update({short, f"{full}.{method.name}"})
                asynchronous = "all" in options.asynchronous or _matches(options.asynchronous, short,
                                                                          f"{full}.{method.name}")
                _add_method(gateway, names, options, short, f"/{full}/{method.name}", method, asynchronous)

    for name in options.methods:
        if name not in selected:
            raise GeneratorError(f"no unary method {name}")
    for name in options.asynchronous:
        if name != "all" and name not in selected:
            raise GeneratorError(f"--async {name}: no such method")
    if not gateway.methods:
        raise GeneratorError("no unary method to expose")
    return gateway


def _add_method(gateway, names, options, name, path, method, asynchronous):
    m = Method(name, path, method.input_type.full_name, method.output_type.full_name, asynchronous)

    def add(variable):
        if variable.name in names:
            raise GeneratorError(f"two variables named {variable.name}")
        names.add(variable.name)
        return gateway.add(variable)

    m.request_clock = add(Variable(f"{name}.request", "Clock", "input",
                                   description=f"Sends a request to {path}"))
    m.response_clock = add(Variable(f"{name}.response", "Clock", "output",
                                    description="A response (or an error) was delivered"))
    m.asynchronous_parameter = add(Variable(f"{name}.asynchronous", "Boolean", "parameter", "fixed", asynchronous,
                                            description="Asynchronous calls (responses at later events)"))
    m.request = _fields(gateway, add, options, f"{name}.request", method.input_type, "input")
    m.response = _fields(gateway, add, options, f"{name}.response", method.output_type, "output")
    m.status = add(Variable(f"{name}.status", "Int32", "output", start=-1,
                            description="gRPC status code of the last response (-1: none yet)"))
    m.message = add(Variable(f"{name}.message", "String", "output", start="",
                             description="Error message of the last response"))
    m.responses = add(Variable(f"{name}.responses", "UInt64", "output", start=0,
                               description="Number of responses delivered"))
    m.pending = add(Variable(f"{name}.pending", "UInt32", "output", start=0,
                             description="Requests sent and not delivered yet"))
    gateway.methods.append(m)


def _start(field_descriptor, type_name):
    if type_name == "Enumeration":
        return field_descriptor.enum_type.values[0].number if field_descriptor.is_repeated \
            else field_descriptor.default_value
    if field_descriptor.is_repeated:
        return {"String": "", "Binary": b"", "Boolean": False}.get(type_name, 0)
    return field_descriptor.default_value


def _enumeration(gateway, enum_type):
    if enum_type.full_name not in gateway.enumerations:
        items, values = [], set()
        for value in enum_type.values:
            if value.number not in values:      # aliases share a value: unique values in FMI
                items.append((value.name, value.number))
                values.add(value.number)
        gateway.enumerations[enum_type.full_name] = items
    return enum_type.full_name


def _fields(gateway, add, options, prefix, message, causality):
    """Variables and bindings of the fields of a message (flattened)."""
    bindings = []

    def walk(message, path, depth, repeated):
        # repeated: (path of the repeated field, its size, its count variable) of the enclosing repeated message
        for f in message.fields:
            names = path + [f.name]
            label = ".".join(names)
            if f.is_repeated and repeated:
                logger.warning("%s.%s: repeated field inside a repeated field skipped", prefix, label)
                continue
            current = repeated
            if f.is_repeated:
                size = options.array_sizes.get(f"{prefix}.{label}", options.array_size)
                count = add(Variable(f"{prefix}.{label}.count", "UInt32", causality, start=0,
                                     description=f"Number of elements of {label} (at most {size})"))
                current = (names, size, count)
                if causality == "output":
                    bindings.append(Binding(count, names, is_count=True, capacity=size))
            if f.type == FieldDescriptor.TYPE_MESSAGE:
                if depth >= options.depth:
                    logger.warning("%s.%s: nesting deeper than %d skipped", prefix, label, options.depth)
                    continue
                walk(f.message_type, names, depth + 1, current)
                continue
            if f.type == FieldDescriptor.TYPE_GROUP:
                logger.warning("%s.%s: group skipped", prefix, label)
                continue
            type_name = TYPES[f.type]
            variable = Variable(f"{prefix}.{label}", type_name, causality, start=_start(f, type_name),
                                size=current[1] if current else 0)
            if type_name == "Enumeration":
                variable.declared_type = _enumeration(gateway, f.enum_type)
            add(variable)
            bindings.append(Binding(variable, names, count=current[2] if current and causality == "input" else None))

    walk(message, [], 0, None)
    return bindings
