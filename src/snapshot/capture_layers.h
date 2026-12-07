#ifndef _BS_SNAPSHOT_CAPTURE_LAYERS_H_
#define _BS_SNAPSHOT_CAPTURE_LAYERS_H_

#include "snapshot/capture_runner.h"

struct Runner;

bool capture_layers(struct Runner* runner, GraphEncoder* encoder,
                    uint8_t** outRoomBytes, size_t* outRoomLen,
                    CaptureInstancesError* error);

#endif
