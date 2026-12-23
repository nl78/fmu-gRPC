"""Writing of a gateway FMU: modelDescription.xml, resources/config.json and the runtime."""

import base64
import datetime
import json
import os
import re
import uuid
import xml.etree.ElementTree as ET
import zipfile
from pathlib import Path

from .descriptors import GeneratorError
from .model import Gateway

try:
    from ._version import version as __version__
except ImportError:      # source tree without build
    __version__ = "0.0"

BINARIES = Path(__file__).parent / "binaries"
EXTENSIONS = {"darwin": ".dylib", "linux": ".so", "windows": ".dll"}


def model_identifier(name):
    identifier = re.sub(r"\W", "_", name)
    if not identifier or identifier[0].isdigit():
        identifier = "_" + identifier
    return identifier


def runtimes():
    """{platform tuple: runtime library} of the package."""
    found = {}
    if BINARIES.is_dir():
        for platform in sorted(BINARIES.iterdir()):
            library = platform / ("fmu_grpc" + EXTENSIONS.get(platform.name.split("-")[-1], ""))
            if library.is_file():
                found[platform.name] = library
    return found


def _text(value, type_name):
    if type_name == "Boolean":
        return "true" if value else "false"
    if type_name in ("Float32", "Float64"):
        return repr(float(value))
    return str(int(value))


def _xml_variable(parent, v):
    element = ET.SubElement(parent, v.type, name=v.name, valueReference=str(v.vr), causality=v.causality,
                            variability=v.variability)
    if v.description:
        element.set("description", v.description)
    if v.type == "Clock":
        element.set("intervalVariability", "triggered")
        return
    if v.declared_type:
        element.set("declaredType", v.declared_type)
    if v.causality == "output":
        element.set("initial", "exact")
    if v.size:
        ET.SubElement(element, "Dimension", start=str(v.size))
    count = v.size or 1
    if v.type == "String":
        for _ in range(count):
            ET.SubElement(element, "Start", value=v.start)
    elif v.type == "Binary":
        for _ in range(count):
            ET.SubElement(element, "Start", value=bytes(v.start).hex())
    else:
        element.set("start", " ".join([_text(v.start, v.type)] * count))


def model_description(gateway: Gateway, model_name, identifier, token, description=None):
    root = ET.Element("fmiModelDescription", fmiVersion="3.0", modelName=model_name, instantiationToken=token,
                      generationTool=f"fmu-grpc {__version__}",
                      generationDateAndTime=datetime.datetime.now(datetime.timezone.utc).strftime(
                          "%Y-%m-%dT%H:%M:%SZ"),
                      variableNamingConvention="flat")
    root.set("description", description or "Gateway to the gRPC methods " +
             ", ".join(m.name for m in gateway.methods))
    ET.SubElement(root, "CoSimulation", modelIdentifier=identifier, canHandleVariableCommunicationStepSize="true",
                  hasEventMode="true", canGetAndSetFMUState="false", canSerializeFMUState="false")
    if gateway.enumerations:
        types = ET.SubElement(root, "TypeDefinitions")
        for name, items in gateway.enumerations.items():
            enumeration = ET.SubElement(types, "EnumerationType", name=name)
            for item, value in items:
                ET.SubElement(enumeration, "Item", name=item, value=str(value))
    categories = ET.SubElement(root, "LogCategories")
    for name, text in (("logEvents", "Requests, responses and channel"),
                       ("logStatusWarning", "Errors of the calls"),
                       ("logStatusError", "Errors of the FMU")):
        ET.SubElement(categories, "Category", name=name, description=text)

    variables = ET.SubElement(root, "ModelVariables")
    ET.SubElement(variables, "Float64", name="time", valueReference="0", causality="independent",
                  variability="continuous", description="Simulation time")
    for v in gateway.variables:
        _xml_variable(variables, v)

    # The outputs of a method depend on its request fields (synchronous call in the event of the request).
    structure = ET.SubElement(root, "ModelStructure")
    for m in gateway.methods:
        inputs = " ".join(str(b.variable.vr) for b in m.request if b.variable.type != "Clock")
        inputs = " ".join(filter(None, [inputs] + [str(b.count.vr) for b in m.request if b.count]))
        inputs = " ".join(sorted(set(inputs.split()), key=int))
        outputs = [b.variable for b in m.response] + [m.status, m.message, m.responses, m.pending]
        ET.SubElement(structure, "Output", valueReference=str(m.response_clock.vr))
        for v in sorted(outputs, key=lambda v: v.vr):
            ET.SubElement(structure, "Output", valueReference=str(v.vr), dependencies=inputs)
    ET.indent(root, "  ")
    return ET.tostring(root, encoding="unicode", xml_declaration=True) + "\n"


