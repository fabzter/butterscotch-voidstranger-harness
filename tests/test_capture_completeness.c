// P1b Phase-1 Task-5 live-Runner completeness comparator and tamper harness.
// The comparator intentionally reads live Runner/VM state and independently
// compares it with decoded wire structs; capture chunk-byte deltas then prove
// that every serialized field is actually committed to the artifact.

#include "runner.h"
#include "snapshot/capture_semantic.h"
#include "snapshot/vssnap.h"

#include "gml_array.h"
#include "gml_method.h"
#include "instance.h"
#include "int_rvalue_hashmap.h"
#include "stb_ds.h"
#include "vm.h"
#include "log.h"

#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

void platformLog(const logType type, const char* format, va_list va) {
    (void) type;
    vfprintf(stderr, format, va);
}

BuiltinFunc VM_findBuiltin(VMContext* ctx, const char* name) {
    ptrdiff_t idx = shgeti(ctx->builtinMap, (char*) name);
    if (idx < 0) return nullptr;
    return ctx->builtinMap[idx].value;
}

#define CHECK(cond, ...) do { \
    if (!(cond)) { \
        fprintf(stderr, "FAIL %s:%d: ", __FILE__, __LINE__); \
        fprintf(stderr, __VA_ARGS__); \
        fputc('\n', stderr); \
        return false; \
    } \
} while (0)

#define CHECK_MAIN(cond, ...) do { \
    if (!(cond)) { \
        fprintf(stderr, "FAIL %s:%d: ", __FILE__, __LINE__); \
        fprintf(stderr, __VA_ARGS__); \
        fputc('\n', stderr); \
        return 1; \
    } \
} while (0)

#define BASE_DYNAMIC_VAR_ID 1001
#define DYN_A 1001
#define DYN_M 1005
#define DYN_Z 1009
#define NEXT_DYNAMIC_VAR_ID 1010
#define PLAYER_INFO_VAR_ID 7
#define OWNER_TOKEN UINT64_C(0x1122334455667788)
#define INVENTORY_OBJECT_INDEX 2

static char* copy_string(const char* string) {
    size_t len = strlen(string);
    char* out = (char*) malloc(len + 1);
    if (out == nullptr) return nullptr;
    memcpy(out, string, len + 1);
    return out;
}

static RValue strong_array_value(GMLArray* array) {
    RValue value = RValue_makeArrayWeak(array);
    value.ownsReference = true;
    return value;
}

static RValue weak_array_value(GMLArray* array) {
    return RValue_makeArrayWeak(array);
}

static RValue strong_method_value(GMLMethod* method) {
    RValue value = {0};
    value.type = RVALUE_METHOD;
    value.ownsReference = true;
    value.gmlStackType = GML_TYPE_VARIABLE;
    value.method = method;
    return value;
}

static RValue strong_struct_value(Instance* inst) {
    RValue value = RValue_makeStructWeak(inst);
    value.ownsReference = true;
    return value;
}

static RValue weak_struct_value(Instance* inst) {
    return RValue_makeStructWeak(inst);
}

static RValue owned_string_value(const char* string) {
    return RValue_makeOwnedString(strdup(string));
}

// Teardown contract: the tamper harness mutates live dimensions/lengths that
// also size heap allocations (grid width/height, array length, legacy row
// shapes). Freeing through mutated values would skip originally-allocated
// cells (leaks) or walk past the allocation. fixture_init records every
// allocation-bearing shape here; fixture_free restores the recorded values
// before releasing buffers, so teardown frees exactly what was allocated no
// matter which mutation ran.
typedef struct {
    int32_t gridWidth[2];
    int32_t gridHeight[2];
    int32_t sharedLength;
    void* sharedOwner;
    int32_t legacyRowCount;
    int32_t legacyRowLength[2];
    int32_t currentIniSections;
    int32_t currentIniKeys[2];
    int32_t cachedIniSections;
    int32_t cachedIniKeys[2];
    int32_t bufferSize;
    int32_t bufferUsedSize;
    int32_t bufferPosition;
    int32_t mpHcells;
    int32_t mpVcells;
    int32_t tilesX;
    int32_t tilesY;
    char* detachedMapKey; // heap key installed by MUT_DSCR_MAP_KEY (stb shfree does not free keys)
    char* addedMapKey;    // heap key installed by MUT_DSCR_MAP_COUNT
    char* detachedDisabledKey; // heap key installed by MUT_INST_DISABLED_KEY (stb shfree does not free keys)
} FixtureAllocRecord;

static GMLArray* alloc_legacy_array(const int32_t* rowLengths, int32_t rowCount) {
    GMLArray* array = (GMLArray*) calloc(1, sizeof(GMLArray));
    array->type = GML_LEGACY_ARRAY;
    array->refCount = 1;
    array->owner = nullptr; // legacy lane hard-fails any non-null owner at capture
    array->legacy.rowCount = rowCount;
    array->legacy.rowCapacity = rowCount;
    array->legacy.rows = (GMLArrayRow*) calloc((size_t) rowCount, sizeof(GMLArrayRow));
    for (int32_t row = 0; row < rowCount; row++) {
        array->legacy.rows[row].length = rowLengths[row];
        array->legacy.rows[row].capacity = rowLengths[row];
        array->legacy.rows[row].data = (RValue*) calloc((size_t) rowLengths[row], sizeof(RValue));
        for (int32_t col = 0; col < rowLengths[row]; col++) {
            array->legacy.rows[row].data[col] = RValue_makeUndefined();
        }
    }
    return array;
}

// Deterministic builtin stand-in for the fixture's builtinMap. The encoder
// only compares pointer identity against VM_findBuiltin, never calls it.
static RValue completeness_dummy_builtin(VMContext* ctx, RValue* args, int32_t argCount) {
    (void) ctx; (void) args; (void) argCount;
    return RValue_makeUndefined();
}

static GMLArray* alloc_modern_array(int32_t length) {
    GMLArray* array = (GMLArray*) calloc(1, sizeof(GMLArray));
    array->type = GML_MODERN_ARRAY;
    array->refCount = 1;
    array->modern.length = length;
    array->modern.capacity = length;
    if (length > 0) {
        array->modern.data = (RValue*) calloc((size_t) length, sizeof(RValue));
        for (int32_t i = 0; i < length; i++) array->modern.data[i] = RValue_makeReal(0);
    }
    return array;
}

static void put_selfvar(Instance* inst, int32_t key, RValue value) {
    RValue* slot = IntRValueHashMap_getOrInsertUndefined(&inst->selfVars, key);
    RValue_free(slot);
    *slot = value;
}

static void bulk_free_test_string(RValue* value) {
    if (value->type == RVALUE_STRING && value->ownsReference && value->string != nullptr) {
        free((void*) value->string);
        value->string = nullptr;
        value->ownsReference = false;
    }
}

static void bulk_free_test_array(GMLArray* array) {
    if (array == nullptr) return;
    if (array->type == GML_MODERN_ARRAY) {
        for (int32_t i = 0; i < array->modern.length; i++) bulk_free_test_string(&array->modern.data[i]);
        free(array->modern.data);
    } else {
        for (int32_t row = 0; row < array->legacy.rowCount; row++) {
            for (int32_t col = 0; col < array->legacy.rows[row].length; col++) {
                bulk_free_test_string(&array->legacy.rows[row].data[col]);
            }
            free(array->legacy.rows[row].data);
        }
        free(array->legacy.rows);
    }
    free(array);
}

static void bulk_free_test_instance(Instance* inst) {
    if (inst == nullptr) return;
    if (inst->selfVars.entries != nullptr) {
        for (uint32_t slot = 0; slot < inst->selfVars.capacity; slot++) {
            IntRValueEntry* entry = &inst->selfVars.entries[slot];
            if (entry->key != INT_RVALUE_HASHMAP_EMPTY_KEY) bulk_free_test_string(&entry->value);
        }
        free(inst->selfVars.entries);
    }
    arrfree(inst->collisionCells);
    free(inst);
}

static IniFile* make_ini(const char* sectionPrefix, const char* valuePrefix) {
    IniFile* ini = (IniFile*) calloc(1, sizeof(IniFile));
    ini->capacity = 2;
    ini->count = 2;
    ini->sections = (IniSection*) calloc(2, sizeof(IniSection));
    for (int s = 0; s < 2; s++) {
        char name[64];
        snprintf(name, sizeof(name), "%s-section-%d", sectionPrefix, s);
        ini->sections[s].name = copy_string(name);
        ini->sections[s].capacity = 2;
        ini->sections[s].count = 2;
        ini->sections[s].keys = (char**) calloc(2, sizeof(char*));
        ini->sections[s].values = (char**) calloc(2, sizeof(char*));
        for (int k = 0; k < 2; k++) {
            char key[64];
            char value[64];
            snprintf(key, sizeof(key), "key-%d-%d", s, k);
            snprintf(value, sizeof(value), "%s-value-%d-%d", valuePrefix, s, k);
            ini->sections[s].keys[k] = copy_string(key);
            ini->sections[s].values[k] = copy_string(value);
        }
    }
    return ini;
}

static void free_ini(IniFile* ini) {
    if (ini == nullptr) return;
    for (int s = 0; s < ini->count; s++) {
        free(ini->sections[s].name);
        for (int k = 0; k < ini->sections[s].count; k++) {
            free(ini->sections[s].keys[k]);
            free(ini->sections[s].values[k]);
        }
        free(ini->sections[s].keys);
        free(ini->sections[s].values);
    }
    free(ini->sections);
    free(ini);
}

typedef struct {
    DataWin dw;
    VMContext vm;
    Runner runner;

    const char* strgPtrs[3];
    Variable variStorage[5];
    GameObject objectStorage[6];
    bool staticInitializedStorage[4];
    Instance* staticStructStorage[4];
    Room rooms[2];
    RoomLayer layers[2];
    RoomLayerAssetsData assets;
    RoomLayerTilesData tilesData;
    RoomTile legacyTile;
    SpriteInstance sprite;
    RoomLayer savedLayers[1];
    RoomLayer mergedLayers[3];
    RoomLayerAssetsData savedAssets;
    RoomTile savedTile;
    uint32_t tilePixels[4];
    uint32_t tilePixelsWide[8];

    RunnerKeyboardState keyboard;
    RunnerMouseState mouse;
    RunnerGamepadState gamepads;

    GMLArray* shared;
    GMLArray* legacy;
    GMLArray* emptyArray;
    GMLMethod* script;
    GMLMethod* builtinMethod;
    GMLMethod* unresolvedMethod;
    FixtureAllocRecord alloc;
    GMLArray** extraArrays;
    GMLMethod** extraMethods;
    Instance** extraStructs;
    Instance** extraInstances;
    char** extraMapKeys;
    Instance* ordinaryStruct;
    Instance* staticParent;
    Instance* staticChild;
    Instance* globalScope;
    Instance* liveA;
    Instance* liveB;
    Instance* liveC;
    Instance* savedInstance;
} CompletenessFixture;

static void free_pool_rvalues(RValue* items) {
    arrfree(items);
}

static void fixture_free(CompletenessFixture* f) {
    // Restore recorded allocation shapes BEFORE any buffer walk: tamper runs
    // may have shrunk grid dims / array lengths that size these allocations.
    for (size_t i = 0; i < (size_t) arrlen(f->runner.dsGridPool) && i < 2; i++) {
        f->runner.dsGridPool[i].width = f->alloc.gridWidth[i];
        f->runner.dsGridPool[i].height = f->alloc.gridHeight[i];
    }
    if (f->shared != nullptr) {
        f->shared->modern.length = f->alloc.sharedLength;
        f->shared->owner = f->alloc.sharedOwner;
    }
    if (f->legacy != nullptr) {
        f->legacy->legacy.rowCount = f->alloc.legacyRowCount;
        for (int32_t row = 0; row < f->alloc.legacyRowCount && row < 2; row++) {
            f->legacy->legacy.rows[row].length = f->alloc.legacyRowLength[row];
        }
    }
    // Restore recorded counts so section/key/payload walks in the free path
    // cover exactly the originally allocated entries.
    if (f->runner.currentIni != nullptr) {
        f->runner.currentIni->count = f->alloc.currentIniSections;
        for (int s = 0; s < f->alloc.currentIniSections && s < 2; s++) {
            f->runner.currentIni->sections[s].count = f->alloc.currentIniKeys[s];
        }
    }
    if (f->runner.cachedIni != nullptr) {
        f->runner.cachedIni->count = f->alloc.cachedIniSections;
        for (int s = 0; s < f->alloc.cachedIniSections && s < 2; s++) {
            f->runner.cachedIni->sections[s].count = f->alloc.cachedIniKeys[s];
        }
    }
    if (arrlen(f->runner.gmlBufferPool) > 0) {
        f->runner.gmlBufferPool[0].size = f->alloc.bufferSize;
        f->runner.gmlBufferPool[0].usedSize = f->alloc.bufferUsedSize;
        f->runner.gmlBufferPool[0].position = f->alloc.bufferPosition;
    }
    if (arrlen(f->runner.mpGridPool) > 0) {
        f->runner.mpGridPool[0].hcells = f->alloc.mpHcells;
        f->runner.mpGridPool[0].vcells = f->alloc.mpVcells;
    }
    f->tilesData.tilesX = f->alloc.tilesX;
    f->tilesData.tilesY = f->alloc.tilesY;
    f->tilesData.tileData = f->tilePixels;
    if (f->runner.tileLayerMap != nullptr) hmfree(f->runner.tileLayerMap);
    if (f->runner.savedRoomStates != nullptr && f->runner.savedRoomStates[1].tileLayerMap != nullptr) {
        hmfree(f->runner.savedRoomStates[1].tileLayerMap);
    }
    for (size_t i = 0; i < (size_t) arrlen(f->runner.runtimeLayers); i++) {
        Runner_freeRuntimeLayer(&f->runner.runtimeLayers[i]);
    }
    arrfree(f->runner.runtimeLayers);
    if (f->runner.savedRoomStates != nullptr) {
        for (size_t i = 0; i < (size_t) arrlen(f->runner.savedRoomStates[1].runtimeLayers); i++) {
            Runner_freeRuntimeLayer(&f->runner.savedRoomStates[1].runtimeLayers[i]);
        }
        arrfree(f->runner.savedRoomStates[1].runtimeLayers);
        arrfree(f->runner.savedRoomStates[1].instances);
        free(f->runner.savedRoomStates);
    }

    for (size_t i = 0; i < (size_t) arrlen(f->runner.dsMapPool); i++) {
        if (f->runner.dsMapPool[i] != nullptr) shfree(f->runner.dsMapPool[i]);
    }
    free(f->alloc.detachedMapKey);
    free(f->alloc.addedMapKey);
    free(f->alloc.detachedDisabledKey);
    arrfree(f->runner.dsMapPool);
    for (size_t i = 0; i < (size_t) arrlen(f->runner.dsListPool); i++) free_pool_rvalues(f->runner.dsListPool[i].items);
    arrfree(f->runner.dsListPool);
    for (size_t i = 0; i < (size_t) arrlen(f->runner.dsQueuePool); i++) free_pool_rvalues(f->runner.dsQueuePool[i].items);
    arrfree(f->runner.dsQueuePool);
    for (size_t i = 0; i < (size_t) arrlen(f->runner.dsStackPool); i++) free_pool_rvalues(f->runner.dsStackPool[i].items);
    arrfree(f->runner.dsStackPool);
    for (size_t i = 0; i < (size_t) arrlen(f->runner.dsPriorityPool); i++) arrfree(f->runner.dsPriorityPool[i].items);
    arrfree(f->runner.dsPriorityPool);
    for (size_t i = 0; i < (size_t) arrlen(f->runner.dsGridPool); i++) {
        DsGrid* grid = &f->runner.dsGridPool[i];
        if (grid->items != nullptr) {
            int64_t cellCount = (int64_t) grid->width * (int64_t) grid->height;
            for (int64_t cell = 0; cell < cellCount; cell++) RValue_free(&grid->items[cell]);
        }
        free(grid->items);
    }
    arrfree(f->runner.dsGridPool);
    for (size_t i = 0; i < (size_t) arrlen(f->runner.gmlBufferPool); i++) free(f->runner.gmlBufferPool[i].data);
    arrfree(f->runner.gmlBufferPool);
    for (size_t i = 0; i < (size_t) arrlen(f->runner.mpGridPool); i++) free(f->runner.mpGridPool[i].cells);
    arrfree(f->runner.mpGridPool);

    free_ini(f->runner.currentIni);
    free_ini(f->runner.cachedIni);
    free(f->runner.currentIniPath);
    free(f->runner.cachedIniPath);

    arrfree(f->runner.instances);
    arrfree(f->runner.structInstances);
    arrfree(f->runner.eventDispatchInstances);
    arrfree(f->runner.instanceSnapshots);
    arrfree(f->runner.deferredInstanceDepthChanges);
    arrfree(f->runner.observedRandomizeSeeds);
    if (f->runner.disabledObjects != nullptr) shfree(f->runner.disabledObjects);
    free(f->runner.windowTitle);
    if (f->vm.varNameMap != nullptr) shfree(f->vm.varNameMap);
    if (f->vm.builtinMap != nullptr) shfree(f->vm.builtinMap);

    for (size_t i = 0; i < (size_t) arrlen(f->extraArrays); i++) bulk_free_test_array(f->extraArrays[i]);
    arrfree(f->extraArrays);
    for (size_t i = 0; i < (size_t) arrlen(f->extraMethods); i++) free(f->extraMethods[i]);
    arrfree(f->extraMethods);
    for (size_t i = 0; i < (size_t) arrlen(f->extraStructs); i++) bulk_free_test_instance(f->extraStructs[i]);
    arrfree(f->extraStructs);
    for (size_t i = 0; i < (size_t) arrlen(f->extraInstances); i++) bulk_free_test_instance(f->extraInstances[i]);
    arrfree(f->extraInstances);
    for (size_t i = 0; i < (size_t) arrlen(f->extraMapKeys); i++) free(f->extraMapKeys[i]);
    arrfree(f->extraMapKeys);
    bulk_free_test_array(f->shared);
    bulk_free_test_array(f->legacy);
    bulk_free_test_array(f->emptyArray);
    free(f->script);
    free(f->builtinMethod);
    free(f->unresolvedMethod);
    bulk_free_test_instance(f->ordinaryStruct);
    bulk_free_test_instance(f->staticParent);
    bulk_free_test_instance(f->staticChild);
    bulk_free_test_instance(f->globalScope);
    bulk_free_test_instance(f->liveA);
    bulk_free_test_instance(f->liveB);
    bulk_free_test_instance(f->liveC);
    bulk_free_test_instance(f->savedInstance);
    memset(f, 0, sizeof(*f));
}

static void fill_camera(GMLCamera* camera, int seed) {
    camera->allocated = true;
    camera->viewX = 1.0f + (float) seed;
    camera->viewY = 2.0f + (float) seed;
    camera->viewWidth = 320 + seed;
    camera->viewHeight = 180 + seed;
    camera->borderX = (uint32_t) (10 + seed);
    camera->borderY = (uint32_t) (20 + seed);
    camera->speedX = 3 + seed;
    camera->speedY = 4 + seed;
    camera->objectId = 1000 + seed;
    camera->viewAngle = 0.25f * (float) seed;
    for (int i = 0; i < 16; i++) {
        camera->viewMatrix.m[i] = 0.1f * (float) (seed * 17 + i + 1);
        camera->projectionMatrix.m[i] = 0.2f * (float) (seed * 19 + i + 1);
    }
}

static void fill_runtime_background(RuntimeBackground* bg, int seed) {
    bg->visible = (seed % 2) == 0;
    bg->foreground = (seed % 3) == 0;
    bg->backgroundIndex = seed;
    bg->x = 1.5f + (float) seed;
    bg->y = 2.5f + (float) seed;
    bg->tileX = (seed % 2) != 0;
    bg->tileY = (seed % 2) == 0;
    bg->speedX = 0.5f + (float) seed;
    bg->speedY = 0.25f + (float) seed;
    bg->xScale = 1.0f + 0.01f * (float) seed;
    bg->yScale = 1.0f + 0.02f * (float) seed;
    bg->stretch = (seed % 2) == 0;
    bg->alpha = 0.5f + 0.01f * (float) seed;
}

static void fill_live_instance_fields(Instance* inst) {
    inst->roomIndex = 0;
    inst->xprevious = 9.0f;
    inst->yprevious = 19.0f;
    inst->xstart = 8.0f;
    inst->ystart = 18.0f;
    inst->persistent = true;
    inst->solid = true;
    inst->active = true;
    inst->visible = true;
    inst->createEventFired = true;
    inst->outsideRoom = true;
    inst->mouseOver = true;
    inst->cleanupEventFired = true;
    inst->maskIndex = 55;
    inst->spriteIndex = 6;
    inst->imageSpeed = 1.25f;
    inst->imageIndex = 2.5f;
    inst->imageXscale = 1.5f;
    inst->imageYscale = 0.75f;
    inst->imageAlpha = 0.875f;
    inst->imageAngle = 33.0;
    inst->imageBlend = 0x102030;
    inst->depth = -20;
    inst->layer = 77;
    inst->speed = 2.25f;
    inst->direction = 45.0f;
    inst->hspeed = 1.5f;
    inst->vspeed = -1.5f;
    inst->friction = 0.125f;
    inst->gravity = 0.25f;
    inst->gravityDirection = 270.0f;
    for (int i = 0; i < 5; i++) inst->physicsContact[i] = 0.5f + (float) i;
    inst->pathIndex = 7;
    inst->pathPosition = 0.25f;
    inst->pathPositionPrevious = 0.20f;
    inst->pathSpeed = 1.5f;
    inst->pathScale = 2.0f;
    inst->pathOrientation = 90.0f;
    inst->pathEndAction = 2;
    inst->pathXStart = 4.0f;
    inst->pathYStart = 5.0f;
    for (int i = 0; i < GML_ALARM_COUNT; i++) inst->alarm[i] = i + 1;
    inst->activeAlarmMask = 0x0fff;
    inst->timelineIndex = 8;
    inst->timelinePosition = 3.25f;
    inst->timelineSpeed = 1.5f;
    inst->timelineLoop = true;
    inst->timelineRunning = true;
}

static char builtinNameStorage[] = "dummy_builtin";
static char unresolvedNameStorage[] = "missing_fn_a";
static char disabledKeyZetaStorage[] = "zeta";
static char disabledKeyAlphStorage[] = "alph";

