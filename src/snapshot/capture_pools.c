#include "snapshot/capture_pools.h"

#include "runner.h"
#include "audio_system.h"
#include "d3d_state.h"
#include "snapshot/capture_common.h"
#include "stb_ds.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

typedef char capture_pools_wire_width_check[(VSSNAP_TIME_RANDOM_STATE_COUNT == 16) ? 1 : -1];

static bool capture_pools_count(size_t len, uint32_t* outCount) {
    if (len > UINT32_MAX) return false;
    *outCount = (uint32_t)len;
    return true;
}

static bool capture_pools_graph_error(CaptureInstancesError* error, GraphEncoder* encoder, const char* what) {
    return capture_common_error(error, CAPTURE_INSTANCES_ERROR_GRAPH,
        "%s failed in graph encoder: %s", what, GraphEncoder_error(encoder));
}

static bool capture_pools_encode_rvalue(GraphEncoder* encoder, const RValue* value, VssnapWireRValue* outWire,
                                        CaptureInstancesError* error, const char* what) {
    if (!GraphEncoder_encodeRValue(encoder, value, outWire)) {
        return capture_pools_graph_error(error, encoder, what);
    }
    return true;
}

static bool capture_pools_fill_rvalue_slot(GraphEncoder* encoder, const RValue* items, size_t count, bool freed,
                                           VssnapDscrRValuePoolSlot* outSlot, CaptureInstancesError* error,
                                           const char* poolName) {
    outSlot->freed = freed ? 1 : 0;
    if (freed) return true;
    uint32_t wireCount = 0;
    if (!capture_pools_count(count, &wireCount)) {
        return capture_common_error(error, CAPTURE_INSTANCES_ERROR_INCONSISTENT_STATE,
            "%s item count exceeds uint32 wire range", poolName);
    }
    outSlot->itemCount = wireCount;
    if (wireCount == 0) return true;
    outSlot->items = (VssnapWireRValue*)calloc(wireCount, sizeof(*outSlot->items));
    if (outSlot->items == nullptr) {
        return capture_common_error(error, CAPTURE_INSTANCES_ERROR_OUT_OF_MEMORY,
            "%s item allocation failed", poolName);
    }
    for (uint32_t i = 0; i < wireCount; i++) {
        if (!capture_pools_encode_rvalue(encoder, &items[i], &outSlot->items[i], error, poolName)) return false;
    }
    return true;
}

