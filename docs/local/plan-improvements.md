# Plan: improvements of fmu-grpc after the prototype

Scope agreed with the user (2026-12-23): Windows build, CI/CD, descriptions of the variables, simulated time sent to
the server, bounded queue of the asynchronous responses, compatibility check at start, TLS and authentication.
FMI 3.0 Co-Simulation only (no FMI 2.0, no Model Exchange).

## Decisions

| Topic | Decision |
|---|---|
| Platforms | As fmu-bus: `x86_64-windows` (MSVC), `x86_64-linux` (ubuntu-22.04, old glibc), `aarch64-darwin` |
| CI/CD | As fmu-bus: CI on PR / `main` / `integration`, release on tags `V*` to PyPI (Trusted Publishing) and GitHub Release |
| Descriptions | Comments of the `.proto` files (`protoc --include_source_info`), else a generated description |
| Simulated time | Always the call metadata `fmi-time` (and `fmi-instance`); optionally a request field filled with it (`--time-field`) |
| Bounded queue | Fixed parameter `<m>.queue_size` per method; a request beyond it is rejected, delivered at once as an error `RESOURCE_EXHAUSTED` |
| Compatibility | Server reflection at `fmi3ExitInitializationMode`, fixed parameter `grpc.check` = `off` / `warning` (default) / `error` |
| TLS / auth | **Open**, see below |

## Open decisions (to settle before the steps concerned)

1. **TLS and authentication (step 7)**: which of these parameters are in scope? The question was asked twice and
   came back without an answer.
   - Custom CA: `grpc.tls.root_certificates` (PEM file, relative to `resources/` or absolute) and `grpc.tls.server_name`.
   - mTLS: `grpc.tls.certificate_chain` and `grpc.tls.private_key` (PEM files).
   - Bearer token: `grpc.auth.token` → `authorization: Bearer <token>`.
   - Free metadata: `grpc.metadata`, headers `key: value` separated by `;`.
2. **License (step 2, blocking for PyPI)**: fmu-bus and fmu_xcp are `GPL-3.0-only`; the license of fmu-grpc is not
   chosen yet. The wheel embeds gRPC, protobuf, abseil, BoringSSL, c-ares, re2 and zlib: their license files must be
   shipped (`license-files`).
3. **GitHub repository (step 2)**: name (`nl78/fmu-grpc`?), to be created by the user, as well as the Trusted
   Publisher of PyPI (repository + `release.yml`, no environment).
4. **Timestamp field (step 4)**: origin of a `google.protobuf.Timestamp` filled with the simulated time. Proposal: a
   fixed parameter `grpc.time.epoch` (ISO 8601 String, default `1970-01-01T00:00:00Z`), time = epoch + simulated time.

## Steps

### 1. Windows build

- CMake: MSVC with the static runtime (`CMAKE_MSVC_RUNTIME_LIBRARY MultiThreaded`, also for gRPC and its
  dependencies), `/MP`. Exports: `FMI3_Export` is `__declspec(dllexport)` on Windows; check with `dumpbin /exports`
  that only the `fmi3*` functions are exported. BoringSSL: assembly disabled if NASM is missing
  (`OPENSSL_NO_ASM`).
- `runtime/fmi3.c`: resource path with drive letters and backslashes (`file:///C:/...`, `C:\...`).
- `demo/flight/flight.c`: wall clock and sleep with `QueryPerformanceCounter` / `Sleep` on Windows.
- `fmu_grpc/fmu.py`: `binaries/x86_64-windows/<id>.dll` (already mapped).
- Tests: the whole suite on Windows (the paths of `tests/driver.py`, of the demo server).
- Verification: by the CI of step 2 only (no Windows machine here); this step and step 2 are developed together.
- Commit message: `Runtime: Windows build (MSVC, static runtime)`.

### 2. CI/CD

Adapted from fmu-bus (`.github/workflows/`):

- `build-native.yml` (reusable, matrix of the 3 platforms): build of `fmu_grpc` and `flight`, tests of the generator
  and of the runtime with it, upload of `fmu_grpc/binaries/<platform>` as an artifact. **Cache of the gRPC build**
  (`actions/cache`, key: OS + `FMU_GRPC_GRPC_TAG` + hash of `CMakeLists.txt`): gRPC takes 20–40 min to build, and
  only the runtime is rebuilt when the cache hits.
- `ci.yml`: `build-native` matrix, then the tests on Linux with every runtime (Python 3.10 and 3.14), the demo
  container test (toolbox from PyPI), the package (sdist + one wheel with the 3 runtimes),
  `validate-pyproject`, `twine check`, `tools/check_wheel.py` (the 3 platforms are in the wheel).
- `sanitizers` job: the runtime under AddressSanitizer/UBSan (Debug build), with the pytest suite driving it
  (`DYLD/LD_PRELOAD` of the ASan runtime).
- `release.yml`: on tags `V*`, `tools/check_release_tag.py` (copied from fmu-bus), the CI through `workflow_call`,
  PyPI (Trusted Publishing) and GitHub Release (pre-release for `a`/`b`/`rc`/`dev` tags).
