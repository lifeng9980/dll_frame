#ifndef IR_METRIC_HOST_H
#define IR_METRIC_HOST_H

/*
 * Standalone (Recipe-free) single-invocation host for external v2 metric plugins.
 *
 * Scope of this ABI version: load one explicit plugin library (UTF-8 path), then run one
 * already-declared method with a typed packed RAW frame batch (IR_TYPE_U16 or IR_TYPE_U32)
 * borrowed through IRSlotView. Outputs are named: double maps, byte masks and scalars. Inputs may
 * be borrowed packed RAW batches (U16/U32), double maps (F64), byte masks (U8) or the v2 drift
 * context (const IRGjbDriftContext through opaque_data/opaque_byte_size). Every unsupported shape
 * is rejected with IR_UNSUPPORTED/IR_BAD_ARGUMENT instead of being approximated.
 *
 * Design rules:
 * - Every export is exception-safe: C++ exceptions never cross the extern "C" boundary and the
 *   plugin callbacks are noexcept with an internal catch-all, so a failed allocation inside a
 *   callback becomes IR_COMPUTATION_FAILED instead of std::terminate.
 * - No JSON carries addresses; params_json carries plugin-defined parameters only.
 * - The host owns the library and the IRMetricPlugin descriptors; callers never see function
 *   pointers.
 * - Inputs are borrowed for the duration of the call only; outputs stay caller-owned.
 * - One call performs prepare -> capacity/budget validation -> execute internally.
 * - Failure or cancellation publishes nothing: caller buffers are untouched and the result
 *   counters stay zero.
 * - Cancellation is a synchronous callback polled at host boundaries (same thread as the call).
 *   There is no concurrently written integer flag.
 * - IR_MetricHostRun is serialized per host handle (a per-handle lock). A handle must not be
 *   closed while a call is in flight on another thread.
 * - Errors use the existing IRStatus codes and a UTF-8 error buffer.
 *
 * Lifetimes: descriptor/registration strings live until close (or process end for cached
 * libraries); the host handle owns its library reference.
 */

#include <stdint.h>
#include "IR_status.h"
#include "IR_types.h"
#include "IR_plugin_abi.h"

#if defined(_WIN32) && defined(IR_STATION_BUILD)
#define IR_METRIC_HOST_API __declspec(dllexport)
#elif defined(_WIN32)
#define IR_METRIC_HOST_API __declspec(dllimport)
#elif defined(IR_STATION_BUILD) && defined(__GNUC__)
#define IR_METRIC_HOST_API __attribute__((visibility("default")))
#else
#define IR_METRIC_HOST_API
#endif

