#include "snapshot/graph_internal.h"

#include "runner.h"
#include "vm.h"

#include "int_rvalue_hashmap.h"
#include "stb_ds.h"
#include "utils.h"
#include "gettime.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define GRAPH_ENCODE_CELL_COST_BYTES UINT64_C(64)
#define GRAPH_ENCODE_OBJECT_COST_BYTES UINT64_C(256)

typedef struct {
    const void* key;
    uint32_t value;
} GraphPointerMapEntry;

typedef struct {
    char* key;
    uint32_t value;
} GraphStringMapEntry;

typedef struct {
    const GMLArray* ptr;
    uint32_t strongCount;
    VssnapWireArray wire;
    bool filled;
} EncArrayEntry;

typedef struct {
    const GMLMethod* ptr;
    uint32_t strongCount;
    VssnapWireMethod wire;
    bool filled;
} EncMethodEntry;

typedef struct {
    const Instance* ptr;
    uint32_t strongCount;
    uint32_t registryCount;
    uint32_t staticCount;
    uint32_t globalCount;
    VssnapWireInstance wire;
    bool filled;
} EncStructEntry;

typedef struct {
    const Instance* ptr;
    uint32_t registryCount;
    uint32_t staticCount;
    uint32_t globalCount;
    VssnapWireInstance wire;
    bool filled;
} EncInstanceEntry;

struct GraphEncoder {
    VMContext* vmContext;
    DataWin* dataWin;
    GraphErrorCode code;
    char error[384];
    bool finished;

    EncArrayEntry* arrays;
    EncMethodEntry* methods;
    EncStructEntry* structs;
    EncInstanceEntry* instances;
    VssnapWireString* strings;

    GraphPointerMapEntry* arrayMap;
    GraphPointerMapEntry* methodMap;
    GraphPointerMapEntry* structMap;
    GraphPointerMapEntry* instanceMap;
    GraphStringMapEntry* stringMap;

    uint64_t memoryEstimate;

    uint64_t strgLookupCount;
    uint64_t strgProbeCount;
    uint64_t strgLookupNanos;
};

static const char* graph_error_names[] = {
    "GRAPH_ERROR_NONE",
    "GRAPH_ERROR_INVALID_ARGUMENT",
    "GRAPH_ERROR_INVALID_RVALUE",
    "GRAPH_ERROR_UNSUPPORTED_OBJECT",
    "GRAPH_ERROR_BUILTIN_IDENTITY",
    "GRAPH_ERROR_REFCOUNT_MISMATCH",
    "GRAPH_ERROR_WEAK_ONLY_CLOSURE",
    "GRAPH_ERROR_DEPTH_EXCEEDED",
    "GRAPH_ERROR_RESOURCE_LIMIT",
    "GRAPH_ERROR_MALFORMED_GRPH",
    "GRAPH_ERROR_INTERNAL"
};

const char* GraphErrorCode_toString(GraphErrorCode code) {
    if (code < 0 || code > GRAPH_ERROR_INTERNAL) return "GRAPH_ERROR_UNKNOWN";
    return graph_error_names[code];
}

static bool enc_fail(GraphEncoder* enc, GraphErrorCode code, const char* fmt, ...) {
    if (enc == nullptr) return false;
    if (enc->code == GRAPH_ERROR_NONE) {
        enc->code = code;
        va_list args;
        va_start(args, fmt);
        vsnprintf(enc->error, sizeof(enc->error), fmt, args);
        va_end(args);
    }
    return false;
}

static bool enc_account(GraphEncoder* enc, uint64_t bytes) {
    if (bytes > VSSNAP_GRPH_MAX_DECODE_MEMORY_BYTES - enc->memoryEstimate) {
        return enc_fail(enc, GRAPH_ERROR_RESOURCE_LIMIT, "graph encode memory cap exceeded (%llu + %llu bytes)",
            (unsigned long long) enc->memoryEstimate, (unsigned long long) bytes);
    }
    enc->memoryEstimate += bytes;
    return true;
}

static void* enc_calloc(GraphEncoder* enc, size_t count, size_t size) {
    if (count == 0 || size == 0) return nullptr;
    if (size > SIZE_MAX / count) {
        enc_fail(enc, GRAPH_ERROR_RESOURCE_LIMIT, "allocation size overflow");
        return nullptr;
    }
    if (!enc_account(enc, (uint64_t) count * (uint64_t) size)) return nullptr;
    void* out = calloc(count, size);
    if (out == nullptr) enc_fail(enc, GRAPH_ERROR_RESOURCE_LIMIT, "allocation failed");
    return out;
}

static char* enc_strdup_bytes(GraphEncoder* enc, const char* bytes, size_t len) {
    if (!enc_account(enc, (uint64_t) len + 1u)) return nullptr;
    char* copy = (char*) malloc(len + 1u);
    if (copy == nullptr) {
        enc_fail(enc, GRAPH_ERROR_RESOURCE_LIMIT, "string allocation failed");
        return nullptr;
    }
    if (len != 0) memcpy(copy, bytes, len);
    copy[len] = '\0';
    return copy;
}

GraphEncoder* GraphEncoder_create(VMContext* vmContext, DataWin* dataWin) {
    if (dataWin == nullptr) return nullptr;
    GraphEncoder* enc = (GraphEncoder*) calloc(1, sizeof(GraphEncoder));
    if (enc == nullptr) return nullptr;
    enc->vmContext = vmContext;
    enc->dataWin = dataWin;
    enc->code = GRAPH_ERROR_NONE;
    sh_new_strdup(enc->stringMap);
    return enc;
}

static void free_wire_array_contents(VssnapWireArray* wire) {
    if (wire == nullptr) return;
    free(wire->rowLengths);
    free(wire->cells);
    wire->rowLengths = nullptr;
    wire->cells = nullptr;
}

static void free_wire_instance_contents(VssnapWireInstance* wire) {
    if (wire == nullptr) return;
    free(wire->selfVars);
    wire->selfVars = nullptr;
}

void GraphEncoder_free(GraphEncoder* enc) {
    if (enc == nullptr) return;
    repeat((uint32_t) arrlen(enc->arrays), i) free_wire_array_contents(&enc->arrays[i].wire);
    repeat((uint32_t) arrlen(enc->methods), i) free(enc->methods[i].wire.name);
    repeat((uint32_t) arrlen(enc->structs), i) free_wire_instance_contents(&enc->structs[i].wire);
    repeat((uint32_t) arrlen(enc->instances), i) free_wire_instance_contents(&enc->instances[i].wire);
    arrfree(enc->arrays);
    arrfree(enc->methods);
    arrfree(enc->structs);
    arrfree(enc->instances);
    arrfree(enc->strings);
    if (enc->arrayMap != nullptr) hmfree(enc->arrayMap);
    if (enc->methodMap != nullptr) hmfree(enc->methodMap);
    if (enc->structMap != nullptr) hmfree(enc->structMap);
    if (enc->instanceMap != nullptr) hmfree(enc->instanceMap);
    if (enc->stringMap != nullptr) shfree(enc->stringMap);
    free(enc);
}

GraphErrorCode GraphEncoder_errorCode(const GraphEncoder* enc) {
    return enc == nullptr ? GRAPH_ERROR_INVALID_ARGUMENT : enc->code;
}

const char* GraphEncoder_error(const GraphEncoder* enc) {
    if (enc == nullptr) return "null encoder";
    if (enc->code == GRAPH_ERROR_NONE) return "";
    return enc->error;
}

