#ifndef _BS_SNAPSHOT_CAPTURE_FILE_H_
#define _BS_SNAPSHOT_CAPTURE_FILE_H_

#include "snapshot/capture_runner.h"

struct Runner;

bool capture_file(struct Runner* runner, uint8_t** outFileBytes, size_t* outFileLen,
                  CaptureInstancesError* error);

#endif