static bool capture_pools_fill_ds_arrays(Runner* runner, GraphEncoder* encoder, VssnapDscr* dscr,
                                         CaptureInstancesError* error) {
    size_t listCount = (size_t)arrlen(runner->dsListPool);
    size_t queueCount = (size_t)arrlen(runner->dsQueuePool);
    size_t stackCount = (size_t)arrlen(runner->dsStackPool);
    size_t priorityCount = (size_t)arrlen(runner->dsPriorityPool);
    size_t gridCount = (size_t)arrlen(runner->dsGridPool);
    size_t mapCount = (size_t)arrlen(runner->dsMapPool);
    if (!capture_pools_count(listCount, &dscr->dsListCount) ||
        !capture_pools_count(queueCount, &dscr->dsQueueCount) ||
        !capture_pools_count(stackCount, &dscr->dsStackCount) ||
        !capture_pools_count(priorityCount, &dscr->dsPriorityCount) ||
        !capture_pools_count(gridCount, &dscr->dsGridCount) ||
        !capture_pools_count(mapCount, &dscr->dsMapCount)) {
        return capture_common_error(error, CAPTURE_INSTANCES_ERROR_INCONSISTENT_STATE,
            "ds pool count exceeds uint32 wire range");
    }
    if (dscr->dsListCount != 0) dscr->dsLists = (VssnapDscrRValuePoolSlot*)calloc(dscr->dsListCount, sizeof(*dscr->dsLists));
    if (dscr->dsQueueCount != 0) dscr->dsQueues = (VssnapDscrRValuePoolSlot*)calloc(dscr->dsQueueCount, sizeof(*dscr->dsQueues));
    if (dscr->dsStackCount != 0) dscr->dsStacks = (VssnapDscrRValuePoolSlot*)calloc(dscr->dsStackCount, sizeof(*dscr->dsStacks));
    if (dscr->dsPriorityCount != 0) dscr->dsPriorities = (VssnapDscrDsPrioritySlot*)calloc(dscr->dsPriorityCount, sizeof(*dscr->dsPriorities));
    if (dscr->dsGridCount != 0) dscr->dsGrids = (VssnapDscrDsGridSlot*)calloc(dscr->dsGridCount, sizeof(*dscr->dsGrids));
    if (dscr->dsMapCount != 0) dscr->dsMaps = (VssnapDscrDsMapSlot*)calloc(dscr->dsMapCount, sizeof(*dscr->dsMaps));
    if ((dscr->dsListCount != 0 && dscr->dsLists == nullptr) ||
        (dscr->dsQueueCount != 0 && dscr->dsQueues == nullptr) ||
        (dscr->dsStackCount != 0 && dscr->dsStacks == nullptr) ||
        (dscr->dsPriorityCount != 0 && dscr->dsPriorities == nullptr) ||
        (dscr->dsGridCount != 0 && dscr->dsGrids == nullptr) ||
        (dscr->dsMapCount != 0 && dscr->dsMaps == nullptr)) {
        return capture_common_error(error, CAPTURE_INSTANCES_ERROR_OUT_OF_MEMORY, "DSCR pool allocation failed");
    }

    for (uint32_t i = 0; i < dscr->dsListCount; i++) {
        const DsList* slot = &runner->dsListPool[i];
        if (!capture_pools_fill_rvalue_slot(encoder, slot->items, (size_t)arrlen(slot->items), slot->freed,
            &dscr->dsLists[i], error, "dsList")) return false;
    }
    for (uint32_t i = 0; i < dscr->dsQueueCount; i++) {
        const DsQueue* slot = &runner->dsQueuePool[i];
        if (!capture_pools_fill_rvalue_slot(encoder, slot->items, (size_t)arrlen(slot->items), slot->freed,
            &dscr->dsQueues[i], error, "dsQueue")) return false;
    }
    for (uint32_t i = 0; i < dscr->dsStackCount; i++) {
        const DsStack* slot = &runner->dsStackPool[i];
        if (!capture_pools_fill_rvalue_slot(encoder, slot->items, (size_t)arrlen(slot->items), slot->freed,
            &dscr->dsStacks[i], error, "dsStack")) return false;
    }
    for (uint32_t i = 0; i < dscr->dsPriorityCount; i++) {
        const DsPriority* slot = &runner->dsPriorityPool[i];
        VssnapDscrDsPrioritySlot* out = &dscr->dsPriorities[i];
        out->freed = slot->freed ? 1 : 0;
        if (!slot->freed) {
            size_t count = (size_t)arrlen(slot->items);
            if (!capture_pools_count(count, &out->itemCount)) {
                return capture_common_error(error, CAPTURE_INSTANCES_ERROR_INCONSISTENT_STATE,
                    "dsPriority item count exceeds uint32 wire range");
            }
            if (out->itemCount != 0) {
                out->items = (VssnapDscrDsPriorityItem*)calloc(out->itemCount, sizeof(*out->items));
                if (out->items == nullptr) {
                    return capture_common_error(error, CAPTURE_INSTANCES_ERROR_OUT_OF_MEMORY,
                        "dsPriority item allocation failed");
                }
                for (uint32_t j = 0; j < out->itemCount; j++) {
                    out->items[j].depth = slot->items[j].depth;
                    if (!capture_pools_encode_rvalue(encoder, &slot->items[j].item, &out->items[j].item,
                        error, "dsPriority")) return false;
                }
            }
        }
    }
    for (uint32_t i = 0; i < dscr->dsGridCount; i++) {
        const DsGrid* slot = &runner->dsGridPool[i];
        VssnapDscrDsGridSlot* out = &dscr->dsGrids[i];
        out->freed = slot->freed ? 1 : 0;
        out->width = slot->width;
        out->height = slot->height;
        if (!slot->freed) {
            if (slot->width < 0 || slot->height < 0) {
                return capture_common_error(error, CAPTURE_INSTANCES_ERROR_INCONSISTENT_STATE,
                    "live dsGrid slot %u has negative dimensions", i);
            }
            uint64_t cells = (uint64_t)(uint32_t)slot->width * (uint64_t)(uint32_t)slot->height;
            out->cellCount = cells;
            if (cells > SIZE_MAX / sizeof(VssnapWireRValue)) {
                return capture_common_error(error, CAPTURE_INSTANCES_ERROR_INCONSISTENT_STATE,
                    "dsGrid cell count exceeds host allocation range");
            }
            if (cells != 0) {
                out->cells = (VssnapWireRValue*)calloc((size_t)cells, sizeof(*out->cells));
                if (out->cells == nullptr) {
                    return capture_common_error(error, CAPTURE_INSTANCES_ERROR_OUT_OF_MEMORY,
                        "dsGrid cell allocation failed");
                }
                if (slot->items == nullptr) {
                    return capture_common_error(error, CAPTURE_INSTANCES_ERROR_INCONSISTENT_STATE,
                        "live dsGrid slot %u has null cells", i);
                }
                for (uint64_t j = 0; j < cells; j++) {
                    if (!capture_pools_encode_rvalue(encoder, &slot->items[j], &out->cells[j], error, "dsGrid")) return false;
                }
            }
        }
    }
    for (uint32_t i = 0; i < dscr->dsMapCount; i++) {
        const DsMapEntry* map = runner->dsMapPool[i];
        VssnapDscrDsMapSlot* out = &dscr->dsMaps[i];
        size_t count = map == nullptr ? 0 : (size_t)shlen(map);
        if (!capture_pools_count(count, &out->entryCount)) {
            return capture_common_error(error, CAPTURE_INSTANCES_ERROR_INCONSISTENT_STATE,
                "dsMap entry count exceeds uint32 wire range");
        }
        if (out->entryCount != 0) {
            out->entries = (VssnapDscrDsMapEntry*)calloc(out->entryCount, sizeof(*out->entries));
            if (out->entries == nullptr) {
                return capture_common_error(error, CAPTURE_INSTANCES_ERROR_OUT_OF_MEMORY,
                    "dsMap entry allocation failed");
            }
            for (uint32_t j = 0; j < out->entryCount; j++) {
                out->entries[j].key = capture_common_copy_string(map[j].key, &out->entries[j].keyLength);
                if (out->entries[j].key == nullptr) {
                    return capture_common_error(error, CAPTURE_INSTANCES_ERROR_OUT_OF_MEMORY,
                        "dsMap key allocation failed");
                }
                if (!capture_pools_encode_rvalue(encoder, &map[j].value, &out->entries[j].value,
                    error, "dsMap")) return false;
            }
        }
    }
    return true;
}