void GraphEncoder_getStrgStats(const GraphEncoder* enc, GraphEncoderStrgStats* outStats) {
    if (outStats == nullptr) return;
    memset(outStats, 0, sizeof(*outStats));
    if (enc == nullptr) return;
    outStats->lookupCount = enc->strgLookupCount;
    outStats->probeCount = enc->strgProbeCount;
    outStats->lookupNanos = enc->strgLookupNanos;
}

static int32_t find_strg_index(GraphEncoder* enc, const char* string) {
    DataWin* dataWin = enc == nullptr ? nullptr : enc->dataWin;
    if (dataWin == nullptr || string == nullptr) return -1;
    uint64_t started = nowNanos();
    int32_t result = -1;
    enc->strgLookupCount++;
    repeat(dataWin->strg.count, i) {
        enc->strgProbeCount++;
        if (dataWin->strg.strings[i] == string) {
            result = (int32_t) i;
            break;
        }
    }
    enc->strgLookupNanos += nowNanos() - started;
    return result;
}

static bool enc_intern_string(GraphEncoder* enc, const char* string, bool ownsReference, uint8_t* outStorage, uint32_t* outIndex) {
    if (string == nullptr) {
        *outStorage = VSSNAP_WIRE_STRING_NULL;
        *outIndex = VSSNAP_GRAPH_STRING_INDEX_NULL;
        return true;
    }
    int32_t strgIndex = find_strg_index(enc, string);
    if (strgIndex >= 0) {
        if (ownsReference) {
            return enc_fail(enc, GRAPH_ERROR_INVALID_RVALUE,
                "owned donor STRG string is not representable");
        }
        *outStorage = VSSNAP_WIRE_STRING_DATAWIN_STRG;
        *outIndex = (uint32_t) strgIndex;
        return true;
    }

    size_t len = strlen(string);
    if (len > UINT32_MAX) return enc_fail(enc, GRAPH_ERROR_RESOURCE_LIMIT, "string too large");
    ptrdiff_t existing = shgeti(enc->stringMap, (char*) string);
    if (existing >= 0) {
        *outStorage = VSSNAP_WIRE_STRING_INTERNED;
        *outIndex = enc->stringMap[existing].value;
        return true;
    }
    uint32_t id = (uint32_t) arrlen(enc->strings);
    if (id >= VSSNAP_GRPH_MAX_TABLE_OBJECTS) return enc_fail(enc, GRAPH_ERROR_RESOURCE_LIMIT, "too many interned strings");
    if (!enc_account(enc, (uint64_t) len + 1u + GRAPH_ENCODE_OBJECT_COST_BYTES)) return false;
    shput(enc->stringMap, (char*) string, id);
    ptrdiff_t inserted = shgeti(enc->stringMap, (char*) string);
    if (inserted < 0) return enc_fail(enc, GRAPH_ERROR_INTERNAL, "string intern insertion failed");
    VssnapWireString wire = {0};
    wire.length = (uint32_t) len;
    wire.bytes = (uint8_t*) enc->stringMap[inserted].key;
    arrput(enc->strings, wire);
    *outStorage = VSSNAP_WIRE_STRING_INTERNED;
    *outIndex = id;
    return true;
}

static bool enc_encode_value(GraphEncoder* enc, const RValue* value, VssnapWireRValue* out, uint32_t depth);
static bool enc_fill_instance_entry(GraphEncoder* enc, const Instance* inst, bool isStruct, uint32_t id, uint32_t depth);

static bool enc_validate_value(GraphEncoder* enc, const RValue* value) {
    if (value == nullptr) return enc_fail(enc, GRAPH_ERROR_INVALID_RVALUE, "null RValue pointer");
    if (!graph_valid_rvalue_metadata(value->type, value->ownsReference ? 1 : 0, value->gmlStackType, value->assetRefType)) {
        return enc_fail(enc, GRAPH_ERROR_INVALID_RVALUE, "invalid RValue metadata type=%u owns=%u stack=%u asset=%u",
            value->type, value->ownsReference ? 1 : 0, value->gmlStackType, value->assetRefType);
    }
    if (value->type == RVALUE_BOOL && value->int32 != 0 && value->int32 != 1) {
        return enc_fail(enc, GRAPH_ERROR_INVALID_RVALUE, "BOOL int32 payload %d outside {0,1}", value->int32);
    }
    return true;
}

static void enc_init_wire_scalar(const RValue* value, VssnapWireRValue* out) {
    memset(out, 0, sizeof(*out));
    out->type = graph_wire_type_from_engine(value->type);
    out->ownsReference = value->ownsReference ? 1 : 0;
    out->gmlStackType = value->gmlStackType;
    out->assetRefType = value->assetRefType;
    out->stringIndex = VSSNAP_GRAPH_STRING_INDEX_NULL;
    out->int64 = 0;
    out->real = 0.0;
}

static bool enc_intern_array(GraphEncoder* enc, const GMLArray* array, uint32_t* outId) {
    ptrdiff_t existing = hmgeti(enc->arrayMap, array);
    if (existing >= 0) {
        *outId = enc->arrayMap[existing].value;
        return true;
    }
    uint32_t id = (uint32_t) arrlen(enc->arrays);
    if (id >= VSSNAP_GRPH_MAX_TABLE_OBJECTS) return enc_fail(enc, GRAPH_ERROR_RESOURCE_LIMIT, "too many arrays");
    if (!enc_account(enc, GRAPH_ENCODE_OBJECT_COST_BYTES)) return false;
    EncArrayEntry entry;
    memset(&entry, 0, sizeof(entry));
    entry.ptr = array;
    arrput(enc->arrays, entry);
    hmput(enc->arrayMap, array, id);
    *outId = id;
    return true;
}

static bool enc_intern_method(GraphEncoder* enc, const GMLMethod* method, uint32_t* outId) {
    ptrdiff_t existing = hmgeti(enc->methodMap, method);
    if (existing >= 0) {
        *outId = enc->methodMap[existing].value;
        return true;
    }
    uint32_t id = (uint32_t) arrlen(enc->methods);
    if (id >= VSSNAP_GRPH_MAX_TABLE_OBJECTS) return enc_fail(enc, GRAPH_ERROR_RESOURCE_LIMIT, "too many methods");
    if (!enc_account(enc, GRAPH_ENCODE_OBJECT_COST_BYTES)) return false;
    EncMethodEntry entry;
    memset(&entry, 0, sizeof(entry));
    entry.ptr = method;
    arrput(enc->methods, entry);
    hmput(enc->methodMap, method, id);
    *outId = id;
    return true;
}

static bool enc_intern_struct(GraphEncoder* enc, const Instance* inst, uint32_t* outId) {
    if (!graph_is_struct_object(inst)) return enc_fail(enc, GRAPH_ERROR_INVALID_RVALUE, "RVALUE_STRUCT objectIndex is not STRUCT_OBJECT_INDEX");
    ptrdiff_t existing = hmgeti(enc->structMap, inst);
    if (existing >= 0) {
        *outId = enc->structMap[existing].value;
        return true;
    }
    uint32_t id = (uint32_t) arrlen(enc->structs);
    if (id >= VSSNAP_GRPH_MAX_TABLE_OBJECTS) return enc_fail(enc, GRAPH_ERROR_RESOURCE_LIMIT, "too many structs");
    if (!enc_account(enc, GRAPH_ENCODE_OBJECT_COST_BYTES)) return false;
    EncStructEntry entry;
    memset(&entry, 0, sizeof(entry));
    entry.ptr = inst;
    arrput(enc->structs, entry);
    hmput(enc->structMap, inst, id);
    *outId = id;
    return true;
}

