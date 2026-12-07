#ifndef _BS_SNAPSHOT_CAPTURE_POOLS_H_
#define _BS_SNAPSHOT_CAPTURE_POOLS_H_

#include "snapshot/capture_runner.h"

struct Runner;

bool capture_pools(struct Runner* runner, GraphEncoder* encoder,
                   uint8_t** outDscrBytes, size_t* outDscrLen,
                   CaptureInstancesError* error);

/* Returns a static field-named reason for the first unsupported live feature
 * family, or nullptr when the runner is in the supported idle envelope. */
const char* capture_unsupported_find_active(const struct Runner* runner);

#endif