static bool capture_pools_fill_buffers(Runner* runner, VssnapDscr* dscr, CaptureInstancesError* error) {
    size_t count = (size_t)arrlen(runner->gmlBufferPool);
    if (!capture_pools_count(count, &dscr->bufferCount)) {
        return capture_common_error(error, CAPTURE_INSTANCES_ERROR_INCONSISTENT_STATE,
            "buffer count exceeds uint32 wire range");
    }
    if (dscr->bufferCount != 0) {
        dscr->buffers = (VssnapDscrBufferSlot*)calloc(dscr->bufferCount, sizeof(*dscr->buffers));
        if (dscr->buffers == nullptr) {
            return capture_common_error(error, CAPTURE_INSTANCES_ERROR_OUT_OF_MEMORY, "buffer allocation failed");
        }
    }
    for (uint32_t i = 0; i < dscr->bufferCount; i++) {
        const GmlBuffer* src = &runner->gmlBufferPool[i];
        VssnapDscrBufferSlot* out = &dscr->buffers[i];
        out->isValid = src->isValid ? 1 : 0;
        out->size = src->size;
        out->position = src->position;
        out->usedSize = src->usedSize;
        out->alignment = src->alignment;
        out->type = src->type;
        if (src->isValid) {
            if (src->size < 0 || (src->size != 0 && src->data == nullptr)) {
                return capture_common_error(error, CAPTURE_INSTANCES_ERROR_INCONSISTENT_STATE,
                    "valid buffer slot %u has invalid size/data", i);
            }
            out->byteLength = (uint64_t)(uint32_t)src->size;
            if (out->byteLength != 0) {
                out->bytes = (uint8_t*)malloc((size_t)out->byteLength);
                if (out->bytes == nullptr) {
                    return capture_common_error(error, CAPTURE_INSTANCES_ERROR_OUT_OF_MEMORY,
                        "buffer byte allocation failed");
                }
                memcpy(out->bytes, src->data, (size_t)out->byteLength);
            }
        }
    }
    return true;
}