static bool fixture_init(CompletenessFixture* f) {
    memset(f, 0, sizeof(*f));
    strcpy(builtinNameStorage, "dummy_builtin"); // reset across fixture re-inits
    strcpy(disabledKeyZetaStorage, "zeta"); // reset across fixture re-inits
    strcpy(disabledKeyAlphStorage, "alph");

    f->strgPtrs[0] = "donor-alpha";
    f->strgPtrs[1] = "donor-beta";
    f->strgPtrs[2] = "donor-strg-shared";
    f->dw.strg.count = 3;
    f->dw.strg.strings = f->strgPtrs;
    f->dw.detectedFormat.major = 2;
    f->dw.detectedFormat.minor = 3;
    f->dw.gen8.wadVersion = 17;
    f->dw.hasSha256 = true;
    for (int i = 0; i < 32; i++) f->dw.sha256[i] = (uint8_t) (0x40 + i);
    f->dw.code.count = 4;

    f->variStorage[0].name = "donor_alpha";
    f->variStorage[0].instanceType = INSTANCE_SELF;
    f->variStorage[0].varID = 0;
    f->variStorage[1].name = "donor_beta";
    f->variStorage[1].instanceType = INSTANCE_SELF;
    f->variStorage[1].varID = 1;
    f->variStorage[2].name = "ds_player_info";
    f->variStorage[2].instanceType = INSTANCE_SELF;
    f->variStorage[2].varID = PLAYER_INFO_VAR_ID;
    f->variStorage[3].name = "donor_global";
    f->variStorage[3].instanceType = INSTANCE_GLOBAL;
    f->variStorage[3].varID = 1000;
    f->variStorage[4].name = "donor_builtinish";
    f->variStorage[4].instanceType = INSTANCE_LOCAL;
    f->variStorage[4].varID = -6;
    f->dw.vari.variableCount = 5;
    f->dw.vari.variables = f->variStorage;

    static const char* objectNames[6] = {
        "obj_zero", "obj_saved", "obj_inventory", "obj_three", "obj_four", "obj_five"
    };
    for (int i = 0; i < 6; i++) {
        f->objectStorage[i].present = true;
        f->objectStorage[i].name = (char*) objectNames[i];
    }
    f->dw.objt.count = 6;
    f->dw.objt.objects = f->objectStorage;

    memset(f->rooms, 0, sizeof(f->rooms));
    f->rooms[0].present = true;
    f->rooms[0].name = "rm_current";
    f->rooms[0].width = 640;
    f->rooms[0].height = 360;
    f->rooms[0].speed = 60;
    f->rooms[0].persistent = false;
    f->rooms[0].payloadLoaded = true;
    f->rooms[1].present = true;
    f->rooms[1].name = "rm_saved";
    f->rooms[1].width = 640;
    f->rooms[1].height = 360;
    f->rooms[1].speed = 60;
    f->rooms[1].persistent = true;
    f->rooms[1].payloadLoaded = true;
    f->dw.room.count = 2;
    f->dw.room.rooms = f->rooms;

    f->sprite.name = "spr_asset_instance";
    f->sprite.spriteIndex = 9;
    f->legacyTile.x = 3;
    f->legacyTile.y = 4;
    f->legacyTile.useSpriteDefinition = true;
    f->legacyTile.backgroundDefinition = 5;
    f->legacyTile.sourceX = 6;
    f->legacyTile.sourceY = 7;
    f->legacyTile.width = 16;
    f->legacyTile.height = 16;
    f->legacyTile.tileDepth = 8;
    f->legacyTile.instanceID = 777;
    f->legacyTile.scaleX = 1.25f;
    f->legacyTile.scaleY = 0.75f;
    f->legacyTile.color = 0x304050;
    f->legacyTile.alpha = 0.875f;
    f->assets.legacyTileCount = 1;
    f->assets.legacyTiles = &f->legacyTile;
    f->assets.spriteCount = 1;
    f->assets.sprites = &f->sprite;
    for (int i = 0; i < 4; i++) f->tilePixels[i] = (uint32_t) (10 + i);
    f->tilesData.backgroundIndex = 5;
    f->tilesData.tilesX = 2;
    f->tilesData.tilesY = 2;
    f->tilesData.tileData = f->tilePixels;

    f->layers[0].name = "assets";
    f->layers[0].id = 77;
    f->layers[0].type = RoomLayerType_Assets;
    f->layers[0].depth = -100;
    f->layers[0].assetsData = &f->assets;
    f->layers[1].name = "tiles";
    f->layers[1].id = 88;
    f->layers[1].type = RoomLayerType_Tiles;
    f->layers[1].depth = -200;
    f->layers[1].tilesData = &f->tilesData;
    f->rooms[0].layerCount = 2;
    f->rooms[0].layers = f->layers;

    f->savedTile = f->legacyTile;
    f->savedTile.x = 8;
    f->savedAssets.legacyTileCount = 1;
    f->savedAssets.legacyTiles = &f->savedTile;
    f->savedLayers[0].name = "saved_assets";
    f->savedLayers[0].id = 99;
    f->savedLayers[0].type = RoomLayerType_Assets;
    f->savedLayers[0].assetsData = &f->savedAssets;
    f->rooms[1].layerCount = 1;
    f->rooms[1].layers = f->savedLayers;

    f->shared = alloc_modern_array(4);
    f->shared->owner = (void*) (uintptr_t) OWNER_TOKEN;
    f->shared->refCount = 2;
    f->shared->modern.data[0] = RValue_makeReal(11.25);
    f->shared->modern.data[1] = owned_string_value("shared-donor-like");
    f->shared->modern.data[2] = owned_string_value("shared-owned");
    f->shared->modern.data[3] = RValue_makeInt32(-77);

    // Null-owner jagged legacy 2D array (B3): exercises the legacy wire lane
    // (type/rowCount/rowLengths/cells) that the modern-only fixture never hit.
    static const int32_t legacyRowLengths[2] = {3, 2};
    f->legacy = alloc_legacy_array(legacyRowLengths, 2);
    f->legacy->legacy.rows[0].data[0] = RValue_makeReal(1.5);
    f->legacy->legacy.rows[0].data[1] = owned_string_value("legacy-owned");
    f->legacy->legacy.rows[0].data[2] = RValue_makeInt32(-5);
    f->legacy->legacy.rows[1].data[0] = RValue_makeBool(true);
    f->legacy->legacy.rows[1].data[1] = RValue_makeReal(2.5);

    // Zero-length modern array with null owner: lets the array-type byte be
    // tampered modern->legacy without any union reinterpretation hazard.
    f->emptyArray = alloc_modern_array(0);

    f->script = GMLMethod_create(2, 100101);
    f->script->refCount = 1;
    f->builtinMethod = GMLMethod_createBuiltin(completeness_dummy_builtin, 100101, builtinNameStorage);
    strcpy(unresolvedNameStorage, "missing_fn_a");
    f->unresolvedMethod = GMLMethod_createUnresolved(unresolvedNameStorage, 100102);

    f->ordinaryStruct = Instance_create(200010, STRUCT_OBJECT_INDEX, 0, 0);
    f->ordinaryStruct->refCount = 2;
    f->ordinaryStruct->structRegistryIndex = 1;
    put_selfvar(f->ordinaryStruct, 21, owned_string_value("ordinary-value"));

    f->staticParent = Instance_create(200011, STRUCT_OBJECT_INDEX, 0, 0);
    f->staticParent->pinned = true;
    f->staticParent->constructorCodeIndex = 1;
    f->staticParent->refCount = 1;
    f->staticParent->structRegistryIndex = 2;
    put_selfvar(f->staticParent, 31, RValue_makeReal(10.25));

    f->staticChild = Instance_create(200012, STRUCT_OBJECT_INDEX, 0, 0);
    f->staticChild->pinned = true;
    f->staticChild->constructorCodeIndex = 2;
    f->staticChild->staticParent = f->staticParent;
    f->staticChild->refCount = 1;
    f->staticChild->structRegistryIndex = 0;
    put_selfvar(f->staticChild, 32, strong_struct_value(f->staticParent));
    put_selfvar(f->staticChild, 33, owned_string_value("static-child-value"));

    f->globalScope = Instance_create(200013, STRUCT_OBJECT_INDEX, 0, 0);
    f->globalScope->refCount = 0;
    put_selfvar(f->globalScope, 4, strong_array_value(f->shared));
    put_selfvar(f->globalScope, 5, strong_method_value(f->script));
    put_selfvar(f->globalScope, 6, RValue_makeInt32(4444));
    put_selfvar(f->globalScope, 8, strong_array_value(f->emptyArray));

    f->liveA = Instance_create(100101, INVENTORY_OBJECT_INDEX, 10.0, 20.0);
    fill_live_instance_fields(f->liveA);
    put_selfvar(f->liveA, PLAYER_INFO_VAR_ID, RValue_makeInt32(0));
    put_selfvar(f->liveA, DYN_Z, owned_string_value("live-a-z"));
    // Pin the initial gmlStackType explicitly: MUT_GRPH_RVALUE_STACK_TYPE
    // flips STRING -> VARIABLE and must not become a no-op if the
    // owned-string constructor default ever changes.
    IntRValueHashMap_findSlot(&f->liveA->selfVars, DYN_Z)->gmlStackType = GML_TYPE_STRING;
    put_selfvar(f->liveA, DYN_A, strong_array_value(f->shared));
    put_selfvar(f->liveA, 1, RValue_makeInt32(1234));
    put_selfvar(f->liveA, 2, strong_array_value(f->legacy));
    put_selfvar(f->liveA, 3, strong_method_value(f->builtinMethod));
    put_selfvar(f->liveA, 4, strong_method_value(f->unresolvedMethod));
    put_selfvar(f->liveA, 8, RValue_makeAssetRef(9, ASSET_TYPE_SPRITE));
    put_selfvar(f->liveA, 9, RValue_makeInstanceRef(100102));
    put_selfvar(f->liveA, 10, RValue_makeString(f->strgPtrs[2]));
    put_selfvar(f->liveA, 11, RValue_makeString("weak-interned"));
    put_selfvar(f->liveA, 15, RValue_makeString(nullptr));

    f->liveB = Instance_create(100102, 4, -5.0, 7.0);
    f->liveB->roomIndex = 0;
    f->liveB->visible = false;
    f->liveB->active = false;
    put_selfvar(f->liveB, DYN_A, weak_array_value(f->shared));
    put_selfvar(f->liveB, DYN_M, RValue_makeBool(true));

    f->liveC = Instance_create(100103, 3, 99.0, -100.0);
    f->liveC->roomIndex = 0;
    f->liveC->alarm[11] = 8;
    f->liveC->activeAlarmMask = (uint16_t) (1u << 11);
    f->liveC->persistent = true;
    put_selfvar(f->liveC, DYN_M, strong_struct_value(f->ordinaryStruct));
    put_selfvar(f->liveC, DYN_Z, weak_struct_value(f->staticChild));

    arrput(f->runner.instances, f->liveB);
    arrput(f->runner.instances, f->liveA);
    arrput(f->runner.instances, f->liveC);
    arrput(f->runner.structInstances, f->staticChild);
    arrput(f->runner.structInstances, f->ordinaryStruct);
    arrput(f->runner.structInstances, f->staticParent);

    f->staticInitializedStorage[0] = false;
    f->staticInitializedStorage[1] = true;
    f->staticInitializedStorage[2] = true;
    f->staticInitializedStorage[3] = true;
    f->staticStructStorage[0] = nullptr;
    f->staticStructStorage[1] = f->staticParent;
    f->staticStructStorage[2] = f->staticChild;
    f->staticStructStorage[3] = nullptr;

    f->vm.dataWin = &f->dw;
    f->vm.runner = &f->runner;
    f->vm.globalScopeInstance = f->globalScope;
    f->vm.staticInitialized = f->staticInitializedStorage;
    f->vm.staticStructs = f->staticStructStorage;
    f->vm.currentArrayOwner = (void*) (uintptr_t) OWNER_TOKEN;
    f->vm.actionRelativeFlag = true;
    f->vm.nextDynamicVarID = NEXT_DYNAMIC_VAR_ID;
    shput(f->vm.varNameMap, (char*) "donor_alpha", 0);
    shput(f->vm.varNameMap, (char*) "donor_beta", 1);
    shput(f->vm.varNameMap, (char*) "ds_player_info", PLAYER_INFO_VAR_ID);
    shput(f->vm.varNameMap, (char*) "donor_global", 1000);
    shput(f->vm.varNameMap, (char*) "dyn_zz", DYN_Z);
    shput(f->vm.varNameMap, (char*) "dyn_aa", DYN_A);
    shput(f->vm.varNameMap, (char*) "dyn_mm", DYN_M);
    shput(f->vm.builtinMap, builtinNameStorage, completeness_dummy_builtin);

    f->runner.dataWin = &f->dw;
    f->runner.vmContext = &f->vm;
    f->runner.currentRoom = &f->rooms[0];
    f->runner.currentRoomIndex = 0;
    f->runner.currentRoomOrderPosition = 0;
    f->runner.pendingRoom = -1;
    f->runner.gameStartFired = true;
    f->runner.frameCount = 996;
    f->runner.nextInstanceId = 100200;
    f->runner.paused = true;
    f->runner.debugMode = true;
    f->runner.appSurfaceEnabled = true;
    f->runner.appSurfaceAutoDraw = false;
    f->runner.usingAppSurface = true;
    f->runner.applicationWidth = 640;
    f->runner.applicationHeight = 360;
    f->runner.oldApplicationWidth = 320;
    f->runner.oldApplicationHeight = 180;
    f->runner.freeCamPanX = 12.5f;
    f->runner.freeCamPanY = -13.5f;
    f->runner.freeCamZoom = 1.75f;
    f->runner.applicationSurfaceId = 3;
    f->runner.currentCursor = -2;
    f->runner.cursorSprite = 17;
    f->runner.cursorSpriteSubimage = 2;
    f->runner.windowTitle = copy_string("Capture-beta-title");
    f->runner.drawEnabled = false;
    f->runner.forceDrawDepth = true;
    f->runner.applyOffsetForPrimitives = true;
    f->runner.forcedDepth = -123;
    for (int i = 0; i < MAX_SURFACES; i++) f->runner.surfaceStack[i] = -1;
    f->runner.surfaceStack[0] = 7;
    f->runner.surfaceStack[1] = 9;
    f->runner.score = 1234.5;
    f->runner.lives = 3.0;
    f->runner.health = 87.5;
    f->runner.mpPotMaxrot = 1.25;
    f->runner.mpPotStep = 2.5;
    f->runner.mpPotAhead = 3.75;
    f->runner.mpPotOnSpot = true;
    f->runner.dateTimeLocal = true;
    f->runner.mathEpsilon = 0.000012345678901234;
    f->runner.osType = OS_MACOSX;
    f->runner.guiWidth = 800;
    f->runner.guiHeight = 450;
    f->runner.collisionCompatibilityMode = true;
    f->runner.asyncLoadMapId = 12;
    f->runner.eventDataMapId = 34;
    f->runner.asyncBufferNextRequestId = 56;
    f->runner.xboxAsyncIdCounter = 78;
    f->runner.nextCallLaterId = 90;
    f->runner.xboxAccountPickerPendingId = -1;
    f->runner.currentVertexFormatId = 1;
    shput(f->runner.disabledObjects, disabledKeyZetaStorage, 29);
    shput(f->runner.disabledObjects, disabledKeyAlphStorage, 13);

    f->runner.backgroundColor = 0x112233;
    f->runner.drawBackgroundColor = true;
    f->runner.viewsEnabled = true;
    f->runner.nextLayerId = 500;
    f->runner.nextLayerDrawOrder = 44;
    for (int i = 0; i < MAX_VIEWS; i++) {
        f->runner.views[i].enabled = (i % 2) == 0;
        f->runner.views[i].portX = 10 + i;
        f->runner.views[i].portY = 20 + i;
        f->runner.views[i].portWidth = 320 + i;
        f->runner.views[i].portHeight = 180 + i;
        f->runner.views[i].cameraId = i;
        f->runner.views[i].surfaceId = 30 + i;
    }
    for (int i = 0; i < MAX_DEFAULT_ROOM_CAMERAS; i++) fill_camera(&f->runner.defaultCameras[i], i + 1);
    for (int i = 0; i < MAX_USER_CAMERAS; i++) fill_camera(&f->runner.userCameras[i], i + 21);
    fill_camera(&f->runner.surfaceCamera, 101);
    fill_camera(&f->runner.guiCamera, 102);
    for (int i = 0; i < 8; i++) fill_runtime_background(&f->runner.backgrounds[i], i + 1);
    int32_t tileDepthA = 20;
    int32_t tileDepthB = -10;
    hmput(f->runner.tileLayerMap, tileDepthA, ((TileLayerState){ .visible = true, .offsetX = 2.0f, .offsetY = 3.0f }));
    hmput(f->runner.tileLayerMap, tileDepthB, ((TileLayerState){ .visible = false, .offsetX = -1.0f, .offsetY = -2.0f }));

    RuntimeLayer rl0 = {0};
    rl0.id = 77;
    rl0.depth = -100;
    rl0.drawOrder = 1;
    rl0.automaticDepth = true;
    rl0.visible = true;
    rl0.xOffset = 1.5f;
    rl0.yOffset = 2.5f;
    rl0.hSpeed = 0.25f;
    rl0.vSpeed = -0.25f;
    rl0.beginScript = 101;
    rl0.endScript = 102;
    rl0.shaderIndex = 3;

    RuntimeLayerElement spriteEl = {0};
    spriteEl.id = 101;
    spriteEl.type = RuntimeLayerElementType_Sprite;
    spriteEl.visible = true;
    spriteEl.alpha = 0.75f;
    spriteEl.blend = 0xff00ff;
    RuntimeSpriteElement* spritePayload = (RuntimeSpriteElement*) calloc(1, sizeof(RuntimeSpriteElement));
    spritePayload->name = f->sprite.name;
    spritePayload->spriteIndex = 9;
    spritePayload->x = 12;
    spritePayload->y = 13;
    spritePayload->scaleX = 2.0f;
    spritePayload->scaleY = 0.5f;
    spritePayload->color = 0x405060;
    spritePayload->animationSpeed = 1.5f;
    spritePayload->animationSpeedType = 2;
    spritePayload->frameIndex = 1.0f;
    spritePayload->rotation = 15.0f;
    spriteEl.spriteElement = spritePayload;
    arrput(rl0.elements, spriteEl);

    RuntimeLayerElement tileEl = {0};
    tileEl.id = 102;
    tileEl.type = RuntimeLayerElementType_Tile;
    tileEl.visible = true;
    tileEl.alpha = 1.0f;
    tileEl.blend = 0xffffff;
    tileEl.tileElement = &f->legacyTile;
    arrput(rl0.elements, tileEl);

    RuntimeLayerElement backgroundEl = {0};
    backgroundEl.id = 106;
    backgroundEl.type = RuntimeLayerElementType_Background;
    backgroundEl.visible = true;
    backgroundEl.alpha = 0.5f;
    backgroundEl.blend = 0x102030;
    RuntimeBackgroundElement* backgroundPayload = (RuntimeBackgroundElement*) calloc(1, sizeof(RuntimeBackgroundElement));
    backgroundPayload->spriteIndex = 4;
    backgroundPayload->visible = true;
    backgroundPayload->xOffset = 17.0f;
    backgroundPayload->yOffset = 18.0f;
    backgroundPayload->hTiled = true;
    backgroundPayload->vTiled = false;
    backgroundPayload->xScale = 2.0f;
    backgroundPayload->yScale = 0.5f;
    backgroundPayload->alpha = 0.5f;
    backgroundPayload->blend = 0x102030;
    backgroundPayload->stretch = true;
    backgroundPayload->imageIndex = 2;
    backgroundEl.backgroundElement = backgroundPayload;
    arrput(rl0.elements, backgroundEl);

    RuntimeLayerElement liveInstanceEl = {0};
    liveInstanceEl.id = 107;
    liveInstanceEl.type = RuntimeLayerElementType_Instance;
    liveInstanceEl.visible = true;
    liveInstanceEl.alpha = 0.8f;
    liveInstanceEl.blend = 0xeeeeee;
    liveInstanceEl.instanceId = (int32_t) f->liveA->instanceId;
    arrput(rl0.elements, liveInstanceEl);

    // layer_tile_create-shaped dynamic tile: heap-owned AND dynamic. Covers the
    // owned-dynamic leg of the wire provenance tri-state. Runner_freeRuntimeLayer
    // releases it in teardown because tileElementOwned stays true.
    RuntimeLayerElement dynTileEl = {0};
    dynTileEl.id = 108;
    dynTileEl.type = RuntimeLayerElementType_Tile;
    dynTileEl.visible = true;
    dynTileEl.alpha = 0.9f;
    dynTileEl.blend = 0x708090;
    RoomTile* dynTile = (RoomTile*) calloc(1, sizeof(RoomTile));
    *dynTile = f->legacyTile;
    dynTile->x = 50;
    dynTile->y = 60;
    dynTile->instanceID = 778;
    dynTile->scaleX = 1.5f;
    dynTile->scaleY = 1.5f;
    dynTileEl.tileElement = dynTile;
    dynTileEl.tileElementOwned = true;
    dynTileEl.tileElementDynamic = true;
    arrput(rl0.elements, dynTileEl);
    arrput(f->runner.runtimeLayers, rl0);

    RuntimeLayer rl1 = {0};
    rl1.id = 88;
    rl1.depth = -200;
    rl1.drawOrder = 2;
    rl1.visible = true;
    rl1.xOffset = -3.0f;
    rl1.yOffset = 4.0f;
    rl1.hSpeed = 0.5f;
    rl1.vSpeed = 0.75f;
    rl1.beginScript = -1;
    rl1.endScript = -1;
    rl1.shaderIndex = -1;
    RuntimeLayerElement mapEl = {0};
    mapEl.id = 104;
    mapEl.type = RuntimeLayerElementType_Tilemap;
    mapEl.visible = true;
    mapEl.alpha = 1.0f;
    mapEl.blend = 0xffffff;
    mapEl.tilemapData = &f->tilesData;
    arrput(rl1.elements, mapEl);
    arrput(f->runner.runtimeLayers, rl1);

    f->runner.savedRoomStates = (SavedRoomState*) calloc(2, sizeof(SavedRoomState));
    SavedRoomState* saved = &f->runner.savedRoomStates[1];
    saved->initialized = true;
    saved->backgroundColor = 0x445566;
    saved->drawBackgroundColor = true;
    saved->viewsEnabled = true;
    for (int i = 0; i < 8; i++) fill_runtime_background(&saved->backgrounds[i], i + 11);
    for (int i = 0; i < MAX_VIEWS; i++) {
        saved->views[i].enabled = (i % 2) != 0;
        saved->views[i].portX = 110 + i;
        saved->views[i].portY = 120 + i;
        saved->views[i].portWidth = 420 + i;
        saved->views[i].portHeight = 240 + i;
        saved->views[i].cameraId = i;
        saved->views[i].surfaceId = 130 + i;
    }
    for (int i = 0; i < MAX_DEFAULT_ROOM_CAMERAS; i++) fill_camera(&saved->defaultCameras[i], i + 51);
    int32_t savedTileDepth = 7;
    hmput(saved->tileLayerMap, savedTileDepth, ((TileLayerState){ .visible = true, .offsetX = 5.0f, .offsetY = 6.0f }));
    RuntimeLayer sl = {0};
    sl.id = 99;
    sl.depth = 7;
    sl.drawOrder = 9;
    sl.automaticDepth = true;
    sl.visible = true;
    sl.xOffset = 6.5f;
    sl.yOffset = 7.5f;
    sl.hSpeed = 1.25f;
    sl.vSpeed = 1.5f;
    sl.dynamic = true;
    sl.dynamicName = copy_string("saved_dynamic");
    sl.beginScript = 201;
    sl.endScript = 202;
    sl.shaderIndex = 4;
    RuntimeLayerElement st = {0};
    st.id = 105;
    st.type = RuntimeLayerElementType_Tile;
    st.visible = true;
    st.alpha = 0.6f;
    st.blend = 0x606060;
    st.tileElement = &f->savedTile;
    arrput(sl.elements, st);
    // R11 persist-path copy: heap-owned deep copy of parsed tile storage that is
    // NOT a dynamic drawable. Covers the owned-persisted-parsed leg of the wire
    // provenance tri-state. Runner_freeRuntimeLayer releases it in teardown.
    RuntimeLayerElement ownedTileEl = {0};
    ownedTileEl.id = 109;
    ownedTileEl.type = RuntimeLayerElementType_Tile;
    ownedTileEl.visible = true;
    ownedTileEl.alpha = 0.4f;
    ownedTileEl.blend = 0x404040;
    RoomTile* ownedTileCopy = (RoomTile*) calloc(1, sizeof(RoomTile));
    *ownedTileCopy = f->savedTile;
    ownedTileCopy->x = 33;
    ownedTileCopy->y = 34;
    ownedTileCopy->instanceID = 779;
    ownedTileEl.tileElement = ownedTileCopy;
    ownedTileEl.tileElementOwned = true;
    ownedTileEl.tileElementDynamic = false;
    arrput(sl.elements, ownedTileEl);
    arrput(saved->runtimeLayers, sl);
    f->savedInstance = Instance_create(100777, 1, 1.0, 2.0);
    f->savedInstance->roomIndex = 1;
    f->savedInstance->persistent = true;
    arrput(saved->instances, f->savedInstance);

    // Keyboard/mouse/gamepad arrays are deliberately dense and non-zero so the
    // comparator covers the complete serialized array widths, not just slot 0.
    for (int i = 0; i < GML_KEY_COUNT; i++) {
        f->keyboard.keyDown[i] = (i % 3) == 0;
        f->keyboard.keyPressed[i] = (i % 5) == 0;
        f->keyboard.keyReleased[i] = (i % 7) == 0;
        f->keyboard.keyMap[i] = GML_KEY_COUNT - 1 - i;
    }
    f->keyboard.lastKey = 39;
    f->keyboard.lastNonSaveStateKey = 38;
    f->keyboard.lastChar[0] = 'A';
    f->keyboard.lastChar[1] = 'B';
    strcpy(f->keyboard.string, "input-string");
    f->keyboard.stringLen = (int32_t) strlen(f->keyboard.string);

    f->mouse.screenX = 101.5;
    f->mouse.screenY = 202.5;
    f->mouse.normalizedX = 0.25;
    f->mouse.normalizedY = 0.75;
    f->mouse.roomX = 77.0;
    f->mouse.roomY = 88.0;
    for (int i = 0; i < GML_MOUSE_BUTTON_COUNT; i++) {
        f->mouse.buttonDown[i] = (i % 2) == 0;
        f->mouse.buttonPressed[i] = (i % 2) != 0;
        f->mouse.buttonReleased[i] = i == 2;
    }
    f->mouse.wheelUp = true;
    f->mouse.wheelDown = false;
    f->mouse.currentButton = 2;
    f->mouse.lastButton = 1;

    f->gamepads.connectedCount = 2;
    for (int s = 0; s < MAX_GAMEPADS; s++) {
        GamepadSlot* slot = &f->gamepads.slots[s];
        slot->connectedPrev = (s % 2) == 0;
        slot->connected = s < 2;
        slot->jid = 100 + s;
        snprintf(slot->description, sizeof(slot->description), "pad-%d", s);
        snprintf(slot->guid, sizeof(slot->guid), "guid-%d", s);
        for (int b = 0; b < GP_BUTTON_COUNT; b++) {
            slot->buttonDownPrev[b] = ((s + b) % 3) == 0;
            slot->buttonDown[b] = ((s + b) % 4) == 0;
            slot->buttonPressed[b] = ((s + b) % 5) == 0;
            slot->buttonReleased[b] = ((s + b) % 6) == 0;
            slot->buttonValue[b] = 0.01f * (float) (s * 20 + b);
        }
        for (int a = 0; a < GP_AXIS_COUNT; a++) slot->axisValue[a] = -0.5f + 0.1f * (float) (s + a);
        slot->deadzone = 0.1f + 0.005f * (float) s;
        slot->triggerThreshold = 0.2f + 0.005f * (float) s;
    }
    f->runner.keyboard = &f->keyboard;
    f->runner.mouse = &f->mouse;
    f->runner.gamepads = &f->gamepads;

    f->runner.deltaTime = 16666.75;
    f->runner.virtualTimeEnabled = true;
    f->runner.virtualTimeFrameLocked = true;
    f->runner.virtualOsTimeMs = 123456789.5;
    f->runner.virtualSessionNanos = 987654321.0;
    f->runner.gameSpeedOverride = 59.5;
    f->runner.fps = 59.25;
    f->runner.fpsReal = 61.5;
    for (int i = 0; i < 16; i++) f->runner.random.state[i] = 0xabc00000u + (uint32_t) i;
    f->runner.random.index = 13;
    f->runner.initialRandomSeed = 424242u;
    f->runner.randomizeEntropyEnabled = true;

    f->runner.currentIni = make_ini("current", "current");
    f->runner.currentIniPath = copy_string("current.ini");
    f->runner.currentIniDirty = true;
    f->runner.cachedIni = make_ini("cached", "cached");
    f->runner.cachedIniPath = copy_string("cached.ini");

    DsMapEntry* map = nullptr;
    shput(map, (char*) "z-key", RValue_makeReal(30.0));
    shput(map, (char*) "a-key", RValue_makeInt32(31));
    arrput(f->runner.dsMapPool, map);

    DsList list = {0};
    arrput(list.items, RValue_makeReal(1.25));
    arrput(list.items, RValue_makeInt32(-4));
    arrput(f->runner.dsListPool, list);
    DsQueue queue = {0};
    arrput(queue.items, RValue_makeReal(2.5));
    arrput(f->runner.dsQueuePool, queue);
    DsStack stack = {0};
    arrput(stack.items, RValue_makeInt32(44));
    arrput(f->runner.dsStackPool, stack);
    DsPriority priority = {0};
    arrput(priority.items, ((DsPriorityItem){ .depth = -3.5, .item = RValue_makeInt32(10) }));
    arrput(priority.items, ((DsPriorityItem){ .depth = 8.25, .item = RValue_makeReal(20.0) }));
    arrput(f->runner.dsPriorityPool, priority);

    DsGrid playerGrid = {0};
    playerGrid.width = 23;
    playerGrid.height = 4;
    playerGrid.items = (RValue*) calloc((size_t) (23 * 4), sizeof(RValue));
    for (int i = 0; i < 23 * 4; i++) playerGrid.items[i] = RValue_makeUndefined();
    playerGrid.items[2 + 0 * 23] = RValue_makeReal(1.5);
    playerGrid.items[2 + 1 * 23] = RValue_makeReal(2.0);
    playerGrid.items[2 + 2 * 23] = RValue_makeReal(3.0);
    playerGrid.items[2 + 3 * 23] = RValue_makeReal(-0.0);
    playerGrid.items[4 + 2 * 23] = RValue_makeBool(true);
    playerGrid.items[4 + 3 * 23] = RValue_makeBool(false);
    playerGrid.items[5 + 2 * 23] = RValue_makeReal(5.25);
    playerGrid.items[5 + 3 * 23] = owned_string_value("grid-owned");
    playerGrid.items[6 + 1 * 23] = RValue_makeInt32(-7);
    playerGrid.items[6 + 3 * 23] = RValue_makeReal(8.5);
    playerGrid.items[8 + 1 * 23] = RValue_makeInt64(9000000000000LL);
    playerGrid.items[9 + 0 * 23] = RValue_makeReal(11.0);
    playerGrid.items[9 + 1 * 23] = RValue_makeString("x");
    playerGrid.items[9 + 2 * 23] = RValue_makeReal(13.0);
    playerGrid.items[9 + 3 * 23] = RValue_makeInt32(14);
    playerGrid.items[10 + 0 * 23] = RValue_makeReal(15.0);
    playerGrid.items[10 + 1 * 23] = RValue_makeBool(true);
    arrput(f->runner.dsGridPool, playerGrid);

    DsGrid genericGrid = {0};
    genericGrid.width = 2;
    genericGrid.height = 2;
    genericGrid.items = (RValue*) calloc(4, sizeof(RValue));
    for (int i = 0; i < 4; i++) genericGrid.items[i] = RValue_makeInt32(i + 1);
    arrput(f->runner.dsGridPool, genericGrid);

    GmlBuffer buffer = {0};
    buffer.isValid = true;
    buffer.size = 8;
    buffer.position = 3;
    buffer.usedSize = 6;
    buffer.alignment = 2;
    buffer.type = GML_BUFFER_GROW;
    buffer.data = (uint8_t*) malloc(8);
    memcpy(buffer.data, "abcdefgh", 8);
    arrput(f->runner.gmlBufferPool, buffer);

    MpGrid mp = {0};
    mp.inUse = true;
    mp.left = 1.5;
    mp.top = -2.5;
    mp.hcells = 2;
    mp.vcells = 3;
    mp.cellWidth = 8.0;
    mp.cellHeight = 4.0;
    mp.cells = (uint8_t*) malloc(6);
    uint8_t mpBytes[6] = {0, 1, 0, 1, 1, 0};
    memcpy(mp.cells, mpBytes, 6);
    arrput(f->runner.mpGridPool, mp);

    f->alloc.gridWidth[0] = f->runner.dsGridPool[0].width;
    f->alloc.gridHeight[0] = f->runner.dsGridPool[0].height;
    f->alloc.gridWidth[1] = f->runner.dsGridPool[1].width;
    f->alloc.gridHeight[1] = f->runner.dsGridPool[1].height;
    f->alloc.sharedLength = f->shared->modern.length;
    f->alloc.sharedOwner = f->shared->owner;
    f->alloc.legacyRowCount = f->legacy->legacy.rowCount;
    f->alloc.legacyRowLength[0] = f->legacy->legacy.rows[0].length;
    f->alloc.legacyRowLength[1] = f->legacy->legacy.rows[1].length;
    f->alloc.currentIniSections = f->runner.currentIni->count;
    f->alloc.currentIniKeys[0] = f->runner.currentIni->sections[0].count;
    f->alloc.currentIniKeys[1] = f->runner.currentIni->sections[1].count;
    f->alloc.cachedIniSections = f->runner.cachedIni->count;
    f->alloc.cachedIniKeys[0] = f->runner.cachedIni->sections[0].count;
    f->alloc.cachedIniKeys[1] = f->runner.cachedIni->sections[1].count;
    f->alloc.bufferSize = f->runner.gmlBufferPool[0].size;
    f->alloc.bufferUsedSize = f->runner.gmlBufferPool[0].usedSize;
    f->alloc.bufferPosition = f->runner.gmlBufferPool[0].position;
    f->alloc.mpHcells = f->runner.mpGridPool[0].hcells;
    f->alloc.mpVcells = f->runner.mpGridPool[0].vcells;
    f->alloc.tilesX = f->tilesData.tilesX;
    f->alloc.tilesY = f->tilesData.tilesY;
    for (int i = 0; i < 8; i++) f->tilePixelsWide[i] = (uint32_t) (10 + i);

    if (f->shared == nullptr || f->legacy == nullptr || f->emptyArray == nullptr ||
        f->builtinMethod == nullptr || f->unresolvedMethod == nullptr ||
        f->script == nullptr || f->ordinaryStruct == nullptr ||
        f->staticParent == nullptr || f->staticChild == nullptr || f->globalScope == nullptr ||
        f->liveA == nullptr || f->liveB == nullptr || f->liveC == nullptr || f->savedInstance == nullptr ||
        f->runner.savedRoomStates == nullptr || playerGrid.items == nullptr || buffer.data == nullptr || mp.cells == nullptr) {
        fixture_free(f);
        return false;
    }
    return true;
}