- `pyproject.toml`: license and `license-files` (open decision 2), classifiers, URLs.
- README: badges (CI, PyPI).
- Commit message: `CI/CD: native builds, tests, wheel with every runtime, release to PyPI`.

### 3. Descriptions of the variables

- `descriptors.from_proto`: `--include_source_info`; `model.py` reads the comments (`SourceCodeInfo`, paths of the
  messages, fields, enums, services and methods) and gives each variable the comment of its field (leading, else
  trailing, first paragraph, whitespace normalized).
- Fallback (reflection, field without comment): generated description, e.g. `field temperature (double, #1) of
  demo.Conditions`; arrays: `... (repeated, at most 16 elements)`; nested path shown.
- Clocks and method variables: the comment of the method when there is one (`<m>.request`: "Sends a request to
  /demo.Atmosphere/GetConditions: <comment>").
- Enumerations: description of the `EnumerationType` and of its items from the comments.
- Tests: descriptions from the `.proto` of the demo and from the reflection; XSD validation.
- Commit message: `Generator: descriptions of the variables from the comments of the .proto files`.

### 4. Simulated time sent to the server

- Runtime: every call carries the metadata `fmi-time` (simulated time of the request, `%.17g` seconds) and
  `fmi-instance` (instance name). No change for the servers that ignore them.
- Generator: `--time-field SERVICE.METHOD=FIELD_PATH` (repeatable). The field is filled by the runtime with the
  simulated time and is not an input of the FMU. Supported types: `double` / `float` (seconds),
  `google.protobuf.Duration`, `google.protobuf.Timestamp` (origin: open decision 4); other types refused at
  generation.
- `config.json`: `timeField` per method (path), `time.epoch` parameter if a Timestamp is used.
- Demo: the server logs `fmi-time`; `Forecast` gets a `Timestamp issued_at` field filled with `--time-field`.
- Tests: metadata seen by the server (sync and async), time field filled, refused types.
- Commit message: `Simulated time sent to the server (metadata fmi-time, --time-field)`.

### 5. Bounded queue of the asynchronous responses

- Fixed parameter `<m>.queue_size` (UInt32, default 16, generator option `--queue-size [METHOD=]N`) for every
  method (meaningful for the asynchronous ones; synchronous methods ignore it).
- Bound: requests in flight + responses not delivered (`<m>.pending`). A request beyond it is not sent: it is
  delivered at once as a response with status 8 `RESOURCE_EXHAUSTED`, a message and a warning; `<m>.response` ticks
  in the event of the request.
- Tests: queue of 2 with 3 requests in flight (the third rejected, the others delivered), size 0 refused at
  initialization.
- Commit message: `Runtime: bounded queue of the asynchronous responses (<m>.queue_size)`.

### 6. Compatibility check at start

- The generator adds the descriptors of `grpc_reflection/v1alpha/reflection.proto` (from `grpcio-reflection`, which
  has no `v1`) to the descriptor set of the FMU: the runtime, without generated code, calls the reflection service
  with dynamic messages over a bidirectional `GenericStub` call. `v1alpha` is served by the Python servers and, beside
  `v1`, by the usual C++ and Go servers; `v1` (from the `grpc-proto` submodule) only if a server needs it.
- At `fmi3ExitInitializationMode`, if `grpc.check` is not `off`: for each service, `file_containing_symbol` and the
  dependencies, built into a separate pool; for each method: it exists, same input and output types; for each field
  bound to a variable: it exists, same number, same type, same cardinality. Fields that the server adds are
  compatible.
- Outcome: `warning` logs each difference and goes on; `error` makes `fmi3ExitInitializationMode` fail. A server
  without reflection or not reachable within `grpc.deadline`: warning (both modes), the check is skipped.
- Tests: demo server (compatible), a server with a changed field type, a removed method, a server without
  reflection; the three values of `grpc.check`.
- Commit message: `Runtime: compatibility check with the server reflection (grpc.check)`.

### 7. TLS and authentication

Content according to open decision 1. Common rules:

- Fixed parameters (set before `fmi3ExitInitializationMode`, which opens the channel), empty start values by
  default.
- Secrets (token, private key) never written to the log, nor in `config.json` by the generator.
- File paths relative to `resources/` or absolute; an unreadable file fails the initialization with an error.
- Tests: TLS server of the demo with a self-signed CA generated for the tests (and a client certificate for mTLS),
  token checked by an interceptor of the demo server, wrong token → status 16 `UNAUTHENTICATED`.
- Commit message: `Runtime: TLS (custom CA, mTLS) and authentication parameters`.

### 8. User documentation

- README: interface (new parameters `<m>.queue_size`, `grpc.check`, TLS/auth, `fmi-time`), options of the
  generator (`--time-field`, `--queue-size`), install from PyPI, platforms; section "Limitations" updated (Windows,
  queue, time, check, TLS no longer limits).
- `demo/README.md`: time sent to the server, figures regenerated.
- Move this plan to `docs/local/done/`.
- Commit message: `Documentation: Windows, CI, descriptions, time, queue, check, TLS`.
