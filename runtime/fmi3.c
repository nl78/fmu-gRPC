/*
 * FMI 3.0 Co-Simulation layer of the gRPC gateway FMUs.
 *
 * Requests: the importer activates the input clock <m>.request in Event Mode; the request is sent at the first of
 * fmi3UpdateDiscreteStates, fmi3GetClock or fmi3EnterStepMode. A synchronous method ticks its output clock
 * <m>.response in the same event. An asynchronous method queues its responses: fmi3DoStep then returns
 * eventHandlingNeeded and fmi3EnterEventMode delivers one response per method.
 */
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "fmi3Functions.h"
#include "gateway.h"

typedef enum {
    STATE_INSTANTIATED,
    STATE_INITIALIZATION,
    STATE_EVENT,
    STATE_STEP,
    STATE_TERMINATED
} state_t;

typedef struct {
    char *name;
    char *token;
    char *resources;
    fmi3InstanceEnvironment environment;
    fmi3LogMessageCallback log;
    fmi3Boolean logging;
    fmi3Boolean event_mode_used;
    state_t state;
    fmi3Float64 time;
    gw_t *gw;
    fmi3Boolean *requested; /* per method: request sent during this Event Mode */
} instance_t;

static void logger(instance_t *instance, fmi3Status status, const char *fmt, ...) {
    if (!instance->log || (!instance->logging && status == fmi3OK)) return;
    char message[2048];
    va_list args;
    va_start(args, fmt);
    vsnprintf(message, sizeof(message), fmt, args);
    va_end(args);
    const char *category = status == fmi3OK ? "logEvents" : status == fmi3Warning ? "logStatusWarning" : "logStatusError";
    instance->log(instance->environment, status, category, message);
}

static void gateway_log(void *env, int status, const char *message) {
    logger((instance_t *)env, (fmi3Status)status, "%s", message);
}

/* "file:///path/resources/" or "/path/resources/" -> "/path/resources" (FMI 3.0 gives a path; tolerate a URI). */
static char *resources_path(const char *location) {
    if (!location) return NULL;
    if (strncmp(location, "file://", 7) == 0) {
        location += 7;
        if (strncmp(location, "localhost/", 10) == 0) location += 9;
    }
    char *path = malloc(strlen(location) + 1);
    char *out = path;
    for (const char *p = location; *p; p++) {
        if (p[0] == '%' && p[1] && p[2]) {
            char hex[3] = {p[1], p[2], 0};
            *out++ = (char)strtol(hex, NULL, 16);
            p += 2;
        } else {
            *out++ = *p;
        }
    }
    *out = 0;
    size_t n = strlen(path);
    while (n > 1 && (path[n - 1] == '/' || path[n - 1] == '\\')) path[--n] = 0;
    return path;
}

static char *duplicate(const char *s) { return strdup(s ? s : ""); }

/* ------------------------------------------------------------------------------------------------------------------ */
/* Requests and clocks                                                                                                */
/* ------------------------------------------------------------------------------------------------------------------ */

static void send_requests(instance_t *instance) {
    if (instance->state != STATE_EVENT) return;
    size_t n = gw_method_count(instance->gw);
    for (size_t m = 0; m < n; m++) {
        gw_variable_t *clock = gw_variable(instance->gw, gw_method_request_clock(instance->gw, m));
        if (clock->v.b[0] && !instance->requested[m]) {
            instance->requested[m] = fmi3True;
            gw_request(instance->gw, m);
        }
    }
}

static void deactivate_clocks(instance_t *instance) {
    size_t n = gw_method_count(instance->gw);
    for (size_t m = 0; m < n; m++) {
        gw_variable(instance->gw, gw_method_request_clock(instance->gw, m))->v.b[0] = false;
        gw_variable(instance->gw, gw_method_response_clock(instance->gw, m))->v.b[0] = false;
        instance->requested[m] = fmi3False;
    }
}

static void deliver_responses(instance_t *instance) {
    size_t n = gw_method_count(instance->gw);
    for (size_t m = 0; m < n; m++) gw_deliver(instance->gw, m);
}

static fmi3Boolean responses_ready(instance_t *instance) {
    size_t n = gw_method_count(instance->gw);
    for (size_t m = 0; m < n; m++)
        if (gw_ready(instance->gw, m)) return fmi3True;
    return fmi3False;
}

/* ------------------------------------------------------------------------------------------------------------------ */
/* Inquire version and set debug logging                                                                              */
/* ------------------------------------------------------------------------------------------------------------------ */

