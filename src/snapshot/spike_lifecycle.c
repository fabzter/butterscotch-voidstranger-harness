#include "snapshot/spike_lifecycle.h"
#include "snapshot/spike_counted_alloc.h"

#include "gml_array.h"
#include "gml_method.h"
#include "ini.h"
#include "instance.h"
#include "int_rvalue_hashmap.h"
#include "runner.h"
#include "spatial_grid.h"
#include "stb_ds.h"
#include "utils.h"
#include "vm.h"

#include <stdlib.h>
#include "string_compat.h"

// data_win.c is intentionally outside this host-test link closure (same seam
// as test_spike_graph.c). The population still constructs real GMLArrays;
// this is the exact version-ordering helper implementation needed by
// GMLArray_create.
bool DataWin_isVersionAtLeast(const DataWin* dw, uint32_t major, uint32_t minor, uint32_t release, uint32_t build) {
    const DetectedFormat* f = &dw->detectedFormat;
    if (f->major != major) return f->major > major;
    if (f->minor != minor) return f->minor > minor;
    if (f->release != release) return f->release > release;
    return f->build >= build;
}

// ===[ Allocation probe ]===
//
// macOS arm64 measurement notes (all verified empirically 2026-12-05):
// - mallinfo does not exist on macOS.
// - malloc_zone_statistics(malloc_default_zone()) size_in_use is exact only
//   for simple small-size workloads. Under the real harness workload it drifts
//   upward in exact 16 KB units and saturates around ~224 KB over 10k
//   iterations while leaks(1) simultaneously reports 0 leaks: the region-based
//   allocator tiers retain partially-used regions in a way the statistics
//   account as in-use, and malloc_zone_pressure_relief does not release them.
//   REJECTED as a probe.
// - Under ASan, zone statistics are meaningless entirely (counters explode)
//   and ASan's __sanitizer_get_current_allocated_bytes() IS exact but only in
//   the instrumented build. Using it would split the probe semantics per
//   build. ASan detect_leaks is unsupported on macOS arm64 (rc=134) either
//   way, so ASan never had a leak story here.
// - dyld __DATA,__interpose was rejected: it conflicts with the sanitizer's
//   own interposition and strdup-internal allocations are not guaranteed to
//   route through interposed malloc, breaking alloc/free symmetry.
//
// CHOICE: a counting allocator hook implemented by macro-remapping
// malloc/calloc/realloc/free/strdup to spike_counted_* wrappers across every
// workload TU of this test target (see spike_counted_alloc.h/.c). The wrappers
// call the REAL allocator entry points (ASan interceptors included in the
// instrumented build, so memory-error detection is fully preserved) and count
// with malloc_size() at both ends, making the live-byte counter exact by
// construction and identical in both builds. Allocations inside system
// libraries bypass counting symmetrically (their memory is both allocated and
// released outside the rewritten TUs), and one-time lazy allocations are
// absorbed by the warmup iteration before the baseline is taken.

uint64_t spike_lifecycle_probe_alloc_bytes(void) {
    return (uint64_t) spike_counted_live_bytes();
}

uint64_t spike_lifecycle_probe_alloc_blocks(void) {
    return (uint64_t) spike_counted_live_blocks();
}

// ===[ World layout and static transfer payload ]===

#define SPIKE_STATIC_SELFVAR_CAPACITY 8
#define SPIKE_STATIC_STRING_CAPACITY 128
#define SPIKE_SAVED_ROOM_COUNT 2
#define SPIKE_OBJECT_LIST_COUNT 3

// Census ordinals are part of the spike graph's stable semantic identity. The
// test independently enumerates the strong-edge layout against these ordinals;
// raw pointers never cross a teardown/install boundary.
typedef enum {
    SPIKE_ARRAY_SHARED = 0,
    SPIKE_ARRAY_CYCLE = 1,
    SPIKE_ARRAY_CROSS_A = 2,
    SPIKE_ARRAY_CROSS_B = 3,
    SPIKE_ARRAY_NESTED = 4,
    SPIKE_ARRAY_LEAF_ONE = 5,
    SPIKE_ARRAY_LEAF_TWO = 6,
    SPIKE_ARRAY_LEGACY = 7,
    SPIKE_ARRAY_STATIC = 8
} SpikeArrayCensusIndex;

typedef enum {
    SPIKE_METHOD_SHARED = 0,
    SPIKE_METHOD_UNRESOLVED = 1
} SpikeMethodCensusIndex;

// Compact static-selfVar transfer encoding. Reference values use census
// ordinals or semantic instanceIds, never memory addresses. The fixed capacity
// is deliberate for this rank-2 vertical slice: unsupported or overflowing
// content is recorded as a validation failure rather than silently dropped.
typedef struct {
    bool occupied;
    int32_t varId;
    uint8_t type;
    uint8_t gmlStackType;
    uint8_t assetRefType;
    int64_t integerValue;
    GMLReal realValue;
    char stringValue[SPIKE_STATIC_STRING_CAPACITY];
    int32_t arrayCensusIndex;
    int32_t methodCensusIndex;
    uint32_t structInstanceId;
} SpikeStaticVarTransfer;

typedef struct {
    int32_t codeIndex;
    uint32_t instanceId;
    int32_t constructorCodeIndex;
    bool pinned;
    int32_t parentCodeIndex;
    uint32_t parentInstanceId;
    int32_t selfVarCount;
    bool unsupportedContent;
    SpikeStaticVarTransfer selfVars[SPIKE_STATIC_SELFVAR_CAPACITY];
} SpikeStaticEntryTransfer;

typedef struct {
    bool initialized[SPIKE_LIFECYCLE_STATIC_TABLE_SIZE];
    int32_t entryCount;
    SpikeStaticEntryTransfer entries[SPIKE_LIFECYCLE_STATIC_TABLE_SIZE];
} SpikeStaticTransfer;

struct SpikeLifecycleSession {
    // Long-lived, repeatedly reinstalled VMContext. The allocation survives
    // every world teardown; only its per-world reference payload is released.
    VMContext* vm;
    SpikeStaticTransfer transfer;
    bool hasTransfer;
};

struct SpikeLifecycleWorld {
    // Session owner (borrowed) + VM state (real VMContext, borrowed from the
    // session; only frame-boundary-reachable fields populated per install)
    SpikeLifecycleSession* session;
    VMContext* vm;

    // Live instances + lookup map
    Instance** instances; // stb_ds array
    struct { int key; Instance* value; }* instancesById; // stb_ds hashmap
    // Per-object instance lists (borrowed, non-owning Instance* arrays)
    Instance*** instancesByObject; // calloc'd array of stb_ds arrays

    // Persistent-room saved states (real SavedRoomState entries)
    SavedRoomState* savedRoomStates; // malloc'd array of SPIKE_SAVED_ROOM_COUNT
    int32_t savedRoomStateCount;

    // Struct registry (mirrors runner->structInstances) + parallel spike labels
    Instance** structInstances; // stb_ds array
    const char** structNames; // stb_ds array, same length/order

    // ds_* pools (real runner types, stb_ds arrays of entries)
    DsMapEntry** dsMapPool;
    DsList* dsListPool;
    DsQueue* dsQueuePool;
    DsPriority* dsPriorityPool;
    DsStack* dsStackPool;
    DsGrid* dsGridPool;
    GmlBuffer* gmlBufferPool;
    MpGrid* mpGridPool;

    // Pending call_later callbacks
    CallLaterEntry* callLaterEntries;

    // INI state
    IniFile* currentIni;
    char* currentIniPath;
    IniFile* cachedIni;
    char* cachedIniPath;

    // Open text files (binary file handles need the FileSystem vtable, which
    // is outside this spike's closure; they stay empty - no donor evidence)
    OpenTextFile openTextFiles[MAX_OPEN_TEXT_FILES];

    // file_find_* enumeration session
    char** fileFindResults;
    int32_t fileFindPosition;

    // Spatial grid (real type; see teardown note about the link-closure seam)
    SpatialGrid* spatialGrid;