def _start_json(v):
    if v.type == "Binary":
        return bytes(v.start).hex()
    if v.type in ("Int64", "UInt64", "Enumeration"):
        return str(int(v.start))      # exact in JSON
    return v.start


def config(gateway: Gateway, token):
    def binding(b):
        item = {"vr": b.variable.vr, "path": b.path}
        if b.count:
            item["count"] = b.count.vr
        if b.is_count:
            item.update(isCount=True, capacity=b.capacity)
        return item

    variables = []
    for v in gateway.variables:
        item = {"vr": v.vr, "type": v.type, "causality": v.causality}
        if v.size:
            item["size"] = v.size
        if v.type != "Clock":
            item["start"] = _start_json(v)
        variables.append(item)
    return {
        "instantiationToken": token,
        "descriptorSet": base64.b64encode(gateway.descriptor_set.SerializeToString()).decode("ascii"),
        "parameters": {"target": gateway.target.vr, "deadline": gateway.deadline.vr, "tls": gateway.tls.vr},
        "variables": variables,
        "methods": [{
            "name": m.name, "path": m.path, "input": m.input, "output": m.output,
            "requestClock": m.request_clock.vr, "responseClock": m.response_clock.vr, "status": m.status.vr,
            "message": m.message.vr, "responses": m.responses.vr, "pending": m.pending.vr,
            "asynchronous": m.asynchronous_parameter.vr,
            "request": [binding(b) for b in m.request], "response": [binding(b) for b in m.response],
        } for m in gateway.methods],
    }


def write(gateway: Gateway, filename, model_name=None, identifier=None, description=None):
    filename = Path(filename)
    model_name = model_name or filename.stem
    identifier = identifier or model_identifier(filename.stem)
    libraries = runtimes()
    if not libraries:
        raise GeneratorError(f"no runtime in {BINARIES}: build it with CMake first (see README)")
    token = "{" + str(uuid.uuid4()) + "}"
    with zipfile.ZipFile(filename, "w", zipfile.ZIP_DEFLATED) as fmu:
        fmu.writestr("modelDescription.xml", model_description(gateway, model_name, identifier, token, description))
        fmu.writestr("resources/config.json", json.dumps(config(gateway, token), indent=1))
        for platform, library in libraries.items():
            info = zipfile.ZipInfo(f"binaries/{platform}/{identifier}{library.suffix}",
                                   date_time=datetime.datetime.now().timetuple()[:6])
            info.external_attr = 0o755 << 16
            info.compress_type = zipfile.ZIP_DEFLATED
            fmu.writestr(info, library.read_bytes())
    return filename


def describe(gateway: Gateway):
    """Text description of the interface (fmu-grpc list)."""
    lines = []
    for v in gateway.variables[:3]:
        lines.append(f"{v.vr:5}  {v.type:11} {v.causality:9} {v.name} = {v.start!r}")
    for m in gateway.methods:
        lines.append("")
        lines.append(f"{m.name}  {m.path}  ({'asynchronous' if m.asynchronous else 'synchronous'})")
        first, last = m.request_clock.vr, m.pending.vr
        for v in gateway.variables[first - 1:last]:
            shape = f"[{v.size}]" if v.size else ""
            kind = v.declared_type or v.type
            lines.append(f"{v.vr:5}  {kind + shape:11} {v.causality:9} {v.name}")
    return "\n".join(lines)
