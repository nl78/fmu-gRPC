/*
 * Flight: source of the demo container of fmu-grpc (FMI 3.0 Co-Simulation with Event Mode).
 *
 * A climb at a constant rate: altitude = climb_rate * time, profile = altitudes 0, 2, 4 and 6 km above it. Two
 * triggered output clocks tick periodically: `tick` (tick_period) and `forecast_tick` (forecast_period). At the end of
 * a step reaching a tick, fmi3DoStep asks for an event; the clock is active in the next Event Mode.
 * realtime_factor > 0 paces the steps on the wall clock (simulated seconds per second), so that the asynchronous
 * responses of a gRPC server arrive during the simulation.
 */
#include <math.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "fmi3Functions.h"

enum {
    VR_TIME,
    VR_CLIMB_RATE,
    VR_TICK_PERIOD,
    VR_FORECAST_PERIOD,
    VR_REALTIME_FACTOR,
    VR_ALTITUDE,
    VR_PROFILE,
    VR_PROFILE_COUNT,
    VR_TICK,
    VR_FORECAST_TICK
};

#define PROFILE_SIZE 4
#define PROFILE_STEP 2000.0

typedef struct {
    fmi3InstanceEnvironment environment;
    fmi3LogMessageCallback log;
    fmi3Boolean event_mode;
    double time, start_time;
    double climb_rate, tick_period, forecast_period, realtime_factor;
    double next_tick, next_forecast;
    fmi3Clock tick, forecast_tick;
    double wall_start;
} flight_t;

static double wall(void) {
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    return (double)now.tv_sec + 1e-9 * (double)now.tv_nsec;
}

static double altitude(const flight_t *f) { return f->climb_rate * f->time; }

static int due(double time, double next) { return time >= next - 1e-9 * fmax(1.0, fabs(next)); }

static fmi3Status error(flight_t *f, const char *message) {
    if (f && f->log) f->log(f->environment, fmi3Error, "logStatusError", message);
    return fmi3Error;
}

const char *fmi3GetVersion(void) { return fmi3Version; }

fmi3Status fmi3SetDebugLogging(fmi3Instance i, fmi3Boolean on, size_t n, const fmi3String categories[]) {
    (void)i, (void)on, (void)n, (void)categories;
    return fmi3OK;
}

fmi3Instance fmi3InstantiateModelExchange(fmi3String name, fmi3String token, fmi3String resources, fmi3Boolean visible,
                                          fmi3Boolean logging, fmi3InstanceEnvironment env, fmi3LogMessageCallback log) {
    (void)name, (void)token, (void)resources, (void)visible, (void)logging, (void)env, (void)log;
    return NULL;
}

fmi3Instance fmi3InstantiateScheduledExecution(fmi3String name, fmi3String token, fmi3String resources,
                                               fmi3Boolean visible, fmi3Boolean logging, fmi3InstanceEnvironment env,
                                               fmi3LogMessageCallback log, fmi3ClockUpdateCallback update,
                                               fmi3LockPreemptionCallback lock, fmi3UnlockPreemptionCallback unlock) {
    (void)name, (void)token, (void)resources, (void)visible, (void)logging, (void)env, (void)log;
    (void)update, (void)lock, (void)unlock;
    return NULL;
}

fmi3Instance fmi3InstantiateCoSimulation(fmi3String name, fmi3String token, fmi3String resources, fmi3Boolean visible,
                                         fmi3Boolean logging, fmi3Boolean eventModeUsed, fmi3Boolean earlyReturn,
                                         const fmi3ValueReference required[], size_t nRequired,
                                         fmi3InstanceEnvironment env, fmi3LogMessageCallback log,
                                         fmi3IntermediateUpdateCallback update) {
    (void)name, (void)token, (void)resources, (void)visible, (void)logging, (void)earlyReturn;
    (void)required, (void)nRequired, (void)update;
    flight_t *f = calloc(1, sizeof(flight_t));
    f->environment = env;
    f->log = log;
    f->event_mode = eventModeUsed;
    f->climb_rate = 50.0;
    f->tick_period = 1.0;
    f->forecast_period = 20.0;
    return f;
}

void fmi3FreeInstance(fmi3Instance i) { free(i); }

fmi3Status fmi3EnterInitializationMode(fmi3Instance i, fmi3Boolean toleranceDefined, fmi3Float64 tolerance,
                                       fmi3Float64 startTime, fmi3Boolean stopTimeDefined, fmi3Float64 stopTime) {
    (void)toleranceDefined, (void)tolerance, (void)stopTimeDefined, (void)stopTime;
    flight_t *f = i;
    f->time = f->start_time = startTime;
    return fmi3OK;
}