static bool enc_intern_live_instance(GraphEncoder* enc, const Instance* inst, uint32_t* outId) {
    if (inst == nullptr) return enc_fail(enc, GRAPH_ERROR_INVALID_ARGUMENT, "null live instance");
    if (graph_is_struct_object(inst)) return enc_fail(enc, GRAPH_ERROR_INVALID_ARGUMENT, "struct registered as live instance");
    ptrdiff_t existing = hmgeti(enc->instanceMap, inst);
    if (existing >= 0) {
        *outId = enc->instanceMap[existing].value;
        return true;
    }
    uint32_t id = (uint32_t) arrlen(enc->instances);
    if (id >= VSSNAP_GRPH_MAX_TABLE_OBJECTS) return enc_fail(enc, GRAPH_ERROR_RESOURCE_LIMIT, "too many instances");
    if (!enc_account(enc, GRAPH_ENCODE_OBJECT_COST_BYTES)) return false;
    EncInstanceEntry entry;
    memset(&entry, 0, sizeof(entry));
    entry.ptr = inst;
    arrput(enc->instances, entry);
    hmput(enc->instanceMap, inst, id);
    *outId = id;
    return true;
}

static bool enc_fill_array(GraphEncoder* enc, const GMLArray* array, uint32_t id, uint32_t depth) {
    if (enc->arrays[id].filled) return true;
    enc->arrays[id].filled = true;
    if (depth > VSSNAP_MAX_GRAPH_DEPTH) {
        return enc_fail(enc, GRAPH_ERROR_DEPTH_EXCEEDED, "array nesting exceeds VSSNAP_MAX_GRAPH_DEPTH");
    }
    if (array->type != GML_LEGACY_ARRAY && array->type != GML_MODERN_ARRAY) {
        return enc_fail(enc, GRAPH_ERROR_INVALID_RVALUE, "unknown GMLArray type %d", array->type);
    }
    if (array->type == GML_LEGACY_ARRAY && array->owner != nullptr) {
        return enc_fail(enc, GRAPH_ERROR_UNSUPPORTED_OBJECT,
            "legacy array has non-null/pointer-shaped owner %p outside the supported lane", array->owner);
    }

    VssnapWireArray wire;
    memset(&wire, 0, sizeof(wire));
    wire.type = array->type == GML_LEGACY_ARRAY ? VSSNAP_WIRE_ARRAY_LEGACY : VSSNAP_WIRE_ARRAY_MODERN;
    wire.ownerKind = array->owner == nullptr ? VSSNAP_WIRE_ARRAY_OWNER_NULL : VSSNAP_WIRE_ARRAY_OWNER_U64;
    wire.ownerToken = array->owner == nullptr ? 0 : (uint64_t) (uintptr_t) array->owner;

    uint64_t totalCells = 0;
    if (array->type == GML_LEGACY_ARRAY) {
        if (array->legacy.rowCount < 0) return enc_fail(enc, GRAPH_ERROR_INVALID_RVALUE, "negative legacy rowCount");
        wire.rowCount = (uint32_t) array->legacy.rowCount;
        for (int32_t row = 0; row < array->legacy.rowCount; row++) {
            int32_t len = array->legacy.rows[row].length;
            if (len < 0) return enc_fail(enc, GRAPH_ERROR_INVALID_RVALUE, "negative legacy row length");
            totalCells += (uint32_t) len;
            if (totalCells > UINT32_MAX) {
                free_wire_array_contents(&wire);
                return enc_fail(enc, GRAPH_ERROR_RESOURCE_LIMIT, "legacy total-cell count overflow");
            }
        }
    } else {
        if (array->modern.length < 0) return enc_fail(enc, GRAPH_ERROR_INVALID_RVALUE, "negative modern array length");
        wire.rowCount = 1;
        totalCells = (uint32_t) array->modern.length;
    }
    wire.cellCount = totalCells;

    uint64_t cellCost = totalCells * GRAPH_ENCODE_CELL_COST_BYTES + (uint64_t) wire.rowCount * sizeof(uint32_t);
    if (!enc_account(enc, cellCost)) goto fail;
    if (wire.rowCount != 0) {
        wire.rowLengths = (uint32_t*) enc_calloc(enc, wire.rowCount, sizeof(uint32_t));
        if (wire.rowLengths == nullptr) goto fail;
    }
    if (totalCells != 0) {
        if (totalCells > SIZE_MAX / sizeof(VssnapWireRValue)) goto fail;
        wire.cells = (VssnapWireRValue*) enc_calloc(enc, (size_t) totalCells, sizeof(VssnapWireRValue));
        if (wire.cells == nullptr) goto fail;
    }

    if (array->type == GML_LEGACY_ARRAY) {
        uint64_t cellIndex = 0;
        for (int32_t row = 0; row < array->legacy.rowCount; row++) {
            GMLArrayRow* sourceRow = &array->legacy.rows[row];
            wire.rowLengths[row] = (uint32_t) sourceRow->length;
            for (int32_t column = 0; column < sourceRow->length; column++) {
                if (!enc_encode_value(enc, &sourceRow->data[column], &wire.cells[cellIndex++], depth + 1)) goto fail;
            }
        }
    } else {
        wire.rowLengths[0] = (uint32_t) array->modern.length;
        for (int32_t index = 0; index < array->modern.length; index++) {
            if (!enc_encode_value(enc, &array->modern.data[index], &wire.cells[index], depth + 1)) goto fail;
        }
    }

    free_wire_array_contents(&enc->arrays[id].wire);
    enc->arrays[id].wire = wire;
    return true;

fail:
    free_wire_array_contents(&wire);
    return false;
}

static const char* validate_builtin_identity(GraphEncoder* enc, const GMLMethod* method, GraphErrorCode* outCode) {
    *outCode = GRAPH_ERROR_NONE;
    if (enc->vmContext == nullptr) {
        *outCode = GRAPH_ERROR_BUILTIN_IDENTITY;
        return nullptr;
    }
    if (method->builtinName != nullptr) {
        if (!graph_validate_c_string(method->builtinName)) {
            *outCode = GRAPH_ERROR_BUILTIN_IDENTITY;
            return nullptr;
        }
        BuiltinFunc resolved = VM_findBuiltin(enc->vmContext, method->builtinName);
        if (resolved == nullptr || resolved != method->builtin) {
            *outCode = GRAPH_ERROR_BUILTIN_IDENTITY;
            return nullptr;
        }
        return method->builtinName;
    }

    const char* onlyName = nullptr;
    uint32_t matches = 0;
    repeat((uint32_t) shlen(enc->vmContext->builtinMap), i) {
        if (enc->vmContext->builtinMap[i].value == method->builtin) {
            matches++;
            onlyName = enc->vmContext->builtinMap[i].key;
        }
    }
    if (matches != 1) {
        *outCode = GRAPH_ERROR_BUILTIN_IDENTITY;
        return nullptr;
    }
    return onlyName;
}