const char *fmi3GetVersion(void) { return fmi3Version; }

fmi3Status fmi3SetDebugLogging(fmi3Instance i, fmi3Boolean loggingOn, size_t nCategories, const fmi3String categories[]) {
    (void)nCategories;
    (void)categories;
    ((instance_t *)i)->logging = loggingOn;
    return fmi3OK;
}

/* ------------------------------------------------------------------------------------------------------------------ */
/* Creation and destruction                                                                                           */
/* ------------------------------------------------------------------------------------------------------------------ */

fmi3Instance fmi3InstantiateModelExchange(fmi3String instanceName, fmi3String instantiationToken,
                                          fmi3String resourcePath, fmi3Boolean visible, fmi3Boolean loggingOn,
                                          fmi3InstanceEnvironment instanceEnvironment,
                                          fmi3LogMessageCallback logMessage) {
    (void)instanceName, (void)instantiationToken, (void)resourcePath, (void)visible, (void)loggingOn;
    if (logMessage) logMessage(instanceEnvironment, fmi3Error, "logStatusError", "Model Exchange is not supported");
    return NULL;
}

fmi3Instance fmi3InstantiateScheduledExecution(fmi3String instanceName, fmi3String instantiationToken,
                                               fmi3String resourcePath, fmi3Boolean visible, fmi3Boolean loggingOn,
                                               fmi3InstanceEnvironment instanceEnvironment,
                                               fmi3LogMessageCallback logMessage,
                                               fmi3ClockUpdateCallback clockUpdate,
                                               fmi3LockPreemptionCallback lockPreemption,
                                               fmi3UnlockPreemptionCallback unlockPreemption) {
    (void)instanceName, (void)instantiationToken, (void)resourcePath, (void)visible, (void)loggingOn;
    (void)clockUpdate, (void)lockPreemption, (void)unlockPreemption;
    if (logMessage)
        logMessage(instanceEnvironment, fmi3Error, "logStatusError", "Scheduled Execution is not supported");
    return NULL;
}

static fmi3Status create_gateway(instance_t *instance) {
    instance->gw = gw_create(instance->resources, instance->token, gateway_log, instance);
    if (!instance->gw) return fmi3Error;
    free(instance->requested);
    instance->requested = calloc(gw_method_count(instance->gw) + 1, sizeof(fmi3Boolean));
    instance->time = 0;
    instance->state = STATE_INSTANTIATED;
    return fmi3OK;
}

fmi3Instance fmi3InstantiateCoSimulation(fmi3String instanceName, fmi3String instantiationToken,
                                         fmi3String resourcePath, fmi3Boolean visible, fmi3Boolean loggingOn,
                                         fmi3Boolean eventModeUsed, fmi3Boolean earlyReturnAllowed,
                                         const fmi3ValueReference requiredIntermediateVariables[],
                                         size_t nRequiredIntermediateVariables,
                                         fmi3InstanceEnvironment instanceEnvironment,
                                         fmi3LogMessageCallback logMessage,
                                         fmi3IntermediateUpdateCallback intermediateUpdate) {
    (void)visible, (void)earlyReturnAllowed, (void)requiredIntermediateVariables;
    (void)nRequiredIntermediateVariables, (void)intermediateUpdate;
    instance_t *instance = calloc(1, sizeof(instance_t));
    instance->name = duplicate(instanceName);
    instance->token = duplicate(instantiationToken);
    instance->environment = instanceEnvironment;
    instance->log = logMessage;
    instance->logging = loggingOn;
    instance->event_mode_used = eventModeUsed;
    instance->resources = resources_path(resourcePath);
    if (!instance->resources) {
        logger(instance, fmi3Error, "no resource path: the FMU needs resources/config.json");
        fmi3FreeInstance(instance);
        return NULL;
    }
    if (create_gateway(instance) != fmi3OK) {
        fmi3FreeInstance(instance);
        return NULL;
    }
    if (!eventModeUsed)
        logger(instance, fmi3Warning,
               "the importer does not use Event Mode: the clocks <method>.request and <method>.response are inactive");
    return instance;
}

void fmi3FreeInstance(fmi3Instance i) {
    instance_t *instance = i;
    if (!instance) return;
    gw_free(instance->gw);
    free(instance->requested);
    free(instance->resources);
    free(instance->token);
    free(instance->name);
    free(instance);
}

/* ------------------------------------------------------------------------------------------------------------------ */
/* Initialization, termination, reset                                                                                 */
/* ------------------------------------------------------------------------------------------------------------------ */

