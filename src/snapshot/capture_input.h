#ifndef _BS_SNAPSHOT_CAPTURE_INPUT_H_
#define _BS_SNAPSHOT_CAPTURE_INPUT_H_

#include "snapshot/capture_runner.h"

struct Runner;

bool capture_input(struct Runner* runner, uint8_t** outInputBytes, size_t* outInputLen,
                   CaptureInstancesError* error);

#endif