static bool enc_fill_method(GraphEncoder* enc, const GMLMethod* method, uint32_t id) {
    if (enc->methods[id].filled) return true;
    enc->methods[id].filled = true;
    VssnapWireMethod wire;
    memset(&wire, 0, sizeof(wire));
    wire.codeIndex = method->codeIndex;
    wire.boundInstanceId = method->boundInstanceId;

    if (method->builtin != nullptr) {
        GraphErrorCode identityError = GRAPH_ERROR_NONE;
        const char* canonicalName = validate_builtin_identity(enc, method, &identityError);
        if (canonicalName == nullptr) {
            return enc_fail(enc, identityError,
                "builtin method %p has unknown, ambiguous, absent, or mismatched builtinName/pointer identity",
                (const void*) method->builtin);
        }
        size_t len = strlen(canonicalName);
        if (len == 0 || len > UINT32_MAX) return enc_fail(enc, GRAPH_ERROR_BUILTIN_IDENTITY, "invalid builtin name length");
        wire.kind = VSSNAP_WIRE_METHOD_BUILTIN;
        wire.codeIndex = -1;
        wire.nameLength = (uint32_t) len;
        wire.name = enc_strdup_bytes(enc, canonicalName, len);
        if (wire.name == nullptr) return false;
    } else if (method->unresolvedName != nullptr) {
        if (method->codeIndex != -1) {
            free(wire.name);
            return enc_fail(enc, GRAPH_ERROR_INVALID_RVALUE, "unresolved method has non--1 codeIndex %d", method->codeIndex);
        }
        if (!graph_validate_c_string(method->unresolvedName)) {
            return enc_fail(enc, GRAPH_ERROR_INVALID_RVALUE, "unresolved method name is not valid UTF-8");
        }
        size_t len = strlen(method->unresolvedName);
        wire.kind = VSSNAP_WIRE_METHOD_UNRESOLVED;
        wire.nameLength = (uint32_t) len;
        wire.name = enc_strdup_bytes(enc, method->unresolvedName, len);
        if (wire.name == nullptr) return false;
    } else {
        if (method->codeIndex < 0) return enc_fail(enc, GRAPH_ERROR_INVALID_RVALUE, "script method has negative codeIndex");
        wire.kind = VSSNAP_WIRE_METHOD_SCRIPT;
        wire.nameLength = 0;
        wire.name = nullptr;
    }

    free(enc->methods[id].wire.name);
    enc->methods[id].wire = wire;
    return true;
}

typedef struct {
    int32_t key;
    const RValue* value;
} EncSelfVarSortEntry;

static int compare_selfvar_sort_entry(const void* lhs, const void* rhs) {
    const EncSelfVarSortEntry* a = (const EncSelfVarSortEntry*) lhs;
    const EncSelfVarSortEntry* b = (const EncSelfVarSortEntry*) rhs;
    if (a->key < b->key) return -1;
    if (a->key > b->key) return 1;
    return 0;
}

static uint16_t expected_alarm_mask(const int32_t alarm[GML_ALARM_COUNT]) {
    uint16_t mask = 0;
    repeat(GML_ALARM_COUNT, i) {
        if (alarm[i] > 0) mask = (uint16_t) (mask | (uint16_t) (1u << i));
    }
    return mask;
}

static bool enc_encode_instance_ref_weak(GraphEncoder* enc, const Instance* inst, VssnapGraphRef* out, uint32_t depth) {
    if (inst == nullptr) {
        out->kind = VSSNAP_GRAPH_REF_NULL;
        out->id = 0;
        return true;
    }
    if (!graph_is_struct_object(inst)) {
        return enc_fail(enc, GRAPH_ERROR_INVALID_RVALUE, "staticParent is not a struct");
    }
    uint32_t id = 0;
    if (!enc_intern_struct(enc, inst, &id)) return false;
    if (!enc->structs[id].filled) {
        if (!enc_fill_instance_entry(enc, inst, true, id, depth + 1)) return false;
    }
    out->kind = VSSNAP_GRAPH_REF_STRUCT;
    out->id = id;
    return true;
}

static bool enc_fill_instance_object(GraphEncoder* enc, const Instance* inst, bool isStruct, uint32_t id, uint32_t depth) {
    if (depth > VSSNAP_MAX_GRAPH_DEPTH) {
        return enc_fail(enc, GRAPH_ERROR_DEPTH_EXCEEDED, "instance/struct nesting exceeds VSSNAP_MAX_GRAPH_DEPTH");
    }
    if (inst->physicsBody != nullptr) {
        return enc_fail(enc, GRAPH_ERROR_UNSUPPORTED_OBJECT, "instance %u has active physicsBody outside VS lane", inst->instanceId);
    }
    uint16_t expectedMask = expected_alarm_mask(inst->alarm);
    if (inst->activeAlarmMask != expectedMask) {
        return enc_fail(enc, GRAPH_ERROR_INVALID_RVALUE, "instance %u activeAlarmMask 0x%x != alarm-derived 0x%x",
            inst->instanceId, inst->activeAlarmMask, expectedMask);
    }

    VssnapWireInstance wire;
    memset(&wire, 0, sizeof(wire));
    wire.instanceId = inst->instanceId;
    wire.objectIndex = inst->objectIndex;
    wire.roomIndex = inst->roomIndex;
    wire.pinned = inst->pinned ? 1 : 0;
    wire.constructorCodeIndex = inst->constructorCodeIndex;
    wire.x = inst->x;
    wire.y = inst->y;
    wire.xprevious = inst->xprevious;
    wire.yprevious = inst->yprevious;
    wire.xstart = inst->xstart;
    wire.ystart = inst->ystart;
    wire.persistent = inst->persistent ? 1 : 0;
    wire.solid = inst->solid ? 1 : 0;
    wire.active = inst->active ? 1 : 0;
    wire.destroyed = inst->destroyed ? 1 : 0;
    wire.visible = inst->visible ? 1 : 0;
    wire.createEventFired = inst->createEventFired ? 1 : 0;
    wire.outsideRoom = inst->outsideRoom ? 1 : 0;
    wire.mouseOver = inst->mouseOver ? 1 : 0;
    wire.activeAlarmMask = inst->activeAlarmMask;
    wire.cleanupEventFired = inst->cleanupEventFired ? 1 : 0;
    wire.maskIndex = inst->maskIndex;
    wire.spriteIndex = inst->spriteIndex;
    wire.imageSpeed = inst->imageSpeed;
    wire.imageIndex = inst->imageIndex;
    wire.imageXscale = inst->imageXscale;
    wire.imageYscale = inst->imageYscale;
    wire.imageAlpha = inst->imageAlpha;
    wire.imageAngle = inst->imageAngle;
    wire.imageBlend = inst->imageBlend;
    wire.depth = inst->depth;
    wire.layer = inst->layer;
    wire.speed = inst->speed;
    wire.direction = inst->direction;
    wire.hspeed = inst->hspeed;
    wire.vspeed = inst->vspeed;
    wire.friction = inst->friction;
    wire.gravity = inst->gravity;
    wire.gravityDirection = inst->gravityDirection;
    repeat(5, i) wire.physicsContact[i] = inst->physicsContact[i];
    wire.pathIndex = inst->pathIndex;
    wire.pathPosition = inst->pathPosition;
    wire.pathPositionPrevious = inst->pathPositionPrevious;
    wire.pathSpeed = inst->pathSpeed;
    wire.pathScale = inst->pathScale;
    wire.pathOrientation = inst->pathOrientation;
    wire.pathEndAction = inst->pathEndAction;
    wire.pathXStart = inst->pathXStart;
    wire.pathYStart = inst->pathYStart;
    repeat(GML_ALARM_COUNT, i) wire.alarm[i] = inst->alarm[i];
    wire.timelineIndex = inst->timelineIndex;
    wire.timelinePosition = inst->timelinePosition;
    wire.timelineSpeed = inst->timelineSpeed;
    wire.timelineLoop = inst->timelineLoop ? 1 : 0;
    wire.timelineRunning = inst->timelineRunning ? 1 : 0;

    if (!enc_encode_instance_ref_weak(enc, inst->staticParent, &wire.staticParent, depth)) goto fail;

    uint32_t count = IntRValueHashMap_count((IntRValueHashMap*) &inst->selfVars);
    wire.selfVarCount = count;
    if (!enc_account(enc, (uint64_t) count * GRAPH_ENCODE_CELL_COST_BYTES)) goto fail;
    if (count != 0) {
        wire.selfVars = (VssnapWireSelfVar*) enc_calloc(enc, count, sizeof(VssnapWireSelfVar));
        if (wire.selfVars == nullptr) goto fail;
        EncSelfVarSortEntry* sorted = (EncSelfVarSortEntry*) enc_calloc(enc, count, sizeof(EncSelfVarSortEntry));
        if (sorted == nullptr) goto fail;
        uint32_t outIndex = 0;
        if (inst->selfVars.entries != nullptr) {
            for (uint32_t slot = 0; slot < inst->selfVars.capacity; slot++) {
                const IntRValueEntry* entry = &inst->selfVars.entries[slot];
                if (entry->key != INT_RVALUE_HASHMAP_EMPTY_KEY) {
                    sorted[outIndex].key = entry->key;
                    sorted[outIndex].value = &entry->value;
                    outIndex++;
                }
            }
        }
        if (outIndex != count) {
            free(sorted);
            goto fail;
        }
        qsort(sorted, count, sizeof(EncSelfVarSortEntry), compare_selfvar_sort_entry);
        for (uint32_t i = 0; i < count; i++) {
            wire.selfVars[i].key = sorted[i].key;
            if (!enc_encode_value(enc, sorted[i].value, &wire.selfVars[i].value, depth + 1)) {
                free(sorted);
                goto fail;
            }
        }
        free(sorted);
    }

    if (isStruct) {
        free_wire_instance_contents(&enc->structs[id].wire);
        enc->structs[id].wire = wire;
        enc->structs[id].filled = true;
    } else {
        free_wire_instance_contents(&enc->instances[id].wire);
        enc->instances[id].wire = wire;
        enc->instances[id].filled = true;
    }
    return true;

fail:
    free_wire_instance_contents(&wire);
    return false;
}