static SemanticSnapshot* capture_fixture_err(CompletenessFixture* f, CaptureInstancesError* error) {
    memset(error, 0, sizeof(*error));
    CaptureRequest request;
    memset(&request, 0, sizeof(request));
    request.captureLane = "completeness-test";
    request.artifactProvenance = "test_capture_completeness fixture";
    request.engineCommit = "test-engine-commit";
    // Bit0 is the post-Phase-1 SURF-metadata feature bit and now requires a
    // surfaceCallback this fixture does not exercise; 0x20 keeps the original
    // arbitrary nonzero provenance-flags intent on the legacy no-SURF lane.
    request.semanticFeatureFlags = UINT64_C(0x20);
    request.error = error;
    SemanticSnapshot* snapshot = Runner_captureSemantic(&f->runner, &request);
    if (snapshot == nullptr) {
        fprintf(stderr, "capture failed: %s\n", error->message);
    }
    return snapshot;
}

static SemanticSnapshot* capture_fixture(CompletenessFixture* f) {
    CaptureInstancesError error;
    return capture_fixture_err(f, &error);
}

typedef struct {
    char path[160];
} Diff;

static bool diff_fail(Diff* diff, const char* path) {
    if (diff != nullptr && diff->path[0] == '\0') {
        snprintf(diff->path, sizeof(diff->path), "%s", path);
    }
    return false;
}

#define CMP_SCALAR(path, lhs, rhs) do { if ((lhs) != (rhs)) return diff_fail(diff, path); } while (0)
#define CMP_MEM(path, lhs, rhs, size) do { if (memcmp((lhs), (rhs), (size)) != 0) return diff_fail(diff, path); } while (0)
#define CMP_FLOAT(path, lhs, rhs) CMP_MEM(path, &(lhs), &(rhs), sizeof(float))
#define CMP_DOUBLE(path, lhs, rhs) CMP_MEM(path, &(lhs), &(rhs), sizeof(double))

// Independent string-storage oracle: mirror the encoder's classification
// rules from live state (null -> NULL; pointer-identical donor STRG entry ->
// DATAWIN_STRG; otherwise first-encounter-order interning).
static uint8_t expected_string_storage(const CompletenessFixture* f, const char* string,
                                       uint32_t* outStrgIndex) {
    if (string == nullptr) return VSSNAP_WIRE_STRING_NULL;
    for (uint32_t i = 0; i < f->dw.strg.count; i++) {
        if (f->dw.strg.strings[i] == string) {
            if (outStrgIndex != nullptr) *outStrgIndex = i;
            return VSSNAP_WIRE_STRING_DATAWIN_STRG;
        }
    }
    return VSSNAP_WIRE_STRING_INTERNED;
}

static bool cmp_live_array(const CompletenessFixture* f, const GMLArray* live, const VssnapWireArray* wire,
                           const VssnapGrph* grph, const char* path, Diff* diff);
static bool cmp_live_method(const GMLMethod* live, const VssnapWireMethod* wire, const char* path, Diff* diff);

static bool cmp_live_rvalue(const CompletenessFixture* f, const RValue* live, const VssnapWireRValue* wire,
                            const VssnapGrph* grph, const char* path, Diff* diff) {
    if ((uint8_t) live->type != wire->type) return diff_fail(diff, path);
    CMP_SCALAR(path, live->ownsReference ? 1 : 0, wire->ownsReference);
    CMP_SCALAR(path, live->gmlStackType, wire->gmlStackType);
    CMP_SCALAR(path, live->assetRefType, wire->assetRefType);
    switch (live->type) {
        case RVALUE_UNDEFINED: return true;
        case RVALUE_INT32: CMP_SCALAR(path, live->int32, wire->int32); return true;
        case RVALUE_INT64: CMP_SCALAR(path, live->int64, wire->int64); return true;
        case RVALUE_BOOL: CMP_SCALAR(path, live->int32, wire->int32); return true;
        case RVALUE_REAL: CMP_DOUBLE(path, live->real, wire->real); return true;
        case RVALUE_ASSETREF: CMP_SCALAR(path, live->int32, wire->int32); return true;
        case RVALUE_STRING: {
            uint32_t strgIndex = 0;
            uint8_t storage = expected_string_storage(f, live->string, &strgIndex);
            CMP_SCALAR(path, storage, wire->stringStorage);
            if (storage == VSSNAP_WIRE_STRING_NULL) {
                CMP_SCALAR(path, wire->stringIndex, VSSNAP_GRAPH_STRING_INDEX_NULL);
                return true;
            }
            if (storage == VSSNAP_WIRE_STRING_DATAWIN_STRG) {
                CMP_SCALAR(path, wire->stringIndex, strgIndex);
                return true;
            }
            if (wire->stringIndex == VSSNAP_GRAPH_STRING_INDEX_NULL || wire->stringIndex >= grph->stringCount) {
                return diff_fail(diff, path);
            }
            if (strlen(live->string) != grph->strings[wire->stringIndex].length ||
                memcmp(live->string, grph->strings[wire->stringIndex].bytes, grph->strings[wire->stringIndex].length) != 0) {
                return diff_fail(diff, path);
            }
            return true;
        }
        case RVALUE_ARRAY:
            if (live->array == nullptr) {
                CMP_SCALAR(path, wire->objectRef.kind, VSSNAP_GRAPH_REF_NULL);
                CMP_SCALAR(path, wire->objectRef.id, 0u);
                return true;
            }
            CMP_SCALAR(path, wire->objectRef.kind, VSSNAP_GRAPH_REF_ARRAY);
            if (wire->objectRef.id >= grph->arrayCount) return diff_fail(diff, path);
            return cmp_live_array(f, live->array, &grph->arrays[wire->objectRef.id], grph, path, diff);
        case RVALUE_METHOD:
            if (live->method == nullptr) {
                CMP_SCALAR(path, wire->objectRef.kind, VSSNAP_GRAPH_REF_NULL);
                CMP_SCALAR(path, wire->objectRef.id, 0u);
                return true;
            }
            CMP_SCALAR(path, wire->objectRef.kind, VSSNAP_GRAPH_REF_METHOD);
            if (wire->objectRef.id >= grph->methodCount) return diff_fail(diff, path);
            return cmp_live_method(live->method, &grph->methods[wire->objectRef.id], path, diff);
        case RVALUE_STRUCT:
            if (live->structInst == nullptr) {
                CMP_SCALAR(path, wire->objectRef.kind, VSSNAP_GRAPH_REF_NULL);
                CMP_SCALAR(path, wire->objectRef.id, 0u);
                return true;
            }
            CMP_SCALAR(path, wire->objectRef.kind, VSSNAP_GRAPH_REF_STRUCT);
            if (wire->objectRef.id >= grph->structCount) return diff_fail(diff, path);
            CMP_SCALAR(path, live->structInst->instanceId, grph->structs[wire->objectRef.id].instanceId);
            return true;
        default:
            return true;
    }
}

static bool cmp_live_array(const CompletenessFixture* f, const GMLArray* live, const VssnapWireArray* wire,
                           const VssnapGrph* grph, const char* path, Diff* diff) {
    bool legacy = live->type == GML_LEGACY_ARRAY;
    CMP_SCALAR(path, legacy ? VSSNAP_WIRE_ARRAY_LEGACY : VSSNAP_WIRE_ARRAY_MODERN, wire->type);
    CMP_SCALAR(path, live->owner == nullptr ? VSSNAP_WIRE_ARRAY_OWNER_NULL : VSSNAP_WIRE_ARRAY_OWNER_U64, wire->ownerKind);
    CMP_SCALAR(path, live->owner == nullptr ? UINT64_C(0) : (uint64_t) (uintptr_t) live->owner, wire->ownerToken);
    uint32_t rowCount = legacy ? (uint32_t) live->legacy.rowCount : 1u;
    CMP_SCALAR(path, rowCount, wire->rowCount);
    uint64_t totalCells = 0;
    for (uint32_t row = 0; row < rowCount; row++) {
        uint32_t len = legacy ? (uint32_t) live->legacy.rows[row].length : (uint32_t) live->modern.length;
        if (row >= wire->rowCount) return diff_fail(diff, path);
        CMP_SCALAR(path, len, wire->rowLengths[row]);
        totalCells += len;
    }
    CMP_SCALAR(path, totalCells, wire->cellCount);
    uint64_t cellIndex = 0;
    for (uint32_t row = 0; row < rowCount; row++) {
        const RValue* data = legacy ? live->legacy.rows[row].data : live->modern.data;
        uint32_t len = legacy ? (uint32_t) live->legacy.rows[row].length : (uint32_t) live->modern.length;
        for (uint32_t col = 0; col < len; col++) {
            if (cellIndex >= wire->cellCount) return diff_fail(diff, path);
            if (!cmp_live_rvalue(f, &data[col], &wire->cells[cellIndex++], grph, path, diff)) return false;
        }
    }
    return true;
}

static bool cmp_live_method(const GMLMethod* live, const VssnapWireMethod* wire, const char* path, Diff* diff) {
    uint8_t kind;
    const char* name = nullptr;
    int32_t codeIndex = live->codeIndex;
    if (live->builtin != nullptr) {
        kind = VSSNAP_WIRE_METHOD_BUILTIN;
        name = live->builtinName;
        codeIndex = -1; // encoder pins builtin codeIndex to -1
    } else if (live->unresolvedName != nullptr) {
        kind = VSSNAP_WIRE_METHOD_UNRESOLVED;
        name = live->unresolvedName;
    } else {
        kind = VSSNAP_WIRE_METHOD_SCRIPT;
    }
    CMP_SCALAR(path, kind, wire->kind);
    CMP_SCALAR(path, codeIndex, wire->codeIndex);
    CMP_SCALAR(path, live->boundInstanceId, wire->boundInstanceId);
    if (name == nullptr) {
        CMP_SCALAR(path, wire->nameLength, 0u);
        CMP_SCALAR(path, wire->name == nullptr ? 1 : 0, 1);
    } else {
        CMP_SCALAR(path, (uint32_t) strlen(name), wire->nameLength);
        if (wire->name == nullptr) return diff_fail(diff, path);
        CMP_SCALAR(path, strcmp(name, wire->name), 0);
    }
    return true;
}

static bool cmp_time(const CompletenessFixture* f, const VssnapTime* wire, Diff* diff) {
    CMP_DOUBLE("TIME.deltaTime", f->runner.deltaTime, wire->deltaTime);
    CMP_DOUBLE("TIME.osTimeMs", f->runner.virtualOsTimeMs, wire->osTimeMs);
    CMP_SCALAR("TIME.sessionTimeNanos", (uint64_t) f->runner.virtualSessionNanos, wire->sessionTimeNanos);
    CMP_MEM("TIME.randomState", f->runner.random.state, wire->randomState, sizeof(wire->randomState));
    CMP_SCALAR("TIME.randomIndex", f->runner.random.index, wire->randomIndex);
    CMP_SCALAR("TIME.initialRandomSeed", f->runner.initialRandomSeed, wire->initialRandomSeed);
    CMP_SCALAR("TIME.randomizeEntropyEnabled", f->runner.randomizeEntropyEnabled ? 1 : 0, wire->randomizeEntropyEnabled);
    CMP_DOUBLE("TIME.gameSpeedOverride", f->runner.gameSpeedOverride, wire->gameSpeedOverride);
    CMP_DOUBLE("TIME.fps", f->runner.fps, wire->fps);
    CMP_DOUBLE("TIME.fpsReal", f->runner.fpsReal, wire->fpsReal);
    return true;
}

