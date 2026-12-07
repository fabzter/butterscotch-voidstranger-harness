#ifndef _BS_SNAPSHOT_CAPTURE_VSPC_H_
#define _BS_SNAPSHOT_CAPTURE_VSPC_H_

#include "snapshot/capture_runner.h"

struct Runner;

bool capture_vspc(struct Runner* runner, uint8_t** outVspcBytes, size_t* outVspcLen,
                  CaptureInstancesError* error);

#endif
