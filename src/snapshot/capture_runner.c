#include "snapshot/capture_runner.h"

#include "runner.h"
#include "stb_ds.h"
#include "vm.h"

#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef char capture_inst_surface_stack_width_check[
    (MAX_SURFACES == VSSNAP_INST_SURFACE_STACK_LEN) ? 1 : -1];

static bool capture_inst_error(CaptureInstancesError* error, CaptureInstancesErrorCode code,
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

static bool capture_inst_graph_error(CaptureInstancesError* error, GraphEncoder* encoder,
                                     const char* operation) {
    return capture_inst_error(error, CAPTURE_INSTANCES_ERROR_GRAPH,
        "%s failed in graph encoder: %s", operation, GraphEncoder_error(encoder));
}

static const char* capture_inst_find_quiescence_violation(Runner* runner, VMContext* vm) {
#define CAPTURE_INST_QUIESCENCE(cond, predicate) do { \
    if (!(cond)) return predicate; \
} while (0)

    CAPTURE_INST_QUIESCENCE(vm->stack.top == 0, "stack.top == 0");
    CAPTURE_INST_QUIESCENCE(vm->envStack == nullptr, "envStack == nullptr");
#ifdef ENABLE_WAD17
    CAPTURE_INST_QUIESCENCE(vm->exceptionHandlerStackTop == 0, "exceptionHandlerStackTop == 0");
#endif
    CAPTURE_INST_QUIESCENCE(arrlen(runner->instanceSnapshots) == 0, "instanceSnapshots empty");
#ifdef ENABLE_WAD17
    CAPTURE_INST_QUIESCENCE(vm->exception == nullptr, "exception == nullptr");
    CAPTURE_INST_QUIESCENCE(vm->parkedException == nullptr, "parkedException == nullptr");
#endif
    CAPTURE_INST_QUIESCENCE(runner->shouldExit == false, "shouldExit == false");
    CAPTURE_INST_QUIESCENCE(runner->inGuiPass == false, "inGuiPass == false");
    CAPTURE_INST_QUIESCENCE(vm->savearefBalance == 0, "savearefBalance == 0");
    CAPTURE_INST_QUIESCENCE(runner->deferInstanceDepthChanges == false, "deferInstanceDepthChanges == false");
    CAPTURE_INST_QUIESCENCE(arrlen(runner->deferredInstanceDepthChanges) == 0, "deferredInstanceDepthChanges empty");
    CAPTURE_INST_QUIESCENCE(runner->pendingWorkingDirectory == nullptr, "pendingWorkingDirectory == nullptr");
    CAPTURE_INST_QUIESCENCE(runner->pendingLaunchParameters == nullptr, "pendingLaunchParameters == nullptr");
    CAPTURE_INST_QUIESCENCE(runner->pendingRoom == -1, "pendingRoom == -1");
    CAPTURE_INST_QUIESCENCE(arrlen(runner->eventDispatchInstances) == 0, "eventDispatchInstances empty");
    CAPTURE_INST_QUIESCENCE(vm->currentCallFrame == nullptr, "currentCallFrame == nullptr");

#undef CAPTURE_INST_QUIESCENCE
    return nullptr;
}

static bool capture_inst_check_quiescence(Runner* runner, VMContext* vm, CaptureInstancesError* error) {
    const char* violation = capture_inst_find_quiescence_violation(runner, vm);
    if (violation != nullptr) {
        return capture_inst_error(error, CAPTURE_INSTANCES_ERROR_QUIESCENCE,
            "quiescence predicate failed: %s", violation);
    }

    if (runner->audioOutputSuppressed) {
        return capture_inst_error(error, CAPTURE_INSTANCES_ERROR_INCONSISTENT_STATE,
            "fixed capture invariant failed: audioOutputSuppressed == false");
    }
    if (arrlen(runner->observedRandomizeSeeds) != 0) {
        return capture_inst_error(error, CAPTURE_INSTANCES_ERROR_INCONSISTENT_STATE,
            "fixed capture invariant failed: observedRandomizeSeeds empty");
    }
    return true;
}