    // Census of every refcounted array/method created by install. The census
    // is complete by construction: every creation goes through trackArray/
    // trackMethod. That is accepted Phase-0 evidence for collection algebra,
    // not proof of live-runner discoverability (see header Phase-1 blocker).
    GMLArray** censusArrays; // stb_ds array
    const char** censusArrayNames; // stb_ds array, same length/order
    GMLMethod** censusMethods; // stb_ds array
    const char** censusMethodNames; // stb_ds array, same length/order

    // Exact comparison of the input static transfer against post-reinstall
    // object state, split by the shape kinds the lifecycle gate must preserve.
    bool staticTransferUsed;
    int32_t staticMappingMismatches;
    int32_t staticParentMismatches;
    int32_t staticInitializedMismatches;
    int32_t staticContentMismatches;
};

// ===[ Install helpers ]===

static GMLArray* trackArray(SpikeLifecycleWorld* world, GMLArray* arr, const char* name) {
    arrput(world->censusArrays, arr);
    arrput(world->censusArrayNames, name);
    return arr;
}

static GMLMethod* trackMethod(SpikeLifecycleWorld* world, GMLMethod* method, const char* name) {
    arrput(world->censusMethods, method);
    arrput(world->censusMethodNames, name);
    return method;
}

// Strong independent reference RValues for container insertion.
static RValue strongArrayRef(GMLArray* arr) {
    return RValue_makeIndependent(RValue_makeArrayWeak(arr));
}

static RValue strongMethodRef(GMLMethod* method) {
    return RValue_makeIndependent(RValue_makeMethodWeak(method));
}

static RValue strongStructRef(Instance* inst) {
    return RValue_makeIndependent(RValue_makeStructWeak(inst));
}

static RValue ownedString(const char* text) {
    return RValue_makeOwnedString(safeStrdup(text));
}

static Instance* worldCreateInstance(SpikeLifecycleWorld* world, uint32_t instanceId, int32_t objectIndex) {
    Instance* inst = Instance_create(instanceId, objectIndex, 0, 0);
    hmput(world->instancesById, inst->instanceId, inst);
    arrput(world->instances, inst);
    return inst;
}

// Mirrors Runner_createStruct: registered in instancesById + structInstances
// with the registry's implicit ref (refCount = 1).
static Instance* worldCreateStruct(SpikeLifecycleWorld* world, uint32_t instanceId, const char* name) {
    Instance* s = Instance_create(instanceId, STRUCT_OBJECT_INDEX, 0, 0);
    hmput(world->instancesById, s->instanceId, s);
    s->structRegistryIndex = (int32_t) arrlen(world->structInstances);
    arrput(world->structInstances, s);
    arrput(world->structNames, name);
    s->refCount = 1;
    return s;
}

static void initModernDataWin(DataWin* dw) {
    memset(dw, 0, sizeof(*dw));
    dw->detectedFormat.major = 2;
    dw->detectedFormat.minor = 3;
}

static void initLegacyDataWin(DataWin* dw) {
    memset(dw, 0, sizeof(*dw));
    dw->detectedFormat.major = 1;
}

// ===[ Static transfer encoding / validation ]===

static int32_t findArrayCensusIndex(const SpikeLifecycleWorld* world, const GMLArray* arr) {
    repeat(arrlen(world->censusArrays), index) {
        if (world->censusArrays[index] == arr) return (int32_t) index;
    }
    return -1;
}

static int32_t findMethodCensusIndex(const SpikeLifecycleWorld* world, const GMLMethod* method) {
    repeat(arrlen(world->censusMethods), index) {
        if (world->censusMethods[index] == method) return (int32_t) index;
    }
    return -1;
}

static Instance* findRegistryStructByInstanceId(const SpikeLifecycleWorld* world, uint32_t instanceId) {
    repeat(arrlen(world->structInstances), index) {
        Instance* candidate = world->structInstances[index];
        if (candidate->instanceId == instanceId) return candidate;
    }
    return nullptr;
}

static void initStaticVarTransfer(SpikeStaticVarTransfer* out, int32_t varId, uint8_t type) {
    memset(out, 0, sizeof(*out));
    out->occupied = true;
    out->varId = varId;
    out->type = type;
    out->gmlStackType = GML_TYPE_VARIABLE;
    out->arrayCensusIndex = -1;
    out->methodCensusIndex = -1;
}

// Seed state for the very first install. Later installs never use this seed:
// they decode the payload captured by the prior teardown. The contents here
// are encoded in the same transfer format so seed and reinstall exercise one
// construction path.
static void seedStaticTransfer(SpikeStaticTransfer* out) {
    memset(out, 0, sizeof(*out));
    out->initialized[0] = true;
    out->initialized[1] = true;
    out->initialized[3] = true;
    out->entryCount = 2;

    SpikeStaticEntryTransfer* first = &out->entries[0];
    first->codeIndex = 0;
    first->instanceId = 100105;
    first->constructorCodeIndex = 0;
    first->pinned = true;
    first->parentCodeIndex = -1;
    first->parentInstanceId = 0;
    first->selfVarCount = 2;
    initStaticVarTransfer(&first->selfVars[0], 51, RVALUE_ARRAY);
    first->selfVars[0].arrayCensusIndex = SPIKE_ARRAY_STATIC;
    initStaticVarTransfer(&first->selfVars[1], 52, RVALUE_INT32);
    first->selfVars[1].gmlStackType = GML_TYPE_INT32;
    first->selfVars[1].integerValue = 100;

    SpikeStaticEntryTransfer* second = &out->entries[1];
    second->codeIndex = 1;
    second->instanceId = 100106;
    second->constructorCodeIndex = 1;
    second->pinned = true;
    second->parentCodeIndex = 0;
    second->parentInstanceId = 100105;
    second->selfVarCount = 1;
    initStaticVarTransfer(&second->selfVars[0], 53, RVALUE_STRING);
    second->selfVars[0].gmlStackType = GML_TYPE_STRING;
    memcpy(second->selfVars[0].stringValue, "static-child", sizeof("static-child"));
}

static bool encodeStaticVar(const SpikeLifecycleWorld* world, int32_t varId, RValue value, SpikeStaticVarTransfer* out) {
    initStaticVarTransfer(out, varId, value.type);
    out->gmlStackType = value.gmlStackType;
    out->assetRefType = value.assetRefType;

    switch (value.type) {
        case RVALUE_UNDEFINED:
            return true;
        case RVALUE_REAL:
            out->realValue = value.real;
            return true;
        case RVALUE_INT32:
        case RVALUE_BOOL:
        case RVALUE_ASSETREF:
            out->integerValue = value.int32;
            return true;
#ifndef NO_RVALUE_INT64
        case RVALUE_INT64:
            out->integerValue = value.int64;
            return true;
#endif
        case RVALUE_STRING: {
            if (value.string == nullptr) {
                out->stringValue[0] = '\0';
                return true;
            }
            size_t length = strlen(value.string);
            if (length >= SPIKE_STATIC_STRING_CAPACITY) return false;
            memcpy(out->stringValue, value.string, length + 1);
            return true;
        }
        case RVALUE_ARRAY: {
            if (value.array == nullptr) return true;
            int32_t censusIndex = findArrayCensusIndex(world, value.array);
            if (0 > censusIndex) return false;
            out->arrayCensusIndex = censusIndex;
            return true;
        }
#if IS_WAD17_OR_HIGHER_ENABLED
        case RVALUE_METHOD: {
            if (value.method == nullptr) return true;
            int32_t censusIndex = findMethodCensusIndex(world, value.method);
            if (0 > censusIndex) return false;
            out->methodCensusIndex = censusIndex;
            return true;
        }
#endif
        case RVALUE_STRUCT:
            out->structInstanceId = value.structInst != nullptr ? value.structInst->instanceId : 0;
            return true;
        default:
            return false;
    }
}

