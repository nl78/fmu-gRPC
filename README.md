# fmu-grpc

Generator of **FMI 3.0 Co-Simulation FMUs acting as gateways to an existing gRPC server**. The variables of a
generated FMU expose the unary methods of the server: the importer sets the fields of a request, activates a clock,
and reads the fields of the response when the response clock ticks.

- One generic runtime (`runtime/`, C for the FMI API + C++ for protobuf and gRPC, gRPC statically linked) shared by
  every generated FMU; the services, messages and variables come from `resources/config.json` at run time
  (dynamic messages, no generated code, no compiler needed to generate an FMU).
- The Python package `fmu_grpc` reads the services from `.proto` files or from the reflection of a live server and
  writes `modelDescription.xml`, `resources/config.json` and a copy of the runtime into the FMU.

Status: prototype, built and tested on macOS arm64 (`aarch64-darwin`).

## Build the runtime

gRPC (tag `v1.86.1`, option `FMU_GRPC_GRPC_TAG`) and its dependencies are fetched and built from source by CMake;
the first build takes a while.

```
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build --target fmu_grpc -j
```

The library lands in `fmu_grpc/binaries/<platform>/fmu_grpc.<ext>`; only the `fmi3*` functions are exported.

## Install the generator

```
python -m venv .venv
.venv/bin/pip install -e ".[test]"
```

## Usage

```
fmu-grpc list  --proto demo/atmosphere.proto
fmu-grpc build --proto demo/atmosphere.proto --async Atmosphere.Forecast -o Atmosphere.fmu
fmu-grpc build --reflection localhost:50051 -o Atmosphere.fmu
```

| Option | Meaning |
|---|---|
| `--proto FILE... [-I DIR]` | services from `.proto` files (compiled by `grpc_tools`) |
| `--reflection HOST:PORT` | services from the reflection service of a live server |
| `--target HOST:PORT` | start value of `grpc.target` (default: the reflection server, else `localhost:50051`) |
| `--deadline S`, `--tls` | start values of `grpc.deadline` (default 5 s, 0: none) and `grpc.tls` |
| `--service NAME`, `--method SERVICE.METHOD` | expose only some services or methods |
| `--async SERVICE.METHOD` / `--async all` | asynchronous methods |
| `--array-size N`, `--array-size NAME=N` | size of the arrays of the repeated fields (default 16) |
| `--depth N` | maximum nesting of the messages (default 4) |

## Demo: a container simulated by FMPy

Full description, figures and results: [demo/README.md](demo/README.md).

`demo/run_demo.py` assembles a gateway with the FMU `Flight` (`demo/flight`, built by CMake with the target
`flight`) in a container of the FMU Manipulation Toolbox (`demo/container.json`) and simulates it with FMPy:

```
Flight.fmu ──altitude──────────────▶ Atmosphere.GetConditions.request.meters
           ──tick (1 s)────────────▶ Atmosphere.GetConditions.request        (synchronous)
           ──profile[4], count─────▶ Atmosphere.Forecast.request.altitudes
           ──forecast_tick (20 s)──▶ Atmosphere.Forecast.request             (asynchronous, 300 ms)
```

The container handles the Event Mode and the clocks of the embedded FMUs: FMPy only steps it. `Flight` climbs at
50 m/s and paces the simulation at 20 simulated seconds per second (`realtime_factor`), so that the forecasts,
answered by the server after 300 ms of wall clock, come back about 6 simulated seconds after their request.

```
cmake --build build --target fmu_grpc flight -j
.venv/bin/pip install -e ".[demo]"
.venv/bin/python demo/run_demo.py --stop-time 300 [--plot]
```

The script starts the demo server (`demo/server.py`, ISA atmosphere and slow forecast, reflection enabled),
generates `Atmosphere.fmu` from the reflection, builds `Climb.fmu` with `fmucontainer`, simulates it and writes
`tmp/demo/climb.csv`:

```
   time  altitude    T (K)    p (Pa)  calls  forecasts  pending
   20.0      1000   281.65     89875     20          0        1
   26.2      1310   279.70     86652     26          1        0
```

The demo server alone: `.venv/bin/python demo/server.py --port 50051`.

## Interface of a generated FMU

Per unary method `<m>` = `<Service>.<Method>`:

| Variable | Kind | Meaning |
|---|---|---|
| `<m>.request` | input Clock (triggered) | sends a request with the current values of the request fields |
| `<m>.response` | output Clock (triggered) | a response (or an error) was delivered |
| `<m>.request.<field>` | discrete inputs | fields of the request |
| `<m>.response.<field>` | discrete outputs | fields of the last response (they keep their values between responses) |
| `<m>.status` | Int32 output | gRPC status code of the last response (-1: none yet, 0: OK) |
| `<m>.message` | String output | error message of the last response |
| `<m>.responses` | UInt64 output | number of responses delivered |
| `<m>.pending` | UInt32 output | requests sent and not delivered yet |
| `<m>.asynchronous` | Boolean parameter | mode of the method |

Parameters: `grpc.target`, `grpc.deadline`, `grpc.tls` (fixed: set them before `fmi3ExitInitializationMode`, which
opens the channel).

Mapping of the fields: `double` → Float64, `float` → Float32, `(s)int32/sfixed32` → Int32,
`(s)int64/sfixed64` → Int64, `uint32/fixed32` → UInt32, `uint64/fixed64` → UInt64, `bool` → Boolean,
`string` → String, `bytes` → Binary, `enum` → Enumeration (declared type named after the protobuf enum). Nested
messages are flattened (`<m>.response.source.model`). A `repeated` field becomes an array of fixed size with a
count variable `<path>.count` (number of elements to send, or received and kept); a `repeated` message gives one
array per sub-field with a shared count, a `map<k, v>` the arrays `key` and `value`. In a request, a singular field
is set only when it differs from its default value (`oneof`: the last member set wins).

### Semantics

The importer must use Event Mode (`eventModeUsed = true`).

- **Synchronous** method: activate `<m>.request` with `fmi3SetClock` in Event Mode; the call is made at the first of
  `fmi3UpdateDiscreteStates`, `fmi3GetClock` or `fmi3EnterStepMode` and blocks until the response or the deadline;
  `<m>.response` ticks in the same event. Deterministic, the simulation waits for the server.
- **Asynchronous** method: the request is sent without waiting; every request is sent even if others are in flight.
  When a response has arrived, `fmi3DoStep` returns `eventHandlingNeeded = true` and `fmi3EnterEventMode` delivers
  one response per method, in the order of arrival. The simulation never waits, but the time of the responses
  depends on the wall clock: not reproducible.
- An error (unreachable server, deadline, status of the server) is delivered like a response: `<m>.status` and
  `<m>.message` are set, the response fields keep their values, a warning is logged.
- An output clock (`<m>.response`) is reported active by the first `fmi3GetClock` of its activation only, as the
  importers iterate the Event Mode while a clock is active (FMU Manipulation Toolbox container).
- `canGetAndSetFMUState = false`: a request sent cannot be taken back.

## Tests

```
.venv/bin/python -m pytest
```

The tests start the demo server, generate FMUs from the `.proto` file and from the reflection, validate them
(XSD of FMPy) and drive them through the low-level FMI 3.0 API of FMPy (Event Mode, clocks): synchronous calls,
error status, asynchronous queue, arrays, map, binary, unreachable server, `grpc.target` parameter; and the demo
container (skipped without the toolbox or `Flight`).

## Limitations

fmu-grpc is a prototype. The limits below are known; most of them are choices of the prototype, not of the design.

### Platforms and distribution

- Only `aarch64-darwin` (macOS arm64) is built and tested. CMake prepares Linux (version script, static libstdc++)
  but it is not tested. Windows is not supported yet: there is no export file for the DLL, and the demo FMU `Flight`
  uses POSIX timers.
- A generated FMU only carries the runtimes found in `fmu_grpc/binaries/` of the generator. To get a multi-platform
  FMU, build the runtime on each platform and gather the libraries there first. There is no cross-compilation and no
  wheel with the binaries.
- The runtime is about 16 MB per platform, because gRPC, protobuf, abseil and BoringSSL are linked statically. The
  first build compiles gRPC from source (tag `v1.86.1`).
- The generator needs Python with `grpcio-tools` and `grpcio-reflection`. The generated FMU needs neither Python nor
  gRPC on the target machine.

### FMI

- FMI 3.0 Co-Simulation only. There is no FMI 2.0, no Model Exchange and no Scheduled Execution.
- The importer must use Event Mode (`eventModeUsed = true`). Otherwise the clocks stay inactive, no request is ever
  sent, and the FMU only logs a warning at instantiation. There is no clock-less fallback, such as a request counter.