static bool cmp_input(const CompletenessFixture* f, const VssnapInpt* wire, Diff* diff) {
    CMP_MEM("INPT.keyDown", f->keyboard.keyDown, wire->keyboard.keyDown, sizeof(wire->keyboard.keyDown));
    CMP_MEM("INPT.keyPressed", f->keyboard.keyPressed, wire->keyboard.keyPressed, sizeof(wire->keyboard.keyPressed));
    CMP_MEM("INPT.keyReleased", f->keyboard.keyReleased, wire->keyboard.keyReleased, sizeof(wire->keyboard.keyReleased));
    CMP_MEM("INPT.keyMap", f->keyboard.keyMap, wire->keyboard.keyMap, sizeof(wire->keyboard.keyMap));
    CMP_SCALAR("INPT.lastKey", f->keyboard.lastKey, wire->keyboard.lastKey);
    CMP_SCALAR("INPT.lastNonSaveStateKey", f->keyboard.lastNonSaveStateKey, wire->keyboard.lastNonSaveStateKey);
    CMP_MEM("INPT.lastChar", f->keyboard.lastChar, wire->keyboard.lastChar, sizeof(wire->keyboard.lastChar));
    CMP_SCALAR("INPT.stringLength", (uint32_t) f->keyboard.stringLen, wire->keyboard.stringLength);
    {
        uint32_t liveLen = (uint32_t) f->keyboard.stringLen;
        uint32_t walk = liveLen < wire->keyboard.stringLength ? liveLen : wire->keyboard.stringLength;
        if (walk != 0) CMP_MEM("INPT.string", f->keyboard.string, wire->keyboard.string, walk);
    }

    CMP_DOUBLE("INPT.mouse.screenX", f->mouse.screenX, wire->mouse.screenX);
    CMP_DOUBLE("INPT.mouse.screenY", f->mouse.screenY, wire->mouse.screenY);
    CMP_DOUBLE("INPT.mouse.normalizedX", f->mouse.normalizedX, wire->mouse.normalizedX);
    CMP_DOUBLE("INPT.mouse.normalizedY", f->mouse.normalizedY, wire->mouse.normalizedY);
    CMP_DOUBLE("INPT.mouse.roomX", f->mouse.roomX, wire->mouse.roomX);
    CMP_DOUBLE("INPT.mouse.roomY", f->mouse.roomY, wire->mouse.roomY);
    CMP_MEM("INPT.mouse.buttonDown", f->mouse.buttonDown, wire->mouse.buttonDown, sizeof(wire->mouse.buttonDown));
    CMP_MEM("INPT.mouse.buttonPressed", f->mouse.buttonPressed, wire->mouse.buttonPressed, sizeof(wire->mouse.buttonPressed));
    CMP_MEM("INPT.mouse.buttonReleased", f->mouse.buttonReleased, wire->mouse.buttonReleased, sizeof(wire->mouse.buttonReleased));
    CMP_SCALAR("INPT.mouse.wheelUp", f->mouse.wheelUp ? 1 : 0, wire->mouse.wheelUp);
    CMP_SCALAR("INPT.mouse.wheelDown", f->mouse.wheelDown ? 1 : 0, wire->mouse.wheelDown);
    CMP_SCALAR("INPT.mouse.currentButton", f->mouse.currentButton, wire->mouse.currentButton);
    CMP_SCALAR("INPT.mouse.lastButton", f->mouse.lastButton, wire->mouse.lastButton);

    CMP_SCALAR("INPT.connectedCount", f->gamepads.connectedCount, wire->connectedCount);
    for (int s = 0; s < MAX_GAMEPADS; s++) {
        const GamepadSlot* live = &f->gamepads.slots[s];
        const VssnapInptGamepad* pad = &wire->gamepads[s];
        CMP_SCALAR("INPT.gamepad.connectedPrev", live->connectedPrev ? 1 : 0, pad->connectedPrev);
        CMP_SCALAR("INPT.gamepad.connected", live->connected ? 1 : 0, pad->connected);
        CMP_SCALAR("INPT.gamepad.jid", live->jid, pad->jid);
        CMP_SCALAR("INPT.gamepad.description", strcmp(live->description, pad->description), 0);
        CMP_SCALAR("INPT.gamepad.guid", strcmp(live->guid, pad->guid), 0);
        CMP_MEM("INPT.gamepad.buttonDownPrev", live->buttonDownPrev, pad->buttonDownPrev, sizeof(pad->buttonDownPrev));
        CMP_MEM("INPT.gamepad.buttonDown", live->buttonDown, pad->buttonDown, sizeof(pad->buttonDown));
        CMP_MEM("INPT.gamepad.buttonPressed", live->buttonPressed, pad->buttonPressed, sizeof(pad->buttonPressed));
        CMP_MEM("INPT.gamepad.buttonReleased", live->buttonReleased, pad->buttonReleased, sizeof(pad->buttonReleased));
        CMP_MEM("INPT.gamepad.buttonValue", live->buttonValue, pad->buttonValue, sizeof(pad->buttonValue));
        CMP_MEM("INPT.gamepad.axisValue", live->axisValue, pad->axisValue, sizeof(pad->axisValue));
        CMP_FLOAT("INPT.gamepad.deadzone", live->deadzone, pad->deadzone);
        CMP_FLOAT("INPT.gamepad.triggerThreshold", live->triggerThreshold, pad->triggerThreshold);
    }
    return true;
}

static bool cmp_ini_state(const IniFile* liveIni, const char* livePath, bool liveDirty,
                          const VssnapFileIniState* wire, const char* label, Diff* diff) {
    CMP_SCALAR(label, liveIni != nullptr ? 1 : 0, wire->present);
    CMP_SCALAR(label, liveDirty ? 1 : 0, wire->dirty);
    CMP_SCALAR(label, livePath != nullptr ? 1 : 0, wire->pathPresent);
    if (livePath != nullptr) CMP_SCALAR(label, strcmp(livePath, wire->path), 0);
    if (liveIni == nullptr) {
        CMP_SCALAR(label, wire->ini.sectionCount, 0u);
        return true;
    }
    CMP_SCALAR(label, (uint32_t) liveIni->count, wire->ini.sectionCount);
    for (int s = 0; s < liveIni->count && (uint32_t) s < wire->ini.sectionCount; s++) {
        const IniSection* section = &liveIni->sections[s];
        const VssnapFileIniSection* wireSection = &wire->ini.sections[s];
        CMP_SCALAR(label, strcmp(section->name, wireSection->name), 0);
        CMP_SCALAR(label, (uint32_t) section->count, wireSection->keyCount);
        for (int k = 0; k < section->count && (uint32_t) k < wireSection->keyCount; k++) {
            CMP_SCALAR(label, strcmp(section->keys[k], wireSection->keys[k].key), 0);
            CMP_SCALAR(label, strcmp(section->values[k], wireSection->keys[k].value), 0);
        }
    }
    return true;
}

static bool cmp_file(const CompletenessFixture* f, const VssnapFile* wire, Diff* diff) {
    if (!cmp_ini_state(f->runner.currentIni, f->runner.currentIniPath, f->runner.currentIniDirty,
                       &wire->current, "FILE.current", diff)) return false;
    if (!cmp_ini_state(f->runner.cachedIni, f->runner.cachedIniPath, false,
                       &wire->cached, "FILE.cached", diff)) return false;
    return true;
}

static bool cmp_pool_rvalue_items(const CompletenessFixture* f, const RValue* live, uint32_t liveCount,
                                  const VssnapWireRValue* wire, uint32_t wireCount,
                                  const VssnapGrph* grph, const char* path, Diff* diff) {
    CMP_SCALAR(path, liveCount, wireCount);
    for (uint32_t i = 0; i < liveCount && i < wireCount; i++) {
        if (!cmp_live_rvalue(f, &live[i], &wire[i], grph, path, diff)) return false;
    }
    return true;
}

static bool cmp_dscr(const CompletenessFixture* f, const VssnapDscr* wire, const VssnapGrph* grph, Diff* diff) {
    CMP_SCALAR("DSCR.dsListCount", (uint32_t) arrlen(f->runner.dsListPool), wire->dsListCount);
    for (uint32_t i = 0; i < wire->dsListCount; i++) {
        CMP_SCALAR("DSCR.dsList.freed", f->runner.dsListPool[i].freed ? 1 : 0, wire->dsLists[i].freed);
        if (f->runner.dsListPool[i].freed) {
            CMP_SCALAR("DSCR.dsList.freed.itemCount", wire->dsLists[i].itemCount, 0u);
            continue;
        }
        if (!cmp_pool_rvalue_items(f, f->runner.dsListPool[i].items, (uint32_t) arrlen(f->runner.dsListPool[i].items),
                                   wire->dsLists[i].items, wire->dsLists[i].itemCount, grph, "DSCR.dsList.items", diff)) return false;
    }
    CMP_SCALAR("DSCR.dsQueueCount", (uint32_t) arrlen(f->runner.dsQueuePool), wire->dsQueueCount);
    for (uint32_t i = 0; i < wire->dsQueueCount; i++) {
        CMP_SCALAR("DSCR.dsQueue.freed", f->runner.dsQueuePool[i].freed ? 1 : 0, wire->dsQueues[i].freed);
        if (f->runner.dsQueuePool[i].freed) {
            CMP_SCALAR("DSCR.dsQueue.freed.itemCount", wire->dsQueues[i].itemCount, 0u);
            continue;
        }
        if (!cmp_pool_rvalue_items(f, f->runner.dsQueuePool[i].items, (uint32_t) arrlen(f->runner.dsQueuePool[i].items),
                                   wire->dsQueues[i].items, wire->dsQueues[i].itemCount, grph, "DSCR.dsQueue.items", diff)) return false;
    }
    CMP_SCALAR("DSCR.dsStackCount", (uint32_t) arrlen(f->runner.dsStackPool), wire->dsStackCount);
    for (uint32_t i = 0; i < wire->dsStackCount; i++) {
        CMP_SCALAR("DSCR.dsStack.freed", f->runner.dsStackPool[i].freed ? 1 : 0, wire->dsStacks[i].freed);
        if (f->runner.dsStackPool[i].freed) {
            CMP_SCALAR("DSCR.dsStack.freed.itemCount", wire->dsStacks[i].itemCount, 0u);
            continue;
        }
        if (!cmp_pool_rvalue_items(f, f->runner.dsStackPool[i].items, (uint32_t) arrlen(f->runner.dsStackPool[i].items),
                                   wire->dsStacks[i].items, wire->dsStacks[i].itemCount, grph, "DSCR.dsStack.items", diff)) return false;
    }
    CMP_SCALAR("DSCR.dsPriorityCount", (uint32_t) arrlen(f->runner.dsPriorityPool), wire->dsPriorityCount);
    for (uint32_t i = 0; i < wire->dsPriorityCount; i++) {
        DsPriority* live = &f->runner.dsPriorityPool[i];
        CMP_SCALAR("DSCR.dsPriority.freed", live->freed ? 1 : 0, wire->dsPriorities[i].freed);
        if (live->freed) {
            CMP_SCALAR("DSCR.dsPriority.freed.itemCount", wire->dsPriorities[i].itemCount, 0u);
            continue;
        }
        CMP_SCALAR("DSCR.dsPriority.itemCount", (uint32_t) arrlen(live->items), wire->dsPriorities[i].itemCount);
        for (uint32_t j = 0; j < wire->dsPriorities[i].itemCount; j++) {
            CMP_DOUBLE("DSCR.dsPriority.depth", live->items[j].depth, wire->dsPriorities[i].items[j].depth);
            if (!cmp_live_rvalue(f, &live->items[j].item, &wire->dsPriorities[i].items[j].item, grph,
                                 "DSCR.dsPriority.item", diff)) return false;
        }
    }
    CMP_SCALAR("DSCR.dsGridCount", (uint32_t) arrlen(f->runner.dsGridPool), wire->dsGridCount);
    for (uint32_t i = 0; i < wire->dsGridCount && i < (uint32_t) arrlen(f->runner.dsGridPool); i++) {
        DsGrid* live = &f->runner.dsGridPool[i];
        CMP_SCALAR("DSCR.dsGrid.freed", live->freed ? 1 : 0, wire->dsGrids[i].freed);
        if (live->freed) {
            CMP_SCALAR("DSCR.dsGrid.freed.width", wire->dsGrids[i].width, 0);
            CMP_SCALAR("DSCR.dsGrid.freed.height", wire->dsGrids[i].height, 0);
            CMP_SCALAR("DSCR.dsGrid.freed.cellCount", wire->dsGrids[i].cellCount, UINT64_C(0));
            continue;
        }
        CMP_SCALAR("DSCR.dsGrid.width", live->width, wire->dsGrids[i].width);
        CMP_SCALAR("DSCR.dsGrid.height", live->height, wire->dsGrids[i].height);
        uint64_t count = (uint64_t) (uint32_t) live->width * (uint64_t) (uint32_t) live->height;
        CMP_SCALAR("DSCR.dsGrid.cellCount", count, wire->dsGrids[i].cellCount);
        uint64_t walk = count < wire->dsGrids[i].cellCount ? count : wire->dsGrids[i].cellCount;
        for (uint64_t cell = 0; cell < walk; cell++) {
            if (!cmp_live_rvalue(f, &live->items[cell], &wire->dsGrids[i].cells[cell], grph,
                                 "DSCR.dsGrid.cells", diff)) return false;
        }
    }
    CMP_SCALAR("DSCR.dsMapCount", (uint32_t) arrlen(f->runner.dsMapPool), wire->dsMapCount);
    for (uint32_t i = 0; i < wire->dsMapCount && i < (uint32_t) arrlen(f->runner.dsMapPool); i++) {
        DsMapEntry* live = f->runner.dsMapPool[i];
        CMP_SCALAR("DSCR.dsMap.entryCount", (uint32_t) shlen(live), wire->dsMaps[i].entryCount);
        for (uint32_t j = 0; j < wire->dsMaps[i].entryCount; j++) {
            // stb shget returns the slot for the key; identity is the key string.
            ptrdiff_t slot = shgeti(live, wire->dsMaps[i].entries[j].key);
            if (slot < 0) return diff_fail(diff, "DSCR.dsMap.key");
            if (!cmp_live_rvalue(f, &live[slot].value, &wire->dsMaps[i].entries[j].value, grph,
                                 "DSCR.dsMap.value", diff)) return false;
        }
    }
    CMP_SCALAR("DSCR.bufferCount", (uint32_t) arrlen(f->runner.gmlBufferPool), wire->bufferCount);
    for (uint32_t i = 0; i < wire->bufferCount && i < (uint32_t) arrlen(f->runner.gmlBufferPool); i++) {
        GmlBuffer* live = &f->runner.gmlBufferPool[i];
        CMP_SCALAR("DSCR.buffer.isValid", live->isValid ? 1 : 0, wire->buffers[i].isValid);
        CMP_SCALAR("DSCR.buffer.size", live->size, wire->buffers[i].size);
        CMP_SCALAR("DSCR.buffer.position", live->position, wire->buffers[i].position);
        CMP_SCALAR("DSCR.buffer.usedSize", live->usedSize, wire->buffers[i].usedSize);
        CMP_SCALAR("DSCR.buffer.alignment", live->alignment, wire->buffers[i].alignment);
        CMP_SCALAR("DSCR.buffer.type", live->type, wire->buffers[i].type);
        if (live->isValid) {
            CMP_SCALAR("DSCR.buffer.byteLength", (uint64_t) (uint32_t) live->size, wire->buffers[i].byteLength);
            uint64_t walk = wire->buffers[i].byteLength < (uint64_t) (uint32_t) live->size
                ? wire->buffers[i].byteLength : (uint64_t) (uint32_t) live->size;
            if (walk != 0) CMP_MEM("DSCR.buffer.bytes", live->data, wire->buffers[i].bytes, (size_t) walk);
        } else {
            CMP_SCALAR("DSCR.buffer.tombstone.byteLength", wire->buffers[i].byteLength, UINT64_C(0));
        }
    }
    CMP_SCALAR("DSCR.mpGridCount", (uint32_t) arrlen(f->runner.mpGridPool), wire->mpGridCount);
    for (uint32_t i = 0; i < wire->mpGridCount && i < (uint32_t) arrlen(f->runner.mpGridPool); i++) {
        MpGrid* live = &f->runner.mpGridPool[i];
        CMP_SCALAR("DSCR.mpGrid.inUse", live->inUse ? 1 : 0, wire->mpGrids[i].inUse);
        CMP_DOUBLE("DSCR.mpGrid.left", live->left, wire->mpGrids[i].left);
        CMP_DOUBLE("DSCR.mpGrid.top", live->top, wire->mpGrids[i].top);
        CMP_SCALAR("DSCR.mpGrid.hcells", live->hcells, wire->mpGrids[i].hcells);
        CMP_SCALAR("DSCR.mpGrid.vcells", live->vcells, wire->mpGrids[i].vcells);
        CMP_DOUBLE("DSCR.mpGrid.cellWidth", live->cellWidth, wire->mpGrids[i].cellWidth);
        CMP_DOUBLE("DSCR.mpGrid.cellHeight", live->cellHeight, wire->mpGrids[i].cellHeight);
        if (!live->inUse) {
            CMP_SCALAR("DSCR.mpGrid.tombstone.cellCount", wire->mpGrids[i].cellCount, UINT64_C(0));
            continue;
        }
        uint64_t count = (uint64_t) (uint32_t) live->hcells * (uint64_t) (uint32_t) live->vcells;
        CMP_SCALAR("DSCR.mpGrid.cellCount", count, wire->mpGrids[i].cellCount);
        uint64_t walk = count < wire->mpGrids[i].cellCount ? count : wire->mpGrids[i].cellCount;
        if (walk != 0) CMP_MEM("DSCR.mpGrid.cells", live->cells, wire->mpGrids[i].cells, (size_t) walk);
    }
    return true;
}

static bool cmp_instance_fields(const CompletenessFixture* f, const Instance* live, const VssnapWireInstance* wire,
                                const VssnapGrph* grph, const char* label, Diff* diff) {
    CMP_SCALAR(label, live->instanceId, wire->instanceId);
    CMP_SCALAR(label, live->objectIndex, wire->objectIndex);
    CMP_SCALAR(label, live->roomIndex, wire->roomIndex);
    CMP_SCALAR(label, live->pinned ? 1 : 0, wire->pinned);
    CMP_SCALAR(label, live->constructorCodeIndex, wire->constructorCodeIndex);
    CMP_SCALAR(label, live->staticParent != nullptr ? VSSNAP_GRAPH_REF_STRUCT : VSSNAP_GRAPH_REF_NULL, wire->staticParent.kind);
    if (live->staticParent != nullptr && wire->staticParent.kind == VSSNAP_GRAPH_REF_STRUCT && wire->staticParent.id < grph->structCount) {
        CMP_SCALAR(label, live->staticParent->instanceId, grph->structs[wire->staticParent.id].instanceId);
    }
    CMP_FLOAT(label, live->x, wire->x);
    CMP_FLOAT(label, live->y, wire->y);
    CMP_FLOAT(label, live->xprevious, wire->xprevious);
    CMP_FLOAT(label, live->yprevious, wire->yprevious);
    CMP_FLOAT(label, live->xstart, wire->xstart);
    CMP_FLOAT(label, live->ystart, wire->ystart);
    CMP_SCALAR(label, live->persistent ? 1 : 0, wire->persistent);
    CMP_SCALAR(label, live->solid ? 1 : 0, wire->solid);
    CMP_SCALAR(label, live->active ? 1 : 0, wire->active);
    CMP_SCALAR(label, live->destroyed ? 1 : 0, wire->destroyed);
    CMP_SCALAR(label, live->visible ? 1 : 0, wire->visible);
    CMP_SCALAR(label, live->createEventFired ? 1 : 0, wire->createEventFired);
    CMP_SCALAR(label, live->outsideRoom ? 1 : 0, wire->outsideRoom);
    CMP_SCALAR(label, live->mouseOver ? 1 : 0, wire->mouseOver);
    CMP_SCALAR(label, live->activeAlarmMask, wire->activeAlarmMask);
    CMP_SCALAR(label, live->cleanupEventFired ? 1 : 0, wire->cleanupEventFired);
    CMP_SCALAR(label, live->maskIndex, wire->maskIndex);
    CMP_SCALAR(label, live->spriteIndex, wire->spriteIndex);
    CMP_FLOAT(label, live->imageSpeed, wire->imageSpeed);
    CMP_FLOAT(label, live->imageIndex, wire->imageIndex);
    CMP_FLOAT(label, live->imageXscale, wire->imageXscale);
    CMP_FLOAT(label, live->imageYscale, wire->imageYscale);
    CMP_FLOAT(label, live->imageAlpha, wire->imageAlpha);
    CMP_DOUBLE(label, live->imageAngle, wire->imageAngle);
    CMP_SCALAR(label, live->imageBlend, wire->imageBlend);
    CMP_SCALAR(label, live->depth, wire->depth);
    CMP_SCALAR(label, live->layer, wire->layer);
    CMP_FLOAT(label, live->speed, wire->speed);
    CMP_FLOAT(label, live->direction, wire->direction);
    CMP_FLOAT(label, live->hspeed, wire->hspeed);
    CMP_FLOAT(label, live->vspeed, wire->vspeed);
    CMP_FLOAT(label, live->friction, wire->friction);
    CMP_FLOAT(label, live->gravity, wire->gravity);
    CMP_FLOAT(label, live->gravityDirection, wire->gravityDirection);
    CMP_MEM(label, live->physicsContact, wire->physicsContact, sizeof(wire->physicsContact));
    CMP_SCALAR(label, live->pathIndex, wire->pathIndex);
    CMP_FLOAT(label, live->pathPosition, wire->pathPosition);
    CMP_FLOAT(label, live->pathPositionPrevious, wire->pathPositionPrevious);
    CMP_FLOAT(label, live->pathSpeed, wire->pathSpeed);
    CMP_FLOAT(label, live->pathScale, wire->pathScale);
    CMP_FLOAT(label, live->pathOrientation, wire->pathOrientation);
    CMP_SCALAR(label, live->pathEndAction, wire->pathEndAction);
    CMP_FLOAT(label, live->pathXStart, wire->pathXStart);
    CMP_FLOAT(label, live->pathYStart, wire->pathYStart);
    CMP_MEM(label, live->alarm, wire->alarm, sizeof(wire->alarm));
    CMP_SCALAR(label, live->timelineIndex, wire->timelineIndex);
    CMP_FLOAT(label, live->timelinePosition, wire->timelinePosition);
    CMP_FLOAT(label, live->timelineSpeed, wire->timelineSpeed);
    CMP_SCALAR(label, live->timelineLoop ? 1 : 0, wire->timelineLoop);
    CMP_SCALAR(label, live->timelineRunning ? 1 : 0, wire->timelineRunning);

    uint32_t liveCount = 0;
    for (uint32_t slot = 0; slot < live->selfVars.capacity; slot++) {
        if (live->selfVars.entries[slot].key != INT_RVALUE_HASHMAP_EMPTY_KEY) liveCount++;
    }
    CMP_SCALAR(label, liveCount, wire->selfVarCount);
    for (uint32_t wi = 0; wi < wire->selfVarCount; wi++) {
        int32_t key = wire->selfVars[wi].key;
        // Raw slot: Instance_getSelfVar strips ownsReference (weak view), which
        // would blind the comparator to the serialized ownership bit.
        RValue* liveSlot = IntRValueHashMap_findSlot((IntRValueHashMap*) &live->selfVars, key);
        if (liveSlot == nullptr) return diff_fail(diff, label);
        if (!cmp_live_rvalue(f, liveSlot, &wire->selfVars[wi].value, grph, label, diff)) return false;
    }
    return true;
}