static bool enc_fill_instance_entry(GraphEncoder* enc, const Instance* inst, bool isStruct, uint32_t id, uint32_t depth) {
    bool already = isStruct ? enc->structs[id].filled : enc->instances[id].filled;
    if (already) return true;
    if (isStruct) enc->structs[id].filled = true;
    else enc->instances[id].filled = true;
    return enc_fill_instance_object(enc, inst, isStruct, id, depth);
}

static bool enc_encode_object_ref(GraphEncoder* enc, const RValue* value, VssnapWireRValue* out, uint32_t depth) {
    if (depth > VSSNAP_MAX_GRAPH_DEPTH) {
        return enc_fail(enc, GRAPH_ERROR_DEPTH_EXCEEDED, "object graph exceeds VSSNAP_MAX_GRAPH_DEPTH");
    }
    const void* object = nullptr;
    uint32_t id = 0;
    uint8_t kind = VSSNAP_GRAPH_REF_NULL;

    if (value->type == RVALUE_ARRAY) {
        object = value->array;
        if (object == nullptr) goto null_object;
        kind = VSSNAP_GRAPH_REF_ARRAY;
        if (!enc_intern_array(enc, value->array, &id)) return false;
        if (!enc_fill_array(enc, value->array, id, depth + 1)) return false;
    } else if (value->type == RVALUE_METHOD) {
        object = value->method;
        if (object == nullptr) goto null_object;
        kind = VSSNAP_GRAPH_REF_METHOD;
        if (!enc_intern_method(enc, value->method, &id)) return false;
        if (!enc_fill_method(enc, value->method, id)) return false;
    } else if (value->type == RVALUE_STRUCT) {
        object = value->structInst;
        if (object == nullptr) goto null_object;
        kind = VSSNAP_GRAPH_REF_STRUCT;
        if (!enc_intern_struct(enc, value->structInst, &id)) return false;
        if (!enc_fill_instance_entry(enc, value->structInst, true, id, depth + 1)) return false;
    } else {
        return enc_fail(enc, GRAPH_ERROR_INTERNAL, "non-object type reached object encoder");
    }

    out->objectRef.kind = kind;
    out->objectRef.id = id;
    if (value->ownsReference) {
        if (kind == VSSNAP_GRAPH_REF_ARRAY) enc->arrays[id].strongCount++;
        else if (kind == VSSNAP_GRAPH_REF_METHOD) enc->methods[id].strongCount++;
        else if (kind == VSSNAP_GRAPH_REF_STRUCT && !enc->structs[id].ptr->pinned) enc->structs[id].strongCount++;
    }
    return true;

null_object:
    (void) object;
    if (value->ownsReference) {
        return enc_fail(enc, GRAPH_ERROR_INVALID_RVALUE, "owned object-valued RValue type %u has null pointer", value->type);
    }
    // A weak typed-null object reference is the engine's pointer_null shape. It is not
    // an object definition and contributes no ownership edge.
    out->objectRef.kind = VSSNAP_GRAPH_REF_NULL;
    out->objectRef.id = 0;
    return true;
}

static bool enc_encode_value(GraphEncoder* enc, const RValue* value, VssnapWireRValue* out, uint32_t depth) {
    if (!enc_validate_value(enc, value)) return false;
    enc_init_wire_scalar(value, out);
    switch (value->type) {
        case RVALUE_UNDEFINED:
            return true;
        case RVALUE_STRING:
            if (value->string == nullptr && value->ownsReference) {
                return enc_fail(enc, GRAPH_ERROR_INVALID_RVALUE, "owned null string");
            }
            return enc_intern_string(enc, value->string, value->ownsReference, &out->stringStorage, &out->stringIndex);
        case RVALUE_INT32:
        case RVALUE_BOOL:
        case RVALUE_ASSETREF:
            out->int32 = value->int32;
            return true;
        case RVALUE_INT64:
#ifndef NO_RVALUE_INT64
            out->int64 = value->int64;
#else
            out->int64 = value->int32;
#endif
            return true;
        case RVALUE_REAL:
            out->real = value->real;
            return true;
        case RVALUE_ARRAY:
        case RVALUE_METHOD:
        case RVALUE_STRUCT:
            return enc_encode_object_ref(enc, value, out, depth);
        default:
            return enc_fail(enc, GRAPH_ERROR_INVALID_RVALUE, "unknown RValue type %u", value->type);
    }
}

bool GraphEncoder_encodeRValue(GraphEncoder* enc, const RValue* value, VssnapWireRValue* outWire) {
    if (enc == nullptr || value == nullptr || outWire == nullptr || enc->finished) {
        if (enc != nullptr) enc_fail(enc, GRAPH_ERROR_INVALID_ARGUMENT, "invalid encodeRValue argument or encoder already finished");
        return false;
    }
    return enc_encode_value(enc, value, outWire, 0);
}