fmi3Status fmi3ExitInitializationMode(fmi3Instance i) {
    flight_t *f = i;
    if (f->tick_period <= 0 || f->forecast_period <= 0) return error(f, "the periods must be positive");
    f->next_tick = f->start_time + f->tick_period;
    f->next_forecast = f->start_time + f->forecast_period;
    f->wall_start = wall();
    return fmi3OK;
}

fmi3Status fmi3EnterEventMode(fmi3Instance i) {
    flight_t *f = i;
    if (due(f->time, f->next_tick)) {
        f->tick = fmi3True;
        while (due(f->time, f->next_tick)) f->next_tick += f->tick_period;
    }
    if (due(f->time, f->next_forecast)) {
        f->forecast_tick = fmi3True;
        while (due(f->time, f->next_forecast)) f->next_forecast += f->forecast_period;
    }
    return fmi3OK;
}

fmi3Status fmi3EnterStepMode(fmi3Instance i) {
    flight_t *f = i;
    f->tick = f->forecast_tick = fmi3False;
    return fmi3OK;
}

fmi3Status fmi3DoStep(fmi3Instance i, fmi3Float64 t, fmi3Float64 h, fmi3Boolean noSetFMUStatePriorToCurrentPoint,
                      fmi3Boolean *eventHandlingNeeded, fmi3Boolean *terminateSimulation, fmi3Boolean *earlyReturn,
                      fmi3Float64 *lastSuccessfulTime) {
    (void)noSetFMUStatePriorToCurrentPoint;
    flight_t *f = i;
    f->time = t + h;
    if (f->realtime_factor > 0) {
        double remaining = f->wall_start + (f->time - f->start_time) / f->realtime_factor - wall();
        if (remaining > 0) {
            struct timespec delay = {(time_t)remaining, (long)((remaining - floor(remaining)) * 1e9)};
            nanosleep(&delay, NULL);
        }
    }
    *eventHandlingNeeded = f->event_mode && (due(f->time, f->next_tick) || due(f->time, f->next_forecast));
    *terminateSimulation = fmi3False;
    *earlyReturn = fmi3False;
    *lastSuccessfulTime = f->time;
    return fmi3OK;
}

fmi3Status fmi3UpdateDiscreteStates(fmi3Instance i, fmi3Boolean *needUpdate, fmi3Boolean *terminate,
                                    fmi3Boolean *nominalsChanged, fmi3Boolean *statesChanged,
                                    fmi3Boolean *nextEventTimeDefined, fmi3Float64 *nextEventTime) {
    (void)i;
    *needUpdate = *terminate = *nominalsChanged = *statesChanged = *nextEventTimeDefined = fmi3False;
    *nextEventTime = 0;
    return fmi3OK;
}

fmi3Status fmi3Terminate(fmi3Instance i) {
    (void)i;
    return fmi3OK;
}

fmi3Status fmi3Reset(fmi3Instance i) {
    flight_t *f = i;
    f->time = f->start_time = 0;
    f->tick = f->forecast_tick = fmi3False;
    return fmi3OK;
}

/* Variables */

fmi3Status fmi3GetFloat64(fmi3Instance i, const fmi3ValueReference vr[], size_t nvr, fmi3Float64 values[],
                          size_t nValues) {
    flight_t *f = i;
    size_t k = 0;
    for (size_t n = 0; n < nvr; n++) {
        if (vr[n] == VR_PROFILE) {
            if (k + PROFILE_SIZE > nValues) return error(f, "too few values");
            for (int e = 0; e < PROFILE_SIZE; e++) values[k++] = altitude(f) + e * PROFILE_STEP;
            continue;
        }
        if (k >= nValues) return error(f, "too few values");
        switch (vr[n]) {
            case VR_TIME: values[k++] = f->time; break;
            case VR_CLIMB_RATE: values[k++] = f->climb_rate; break;
            case VR_TICK_PERIOD: values[k++] = f->tick_period; break;
            case VR_FORECAST_PERIOD: values[k++] = f->forecast_period; break;
            case VR_REALTIME_FACTOR: values[k++] = f->realtime_factor; break;
            case VR_ALTITUDE: values[k++] = altitude(f); break;
            default: return error(f, "unknown Float64 value reference");
        }
    }
    return fmi3OK;
}