// Captures selfVars sorted by varId so comparison is semantic rather than
// dependent on open-addressing layout. Overflow or an unencodable value marks
// the entry unsupported; install/comparison surface that as a hard mismatch.
static void captureStaticSelfVars(const SpikeLifecycleWorld* world, const Instance* s, SpikeStaticEntryTransfer* entry) {
    entry->selfVarCount = 0;
    entry->unsupportedContent = false;
    uint32_t count = IntRValueHashMap_count(&s->selfVars);
    if (count > SPIKE_STATIC_SELFVAR_CAPACITY) {
        entry->selfVarCount = (int32_t) count;
        entry->unsupportedContent = true;
        return;
    }

    int32_t keys[SPIKE_STATIC_SELFVAR_CAPACITY];
    RValue values[SPIKE_STATIC_SELFVAR_CAPACITY];
    int32_t captured = 0;
    if (s->selfVars.entries != nullptr) {
        for (uint32_t slotIndex = 0; slotIndex < s->selfVars.capacity; slotIndex++) {
            int32_t key = s->selfVars.entries[slotIndex].key;
            if (key == INT_RVALUE_HASHMAP_EMPTY_KEY) continue;
            int32_t position = captured;
            while (position > 0 && keys[position - 1] > key) {
                keys[position] = keys[position - 1];
                values[position] = values[position - 1];
                position--;
            }
            keys[position] = key;
            values[position] = s->selfVars.entries[slotIndex].value;
            captured++;
        }
    }

    entry->selfVarCount = captured;
    repeat(captured, index) {
        if (!encodeStaticVar(world, keys[index], values[index], &entry->selfVars[index])) {
            entry->unsupportedContent = true;
        }
    }
}

static void captureStaticTransfer(const SpikeLifecycleWorld* world, SpikeStaticTransfer* out) {
    memset(out, 0, sizeof(*out));
    VMContext* vm = world->vm;
    if (vm == nullptr || vm->staticStructs == nullptr) return;
    if (vm->staticInitialized != nullptr) {
        memcpy(out->initialized, vm->staticInitialized, sizeof(out->initialized));
    }

    repeat(SPIKE_LIFECYCLE_STATIC_TABLE_SIZE, codeIndex) {
        Instance* s = vm->staticStructs[codeIndex];
        if (s == nullptr) continue;
        SpikeStaticEntryTransfer* entry = &out->entries[out->entryCount++];
        memset(entry, 0, sizeof(*entry));
        entry->codeIndex = (int32_t) codeIndex;
        entry->instanceId = s->instanceId;
        entry->constructorCodeIndex = s->constructorCodeIndex;
        entry->pinned = s->pinned;
        entry->parentCodeIndex = -1;
        entry->parentInstanceId = s->staticParent != nullptr ? s->staticParent->instanceId : 0;
        if (s->staticParent != nullptr) {
            repeat(SPIKE_LIFECYCLE_STATIC_TABLE_SIZE, parentCodeIndex) {
                if (vm->staticStructs[parentCodeIndex] == s->staticParent) {
                    entry->parentCodeIndex = (int32_t) parentCodeIndex;
                    break;
                }
            }
        }
        captureStaticSelfVars(world, s, entry);
    }
}

static bool staticVarTransfersEqual(const SpikeStaticVarTransfer* a, const SpikeStaticVarTransfer* b) {
    if (a->occupied != b->occupied || a->varId != b->varId || a->type != b->type ||
        a->gmlStackType != b->gmlStackType || a->assetRefType != b->assetRefType) {
        return false;
    }
    switch (a->type) {
        case RVALUE_REAL:
            return memcmp(&a->realValue, &b->realValue, sizeof(GMLReal)) == 0;
        case RVALUE_INT32:
        case RVALUE_BOOL:
        case RVALUE_ASSETREF:
#ifndef NO_RVALUE_INT64
        case RVALUE_INT64:
#endif
            return a->integerValue == b->integerValue;
        case RVALUE_STRING:
            return strcmp(a->stringValue, b->stringValue) == 0;
        case RVALUE_ARRAY:
            return a->arrayCensusIndex == b->arrayCensusIndex;
#if IS_WAD17_OR_HIGHER_ENABLED
        case RVALUE_METHOD:
            return a->methodCensusIndex == b->methodCensusIndex;
#endif
        case RVALUE_STRUCT:
            return a->structInstanceId == b->structInstanceId;
        case RVALUE_UNDEFINED:
        default:
            return true;
    }
}

static void compareStaticTransfers(const SpikeStaticTransfer* expected, const SpikeStaticTransfer* actual,
    int32_t* mappingMismatches, int32_t* parentMismatches, int32_t* initializedMismatches, int32_t* contentMismatches) {
    *mappingMismatches = 0;
    *parentMismatches = 0;
    *initializedMismatches = 0;
    *contentMismatches = 0;

    repeat(SPIKE_LIFECYCLE_STATIC_TABLE_SIZE, index) {
        if (expected->initialized[index] != actual->initialized[index]) {
            (*initializedMismatches)++;
        }
    }

    if (expected->entryCount != actual->entryCount) {
        *mappingMismatches += abs(expected->entryCount - actual->entryCount);
    }
    int32_t sharedEntries = expected->entryCount < actual->entryCount ? expected->entryCount : actual->entryCount;
    repeat(sharedEntries, index) {
        const SpikeStaticEntryTransfer* a = &expected->entries[index];
        const SpikeStaticEntryTransfer* b = &actual->entries[index];
        if (a->codeIndex != b->codeIndex || a->instanceId != b->instanceId ||
            a->constructorCodeIndex != b->constructorCodeIndex || a->pinned != b->pinned) {
            (*mappingMismatches)++;
        }
        if (a->parentCodeIndex != b->parentCodeIndex || a->parentInstanceId != b->parentInstanceId) {
            (*parentMismatches)++;
        }
        if (a->unsupportedContent != b->unsupportedContent || a->selfVarCount != b->selfVarCount) {
            (*contentMismatches)++;
        }
        int32_t sharedVars = a->selfVarCount < b->selfVarCount ? a->selfVarCount : b->selfVarCount;
        if (sharedVars > SPIKE_STATIC_SELFVAR_CAPACITY) sharedVars = SPIKE_STATIC_SELFVAR_CAPACITY;
        repeat(sharedVars, varIndex) {
            if (!staticVarTransfersEqual(&a->selfVars[varIndex], &b->selfVars[varIndex])) {
                (*contentMismatches)++;
            }
        }
    }
}

static bool decodeStaticVar(const SpikeLifecycleWorld* world, const SpikeStaticVarTransfer* var, RValue* out) {
    *out = RValue_makeUndefined();
    bool decodable = true;
    switch (var->type) {
        case RVALUE_UNDEFINED:
            break;
        case RVALUE_REAL:
            *out = RValue_makeReal(var->realValue);
            break;
        case RVALUE_INT32:
            *out = RValue_makeInt32((int32_t) var->integerValue);
            break;
        case RVALUE_BOOL:
            *out = RValue_makeBool(var->integerValue != 0);
            break;
        case RVALUE_ASSETREF:
            *out = RValue_makeAssetRef((int32_t) var->integerValue, var->assetRefType);
            break;
#ifndef NO_RVALUE_INT64
        case RVALUE_INT64:
            *out = RValue_makeInt64(var->integerValue);
            break;
#endif
        case RVALUE_STRING:
            // Weak view of transfer memory; Instance_setSelfVar copies it immediately.
            *out = RValue_makeString(var->stringValue);
            break;
        case RVALUE_ARRAY:
            if (var->arrayCensusIndex < 0) {
                *out = RValue_makeArrayWeak(nullptr);
            } else if (var->arrayCensusIndex < arrlen(world->censusArrays)) {
                *out = RValue_makeArrayWeak(world->censusArrays[var->arrayCensusIndex]);
            } else {
                decodable = false;
            }
            break;
#if IS_WAD17_OR_HIGHER_ENABLED
        case RVALUE_METHOD:
            if (var->methodCensusIndex < 0) {
                *out = RValue_makeMethodWeak(nullptr);
            } else if (var->methodCensusIndex < arrlen(world->censusMethods)) {
                *out = RValue_makeMethodWeak(world->censusMethods[var->methodCensusIndex]);
            } else {
                decodable = false;
            }
            break;
#endif
        case RVALUE_STRUCT:
            *out = RValue_makeStructWeak(findRegistryStructByInstanceId(world, var->structInstanceId));
            if (var->structInstanceId != 0 && out->structInst == nullptr) decodable = false;
            break;
        default:
            decodable = false;
            break;
    }
    if (!decodable) return false;
    out->gmlStackType = var->gmlStackType;
    out->assetRefType = var->assetRefType;
    return true;
}