bool GraphEncoder_encodeInstanceRef(GraphEncoder* enc, Instance* instance, VssnapGraphRef* outRef) {
    if (enc == nullptr || instance == nullptr || outRef == nullptr || enc->finished) {
        if (enc != nullptr) enc_fail(enc, GRAPH_ERROR_INVALID_ARGUMENT, "invalid encodeInstanceRef argument or encoder already finished");
        return false;
    }
    uint32_t id = 0;
    if (!enc_intern_live_instance(enc, instance, &id)) return false;
    if (!enc_fill_instance_entry(enc, instance, false, id, 1)) return false;
    outRef->kind = VSSNAP_GRAPH_REF_INSTANCE;
    outRef->id = id;
    return true;
}

static bool enc_note_instance_role(GraphEncoder* enc, Instance* inst, int role) {
    if (enc == nullptr || inst == nullptr || enc->finished) {
        if (enc != nullptr) enc_fail(enc, GRAPH_ERROR_INVALID_ARGUMENT, "invalid role note");
        return false;
    }
    if (graph_is_struct_object(inst)) {
        uint32_t id = 0;
        if (!enc_intern_struct(enc, inst, &id)) return false;
        if (!enc_fill_instance_entry(enc, inst, true, id, 1)) return false;
        if (role == 0) enc->structs[id].registryCount++;
        else if (role == 1) enc->structs[id].staticCount++;
        else enc->structs[id].globalCount++;
        return true;
    }
    uint32_t id = 0;
    if (!enc_intern_live_instance(enc, inst, &id)) return false;
    if (!enc_fill_instance_entry(enc, inst, false, id, 1)) return false;
    if (role == 0) enc->instances[id].registryCount++;
    else if (role == 1) enc->instances[id].staticCount++;
    else enc->instances[id].globalCount++;
    return true;
}

bool GraphEncoder_noteStructRegistryEntry(GraphEncoder* enc, Instance* structInstance) {
    if (structInstance != nullptr && !graph_is_struct_object(structInstance)) {
        if (enc != nullptr) enc_fail(enc, GRAPH_ERROR_INVALID_ARGUMENT, "structInstances entry is not a struct");
        return false;
    }
    return enc_note_instance_role(enc, structInstance, 0);
}

bool GraphEncoder_noteStaticStruct(GraphEncoder* enc, int32_t codeIndex, Instance* structInstance) {
    (void) codeIndex;
    if (structInstance != nullptr && !graph_is_struct_object(structInstance)) {
        if (enc != nullptr) enc_fail(enc, GRAPH_ERROR_INVALID_ARGUMENT, "staticStructs entry is not a struct");
        return false;
    }
    return enc_note_instance_role(enc, structInstance, 1);
}

bool GraphEncoder_noteGlobalScopeInstance(GraphEncoder* enc, Instance* instance) {
    if (instance != nullptr && !graph_is_struct_object(instance)) {
        if (enc != nullptr) enc_fail(enc, GRAPH_ERROR_INVALID_ARGUMENT, "globalScopeInstance is not a struct object");
        return false;
    }
    return enc_note_instance_role(enc, instance, 2);
}

bool GraphEncoder_finish(GraphEncoder* enc) {
    if (enc == nullptr) return false;
    if (enc->code != GRAPH_ERROR_NONE) return false;
    if (enc->finished) return true;

    repeat((uint32_t) arrlen(enc->arrays), i) {
        EncArrayEntry* entry = &enc->arrays[i];
        if (entry->strongCount == 0) {
            return enc_fail(enc, GRAPH_ERROR_WEAK_ONLY_CLOSURE, "array graph-id %u has weak-only ownership closure", i);
        }
        if ((uint64_t) entry->ptr->refCount != entry->strongCount) {
            return enc_fail(enc, GRAPH_ERROR_REFCOUNT_MISMATCH,
                "array graph-id %u live refCount %d != serialized strong edges %u",
                i, entry->ptr->refCount, entry->strongCount);
        }
    }
    repeat((uint32_t) arrlen(enc->methods), i) {
        EncMethodEntry* entry = &enc->methods[i];
        if (entry->strongCount == 0) {
            return enc_fail(enc, GRAPH_ERROR_WEAK_ONLY_CLOSURE, "method graph-id %u has weak-only ownership closure", i);
        }
        if ((uint64_t) entry->ptr->refCount != entry->strongCount) {
            return enc_fail(enc, GRAPH_ERROR_REFCOUNT_MISMATCH,
                "method graph-id %u live refCount %d != serialized strong edges %u",
                i, entry->ptr->refCount, entry->strongCount);
        }
    }
    repeat((uint32_t) arrlen(enc->structs), i) {
        EncStructEntry* entry = &enc->structs[i];
        uint64_t reconstructed = (uint64_t) entry->strongCount + entry->registryCount;
        // globalScopeInstance is owned directly by the Runner/VM outside the struct registry
        // and outside struct refcount GC. Its implicit owner contributes zero to the struct
        // refcount and exempts it from the positive refcounted-closure requirement.
        if (entry->globalCount == 0) {
            if (!entry->ptr->pinned && reconstructed == 0) {
                return enc_fail(enc, GRAPH_ERROR_WEAK_ONLY_CLOSURE, "struct graph-id %u has weak-only non-pinned closure", i);
            }
            if ((uint64_t) entry->ptr->refCount != reconstructed) {
                return enc_fail(enc, GRAPH_ERROR_REFCOUNT_MISMATCH,
                    "struct graph-id %u live refCount %d != serialized strong %u + registry %u",
                    i, entry->ptr->refCount, entry->strongCount, entry->registryCount);
            }
        }
    }
    enc->finished = true;
    return true;
}

bool GraphEncoder_buildGRPH(GraphEncoder* enc, uint8_t** outBytes, size_t* outLen) {
    if (enc == nullptr || outBytes == nullptr || outLen == nullptr) {
        if (enc != nullptr) enc_fail(enc, GRAPH_ERROR_INVALID_ARGUMENT, "invalid buildGRPH argument");
        return false;
    }
    *outBytes = nullptr;
    *outLen = 0;
    if (!GraphEncoder_finish(enc)) return false;

    VssnapGrph grph;
    memset(&grph, 0, sizeof(grph));
    grph.stringCount = (uint32_t) arrlen(enc->strings);
    grph.arrayCount = (uint32_t) arrlen(enc->arrays);
    grph.methodCount = (uint32_t) arrlen(enc->methods);
    grph.structCount = (uint32_t) arrlen(enc->structs);
    grph.instanceCount = (uint32_t) arrlen(enc->instances);
    grph.strings = enc->strings;

    VssnapWireArray* arrays = nullptr;
    VssnapWireMethod* methods = nullptr;
    VssnapWireInstance* structs = nullptr;
    VssnapWireInstance* instances = nullptr;
    if (grph.arrayCount != 0) arrays = (VssnapWireArray*) calloc(grph.arrayCount, sizeof(VssnapWireArray));
    if (grph.methodCount != 0) methods = (VssnapWireMethod*) calloc(grph.methodCount, sizeof(VssnapWireMethod));
    if (grph.structCount != 0) structs = (VssnapWireInstance*) calloc(grph.structCount, sizeof(VssnapWireInstance));
    if (grph.instanceCount != 0) instances = (VssnapWireInstance*) calloc(grph.instanceCount, sizeof(VssnapWireInstance));
    if ((grph.arrayCount && arrays == nullptr) || (grph.methodCount && methods == nullptr) ||
        (grph.structCount && structs == nullptr) || (grph.instanceCount && instances == nullptr)) {
        free(arrays); free(methods); free(structs); free(instances);
        return enc_fail(enc, GRAPH_ERROR_RESOURCE_LIMIT, "GRPH table copy allocation failed");
    }
    repeat(grph.arrayCount, i) arrays[i] = enc->arrays[i].wire;
    repeat(grph.methodCount, i) methods[i] = enc->methods[i].wire;
    repeat(grph.structCount, i) structs[i] = enc->structs[i].wire;
    repeat(grph.instanceCount, i) instances[i] = enc->instances[i].wire;
    grph.arrays = arrays;
    grph.methods = methods;
    grph.structs = structs;
    grph.instances = instances;

    VssnapWireWriter writer;
    vssnap_wire_writer_init(&writer);
    bool ok = vssnap_grph_encode_wire(&grph, &writer) && !writer.error;
    free(arrays);
    free(methods);
    free(structs);
    free(instances);
    if (!ok) {
        vssnap_wire_writer_free(&writer);
        return enc_fail(enc, GRAPH_ERROR_INTERNAL, "GRPH wire encode failed");
    }
    *outBytes = writer.bytes;
    *outLen = writer.len;
    return true;
}

