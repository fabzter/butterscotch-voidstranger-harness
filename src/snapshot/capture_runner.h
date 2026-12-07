#ifndef _BS_SNAPSHOT_CAPTURE_RUNNER_H_
#define _BS_SNAPSHOT_CAPTURE_RUNNER_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "snapshot/graph.h"

struct Runner;

#define CAPTURE_INSTANCES_ERROR_MESSAGE_CAP 256

typedef enum {
    CAPTURE_INSTANCES_ERROR_NONE = 0,
    CAPTURE_INSTANCES_ERROR_INVALID_ARGUMENT,
    CAPTURE_INSTANCES_ERROR_QUIESCENCE,
    CAPTURE_INSTANCES_ERROR_INCONSISTENT_STATE,
    CAPTURE_INSTANCES_ERROR_GRAPH,
    CAPTURE_INSTANCES_ERROR_WIRE,
    CAPTURE_INSTANCES_ERROR_OUT_OF_MEMORY
} CaptureInstancesErrorCode;

typedef struct {
    CaptureInstancesErrorCode code;
    char message[CAPTURE_INSTANCES_ERROR_MESSAGE_CAP];
} CaptureInstancesError;

/* Captures the quiescent runner/VM inventory as canonical INST chunk bytes.
 * The object payload itself is emitted into the caller-owned GraphEncoder;
 * this function deliberately does not call GraphEncoder_finish/buildGRPH.
 * On success the output bytes/length pair is malloc-owned by the caller.
 *
 * Scope is INST only: FILE/ROOM/TIME fields and AUDI-deferred music/gain
 * state are intentionally absent.
 */
bool capture_instances(struct Runner* runner, GraphEncoder* encoder,
                       uint8_t** outInstBytes, size_t* outInstLen,
                       CaptureInstancesError* error);

/* Returns a static field-named quiescence reason, or nullptr when the runner
 * is in the post-full-frame capture envelope. This is a read-only preflight;
 * capture_instances keeps its own fail-closed check as well. */
const char* capture_instances_check_quiescence(struct Runner* runner);

#endif /* _BS_SNAPSHOT_CAPTURE_RUNNER_H_ */