const char* capture_instances_check_quiescence(Runner* runner) {
    if (runner == nullptr) return "runner == nullptr";
    VMContext* vm = runner->vmContext;
    if (vm == nullptr) return "vmContext == nullptr";
    const char* violation = capture_inst_find_quiescence_violation(runner, vm);
    if (violation != nullptr) return violation;
    if (runner->audioOutputSuppressed) return "audioOutputSuppressed == false";
    if (arrlen(runner->observedRandomizeSeeds) != 0) return "observedRandomizeSeeds empty";
    return nullptr;
}

static int capture_inst_compare_bytes(const char* a, size_t aLen, const char* b, size_t bLen) {
    size_t common = aLen < bLen ? aLen : bLen;
    int cmp = common == 0 ? 0 : memcmp(a, b, common);
    if (cmp != 0) return cmp;
    if (aLen < bLen) return -1;
    if (aLen > bLen) return 1;
    return 0;
}

static int capture_inst_dynamic_compare(const void* lhs, const void* rhs) {
    const VssnapInstDynamicVar* a = (const VssnapInstDynamicVar*)lhs;
    const VssnapInstDynamicVar* b = (const VssnapInstDynamicVar*)rhs;
    if (a->varId < b->varId) return -1;
    if (a->varId > b->varId) return 1;
    return 0;
}

static int capture_inst_disabled_compare(const void* lhs, const void* rhs) {
    const VssnapInstDisabledObject* a = (const VssnapInstDisabledObject*)lhs;
    const VssnapInstDisabledObject* b = (const VssnapInstDisabledObject*)rhs;
    return capture_inst_compare_bytes(a->key, a->keyLength, b->key, b->keyLength);
}

static char* capture_inst_copy_string(const char* string, uint32_t* outLen) {
    if (string == nullptr) return nullptr;
    size_t len = strlen(string);
    if (len > UINT32_MAX) return nullptr;
    char* copy = (char*) malloc(len + 1u);
    if (copy == nullptr) return nullptr;
    memcpy(copy, string, len + 1u);
    if (outLen != nullptr) *outLen = (uint32_t) len;
    return copy;
}

static bool capture_inst_base_dynamic_var_id(DataWin* dataWin, int32_t* outBase) {
    int32_t maxVarId = 0;
    for (uint32_t i = 0; i < dataWin->vari.variableCount; i++) {
        int32_t varId = dataWin->vari.variables[i].varID;
        if (varId >= 0 && varId > maxVarId) maxVarId = varId;
    }
    if (maxVarId == INT32_MAX) return false;
    *outBase = maxVarId + 1;
    return true;
}

static bool capture_inst_encode_struct_ref(GraphEncoder* encoder, Instance* inst,
                                           VssnapGraphRef* outRef,
                                           CaptureInstancesError* error, const char* operation) {
    RValue value = RValue_makeStructWeak(inst);
    VssnapWireRValue wire;
    if (!GraphEncoder_encodeRValue(encoder, &value, &wire)) {
        return capture_inst_graph_error(error, encoder, operation);
    }
    if (wire.objectRef.kind != VSSNAP_GRAPH_REF_STRUCT) {
        return capture_inst_error(error, CAPTURE_INSTANCES_ERROR_INCONSISTENT_STATE,
            "%s did not produce a STRUCT graph reference", operation);
    }
    *outRef = wire.objectRef;
    return true;
}