static bool capture_pools_fill_mp_grids(Runner* runner, VssnapDscr* dscr, CaptureInstancesError* error) {
    size_t count = (size_t)arrlen(runner->mpGridPool);
    if (!capture_pools_count(count, &dscr->mpGridCount)) {
        return capture_common_error(error, CAPTURE_INSTANCES_ERROR_INCONSISTENT_STATE,
            "mpGrid count exceeds uint32 wire range");
    }
    if (dscr->mpGridCount != 0) {
        dscr->mpGrids = (VssnapDscrMpGridSlot*)calloc(dscr->mpGridCount, sizeof(*dscr->mpGrids));
        if (dscr->mpGrids == nullptr) {
            return capture_common_error(error, CAPTURE_INSTANCES_ERROR_OUT_OF_MEMORY, "mpGrid allocation failed");
        }
    }
    for (uint32_t i = 0; i < dscr->mpGridCount; i++) {
        const MpGrid* src = &runner->mpGridPool[i];
        VssnapDscrMpGridSlot* out = &dscr->mpGrids[i];
        out->inUse = src->inUse ? 1 : 0;
        out->left = src->left;
        out->top = src->top;
        out->hcells = src->hcells;
        out->vcells = src->vcells;
        out->cellWidth = src->cellWidth;
        out->cellHeight = src->cellHeight;
        if (src->inUse) {
            if (src->hcells <= 0 || src->vcells <= 0 || src->cells == nullptr) {
                return capture_common_error(error, CAPTURE_INSTANCES_ERROR_INCONSISTENT_STATE,
                    "live mpGrid slot %u has invalid dimensions/cells", i);
            }
            uint64_t cells = (uint64_t)(uint32_t)src->hcells * (uint64_t)(uint32_t)src->vcells;
            if (cells > SIZE_MAX) {
                return capture_common_error(error, CAPTURE_INSTANCES_ERROR_INCONSISTENT_STATE,
                    "mpGrid cell count exceeds host range");
            }
            out->cellCount = cells;
            out->cells = (uint8_t*)malloc((size_t)cells);
            if (out->cells == nullptr) {
                return capture_common_error(error, CAPTURE_INSTANCES_ERROR_OUT_OF_MEMORY,
                    "mpGrid cell allocation failed");
            }
            memcpy(out->cells, src->cells, (size_t)cells);
        }
    }
    return true;
}

bool capture_pools(Runner* runner, GraphEncoder* encoder,
                   uint8_t** outDscrBytes, size_t* outDscrLen,
                   CaptureInstancesError* error) {
    if (outDscrBytes == nullptr || outDscrLen == nullptr) {
        return capture_common_error(error, CAPTURE_INSTANCES_ERROR_INVALID_ARGUMENT, "DSCR output arguments are null");
    }
    *outDscrBytes = nullptr;
    *outDscrLen = 0;
    if (runner == nullptr || encoder == nullptr) {
        return capture_common_error(error, CAPTURE_INSTANCES_ERROR_INVALID_ARGUMENT, "DSCR runner/encoder is null");
    }

    VssnapDscr* dscr = (VssnapDscr*)calloc(1, sizeof(*dscr));
    if (dscr == nullptr) {
        return capture_common_error(error, CAPTURE_INSTANCES_ERROR_OUT_OF_MEMORY, "DSCR allocation failed");
    }
    bool ok = capture_pools_fill_ds_arrays(runner, encoder, dscr, error) &&
        capture_pools_fill_buffers(runner, dscr, error) &&
        capture_pools_fill_mp_grids(runner, dscr, error);
    if (ok) {
        const char* invalid = vssnap_dscr_validate_wire_shape(dscr);
        if (invalid != nullptr) {
            ok = capture_common_error(error, CAPTURE_INSTANCES_ERROR_INCONSISTENT_STATE,
                "DSCR wire validation failed: %s", invalid);
        }
    }
    if (ok) {
        VssnapWireWriter writer;
        vssnap_wire_writer_init(&writer);
        if (!vssnap_dscr_encode_wire(dscr, &writer)) {
            vssnap_wire_writer_free(&writer);
            ok = capture_common_error(error, CAPTURE_INSTANCES_ERROR_WIRE, "DSCR wire encode failed");
        } else {
            ok = capture_common_finish_writer(&writer, outDscrBytes, outDscrLen, error, "DSCR");
        }
    }
    vssnap_dscr_free(dscr);
    return ok;
}