static bool restoreStaticSelfVars(SpikeLifecycleWorld* world, Instance* s, const SpikeStaticEntryTransfer* entry) {
    if (entry->unsupportedContent || entry->selfVarCount > SPIKE_STATIC_SELFVAR_CAPACITY) return false;
    bool restored = true;
    for (int32_t index = 0; index < entry->selfVarCount; index++) {
        const SpikeStaticVarTransfer* var = &entry->selfVars[index];
        if (!var->occupied) {
            restored = false;
            continue;
        }
        RValue value;
        if (!decodeStaticVar(world, var, &value)) {
            restored = false;
            continue;
        }
        Instance_setSelfVar(s, var->varId, value);
    }
    return restored;
}

static const char* staticStructName(uint32_t instanceId) {
    if (instanceId == 100105) return "staticStruct1";
    if (instanceId == 100106) return "staticStruct2";
    return "staticStruct";
}

// Reinstalls the static payload into the session's reused VMContext and then
// independently captures/compares the just-installed object state. The input
// payload is the sole source for table mapping, initialized bits, parent
// provenance, and static selfVar contents. After validation, one int field is
// mutated to simulate a runtime generation; the next teardown must carry that
// changed value forward, defeating deterministic-reset false positives.
static void installStaticState(SpikeLifecycleWorld* world, const SpikeStaticTransfer* transfer, bool transferUsed) {
    VMContext* vm = world->vm;
    require(vm != nullptr);
    require(vm->staticInitialized == nullptr);
    require(vm->staticStructs == nullptr);

    world->staticTransferUsed = transferUsed;
    vm->staticInitialized = (bool*) safeCalloc(SPIKE_LIFECYCLE_STATIC_TABLE_SIZE, sizeof(bool));
    memcpy(vm->staticInitialized, transfer->initialized, sizeof(bool) * SPIKE_LIFECYCLE_STATIC_TABLE_SIZE);
    vm->staticStructs = (Instance**) safeCalloc(SPIKE_LIFECYCLE_STATIC_TABLE_SIZE, sizeof(Instance*));

    for (int32_t entryIndex = 0; entryIndex < transfer->entryCount; entryIndex++) {
        const SpikeStaticEntryTransfer* entry = &transfer->entries[entryIndex];
        if (0 > entry->codeIndex || entry->codeIndex >= SPIKE_LIFECYCLE_STATIC_TABLE_SIZE) {
            world->staticMappingMismatches++;
            continue;
        }
        Instance* s = worldCreateStruct(world, entry->instanceId, staticStructName(entry->instanceId));
        s->pinned = entry->pinned;
        s->constructorCodeIndex = entry->constructorCodeIndex;
        if (!restoreStaticSelfVars(world, s, entry)) {
            world->staticContentMismatches++;
        }
        vm->staticStructs[entry->codeIndex] = s;
    }

    // Raw staticParent links mirror VM_copyStatic: they are provenance links,
    // not owning strong refs. Restore them only after every table entry exists.
    for (int32_t entryIndex = 0; entryIndex < transfer->entryCount; entryIndex++) {
        const SpikeStaticEntryTransfer* entry = &transfer->entries[entryIndex];
        if (0 > entry->codeIndex || entry->codeIndex >= SPIKE_LIFECYCLE_STATIC_TABLE_SIZE) continue;
        Instance* child = vm->staticStructs[entry->codeIndex];
        if (child == nullptr) continue;
        if (entry->parentCodeIndex >= 0 && entry->parentCodeIndex < SPIKE_LIFECYCLE_STATIC_TABLE_SIZE) {
            child->staticParent = vm->staticStructs[entry->parentCodeIndex];
        } else if (entry->parentInstanceId != 0) {
            child->staticParent = findRegistryStructByInstanceId(world, entry->parentInstanceId);
        }
    }

    SpikeStaticTransfer observed;
    captureStaticTransfer(world, &observed);
    int32_t mappingMismatches = 0;
    int32_t parentMismatches = 0;
    int32_t initializedMismatches = 0;
    int32_t contentMismatches = 0;
    compareStaticTransfers(transfer, &observed,
        &mappingMismatches, &parentMismatches, &initializedMismatches, &contentMismatches);
    world->staticMappingMismatches += mappingMismatches;
    world->staticParentMismatches += parentMismatches;
    world->staticInitializedMismatches += initializedMismatches;
    world->staticContentMismatches += contentMismatches;

    // Simulated runtime evolution AFTER transfer validation. staticStruct1:52
    // starts at 100 in the seed and increments once per install generation.
    if (vm->staticStructs[0] != nullptr) {
        RValue generation = Instance_getSelfVar(vm->staticStructs[0], 52);
        if (generation.type == RVALUE_INT32) {
            Instance_setSelfVar(vm->staticStructs[0], 52, RValue_makeInt32(generation.int32 + 1));
        }
    }
}

// ===[ Session lifecycle ]===

SpikeLifecycleSession* spike_lifecycle_session_create(void) {
    SpikeLifecycleSession* session = (SpikeLifecycleSession*) safeCalloc(1, sizeof(SpikeLifecycleSession));
    session->vm = (VMContext*) safeCalloc(1, sizeof(VMContext));
    return session;
}

const void* spike_lifecycle_session_vm_identity(const SpikeLifecycleSession* session) {
    return session != nullptr ? (const void*) session->vm : nullptr;
}

void spike_lifecycle_session_free(SpikeLifecycleSession* session) {
    if (session == nullptr) return;
    VMContext* vm = session->vm;
    if (vm != nullptr) {
        // Correct usage is after the final world teardown: per-world VM payload
        // is already gone, while this allocation itself is the long-lived owner.
        require(vm->staticInitialized == nullptr);
        require(vm->staticStructs == nullptr);
        require(vm->globalScopeInstance == nullptr);
#ifdef ENABLE_WAD17
        require(vm->exception == nullptr);
        require(vm->parkedException == nullptr);
#endif
        free(vm);
    }
    free(session);
}

// ===[ Install ]===