#ifdef __cplusplus
#define IR_METRIC_HOST_NOEXCEPT noexcept
extern "C" {
#else
#define IR_METRIC_HOST_NOEXCEPT
#endif

#define IR_METRIC_HOST_ABI_VERSION 1u

typedef struct IRMetricHost IRMetricHost;

typedef struct IRMetricHostOptions {
    int32_t struct_size;          /* sizeof(IRMetricHostOptions) */
    const char *plugin_utf8_path; /* one plugin library file (UTF-8, file, not directory) */
} IRMetricHostOptions;

/* Borrowed packed batch (U16/U32), double map (F64) or byte mask (U8).
 * data must be aligned and byte_size must cover the slot dimensions. A batch uses the run
 * width/height and requires frames > 0, valid_bits within 0..16 (U16) or 0..32 (U32) and
 * non-null stamps with stamp_capacity >= frames. Derived arrays use their own width/height,
 * frames == 1, valid_bits == 0, no stamps and stamp_capacity == 0.
 * opaque_data/opaque_byte_size must be zero for these inputs. A drift context instead borrows
 * one aligned const IRGjbDriftContext, with its exact size, empty array and no frame metadata. */
typedef struct IRMetricHostInput {
    int32_t struct_size;     /* sizeof(IRMetricHostInput) */
    const char *io_key;      /* plugin input key (e.g. "frames") */
    IRSlotView view;         /* borrowed for this call only; stamps must stay valid too */
    int32_t stamp_capacity;  /* number of IRFrameStamp entries addressable at view.stamps */
} IRMetricHostInput;

/* Caller-owned output buffer for one bound double-map output. data must be aligned for double and
 * width/height must equal the geometry the plugin requests. All output buffers (and their byte
 * ranges) must be disjoint from each other and from every borrowed input; their combined size is
 * checked against max_bytes before the plugin runs. Published only on success. */
typedef struct IRMetricHostMap {
    const char *io_key;      /* plugin output key */
    double *data;            /* caller-owned, width*height elements */
    int32_t width;
    int32_t height;
    uint64_t byte_capacity;  /* bytes actually writable at data; must cover width*height*8 */
} IRMetricHostMap;

/* Caller-owned output buffer for one bound byte-mask output. data must be non-null (uint8_t),
 * width/height must equal the geometry the plugin requests and byte_capacity must cover
 * width*height bytes. Published only on success, under the same non-alias/budget rules as maps. */
typedef struct IRMetricHostMask {
    const char *io_key;      /* plugin output key */
    uint8_t *data;           /* caller-owned, width*height bytes */
    int32_t width;
    int32_t height;
    uint64_t byte_capacity;  /* bytes actually writable at data; must cover width*height */
} IRMetricHostMask;

/* Caller-owned named scalar output; io_key is the declared suffix (e.g. ".mean_dn").
 * unit is an optional expectation: when non-NULL it must equal the plugin's declared unit,
 * otherwise the call is rejected; NULL accepts whatever the plugin declared. */
typedef struct IRMetricHostScalar {
    const char *io_key;
    const char *unit;
    double value;            /* written only on success */
} IRMetricHostScalar;

typedef struct IRMetricHostRunOptions {
    int32_t struct_size;     /* sizeof(IRMetricHostRunOptions) */
    const char *method_name; /* e.g. "plugin:example.mean_dn" */
    const char *params_json; /* plugin-defined parameters only; NULL means "{}" */
    IRGeometry geometry;
    const IRMetricHostInput *inputs;
    uint32_t input_count;
    IRMetricHostMap *maps;   /* caller-owned array; may be NULL when map_capacity == 0 */
    uint32_t map_capacity;
    IRMetricHostMask *masks; /* caller-owned array; may be NULL when mask_capacity == 0 */
    uint32_t mask_capacity;
    IRMetricHostScalar *scalars;
    uint32_t scalar_capacity;
    uint64_t max_bytes;      /* 0 = host default; caps the total output scratch budget */
    /* Synchronous cancellation probe, called on the calling thread between host callbacks.
     * Must not be re-entrant: do not call IR_MetricHostRun/IR_MetricHostClose for the same host
     * (or any other callback) from inside the probe. Runs are serialized per handle with a
     * non-recursive lock, so re-entering would deadlock rather than recurse. */
    int32_t (*is_cancelled)(void *ctx);
    void *cancel_ctx;
} IRMetricHostRunOptions;

typedef struct IRMetricHostRunResult {
    int32_t struct_size;     /* sizeof(IRMetricHostRunResult) */
    uint32_t maps_written;
    uint32_t masks_written;
    uint32_t scalars_written;
    uint64_t bytes_used;
} IRMetricHostRunResult;

/* Loads the plugin file; on failure returns IRStatus and fills err (UTF-8). */
IR_METRIC_HOST_API int32_t IR_MetricHostOpen(const IRMetricHostOptions *options,
                                             IRMetricHost **out_host,
                                             char *err, int32_t err_bytes)
    IR_METRIC_HOST_NOEXCEPT;

/* Releases the handle and its library reference. NULL is accepted and does nothing.
 * Must not overlap IR_MetricHostRun on the same handle from another thread. */
IR_METRIC_HOST_API void IR_MetricHostClose(IRMetricHost *host) IR_METRIC_HOST_NOEXCEPT;

/* Runs one method. On success fills *result and publishes caller buffers; on any failure or
 * cancellation the caller buffers and *result counters are left untouched (zeroed). */
IR_METRIC_HOST_API int32_t IR_MetricHostRun(IRMetricHost *host,
                                            const IRMetricHostRunOptions *options,
                                            IRMetricHostRunResult *result,
                                            char *err, int32_t err_bytes)
    IR_METRIC_HOST_NOEXCEPT;

#ifdef __cplusplus
}
#endif

#endif
