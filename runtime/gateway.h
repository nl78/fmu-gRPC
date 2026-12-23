/*
 * Interface between the FMI 3.0 layer (fmi3.c, C) and the gateway (gateway.cc, C++: protobuf and gRPC).
 *
 * The gateway owns the variables of the FMU, built from resources/config.json. The FMI layer reads and writes their
 * values (fmi3Get/fmi3Set) and drives the methods: requests on the ticks of the input clocks, deliveries of the
 * asynchronous responses in Event Mode.
 */
#ifndef FMU_GRPC_GATEWAY_H
#define FMU_GRPC_GATEWAY_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    GW_FLOAT32,
    GW_FLOAT64,
    GW_INT32,
    GW_INT64,
    GW_UINT32,
    GW_UINT64,
    GW_BOOLEAN,
    GW_STRING,
    GW_BINARY,
    GW_ENUMERATION, /* values in i64 */
    GW_CLOCK        /* values in b */
} gw_type_t;

typedef enum {
    GW_INPUT,
    GW_OUTPUT,
    GW_PARAMETER
} gw_causality_t;

/* One variable: `size` elements (1 for a scalar). Strings and binaries are owned by the gateway (malloc). */
typedef struct {
    gw_type_t type;
    gw_causality_t causality;
    size_t size;
    union {
        float *f32;
        double *f64;
        int32_t *i32;
        int64_t *i64;
        uint32_t *u32;
        uint64_t *u64;
        bool *b;
        char **s;
    } v;
    /* GW_BINARY only: bytes and lengths of the elements. */
    uint8_t **bin;
    size_t *bin_size;
} gw_variable_t;

/* status: 0 OK, 1 warning, 2 discard, 3 error (same values as fmi3Status). */
typedef void (*gw_log_t)(void *env, int status, const char *message);

typedef struct gw gw_t;

/* Loads <resources>/config.json; NULL on error (logged). `token` must match the instantiation token of the config. */
gw_t *gw_create(const char *resources, const char *token, gw_log_t log, void *log_env);
void gw_free(gw_t *gw);

/* Variable of a value reference, NULL if unknown. Value reference 0 (time) is handled by the FMI layer. */
gw_variable_t *gw_variable(gw_t *gw, uint32_t vr);

/* Replaces a string or a binary element (copy). */
void gw_set_string(gw_variable_t *var, size_t index, const char *value);
void gw_set_binary(gw_variable_t *var, size_t index, const uint8_t *value, size_t size);

/* Methods: value references of their input clock (request) and output clock (response). */
size_t gw_method_count(const gw_t *gw);
uint32_t gw_method_request_clock(const gw_t *gw, size_t method);
uint32_t gw_method_response_clock(const gw_t *gw, size_t method);

/* Opens the channel with the values of the parameters grpc.target and grpc.tls; 0 on success. */
int gw_start(gw_t *gw);

/*
 * Sends a request built from the current values of the request fields.
 * Synchronous method: waits for the response and delivers it (returns 1). Asynchronous method: returns 0 at once,
 * the response is queued when it arrives (see gw_ready, gw_deliver).
 */
int gw_request(gw_t *gw, size_t method);

/* Number of asynchronous responses arrived and not delivered yet. Thread-safe. */
size_t gw_ready(gw_t *gw, size_t method);

/* Delivers the oldest arrived response of an asynchronous method; 1 if one was delivered. */
int gw_deliver(gw_t *gw, size_t method);

/* Cancels the calls in flight and waits for their end. */
void gw_stop(gw_t *gw);

#ifdef __cplusplus
}
#endif

#endif