static bool cmp_graph(const CompletenessFixture* f, const SemanticSnapshot* snapshot, Diff* diff) {
    const VssnapGrph* grph = snapshot->grph;
    const VssnapInst* inst = snapshot->inst;
    CMP_SCALAR("GRPH.liveInstanceCount", (uint32_t) arrlen(f->runner.instances), inst->instanceCount);
    for (uint32_t i = 0; i < inst->instanceCount; i++) {
        VssnapGraphRef ref = inst->instances[i];
        if (ref.kind != VSSNAP_GRAPH_REF_INSTANCE || ref.id >= grph->instanceCount) return diff_fail(diff, "GRPH.liveInstanceRef");
        if (!cmp_instance_fields(f, f->runner.instances[i], &grph->instances[ref.id], grph, "GRPH.liveInstance", diff)) return false;
    }
    for (uint32_t i = 0; i < inst->structInstanceCount; i++) {
        VssnapGraphRef ref = inst->structInstances[i];
        if (ref.kind != VSSNAP_GRAPH_REF_STRUCT || ref.id >= grph->structCount) return diff_fail(diff, "GRPH.structRef");
        if (!cmp_instance_fields(f, f->runner.structInstances[i], &grph->structs[ref.id], grph, "GRPH.structInstance", diff)) return false;
    }

    // Table censuses: baseline fixture objects plus any mutation-added extras.
    CMP_SCALAR("GRPH.arrayCount", 3u + (uint32_t) arrlen(f->extraArrays), grph->arrayCount);
    CMP_SCALAR("GRPH.methodCount", 3u + (uint32_t) arrlen(f->extraMethods), grph->methodCount);
    CMP_SCALAR("GRPH.structCount", 4u + (uint32_t) arrlen(f->extraStructs), grph->structCount);
    CMP_SCALAR("GRPH.instanceCount", 4u + (uint32_t) arrlen(f->extraInstances), grph->instanceCount);

    // The shared array is reachable through liveA[DYN_A]; the legacy array
    // through liveA[2]. Resolve graph ids through the wire refs and compare
    // full shape/owner/rows/cells independently.
    const VssnapWireInstance* liveAWire = nullptr;
    for (uint32_t i = 0; i < grph->instanceCount; i++) {
        if (grph->instances[i].instanceId == f->liveA->instanceId) liveAWire = &grph->instances[i];
    }
    if (liveAWire == nullptr) return diff_fail(diff, "GRPH.liveA missing");
    const VssnapWireRValue* arrayValue = nullptr;
    const VssnapWireRValue* legacyValue = nullptr;
    for (uint32_t i = 0; i < liveAWire->selfVarCount; i++) {
        if (liveAWire->selfVars[i].key == DYN_A) arrayValue = &liveAWire->selfVars[i].value;
        if (liveAWire->selfVars[i].key == 2) legacyValue = &liveAWire->selfVars[i].value;
    }
    if (arrayValue == nullptr || arrayValue->objectRef.kind != VSSNAP_GRAPH_REF_ARRAY ||
        arrayValue->objectRef.id >= grph->arrayCount) return diff_fail(diff, "GRPH.sharedArray ref");
    if (!cmp_live_array(f, f->shared, &grph->arrays[arrayValue->objectRef.id], grph, "GRPH.sharedArray", diff)) return false;
    if (legacyValue == nullptr || legacyValue->objectRef.kind != VSSNAP_GRAPH_REF_ARRAY ||
        legacyValue->objectRef.id >= grph->arrayCount) return diff_fail(diff, "GRPH.legacyArray ref");
    if (!cmp_live_array(f, f->legacy, &grph->arrays[legacyValue->objectRef.id], grph, "GRPH.legacyArray", diff)) return false;

    const VssnapWireInstance* globalWire = nullptr;
    if (inst->globalScopeInstance.kind == VSSNAP_GRAPH_REF_STRUCT && inst->globalScopeInstance.id < grph->structCount) {
        globalWire = &grph->structs[inst->globalScopeInstance.id];
    }
    if (globalWire == nullptr) return diff_fail(diff, "GRPH.globalScope missing");
    const VssnapWireRValue* methodValue = nullptr;
    const VssnapWireRValue* emptyArrayValue = nullptr;
    for (uint32_t i = 0; i < globalWire->selfVarCount; i++) {
        if (globalWire->selfVars[i].key == 5) methodValue = &globalWire->selfVars[i].value;
        if (globalWire->selfVars[i].key == 8) emptyArrayValue = &globalWire->selfVars[i].value;
    }
    if (methodValue == nullptr || methodValue->objectRef.kind != VSSNAP_GRAPH_REF_METHOD ||
        methodValue->objectRef.id >= grph->methodCount) return diff_fail(diff, "GRPH.method ref");
    if (!cmp_live_method(f->script, &grph->methods[methodValue->objectRef.id], "GRPH.method", diff)) return false;
    if (emptyArrayValue == nullptr || emptyArrayValue->objectRef.kind != VSSNAP_GRAPH_REF_ARRAY ||
        emptyArrayValue->objectRef.id >= grph->arrayCount) return diff_fail(diff, "GRPH.emptyArray ref");
    if (!cmp_live_array(f, f->emptyArray, &grph->arrays[emptyArrayValue->objectRef.id], grph, "GRPH.emptyArray", diff)) return false;

    // Builtin-with-name and unresolved method variants reachable via liveA[3]/[4].
    const VssnapWireRValue* builtinValue = nullptr;
    const VssnapWireRValue* unresolvedValue = nullptr;
    for (uint32_t i = 0; i < liveAWire->selfVarCount; i++) {
        if (liveAWire->selfVars[i].key == 3) builtinValue = &liveAWire->selfVars[i].value;
        if (liveAWire->selfVars[i].key == 4) unresolvedValue = &liveAWire->selfVars[i].value;
    }
    if (builtinValue == nullptr || builtinValue->objectRef.kind != VSSNAP_GRAPH_REF_METHOD ||
        builtinValue->objectRef.id >= grph->methodCount) return diff_fail(diff, "GRPH.builtinMethod ref");
    if (!cmp_live_method(f->builtinMethod, &grph->methods[builtinValue->objectRef.id], "GRPH.builtinMethod", diff)) return false;
    if (unresolvedValue == nullptr || unresolvedValue->objectRef.kind != VSSNAP_GRAPH_REF_METHOD ||
        unresolvedValue->objectRef.id >= grph->methodCount) return diff_fail(diff, "GRPH.unresolvedMethod ref");
    if (!cmp_live_method(f->unresolvedMethod, &grph->methods[unresolvedValue->objectRef.id], "GRPH.unresolvedMethod", diff)) return false;
    return true;
}

static bool cmp_inst(const CompletenessFixture* f, const VssnapInst* wire, Diff* diff) {
    CMP_SCALAR("INST.currentArrayOwnerKind",
               f->vm.currentArrayOwner == nullptr ? VSSNAP_WIRE_ARRAY_OWNER_NULL : VSSNAP_WIRE_ARRAY_OWNER_U64,
               wire->currentArrayOwnerKind);
    CMP_SCALAR("INST.currentArrayOwnerToken",
               f->vm.currentArrayOwner == nullptr ? UINT64_C(0) : (uint64_t)(uintptr_t) f->vm.currentArrayOwner,
               wire->currentArrayOwnerToken);
    // baseDynamicVarID is recomputed from the donor VARI inventory: max
    // non-negative varID + 1. Derive it independently from the fixture VARI.
    int32_t expectedBase = 0;
    for (uint32_t i = 0; i < f->dw.vari.variableCount; i++) {
        int32_t varId = f->dw.vari.variables[i].varID;
        if (varId >= 0 && varId > expectedBase) expectedBase = varId;
    }
    expectedBase += 1;
    CMP_SCALAR("INST.baseDynamicVarID", expectedBase, wire->baseDynamicVarID);
    CMP_SCALAR("INST.actionRelativeFlag", f->vm.actionRelativeFlag ? 1 : 0, wire->actionRelativeFlag);
    CMP_SCALAR("INST.nextDynamicVarID", f->vm.nextDynamicVarID, wire->nextDynamicVarID);
    uint32_t dynamicCount = 0;
    for (size_t vi = 0; vi < shlenu(f->vm.varNameMap); vi++) {
        int32_t id = f->vm.varNameMap[vi].value;
        if (id >= expectedBase && id < f->vm.nextDynamicVarID) dynamicCount++;
    }
    CMP_SCALAR("INST.dynamicVarCount", dynamicCount, wire->dynamicVarCount);
    CMP_SCALAR("INST.disabledObjectCount", (uint32_t) shlen(f->runner.disabledObjects), wire->disabledObjectCount);
    int32_t previousDynamicId = expectedBase - 1;
    for (uint32_t di = 0; di < wire->dynamicVarCount; di++) {
        if (wire->dynamicVars[di].varId <= previousDynamicId) return diff_fail(diff, "INST.dynamicVars order");
        previousDynamicId = wire->dynamicVars[di].varId;
        bool found = false;
        for (size_t vi = 0; vi < shlenu(f->vm.varNameMap); vi++) {
            if (f->vm.varNameMap[vi].value == wire->dynamicVars[di].varId) {
                found = true;
                CMP_SCALAR("INST.dynamicVars.name", strcmp(f->vm.varNameMap[vi].key, wire->dynamicVars[di].name), 0);
            }
        }
        if (!found) return diff_fail(diff, "INST.dynamicVars missing");
    }
    for (uint32_t xi = 0; xi < wire->disabledObjectCount; xi++) {
        bool found = false;
        for (size_t hi = 0; hi < shlenu(f->runner.disabledObjects); hi++) {
            if (strcmp(f->runner.disabledObjects[hi].key, wire->disabledObjects[xi].key) == 0) {
                found = true;
                CMP_SCALAR("INST.disabledObjects.value", (uint32_t) f->runner.disabledObjects[hi].value, wire->disabledObjects[xi].value);
            }
        }
        if (!found) return diff_fail(diff, "INST.disabledObjects missing");
    }
    CMP_SCALAR("INST.paused", f->runner.paused ? 1 : 0, wire->paused);
    CMP_SCALAR("INST.appSurfaceEnabled", f->runner.appSurfaceEnabled ? 1 : 0, wire->appSurfaceEnabled);
    CMP_SCALAR("INST.appSurfaceAutoDraw", f->runner.appSurfaceAutoDraw ? 1 : 0, wire->appSurfaceAutoDraw);
    CMP_SCALAR("INST.usingAppSurface", f->runner.usingAppSurface ? 1 : 0, wire->usingAppSurface);
    CMP_SCALAR("INST.applicationWidth", f->runner.applicationWidth, wire->applicationWidth);
    CMP_SCALAR("INST.applicationHeight", f->runner.applicationHeight, wire->applicationHeight);
    CMP_SCALAR("INST.oldApplicationWidth", f->runner.oldApplicationWidth, wire->oldApplicationWidth);
    CMP_SCALAR("INST.oldApplicationHeight", f->runner.oldApplicationHeight, wire->oldApplicationHeight);
    CMP_DOUBLE("INST.score", f->runner.score, wire->score);
    CMP_DOUBLE("INST.lives", f->runner.lives, wire->lives);
    CMP_DOUBLE("INST.health", f->runner.health, wire->health);
    CMP_DOUBLE("INST.mpPotMaxrot", f->runner.mpPotMaxrot, wire->mpPotMaxrot);
    CMP_DOUBLE("INST.mpPotStep", f->runner.mpPotStep, wire->mpPotStep);
    CMP_DOUBLE("INST.mpPotAhead", f->runner.mpPotAhead, wire->mpPotAhead);
    CMP_SCALAR("INST.mpPotOnSpot", f->runner.mpPotOnSpot ? 1 : 0, wire->mpPotOnSpot);
    CMP_SCALAR("INST.dateTimeLocal", f->runner.dateTimeLocal ? 1 : 0, wire->dateTimeLocal);
    CMP_DOUBLE("INST.mathEpsilon", f->runner.mathEpsilon, wire->mathEpsilon);
    CMP_SCALAR("INST.collisionCompatibilityMode", f->runner.collisionCompatibilityMode ? 1 : 0, wire->collisionCompatibilityMode);
    CMP_SCALAR("INST.guiWidth", f->runner.guiWidth, wire->guiWidth);
    CMP_SCALAR("INST.guiHeight", f->runner.guiHeight, wire->guiHeight);
    CMP_SCALAR("INST.currentCursor", f->runner.currentCursor, wire->currentCursor);
    CMP_SCALAR("INST.cursorSprite", f->runner.cursorSprite, wire->cursorSprite);
    CMP_SCALAR("INST.cursorSpriteSubimage", f->runner.cursorSpriteSubimage, wire->cursorSpriteSubimage);
    CMP_SCALAR("INST.windowTitlePresent", f->runner.windowTitle != nullptr ? 1 : 0, wire->windowTitlePresent);
    if (f->runner.windowTitle != nullptr) {
        CMP_SCALAR("INST.windowTitleLength", (uint32_t) strlen(f->runner.windowTitle), wire->windowTitleLength);
        CMP_SCALAR("INST.windowTitle", strcmp(f->runner.windowTitle, wire->windowTitle), 0);
    } else {
        CMP_SCALAR("INST.windowTitleLength", wire->windowTitleLength, 0u);
    }
    CMP_SCALAR("INST.drawEnabled", f->runner.drawEnabled ? 1 : 0, wire->drawEnabled);
    CMP_SCALAR("INST.forceDrawDepth", f->runner.forceDrawDepth ? 1 : 0, wire->forceDrawDepth);
    CMP_SCALAR("INST.forcedDepth", f->runner.forcedDepth, wire->forcedDepth);
    CMP_SCALAR("INST.applyOffsetForPrimitives", f->runner.applyOffsetForPrimitives ? 1 : 0, wire->applyOffsetForPrimitives);
    CMP_MEM("INST.surfaceStack", f->runner.surfaceStack, wire->surfaceStack, sizeof(wire->surfaceStack));
    CMP_SCALAR("INST.asyncLoadMapId", f->runner.asyncLoadMapId, wire->asyncLoadMapId);
    CMP_SCALAR("INST.eventDataMapId", f->runner.eventDataMapId, wire->eventDataMapId);
    CMP_SCALAR("INST.asyncBufferNextRequestId", f->runner.asyncBufferNextRequestId, wire->asyncBufferNextRequestId);
    CMP_SCALAR("INST.xboxAsyncIdCounter", f->runner.xboxAsyncIdCounter, wire->xboxAsyncIdCounter);
    CMP_SCALAR("INST.nextCallLaterId", f->runner.nextCallLaterId, wire->nextCallLaterId);
    CMP_SCALAR("INST.osType", (int32_t) f->runner.osType, wire->osType);
    CMP_SCALAR("INST.debugMode", f->runner.debugMode ? 1 : 0, wire->debugMode);
    CMP_FLOAT("INST.freeCamPanX", f->runner.freeCamPanX, wire->freeCamPanX);
    CMP_FLOAT("INST.freeCamPanY", f->runner.freeCamPanY, wire->freeCamPanY);
    CMP_FLOAT("INST.freeCamZoom", f->runner.freeCamZoom, wire->freeCamZoom);
    CMP_SCALAR("INST.applicationSurfaceId", f->runner.applicationSurfaceId, wire->applicationSurfaceId);
    // Invariant-locked fields (capture hard-fails any other live value):
    // compared against LIVE state, never pinned literals, so an encoder
    // emitting a constant is caught by the baseline whenever the live value
    // is not that constant. Byte-delta tamper is impossible for these two;
    // the harness asserts the hard-fail IS the observation instead.
    CMP_SCALAR("INST.audioOutputSuppressed", f->runner.audioOutputSuppressed ? 1 : 0, wire->audioOutputSuppressed);
    CMP_SCALAR("INST.observedRandomizeSeedCount", (uint32_t) arrlen(f->runner.observedRandomizeSeeds), wire->observedRandomizeSeedCount);
    CMP_SCALAR("INST.gameStartFired", f->runner.gameStartFired ? 1 : 0, wire->gameStartFired);
    CMP_SCALAR("INST.frameCount", f->runner.frameCount, wire->frameCount);
    CMP_SCALAR("INST.nextInstanceId", f->runner.nextInstanceId, wire->nextInstanceId);
    CMP_SCALAR("INST.pendingRoom", f->runner.pendingRoom, wire->pendingRoom);
    CMP_SCALAR("INST.staticEntryCount", f->dw.code.count, wire->staticEntryCount);
    for (uint32_t i = 0; i < f->dw.code.count; i++) {
        // codeIndex provenance: the capturer assigns the static-table array
        // index (capture_runner.c), NOT the struct's constructorCodeIndex.
        CMP_SCALAR("INST.staticEntries.codeIndex", (int32_t) i, wire->staticEntries[i].codeIndex);
        CMP_SCALAR("INST.staticInitialized", f->vm.staticInitialized[i] ? 1 : 0, wire->staticEntries[i].staticInitialized);
        bool present = f->vm.staticStructs[i] != nullptr;
        CMP_SCALAR("INST.staticStruct.kind", present ? VSSNAP_GRAPH_REF_STRUCT : VSSNAP_GRAPH_REF_NULL,
                   wire->staticEntries[i].staticStruct.kind);
    }
    return true;
}

static bool cmp_view(const RuntimeView* live, const VssnapRoomView* wire, Diff* diff) {
    CMP_SCALAR("ROOM.view.enabled", live->enabled ? 1 : 0, wire->enabled);
    CMP_SCALAR("ROOM.view.portX", live->portX, wire->portX);
    CMP_SCALAR("ROOM.view.portY", live->portY, wire->portY);
    CMP_SCALAR("ROOM.view.portWidth", live->portWidth, wire->portWidth);
    CMP_SCALAR("ROOM.view.portHeight", live->portHeight, wire->portHeight);
    CMP_SCALAR("ROOM.view.cameraId", live->cameraId, wire->cameraId);
    CMP_SCALAR("ROOM.view.surfaceId", live->surfaceId, wire->surfaceId);
    return true;
}

static bool cmp_camera(const GMLCamera* live, const VssnapRoomCamera* wire, Diff* diff) {
    CMP_SCALAR("ROOM.camera.allocated", live->allocated ? 1 : 0, wire->allocated);
    CMP_FLOAT("ROOM.camera.viewX", live->viewX, wire->viewX);
    CMP_FLOAT("ROOM.camera.viewY", live->viewY, wire->viewY);
    CMP_SCALAR("ROOM.camera.viewWidth", live->viewWidth, wire->viewWidth);
    CMP_SCALAR("ROOM.camera.viewHeight", live->viewHeight, wire->viewHeight);
    CMP_SCALAR("ROOM.camera.borderX", live->borderX, wire->borderX);
    CMP_SCALAR("ROOM.camera.borderY", live->borderY, wire->borderY);
    CMP_SCALAR("ROOM.camera.speedX", live->speedX, wire->speedX);
    CMP_SCALAR("ROOM.camera.speedY", live->speedY, wire->speedY);
    CMP_SCALAR("ROOM.camera.objectId", live->objectId, wire->objectId);
    CMP_FLOAT("ROOM.camera.viewAngle", live->viewAngle, wire->viewAngle);
    CMP_MEM("ROOM.camera.viewMatrix", live->viewMatrix.m, wire->viewMatrix, sizeof(wire->viewMatrix));
    CMP_MEM("ROOM.camera.projectionMatrix", live->projectionMatrix.m, wire->projectionMatrix, sizeof(wire->projectionMatrix));
    return true;
}

static bool cmp_background(const RuntimeBackground* live, const VssnapRoomBackground* wire, Diff* diff) {
    CMP_SCALAR("ROOM.background.visible", live->visible ? 1 : 0, wire->visible);
    CMP_SCALAR("ROOM.background.foreground", live->foreground ? 1 : 0, wire->foreground);
    CMP_SCALAR("ROOM.background.index", live->backgroundIndex, wire->backgroundIndex);
    CMP_FLOAT("ROOM.background.x", live->x, wire->x);
    CMP_FLOAT("ROOM.background.y", live->y, wire->y);
    CMP_SCALAR("ROOM.background.tileX", live->tileX ? 1 : 0, wire->tileX);
    CMP_SCALAR("ROOM.background.tileY", live->tileY ? 1 : 0, wire->tileY);
    CMP_FLOAT("ROOM.background.speedX", live->speedX, wire->speedX);
    CMP_FLOAT("ROOM.background.speedY", live->speedY, wire->speedY);
    CMP_FLOAT("ROOM.background.xScale", live->xScale, wire->xScale);
    CMP_FLOAT("ROOM.background.yScale", live->yScale, wire->yScale);
    CMP_SCALAR("ROOM.background.stretch", live->stretch ? 1 : 0, wire->stretch);
    CMP_FLOAT("ROOM.background.alpha", live->alpha, wire->alpha);
    return true;
}

static bool cmp_tile(const RoomTile* live, const VssnapRoomTile* wire, Diff* diff) {
    CMP_SCALAR("ROOM.tile.x", live->x, wire->x);
    CMP_SCALAR("ROOM.tile.y", live->y, wire->y);
    CMP_SCALAR("ROOM.tile.useSpriteDefinition", live->useSpriteDefinition ? 1 : 0, wire->useSpriteDefinition);
    CMP_SCALAR("ROOM.tile.backgroundDefinition", live->backgroundDefinition, wire->backgroundDefinition);
    CMP_SCALAR("ROOM.tile.sourceX", live->sourceX, wire->sourceX);
    CMP_SCALAR("ROOM.tile.sourceY", live->sourceY, wire->sourceY);
    CMP_SCALAR("ROOM.tile.width", live->width, wire->width);
    CMP_SCALAR("ROOM.tile.height", live->height, wire->height);
    CMP_SCALAR("ROOM.tile.tileDepth", live->tileDepth, wire->tileDepth);
    CMP_SCALAR("ROOM.tile.instanceID", live->instanceID, wire->instanceID);
    CMP_FLOAT("ROOM.tile.scaleX", live->scaleX, wire->scaleX);
    CMP_FLOAT("ROOM.tile.scaleY", live->scaleY, wire->scaleY);
    CMP_SCALAR("ROOM.tile.color", live->color, wire->color);
    CMP_FLOAT("ROOM.tile.alpha", live->alpha, wire->alpha);
    return true;
}