- The importer has to activate the input clocks `<m>.request` itself, and to read the output clocks `<m>.response`
  only once per activation. An FMU container of the FMU Manipulation Toolbox cannot expose clocks: in a container,
  another embedded FMU must drive the requests (see the demo).
- `canGetAndSetFMUState = false`: no rollback and no rejected step. Importers that need to save and restore the
  state, for example for variable steps with rejection or for optimization loops, cannot use the FMU.
- The variables of the fields have no description, no unit and no min/max: the descriptors carry no comments.
  Variable names are flat (`<Service>.<Method>.request.<field path>`) and cannot be renamed by the generator, but
  `fmutool` can rename them afterwards.

### Protobuf mapping

- Unary methods only. Server-streaming, client-streaming and bidirectional methods are skipped with a warning.
- A `repeated` field becomes an array of a size fixed at generation (`--array-size`, default 16). Larger responses
  are **truncated without warning**; only `<path>.count` shows the number of elements kept. In a request, `count` is
  clipped to the size of the array.
- A `repeated` field inside a `repeated` field (for example a list of lists, or a map of messages with repeated
  fields) is skipped. Messages nested deeper than `--depth` (default 4) are cut, which includes recursive messages
  such as `google.protobuf.Struct`. Groups (proto2) are skipped.
- Field presence is lost:
  - In a request, a singular field is sent only when it differs from its default value, so an explicit zero, an
    empty string or a member of a `oneof` set to its default value cannot be sent.
  - In a response, an unset field reads as its default value, and nothing tells which member of a `oneof` is set.
- Well-known types are flattened like any message: `Timestamp` becomes `seconds` and `nanos`, `Any` becomes
  `type_url` and `value` (bytes), and the wrappers become `value`. There is no conversion to simulation time or
  physical units.
- The interface is frozen at generation. If the server changes its `.proto`, the FMU must be regenerated: nothing
  checks at run time that the server still matches the descriptors in the FMU.

### gRPC connection

- One channel per instance. Its address is the parameter `grpc.target`, which is fixed: it cannot change during the
  simulation. The channel is lazy, so an unreachable server only shows up at the first call, as status 14
  (`UNAVAILABLE`) or 4 (`DEADLINE_EXCEEDED`).
- The channel is either insecure or TLS with the default root certificates. There is no custom CA, no client
  certificate, no call metadata (headers, tokens), no authentication, no compression setting, and no retry or
  keep-alive policy.
- One deadline for all methods (`grpc.deadline`, default 5 s); there is none per method.
- The simulation time is not sent to the server: the server does not know when, in simulated time, a request is
  made.

### Call semantics

- Synchronous calls block the step for the whole round trip (network and server time). They are deterministic, but
  they slow the simulation down, up to `grpc.deadline` per call.
- Asynchronous calls are not reproducible: when a response arrives depends on the wall clock and on the load of the
  machine. Responses are delivered only at communication points, one per method and per event (no early return),
  so the simulated delay depends on the step size. The queue of responses is unbounded, and a request cannot be
  cancelled; the calls still in flight are cancelled by `fmi3Terminate` and `fmi3FreeInstance`.
- An error of a call (server status, deadline, unreachable server) never stops the simulation. It is delivered as a
  response with `<m>.status` and `<m>.message` set and a warning in the log. There is no option to fail on error.
- Request fields are sampled when the request is sent, from the inputs as the importer set them. With an importer
  that updates linked inputs only at the start of a step, a request may use values of the previous communication
  point.

### Validation

- Tested on macOS arm64 with the low-level FMI 3.0 API of FMPy (`tests/`) and in a container of the FMU
  Manipulation Toolbox simulated by FMPy (`demo/`). It has not been tested with other importers (Simulink, Dymola,
  Silver, fmusim...).
- The demo uses the toolbox 2.1 from PyPI, whose container `modelDescription.xml` does not pass the XSD with array
  ports (see [demo/README.md](demo/README.md#notes)). This is fixed on the toolbox branch `integration`, for 2.1.1.

## Licenses

The FMI 3.0 headers (`include/fmi3`) are under the BSD 2-Clause license of the Modelica Association
(`include/fmi3/LICENSE.txt`). gRPC, protobuf, abseil, BoringSSL, c-ares, re2 and zlib are linked into the runtime
under their own licenses. The license of fmu-grpc itself is not chosen yet.