static bool capture_unsupported_instance_physics(const Runner* runner) {
    for (size_t i = 0; i < (size_t)arrlen(runner->instances); i++) {
        if (runner->instances[i] != nullptr && runner->instances[i]->physicsBody != nullptr) return true;
    }
    if (runner->savedRoomStates != nullptr && runner->dataWin != nullptr) {
        for (uint32_t room = 0; room < runner->dataWin->room.count; room++) {
            const SavedRoomState* state = &runner->savedRoomStates[room];
            for (size_t i = 0; i < (size_t)arrlen(state->instances); i++) {
                if (state->instances[i] != nullptr && state->instances[i]->physicsBody != nullptr) return true;
            }
        }
    }
    return false;
}

const char* capture_unsupported_find_active(const Runner* runner) {
    if (runner == nullptr) return "runner null";
    if (runner->physics != nullptr) return "physics runner->physics active";
    if (runner->physicsResources != nullptr) return "physicsResources active";
    if (runner->physicsRooms != nullptr) {
        if (runner->dataWin == nullptr) return "physicsRooms active without dataWin bounds";
        for (uint32_t i = 0; i < runner->dataWin->room.count; i++) {
            if (runner->physicsRooms[i] != nullptr) return "physicsRooms active world";
        }
    }
    if (capture_unsupported_instance_physics(runner)) return "physicsBody active on live/saved instance";

    if (arrlen(runner->particleSystemPool) != 0) return "particles particleSystemPool nonempty";
    if (arrlen(runner->particleTypePool) != 0) return "particles particleTypePool nonempty";

    if (arrlen(runner->vertexFormats) != 0) return "vertex vertexFormats nonempty";
    if (runner->newVertexFormat != nullptr) return "vertex newVertexFormat active";
    if (arrlen(runner->vertexBuffers) != 0) return "vertex vertexBuffers nonempty";
    if (runner->vertexFormatBit != 0) return "vertexFormatBit nonzero";
    if (runner->currentVertexFormatId != 1) return "currentVertexFormatId != idle sentinel 1";
    if (runner->vertexBufferCount != 0) return "vertexBufferCount nonzero";

    if (runner->asyncBufferGroupActive) return "asyncBufferGroupActive true";
    if (arrlen(runner->asyncSaveLoadQueue) != 0) return "asyncSaveLoadQueue nonempty";
    if (runner->asyncBufferGroupName != nullptr) return "asyncBufferGroupName active";
    if (arrlen(runner->asyncBufferGroupOps) != 0) return "asyncBufferGroupOps nonempty";
    if (runner->xboxAccountPickerPendingId != -1) return "xboxAccountPickerPendingId != idle sentinel -1";
    if (runner->xboxAccountPickerPadIndex != 0) return "xboxAccountPickerPadIndex nonzero";

    if (arrlen(runner->callLaterEntries) != 0) return "call_later callLaterEntries nonempty";

    if (arrlen(runner->audioEmitters) != 0) return "audio audioEmitters nonempty";
    if (runner->audioSystem != nullptr && runner->audioSystem->vtable != nullptr &&
        runner->audioSystem->vtable->hasActiveStreams != nullptr &&
        runner->audioSystem->vtable->hasActiveStreams(runner->audioSystem)) {
        return "audio hasActiveStreams true";
    }
    if (runner->audioSystem != nullptr && runner->audioSystem->fmodSystem != nullptr) return "audio fmodSystem active";

    for (size_t i = 0; i < MAX_OPEN_TEXT_FILES; i++) {
        if (runner->openTextFiles[i].isOpen) return "openTextFiles open handle";
    }
    for (size_t i = 0; i < MAX_OPEN_BINARY_FILES; i++) {
        if (runner->openBinaryFiles[i].isOpen) return "openBinaryFiles open handle";
    }
    if (arrlen(runner->fileFindResults) != 0 || runner->fileFindPosition != 0) return "file_find enumeration active";

    const char* d3dReason = nullptr;
    if (runner->renderer != nullptr && D3DState_hasNontrivial(runner->renderer, &d3dReason)) {
        return d3dReason != nullptr ? d3dReason : "d3d nontrivial";
    }
    return nullptr;
}