SpikeLifecycleWorld* spike_lifecycle_install(SpikeLifecycleSession* session) {
    requireNotNull(session);
    SpikeLifecycleWorld* world = (SpikeLifecycleWorld*) safeCalloc(1, sizeof(SpikeLifecycleWorld));
    world->session = session;
    world->vm = session->vm;

    DataWin modernDw;
    initModernDataWin(&modernDw);
    DataWin legacyDw;
    initLegacyDataWin(&legacyDw);

    // --- Arrays (all census-tracked) ---
    GMLArray* sharedArr = trackArray(world, GMLArray_create(&modernDw, 4), "sharedArr");
    GMLArray* cycArr = trackArray(world, GMLArray_create(&modernDw, 1), "cycArr");
    GMLArray* crossA = trackArray(world, GMLArray_create(&modernDw, 1), "crossA");
    GMLArray* crossB = trackArray(world, GMLArray_create(&modernDw, 1), "crossB");
    GMLArray* nestedArr = trackArray(world, GMLArray_create(&modernDw, 2), "nestedArr");
    GMLArray* leafArr1 = trackArray(world, GMLArray_create(&modernDw, 1), "leafArr1");
    GMLArray* leafArr2 = trackArray(world, GMLArray_create(&modernDw, 1), "leafArr2");
    GMLArray* legacyArr = trackArray(world, GMLArray_create(&legacyDw, 0), "legacyArr");
    GMLArray* staticArr = trackArray(world, GMLArray_create(&modernDw, 2), "staticArr");

    // Array contents. GMLArray_set copies an independent strong reference into
    // the slot, exactly like engine writes through RValue_copyIntoSlot.
    GMLArray_set(nestedArr, 0, RValue_makeArrayWeak(leafArr1));
    GMLArray_set(nestedArr, 1, RValue_makeArrayWeak(leafArr2));
    GMLArray_set(leafArr1, 0, RValue_makeString("leaf-one"));
    GMLArray_set(leafArr2, 0, RValue_makeReal(2.5));

    GMLArray_set(sharedArr, 0, RValue_makeReal(3.5));
    GMLArray_set(sharedArr, 1, RValue_makeString("shared-string"));
    GMLArray_set(sharedArr, 2, RValue_makeArrayWeak(nestedArr));
    GMLArray_set(sharedArr, 3, RValue_makeInt32(77));

    // Pure self-cycle: cycArr[0] holds a STRONG ref to cycArr itself. Without
    // the teardown element walk this array can never reach refcount zero.
    GMLArray_set(cycArr, 0, RValue_makeArrayWeak(cycArr));

    // Cross-array cycle: crossA[0] -> crossB, crossB[0] -> crossA.
    GMLArray_set(crossA, 0, RValue_makeArrayWeak(crossB));
    GMLArray_set(crossB, 0, RValue_makeArrayWeak(crossA));

    // Legacy 2D array: row 0 scalars plus one owned string and a row-1 entry
    // through the packed GML stride index.
    GMLArray_set(legacyArr, 0, RValue_makeReal(1.0));
    GMLArray_set(legacyArr, 1, RValue_makeString("legacy-cell"));
    GMLArray_set(legacyArr, GML_LEGACY_ARRAY_STRIDE + 1, RValue_makeReal(9.0));

    GMLArray_set(staticArr, 0, RValue_makeReal(42.0));
    GMLArray_set(staticArr, 1, RValue_makeString("static-value"));

    // --- Methods ---
    GMLMethod* sharedMethod = trackMethod(world, GMLMethod_create(42, 100001), "sharedMethod");
    GMLMethod* unresolvedMethod = trackMethod(world, GMLMethod_createUnresolved("scr_missing_in_action", 0), "unresolvedMethod");

    // --- Struct registry ---
    Instance* structA = worldCreateStruct(world, 100101, "structA");
    Instance* structB = worldCreateStruct(world, 100102, "structB");
    Instance* structC = worldCreateStruct(world, 100103, "structC");
    Instance* globalStruct = worldCreateStruct(world, 100104, "globalStruct");

    // Struct cycle A <-> B through strong selfVars edges.
    Instance_setSelfVar(structA, 11, RValue_makeArrayWeak(sharedArr));
    Instance_setSelfVar(structA, 12, RValue_makeStructWeak(structB));
    Instance_setSelfVar(structA, 13, RValue_makeString("struct-a-label"));

    Instance_setSelfVar(structB, 31, RValue_makeMethodWeak(unresolvedMethod));
    Instance_setSelfVar(structB, 32, RValue_makeStructWeak(structA));
    Instance_setSelfVar(structB, 33, RValue_makeReal(6.25));

    Instance_setSelfVar(structC, 21, RValue_makeArrayWeak(cycArr));
    Instance_setSelfVar(structC, 22, RValue_makeInt32(1234));

    Instance_setSelfVar(globalStruct, 41, RValue_makeReal(1.5));
    Instance_setSelfVar(globalStruct, 42, RValue_makeInt32(7));

    // --- VM state (real VMContext static/exception fields) ---
    // The VMContext allocation is session-long. Only table/reference payload is
    // reinstalled per world; the first install uses the seed payload, while all
    // later installs decode the prior teardown's captured transfer.
    SpikeStaticTransfer seedTransfer;
    const SpikeStaticTransfer* staticTransfer = &session->transfer;
    bool staticTransferUsed = session->hasTransfer;
    if (!staticTransferUsed) {
        seedStaticTransfer(&seedTransfer);
        staticTransfer = &seedTransfer;
    }
    installStaticState(world, staticTransfer, staticTransferUsed);
    VMContext* vm = world->vm;

    // globalScopeInstance is NOT registry-registered in the real engine
    // (VM_reset creates/frees it directly); mirror that exactly.
    vm->globalScopeInstance = Instance_create(0, STRUCT_OBJECT_INDEX, 0, 0);
    Instance_setSelfVar(vm->globalScopeInstance, 100, RValue_makeArrayWeak(sharedArr));
    Instance_setSelfVar(vm->globalScopeInstance, 101, RValue_makeString("global-save-slot"));
    Instance_setSelfVar(vm->globalScopeInstance, 102, RValue_makeStructWeak(globalStruct));

#ifdef ENABLE_WAD17
    // Exception state. Frame-boundary quiescence means no ACTIVE exception in
    // a real capture, but teardown must be robust to their presence and must
    // null both pointers after free; the population exercises exactly that.
    vm->exception = (VMException*) safeMalloc(sizeof(VMException));
    vm->exception->message = safeStrdup("simulated unwinding exception");
    vm->parkedException = (VMException*) safeMalloc(sizeof(VMException));
    vm->parkedException->message = safeStrdup("simulated parked exception");
#endif

    // --- Live instances ---
    Instance* inst1 = worldCreateInstance(world, 100001, 5);
    Instance_setSelfVar(inst1, 7, RValue_makeArrayWeak(sharedArr));
    Instance_setSelfVar(inst1, 9, RValue_makeMethodWeak(sharedMethod));
    Instance_setSelfVar(inst1, 1, RValue_makeReal(100.0));
    arrput(inst1->collisionCells, SpatialGrid_packGridCoordinates(0, 0));
    arrput(inst1->collisionCells, SpatialGrid_packGridCoordinates(1, 0));

    Instance* inst2 = worldCreateInstance(world, 100002, 5);
    Instance_setSelfVar(inst2, 8, RValue_makeArrayWeak(legacyArr));
    Instance_setSelfVar(inst2, 10, RValue_makeStructWeak(structC));
    Instance_setSelfVar(inst2, 2, RValue_makeString("inst2-name"));

    Instance* inst3 = worldCreateInstance(world, 100003, 7);
    Instance_setSelfVar(inst3, 3, RValue_makeReal(0.5));

    // --- Per-object instance lists (borrowed, non-owning) ---
    world->instancesByObject = (Instance***) safeCalloc(SPIKE_OBJECT_LIST_COUNT, sizeof(Instance**));
    arrput(world->instancesByObject[0], inst1);
    arrput(world->instancesByObject[0], inst2);
    arrput(world->instancesByObject[2], inst3);

    // --- Saved persistent-room states ---
    world->savedRoomStateCount = SPIKE_SAVED_ROOM_COUNT;
    world->savedRoomStates = (SavedRoomState*) safeCalloc(SPIKE_SAVED_ROOM_COUNT, sizeof(SavedRoomState));
    SavedRoomState* room0 = &world->savedRoomStates[0];
    room0->initialized = true;
    Instance* savedInst = Instance_create(100010, 5, 16, 32);
    hmput(world->instancesById, savedInst->instanceId, savedInst);
    Instance_setSelfVar(savedInst, 61, RValue_makeArrayWeak(sharedArr));
    Instance_setSelfVar(savedInst, 62, RValue_makeString("saved-inst"));
    arrput(room0->instances, savedInst);
    arrput(savedInst->collisionCells, SpatialGrid_packGridCoordinates(2, 2));
    // room1 stays uninitialized/empty.

    // --- ds pools ---
    {
        DsMapEntry* map = nullptr;
        shput(map, safeStrdup("inv"), strongArrayRef(crossA));
        shput(map, safeStrdup("label"), ownedString("map-label"));
        shput(map, safeStrdup("cfg"), strongStructRef(structA));
        arrput(world->dsMapPool, map);
    }
    {
        DsList list = {0};
        arrput(list.items, strongArrayRef(sharedArr));
        arrput(list.items, RValue_makeReal(99.0));
        arrput(list.items, ownedString("list-entry"));
        arrput(world->dsListPool, list);
    }
    {
        DsQueue queue = {0};
        arrput(queue.items, strongMethodRef(sharedMethod));
        arrput(queue.items, RValue_makeInt32(7));
        arrput(world->dsQueuePool, queue);
    }
    {
        DsPriority priority = {0};
        DsPriorityItem item = {0};
        item.depth = 1.5;
        item.item = strongStructRef(structB);
        arrput(priority.items, item);
        arrput(world->dsPriorityPool, priority);
    }
    {
        DsStack stack = {0};
        arrput(stack.items, strongArrayRef(nestedArr));
        arrput(world->dsStackPool, stack);
    }
    {
        DsGrid grid = {0};
        grid.width = 4;
        grid.height = 3;
        size_t count = (size_t) grid.width * (size_t) grid.height;
        grid.items = (RValue*) safeMalloc(count * sizeof(RValue));
        repeat(count, cellIndex) {
            grid.items[cellIndex] = RValue_makeReal(0.0);
        }
        grid.items[0] = strongArrayRef(cycArr);
        grid.items[5] = ownedString("grid-cell-five");
        grid.items[11] = strongArrayRef(legacyArr);
        arrput(world->dsGridPool, grid);
    }

    // --- GML buffers (the cleanupState leak-gap target) ---
    {
        GmlBuffer buf0 = {0};
        buf0.data = (uint8_t*) safeMalloc(64);
        memset(buf0.data, 0xAB, 64);
        buf0.size = 64;
        buf0.usedSize = 64;
        buf0.alignment = 1;
        buf0.type = GML_BUFFER_FIXED;
        buf0.isValid = true;
        arrput(world->gmlBufferPool, buf0);

        GmlBuffer buf1 = {0};
        buf1.data = (uint8_t*) safeMalloc(128);
        memset(buf1.data, 0xCD, 128);
        buf1.size = 128;
        buf1.usedSize = 100;
        buf1.alignment = 4;
        buf1.type = GML_BUFFER_GROW;
        buf1.isValid = true;
        arrput(world->gmlBufferPool, buf1);

        // Tombstone: buffer_delete'd slot with released storage.
        GmlBuffer buf2 = {0};
        buf2.isValid = false;
        arrput(world->gmlBufferPool, buf2);
    }

    // --- mp grids ---
    {
        MpGrid mp = {0};
        mp.inUse = true;
        mp.left = 0;
        mp.top = 0;
        mp.hcells = 8;
        mp.vcells = 6;
        mp.cellWidth = 16;
        mp.cellHeight = 16;
        mp.cells = (uint8_t*) safeCalloc((size_t) (mp.hcells * mp.vcells), sizeof(uint8_t));
        mp.cells[0] = 1;
        arrput(world->mpGridPool, mp);

        MpGrid tombstone = {0};
        tombstone.inUse = false;
        arrput(world->mpGridPool, tombstone);
    }

    // --- call_later callbacks ---
    {
        CallLaterEntry entry = {0};
        entry.executing = false;
        entry.units = 30;
        entry.period = 1.0;
        entry.elapsed = 0.0;
        entry.callback = strongMethodRef(sharedMethod);
        arrput(world->callLaterEntries, entry);
    }

    // --- INI state (real parser) ---
    world->currentIni = Ini_parse("[save]\nroom=12\nname=hero\n[flags]\nmet_demon=1\n");
    world->currentIniPath = safeStrdup("save.ini");
    world->cachedIni = Ini_parse("[settings]\nvolume=0.8\n");
    world->cachedIniPath = safeStrdup("settings.ini");

    // --- Open text file entries ---
    {
        OpenTextFile* file = &world->openTextFiles[0];
        file->content = safeStrdup("line one\nline two\n");
        file->writeBuffer = safeStrdup("partial-write");
        file->filePath = safeStrdup("notes.txt");
        file->readPos = 5;
        file->contentLen = 18;
        file->isWriteMode = false;
        file->isOpen = true;
    }

    // --- file_find_* session ---
    arrput(world->fileFindResults, safeStrdup("save0.dat"));
    arrput(world->fileFindResults, safeStrdup("save1.dat"));
    arrput(world->fileFindResults, safeStrdup("save2.dat"));
    world->fileFindPosition = 1;

    // --- Spatial grid ---
    // Real SpatialGrid type. spatial_grid.c itself is outside this link
    // closure (SpatialGrid_syncGrid pulls Collision_computeBBox and the VM),
    // so the spike constructs/frees the real type with the exact sequence
    // SpatialGrid_create/SpatialGrid_free use. The grid holds only borrowed
    // non-owning instance pointers, so this is faithful lifecycle behavior.
    {
        uint32_t roomWidth = 640;
        uint32_t roomHeight = 480;
        SpatialGrid* grid = (SpatialGrid*) safeCalloc(1, sizeof(SpatialGrid));
        grid->gridWidth = (int16_t) ((roomWidth / SPATIAL_GRID_CELL_SIZE) + 1);
        grid->gridHeight = (int16_t) ((roomHeight / SPATIAL_GRID_CELL_SIZE) + 1);
        int32_t totalCells = grid->gridWidth * grid->gridHeight;
        grid->grid = (Instance***) safeCalloc((size_t) totalCells, sizeof(Instance**));
        arrput(grid->grid[SpatialGrid_cellIndex(grid, 0, 0)], inst1);
        arrput(grid->grid[SpatialGrid_cellIndex(grid, 1, 0)], inst1);
        arrput(grid->grid[SpatialGrid_cellIndex(grid, 0, 0)], inst2);
        arrput(grid->grid[SpatialGrid_cellIndex(grid, 2, 2)], savedInst);
        arrput(grid->dirtyInstances, (int32_t) inst3->instanceId);
        world->spatialGrid = grid;
    }

    // Drop every creation reference: each census object is now owned exactly
    // by its strong container edges, matching engine ownership semantics.
    repeat(arrlen(world->censusArrays), index) {
        GMLArray_decRef(world->censusArrays[index]);
    }
    repeat(arrlen(world->censusMethods), index) {
        GMLMethod_decRef(world->censusMethods[index]);
    }

    return world;
}