fmi3Status fmi3EnterInitializationMode(fmi3Instance i, fmi3Boolean toleranceDefined, fmi3Float64 tolerance,
                                       fmi3Float64 startTime, fmi3Boolean stopTimeDefined, fmi3Float64 stopTime) {
    (void)toleranceDefined, (void)tolerance, (void)stopTimeDefined, (void)stopTime;
    instance_t *instance = i;
    if (instance->state != STATE_INSTANTIATED) return fmi3Error;
    instance->time = startTime;
    instance->state = STATE_INITIALIZATION;
    return fmi3OK;
}

fmi3Status fmi3ExitInitializationMode(fmi3Instance i) {
    instance_t *instance = i;
    if (instance->state != STATE_INITIALIZATION) return fmi3Error;
    if (gw_start(instance->gw) != 0) return fmi3Error;
    instance->state = instance->event_mode_used ? STATE_EVENT : STATE_STEP;
    return fmi3OK;
}

fmi3Status fmi3EnterEventMode(fmi3Instance i) {
    instance_t *instance = i;
    if (instance->state != STATE_STEP) return fmi3Error;
    instance->state = STATE_EVENT;
    deliver_responses(instance);
    return fmi3OK;
}

fmi3Status fmi3Terminate(fmi3Instance i) {
    instance_t *instance = i;
    gw_stop(instance->gw);
    instance->state = STATE_TERMINATED;
    return fmi3OK;
}

fmi3Status fmi3Reset(fmi3Instance i) {
    instance_t *instance = i;
    gw_free(instance->gw);
    instance->gw = NULL;
    return create_gateway(instance);
}

/* ------------------------------------------------------------------------------------------------------------------ */
/* Getting and setting variable values                                                                                */
/* ------------------------------------------------------------------------------------------------------------------ */

/* Variable of a value reference with the expected type, or NULL (logged). */
static gw_variable_t *lookup(instance_t *instance, fmi3ValueReference vr, gw_type_t type) {
    gw_variable_t *var = gw_variable(instance->gw, vr);
    if (!var) {
        logger(instance, fmi3Error, "unknown value reference %u", vr);
        return NULL;
    }
    if (var->type != type) {
        logger(instance, fmi3Error, "value reference %u has another type", vr);
        return NULL;
    }
    return var;
}

static fmi3Status check_set(instance_t *instance, fmi3ValueReference vr, const gw_variable_t *var) {
    if (var->causality == GW_OUTPUT) {
        logger(instance, fmi3Error, "value reference %u is an output", vr);
        return fmi3Error;
    }
    if (var->causality == GW_PARAMETER && instance->state != STATE_INSTANTIATED &&
        instance->state != STATE_INITIALIZATION) {
        logger(instance, fmi3Error, "value reference %u is a fixed parameter", vr);
        return fmi3Error;
    }
    return fmi3OK;
}

/* Values of the asynchronous outputs are only refreshed in Event Mode; nothing to compute before a get. */
#define GET_VALUES(TYPE, GWTYPE, MEMBER)                                                                         \
    instance_t *instance = i;                                                                                    \
    size_t k = 0;                                                                                                \
    for (size_t n = 0; n < nValueReferences; n++) {                                                              \
        gw_variable_t *var = lookup(instance, valueReferences[n], GWTYPE);                                       \
        if (!var) return fmi3Error;                                                                              \
        if (k + var->size > nValues) return fmi3Error;                                                           \
        for (size_t e = 0; e < var->size; e++) values[k++] = (TYPE)var->v.MEMBER[e];                             \
    }                                                                                                            \
    return fmi3OK;

#define SET_VALUES(TYPE, GWTYPE, MEMBER)                                                                         \
    instance_t *instance = i;                                                                                    \
    size_t k = 0;                                                                                                \
    for (size_t n = 0; n < nValueReferences; n++) {                                                              \
        gw_variable_t *var = lookup(instance, valueReferences[n], GWTYPE);                                       \
        if (!var || check_set(instance, valueReferences[n], var) != fmi3OK) return fmi3Error;                    \
        if (k + var->size > nValues) return fmi3Error;                                                           \
        for (size_t e = 0; e < var->size; e++) var->v.MEMBER[e] = values[k++];                                   \
    }                                                                                                            \
    return fmi3OK;

