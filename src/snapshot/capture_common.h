#ifndef _BS_SNAPSHOT_CAPTURE_COMMON_H_
#define _BS_SNAPSHOT_CAPTURE_COMMON_H_

#include "common.h"
#include "snapshot/capture_runner.h"
#include "snapshot/vssnap_wire.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static inline bool capture_common_error(CaptureInstancesError* error, CaptureInstancesErrorCode code,
                                        const char* format, ...) {
    if (error != nullptr) {
        va_list args;
        va_start(args, format);
        vsnprintf(error->message, sizeof(error->message), format, args);
        va_end(args);
        error->message[sizeof(error->message) - 1] = '\0';
        error->code = code;
    }
    return false;
}

static inline char* capture_common_copy_string(const char* string, uint32_t* outLen) {
    if (string == nullptr) return nullptr;
    size_t len = strlen(string);
    if (len > UINT32_MAX) return nullptr;
    char* copy = (char*)malloc(len + 1u);
    if (copy == nullptr) return nullptr;
    memcpy(copy, string, len + 1u);
    if (outLen != nullptr) *outLen = (uint32_t)len;
    return copy;
}

static inline bool capture_common_finish_writer(VssnapWireWriter* writer, uint8_t** outBytes, size_t* outLen,
                                                CaptureInstancesError* error, const char* chunkName) {
    if (writer->error) {
        vssnap_wire_writer_free(writer);
        return capture_common_error(error, CAPTURE_INSTANCES_ERROR_WIRE, "%s wire writer failed", chunkName);
    }
    *outBytes = writer->bytes;
    *outLen = writer->len;
    writer->bytes = nullptr;
    writer->len = 0;
    writer->cap = 0;
    writer->error = false;
    return true;
}

#endif /* _BS_SNAPSHOT_CAPTURE_COMMON_H_ */