// ===[ B1 reachability census ]===

typedef struct {
    GMLArray** arrays;
    size_t arrayCount;
    size_t arrayCap;
    GMLMethod** methods;
    size_t methodCount;
    size_t methodCap;
    Instance** structs;
    size_t structCount;
    size_t structCap;
    Instance** instances;
    size_t instanceCount;
    size_t instanceCap;
    bool failed;
} CensusState;

static bool census_append(void*** list, size_t* count, size_t* cap, size_t elemSize, void* ptr) {
    for (size_t i = 0; i < *count; i++) {
        if ((*list)[i] == ptr) return true;
    }
    if (*count == *cap) {
        size_t newCap = *cap == 0 ? 8 : *cap * 2;
        if (newCap < *cap || elemSize > SIZE_MAX / newCap) return false;
        void* resized = realloc(*list, newCap * elemSize);
        if (resized == nullptr) return false;
        *list = resized;
        *cap = newCap;
    }
    (*list)[(*count)++] = ptr;
    return true;
}

static void census_value(CensusState* state, const RValue* value, uint32_t depth);

static bool census_contains(void** list, size_t count, void* ptr) {
    for (size_t i = 0; i < count; i++) if (list[i] == ptr) return true;
    return false;
}

static void census_array(CensusState* state, GMLArray* array, uint32_t depth) {
    if (array == nullptr || state->failed) return;
    bool alreadyPresent = census_contains((void**) state->arrays, state->arrayCount, array);
    if (depth > VSSNAP_MAX_GRAPH_DEPTH || !census_append((void***) &state->arrays, &state->arrayCount, &state->arrayCap, sizeof(GMLArray*), array)) {
        state->failed = true;
        return;
    }
    if (alreadyPresent) return;
    if (array->type == GML_LEGACY_ARRAY) {
        for (int32_t row = 0; row < array->legacy.rowCount; row++) {
            for (int32_t col = 0; col < array->legacy.rows[row].length; col++) {
                census_value(state, &array->legacy.rows[row].data[col], depth + 1);
            }
        }
    } else if (array->type == GML_MODERN_ARRAY) {
        for (int32_t i = 0; i < array->modern.length; i++) census_value(state, &array->modern.data[i], depth + 1);
    } else {
        state->failed = true;
    }
}

static void census_struct(CensusState* state, Instance* inst, uint32_t depth) {
    if (inst == nullptr || state->failed) return;
    bool alreadyPresent = census_contains((void**) state->structs, state->structCount, inst);
    if (depth > VSSNAP_MAX_GRAPH_DEPTH || !census_append((void***) &state->structs, &state->structCount, &state->structCap, sizeof(Instance*), inst)) {
        state->failed = true;
        return;
    }
    if (alreadyPresent) return;
    census_struct(state, inst->staticParent, depth + 1);
    if (inst->selfVars.entries != nullptr) {
        for (uint32_t slot = 0; slot < inst->selfVars.capacity; slot++) {
            const IntRValueEntry* entry = &inst->selfVars.entries[slot];
            if (entry->key != INT_RVALUE_HASHMAP_EMPTY_KEY) census_value(state, &entry->value, depth + 1);
        }
    }
}

static void census_value(CensusState* state, const RValue* value, uint32_t depth) {
    if (value == nullptr || state->failed) return;
    if (value->type == RVALUE_ARRAY) census_array(state, value->array, depth);
    else if (value->type == RVALUE_METHOD) {
        if (value->method != nullptr && !census_append((void***) &state->methods, &state->methodCount, &state->methodCap, sizeof(GMLMethod*), value->method)) state->failed = true;
    } else if (value->type == RVALUE_STRUCT) census_struct(state, value->structInst, depth);
}

void GraphObjectCensus_free(GraphObjectCensus* census) {
    if (census == nullptr) return;
    free(census->arrays);
    free(census->methods);
    free(census->structs);
    free(census->instances);
    memset(census, 0, sizeof(*census));
}

bool GraphWalker_censusRValue(const RValue* root, GraphObjectCensus* outCensus) {
    if (root == nullptr || outCensus == nullptr) return false;
    CensusState state;
    memset(&state, 0, sizeof(state));
    census_value(&state, root, 0);
    if (state.failed) {
        free(state.arrays); free(state.methods); free(state.structs); free(state.instances);
        memset(outCensus, 0, sizeof(*outCensus));
        return false;
    }
    memset(outCensus, 0, sizeof(*outCensus));
    outCensus->arrays = state.arrays;
    outCensus->arrayCount = state.arrayCount;
    outCensus->methods = state.methods;
    outCensus->methodCount = state.methodCount;
    outCensus->structs = state.structs;
    outCensus->structCount = state.structCount;
    outCensus->instances = state.instances;
    outCensus->instanceCount = state.instanceCount;
    return true;
}

// ===[ R4 iterative runner census ]===
// Teardown reachability uses an explicit heap worklist and one shared pointer
// visited set across every root.  Unlike the capture-side census above this
// has no depth cap: dirty gameplay may legally contain arbitrarily deep array
// chains immediately before restore.
typedef struct {
  uint8_t kind; // 1 array, 2 method, 3 instance/struct
  void *object;
} RunnerCensusWork;

typedef struct {
  uintptr_t key;
  uint8_t value;
} RunnerCensusSeenEntry;

typedef struct {
  RunnerCensusWork *work;
  RunnerCensusSeenEntry *seen;
  GMLArray **arrays;
  GMLMethod **methods;
  Instance **structs;
  Instance **instances;
} RunnerCensusState;

static bool runner_census_seen_or_add(RunnerCensusState *state, void *object) {
  uintptr_t key = (uintptr_t)object;
  if (hmgeti(state->seen, key) >= 0)
    return true;
  hmput(state->seen, key, 1);
  return false;
}

static void runner_census_push_object(RunnerCensusState *state, uint8_t kind,
                                      void *object) {
  if (object == nullptr || runner_census_seen_or_add(state, object))
    return;
  RunnerCensusWork item = {kind, object};
  arrput(state->work, item);
}