fmi3Status fmi3SetFloat64(fmi3Instance i, const fmi3ValueReference vr[], size_t nvr, const fmi3Float64 values[],
                          size_t nValues) {
    flight_t *f = i;
    if (nValues < nvr) return error(f, "too few values");
    for (size_t n = 0; n < nvr; n++) {
        switch (vr[n]) {
            case VR_CLIMB_RATE: f->climb_rate = values[n]; break;
            case VR_TICK_PERIOD: f->tick_period = values[n]; break;
            case VR_FORECAST_PERIOD: f->forecast_period = values[n]; break;
            case VR_REALTIME_FACTOR: f->realtime_factor = values[n]; break;
            default: return error(f, "not a Float64 parameter");
        }
    }
    return fmi3OK;
}

fmi3Status fmi3GetUInt32(fmi3Instance i, const fmi3ValueReference vr[], size_t nvr, fmi3UInt32 values[],
                         size_t nValues) {
    for (size_t n = 0; n < nvr; n++) {
        if (vr[n] != VR_PROFILE_COUNT || n >= nValues) return error(i, "unknown UInt32 value reference");
        values[n] = PROFILE_SIZE;
    }
    return fmi3OK;
}

fmi3Status fmi3GetClock(fmi3Instance i, const fmi3ValueReference vr[], size_t nvr, fmi3Clock values[]) {
    flight_t *f = i;
    for (size_t n = 0; n < nvr; n++) {
        /* Reported active once per activation. */
        if (vr[n] == VR_TICK) {
            values[n] = f->tick;
            f->tick = fmi3False;
        } else if (vr[n] == VR_FORECAST_TICK) {
            values[n] = f->forecast_tick;
            f->forecast_tick = fmi3False;
        } else {
            return error(f, "unknown clock");
        }
    }
    return fmi3OK;
}

/* Everything else is not supported. */

