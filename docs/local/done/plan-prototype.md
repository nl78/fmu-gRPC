# Plan: prototype of fmu-grpc

A generated FMU is a **gateway to an existing gRPC server**: its variables expose the unary methods of the server
and let the importer send requests and read the responses.

## Decisions (agreed with the user)

| Topic | Decision |
|---|---|
| Runtime | C (FMI 3.0 API, value store, clocks) + C++ (protobuf, gRPC), gRPC C++ **statically** linked |
| gRPC build | CMake `FetchContent`, tag pinned (`FMU_GRPC_GRPC_TAG`, v1.86.1), only the needed submodules |
| Binary | **One generic runtime**: services, messages and variables come from `resources/config.json` at run time (dynamic messages, `grpc::GenericStub`); no compiler needed to generate an FMU |
| FMI | **FMI 3.0 Co-Simulation** with Event Mode (`hasEventMode="true"`) |
| Interface | `.proto` files (compiled by `grpc_tools`) **or** server reflection of a live server |
| Generator | Python package `fmu_grpc`, CLI `fmu-grpc` (like fmu-bus, fmu_xcp) |
| Calls | Unary, **synchronous** and **asynchronous** (per method, choice at generation, parameter of the FMU) |
| Trigger | **FMI 3.0 clocks**: triggered input clock `<m>.request`, triggered output clock `<m>.response` |
| Fields | **Discrete, not clocked** inputs/outputs: a request field is sampled when the request clock ticks, a response field holds its last value |
| Async overlap | **Queue**: every request is sent; responses are delivered in their order of arrival, one per event |
| repeated / map | **FMI 3.0 arrays** of a maximum size fixed at generation, with a count variable |

## Interface of a generated FMU

Per unary method `<m>` = `<Service>.<Method>` (short service name):

| Variable | Causality / variability | Type | Meaning |
|---|---|---|---|
| `<m>.request` | input clock, triggered | Clock | sends a request with the current values of the request fields |
| `<m>.response` | output clock, triggered | Clock | a response (or an error) was delivered |
| `<m>.request.<path>` | input, discrete | per field | field of the request message |
| `<m>.response.<path>` | output, discrete | per field | field of the last response message |
| `<m>.status` | output, discrete | Int32 | gRPC status code of the last response (-1: none yet) |
| `<m>.message` | output, discrete | String | error message of the last response |
| `<m>.responses` | output, discrete | UInt64 | number of responses delivered |
| `<m>.pending` | output, discrete | UInt32 | requests sent and not delivered yet (async) |
| `<m>.asynchronous` | parameter, fixed | Boolean | mode of the method (start: choice at generation) |

Global parameters (fixed): `grpc.target` (String), `grpc.deadline` (Float64, s, 0 = none), `grpc.tls` (Boolean).

Naming convention: `flat` (an array `<path>` and its count `<path>.count` coexist).

### Mapping of the fields

- `double` → Float64, `float` → Float32, `int32/sint32/sfixed32` → Int32, `int64/sint64/sfixed64` → Int64,
  `uint32/fixed32` → UInt32, `uint64/fixed64` → UInt64, `bool` → Boolean, `string` → String, `bytes` → Binary,
  `enum` → Enumeration (one `EnumerationType` per protobuf enum).
- Nested messages are flattened (`<m>.response.position.x`); recursive messages are cut at a depth limit (warning).
- `repeated` scalar → array `[N]` + `<path>.count` (UInt32, input for the request, output for the response);
  `repeated` message → one array per sub-field with a shared count; `map<k, v>` → arrays `key` and `value`;
  `repeated` inside `repeated` → skipped (warning). `N` from `--array-size` (default 16), per field override.
- `oneof`: every member has its variable; in the request only the members different from their default are set
  (the last one wins).

### Semantics

- Synchronous: the request is sent when the importer has set `<m>.request` in Event Mode, at the first of
  `fmi3UpdateDiscreteStates`, `fmi3GetClock` or `fmi3EnterStepMode`; the call blocks (deadline `grpc.deadline`) and
  `<m>.response` ticks in the same event. Deterministic.
- Asynchronous: the request is sent at the same points without waiting. When a response has arrived, `fmi3DoStep`
  returns `eventHandlingNeeded = true`; in the next Event Mode one queued response per method is delivered and
  `<m>.response` ticks. Response times depend on the wall clock: not reproducible.
- An error (unreachable server, deadline, status of the server) is a response: `<m>.status` and `<m>.message` are
  set, the response fields keep their values, `<m>.response` ticks, a warning is logged; the simulation goes on.
- `canGetAndSetFMUState = false` (a request cannot be taken back). Without `eventModeUsed` the clocks are not usable:
  warning at instantiation.

## Steps

1. **Runtime, skeleton** — CMake target `fmu_grpc` (shared, exported `fmi3*` only), FMI 3.0 C layer (instance,
   states, value store, get/set of all types and arrays, clocks), C++ loader of `config.json`
   (`google.protobuf.Struct`) and descriptor pool. Commit.
2. **Runtime, calls** — channel (`grpc.target`, TLS), building of the request and reading of the response by
   reflection (nested, repeated, map, oneof, enum), synchronous and asynchronous calls (`GenericStub`, queue),
   event logic. Commit.
3. **Generator** — `.proto` (grpc_tools) and reflection (grpcio-reflection) to a `FileDescriptorSet`, mapping to
   variables, `modelDescription.xml`, `config.json`, packaging of the FMU, CLI `fmu-grpc build` / `fmu-grpc list`. Commit.
4. **Demo and tests** — demo server (`demo/atmosphere.proto`, ISA atmosphere + slow forecast, reflection),
   pytest: XSD validation, synchronous, asynchronous, queue, arrays, enum, errors; driven by the low-level FMI 3.0
   API of FMPy. Commit.
5. **User documentation** — README (install, build of the runtime, usage, interface, limits). Commit.

## Limits of the prototype

- macOS arm64 built and tested; Linux prepared (version script), Windows later.
- Unary methods only (no streaming).
- Insecure channel or TLS with the default roots; no metadata, no authentication.