static void runner_census_push_value(RunnerCensusState *state,
                                     const RValue *value) {
  if (value == nullptr)
    return;
  if (value->type == RVALUE_ARRAY)
    runner_census_push_object(state, 1, value->array);
  else if (value->type == RVALUE_METHOD)
    runner_census_push_object(state, 2, value->method);
  else if (value->type == RVALUE_STRUCT)
    runner_census_push_object(state, 3, value->structInst);
}

static void runner_census_scan_instance(RunnerCensusState *state,
                                        Instance *inst) {
  if (inst == nullptr)
    return;
  if (inst->selfVars.entries != nullptr) {
    for (uint32_t slot = 0; slot < inst->selfVars.capacity; slot++) {
      const IntRValueEntry *entry = &inst->selfVars.entries[slot];
      if (entry->key != INT_RVALUE_HASHMAP_EMPTY_KEY)
        runner_census_push_value(state, &entry->value);
    }
  }
  runner_census_push_object(state, 3, inst->staticParent);
}

static void runner_census_scan_array(RunnerCensusState *state,
                                     GMLArray *array) {
  if (array == nullptr)
    return;
  if (array->type == GML_LEGACY_ARRAY) {
    for (int32_t row = 0; row < array->legacy.rowCount; row++) {
      for (int32_t col = 0; col < array->legacy.rows[row].length; col++) {
        runner_census_push_value(state, &array->legacy.rows[row].data[col]);
      }
    }
  } else if (array->type == GML_MODERN_ARRAY) {
    for (int32_t i = 0; i < array->modern.length; i++)
      runner_census_push_value(state, &array->modern.data[i]);
  }
}

static void runner_census_scan_rvalue_array(RunnerCensusState *state,
                                            RValue *values) {
  for (size_t i = 0; i < arrlenu(values); i++)
    runner_census_push_value(state, &values[i]);
}

static void *runner_census_malloc_copy(void *stbArray, size_t count,
                                       size_t elemSize) {
  if (count == 0)
    return nullptr;
  if (elemSize > SIZE_MAX / count)
    return nullptr;
  void *copy = malloc(count * elemSize);
  if (copy != nullptr)
    memcpy(copy, stbArray, count * elemSize);
  return copy;
}

bool GraphWalker_censusRunner(Runner *runner, GraphObjectCensus *outCensus) {
  if (runner == nullptr || outCensus == nullptr)
    return false;
  memset(outCensus, 0, sizeof(*outCensus));
  RunnerCensusState state;
  memset(&state, 0, sizeof(state));

  // Seed every live/saved instance and struct role exactly once.
  for (size_t i = 0; i < arrlenu(runner->instances); i++)
    runner_census_push_object(&state, 3, runner->instances[i]);
  for (size_t i = 0; i < arrlenu(runner->structInstances); i++)
    runner_census_push_object(&state, 3, runner->structInstances[i]);
  if (runner->vmContext != nullptr) {
    runner_census_push_object(&state, 3,
                              runner->vmContext->globalScopeInstance);
    if (runner->vmContext->staticStructs != nullptr &&
        runner->dataWin != nullptr) {
      for (uint32_t i = 0; i < runner->dataWin->code.count; i++)
        runner_census_push_object(&state, 3,
                                  runner->vmContext->staticStructs[i]);
    }
  }
  if (runner->savedRoomStates != nullptr && runner->dataWin != nullptr) {
    for (uint32_t room = 0; room < runner->dataWin->room.count; room++) {
      SavedRoomState *saved = &runner->savedRoomStates[room];
      // `initialized` marks fully materialized persistent-room metadata, not
      // ownership of the instance array. Install pre-wires saved instances
      // before that flag is set, and teardown frees every array entry
      // unconditionally, so census must seed any present instance regardless.
      for (size_t i = 0; i < arrlenu(saved->instances); i++)
        runner_census_push_object(&state, 3, saved->instances[i]);
    }
  }

  // Explicit roots in all six ds pools.
  for (size_t i = 0; i < arrlenu(runner->dsListPool); i++)
    runner_census_scan_rvalue_array(&state, runner->dsListPool[i].items);
  for (size_t i = 0; i < arrlenu(runner->dsQueuePool); i++)
    runner_census_scan_rvalue_array(&state, runner->dsQueuePool[i].items);
  for (size_t i = 0; i < arrlenu(runner->dsStackPool); i++)
    runner_census_scan_rvalue_array(&state, runner->dsStackPool[i].items);
  for (size_t i = 0; i < arrlenu(runner->dsPriorityPool); i++) {
    for (size_t j = 0; j < arrlenu(runner->dsPriorityPool[i].items); j++)
      runner_census_push_value(&state,
                               &runner->dsPriorityPool[i].items[j].item);
  }
  for (size_t i = 0; i < arrlenu(runner->dsGridPool); i++) {
    DsGrid *grid = &runner->dsGridPool[i];
    if (grid->items == nullptr || grid->width <= 0 || grid->height <= 0)
      continue;
    size_t count = (size_t)grid->width * (size_t)grid->height;
    for (size_t j = 0; j < count; j++)
      runner_census_push_value(&state, &grid->items[j]);
  }
  for (size_t i = 0; i < arrlenu(runner->dsMapPool); i++) {
    DsMapEntry *map = runner->dsMapPool[i];
    for (ptrdiff_t j = 0; j < shlen(map); j++)
      runner_census_push_value(&state, &map[j].value);
  }

  while (arrlen(state.work) > 0) {
    RunnerCensusWork item = arrpop(state.work);
    if (item.kind == 1) {
      GMLArray *array = (GMLArray *)item.object;
      arrput(state.arrays, array);
      runner_census_scan_array(&state, array);
    } else if (item.kind == 2) {
      arrput(state.methods, (GMLMethod *)item.object);
    } else if (item.kind == 3) {
      Instance *inst = (Instance *)item.object;
      if (inst->objectIndex == STRUCT_OBJECT_INDEX)
        arrput(state.structs, inst);
      else
        arrput(state.instances, inst);
      runner_census_scan_instance(&state, inst);
    }
  }

  size_t arrayCount = arrlenu(state.arrays);
  size_t methodCount = arrlenu(state.methods);
  size_t structCount = arrlenu(state.structs);
  size_t instanceCount = arrlenu(state.instances);
  outCensus->arrays = (GMLArray **)runner_census_malloc_copy(
      state.arrays, arrayCount, sizeof(GMLArray *));
  outCensus->methods = (GMLMethod **)runner_census_malloc_copy(
      state.methods, methodCount, sizeof(GMLMethod *));
  outCensus->structs = (Instance **)runner_census_malloc_copy(
      state.structs, structCount, sizeof(Instance *));
  outCensus->instances = (Instance **)runner_census_malloc_copy(
      state.instances, instanceCount, sizeof(Instance *));
  outCensus->arrayCount = arrayCount;
  outCensus->methodCount = methodCount;
  outCensus->structCount = structCount;
  outCensus->instanceCount = instanceCount;

  arrfree(state.work);
  hmfree(state.seen);
  arrfree(state.arrays);
  arrfree(state.methods);
  arrfree(state.structs);
  arrfree(state.instances);

  if ((arrayCount != 0 && outCensus->arrays == nullptr) ||
      (methodCount != 0 && outCensus->methods == nullptr) ||
      (structCount != 0 && outCensus->structs == nullptr) ||
      (instanceCount != 0 && outCensus->instances == nullptr)) {
    GraphObjectCensus_free(outCensus);
    return false;
  }
  return true;
}