#define GETTER(NAME, TYPE)                                                                                  \
    fmi3Status fmi3Get##NAME(fmi3Instance i, const fmi3ValueReference vr[], size_t nvr, TYPE values[],     \
                             size_t nValues) {                                                             \
        (void)vr, (void)nvr, (void)values, (void)nValues;                                                  \
        return error(i, "no variable of type " #NAME);                                                     \
    }
#define SETTER(NAME, TYPE)                                                                                  \
    fmi3Status fmi3Set##NAME(fmi3Instance i, const fmi3ValueReference vr[], size_t nvr, const TYPE values[], \
                             size_t nValues) {                                                             \
        (void)vr, (void)nvr, (void)values, (void)nValues;                                                  \
        return error(i, "no settable variable of type " #NAME);                                            \
    }

GETTER(Float32, fmi3Float32)
GETTER(Int8, fmi3Int8)
GETTER(UInt8, fmi3UInt8)
GETTER(Int16, fmi3Int16)
GETTER(UInt16, fmi3UInt16)
GETTER(Int32, fmi3Int32)
GETTER(Int64, fmi3Int64)
GETTER(UInt64, fmi3UInt64)
GETTER(Boolean, fmi3Boolean)
GETTER(String, fmi3String)
SETTER(Float32, fmi3Float32)
SETTER(Int8, fmi3Int8)
SETTER(UInt8, fmi3UInt8)
SETTER(Int16, fmi3Int16)
SETTER(UInt16, fmi3UInt16)
SETTER(Int32, fmi3Int32)
SETTER(UInt32, fmi3UInt32)
SETTER(Int64, fmi3Int64)
SETTER(UInt64, fmi3UInt64)
SETTER(Boolean, fmi3Boolean)
SETTER(String, fmi3String)

fmi3Status fmi3GetBinary(fmi3Instance i, const fmi3ValueReference vr[], size_t nvr, size_t sizes[],
                         fmi3Binary values[], size_t nValues) {
    (void)vr, (void)nvr, (void)sizes, (void)values, (void)nValues;
    return error(i, "no Binary variable");
}

fmi3Status fmi3SetBinary(fmi3Instance i, const fmi3ValueReference vr[], size_t nvr, const size_t sizes[],
                         const fmi3Binary values[], size_t nValues) {
    (void)vr, (void)nvr, (void)sizes, (void)values, (void)nValues;
    return error(i, "no Binary variable");
}

fmi3Status fmi3SetClock(fmi3Instance i, const fmi3ValueReference vr[], size_t nvr, const fmi3Clock values[]) {
    (void)vr, (void)nvr, (void)values;
    return error(i, "no input clock");
}

#define UNSUPPORTED(NAME, ...)                                    \
    fmi3Status NAME(fmi3Instance i, __VA_ARGS__) { return error(i, #NAME " is not supported"); }

UNSUPPORTED(fmi3GetNumberOfVariableDependencies, fmi3ValueReference vr, size_t *n)
UNSUPPORTED(fmi3GetVariableDependencies, fmi3ValueReference d, size_t e[], fmi3ValueReference v[], size_t x[],
            fmi3DependencyKind k[], size_t n)
UNSUPPORTED(fmi3GetFMUState, fmi3FMUState *s)
UNSUPPORTED(fmi3SetFMUState, fmi3FMUState s)
UNSUPPORTED(fmi3FreeFMUState, fmi3FMUState *s)
UNSUPPORTED(fmi3SerializedFMUStateSize, fmi3FMUState s, size_t *n)
UNSUPPORTED(fmi3SerializeFMUState, fmi3FMUState s, fmi3Byte b[], size_t n)
UNSUPPORTED(fmi3DeserializeFMUState, const fmi3Byte b[], size_t n, fmi3FMUState *s)
UNSUPPORTED(fmi3GetDirectionalDerivative, const fmi3ValueReference u[], size_t nu, const fmi3ValueReference k[],
            size_t nk, const fmi3Float64 s[], size_t ns, fmi3Float64 r[], size_t nr)
UNSUPPORTED(fmi3GetAdjointDerivative, const fmi3ValueReference u[], size_t nu, const fmi3ValueReference k[],
            size_t nk, const fmi3Float64 s[], size_t ns, fmi3Float64 r[], size_t nr)
UNSUPPORTED(fmi3GetIntervalDecimal, const fmi3ValueReference v[], size_t n, fmi3Float64 x[],
            fmi3IntervalQualifier q[])
UNSUPPORTED(fmi3GetIntervalFraction, const fmi3ValueReference v[], size_t n, fmi3UInt64 c[], fmi3UInt64 r[],
            fmi3IntervalQualifier q[])
UNSUPPORTED(fmi3GetShiftDecimal, const fmi3ValueReference v[], size_t n, fmi3Float64 s[])
UNSUPPORTED(fmi3GetShiftFraction, const fmi3ValueReference v[], size_t n, fmi3UInt64 c[], fmi3UInt64 r[])
UNSUPPORTED(fmi3SetIntervalDecimal, const fmi3ValueReference v[], size_t n, const fmi3Float64 x[])
UNSUPPORTED(fmi3SetIntervalFraction, const fmi3ValueReference v[], size_t n, const fmi3UInt64 c[],
            const fmi3UInt64 r[])
UNSUPPORTED(fmi3SetShiftDecimal, const fmi3ValueReference v[], size_t n, const fmi3Float64 s[])
UNSUPPORTED(fmi3SetShiftFraction, const fmi3ValueReference v[], size_t n, const fmi3UInt64 c[],
            const fmi3UInt64 r[])
UNSUPPORTED(fmi3CompletedIntegratorStep, fmi3Boolean b, fmi3Boolean *e, fmi3Boolean *t)
UNSUPPORTED(fmi3SetTime, fmi3Float64 t)
UNSUPPORTED(fmi3SetContinuousStates, const fmi3Float64 x[], size_t n)
UNSUPPORTED(fmi3GetContinuousStateDerivatives, fmi3Float64 x[], size_t n)
UNSUPPORTED(fmi3GetEventIndicators, fmi3Float64 x[], size_t n)
UNSUPPORTED(fmi3GetContinuousStates, fmi3Float64 x[], size_t n)
UNSUPPORTED(fmi3GetNominalsOfContinuousStates, fmi3Float64 x[], size_t n)
UNSUPPORTED(fmi3GetOutputDerivatives, const fmi3ValueReference v[], size_t n, const fmi3Int32 o[], fmi3Float64 x[],
            size_t nx)
UNSUPPORTED(fmi3ActivateModelPartition, fmi3ValueReference c, fmi3Float64 t)

fmi3Status fmi3EnterConfigurationMode(fmi3Instance i) { return error(i, "no structural parameter"); }
fmi3Status fmi3ExitConfigurationMode(fmi3Instance i) { return error(i, "no structural parameter"); }
fmi3Status fmi3EvaluateDiscreteStates(fmi3Instance i) { (void)i; return fmi3OK; }
fmi3Status fmi3EnterContinuousTimeMode(fmi3Instance i) { return error(i, "Model Exchange is not supported"); }

fmi3Status fmi3GetNumberOfEventIndicators(fmi3Instance i, size_t *n) {
    (void)i;
    *n = 0;
    return fmi3OK;
}

fmi3Status fmi3GetNumberOfContinuousStates(fmi3Instance i, size_t *n) {
    (void)i;
    *n = 0;
    return fmi3OK;
}