// ===[ Population stats ]===

void spike_lifecycle_population_stats(const SpikeLifecycleWorld* world, SpikeLifecyclePopulationStats* out) {
    memset(out, 0, sizeof(*out));
    out->arrayCount = (int32_t) arrlen(world->censusArrays);
    out->methodCount = (int32_t) arrlen(world->censusMethods);
    out->structCount = (int32_t) arrlen(world->structInstances);
    out->liveInstanceCount = (int32_t) arrlen(world->instances);
    if (world->savedRoomStates != nullptr) {
        for (int32_t roomIndex = 0; roomIndex < world->savedRoomStateCount; roomIndex++) {
            out->savedInstanceCount += (int32_t) arrlen(world->savedRoomStates[roomIndex].instances);
        }
    }

    int64_t sum = 0;
    repeat(arrlen(world->censusArrays), index) {
        GMLArray* arr = world->censusArrays[index];
        sum += arr->refCount;
        if (index < SPIKE_LIFECYCLE_ARRAY_POPULATION) {
            out->arrays[index].name = world->censusArrayNames[index];
            out->arrays[index].identity = (uint32_t) index;
            out->arrays[index].refCount = arr->refCount;
        }
    }
    repeat(arrlen(world->censusMethods), index) {
        GMLMethod* method = world->censusMethods[index];
        sum += method->refCount;
        if (index < SPIKE_LIFECYCLE_METHOD_POPULATION) {
            out->methods[index].name = world->censusMethodNames[index];
            out->methods[index].identity = (uint32_t) index;
            out->methods[index].refCount = method->refCount;
        }
    }
    repeat(arrlen(world->structInstances), index) {
        Instance* inst = world->structInstances[index];
        sum += inst->refCount;
        if (index < SPIKE_LIFECYCLE_STRUCT_POPULATION) {
            out->structs[index].name = world->structNames[index];
            out->structs[index].identity = inst->instanceId;
            out->structs[index].refCount = inst->refCount;
        }
    }
    out->refcountSum = sum;

    out->staticTransferUsed = world->staticTransferUsed;
    VMContext* vm = world->vm;
    if (vm != nullptr && vm->staticStructs != nullptr) {
        out->staticTableSize = SPIKE_LIFECYCLE_STATIC_TABLE_SIZE;
        repeat(SPIKE_LIFECYCLE_STATIC_TABLE_SIZE, codeIndex) {
            Instance* staticStruct = vm->staticStructs[codeIndex];
            if (vm->staticInitialized != nullptr && vm->staticInitialized[codeIndex]) {
                out->staticInitializedCount++;
                out->staticInitializedMask |= 1u << codeIndex;
            }
            if (staticStruct == nullptr) continue;
            SpikeLifecycleStaticFact* fact = &out->staticEntries[out->staticEntryCount++];
            fact->codeIndex = (int32_t) codeIndex;
            fact->instanceId = staticStruct->instanceId;
            fact->constructorCodeIndex = staticStruct->constructorCodeIndex;
            fact->pinned = staticStruct->pinned;
            fact->parentCodeIndex = -1;
            fact->parentInstanceId = staticStruct->staticParent != nullptr ? staticStruct->staticParent->instanceId : 0;
            out->staticEntryMask |= 1u << codeIndex;
            if (staticStruct->staticParent != nullptr) {
                repeat(SPIKE_LIFECYCLE_STATIC_TABLE_SIZE, parentCodeIndex) {
                    if (vm->staticStructs[parentCodeIndex] == staticStruct->staticParent) {
                        out->staticParentLinkCount++;
                        fact->parentCodeIndex = (int32_t) parentCodeIndex;
                        break;
                    }
                }
            }
        }
        if (vm->staticStructs[0] != nullptr) {
            RValue generation = Instance_getSelfVar(vm->staticStructs[0], 52);
            if (generation.type == RVALUE_INT32) out->staticGeneration = generation.int32;
        }
    }
    out->staticMappingMismatches = world->staticMappingMismatches;
    out->staticParentMismatches = world->staticParentMismatches;
    out->staticInitializedMismatches = world->staticInitializedMismatches;
    out->staticContentMismatches = world->staticContentMismatches;
}

