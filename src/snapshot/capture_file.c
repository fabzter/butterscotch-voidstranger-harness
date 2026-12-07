#include "snapshot/capture_file.h"

#include "runner.h"
#include "ini.h"
#include "snapshot/capture_common.h"

#include <stdlib.h>

static bool capture_file_copy_ini(const IniFile* src, VssnapFileIni* out, CaptureInstancesError* error) {
    if (src == nullptr) return true;
    if (src->count < 0) {
        return capture_common_error(error, CAPTURE_INSTANCES_ERROR_INCONSISTENT_STATE,
            "IniFile negative section count");
    }
    out->sectionCount = (uint32_t)src->count;
    if (out->sectionCount != 0) {
        out->sections = (VssnapFileIniSection*)calloc(out->sectionCount, sizeof(*out->sections));
        if (out->sections == nullptr) {
            return capture_common_error(error, CAPTURE_INSTANCES_ERROR_OUT_OF_MEMORY,
                "INI section allocation failed");
        }
    }
    for (uint32_t si = 0; si < out->sectionCount; si++) {
        const IniSection* section = &src->sections[si];
        VssnapFileIniSection* outSection = &out->sections[si];
        outSection->name = capture_common_copy_string(section->name, &outSection->nameLength);
        if (outSection->name == nullptr) {
            return capture_common_error(error, CAPTURE_INSTANCES_ERROR_OUT_OF_MEMORY,
                "INI section name allocation failed");
        }
        if (section->count < 0) {
            return capture_common_error(error, CAPTURE_INSTANCES_ERROR_INCONSISTENT_STATE,
                "INI negative key count");
        }
        outSection->keyCount = (uint32_t)section->count;
        if (outSection->keyCount != 0) {
            outSection->keys = (VssnapFileIniKey*)calloc(outSection->keyCount, sizeof(*outSection->keys));
            if (outSection->keys == nullptr) {
                return capture_common_error(error, CAPTURE_INSTANCES_ERROR_OUT_OF_MEMORY,
                    "INI key allocation failed");
            }
        }
        for (uint32_t ki = 0; ki < outSection->keyCount; ki++) {
            VssnapFileIniKey* outKey = &outSection->keys[ki];
            outKey->key = capture_common_copy_string(section->keys[ki], &outKey->keyLength);
            outKey->value = capture_common_copy_string(section->values[ki], &outKey->valueLength);
            if (outKey->key == nullptr || outKey->value == nullptr) {
                return capture_common_error(error, CAPTURE_INSTANCES_ERROR_OUT_OF_MEMORY,
                    "INI key/value allocation failed");
            }
        }
    }
    return true;
}

static bool capture_file_fill_state(const IniFile* ini, const char* path, bool dirty, bool cached,
                                    VssnapFileIniState* out, CaptureInstancesError* error) {
    out->present = ini != nullptr ? 1 : 0;
    out->dirty = dirty ? 1 : 0;
    out->pathPresent = path != nullptr ? 1 : 0;
    if (cached && dirty) {
        return capture_common_error(error, CAPTURE_INSTANCES_ERROR_INCONSISTENT_STATE,
            "cachedIniDirty-like state is impossible: cached INI is never dirty");
    }
    if (path != nullptr) {
        out->path = capture_common_copy_string(path, &out->pathLength);
        if (out->path == nullptr) {
            return capture_common_error(error, CAPTURE_INSTANCES_ERROR_OUT_OF_MEMORY,
                "INI path allocation failed");
        }
    }
    return capture_file_copy_ini(ini, &out->ini, error);
}

bool capture_file(struct Runner* runner, uint8_t** outFileBytes, size_t* outFileLen,
                  CaptureInstancesError* error) {
    if (outFileBytes == nullptr || outFileLen == nullptr) {
        return capture_common_error(error, CAPTURE_INSTANCES_ERROR_INVALID_ARGUMENT, "FILE output arguments are null");
    }
    *outFileBytes = nullptr;
    *outFileLen = 0;
    if (runner == nullptr) {
        return capture_common_error(error, CAPTURE_INSTANCES_ERROR_INVALID_ARGUMENT, "FILE runner is null");
    }

    VssnapFile* file = (VssnapFile*)calloc(1, sizeof(*file));
    if (file == nullptr) {
        return capture_common_error(error, CAPTURE_INSTANCES_ERROR_OUT_OF_MEMORY, "FILE allocation failed");
    }
    bool ok = capture_file_fill_state(runner->currentIni, runner->currentIniPath, runner->currentIniDirty,
        false, &file->current, error) &&
        capture_file_fill_state(runner->cachedIni, runner->cachedIniPath, false, true, &file->cached, error);
    if (ok) {
        const char* invalid = vssnap_file_validate_wire_shape(file);
        if (invalid != nullptr) {
            ok = capture_common_error(error, CAPTURE_INSTANCES_ERROR_INCONSISTENT_STATE,
                "FILE wire validation failed: %s", invalid);
        }
    }
    if (ok) {
        VssnapWireWriter writer;
        vssnap_wire_writer_init(&writer);
        if (!vssnap_file_encode_wire(file, &writer)) {
            vssnap_wire_writer_free(&writer);
            ok = capture_common_error(error, CAPTURE_INSTANCES_ERROR_WIRE, "FILE wire encode failed");
        } else {
            ok = capture_common_finish_writer(&writer, outFileBytes, outFileLen, error, "FILE");
        }
    }
    vssnap_file_free(file);
    return ok;
}
