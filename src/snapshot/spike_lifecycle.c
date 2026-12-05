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

// ===[ World layout ]===

#define SPIKE_STATIC_TABLE_SIZE 4
#define SPIKE_SAVED_ROOM_COUNT 2
#define SPIKE_OBJECT_LIST_COUNT 3

struct SpikeLifecycleWorld {
    // VM state (real VMContext; only frame-boundary-reachable fields populated)
    VMContext* vm;

    // Live instances + lookup map
    Instance** instances; // stb_ds array
    struct { int key; Instance* value; }* instancesById; // stb_ds hashmap
    // Per-object instance lists (borrowed, non-owning Instance* arrays)
    Instance*** instancesByObject; // calloc'd array of stb_ds arrays

    // Persistent-room saved states (real SavedRoomState entries)
    SavedRoomState* savedRoomStates; // malloc'd array of SPIKE_SAVED_ROOM_COUNT
    int32_t savedRoomStateCount;

    // Struct registry (mirrors runner->structInstances)
    Instance** structInstances; // stb_ds array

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
    // trackMethod. Structs are not censused because struct memory is bulk-
    // freed through the registry regardless of refcounts, exactly like the
    // engine's cleanupState.
    GMLArray** censusArrays; // stb_ds array
    GMLMethod** censusMethods; // stb_ds array
};

// ===[ Install helpers ]===

static GMLArray* trackArray(SpikeLifecycleWorld* world, GMLArray* arr) {
    arrput(world->censusArrays, arr);
    return arr;
}

static GMLMethod* trackMethod(SpikeLifecycleWorld* world, GMLMethod* method) {
    arrput(world->censusMethods, method);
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
static Instance* worldCreateStruct(SpikeLifecycleWorld* world, uint32_t instanceId) {
    Instance* s = Instance_create(instanceId, STRUCT_OBJECT_INDEX, 0, 0);
    hmput(world->instancesById, s->instanceId, s);
    s->structRegistryIndex = (int32_t) arrlen(world->structInstances);
    arrput(world->structInstances, s);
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

// ===[ Install ]===

SpikeLifecycleWorld* spike_lifecycle_install(void) {
    SpikeLifecycleWorld* world = (SpikeLifecycleWorld*) safeCalloc(1, sizeof(SpikeLifecycleWorld));

    DataWin modernDw;
    initModernDataWin(&modernDw);
    DataWin legacyDw;
    initLegacyDataWin(&legacyDw);

    // --- Arrays (all census-tracked) ---
    GMLArray* sharedArr = trackArray(world, GMLArray_create(&modernDw, 4));
    GMLArray* cycArr = trackArray(world, GMLArray_create(&modernDw, 1));
    GMLArray* crossA = trackArray(world, GMLArray_create(&modernDw, 1));
    GMLArray* crossB = trackArray(world, GMLArray_create(&modernDw, 1));
    GMLArray* nestedArr = trackArray(world, GMLArray_create(&modernDw, 2));
    GMLArray* leafArr1 = trackArray(world, GMLArray_create(&modernDw, 1));
    GMLArray* leafArr2 = trackArray(world, GMLArray_create(&modernDw, 1));
    GMLArray* legacyArr = trackArray(world, GMLArray_create(&legacyDw, 0));
    GMLArray* staticArr = trackArray(world, GMLArray_create(&modernDw, 2));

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
    GMLMethod* sharedMethod = trackMethod(world, GMLMethod_create(42, 100001));
    GMLMethod* unresolvedMethod = trackMethod(world, GMLMethod_createUnresolved("scr_missing_in_action", 0));

    // --- Struct registry ---
    Instance* structA = worldCreateStruct(world, 100101);
    Instance* structB = worldCreateStruct(world, 100102);
    Instance* structC = worldCreateStruct(world, 100103);
    Instance* globalStruct = worldCreateStruct(world, 100104);
    Instance* staticStruct1 = worldCreateStruct(world, 100105);
    Instance* staticStruct2 = worldCreateStruct(world, 100106);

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

    // Static structs: pinned (matches VM_getOrCreateStaticStruct) and chained
    // through staticParent for static inheritance.
    staticStruct1->pinned = true;
    staticStruct1->constructorCodeIndex = 0;
    Instance_setSelfVar(staticStruct1, 51, RValue_makeArrayWeak(staticArr));
    Instance_setSelfVar(staticStruct1, 52, RValue_makeInt32(100));
    staticStruct2->pinned = true;
    staticStruct2->constructorCodeIndex = 1;
    staticStruct2->staticParent = staticStruct1;
    Instance_setSelfVar(staticStruct2, 53, RValue_makeString("static-child"));

    // --- VM state (real VMContext static/exception fields) ---
    world->vm = (VMContext*) safeCalloc(1, sizeof(VMContext));
    VMContext* vm = world->vm;
    vm->staticInitialized = (bool*) safeCalloc(SPIKE_STATIC_TABLE_SIZE, sizeof(bool));
    vm->staticInitialized[0] = true;
    vm->staticInitialized[1] = true;
    vm->staticInitialized[3] = true;
    vm->staticStructs = (Instance**) safeCalloc(SPIKE_STATIC_TABLE_SIZE, sizeof(Instance*));
    vm->staticStructs[0] = staticStruct1;
    vm->staticStructs[1] = staticStruct2;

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
    out->instanceCount = (int32_t) arrlen(world->instances);
    int64_t sum = 0;
    repeat(arrlen(world->censusArrays), index) {
        sum += world->censusArrays[index]->refCount;
    }
    repeat(arrlen(world->censusMethods), index) {
        sum += world->censusMethods[index]->refCount;
    }
    repeat(arrlen(world->structInstances), index) {
        sum += world->structInstances[index]->refCount;
    }
    out->refcountSum = sum;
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
    // this frees only VM-owned memory: the static TABLES are released without
    // destroying the static STRUCTS, which are registry members torn down in
    // the struct phase with full provenance. The exception pointers are nulled
    // after free, repairing the VM_reset double-free gap on repeat teardown.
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

        free(vm);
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

    // Step 11: struct memory bulk-free (mirrors cleanupState: anything still
    // registered is freed regardless of refcount) + instancesById release.
    repeat(arrlen(world->structInstances), i) {
        free(world->structInstances[i]);
        out->structsFreed++;
    }
    arrfree(world->structInstances);
    world->structInstances = nullptr;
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

    // Census bookkeeping memory.
    arrfree(world->censusArrays);
    arrfree(world->censusMethods);

    free(world);
}