// ===[ Teardown ]===

// Clears every element of every census array: strong edges are dropped with
// RValue_free and the slot is neutralized to undefined. This is the
// array-cycle element walk. It runs while pin refs still hold every census
// object at refcount >= 1, so no decRef cascade can free memory mid-walk;
// afterwards no array-internal strong edge exists, so pure cycles (a[0]=a)
// and cross cycles (a<->b) collapse to exactly their pin refs.
static void clearCensusArrayElements(SpikeLifecycleWorld* world) {
    repeat(arrlen(world->censusArrays), index) {
        GMLArray* arr = world->censusArrays[index];
        if (arr->type == GML_LEGACY_ARRAY) {
            repeat(arr->legacy.rowCount, rowIndex) {
                GMLArrayRow* row = &arr->legacy.rows[rowIndex];
                repeat(row->length, columnIndex) {
                    RValue_free(&row->data[columnIndex]);
                    row->data[columnIndex] = RValue_makeUndefined();
                }
            }
        } else {
            repeat(arr->modern.length, elementIndex) {
                RValue_free(&arr->modern.data[elementIndex]);
                arr->modern.data[elementIndex] = RValue_makeUndefined();
            }
        }
    }
}

#ifdef ENABLE_WAD17
// Frees and NULLS the VM exception state. Nulling is the repair for the
// VM_reset lifecycle gap: vm.c:3669-3677 frees both exceptions without
// nulling, so a repeated VM_reset on the same context double-frees.
static void releaseVmExceptionState(VMContext* vm) {
    if (vm->parkedException != nullptr) {
        free(vm->parkedException->message);
        free(vm->parkedException);
        vm->parkedException = nullptr;
    }
    if (vm->exception != nullptr) {
        free(vm->exception->message);
        free(vm->exception);
        vm->exception = nullptr;
    }
}
#endif

