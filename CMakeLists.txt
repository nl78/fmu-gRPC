cmake_minimum_required(VERSION 3.24)
project(fmu_grpc LANGUAGES C CXX)

# Runtime of the gRPC gateway FMUs: one generic FMI 3.0 Co-Simulation library, with gRPC C++ (and protobuf, abseil,
# BoringSSL, c-ares, re2, zlib) statically linked. Every generated FMU carries a copy of it, renamed after its
# modelIdentifier; the services, messages and variables come from resources/ at run time.

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
# The static libraries end up in a shared library.
set(CMAKE_POSITION_INDEPENDENT_CODE ON)
# Only the fmi3* functions are exported (see runtime/exports.*): no clash with another protobuf or gRPC of the host.
set(CMAKE_C_VISIBILITY_PRESET hidden)
set(CMAKE_CXX_VISIBILITY_PRESET hidden)
set(CMAKE_VISIBILITY_INLINES_HIDDEN ON)

if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
    set(CMAKE_BUILD_TYPE Release)
endif()

# ---------------------------------------------------------------------------------------------------------------------
# gRPC C++, built from source (static)
# ---------------------------------------------------------------------------------------------------------------------
set(FMU_GRPC_GRPC_TAG "v1.86.1" CACHE STRING "Tag of gRPC built with the runtime")

include(FetchContent)
set(BUILD_SHARED_LIBS OFF CACHE BOOL "" FORCE)
set(BUILD_TESTING OFF CACHE BOOL "" FORCE)
set(ABSL_PROPAGATE_CXX_STD ON CACHE BOOL "" FORCE)
set(ABSL_ENABLE_INSTALL OFF CACHE BOOL "" FORCE)
set(protobuf_BUILD_TESTS OFF CACHE BOOL "" FORCE)
set(protobuf_INSTALL OFF CACHE BOOL "" FORCE)
set(gRPC_BUILD_TESTS OFF CACHE BOOL "" FORCE)
set(gRPC_INSTALL OFF CACHE BOOL "" FORCE)
# No protoc nor plugins: the runtime works on dynamic messages, the generator compiles the .proto files in Python.
set(gRPC_BUILD_CODEGEN OFF CACHE BOOL "" FORCE)
set(gRPC_BUILD_CSHARP_EXT OFF CACHE BOOL "" FORCE)
foreach(plugin CPP CSHARP NODE OBJECTIVE_C PHP PYTHON RUBY)
    set(gRPC_BUILD_GRPC_${plugin}_PLUGIN OFF CACHE BOOL "" FORCE)
endforeach()

FetchContent_Declare(grpc
    GIT_REPOSITORY https://github.com/grpc/grpc.git
    GIT_TAG ${FMU_GRPC_GRPC_TAG}
    GIT_SHALLOW TRUE
    GIT_PROGRESS TRUE
    # Only the third-party sources needed by grpc++ (the others are large: envoy-api, googleapis, benchmark...).
    GIT_SUBMODULES
        third_party/abseil-cpp
        third_party/boringssl-with-bazel
        third_party/cares/cares
        third_party/grpc-proto
        third_party/protobuf
        third_party/re2
        third_party/zlib
)
FetchContent_MakeAvailable(grpc)

# ---------------------------------------------------------------------------------------------------------------------
# Runtime
# ---------------------------------------------------------------------------------------------------------------------
# Platform tuple of FMI 3.0 (binaries/<tuple>/).
if(CMAKE_SYSTEM_PROCESSOR MATCHES "^(arm64|aarch64|ARM64)$")
    set(FMU_GRPC_ARCH aarch64)
else()
    set(FMU_GRPC_ARCH x86_64)
endif()
if(APPLE)
    set(FMU_GRPC_PLATFORM ${FMU_GRPC_ARCH}-darwin)
elseif(WIN32)
    set(FMU_GRPC_PLATFORM ${FMU_GRPC_ARCH}-windows)
else()
    set(FMU_GRPC_PLATFORM ${FMU_GRPC_ARCH}-linux)
endif()

add_library(fmu_grpc SHARED runtime/fmi3.c runtime/gateway.cc)
target_include_directories(fmu_grpc PRIVATE include/fmi3 runtime)
target_link_libraries(fmu_grpc PRIVATE grpc++ libprotobuf)
set_target_properties(fmu_grpc PROPERTIES
    PREFIX ""
    OUTPUT_NAME fmu_grpc
    # The Python package carries the runtime; the generator copies it into the FMUs.
    LIBRARY_OUTPUT_DIRECTORY ${CMAKE_SOURCE_DIR}/fmu_grpc/binaries/${FMU_GRPC_PLATFORM}
    RUNTIME_OUTPUT_DIRECTORY ${CMAKE_SOURCE_DIR}/fmu_grpc/binaries/${FMU_GRPC_PLATFORM})
foreach(config ${CMAKE_CONFIGURATION_TYPES})
    string(TOUPPER ${config} CONFIG)
    set_target_properties(fmu_grpc PROPERTIES
        LIBRARY_OUTPUT_DIRECTORY_${CONFIG} ${CMAKE_SOURCE_DIR}/fmu_grpc/binaries/${FMU_GRPC_PLATFORM}
        RUNTIME_OUTPUT_DIRECTORY_${CONFIG} ${CMAKE_SOURCE_DIR}/fmu_grpc/binaries/${FMU_GRPC_PLATFORM})
endforeach()
if(APPLE)
    target_link_options(fmu_grpc PRIVATE -Wl,-exported_symbols_list,${CMAKE_SOURCE_DIR}/runtime/exports.darwin -Wl,-dead_strip)
elseif(UNIX)
    target_link_options(fmu_grpc PRIVATE -Wl,--version-script=${CMAKE_SOURCE_DIR}/runtime/exports.linux -Wl,--gc-sections
                        -static-libstdc++ -static-libgcc)
endif()

# ---------------------------------------------------------------------------------------------------------------------
# Demo: the FMU Flight (source of the clocks of the demo container), packaged by demo/run_demo.py
# ---------------------------------------------------------------------------------------------------------------------
option(FMU_GRPC_DEMO "Build the FMU Flight of the demo" ON)
if(FMU_GRPC_DEMO)
    add_library(flight SHARED demo/flight/flight.c)
    target_include_directories(flight PRIVATE include/fmi3)
    set_target_properties(flight PROPERTIES
        PREFIX ""
        OUTPUT_NAME Flight
        LIBRARY_OUTPUT_DIRECTORY ${CMAKE_SOURCE_DIR}/demo/flight/binaries/${FMU_GRPC_PLATFORM}
        RUNTIME_OUTPUT_DIRECTORY ${CMAKE_SOURCE_DIR}/demo/flight/binaries/${FMU_GRPC_PLATFORM})
    if(NOT WIN32)
        target_link_libraries(flight PRIVATE m)
    endif()
endif()