static bool capture_inst_fill_dynamic_vars(VMContext* vm, int32_t baseDynamicVarID,
                                           VssnapInst* inst, CaptureInstancesError* error) {
    if (vm->nextDynamicVarID < baseDynamicVarID) {
        return capture_inst_error(error, CAPTURE_INSTANCES_ERROR_INCONSISTENT_STATE,
            "nextDynamicVarID %d is below recomputed baseDynamicVarID %d",
            vm->nextDynamicVarID, baseDynamicVarID);
    }

    size_t mapCount = (size_t) shlen(vm->varNameMap);
    uint32_t filtered = 0;
    for (size_t i = 0; i < mapCount; i++) {
        if (vm->varNameMap[i].value >= baseDynamicVarID) filtered++;
    }
    inst->dynamicVarCount = filtered;
    if (filtered != 0) {
        inst->dynamicVars = (VssnapInstDynamicVar*) calloc(filtered, sizeof(*inst->dynamicVars));
        if (inst->dynamicVars == nullptr) {
            inst->dynamicVarCount = 0;
            return capture_inst_error(error, CAPTURE_INSTANCES_ERROR_OUT_OF_MEMORY,
                "dynamic variable inventory allocation failed");
        }
    }

    uint32_t out = 0;
    for (size_t i = 0; i < mapCount; i++) {
        int32_t varId = vm->varNameMap[i].value;
        if (varId < baseDynamicVarID) continue;
        if (varId >= vm->nextDynamicVarID) {
            return capture_inst_error(error, CAPTURE_INSTANCES_ERROR_INCONSISTENT_STATE,
                "dynamic varNameMap id %d is outside [baseDynamicVarID,nextDynamicVarID)", varId);
        }
        inst->dynamicVars[out].varId = varId;
        inst->dynamicVars[out].name = capture_inst_copy_string(vm->varNameMap[i].key, &inst->dynamicVars[out].nameLength);
        if (inst->dynamicVars[out].name == nullptr) {
            return capture_inst_error(error, CAPTURE_INSTANCES_ERROR_OUT_OF_MEMORY,
                "dynamic variable name copy failed");
        }
        out++;
    }
    if (filtered > 1) qsort(inst->dynamicVars, filtered, sizeof(*inst->dynamicVars), capture_inst_dynamic_compare);
    for (uint32_t i = 1; i < filtered; i++) {
        if (inst->dynamicVars[i].varId == inst->dynamicVars[i - 1].varId) {
            return capture_inst_error(error, CAPTURE_INSTANCES_ERROR_INCONSISTENT_STATE,
                "duplicate dynamic varId %d in varNameMap", inst->dynamicVars[i].varId);
        }
    }
    return true;
}

static bool capture_inst_fill_disabled_objects(Runner* runner, VssnapInst* inst,
                                               CaptureInstancesError* error) {
    size_t count = (size_t) shlen(runner->disabledObjects);
    if (count > UINT32_MAX) {
        return capture_inst_error(error, CAPTURE_INSTANCES_ERROR_INCONSISTENT_STATE,
            "disabledObjects count exceeds u32 wire width");
    }
    inst->disabledObjectCount = (uint32_t) count;
    if (count == 0) return true;
    inst->disabledObjects = (VssnapInstDisabledObject*) calloc(count, sizeof(*inst->disabledObjects));
    if (inst->disabledObjects == nullptr) {
        inst->disabledObjectCount = 0;
        return capture_inst_error(error, CAPTURE_INSTANCES_ERROR_OUT_OF_MEMORY,
            "disabledObjects inventory allocation failed");
    }
    for (size_t i = 0; i < count; i++) {
        inst->disabledObjects[i].key = capture_inst_copy_string(
            runner->disabledObjects[i].key, &inst->disabledObjects[i].keyLength);
        if (inst->disabledObjects[i].key == nullptr) {
            return capture_inst_error(error, CAPTURE_INSTANCES_ERROR_OUT_OF_MEMORY,
                "disabledObjects key copy failed");
        }
        inst->disabledObjects[i].value = runner->disabledObjects[i].value;
    }
    if (count > 1) qsort(inst->disabledObjects, count, sizeof(*inst->disabledObjects), capture_inst_disabled_compare);
    for (uint32_t i = 1; i < inst->disabledObjectCount; i++) {
        if (capture_inst_compare_bytes(inst->disabledObjects[i - 1].key, inst->disabledObjects[i - 1].keyLength,
                                       inst->disabledObjects[i].key, inst->disabledObjects[i].keyLength) == 0) {
            return capture_inst_error(error, CAPTURE_INSTANCES_ERROR_INCONSISTENT_STATE,
                "duplicate disabledObjects key '%s'", inst->disabledObjects[i].key);
        }
    }
    return true;
}