void spike_lifecycle_teardown(SpikeLifecycleWorld* world, SpikeLifecycleTeardownResult* out) {
    memset(out, 0, sizeof(*out));
    VMContext* vm = world->vm;

    // Capture static-table semantics BEFORE any drain step. This payload is the
    // only input to the next install's static reconstruction: code-index mapping,
    // semantic struct identity/provenance, staticParent links, initialized bits,
    // and census-encoded static selfVar contents. Raw pointers deliberately do
    // not survive in the payload.
    SpikeStaticTransfer capturedTransfer;
    captureStaticTransfer(world, &capturedTransfer);
    if (world->session != nullptr) {
        world->session->transfer = capturedTransfer;
        world->session->hasTransfer = true;
    }
    out->staticEntriesTransferred = capturedTransfer.entryCount;
    repeat(SPIKE_LIFECYCLE_STATIC_TABLE_SIZE, codeIndex) {
        if (capturedTransfer.initialized[codeIndex]) {
            out->staticInitializedTransferred++;
            out->staticInitializedMask |= 1u << codeIndex;
        }
    }
    repeat(capturedTransfer.entryCount, entryIndex) {
        out->staticEntryMask |= 1u << capturedTransfer.entries[entryIndex].codeIndex;
        if (capturedTransfer.entries[entryIndex].parentCodeIndex >= 0) out->staticParentLinksTransferred++;
        if (capturedTransfer.entries[entryIndex].unsupportedContent) out->staticUnsupportedEntries++;
    }

    // Step 0: pin every census object. While pinned, no decRef cascade in any
    // drain step can reach refcount zero, which makes the element walk and the
    // final accounting immune to use-after-free regardless of graph topology.
    repeat(arrlen(world->censusArrays), index) {
        world->censusArrays[index]->refCount++;
    }
    repeat(arrlen(world->censusMethods), index) {
        world->censusMethods[index]->refCount++;
    }

    // Step 1: physics first. Void Stranger has no physics usage evidence
    // (spec section 1.1) and the population carries no live physics bodies;
    // instance teardown still passes through PhysicsEngine_destroyBody(nullptr)
    // inside Instance_freeContents. This hook documents the ordering position.
    // (no-op)

    // Step 2: VM references before instance memory. Unlike blind VM_reset,
    // this frees only VM-owned per-world memory: the static TABLES are released
    // after their semantic transfer payload has been captured, without destroying
    // the static STRUCTS, which are registry members torn down in the struct
    // phase. The VMContext allocation itself is session-long and is NOT freed
    // here; it is the reused install substrate asserted by the harness. Exception
    // pointers are nulled after free, repairing the VM_reset double-free gap on
    // repeat teardown.
    if (vm != nullptr) {
        free(vm->staticInitialized);
        vm->staticInitialized = nullptr;
        free(vm->staticStructs);
        vm->staticStructs = nullptr;

        Instance_free(vm->globalScopeInstance);
        vm->globalScopeInstance = nullptr;

#ifdef ENABLE_WAD17
        // The release helper runs TWICE on purpose. The engine gap being
        // repaired (vm.c VM_reset frees without nulling) only bites when a
        // second teardown pass hits the same VMContext; running the release
        // sequence again here exactly mirrors that repeat. With null-after-
        // free the second pass is a no-op; without it this is a double-free
        // that ASan reports immediately.
        releaseVmExceptionState(vm);
        releaseVmExceptionState(vm);
#endif

        // Deliberately no free(vm): session owns this long-lived allocation and
        // reuses it for the next install. All per-world VM payload above is gone.
        world->vm = nullptr;
    }

    // Step 3: live instances.
    repeat(arrlen(world->instances), i) {
        hmdel(world->instancesById, world->instances[i]->instanceId);
        Instance_free(world->instances[i]);
    }
    arrfree(world->instances);
    world->instances = nullptr;

    // Step 4: object lists. The engine keeps the backing arrays allocated for
    // Runner_reset reuse (Runner_clearAllObjectLists only arrsetlen's them);
    // the spike world ends here, so teardown releases the backing stores too.
    if (world->instancesByObject != nullptr) {
        repeat(SPIKE_OBJECT_LIST_COUNT, i) {
            arrsetlen(world->instancesByObject[i], 0);
            arrfree(world->instancesByObject[i]);
        }
        free(world->instancesByObject);
        world->instancesByObject = nullptr;
    }

    // Step 5: saved persistent-room states.
    if (world->savedRoomStates != nullptr) {
        repeat(world->savedRoomStateCount, i) {
            SavedRoomState* state = &world->savedRoomStates[i];
            repeat(arrlen(state->instances), j) {
                hmdel(world->instancesById, state->instances[j]->instanceId);
                Instance_free(state->instances[j]);
            }
            arrfree(state->instances);
            hmfree(state->tileLayerMap);
            arrfree(state->runtimeLayers);
        }
        free(world->savedRoomStates);
        world->savedRoomStates = nullptr;
    }

    // Step 6: particles/emitters. No donor evidence (spec section 1.1);
    // ordered hook documents the position. (no-op)

    // Step 7: ds pools BEFORE struct bulk-free, in cleanupState order.
    repeat(arrlen(world->dsMapPool), i) {
        DsMapEntry* map = world->dsMapPool[i];
        if (map != nullptr) {
            repeat(shlen(map), j) {
                free(map[j].key);
                RValue_free(&map[j].value);
            }
            shfree(map);
        }
    }
    arrfree(world->dsMapPool);
    world->dsMapPool = nullptr;

    repeat(arrlen(world->dsListPool), i) {
        DsList* list = &world->dsListPool[i];
        repeat(arrlen(list->items), j) {
            RValue_free(&list->items[j]);
        }
        arrfree(list->items);
    }
    arrfree(world->dsListPool);
    world->dsListPool = nullptr;

    repeat(arrlen(world->dsQueuePool), i) {
        DsQueue* queue = &world->dsQueuePool[i];
        repeat(arrlen(queue->items), j) {
            RValue_free(&queue->items[j]);
        }
        arrfree(queue->items);
    }
    arrfree(world->dsQueuePool);
    world->dsQueuePool = nullptr;

    repeat(arrlen(world->dsPriorityPool), i) {
        DsPriority* priority = &world->dsPriorityPool[i];
        repeat(arrlen(priority->items), j) {
            RValue_free(&priority->items[j].item);
        }
        arrfree(priority->items);
    }
    arrfree(world->dsPriorityPool);
    world->dsPriorityPool = nullptr;

    repeat(arrlen(world->dsStackPool), i) {
        DsStack* stack = &world->dsStackPool[i];
        repeat(arrlen(stack->items), j) {
            RValue_free(&stack->items[j]);
        }
        arrfree(stack->items);
    }
    arrfree(world->dsStackPool);
    world->dsStackPool = nullptr;

    repeat(arrlen(world->dsGridPool), i) {
        DsGrid* grid = &world->dsGridPool[i];
        size_t count = (size_t) grid->width * (size_t) grid->height;
        repeat(count, j) {
            RValue_free(&grid->items[j]);
        }
        free(grid->items);
    }
    arrfree(world->dsGridPool);
    world->dsGridPool = nullptr;

    // Gap fix 1: gmlBufferPool memory IS freed here. cleanupState never frees
    // it (runner.h:836); a snapshot teardown must not copy that leak into a
    // repeat-restore path.
    repeat(arrlen(world->gmlBufferPool), i) {
        free(world->gmlBufferPool[i].data);
    }
    arrfree(world->gmlBufferPool);
    world->gmlBufferPool = nullptr;

    // Step 8: call_later callbacks.
    repeat(arrlen(world->callLaterEntries), i) {
        RValue_free(&world->callLaterEntries[i].callback);
    }
    arrfree(world->callLaterEntries);
    world->callLaterEntries = nullptr;

    // Step 9: struct contents first. Struct memory stays allocated through
    // this phase so cross-struct decRefs never touch freed memory, matching
    // the cleanupState contents-first lesson. This phase also covers the
    // static structs: they are ordinary registry members here, so no static
    // table provenance is lost the way blind VM_reset would lose it.
    repeat(arrlen(world->structInstances), i) {
        Instance* s = world->structInstances[i];
        hmdel(world->instancesById, s->instanceId);
        s->structRegistryIndex = -1;
        Instance_freeContents(s);
    }

    // Step 10: array-cycle element walk. Drops every array-internal strong
    // edge while pins still protect all census objects. After this walk pure
    // cycles collapse to exactly their pin refs.
    clearCensusArrayElements(world);

    // Step 11a: struct refcount gate BEFORE bulk-free. Every registry struct
    // carries exactly one implicit registry ref; `pinned` only exempts static
    // structs from the runtime sweep, it is not an additional numeric ref. At
    // this point live/saved instances, VM globals, ds pools, struct contents,
    // and array elements have all drained their strong edges, so every struct
    // must be back at exactly 1. Bulk-free would otherwise silently hide this
    // accounting corruption from ASan/leaks and the allocation counter.
    repeat(arrlen(world->structInstances), i) {
        Instance* s = world->structInstances[i];
        if (s->refCount != 1) {
            out->structsLeaked++;
            out->leakedStructRefcountSum += s->refCount;
        }
    }

    // Step 11b: struct memory bulk-free (mirrors cleanupState: anything still
    // registered is freed regardless of refcount) + instancesById release.
    repeat(arrlen(world->structInstances), i) {
        free(world->structInstances[i]);
        out->structsFreed++;
    }
    arrfree(world->structInstances);
    world->structInstances = nullptr;
    arrfree(world->structNames);
    world->structNames = nullptr;
    hmfree(world->instancesById);
    world->instancesById = nullptr;

    // Step 12: unpin. A census object whose graph edges were fully drained and
    // cleared sits at exactly refcount 1 (the pin); the final decRef collects
    // it with no cascade because its elements are already undefined. Anything
    // above 1 still has an undrained strong edge: it is a leak, counted here
    // and independently visible to leaks(1) and the alloc-delta probe.
    repeat(arrlen(world->censusArrays), index) {
        GMLArray* arr = world->censusArrays[index];
        if (arr->refCount == 1) {
            GMLArray_decRef(arr);
            out->arraysFreed++;
        } else {
            out->arraysLeaked++;
            out->leakedRefcountSum += arr->refCount;
        }
    }
    repeat(arrlen(world->censusMethods), index) {
        GMLMethod* method = world->censusMethods[index];
        if (method->refCount == 1) {
            GMLMethod_decRef(method);
            out->methodsFreed++;
        } else {
            out->methodsLeaked++;
            out->leakedRefcountSum += method->refCount;
        }
    }

    // Step 13: maps/layers. The spike population carries no current-room
    // tile-layer/runtime-layer state (room payload ownership is spike rank 6,
    // not rank 2); ordered hook documents the position. (no-op)

    // Step 14: mp grids.
    repeat(arrlen(world->mpGridPool), i) {
        free(world->mpGridPool[i].cells);
    }
    arrfree(world->mpGridPool);
    world->mpGridPool = nullptr;

    // Step 15: async buffer save/load state. No donor evidence; ordered hook
    // documents the position. (no-op)

    // Step 16: INI state.
    if (world->currentIni != nullptr) {
        Ini_free(world->currentIni);
        world->currentIni = nullptr;
    }
    free(world->currentIniPath);
    world->currentIniPath = nullptr;
    if (world->cachedIni != nullptr) {
        Ini_free(world->cachedIni);
        world->cachedIni = nullptr;
    }
    free(world->cachedIniPath);
    world->cachedIniPath = nullptr;

    // Step 17: open files. Binary handles need the FileSystem vtable (outside
    // this closure, no donor evidence); text file entries are real.
    repeat(MAX_OPEN_TEXT_FILES, i) {
        OpenTextFile* file = &world->openTextFiles[i];
        if (file->isOpen) {
            free(file->content);
            free(file->writeBuffer);
            free(file->filePath);
            memset(file, 0, sizeof(*file));
        }
    }

    // Step 18: file_find_* enumeration session.
    repeat(arrlen(world->fileFindResults), i) {
        free(world->fileFindResults[i]);
    }
    arrfree(world->fileFindResults);
    world->fileFindResults = nullptr;
    world->fileFindPosition = 0;

    // Step 19: spatial grid. Mirrors SpatialGrid_free exactly. Cell arrays
    // hold borrowed instance pointers whose pointees are already freed;
    // arrfree never dereferences them, same as the engine ordering.
    if (world->spatialGrid != nullptr) {
        SpatialGrid* grid = world->spatialGrid;
        int32_t totalCells = grid->gridWidth * grid->gridHeight;
        repeat(totalCells, i) {
            arrfree(grid->grid[i]);
        }
        free(grid->grid);
        arrfree(grid->dirtyInstances);
        free(grid);
        world->spatialGrid = nullptr;
    }

    // Census bookkeeping memory (labels are string literals, arrays only).
    arrfree(world->censusArrays);
    arrfree(world->censusArrayNames);
    arrfree(world->censusMethods);
    arrfree(world->censusMethodNames);

    free(world);
}
