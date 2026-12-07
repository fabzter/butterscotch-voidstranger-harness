#include "snapshot/capture_time.h"

#include "runner.h"
#include "snapshot/capture_common.h"

#include <math.h>
#include <stdlib.h>

bool capture_time(struct Runner* runner, uint8_t** outTimeBytes, size_t* outTimeLen,
                  CaptureInstancesError* error) {
    if (outTimeBytes == nullptr || outTimeLen == nullptr) {
        return capture_common_error(error, CAPTURE_INSTANCES_ERROR_INVALID_ARGUMENT, "TIME output arguments are null");
    }
    *outTimeBytes = nullptr;
    *outTimeLen = 0;
    if (runner == nullptr) {
        return capture_common_error(error, CAPTURE_INSTANCES_ERROR_INVALID_ARGUMENT, "TIME runner is null");
    }

    VssnapTime timeValue;
    memset(&timeValue, 0, sizeof(timeValue));
    timeValue.deltaTime = runner->deltaTime;
    timeValue.osTimeMs = Runner_osTimeMs(runner);
    timeValue.sessionTimeNanos = Runner_sessionTimeNanos(runner);
    for (size_t i = 0; i < VSSNAP_TIME_RANDOM_STATE_COUNT; i++) {
        timeValue.randomState[i] = runner->random.state[i];
    }
    timeValue.randomIndex = runner->random.index;
    timeValue.initialRandomSeed = runner->initialRandomSeed;
    timeValue.randomizeEntropyEnabled = runner->randomizeEntropyEnabled ? 1 : 0;
    timeValue.gameSpeedOverride = runner->gameSpeedOverride;
    timeValue.fps = runner->fps;
    timeValue.fpsReal = runner->fpsReal;

    const char* invalid = vssnap_time_validate_wire_shape(&timeValue);
    if (invalid != nullptr) {
        return capture_common_error(error, CAPTURE_INSTANCES_ERROR_INCONSISTENT_STATE,
            "TIME wire validation failed: %s", invalid);
    }
    VssnapWireWriter writer;
    vssnap_wire_writer_init(&writer);
    if (!vssnap_time_encode_wire(&timeValue, &writer)) {
        vssnap_wire_writer_free(&writer);
        return capture_common_error(error, CAPTURE_INSTANCES_ERROR_WIRE, "TIME wire encode failed");
    }
    return capture_common_finish_writer(&writer, outTimeBytes, outTimeLen, error, "TIME");
}