bool capture_instances(Runner* runner, GraphEncoder* encoder,
                       uint8_t** outInstBytes, size_t* outInstLen,
                       CaptureInstancesError* error) {
    if (error != nullptr) {
        error->code = CAPTURE_INSTANCES_ERROR_NONE;
        error->message[0] = '\0';
    }
    if (outInstBytes != nullptr) *outInstBytes = nullptr;
    if (outInstLen != nullptr) *outInstLen = 0;
    if (runner == nullptr || encoder == nullptr || outInstBytes == nullptr || outInstLen == nullptr) {
        return capture_inst_error(error, CAPTURE_INSTANCES_ERROR_INVALID_ARGUMENT,
            "capture_instances invalid argument");
    }
    VMContext* vm = runner->vmContext;
    DataWin* dataWin = runner->dataWin;
    if (vm == nullptr || dataWin == nullptr || vm->dataWin != dataWin || vm->runner != runner) {
        return capture_inst_error(error, CAPTURE_INSTANCES_ERROR_INVALID_ARGUMENT,
            "runner/vm/dataWin backreferences are inconsistent");
    }
    if (!capture_inst_check_quiescence(runner, vm, error)) return false;
    if (!isfinite(runner->mathEpsilon)) {
        return capture_inst_error(error, CAPTURE_INSTANCES_ERROR_INCONSISTENT_STATE,
            "required-finite INST field mathEpsilon finite check failed");
    }

    size_t liveCount = (size_t) arrlen(runner->instances);
    size_t registryCount = (size_t) arrlen(runner->structInstances);
    if (liveCount > UINT32_MAX || registryCount > UINT32_MAX || dataWin->code.count > UINT32_MAX) {
        return capture_inst_error(error, CAPTURE_INSTANCES_ERROR_INCONSISTENT_STATE,
            "inventory count exceeds u32 wire width");
    }
    for (size_t i = 0; i < liveCount; i++) {
        if (runner->instances[i] == nullptr) {
            return capture_inst_error(error, CAPTURE_INSTANCES_ERROR_INCONSISTENT_STATE,
                "null live instance at registry index %zu", i);
        }
        if (runner->instances[i]->destroyed) {
            return capture_inst_error(error, CAPTURE_INSTANCES_ERROR_INCONSISTENT_STATE,
                "destroyed instance %u present in live registry at capture boundary",
                runner->instances[i]->instanceId);
        }
    }
    for (size_t i = 0; i < registryCount; i++) {
        if (runner->structInstances[i] == nullptr) {
            return capture_inst_error(error, CAPTURE_INSTANCES_ERROR_INCONSISTENT_STATE,
                "null struct instance at registry index %zu", i);
        }
        if (runner->structInstances[i]->destroyed) {
            return capture_inst_error(error, CAPTURE_INSTANCES_ERROR_INCONSISTENT_STATE,
                "destroyed instance %u present in struct registry at capture boundary",
                runner->structInstances[i]->instanceId);
        }
    }
    if (vm->globalScopeInstance == nullptr) {
        return capture_inst_error(error, CAPTURE_INSTANCES_ERROR_INCONSISTENT_STATE,
            "globalScopeInstance is null");
    }
    if (vm->globalScopeInstance->destroyed) {
        return capture_inst_error(error, CAPTURE_INSTANCES_ERROR_INCONSISTENT_STATE,
            "destroyed instance %u present as globalScopeInstance at capture boundary",
            vm->globalScopeInstance->instanceId);
    }
    const bool staticsAvailable = dataWin->gen8.wadVersion >= 17;
    if (staticsAvailable && dataWin->code.count != 0 &&
        (vm->staticInitialized == nullptr || vm->staticStructs == nullptr)) {
        return capture_inst_error(error, CAPTURE_INSTANCES_ERROR_INCONSISTENT_STATE,
            "staticInitialized/staticStructs missing for nonempty WAD17 CODE inventory");
    }

    VssnapInst* inst = (VssnapInst*) calloc(1, sizeof(*inst));
    if (inst == nullptr) {
        return capture_inst_error(error, CAPTURE_INSTANCES_ERROR_OUT_OF_MEMORY,
            "INST inventory allocation failed");
    }
    inst->instanceCount = (uint32_t) liveCount;
    inst->structInstanceCount = (uint32_t) registryCount;
    inst->staticEntryCount = (uint32_t) dataWin->code.count;
    if (liveCount != 0) inst->instances = (VssnapGraphRef*) calloc(liveCount, sizeof(*inst->instances));
    if (registryCount != 0) inst->structInstances = (VssnapGraphRef*) calloc(registryCount, sizeof(*inst->structInstances));
    if (inst->staticEntryCount != 0) inst->staticEntries = (VssnapInstStaticEntry*) calloc(inst->staticEntryCount, sizeof(*inst->staticEntries));
    if ((liveCount != 0 && inst->instances == nullptr) ||
        (registryCount != 0 && inst->structInstances == nullptr) ||
        (inst->staticEntryCount != 0 && inst->staticEntries == nullptr)) {
        vssnap_inst_free(inst);
        return capture_inst_error(error, CAPTURE_INSTANCES_ERROR_OUT_OF_MEMORY,
            "INST inventory table allocation failed");
    }

    bool ok = false;
    for (size_t i = 0; i < liveCount; i++) {
        if (!GraphEncoder_encodeInstanceRef(encoder, runner->instances[i], &inst->instances[i])) {
            capture_inst_graph_error(error, encoder, "live instance capture");
            goto done;
        }
    }
    for (size_t i = 0; i < registryCount; i++) {
        Instance* structInstance = runner->structInstances[i];
        if (!capture_inst_encode_struct_ref(encoder, structInstance, &inst->structInstances[i], error,
                "structInstances registry capture")) goto done;
        if (!GraphEncoder_noteStructRegistryEntry(encoder, structInstance)) {
            capture_inst_graph_error(error, encoder, "structInstances registry role note");
            goto done;
        }
    }

    if (!capture_inst_encode_struct_ref(encoder, vm->globalScopeInstance, &inst->globalScopeInstance,
            error, "globalScopeInstance capture")) goto done;
    if (!GraphEncoder_noteGlobalScopeInstance(encoder, vm->globalScopeInstance)) {
        capture_inst_graph_error(error, encoder, "globalScopeInstance role note");
        goto done;
    }

    for (uint32_t i = 0; i < inst->staticEntryCount; i++) {
        VssnapInstStaticEntry* entry = &inst->staticEntries[i];
        entry->codeIndex = (int32_t) i;
        entry->staticInitialized = staticsAvailable && vm->staticInitialized[i] ? 1 : 0;
        entry->staticStruct.kind = VSSNAP_GRAPH_REF_NULL;
        entry->staticStruct.id = 0;
        Instance* staticStruct = staticsAvailable ? vm->staticStructs[i] : nullptr;
        if (staticStruct != nullptr) {
            if (staticStruct->destroyed) {
                capture_inst_error(error, CAPTURE_INSTANCES_ERROR_INCONSISTENT_STATE,
                    "destroyed instance %u present as static struct at capture boundary",
                    staticStruct->instanceId);
                goto done;
            }
            if (!capture_inst_encode_struct_ref(encoder, staticStruct, &entry->staticStruct,
                    error, "static struct capture")) goto done;
            if (!GraphEncoder_noteStaticStruct(encoder, (int32_t) i, staticStruct)) {
                capture_inst_graph_error(error, encoder, "static struct role note");
                goto done;
            }
        }
    }

    if (!capture_inst_base_dynamic_var_id(dataWin, &inst->baseDynamicVarID)) {
        capture_inst_error(error, CAPTURE_INSTANCES_ERROR_INCONSISTENT_STATE,
            "donor variable inventory overflows baseDynamicVarID");
        goto done;
    }
    inst->nextDynamicVarID = vm->nextDynamicVarID;
    if (!capture_inst_fill_dynamic_vars(vm, inst->baseDynamicVarID, inst, error)) goto done;
    if (!capture_inst_fill_disabled_objects(runner, inst, error)) goto done;

    inst->currentArrayOwnerKind = vm->currentArrayOwner == nullptr ?
        VSSNAP_WIRE_ARRAY_OWNER_NULL : VSSNAP_WIRE_ARRAY_OWNER_U64;
    inst->currentArrayOwnerToken = vm->currentArrayOwner == nullptr ?
        0 : (uint64_t) (uintptr_t) vm->currentArrayOwner;
    inst->actionRelativeFlag = vm->actionRelativeFlag ? 1 : 0;

    // lastMusicInstance and requestedMasterGain are deliberately absent here:
    // both belong to the Phase-4 AUDI owner, not the INST inventory.
    inst->paused = runner->paused ? 1 : 0;
    inst->appSurfaceEnabled = runner->appSurfaceEnabled ? 1 : 0;
    inst->appSurfaceAutoDraw = runner->appSurfaceAutoDraw ? 1 : 0;
    inst->usingAppSurface = runner->usingAppSurface ? 1 : 0;
    inst->applicationWidth = runner->applicationWidth;
    inst->applicationHeight = runner->applicationHeight;
    inst->oldApplicationWidth = runner->oldApplicationWidth;
    inst->oldApplicationHeight = runner->oldApplicationHeight;
    inst->score = runner->score;
    inst->lives = runner->lives;
    inst->health = runner->health;
    inst->mpPotMaxrot = runner->mpPotMaxrot;
    inst->mpPotStep = runner->mpPotStep;
    inst->mpPotAhead = runner->mpPotAhead;
    inst->mpPotOnSpot = runner->mpPotOnSpot ? 1 : 0;
    inst->dateTimeLocal = runner->dateTimeLocal ? 1 : 0;
    inst->mathEpsilon = runner->mathEpsilon;
    inst->collisionCompatibilityMode = runner->collisionCompatibilityMode ? 1 : 0;
    inst->guiWidth = runner->guiWidth;
    inst->guiHeight = runner->guiHeight;
    inst->currentCursor = runner->currentCursor;
    inst->cursorSprite = runner->cursorSprite;
    inst->cursorSpriteSubimage = runner->cursorSpriteSubimage;
    if (runner->windowTitle != nullptr) {
        inst->windowTitlePresent = 1;
        inst->windowTitle = capture_inst_copy_string(runner->windowTitle, &inst->windowTitleLength);
        if (inst->windowTitle == nullptr) {
            capture_inst_error(error, CAPTURE_INSTANCES_ERROR_OUT_OF_MEMORY,
                "windowTitle copy failed");
            goto done;
        }
    }
    inst->drawEnabled = runner->drawEnabled ? 1 : 0;
    inst->forceDrawDepth = runner->forceDrawDepth ? 1 : 0;
    inst->forcedDepth = runner->forcedDepth;
    inst->applyOffsetForPrimitives = runner->applyOffsetForPrimitives ? 1 : 0;
    for (size_t i = 0; i < VSSNAP_INST_SURFACE_STACK_LEN; i++) {
        inst->surfaceStack[i] = runner->surfaceStack[i];
    }
    inst->asyncLoadMapId = runner->asyncLoadMapId;
    inst->eventDataMapId = runner->eventDataMapId;
    inst->asyncBufferNextRequestId = runner->asyncBufferNextRequestId;
    inst->xboxAsyncIdCounter = runner->xboxAsyncIdCounter;
    inst->nextCallLaterId = runner->nextCallLaterId;
    inst->osType = (int32_t) runner->osType;
    inst->debugMode = runner->debugMode ? 1 : 0;
    inst->freeCamPanX = runner->freeCamPanX;
    inst->freeCamPanY = runner->freeCamPanY;
    inst->freeCamZoom = runner->freeCamZoom;
    inst->applicationSurfaceId = runner->applicationSurfaceId;
    inst->audioOutputSuppressed = 0;
    inst->observedRandomizeSeedCount = 0;
    inst->gameStartFired = runner->gameStartFired ? 1 : 0;
    inst->frameCount = (int32_t) runner->frameCount;
    inst->nextInstanceId = runner->nextInstanceId;
    inst->pendingRoom = runner->pendingRoom;

    {
        const char* validationFailure = vssnap_inst_validate_wire_shape(inst);
        if (validationFailure != nullptr) {
            capture_inst_error(error, CAPTURE_INSTANCES_ERROR_WIRE,
                "INST wire validation failed: %s", validationFailure);
            goto done;
        }

        VssnapWireWriter writer;
        vssnap_wire_writer_init(&writer);
        if (!vssnap_inst_encode_wire(inst, &writer) || writer.error) {
            vssnap_wire_writer_free(&writer);
            capture_inst_error(error, CAPTURE_INSTANCES_ERROR_WIRE,
                "INST wire encode failed after successful validation");
            goto done;
        }
        *outInstBytes = writer.bytes;
        *outInstLen = writer.len;
        ok = true;
    }

done:
    vssnap_inst_free(inst);
    return ok;
}
