#ifndef _BS_SNAPSHOT_CAPTURE_TIME_H_
#define _BS_SNAPSHOT_CAPTURE_TIME_H_

#include "snapshot/capture_runner.h"

struct Runner;

bool capture_time(struct Runner* runner, uint8_t** outTimeBytes, size_t* outTimeLen,
                  CaptureInstancesError* error);

#endif
