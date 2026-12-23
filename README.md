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

## Limits of the prototype

- Unary methods only (streaming methods are skipped with a warning).
- Insecure channel, or TLS with the default roots; no metadata, no authentication.
- `repeated` inside a `repeated` field skipped; FMI 2.0 not supported.
- Linux prepared in CMake (version script) but not tested; Windows not done yet.

## Licenses

The FMI 3.0 headers (`include/fmi3`) are under the BSD 2-Clause license of the Modelica Association
(`include/fmi3/LICENSE.txt`). gRPC, protobuf, abseil, BoringSSL, c-ares, re2 and zlib are linked into the runtime
under their own licenses. The license of fmu-grpc itself is not chosen yet.