static bool cmp_runtime_layer(const CompletenessFixture* f, const RuntimeLayer* live,
                              const VssnapRoomRuntimeLayer* wire, Diff* diff) {
    CMP_SCALAR("ROOM.layer.id", live->id, wire->id);
    CMP_SCALAR("ROOM.layer.depth", live->depth, wire->depth);
    CMP_SCALAR("ROOM.layer.drawOrder", live->drawOrder, wire->drawOrder);
    CMP_SCALAR("ROOM.layer.automaticDepth", live->automaticDepth ? 1 : 0, wire->automaticDepth);
    CMP_SCALAR("ROOM.layer.visible", live->visible ? 1 : 0, wire->visible);
    CMP_FLOAT("ROOM.layer.xOffset", live->xOffset, wire->xOffset);
    CMP_FLOAT("ROOM.layer.yOffset", live->yOffset, wire->yOffset);
    CMP_FLOAT("ROOM.layer.hSpeed", live->hSpeed, wire->hSpeed);
    CMP_FLOAT("ROOM.layer.vSpeed", live->vSpeed, wire->vSpeed);
    CMP_SCALAR("ROOM.layer.dynamic", live->dynamic ? 1 : 0, wire->dynamic);
    if (live->dynamicName != nullptr) {
        CMP_SCALAR("ROOM.layer.dynamicNameLength", (uint32_t) strlen(live->dynamicName), wire->dynamicNameLength);
        CMP_SCALAR("ROOM.layer.dynamicName", strcmp(live->dynamicName, wire->dynamicName), 0);
    } else {
        CMP_SCALAR("ROOM.layer.dynamicNameLength", wire->dynamicNameLength, 0u);
    }
    CMP_SCALAR("ROOM.layer.beginScript", live->beginScript, wire->beginScript);
    CMP_SCALAR("ROOM.layer.endScript", live->endScript, wire->endScript);
    CMP_SCALAR("ROOM.layer.shaderIndex", live->shaderIndex, wire->shaderIndex);
    CMP_SCALAR("ROOM.layer.elementCount", (uint32_t) arrlen(live->elements), wire->elementCount);
    for (uint32_t i = 0; i < wire->elementCount && i < (uint32_t) arrlen(live->elements); i++) {
        RuntimeLayerElement* element = &live->elements[i];
        const VssnapRoomElement* out = &wire->elements[i];
        CMP_SCALAR("ROOM.element.id", element->id, out->id);
        CMP_SCALAR("ROOM.element.type", (uint32_t) element->type, out->type);
        CMP_SCALAR("ROOM.element.visible", element->visible ? 1 : 0, out->visible);
        CMP_FLOAT("ROOM.element.alpha", element->alpha, out->alpha);
        CMP_SCALAR("ROOM.element.blend", element->blend, out->blend);
        CMP_SCALAR("ROOM.element.instanceId", element->instanceId, out->instanceId);
        CMP_SCALAR("ROOM.element.backgroundPresent", element->backgroundElement != nullptr ? 1 : 0, out->backgroundPresent);
        CMP_SCALAR("ROOM.element.spritePresent", element->spriteElement != nullptr ? 1 : 0, out->spritePresent);
        CMP_SCALAR("ROOM.element.tilePresent", element->tileElement != nullptr ? 1 : 0, out->tilePresent);
        CMP_SCALAR("ROOM.element.tilemapPresent", element->tilemapData != nullptr ? 1 : 0, out->tilemapPresent);
        if (element->tileElement != nullptr) {
            uint8_t expectedProvenance = !element->tileElementOwned ? VSSNAP_ROOM_TILE_PROVENANCE_BORROWED_PARSED :
                (element->tileElementDynamic ? VSSNAP_ROOM_TILE_PROVENANCE_OWNED_DYNAMIC :
                    VSSNAP_ROOM_TILE_PROVENANCE_OWNED_PERSISTED_PARSED);
            CMP_SCALAR("ROOM.element.tileProvenance", expectedProvenance, out->tileProvenance);
        }
        if (element->type == RuntimeLayerElementType_Instance) {
            // instanceLive is derived: id must name a non-destroyed instance in
            // the live registry or any initialized saved room.
            bool liveFound = false;
            for (size_t li = 0; li < (size_t) arrlen(f->runner.instances); li++) {
                Instance* inst = f->runner.instances[li];
                if (inst != nullptr && inst->instanceId == (uint32_t) element->instanceId && !inst->destroyed) liveFound = true;
            }
            if (f->runner.savedRoomStates != nullptr) {
                for (uint32_t room = 0; room < f->dw.room.count; room++) {
                    const SavedRoomState* state = &f->runner.savedRoomStates[room];
                    if (!state->initialized) continue;
                    for (size_t li = 0; li < (size_t) arrlen(state->instances); li++) {
                        Instance* inst = state->instances[li];
                        if (inst != nullptr && inst->instanceId == (uint32_t) element->instanceId && !inst->destroyed) liveFound = true;
                    }
                }
            }
            CMP_SCALAR("ROOM.element.instanceLive", liveFound ? 1 : 0, out->instanceLive);
        } else {
            CMP_SCALAR("ROOM.element.instanceLive", out->instanceLive, 0);
        }
        if (element->spriteElement != nullptr) {
            CMP_SCALAR("ROOM.sprite.nameKind",
                       element->spriteElement->name == nullptr ? VSSNAP_ROOM_SPRITE_NAME_NULL : VSSNAP_ROOM_SPRITE_NAME_BORROWED,
                       out->sprite.nameKind);
            CMP_SCALAR("ROOM.sprite.nameRebind.present",
                       element->spriteElement->name == nullptr ? 0 : 1, out->sprite.nameRebind.present);
            CMP_SCALAR("ROOM.sprite.spriteIndex", element->spriteElement->spriteIndex, out->sprite.spriteIndex);
            CMP_SCALAR("ROOM.sprite.x", element->spriteElement->x, out->sprite.x);
            CMP_SCALAR("ROOM.sprite.y", element->spriteElement->y, out->sprite.y);
            CMP_FLOAT("ROOM.sprite.scaleX", element->spriteElement->scaleX, out->sprite.scaleX);
            CMP_FLOAT("ROOM.sprite.scaleY", element->spriteElement->scaleY, out->sprite.scaleY);
            CMP_SCALAR("ROOM.sprite.color", element->spriteElement->color, out->sprite.color);
            CMP_FLOAT("ROOM.sprite.animationSpeed", element->spriteElement->animationSpeed, out->sprite.animationSpeed);
            CMP_SCALAR("ROOM.sprite.animationSpeedType", element->spriteElement->animationSpeedType, out->sprite.animationSpeedType);
            CMP_FLOAT("ROOM.sprite.frameIndex", element->spriteElement->frameIndex, out->sprite.frameIndex);
            CMP_FLOAT("ROOM.sprite.rotation", element->spriteElement->rotation, out->sprite.rotation);
        }
        if (element->backgroundElement != nullptr) {
            RuntimeBackgroundElement* bg = element->backgroundElement;
            CMP_SCALAR("ROOM.backgroundElement.spriteIndex", bg->spriteIndex, out->background.spriteIndex);
            CMP_SCALAR("ROOM.backgroundElement.visible", bg->visible ? 1 : 0, out->background.visible);
            CMP_SCALAR("ROOM.backgroundElement.hTiled", bg->hTiled ? 1 : 0, out->background.hTiled);
            CMP_SCALAR("ROOM.backgroundElement.vTiled", bg->vTiled ? 1 : 0, out->background.vTiled);
            CMP_SCALAR("ROOM.backgroundElement.stretch", bg->stretch ? 1 : 0, out->background.stretch);
            CMP_FLOAT("ROOM.backgroundElement.xScale", bg->xScale, out->background.xScale);
            CMP_FLOAT("ROOM.backgroundElement.yScale", bg->yScale, out->background.yScale);
            CMP_SCALAR("ROOM.backgroundElement.blend", bg->blend, out->background.blend);
            CMP_FLOAT("ROOM.backgroundElement.alpha", bg->alpha, out->background.alpha);
            CMP_FLOAT("ROOM.backgroundElement.xOffset", bg->xOffset, out->background.xOffset);
            CMP_FLOAT("ROOM.backgroundElement.yOffset", bg->yOffset, out->background.yOffset);
            CMP_SCALAR("ROOM.backgroundElement.imageIndex", bg->imageIndex, out->background.imageIndex);
        }
        if (element->tileElement != nullptr) {
            CMP_SCALAR("ROOM.tileRebind.present", element->tileElementOwned ? 0 : 1, out->tileRebind.present);
            if (!cmp_tile(element->tileElement, &out->tile, diff)) return false;
        }
        if (element->tilemapData != nullptr) {
            CMP_SCALAR("ROOM.tilemap.rebind.present", 1, out->tilemap.rebind.present);
            CMP_SCALAR("ROOM.tilemap.backgroundIndex", element->tilemapData->backgroundIndex, out->tilemap.backgroundIndex);
            CMP_SCALAR("ROOM.tilemap.tilesX", element->tilemapData->tilesX, out->tilemap.tilesX);
            CMP_SCALAR("ROOM.tilemap.tilesY", element->tilemapData->tilesY, out->tilemap.tilesY);
            size_t count = (size_t) element->tilemapData->tilesX * (size_t) element->tilemapData->tilesY;
            CMP_SCALAR("ROOM.tilemap.cellCount", (uint64_t) count, out->tilemap.cellCount);
            uint64_t walk = (uint64_t) count < out->tilemap.cellCount ? (uint64_t) count : out->tilemap.cellCount;
            if (walk != 0) CMP_MEM("ROOM.tilemap.tileData", element->tilemapData->tileData, out->tilemap.tileData,
                                   (size_t) walk * sizeof(uint32_t));
        }
    }
    return true;
}

static bool cmp_tile_layers(const TileLayerMapEntry* liveMap, const VssnapRoomTileLayer* wire,
                            uint32_t wireCount, Diff* diff) {
    CMP_SCALAR("ROOM.tileLayerCount", (uint32_t) hmlen((TileLayerMapEntry*) liveMap), wireCount);
    if (wireCount > (uint32_t) hmlen((TileLayerMapEntry*) liveMap)) return diff_fail(diff, "ROOM.tileLayerCount");
    // The wire order is canonical ascending depth. Build the same order by scanning.
    for (uint32_t wi = 0; wi < wireCount; wi++) {
        int32_t depth = wire[wi].depth;
        TileLayerMapEntry* mapMutable = (TileLayerMapEntry*) liveMap;
        ptrdiff_t index = hmgeti(mapMutable, depth);
        if (index < 0) return diff_fail(diff, "ROOM.tileLayer missing");
        const TileLayerState* live = &mapMutable[index].value;
        CMP_SCALAR("ROOM.tileLayer.visible", live->visible ? 1 : 0, wire[wi].visible);
        CMP_FLOAT("ROOM.tileLayer.offsetX", live->offsetX, wire[wi].offsetX);
        CMP_FLOAT("ROOM.tileLayer.offsetY", live->offsetY, wire[wi].offsetY);
    }
    return true;
}

static bool cmp_room(const CompletenessFixture* f, const VssnapRoom* wire, const VssnapGrph* grph, Diff* diff) {
    CMP_SCALAR("ROOM.currentRoomIndex", f->runner.currentRoomIndex, wire->currentRoomIndex);
    CMP_SCALAR("ROOM.runtimeLayerCount", (uint32_t) arrlen(f->runner.runtimeLayers), wire->runtimeLayerCount);
    CMP_SCALAR("ROOM.currentRoomOrderPosition", f->runner.currentRoomOrderPosition, wire->currentRoomOrderPosition);
    CMP_SCALAR("ROOM.backgroundColor", f->runner.backgroundColor, wire->backgroundColor);
    CMP_SCALAR("ROOM.drawBackgroundColor", f->runner.drawBackgroundColor ? 1 : 0, wire->drawBackgroundColor);
    CMP_SCALAR("ROOM.viewsEnabled", f->runner.viewsEnabled ? 1 : 0, wire->viewsEnabled);
    CMP_SCALAR("ROOM.nextLayerId", f->runner.nextLayerId, wire->nextLayerId);
    CMP_SCALAR("ROOM.nextLayerDrawOrder", f->runner.nextLayerDrawOrder, wire->nextLayerDrawOrder);
    if (!cmp_tile_layers(f->runner.tileLayerMap, wire->tileLayers, wire->tileLayerCount, diff)) return false;
    for (uint32_t i = 0; i < wire->runtimeLayerCount && i < (uint32_t) arrlen(f->runner.runtimeLayers); i++) {
        if (!cmp_runtime_layer(f, &f->runner.runtimeLayers[i], &wire->runtimeLayers[i], diff)) return false;
    }
    for (int i = 0; i < MAX_VIEWS; i++) if (!cmp_view(&f->runner.views[i], &wire->views[i], diff)) return false;
    for (int i = 0; i < 8; i++) if (!cmp_background(&f->runner.backgrounds[i], &wire->backgrounds[i], diff)) return false;
    for (int i = 0; i < MAX_DEFAULT_ROOM_CAMERAS; i++) if (!cmp_camera(&f->runner.defaultCameras[i], &wire->defaultCameras[i], diff)) return false;
    for (int i = 0; i < MAX_USER_CAMERAS; i++) if (!cmp_camera(&f->runner.userCameras[i], &wire->userCameras[i], diff)) return false;
    if (!cmp_camera(&f->runner.surfaceCamera, &wire->surfaceCamera, diff)) return false;
    if (!cmp_camera(&f->runner.guiCamera, &wire->guiCamera, diff)) return false;

    uint32_t expectedSavedCount = 0;
    if (f->runner.savedRoomStates != nullptr) {
        for (uint32_t room = 0; room < f->dw.room.count; room++) {
            if (f->runner.savedRoomStates[room].initialized) expectedSavedCount++;
        }
    }
    CMP_SCALAR("ROOM.savedRoomCount", expectedSavedCount, wire->savedRoomCount);
    uint32_t savedIndex = 0;
    for (uint32_t room = 0; f->runner.savedRoomStates != nullptr && room < f->dw.room.count; room++) {
        const SavedRoomState* live = &f->runner.savedRoomStates[room];
        if (!live->initialized) continue;
        if (savedIndex >= wire->savedRoomCount) return diff_fail(diff, "ROOM.savedRoomCount");
        const VssnapRoomSavedState* saved = &wire->savedRooms[savedIndex++];
        CMP_SCALAR("ROOM.saved.roomIndex", room, saved->roomIndex);
        CMP_SCALAR("ROOM.saved.backgroundColor", live->backgroundColor, saved->backgroundColor);
        CMP_SCALAR("ROOM.saved.drawBackgroundColor", live->drawBackgroundColor ? 1 : 0, saved->drawBackgroundColor);
        CMP_SCALAR("ROOM.saved.viewsEnabled", live->viewsEnabled ? 1 : 0, saved->viewsEnabled);
        if (!cmp_tile_layers(live->tileLayerMap, saved->tileLayers, saved->tileLayerCount, diff)) return false;
        CMP_SCALAR("ROOM.saved.runtimeLayerCount", (uint32_t) arrlen(live->runtimeLayers), saved->runtimeLayerCount);
        for (uint32_t i = 0; i < saved->runtimeLayerCount && i < (uint32_t) arrlen(live->runtimeLayers); i++) {
            if (!cmp_runtime_layer(f, &live->runtimeLayers[i], &saved->runtimeLayers[i], diff)) return false;
        }
        CMP_SCALAR("ROOM.saved.instanceCount", (uint32_t) arrlen(live->instances), saved->instanceCount);
        for (uint32_t si = 0; si < saved->instanceCount && si < (uint32_t) arrlen(live->instances); si++) {
            VssnapGraphRef ref = saved->instances[si];
            if (ref.kind != VSSNAP_GRAPH_REF_INSTANCE || ref.id >= grph->instanceCount) return diff_fail(diff, "ROOM.saved.instanceRef");
            if (!cmp_instance_fields(f, live->instances[si], &grph->instances[ref.id], grph, "ROOM.saved.instance", diff)) return false;
        }
        for (int i = 0; i < MAX_VIEWS; i++) if (!cmp_view(&live->views[i], &saved->views[i], diff)) return false;
        for (int i = 0; i < 8; i++) if (!cmp_background(&live->backgrounds[i], &saved->backgrounds[i], diff)) return false;
        for (int i = 0; i < MAX_DEFAULT_ROOM_CAMERAS; i++) if (!cmp_camera(&live->defaultCameras[i], &saved->defaultCameras[i], diff)) return false;
    }
    return true;
}

static bool compare_live_wire(const CompletenessFixture* f, const SemanticSnapshot* snapshot, Diff* diff) {
    diff->path[0] = '\0';
    if (!cmp_graph(f, snapshot, diff)) return false;
    if (!cmp_inst(f, snapshot->inst, diff)) return false;
    if (!cmp_dscr(f, snapshot->dscr, snapshot->grph, diff)) return false;
    if (!cmp_file(f, snapshot->file, diff)) return false;
    if (!cmp_time(f, snapshot->time, diff)) return false;
    if (!cmp_input(f, snapshot->inpt, diff)) return false;
    if (!cmp_room(f, snapshot->room, snapshot->grph, diff)) return false;
    return true;
}


/* ------------------------- tamper matrix ------------------------- */