#define UNSUPPORTED_GET(NAME, TYPE)                                                                              \
    fmi3Status fmi3Get##NAME(fmi3Instance i, const fmi3ValueReference valueReferences[], size_t nValueReferences, \
                             TYPE values[], size_t nValues) {                                                    \
        (void)valueReferences, (void)nValueReferences, (void)values, (void)nValues;                              \
        logger(i, fmi3Error, "the FMU has no variable of type " #NAME);                                          \
        return fmi3Error;                                                                                        \
    }

#define UNSUPPORTED_SET(NAME, TYPE)                                                                              \
    fmi3Status fmi3Set##NAME(fmi3Instance i, const fmi3ValueReference valueReferences[], size_t nValueReferences, \
                             const TYPE values[], size_t nValues) {                                              \
        (void)valueReferences, (void)nValueReferences, (void)values, (void)nValues;                              \
        logger(i, fmi3Error, "the FMU has no variable of type " #NAME);                                          \
        return fmi3Error;                                                                                        \
    }

fmi3Status fmi3GetFloat32(fmi3Instance i, const fmi3ValueReference valueReferences[], size_t nValueReferences,
                          fmi3Float32 values[], size_t nValues) {
    GET_VALUES(fmi3Float32, GW_FLOAT32, f32)
}

fmi3Status fmi3GetFloat64(fmi3Instance i, const fmi3ValueReference valueReferences[], size_t nValueReferences,
                          fmi3Float64 values[], size_t nValues) {
    instance_t *instance = i;
    size_t k = 0;
    for (size_t n = 0; n < nValueReferences; n++) {
        if (valueReferences[n] == 0) { /* time */
            if (k + 1 > nValues) return fmi3Error;
            values[k++] = instance->time;
            continue;
        }
        gw_variable_t *var = lookup(instance, valueReferences[n], GW_FLOAT64);
        if (!var) return fmi3Error;
        if (k + var->size > nValues) return fmi3Error;
        for (size_t e = 0; e < var->size; e++) values[k++] = var->v.f64[e];
    }
    return fmi3OK;
}

UNSUPPORTED_GET(Int8, fmi3Int8)
UNSUPPORTED_GET(UInt8, fmi3UInt8)
UNSUPPORTED_GET(Int16, fmi3Int16)
UNSUPPORTED_GET(UInt16, fmi3UInt16)

fmi3Status fmi3GetInt32(fmi3Instance i, const fmi3ValueReference valueReferences[], size_t nValueReferences,
                        fmi3Int32 values[], size_t nValues) {
    GET_VALUES(fmi3Int32, GW_INT32, i32)
}

fmi3Status fmi3GetUInt32(fmi3Instance i, const fmi3ValueReference valueReferences[], size_t nValueReferences,
                         fmi3UInt32 values[], size_t nValues) {
    GET_VALUES(fmi3UInt32, GW_UINT32, u32)
}

/* Int64 and Enumeration share fmi3GetInt64/fmi3SetInt64. */
static gw_variable_t *lookup_int64(instance_t *instance, fmi3ValueReference vr) {
    gw_variable_t *var = gw_variable(instance->gw, vr);
    if (var && var->type == GW_ENUMERATION) return var;
    return lookup(instance, vr, GW_INT64);
}

fmi3Status fmi3GetInt64(fmi3Instance i, const fmi3ValueReference valueReferences[], size_t nValueReferences,
                        fmi3Int64 values[], size_t nValues) {
    instance_t *instance = i;
    size_t k = 0;
    for (size_t n = 0; n < nValueReferences; n++) {
        gw_variable_t *var = lookup_int64(instance, valueReferences[n]);
        if (!var) return fmi3Error;
        if (k + var->size > nValues) return fmi3Error;
        for (size_t e = 0; e < var->size; e++) values[k++] = var->v.i64[e];
    }
    return fmi3OK;
}

fmi3Status fmi3GetUInt64(fmi3Instance i, const fmi3ValueReference valueReferences[], size_t nValueReferences,
                         fmi3UInt64 values[], size_t nValues) {
    GET_VALUES(fmi3UInt64, GW_UINT64, u64)
}

fmi3Status fmi3GetBoolean(fmi3Instance i, const fmi3ValueReference valueReferences[], size_t nValueReferences,
                          fmi3Boolean values[], size_t nValues) {
    GET_VALUES(fmi3Boolean, GW_BOOLEAN, b)
}

fmi3Status fmi3GetString(fmi3Instance i, const fmi3ValueReference valueReferences[], size_t nValueReferences,
                         fmi3String values[], size_t nValues) {
    GET_VALUES(fmi3String, GW_STRING, s)
}

fmi3Status fmi3GetBinary(fmi3Instance i, const fmi3ValueReference valueReferences[], size_t nValueReferences,
                         size_t valueSizes[], fmi3Binary values[], size_t nValues) {
    instance_t *instance = i;
    size_t k = 0;
    for (size_t n = 0; n < nValueReferences; n++) {
        gw_variable_t *var = lookup(instance, valueReferences[n], GW_BINARY);
        if (!var) return fmi3Error;
        if (k + var->size > nValues) return fmi3Error;
        for (size_t e = 0; e < var->size; e++, k++) {
            values[k] = var->bin[e];
            valueSizes[k] = var->bin_size[e];
        }
    }
    return fmi3OK;
}

fmi3Status fmi3GetClock(fmi3Instance i, const fmi3ValueReference valueReferences[], size_t nValueReferences,
                        fmi3Clock values[]) {
    instance_t *instance = i;
    send_requests(instance);
    for (size_t n = 0; n < nValueReferences; n++) {
        gw_variable_t *var = lookup(instance, valueReferences[n], GW_CLOCK);
        if (!var) return fmi3Error;
        values[n] = var->v.b[0];
        /* An output clock is reported active once per activation (the importer iterates while a clock is active). */
        if (var->causality == GW_OUTPUT) var->v.b[0] = false;
    }
    return fmi3OK;
}

fmi3Status fmi3SetFloat32(fmi3Instance i, const fmi3ValueReference valueReferences[], size_t nValueReferences,
                          const fmi3Float32 values[], size_t nValues) {
    SET_VALUES(fmi3Float32, GW_FLOAT32, f32)
}

fmi3Status fmi3SetFloat64(fmi3Instance i, const fmi3ValueReference valueReferences[], size_t nValueReferences,
                          const fmi3Float64 values[], size_t nValues) {
    SET_VALUES(fmi3Float64, GW_FLOAT64, f64)
}

UNSUPPORTED_SET(Int8, fmi3Int8)
UNSUPPORTED_SET(UInt8, fmi3UInt8)
UNSUPPORTED_SET(Int16, fmi3Int16)
UNSUPPORTED_SET(UInt16, fmi3UInt16)

fmi3Status fmi3SetInt32(fmi3Instance i, const fmi3ValueReference valueReferences[], size_t nValueReferences,
                        const fmi3Int32 values[], size_t nValues) {
    SET_VALUES(fmi3Int32, GW_INT32, i32)
}

fmi3Status fmi3SetUInt32(fmi3Instance i, const fmi3ValueReference valueReferences[], size_t nValueReferences,
                         const fmi3UInt32 values[], size_t nValues) {
    SET_VALUES(fmi3UInt32, GW_UINT32, u32)
}

fmi3Status fmi3SetInt64(fmi3Instance i, const fmi3ValueReference valueReferences[], size_t nValueReferences,
                        const fmi3Int64 values[], size_t nValues) {
    instance_t *instance = i;
    size_t k = 0;
    for (size_t n = 0; n < nValueReferences; n++) {
        gw_variable_t *var = lookup_int64(instance, valueReferences[n]);
        if (!var || check_set(instance, valueReferences[n], var) != fmi3OK) return fmi3Error;
        if (k + var->size > nValues) return fmi3Error;
        for (size_t e = 0; e < var->size; e++) var->v.i64[e] = values[k++];
    }
    return fmi3OK;
}

fmi3Status fmi3SetUInt64(fmi3Instance i, const fmi3ValueReference valueReferences[], size_t nValueReferences,
                         const fmi3UInt64 values[], size_t nValues) {
    SET_VALUES(fmi3UInt64, GW_UINT64, u64)
}

fmi3Status fmi3SetBoolean(fmi3Instance i, const fmi3ValueReference valueReferences[], size_t nValueReferences,
                          const fmi3Boolean values[], size_t nValues) {
    SET_VALUES(fmi3Boolean, GW_BOOLEAN, b)
}

fmi3Status fmi3SetString(fmi3Instance i, const fmi3ValueReference valueReferences[], size_t nValueReferences,
                         const fmi3String values[], size_t nValues) {
    instance_t *instance = i;
    size_t k = 0;
    for (size_t n = 0; n < nValueReferences; n++) {
        gw_variable_t *var = lookup(instance, valueReferences[n], GW_STRING);
        if (!var || check_set(instance, valueReferences[n], var) != fmi3OK) return fmi3Error;
        if (k + var->size > nValues) return fmi3Error;
        for (size_t e = 0; e < var->size; e++) gw_set_string(var, e, values[k++]);
    }
    return fmi3OK;
}

fmi3Status fmi3SetBinary(fmi3Instance i, const fmi3ValueReference valueReferences[], size_t nValueReferences,
                         const size_t valueSizes[], const fmi3Binary values[], size_t nValues) {
    instance_t *instance = i;
    size_t k = 0;
    for (size_t n = 0; n < nValueReferences; n++) {
        gw_variable_t *var = lookup(instance, valueReferences[n], GW_BINARY);
        if (!var || check_set(instance, valueReferences[n], var) != fmi3OK) return fmi3Error;
        if (k + var->size > nValues) return fmi3Error;
        for (size_t e = 0; e < var->size; e++, k++) gw_set_binary(var, e, values[k], valueSizes[k]);
    }
    return fmi3OK;
}

fmi3Status fmi3SetClock(fmi3Instance i, const fmi3ValueReference valueReferences[], size_t nValueReferences,
                        const fmi3Clock values[]) {
    instance_t *instance = i;
    if (instance->state != STATE_EVENT) {
        logger(instance, fmi3Error, "fmi3SetClock is only allowed in Event Mode");
        return fmi3Error;
    }
    for (size_t n = 0; n < nValueReferences; n++) {
        gw_variable_t *var = lookup(instance, valueReferences[n], GW_CLOCK);
        if (!var) return fmi3Error;
        if (var->causality != GW_INPUT) {
            logger(instance, fmi3Error, "value reference %u is an output clock", valueReferences[n]);
            return fmi3Error;
        }
        var->v.b[0] = values[n];
    }
    return fmi3OK;
}

/* ------------------------------------------------------------------------------------------------------------------ */
/* Unsupported features                                                                                               */
/* ------------------------------------------------------------------------------------------------------------------ */

static fmi3Status unsupported(fmi3Instance i, const char *function) {
    if (i) logger(i, fmi3Error, "%s is not supported", function);
    return fmi3Error;
}

fmi3Status fmi3GetNumberOfVariableDependencies(fmi3Instance i, fmi3ValueReference valueReference,
                                               size_t *nDependencies) {
    (void)valueReference, (void)nDependencies;
    return unsupported(i, __func__);
}

fmi3Status fmi3GetVariableDependencies(fmi3Instance i, fmi3ValueReference dependent, size_t elementIndicesOfDependent[],
                                       fmi3ValueReference independents[], size_t elementIndicesOfIndependents[],
                                       fmi3DependencyKind dependencyKinds[], size_t nDependencies) {
    (void)dependent, (void)elementIndicesOfDependent, (void)independents, (void)elementIndicesOfIndependents;
    (void)dependencyKinds, (void)nDependencies;
    return unsupported(i, __func__);
}

fmi3Status fmi3GetFMUState(fmi3Instance i, fmi3FMUState *FMUState) {
    (void)FMUState;
    return unsupported(i, __func__);
}

fmi3Status fmi3SetFMUState(fmi3Instance i, fmi3FMUState FMUState) {
    (void)FMUState;
    return unsupported(i, __func__);
}

fmi3Status fmi3FreeFMUState(fmi3Instance i, fmi3FMUState *FMUState) {
    (void)FMUState;
    return unsupported(i, __func__);
}

fmi3Status fmi3SerializedFMUStateSize(fmi3Instance i, fmi3FMUState FMUState, size_t *size) {
    (void)FMUState, (void)size;
    return unsupported(i, __func__);
}

fmi3Status fmi3SerializeFMUState(fmi3Instance i, fmi3FMUState FMUState, fmi3Byte serializedState[], size_t size) {
    (void)FMUState, (void)serializedState, (void)size;
    return unsupported(i, __func__);
}

fmi3Status fmi3DeserializeFMUState(fmi3Instance i, const fmi3Byte serializedState[], size_t size,
                                   fmi3FMUState *FMUState) {
    (void)serializedState, (void)size, (void)FMUState;
    return unsupported(i, __func__);
}

fmi3Status fmi3GetDirectionalDerivative(fmi3Instance i, const fmi3ValueReference unknowns[], size_t nUnknowns,
                                        const fmi3ValueReference knowns[], size_t nKnowns, const fmi3Float64 seed[],
                                        size_t nSeed, fmi3Float64 sensitivity[], size_t nSensitivity) {
    (void)unknowns, (void)nUnknowns, (void)knowns, (void)nKnowns, (void)seed, (void)nSeed, (void)sensitivity;
    (void)nSensitivity;
    return unsupported(i, __func__);
}

fmi3Status fmi3GetAdjointDerivative(fmi3Instance i, const fmi3ValueReference unknowns[], size_t nUnknowns,
                                    const fmi3ValueReference knowns[], size_t nKnowns, const fmi3Float64 seed[],
                                    size_t nSeed, fmi3Float64 sensitivity[], size_t nSensitivity) {
    (void)unknowns, (void)nUnknowns, (void)knowns, (void)nKnowns, (void)seed, (void)nSeed, (void)sensitivity;
    (void)nSensitivity;
    return unsupported(i, __func__);
}

fmi3Status fmi3EnterConfigurationMode(fmi3Instance i) { return unsupported(i, __func__); }

fmi3Status fmi3ExitConfigurationMode(fmi3Instance i) { return unsupported(i, __func__); }

fmi3Status fmi3GetIntervalDecimal(fmi3Instance i, const fmi3ValueReference valueReferences[], size_t nValueReferences,
                                  fmi3Float64 intervals[], fmi3IntervalQualifier qualifiers[]) {
    (void)valueReferences, (void)nValueReferences, (void)intervals, (void)qualifiers;
    return unsupported(i, __func__);
}

fmi3Status fmi3GetIntervalFraction(fmi3Instance i, const fmi3ValueReference valueReferences[], size_t nValueReferences,
                                   fmi3UInt64 counters[], fmi3UInt64 resolutions[],
                                   fmi3IntervalQualifier qualifiers[]) {
    (void)valueReferences, (void)nValueReferences, (void)counters, (void)resolutions, (void)qualifiers;
    return unsupported(i, __func__);
}

fmi3Status fmi3GetShiftDecimal(fmi3Instance i, const fmi3ValueReference valueReferences[], size_t nValueReferences,
                               fmi3Float64 shifts[]) {
    (void)valueReferences, (void)nValueReferences, (void)shifts;
    return unsupported(i, __func__);
}

fmi3Status fmi3GetShiftFraction(fmi3Instance i, const fmi3ValueReference valueReferences[], size_t nValueReferences,
                                fmi3UInt64 counters[], fmi3UInt64 resolutions[]) {
    (void)valueReferences, (void)nValueReferences, (void)counters, (void)resolutions;
    return unsupported(i, __func__);
}

fmi3Status fmi3SetIntervalDecimal(fmi3Instance i, const fmi3ValueReference valueReferences[], size_t nValueReferences,
                                  const fmi3Float64 intervals[]) {
    (void)valueReferences, (void)nValueReferences, (void)intervals;
    return unsupported(i, __func__);
}

fmi3Status fmi3SetIntervalFraction(fmi3Instance i, const fmi3ValueReference valueReferences[], size_t nValueReferences,
                                   const fmi3UInt64 counters[], const fmi3UInt64 resolutions[]) {
    (void)valueReferences, (void)nValueReferences, (void)counters, (void)resolutions;
    return unsupported(i, __func__);
}

fmi3Status fmi3SetShiftDecimal(fmi3Instance i, const fmi3ValueReference valueReferences[], size_t nValueReferences,
                               const fmi3Float64 shifts[]) {
    (void)valueReferences, (void)nValueReferences, (void)shifts;
    return unsupported(i, __func__);
}

fmi3Status fmi3SetShiftFraction(fmi3Instance i, const fmi3ValueReference valueReferences[], size_t nValueReferences,
                                const fmi3UInt64 counters[], const fmi3UInt64 resolutions[]) {
    (void)valueReferences, (void)nValueReferences, (void)counters, (void)resolutions;
    return unsupported(i, __func__);
}

fmi3Status fmi3EvaluateDiscreteStates(fmi3Instance i) {
    send_requests(i);
    return fmi3OK;
}

fmi3Status fmi3UpdateDiscreteStates(fmi3Instance i, fmi3Boolean *discreteStatesNeedUpdate,
                                    fmi3Boolean *terminateSimulation, fmi3Boolean *nominalsOfContinuousStatesChanged,
                                    fmi3Boolean *valuesOfContinuousStatesChanged, fmi3Boolean *nextEventTimeDefined,
                                    fmi3Float64 *nextEventTime) {
    instance_t *instance = i;
    if (instance->state != STATE_EVENT) return fmi3Error;
    send_requests(instance);
    *discreteStatesNeedUpdate = fmi3False;
    *terminateSimulation = fmi3False;
    *nominalsOfContinuousStatesChanged = fmi3False;
    *valuesOfContinuousStatesChanged = fmi3False;
    *nextEventTimeDefined = fmi3False;
    *nextEventTime = 0;
    return fmi3OK;
}

/* Model Exchange */

fmi3Status fmi3EnterContinuousTimeMode(fmi3Instance i) { return unsupported(i, __func__); }

fmi3Status fmi3CompletedIntegratorStep(fmi3Instance i, fmi3Boolean noSetFMUStatePriorToCurrentPoint,
                                       fmi3Boolean *enterEventMode, fmi3Boolean *terminateSimulation) {
    (void)noSetFMUStatePriorToCurrentPoint, (void)enterEventMode, (void)terminateSimulation;
    return unsupported(i, __func__);
}

fmi3Status fmi3SetTime(fmi3Instance i, fmi3Float64 time) {
    (void)time;
    return unsupported(i, __func__);
}

fmi3Status fmi3SetContinuousStates(fmi3Instance i, const fmi3Float64 continuousStates[], size_t nContinuousStates) {
    (void)continuousStates, (void)nContinuousStates;
    return unsupported(i, __func__);
}

fmi3Status fmi3GetContinuousStateDerivatives(fmi3Instance i, fmi3Float64 derivatives[], size_t nContinuousStates) {
    (void)derivatives, (void)nContinuousStates;
    return unsupported(i, __func__);
}

fmi3Status fmi3GetEventIndicators(fmi3Instance i, fmi3Float64 eventIndicators[], size_t nEventIndicators) {
    (void)eventIndicators, (void)nEventIndicators;
    return unsupported(i, __func__);
}

fmi3Status fmi3GetContinuousStates(fmi3Instance i, fmi3Float64 continuousStates[], size_t nContinuousStates) {
    (void)continuousStates, (void)nContinuousStates;
    return unsupported(i, __func__);
}

fmi3Status fmi3GetNominalsOfContinuousStates(fmi3Instance i, fmi3Float64 nominals[], size_t nContinuousStates) {
    (void)nominals, (void)nContinuousStates;
    return unsupported(i, __func__);
}

fmi3Status fmi3GetNumberOfEventIndicators(fmi3Instance i, size_t *nEventIndicators) {
    (void)i;
    *nEventIndicators = 0;
    return fmi3OK;
}

fmi3Status fmi3GetNumberOfContinuousStates(fmi3Instance i, size_t *nContinuousStates) {
    (void)i;
    *nContinuousStates = 0;
    return fmi3OK;
}

/* ------------------------------------------------------------------------------------------------------------------ */
/* Co-Simulation                                                                                                      */
/* ------------------------------------------------------------------------------------------------------------------ */

fmi3Status fmi3EnterStepMode(fmi3Instance i) {
    instance_t *instance = i;
    if (instance->state != STATE_EVENT) return fmi3Error;
    send_requests(instance);
    deactivate_clocks(instance);
    instance->state = STATE_STEP;
    return fmi3OK;
}

fmi3Status fmi3GetOutputDerivatives(fmi3Instance i, const fmi3ValueReference valueReferences[], size_t nValueReferences,
                                    const fmi3Int32 orders[], fmi3Float64 values[], size_t nValues) {
    (void)valueReferences, (void)nValueReferences, (void)orders, (void)values, (void)nValues;
    return unsupported(i, __func__);
}

fmi3Status fmi3DoStep(fmi3Instance i, fmi3Float64 currentCommunicationPoint, fmi3Float64 communicationStepSize,
                      fmi3Boolean noSetFMUStatePriorToCurrentPoint, fmi3Boolean *eventHandlingNeeded,
                      fmi3Boolean *terminateSimulation, fmi3Boolean *earlyReturn, fmi3Float64 *lastSuccessfulTime) {
    (void)noSetFMUStatePriorToCurrentPoint;
    instance_t *instance = i;
    if (instance->state != STATE_STEP) {
        logger(instance, fmi3Error, "fmi3DoStep is only allowed in Step Mode");
        return fmi3Error;
    }
    instance->time = currentCommunicationPoint + communicationStepSize;
    *eventHandlingNeeded = instance->event_mode_used && responses_ready(instance);
    *terminateSimulation = fmi3False;
    *earlyReturn = fmi3False;
    *lastSuccessfulTime = instance->time;
    return fmi3OK;
}

fmi3Status fmi3ActivateModelPartition(fmi3Instance i, fmi3ValueReference clockReference, fmi3Float64 activationTime) {
    (void)clockReference, (void)activationTime;
    return unsupported(i, __func__);
}