typedef enum { TARGET_GRPH, TARGET_INST, TARGET_DSCR, TARGET_FILE, TARGET_TIME, TARGET_INPT, TARGET_ROOM, TARGET_VSPC } TargetChunk;
typedef enum {
#define X(id, name, target, oracle) id,
#include "test_capture_completeness_mutations.inc"
#undef X
    MUT_COUNT
} MutationId;
typedef struct { MutationId id; const char* name; TargetChunk target; bool oracle; } MutationInfo;
static const MutationInfo mutationInfos[MUT_COUNT] = {
#define X(id, name, target, oracle) { id, name, target, oracle },
#include "test_capture_completeness_mutations.inc"
#undef X
};
static bool chunk_bytes(const SemanticSnapshot* s, TargetChunk target, const uint8_t** bytes, size_t* len) {
    switch (target) {
        case TARGET_GRPH: *bytes=s->grphBytes; *len=s->grphLen; return true;
        case TARGET_INST: *bytes=s->instBytes; *len=s->instLen; return true;
        case TARGET_DSCR: *bytes=s->dscrBytes; *len=s->dscrLen; return true;
        case TARGET_FILE: *bytes=s->fileBytes; *len=s->fileLen; return true;
        case TARGET_TIME: *bytes=s->timeBytes; *len=s->timeLen; return true;
        case TARGET_INPT: *bytes=s->inptBytes; *len=s->inptLen; return true;
        case TARGET_ROOM: *bytes=s->roomBytes; *len=s->roomLen; return true;
        case TARGET_VSPC: *bytes=s->vspcBytes; *len=s->vspcLen; return true;
    }
    return false;
}
static void apply_mutation(CompletenessFixture* f, MutationId id) {
    Runner* r = &f->runner;
    VMContext* vm = &f->vm;
    switch (id) {
        case MUT_INST_OWNER_TOKEN: vm->currentArrayOwner = (void*)(uintptr_t)(OWNER_TOKEN + 1); break;
        case MUT_INST_ACTION_RELATIVE: vm->actionRelativeFlag = !vm->actionRelativeFlag; break;
        case MUT_INST_NEXT_DYNAMIC: vm->nextDynamicVarID++; break;
        case MUT_INST_DYNAMIC_ADD: shput(vm->varNameMap, (char*)"dyn_new", NEXT_DYNAMIC_VAR_ID - 2); break;
        case MUT_INST_DISABLED_VALUE: shput(r->disabledObjects, (char*)"alph", 14); break;
        case MUT_INST_PAUSED: r->paused = !r->paused; break;
        case MUT_INST_APP_SURFACE_ENABLED: r->appSurfaceEnabled = !r->appSurfaceEnabled; break;
        case MUT_INST_APP_SURFACE_AUTODRAW: r->appSurfaceAutoDraw = !r->appSurfaceAutoDraw; break;
        case MUT_INST_USING_APP_SURFACE: r->usingAppSurface = !r->usingAppSurface; break;
        case MUT_INST_APPLICATION_WIDTH: r->applicationWidth++; break;
        case MUT_INST_APPLICATION_HEIGHT: r->applicationHeight++; break;
        case MUT_INST_OLD_APPLICATION_WIDTH: r->oldApplicationWidth++; break;
        case MUT_INST_OLD_APPLICATION_HEIGHT: r->oldApplicationHeight++; break;
        case MUT_INST_SCORE: r->score += 1.0; break;
        case MUT_INST_LIVES: r->lives += 1.0; break;
        case MUT_INST_HEALTH: r->health += 1.0; break;
        case MUT_INST_MP_MAXROT: r->mpPotMaxrot += 1.0; break;
        case MUT_INST_MP_STEP: r->mpPotStep += 1.0; break;
        case MUT_INST_MP_AHEAD: r->mpPotAhead += 1.0; break;
        case MUT_INST_MP_ONSPOT: r->mpPotOnSpot = !r->mpPotOnSpot; break;
        case MUT_INST_DATETIME_LOCAL: r->dateTimeLocal = !r->dateTimeLocal; break;
        case MUT_INST_MATH_EPSILON: r->mathEpsilon *= 2.0; break;
        case MUT_INST_COLLISION_COMPAT: r->collisionCompatibilityMode = !r->collisionCompatibilityMode; break;
        case MUT_INST_GUI_WIDTH: r->guiWidth++; break;
        case MUT_INST_GUI_HEIGHT: r->guiHeight++; break;
        case MUT_INST_CURRENT_CURSOR: r->currentCursor--; break;
        case MUT_INST_CURSOR_SPRITE: r->cursorSprite++; break;
        case MUT_INST_CURSOR_SUBIMAGE: r->cursorSpriteSubimage++; break;
        case MUT_INST_WINDOW_TITLE: r->windowTitle[0]++; break;
        case MUT_INST_DRAW_ENABLED: r->drawEnabled = !r->drawEnabled; break;
        case MUT_INST_FORCE_DRAW_DEPTH: r->forceDrawDepth = !r->forceDrawDepth; break;
        case MUT_INST_FORCED_DEPTH: r->forcedDepth++; break;
        case MUT_INST_APPLY_OFFSET: r->applyOffsetForPrimitives = !r->applyOffsetForPrimitives; break;
        case MUT_INST_SURFACE_STACK: r->surfaceStack[2] = 11; break;
        case MUT_INST_ASYNC_LOAD: r->asyncLoadMapId++; break;
        case MUT_INST_EVENT_DATA: r->eventDataMapId++; break;
        case MUT_INST_ASYNC_NEXT: r->asyncBufferNextRequestId++; break;
        case MUT_INST_XBOX_COUNTER: r->xboxAsyncIdCounter++; break;
        case MUT_INST_NEXT_CALL: r->nextCallLaterId++; break;
        case MUT_INST_OS_TYPE: r->osType = OS_WINDOWS; break;
        case MUT_INST_APP_SURFACE_ID: r->applicationSurfaceId++; break;
        case MUT_INST_GAME_START: r->gameStartFired = !r->gameStartFired; break;
        case MUT_INST_FRAME_COUNT: r->frameCount++; break;
        case MUT_INST_NEXT_INSTANCE: r->nextInstanceId++; break;
        case MUT_INST_STATIC_INITIALIZED: vm->staticInitialized[0] = true; break;
        case MUT_INST_STATIC_REF: vm->staticStructs[3] = f->staticChild; break;
        // Invariant-locked fields: these mutations intentionally trip the
        // capture hard-fail lane; run_one_mutation asserts that hard-fail as
        // the observation (see the hardFailReason table).
        case MUT_INST_PENDING_ROOM: r->pendingRoom = 0; break;
        case MUT_INST_AUDIO_SUPPRESSED: r->audioOutputSuppressed = true; break;
        case MUT_INST_OBSERVED_SEEDS: arrput(r->observedRandomizeSeeds, 123u); break;
        case MUT_INST_INSTANCE_ORDER: { Instance* t = r->instances[0]; r->instances[0] = r->instances[1]; r->instances[1] = t; } break;
        case MUT_INST_STRUCT_ORDER: { Instance* t = r->structInstances[0]; r->structInstances[0] = r->structInstances[1]; r->structInstances[1] = t; } break;
        case MUT_INST_DEBUG_MODE: r->debugMode = !r->debugMode; break;
        case MUT_INST_FREECAM_X: r->freeCamPanX += 1.0f; break;
        case MUT_INST_FREECAM_Y: r->freeCamPanY += 1.0f; break;
        case MUT_INST_FREECAM_ZOOM: r->freeCamZoom += 0.25f; break;
        case MUT_TIME_DELTA: r->deltaTime += 1.0; break;
        case MUT_TIME_OS: r->virtualOsTimeMs += 1.0; break;
        case MUT_TIME_SESSION: r->virtualSessionNanos += 1.0; break;
        case MUT_TIME_RANDOM_STATE: r->random.state[3]++; break;
        case MUT_TIME_RANDOM_INDEX: r->random.index = (r->random.index + 1) % 16; break;
        case MUT_TIME_INITIAL_SEED: r->initialRandomSeed++; break;
        case MUT_TIME_ENTROPY: r->randomizeEntropyEnabled = !r->randomizeEntropyEnabled; break;
        case MUT_TIME_GAMESPEED: r->gameSpeedOverride += 1.0; break;
        case MUT_TIME_FPS: r->fps += 1.0; break;
        case MUT_TIME_FPSREAL: r->fpsReal += 1.0; break;
        case MUT_INPT_KEY_DOWN: f->keyboard.keyDown[40] = !f->keyboard.keyDown[40]; break;
        case MUT_INPT_KEY_PRESSED: f->keyboard.keyPressed[41] = !f->keyboard.keyPressed[41]; break;
        case MUT_INPT_KEY_RELEASED: f->keyboard.keyReleased[42] = !f->keyboard.keyReleased[42]; break;
        case MUT_INPT_KEYMAP: f->keyboard.keyMap[43]++; break;
        case MUT_INPT_LASTKEY: f->keyboard.lastKey++; break;
        case MUT_INPT_LASTNONSAVE: f->keyboard.lastNonSaveStateKey++; break;
        case MUT_INPT_LASTCHAR0: f->keyboard.lastChar[0]++; break;
        case MUT_INPT_LASTCHAR1: f->keyboard.lastChar[1]++; break;
        case MUT_INPT_STRING: f->keyboard.string[0]++; break;
        case MUT_INPT_MOUSE_SCREENX: f->mouse.screenX += 1.0; break;
        case MUT_INPT_MOUSE_SCREENY: f->mouse.screenY += 1.0; break;
        case MUT_INPT_MOUSE_NORMX: f->mouse.normalizedX += 0.01; break;
        case MUT_INPT_MOUSE_NORMY: f->mouse.normalizedY += 0.01; break;
        case MUT_INPT_MOUSE_ROOMX: f->mouse.roomX += 1.0; break;
        case MUT_INPT_MOUSE_ROOMY: f->mouse.roomY += 1.0; break;
        case MUT_INPT_MOUSE_DOWN: f->mouse.buttonDown[1] = !f->mouse.buttonDown[1]; break;
        case MUT_INPT_MOUSE_PRESSED: f->mouse.buttonPressed[1] = !f->mouse.buttonPressed[1]; break;
        case MUT_INPT_MOUSE_RELEASED: f->mouse.buttonReleased[1] = !f->mouse.buttonReleased[1]; break;
        case MUT_INPT_MOUSE_WHEELUP: f->mouse.wheelUp = !f->mouse.wheelUp; break;
        case MUT_INPT_MOUSE_WHEELDOWN: f->mouse.wheelDown = !f->mouse.wheelDown; break;
        case MUT_INPT_MOUSE_CURRENT: f->mouse.currentButton++; break;
        case MUT_INPT_MOUSE_LAST: f->mouse.lastButton++; break;
        case MUT_INPT_PAD_CONNECTED_COUNT: f->gamepads.connectedCount++; break;
        case MUT_INPT_PAD_CONNECTED_PREV: f->gamepads.slots[0].connectedPrev = !f->gamepads.slots[0].connectedPrev; break;
        case MUT_INPT_PAD_CONNECTED: f->gamepads.slots[0].connected = !f->gamepads.slots[0].connected; break;
        case MUT_INPT_PAD_JID: f->gamepads.slots[0].jid++; break;
        case MUT_INPT_PAD_DESC: f->gamepads.slots[0].description[0]++; break;
        case MUT_INPT_PAD_GUID: f->gamepads.slots[0].guid[0]++; break;
        case MUT_INPT_PAD_DOWN_PREV: f->gamepads.slots[0].buttonDownPrev[0] = !f->gamepads.slots[0].buttonDownPrev[0]; break;
        case MUT_INPT_PAD_DOWN: f->gamepads.slots[0].buttonDown[0] = !f->gamepads.slots[0].buttonDown[0]; break;
        case MUT_INPT_PAD_PRESSED: f->gamepads.slots[0].buttonPressed[0] = !f->gamepads.slots[0].buttonPressed[0]; break;
        case MUT_INPT_PAD_RELEASED: f->gamepads.slots[0].buttonReleased[0] = !f->gamepads.slots[0].buttonReleased[0]; break;
        case MUT_INPT_PAD_BUTTON_VALUE: f->gamepads.slots[0].buttonValue[0] += 0.1f; break;
        case MUT_INPT_PAD_AXIS_VALUE: f->gamepads.slots[0].axisValue[0] += 0.1f; break;
        case MUT_INPT_PAD_DEADZONE: f->gamepads.slots[0].deadzone += 0.01f; break;
        case MUT_INPT_PAD_TRIGGER: f->gamepads.slots[0].triggerThreshold += 0.01f; break;
        case MUT_INPT_PAD_SLOT1_AXIS: f->gamepads.slots[1].axisValue[0] += 0.1f; break;
        case MUT_FILE_CURRENT_DIRTY: r->currentIniDirty = !r->currentIniDirty; break;
        case MUT_FILE_CURRENT_PATH: r->currentIniPath[0]++; break;
        case MUT_FILE_CURRENT_SECTION: r->currentIni->sections[0].name[0]++; break;
        case MUT_FILE_CURRENT_KEY: r->currentIni->sections[0].keys[0][0]++; break;
        case MUT_FILE_CURRENT_VALUE: r->currentIni->sections[0].values[0][0]++; break;
        case MUT_FILE_CACHED_PATH: r->cachedIniPath[0]++; break;
        case MUT_FILE_CACHED_SECTION: r->cachedIni->sections[0].name[0]++; break;
        case MUT_FILE_CACHED_KEY: r->cachedIni->sections[0].keys[0][0]++; break;
        case MUT_FILE_CACHED_VALUE: r->cachedIni->sections[0].values[0][0]++; break;
        case MUT_DSCR_LIST_ITEM: r->dsListPool[0].items[0].real += 1.0; break;
        case MUT_DSCR_QUEUE_ITEM: r->dsQueuePool[0].items[0].real += 1.0; break;
        case MUT_DSCR_STACK_ITEM: r->dsStackPool[0].items[0].int32++; break;
        case MUT_DSCR_PRIORITY_DEPTH: r->dsPriorityPool[0].items[0].depth += 1.0; break;
        case MUT_DSCR_PRIORITY_ITEM: r->dsPriorityPool[0].items[0].item.int32++; break;
        case MUT_DSCR_GRID_WIDTH: r->dsGridPool[1].width--; break;
        case MUT_DSCR_GRID_HEIGHT: r->dsGridPool[1].height--; break;
        case MUT_DSCR_GRID_CELL: r->dsGridPool[1].items[0].int32++; break;
        case MUT_DSCR_MAP_VALUE: r->dsMapPool[0][0].value.real += 1.0; break;
        case MUT_DSCR_BUFFER_POSITION: r->gmlBufferPool[0].position++; break;
        case MUT_DSCR_BUFFER_USED: r->gmlBufferPool[0].usedSize++; break;
        case MUT_DSCR_BUFFER_ALIGNMENT: r->gmlBufferPool[0].alignment = 4; break;
        case MUT_DSCR_BUFFER_TYPE: r->gmlBufferPool[0].type = GML_BUFFER_FIXED; break;
        case MUT_DSCR_BUFFER_BYTES: r->gmlBufferPool[0].data[0]++; break;
        case MUT_DSCR_MP_LEFT: r->mpGridPool[0].left += 1.0; break;
        case MUT_DSCR_MP_TOP: r->mpGridPool[0].top += 1.0; break;
        case MUT_DSCR_MP_HCELLS: r->mpGridPool[0].hcells--; break;
        case MUT_DSCR_MP_VCELLS: r->mpGridPool[0].vcells--; break;
        case MUT_DSCR_MP_CELLWIDTH: r->mpGridPool[0].cellWidth += 1.0; break;
        case MUT_DSCR_MP_CELLHEIGHT: r->mpGridPool[0].cellHeight += 1.0; break;
        case MUT_DSCR_MP_CELLS: r->mpGridPool[0].cells[0] = 1; break;
        case MUT_DSCR_NONLINEAGE_GRID: r->dsGridPool[0].items[20 + 0*23] = RValue_makeInt32(99); break;
        case MUT_VSPC_LINEAGE: r->dsGridPool[0].items[2 + 0*23].real += 1.0; break;
        case MUT_ROOM_CURRENT_ORDER: r->currentRoomOrderPosition++; break;
        case MUT_ROOM_BG_COLOR: r->backgroundColor++; break;
        case MUT_ROOM_DRAW_BG: r->drawBackgroundColor = !r->drawBackgroundColor; break;
        case MUT_ROOM_VIEWS_ENABLED: r->viewsEnabled = !r->viewsEnabled; break;
        case MUT_ROOM_NEXT_LAYER_ID: r->nextLayerId++; break;
        case MUT_ROOM_NEXT_DRAW_ORDER: r->nextLayerDrawOrder++; break;
        case MUT_ROOM_TILELAYER_VISIBLE: r->tileLayerMap[0].value.visible = !r->tileLayerMap[0].value.visible; break;
        case MUT_ROOM_TILELAYER_OFFSETX: r->tileLayerMap[0].value.offsetX += 1.0f; break;
        case MUT_ROOM_TILELAYER_OFFSETY: r->tileLayerMap[0].value.offsetY += 1.0f; break;
        case MUT_ROOM_LAYER_ID: r->runtimeLayers[0].id++; f->layers[0].id++; break;
        case MUT_ROOM_LAYER_DEPTH: r->runtimeLayers[0].depth++; break;
        case MUT_ROOM_LAYER_DRAWORDER: r->runtimeLayers[0].drawOrder++; break;
        case MUT_ROOM_LAYER_AUTOMATIC: r->runtimeLayers[0].automaticDepth = !r->runtimeLayers[0].automaticDepth; break;
        case MUT_ROOM_LAYER_VISIBLE: r->runtimeLayers[0].visible = !r->runtimeLayers[0].visible; break;
        case MUT_ROOM_LAYER_XOFFSET: r->runtimeLayers[0].xOffset += 1.0f; break;
        case MUT_ROOM_LAYER_YOFFSET: r->runtimeLayers[0].yOffset += 1.0f; break;
        case MUT_ROOM_LAYER_HSPEED: r->runtimeLayers[0].hSpeed += 0.25f; break;
        case MUT_ROOM_LAYER_VSPEED: r->runtimeLayers[0].vSpeed += 0.25f; break;
        case MUT_ROOM_LAYER_BEGIN: r->runtimeLayers[0].beginScript++; break;
        case MUT_ROOM_LAYER_END: r->runtimeLayers[0].endScript++; break;
        case MUT_ROOM_LAYER_SHADER: r->runtimeLayers[0].shaderIndex++; break;
        case MUT_ROOM_ELEMENT_ID: r->runtimeLayers[0].elements[0].id++; break;
        case MUT_ROOM_ELEMENT_VISIBLE: r->runtimeLayers[0].elements[0].visible = !r->runtimeLayers[0].elements[0].visible; break;
        case MUT_ROOM_ELEMENT_ALPHA: r->runtimeLayers[0].elements[0].alpha += 0.01f; break;
        case MUT_ROOM_ELEMENT_BLEND: r->runtimeLayers[0].elements[0].blend++; break;
        case MUT_ROOM_ELEMENT_INSTANCE: r->runtimeLayers[0].elements[3].instanceId++; break;
        case MUT_ROOM_SPRITE_INDEX: r->runtimeLayers[0].elements[0].spriteElement->spriteIndex++; break;
        case MUT_ROOM_SPRITE_X: r->runtimeLayers[0].elements[0].spriteElement->x++; break;
        case MUT_ROOM_SPRITE_Y: r->runtimeLayers[0].elements[0].spriteElement->y++; break;
        case MUT_ROOM_SPRITE_SCALEX: r->runtimeLayers[0].elements[0].spriteElement->scaleX += 0.25f; break;
        case MUT_ROOM_SPRITE_SCALEY: r->runtimeLayers[0].elements[0].spriteElement->scaleY += 0.25f; break;
        case MUT_ROOM_SPRITE_COLOR: r->runtimeLayers[0].elements[0].spriteElement->color++; break;
        case MUT_ROOM_SPRITE_ANIMSPEED: r->runtimeLayers[0].elements[0].spriteElement->animationSpeed += 0.25f; break;
        case MUT_ROOM_SPRITE_ANIMTYPE: r->runtimeLayers[0].elements[0].spriteElement->animationSpeedType++; break;
        case MUT_ROOM_SPRITE_FRAME: r->runtimeLayers[0].elements[0].spriteElement->frameIndex += 0.25f; break;
        case MUT_ROOM_SPRITE_ROTATION: r->runtimeLayers[0].elements[0].spriteElement->rotation += 1.0f; break;
        case MUT_ROOM_BGEL_SPRITE: r->runtimeLayers[0].elements[2].backgroundElement->spriteIndex++; break;
        case MUT_ROOM_BGEL_VISIBLE: r->runtimeLayers[0].elements[2].backgroundElement->visible = !r->runtimeLayers[0].elements[2].backgroundElement->visible; break;
        case MUT_ROOM_BGEL_HTILED: r->runtimeLayers[0].elements[2].backgroundElement->hTiled = !r->runtimeLayers[0].elements[2].backgroundElement->hTiled; break;
        case MUT_ROOM_BGEL_VTILED: r->runtimeLayers[0].elements[2].backgroundElement->vTiled = !r->runtimeLayers[0].elements[2].backgroundElement->vTiled; break;
        case MUT_ROOM_BGEL_STRETCH: r->runtimeLayers[0].elements[2].backgroundElement->stretch = !r->runtimeLayers[0].elements[2].backgroundElement->stretch; break;
        case MUT_ROOM_BGEL_XSCALE: r->runtimeLayers[0].elements[2].backgroundElement->xScale += 0.25f; break;
        case MUT_ROOM_BGEL_YSCALE: r->runtimeLayers[0].elements[2].backgroundElement->yScale += 0.25f; break;
        case MUT_ROOM_BGEL_BLEND: r->runtimeLayers[0].elements[2].backgroundElement->blend++; break;
        case MUT_ROOM_BGEL_ALPHA: r->runtimeLayers[0].elements[2].backgroundElement->alpha += 0.01f; break;
        case MUT_ROOM_BGEL_XOFFSET: r->runtimeLayers[0].elements[2].backgroundElement->xOffset += 1.0f; break;
        case MUT_ROOM_BGEL_YOFFSET: r->runtimeLayers[0].elements[2].backgroundElement->yOffset += 1.0f; break;
        case MUT_ROOM_BGEL_IMAGEINDEX: r->runtimeLayers[0].elements[2].backgroundElement->imageIndex++; break;
        case MUT_ROOM_TILE_X: f->legacyTile.x++; break;
        case MUT_ROOM_TILE_Y: f->legacyTile.y++; break;
        case MUT_ROOM_TILE_USE_SPRITE: f->legacyTile.useSpriteDefinition = !f->legacyTile.useSpriteDefinition; break;
        case MUT_ROOM_TILE_BGDEF: f->legacyTile.backgroundDefinition++; break;
        case MUT_ROOM_TILE_SOURCEX: f->legacyTile.sourceX++; break;
        case MUT_ROOM_TILE_SOURCEY: f->legacyTile.sourceY++; break;
        case MUT_ROOM_TILE_WIDTH: f->legacyTile.width++; break;
        case MUT_ROOM_TILE_HEIGHT: f->legacyTile.height++; break;
        case MUT_ROOM_TILE_DEPTH: f->legacyTile.tileDepth++; break;
        case MUT_ROOM_TILE_INSTANCEID: f->legacyTile.instanceID++; break;
        case MUT_ROOM_TILE_SCALEX: f->legacyTile.scaleX += 0.25f; break;
        case MUT_ROOM_TILE_SCALEY: f->legacyTile.scaleY += 0.25f; break;
        case MUT_ROOM_TILE_COLOR: f->legacyTile.color++; break;
        case MUT_ROOM_TILE_ALPHA: f->legacyTile.alpha += 0.01f; break;
        case MUT_ROOM_TILEMAP_BG: f->tilesData.backgroundIndex++; break;
        case MUT_ROOM_TILEMAP_CELLS: f->tilePixels[0]++; break;
        case MUT_ROOM_VIEW_ENABLED: r->views[0].enabled = !r->views[0].enabled; break;
        case MUT_ROOM_VIEW_PORTX: r->views[0].portX++; break;
        case MUT_ROOM_VIEW_PORTY: r->views[0].portY++; break;
        case MUT_ROOM_VIEW_PORTWIDTH: r->views[0].portWidth++; break;
        case MUT_ROOM_VIEW_PORTHEIGHT: r->views[0].portHeight++; break;
        case MUT_ROOM_VIEW_CAMERAID: r->views[0].cameraId++; break;
        case MUT_ROOM_VIEW_SURFACEID: r->views[0].surfaceId++; break;
        case MUT_ROOM_CAMERA_ALLOCATED: r->defaultCameras[0].allocated = !r->defaultCameras[0].allocated; break;
        case MUT_ROOM_CAMERA_VIEWX: r->defaultCameras[0].viewX += 1.0f; break;
        case MUT_ROOM_CAMERA_VIEWY: r->defaultCameras[0].viewY += 1.0f; break;
        case MUT_ROOM_CAMERA_VIEWWIDTH: r->defaultCameras[0].viewWidth++; break;
        case MUT_ROOM_CAMERA_VIEWHEIGHT: r->defaultCameras[0].viewHeight++; break;
        case MUT_ROOM_CAMERA_BORDERX: r->defaultCameras[0].borderX++; break;
        case MUT_ROOM_CAMERA_BORDERY: r->defaultCameras[0].borderY++; break;
        case MUT_ROOM_CAMERA_SPEEDX: r->defaultCameras[0].speedX++; break;
        case MUT_ROOM_CAMERA_SPEEDY: r->defaultCameras[0].speedY++; break;
        case MUT_ROOM_CAMERA_OBJECTID: r->defaultCameras[0].objectId++; break;
        case MUT_ROOM_CAMERA_ANGLE: r->defaultCameras[0].viewAngle += 0.5f; break;
        case MUT_ROOM_CAMERA_VIEWMATRIX: r->defaultCameras[0].viewMatrix.m[5] += 1.0f; break;
        case MUT_ROOM_CAMERA_PROJMATRIX: r->defaultCameras[0].projectionMatrix.m[6] += 1.0f; break;
        case MUT_ROOM_BACKGROUND_VISIBLE: r->backgrounds[0].visible = !r->backgrounds[0].visible; break;
        case MUT_ROOM_BACKGROUND_FOREGROUND: r->backgrounds[0].foreground = !r->backgrounds[0].foreground; break;
        case MUT_ROOM_BACKGROUND_INDEX: r->backgrounds[0].backgroundIndex++; break;
        case MUT_ROOM_BACKGROUND_X: r->backgrounds[0].x += 1.0f; break;
        case MUT_ROOM_BACKGROUND_Y: r->backgrounds[0].y += 1.0f; break;
        case MUT_ROOM_BACKGROUND_TILEX: r->backgrounds[0].tileX = !r->backgrounds[0].tileX; break;
        case MUT_ROOM_BACKGROUND_TILEY: r->backgrounds[0].tileY = !r->backgrounds[0].tileY; break;
        case MUT_ROOM_BACKGROUND_SPEEDX: r->backgrounds[0].speedX += 0.25f; break;
        case MUT_ROOM_BACKGROUND_SPEEDY: r->backgrounds[0].speedY += 0.25f; break;
        case MUT_ROOM_BACKGROUND_XSCALE: r->backgrounds[0].xScale += 0.125f; break;
        case MUT_ROOM_BACKGROUND_YSCALE: r->backgrounds[0].yScale += 0.125f; break;
        case MUT_ROOM_BACKGROUND_STRETCH: r->backgrounds[0].stretch = !r->backgrounds[0].stretch; break;
        case MUT_ROOM_BACKGROUND_ALPHA: r->backgrounds[0].alpha += 0.01f; break;
        case MUT_ROOM_SAVED_SCALARS: r->savedRoomStates[1].backgroundColor++; break;
        case MUT_ROOM_SAVED_LAYER: r->savedRoomStates[1].runtimeLayers[0].xOffset += 1.0f; break;
        case MUT_ROOM_SAVED_TILE: f->savedTile.x++; break;
        case MUT_ROOM_DYNTILE_X: r->runtimeLayers[0].elements[4].tileElement->x++; break;
        case MUT_ROOM_DYNTILE_PROVENANCE: r->runtimeLayers[0].elements[4].tileElementDynamic = false; break;
        case MUT_ROOM_SAVED_OWNED_TILE_X: r->savedRoomStates[1].runtimeLayers[0].elements[1].tileElement->x++; break;
        case MUT_ROOM_SAVED_OWNED_TILE_PROVENANCE: r->savedRoomStates[1].runtimeLayers[0].elements[1].tileElementDynamic = true; break;
        /* Non-finite camera transform: capture must hard-fail at the ROOM wire
         * validation boundary (invariant-locked row, no byte delta possible). */
        case MUT_ROOM_CAMERA_VIEWX_NONFINITE: r->defaultCameras[0].viewX = (float) NAN; break;
        case MUT_GRPH_INSTANCE_ID: f->liveA->instanceId += 1000; break;
        case MUT_GRPH_OBJECT_INDEX: f->liveB->objectIndex++; break;
        case MUT_GRPH_ROOM_INDEX: f->liveA->roomIndex++; break;
        case MUT_GRPH_X: f->liveA->x += 1.0f; break;
        case MUT_GRPH_Y: f->liveA->y += 1.0f; break;
        case MUT_GRPH_XPREVIOUS: f->liveA->xprevious += 1.0f; break;
        case MUT_GRPH_YPREVIOUS: f->liveA->yprevious += 1.0f; break;
        case MUT_GRPH_XSTART: f->liveA->xstart += 1.0f; break;
        case MUT_GRPH_YSTART: f->liveA->ystart += 1.0f; break;
        case MUT_GRPH_PERSISTENT: f->liveA->persistent = !f->liveA->persistent; break;
        case MUT_GRPH_SOLID: f->liveA->solid = !f->liveA->solid; break;
        case MUT_GRPH_ACTIVE: f->liveA->active = !f->liveA->active; break;
        case MUT_GRPH_DESTROYED: f->savedInstance->destroyed = !f->savedInstance->destroyed; break;
        case MUT_GRPH_VISIBLE: f->liveA->visible = !f->liveA->visible; break;
        case MUT_GRPH_CREATE_FIRED: f->liveA->createEventFired = !f->liveA->createEventFired; break;
        case MUT_GRPH_OUTSIDE_ROOM: f->liveA->outsideRoom = !f->liveA->outsideRoom; break;
        case MUT_GRPH_MOUSE_OVER: f->liveA->mouseOver = !f->liveA->mouseOver; break;
        case MUT_GRPH_ACTIVE_ALARM_MASK: f->liveA->alarm[2] = 0; f->liveA->activeAlarmMask &= (uint16_t) ~(1u << 2); break;
        case MUT_GRPH_CLEANUP_FIRED: f->liveA->cleanupEventFired = !f->liveA->cleanupEventFired; break;
        case MUT_GRPH_MASK_INDEX: f->liveA->maskIndex++; break;
        case MUT_GRPH_SPRITE_INDEX: f->liveA->spriteIndex++; break;
        case MUT_GRPH_IMAGE_SPEED: f->liveA->imageSpeed += 0.25f; break;
        case MUT_GRPH_IMAGE_INDEX: f->liveA->imageIndex += 0.25f; break;
        case MUT_GRPH_IMAGE_XSCALE: f->liveA->imageXscale += 0.25f; break;
        case MUT_GRPH_IMAGE_YSCALE: f->liveA->imageYscale += 0.25f; break;
        case MUT_GRPH_IMAGE_ALPHA: f->liveA->imageAlpha -= 0.125f; break;
        case MUT_GRPH_IMAGE_ANGLE: f->liveA->imageAngle += 7.0; break;
        case MUT_GRPH_IMAGE_BLEND: f->liveA->imageBlend++; break;
        case MUT_GRPH_DEPTH: f->liveA->depth++; break;
        case MUT_GRPH_LAYER: f->liveA->layer++; break;
        case MUT_GRPH_SPEED: f->liveA->speed += 0.25f; break;
        case MUT_GRPH_DIRECTION: f->liveA->direction += 1.0f; break;
        case MUT_GRPH_HSPEED: f->liveA->hspeed += 0.25f; break;
        case MUT_GRPH_VSPEED: f->liveA->vspeed += 0.25f; break;
        case MUT_GRPH_FRICTION: f->liveA->friction += 0.0625f; break;
        case MUT_GRPH_GRAVITY: f->liveA->gravity += 0.0625f; break;
        case MUT_GRPH_GRAVITY_DIRECTION: f->liveA->gravityDirection += 1.0f; break;
        case MUT_GRPH_PHYSICS_CONTACT: f->liveA->physicsContact[2] += 1.0f; break;
        case MUT_GRPH_PATH_INDEX: f->liveA->pathIndex++; break;
        case MUT_GRPH_PATH_POSITION: f->liveA->pathPosition += 0.01f; break;
        case MUT_GRPH_PATH_POSITION_PREVIOUS: f->liveA->pathPositionPrevious += 0.01f; break;
        case MUT_GRPH_PATH_SPEED: f->liveA->pathSpeed += 0.25f; break;
        case MUT_GRPH_PATH_SCALE: f->liveA->pathScale += 0.25f; break;
        case MUT_GRPH_PATH_ORIENTATION: f->liveA->pathOrientation += 1.0f; break;
        case MUT_GRPH_PATH_END_ACTION: f->liveA->pathEndAction++; break;
        case MUT_GRPH_PATH_XSTART: f->liveA->pathXStart += 1.0f; break;
        case MUT_GRPH_PATH_YSTART: f->liveA->pathYStart += 1.0f; break;
        case MUT_GRPH_ALARM: f->liveA->alarm[2]++; break;
        case MUT_GRPH_TIMELINE_INDEX: f->liveA->timelineIndex++; break;
        case MUT_GRPH_TIMELINE_POSITION: f->liveA->timelinePosition += 0.25f; break;
        case MUT_GRPH_TIMELINE_SPEED: f->liveA->timelineSpeed += 0.25f; break;
        case MUT_GRPH_TIMELINE_LOOP: f->liveA->timelineLoop = !f->liveA->timelineLoop; break;
        case MUT_GRPH_TIMELINE_RUNNING: f->liveA->timelineRunning = !f->liveA->timelineRunning; break;
        case MUT_GRPH_SELFFVAR_VALUE: { RValue* s = IntRValueHashMap_getOrInsertUndefined(&f->liveA->selfVars, 1); s->int32++; } break;
        case MUT_GRPH_ARRAY_OWNER: f->shared->owner = (void*)(uintptr_t)(OWNER_TOKEN + 2); break;
        case MUT_GRPH_ARRAY_LENGTH: f->shared->modern.length--; break;
        case MUT_GRPH_ARRAY_CELL: f->shared->modern.data[0].real += 1.0; break;
        case MUT_GRPH_METHOD_CODE: f->script->codeIndex++; break;
        case MUT_GRPH_METHOD_BOUND: f->script->boundInstanceId++; break;
        case MUT_GRPH_STATIC_CONSTRUCTOR: f->staticParent->constructorCodeIndex++; break;
        case MUT_GRPH_STATIC_PARENT_REF: f->staticChild->staticParent = nullptr; break;
        case MUT_GRPH_STATIC_PINNED: f->staticChild->pinned = false; break;
        case MUT_GRPH_STATIC_SELFFVAR: { RValue* s = IntRValueHashMap_getOrInsertUndefined(&f->staticParent->selfVars, 31); s->real += 1.0; } break;
        case MUT_GRPH_RVALUE_TYPE: { RValue* s = IntRValueHashMap_findSlot(&f->liveA->selfVars, 1); s->type = RVALUE_REAL; s->real = 7.5; } break;
        case MUT_GRPH_RVALUE_OWNS: {
            RValue* s = IntRValueHashMap_findSlot(&f->liveA->selfVars, DYN_Z);
            free((void*) s->string); // release the owned buffer before detaching ownership
            s->string = "live-a-z"; // weak non-owning view of a static literal is legal
            s->ownsReference = false;
        } break;
        case MUT_GRPH_RVALUE_STACK_TYPE: { RValue* s = IntRValueHashMap_findSlot(&f->liveA->selfVars, DYN_Z); s->gmlStackType = GML_TYPE_VARIABLE; } break;
        case MUT_GRPH_RVALUE_ASSET_TAG: { RValue* s = IntRValueHashMap_findSlot(&f->liveA->selfVars, 1); s->assetRefType = ASSET_TYPE_INSTANCE; } break;
        case MUT_GRPH_ASSETREF_TYPE: { RValue* s = IntRValueHashMap_findSlot(&f->liveA->selfVars, 8); s->assetRefType = ASSET_TYPE_SOUND; } break;
        case MUT_GRPH_ASSETREF_INDEX: { RValue* s = IntRValueHashMap_findSlot(&f->liveA->selfVars, 8); s->int32++; } break;
        case MUT_GRPH_STRING_STORAGE: { RValue* s = IntRValueHashMap_findSlot(&f->liveA->selfVars, 10); s->string = "donor-strg-moved"; } break;
        case MUT_GRPH_STRING_INDEX: { RValue* s = IntRValueHashMap_findSlot(&f->liveA->selfVars, 11); s->string = "weak-interned-x"; } break;
        case MUT_GRPH_STRING_NULL: { RValue* s = IntRValueHashMap_findSlot(&f->liveA->selfVars, 15); s->string = "now-present"; } break;
        case MUT_GRPH_NULL_ARRAY_REF: f->emptyArray->owner = (void*) (uintptr_t) (OWNER_TOKEN + 3); break;
        case MUT_GRPH_ARRAY_TYPE: f->emptyArray->type = GML_LEGACY_ARRAY; f->emptyArray->legacy.rowCount = 0; f->emptyArray->legacy.rows = nullptr; break;
        case MUT_GRPH_ARRAY_REF_TARGET: {
            // Retarget the live slot at the OTHER array while keeping the
            // ownership closure valid: legacy gains the strong edge, shared
            // keeps one via globalScope[4] (refCount 2 -> 1).
            RValue* s = IntRValueHashMap_findSlot(&f->liveA->selfVars, DYN_A);
            RValue_free(s); // releases shared's strong edge here (2 -> 1)
            f->legacy->refCount++;
            *s = strong_array_value(f->legacy);
        } break;
        case MUT_GRPH_LEGACY_ROWCOUNT: f->legacy->legacy.rowCount--; break;
        case MUT_GRPH_LEGACY_ROWLENGTH: f->legacy->legacy.rows[0].length--; break;
        case MUT_GRPH_LEGACY_CELL: f->legacy->legacy.rows[0].data[0].real += 1.0; break;
        case MUT_GRPH_METHOD_REF_TARGET: {
            // Same closure-preserving retarget for methods: builtin gains the
            // edge; script would drop to weak-only, so transfer its remaining
            // ownership to liveB[DYN_M] first (bool slot replaced safely).
            RValue* keep = IntRValueHashMap_findSlot(&f->liveB->selfVars, DYN_M);
            RValue_free(keep);
            f->script->refCount++;
            *keep = strong_method_value(f->script);
            RValue* s = IntRValueHashMap_findSlot(&f->globalScope->selfVars, 5);
            RValue_free(s); // releases script's global edge (2 -> 1 via keep)
            f->builtinMethod->refCount++;
            *s = strong_method_value(f->builtinMethod);
        } break;
        case MUT_GRPH_METHOD_KIND: {
            // script -> unresolved variant: kind byte + name + pinned codeIndex
            f->script->unresolvedName = "converted_fn";
            f->script->codeIndex = -1;
        } break;
        case MUT_GRPH_METHOD_BUILTIN_NAME: {
            // Rename the canonical builtin identity: rehash the map entry under
            // the new name and point the method at the same stored key.
            ptrdiff_t idx = shgeti(f->vm.builtinMap, builtinNameStorage);
            BuiltinFunc fn = f->vm.builtinMap[idx].value;
            shdel(f->vm.builtinMap, builtinNameStorage);
            builtinNameStorage[0]++;
            shput(f->vm.builtinMap, builtinNameStorage, fn);
            f->builtinMethod->builtinName = builtinNameStorage;
        } break;
        case MUT_GRPH_METHOD_UNRESOLVED_NAME: {
            char* name = (char*) f->unresolvedMethod->unresolvedName;
            name[0]++;
        } break;
        case MUT_GRPH_METHOD_BUILTIN_BOUND: f->builtinMethod->boundInstanceId++; break;
        case MUT_GRPH_METHOD_UNRESOLVED_BOUND: f->unresolvedMethod->boundInstanceId++; break;
        case MUT_INST_OWNER_NULL: vm->currentArrayOwner = nullptr; break;
        case MUT_INST_WINDOW_TITLE_PRESENT: free(r->windowTitle); r->windowTitle = nullptr; break;
        case MUT_INST_DISABLED_KEY: {
            // Rename a disabledObjects key via shdel+shput rehash (in-place
            // key writes break stb hashing). Heap key tracked for teardown.
            ptrdiff_t idx = shgeti(r->disabledObjects, disabledKeyAlphStorage);
            int32_t value = r->disabledObjects[idx].value;
            shdel(r->disabledObjects, disabledKeyAlphStorage);
            char* replacement = strdup("alpi");
            shput(r->disabledObjects, replacement, value);
            f->alloc.detachedDisabledKey = replacement;
        } break;
        case MUT_INPT_STRING_LENGTH: f->keyboard.string[f->keyboard.stringLen] = 'X'; f->keyboard.stringLen++; f->keyboard.string[f->keyboard.stringLen] = '\0'; break;
        case MUT_DSCR_LIST_FREED: r->dsListPool[0].freed = true; break;
        case MUT_DSCR_QUEUE_FREED: r->dsQueuePool[0].freed = true; break;
        case MUT_DSCR_STACK_FREED: r->dsStackPool[0].freed = true; break;
        case MUT_DSCR_PRIORITY_FREED: r->dsPriorityPool[0].freed = true; break;
        case MUT_DSCR_GRID_FREED: r->dsGridPool[1].freed = true; r->dsGridPool[1].width = 0; r->dsGridPool[1].height = 0; break;
        case MUT_DSCR_LIST_COUNT: arrput(r->dsListPool[0].items, RValue_makeReal(9.5)); break;
        case MUT_DSCR_PRIORITY_COUNT: arrput(r->dsPriorityPool[0].items, ((DsPriorityItem){ .depth = 1.0, .item = RValue_makeInt32(30) })); break;
        case MUT_DSCR_MAP_COUNT: {
            char* key = strdup("m-key");
            shput(r->dsMapPool[0], key, RValue_makeReal(32.0));
            f->alloc.addedMapKey = key;
        } break;
        case MUT_DSCR_MAP_KEY: {
            ptrdiff_t idx = shgeti(r->dsMapPool[0], (char*) "a-key");
            char* replacement = strdup(r->dsMapPool[0][idx].key);
            replacement[0]++;
            r->dsMapPool[0][idx].key = replacement;
            f->alloc.detachedMapKey = replacement;
        } break;
        case MUT_DSCR_BUFFER_VALID: r->gmlBufferPool[0].isValid = false; break;
        case MUT_DSCR_BUFFER_SIZE: r->gmlBufferPool[0].size--; break;
        case MUT_DSCR_MP_INUSE: r->mpGridPool[0].inUse = false; break;
        case MUT_FILE_CURRENT_PRESENT: free_ini(r->currentIni); r->currentIni = nullptr; free(r->currentIniPath); r->currentIniPath = nullptr; break;
        case MUT_FILE_CACHED_PRESENT: free_ini(r->cachedIni); r->cachedIni = nullptr; free(r->cachedIniPath); r->cachedIniPath = nullptr; break;
        case MUT_FILE_CURRENT_PATH_PRESENT: free(r->currentIniPath); r->currentIniPath = nullptr; break;
        case MUT_FILE_CACHED_PATH_PRESENT: free(r->cachedIniPath); r->cachedIniPath = nullptr; break;
        case MUT_FILE_CURRENT_SECTION_COUNT: r->currentIni->count--; break;
        case MUT_FILE_CACHED_SECTION_COUNT: r->cachedIni->count--; break;
        case MUT_FILE_CURRENT_KEY_COUNT: r->currentIni->sections[0].count--; break;
        case MUT_FILE_CACHED_KEY_COUNT: r->cachedIni->sections[0].count--; break;
        case MUT_ROOM_SAVED_ROOM_COUNT: r->savedRoomStates[0].initialized = true; break;
        case MUT_ROOM_CURRENT_INDEX: {
            // Switch the current room to room 1. Borrowed tile/tilemap rebinds
            // resolve against the parsed room table: merge room 0's layers with
            // room 1's own layer (its saved-state tile still rebinds to id 99).
            f->mergedLayers[0] = f->layers[0];
            f->mergedLayers[1] = f->layers[1];
            f->mergedLayers[2] = f->savedLayers[0];
            f->rooms[1].layerCount = 3;
            f->rooms[1].layers = f->mergedLayers;
            r->currentRoomIndex = 1;
            r->currentRoom = &f->rooms[1];
        } break;
        case MUT_INST_BASE_DYNAMIC: {
            // baseDynamicVarID = max non-negative donor VARI id + 1. Lower the
            // donor max (1000 -> 500): base becomes 501 and donor_global (1000)
            // joins the dynamic inventory, changing base + dynamicVar bytes.
            f->variStorage[3].varID = 500;
        } break;
        case MUT_DSCR_LIST_SLOTS: { DsList extra = {0}; arrput(extra.items, RValue_makeReal(3.5)); arrput(r->dsListPool, extra); } break;
        case MUT_DSCR_QUEUE_SLOTS: { DsQueue extra = {0}; arrput(extra.items, RValue_makeReal(4.5)); arrput(r->dsQueuePool, extra); } break;
        case MUT_DSCR_STACK_SLOTS: { DsStack extra = {0}; arrput(extra.items, RValue_makeInt32(45)); arrput(r->dsStackPool, extra); } break;
        case MUT_DSCR_PRIORITY_SLOTS: { DsPriority extra = {0}; arrput(extra.items, ((DsPriorityItem){ .depth = 2.0, .item = RValue_makeReal(6.5) })); arrput(r->dsPriorityPool, extra); } break;
        case MUT_DSCR_GRID_SLOTS: {
            DsGrid extra = {0};
            extra.width = 1; extra.height = 1;
            extra.items = (RValue*) calloc(1, sizeof(RValue));
            extra.items[0] = RValue_makeInt32(7);
            arrput(r->dsGridPool, extra);
        } break;
        case MUT_DSCR_MAP_SLOTS: {
            DsMapEntry* extra = nullptr;
            shput(extra, strdup("x-key"), RValue_makeInt32(8));
            arrput(r->dsMapPool, extra);
            arrput(f->extraMapKeys, extra[0].key);
        } break;
        case MUT_DSCR_BUFFER_SLOTS: {
            GmlBuffer extra = {0};
            extra.isValid = true; extra.size = 4; extra.position = 1; extra.usedSize = 2;
            extra.alignment = 1; extra.type = GML_BUFFER_FIXED;
            extra.data = (uint8_t*) malloc(4);
            memcpy(extra.data, "wxyz", 4);
            arrput(r->gmlBufferPool, extra);
        } break;
        case MUT_DSCR_MP_SLOTS: {
            MpGrid extra = {0};
            extra.inUse = true; extra.left = 0.5; extra.top = 0.25;
            extra.hcells = 1; extra.vcells = 2; extra.cellWidth = 2.0; extra.cellHeight = 2.0;
            extra.cells = (uint8_t*) malloc(2);
            extra.cells[0] = 1; extra.cells[1] = 0;
            arrput(r->mpGridPool, extra);
        } break;
        case MUT_GRPH_ARRAY_COUNT: {
            // Add one more strongly-owned modern array reachable from liveC.
            GMLArray* extra = alloc_modern_array(1);
            extra->owner = (void*)(uintptr_t)(OWNER_TOKEN + 4);
            extra->modern.data[0] = RValue_makeReal(9.75);
            put_selfvar(f->liveC, 20, strong_array_value(extra));
            arrput(f->extraArrays, extra);
        } break;
        case MUT_GRPH_METHOD_COUNT: {
            GMLMethod* extra = GMLMethod_create(3, 100103);
            put_selfvar(f->liveC, 21, strong_method_value(extra));
            arrput(f->extraMethods, extra);
        } break;
        case MUT_GRPH_STRUCT_COUNT: {
            // New unpinned struct owned by liveC selfvar (registry-free strong edge).
            Instance* extra = Instance_create(200020, STRUCT_OBJECT_INDEX, 0, 0);
            extra->refCount = 1;
            extra->structRegistryIndex = -1;
            put_selfvar(extra, 41, RValue_makeReal(1.25));
            put_selfvar(f->liveC, 22, strong_struct_value(extra));
            arrput(f->extraStructs, extra);
        } break;
        case MUT_GRPH_INSTANCE_COUNT: {
            Instance* extra = Instance_create(100104, 5, 3.0, 4.0);
            extra->roomIndex = 0;
            arrput(r->instances, extra);
            arrput(f->extraInstances, extra);
        } break;
        case MUT_ROOM_LAYER_DRAWORDER_SWAP: { RuntimeLayer t = r->runtimeLayers[0]; r->runtimeLayers[0] = r->runtimeLayers[1]; r->runtimeLayers[1] = t; } break;
        case MUT_ROOM_LAYER_DYNAMIC: r->runtimeLayers[0].dynamic = !r->runtimeLayers[0].dynamic; break;
        case MUT_ROOM_LAYER_DYNAMIC_NAME: {
            RuntimeLayer* layer = &r->runtimeLayers[0];
            layer->dynamic = true;
            layer->dynamicName = copy_string("dyn_layer_zero");
        } break;
        case MUT_ROOM_SPRITE_NAME_KIND: r->runtimeLayers[0].elements[0].spriteElement->name = nullptr; break;
        case MUT_ROOM_ELEMENT_INSTANCE_DEAD: r->runtimeLayers[0].elements[3].instanceId = 999999; break;
        case MUT_ROOM_TILEMAP_TILESX: f->tilesData.tilesX = 4; f->tilesData.tileData = f->tilePixelsWide; break;
        case MUT_ROOM_TILEMAP_TILESY: f->tilesData.tilesY = 1; break;
        case MUT_ROOM_USER_CAMERA: r->userCameras[0].viewX += 1.0f; break;
        case MUT_ROOM_SURFACE_CAMERA: r->surfaceCamera.viewY += 1.0f; break;
        case MUT_ROOM_GUI_CAMERA: r->guiCamera.viewAngle += 0.5f; break;
        case MUT_ROOM_SAVED_DRAW_BG: r->savedRoomStates[1].drawBackgroundColor = !r->savedRoomStates[1].drawBackgroundColor; break;
        case MUT_ROOM_SAVED_VIEWS_ENABLED: r->savedRoomStates[1].viewsEnabled = !r->savedRoomStates[1].viewsEnabled; break;
        case MUT_ROOM_SAVED_VIEW: r->savedRoomStates[1].views[0].portX++; break;
        case MUT_ROOM_SAVED_BACKGROUND: r->savedRoomStates[1].backgrounds[0].x += 1.0f; break;
        case MUT_ROOM_SAVED_CAMERA: r->savedRoomStates[1].defaultCameras[0].viewX += 1.0f; break;
        case MUT_ROOM_SAVED_TILELAYER: r->savedRoomStates[1].tileLayerMap[0].value.offsetX += 1.0f; break;
        case MUT_ROOM_SAVED_LAYER_DEPTH: r->savedRoomStates[1].runtimeLayers[0].depth++; break;
        default:
            fprintf(stderr, "unwired mutation %d\n", (int) id);
            exit(1);
    }
}
static bool test_baseline_comparator(void) {
    CompletenessFixture f;
    if (!fixture_init(&f)) { fprintf(stderr,"fixture_init failed\n"); return false; }
    SemanticSnapshot* snapshot = capture_fixture(&f);
    bool ok = snapshot != nullptr;
    if (ok) {
        Diff diff;
        ok = compare_live_wire(&f, snapshot, &diff);
        if (!ok) fprintf(stderr,"baseline comparator mismatch at %s\n", diff.path);
    }
    if (ok && snapshot->digsLen < 36) { fprintf(stderr,"malformed DIGS snapshot\n"); ok=false; }
    SemanticSnapshot_free(snapshot);
    fixture_free(&f);
    return ok;
}
// Invariant-locked tamper rows: the capture boundary hard-fails these live
// values (quiescence pendingRoom == -1; fixed invariants audioOutputSuppressed
// == false / observedRandomizeSeeds empty). A byte delta is impossible, so the
// observation IS the named hard-fail: it proves the field is checked at the
// boundary, and the baseline comparator reads it from live state.
static const char* mutation_hard_fail_reason(MutationId id) {
    switch (id) {
        case MUT_INST_PENDING_ROOM: return "pendingRoom == -1";
        case MUT_INST_AUDIO_SUPPRESSED: return "audioOutputSuppressed == false";
        case MUT_INST_OBSERVED_SEEDS: return "observedRandomizeSeeds empty";
        case MUT_ROOM_CAMERA_VIEWX_NONFINITE: return "camera viewX is not finite";
        default: return nullptr;
    }
}
static bool run_one_mutation(MutationId id, const MutationInfo* info) {
    CompletenessFixture f;
    if (!fixture_init(&f)) { fprintf(stderr,"fixture_init failed before %s\n",info->name); return false; }
    SemanticSnapshot* before = capture_fixture(&f);
    if (before == nullptr) { fixture_free(&f); fprintf(stderr,"%s: baseline capture failed\n",info->name); return false; }
    apply_mutation(&f,id);
    CaptureInstancesError afterError;
    SemanticSnapshot* after = capture_fixture_err(&f, &afterError);
    const char* hardFailReason = mutation_hard_fail_reason(id);
    if (after == nullptr) {
        bool ok = hardFailReason != nullptr && strstr(afterError.message, hardFailReason) != nullptr;
        if (!ok) fprintf(stderr,"%s: mutated capture failed (hard-fail or invariant mutation)\n",info->name);
        SemanticSnapshot_free(before); fixture_free(&f);
        return ok;
    }
    if (hardFailReason != nullptr) {
        fprintf(stderr,"%s: expected capture hard-fail (%s) but capture succeeded\n",info->name,hardFailReason);
        SemanticSnapshot_free(before); SemanticSnapshot_free(after); fixture_free(&f);
        return false;
    }
    const uint8_t* bb=nullptr; const uint8_t* ab=nullptr; size_t bl=0, al=0;
    bool ok = chunk_bytes(before,info->target,&bb,&bl) && chunk_bytes(after,info->target,&ab,&al);
    if (ok && bl == al && memcmp(bb,ab,bl)==0) { fprintf(stderr,"%s: target chunk bytes did not change\n",info->name); ok=false; }
    if (ok) {
        Diff diff;
        if (compare_live_wire(&f,before,&diff)) { fprintf(stderr,"%s: comparator failed to observe mutation\n",info->name); ok=false; }
    }
    if (ok) {
        bool digsSame = before->digsLen == after->digsLen && memcmp(before->digsBytes,after->digsBytes,before->digsLen)==0;
        if (info->oracle && digsSame) { fprintf(stderr,"%s: oracle mutation did not change DIGS\n",info->name); ok=false; }
        else if (!info->oracle && !digsSame) { fprintf(stderr,"%s: non-oracle mutation changed DIGS\n",info->name); ok=false; }
    }
    SemanticSnapshot_free(before); SemanticSnapshot_free(after); fixture_free(&f);
    return ok;
}
int main(void) {
    if (!test_baseline_comparator()) return 1;
    for (int i=0;i<(int)MUT_COUNT;i++) {
        MutationInfo info=mutationInfos[i];
        if (!run_one_mutation(info.id,&info)) { fprintf(stderr,"mutation harness failed at %d %s\n",i,info.name); return 1; }
    }
    printf("capture completeness: baseline + %d mutations passed\n",(int)MUT_COUNT);
    return 0;
}
