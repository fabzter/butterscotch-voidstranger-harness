#include "snapshot/graph.h"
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

// Engine-model objects use the logging facade; tests provide the platform sink normally
// supplied by the CLI backend.
void platformLog(const logType type, const char* format, va_list va) {
    (void) type;
    vfprintf(stderr, format, va);
}

// The production graph adapter intentionally links against these two engine entry points,
// while the focused host-test closure intentionally does not link all of data_win.c/vm.c.
// These test doubles implement the same tiny lookup semantics used by the adapter.
bool DataWin_isVersionAtLeast(const DataWin* dw, uint32_t major, uint32_t minor, uint32_t release, uint32_t build) {
    if (dw->detectedFormat.major != major) return dw->detectedFormat.major > major;
    if (dw->detectedFormat.minor != minor) return dw->detectedFormat.minor > minor;
    if (dw->detectedFormat.release != release) return dw->detectedFormat.release > release;
    return dw->detectedFormat.build >= build;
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

static RValue test_unique_impl(VMContext* ctx, RValue* args, int32_t argCount) {
    (void) ctx; (void) args; (void) argCount;
    return RValue_makeInt32(1);
}

static RValue test_alias_impl(VMContext* ctx, RValue* args, int32_t argCount) {
    (void) ctx; (void) args; (void) argCount;
    return RValue_makeInt32(2);
}

static RValue test_mismatch_impl(VMContext* ctx, RValue* args, int32_t argCount) {
    (void) ctx; (void) args; (void) argCount;
    return RValue_makeInt32(3);
}

static RValue test_unknown_impl(VMContext* ctx, RValue* args, int32_t argCount) {
    (void) ctx; (void) args; (void) argCount;
    return RValue_makeInt32(4);
}

static void register_builtin(VMContext* vm, const char* name, BuiltinFunc func) {
    shput(vm->builtinMap, (char*) name, func);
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

static GMLArray* alloc_legacy_array(int32_t rowCount, const int32_t* rowLengths) {
    GMLArray* array = (GMLArray*) calloc(1, sizeof(GMLArray));
    array->type = GML_LEGACY_ARRAY;
    array->refCount = 1;
    array->legacy.rowCount = rowCount;
    array->legacy.rowCapacity = rowCount;
    if (rowCount > 0) array->legacy.rows = (GMLArrayRow*) calloc((size_t) rowCount, sizeof(GMLArrayRow));
    for (int32_t row = 0; row < rowCount; row++) {
        int32_t length = rowLengths[row];
        array->legacy.rows[row].length = length;
        array->legacy.rows[row].capacity = length;
        if (length > 0) {
            array->legacy.rows[row].data = (RValue*) calloc((size_t) length, sizeof(RValue));
            for (int32_t col = 0; col < length; col++) array->legacy.rows[row].data[col] = RValue_makeReal(0);
        }
    }
    return array;
}

static void put_selfvar(Instance* inst, int32_t key, RValue value) {
    RValue* slot = IntRValueHashMap_getOrInsertUndefined(&inst->selfVars, key);
    RValue_free(slot);
    *slot = value;
}

// Test-object teardown is deliberately bulk/two-phase rather than refcount-driven: fixtures
// contain cycles, and cyclic engine objects cannot be safely torn down by ordinary decRef.
static void bulk_free_test_string(RValue* value) {
    if (value->type == RVALUE_STRING && value->ownsReference && value->string != nullptr) {
        free((void*) value->string);
        value->string = nullptr;
        value->ownsReference = false;
    }
}

static void bulk_free_test_array(GMLArray* array) {
    if (array == nullptr) return;
    if (array->type == GML_LEGACY_ARRAY) {
        for (int32_t row = 0; row < array->legacy.rowCount; row++) {
            for (int32_t col = 0; col < array->legacy.rows[row].length; col++) {
                bulk_free_test_string(&array->legacy.rows[row].data[col]);
            }
            free(array->legacy.rows[row].data);
        }
        free(array->legacy.rows);
    } else {
        for (int32_t i = 0; i < array->modern.length; i++) bulk_free_test_string(&array->modern.data[i]);
        free(array->modern.data);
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

typedef struct {
    DataWin dw;
    VMContext vm;
    const char* strgPtrs[2];

    GMLArray* shared;
    GMLArray* cycle;
    GMLArray* legacy;
    GMLMethod* script;
    GMLMethod* uniqueBuiltin;
    GMLMethod* aliasedBuiltin;
    GMLMethod* unresolved;
    Instance* staticParent;
    Instance* staticChild;
    Instance* ordinaryStruct;
    Instance* globalScope;
    Instance* liveInstance;

    VssnapWireRValue rootWeak;
    VssnapWireRValue rootStrong;
    VssnapWireRValue rootLegacy;
    VssnapGraphRef liveRef;
} MasterFixture;

static void master_fixture_free(MasterFixture* fixture) {
    bulk_free_test_array(fixture->shared);
    bulk_free_test_array(fixture->cycle);
    bulk_free_test_array(fixture->legacy);
    free(fixture->script);
    free(fixture->uniqueBuiltin);
    free(fixture->aliasedBuiltin);
    free(fixture->unresolved);
    bulk_free_test_instance(fixture->staticParent);
    bulk_free_test_instance(fixture->staticChild);
    bulk_free_test_instance(fixture->ordinaryStruct);
    bulk_free_test_instance(fixture->globalScope);
    bulk_free_test_instance(fixture->liveInstance);
    if (fixture->vm.builtinMap != nullptr) shfree(fixture->vm.builtinMap);
    memset(fixture, 0, sizeof(*fixture));
}

static void master_fixture_init(MasterFixture* fixture) {
    memset(fixture, 0, sizeof(*fixture));
    fixture->strgPtrs[0] = "donor-alpha";
    fixture->strgPtrs[1] = "donor-beta";
    fixture->dw.strg.count = 2;
    fixture->dw.strg.strings = fixture->strgPtrs;
    fixture->dw.detectedFormat.major = 2;
    fixture->dw.detectedFormat.minor = 3;

    sh_new_strdup(fixture->vm.builtinMap);
    fixture->vm.dataWin = &fixture->dw;
    register_builtin(&fixture->vm, "unique_func", test_unique_impl);
    register_builtin(&fixture->vm, "alias_a", test_alias_impl);
    register_builtin(&fixture->vm, "alias_b", test_alias_impl);
    register_builtin(&fixture->vm, "mismatch_impl", test_mismatch_impl);

    fixture->shared = alloc_modern_array(13);
    fixture->shared->owner = (void*) (uintptr_t) 100100; // BC17 opaque owner token lane
    fixture->cycle = alloc_modern_array(1);
    fixture->legacy = alloc_legacy_array(3, (int32_t[]) {0, 4, 1});

    fixture->shared->modern.data[0] = RValue_makeString(fixture->strgPtrs[0]);
    fixture->shared->modern.data[1] = owned_string_value("owned-shared");
    fixture->shared->modern.data[2] = RValue_makeReal(42.5);
    fixture->shared->modern.data[3] = weak_array_value(fixture->cycle);
    fixture->shared->modern.data[4] = strong_method_value(fixture->script = GMLMethod_create(3, 100005));
    fixture->shared->modern.data[5] = strong_method_value(fixture->uniqueBuiltin = GMLMethod_createBuiltin(test_unique_impl, 100006, "unique_func"));
    fixture->shared->modern.data[6] = RValue_makeReal(-INFINITY);

    fixture->cycle->modern.data[0] = strong_array_value(fixture->cycle);
    fixture->cycle->refCount = 1;

    fixture->aliasedBuiltin = GMLMethod_createBuiltin(test_alias_impl, -1, "alias_a");
    fixture->unresolved = GMLMethod_createUnresolved("missing_func", 100007);
    fixture->legacy->legacy.rows[1].data[0] = strong_array_value(fixture->legacy);
    fixture->legacy->legacy.rows[1].data[1] = weak_array_value(fixture->cycle);
    fixture->legacy->legacy.rows[1].data[2] = strong_method_value(fixture->aliasedBuiltin);
    fixture->legacy->legacy.rows[1].data[3] = strong_method_value(fixture->unresolved);
    fixture->legacy->legacy.rows[2].data[0] = owned_string_value("legacy-tail");
    fixture->legacy->refCount = 2; // rootStrong ownership plus the cross-row strong self-edge

    fixture->staticParent = Instance_create(200001, STRUCT_OBJECT_INDEX, 0, 0);
    fixture->staticParent->pinned = true;
    fixture->staticParent->constructorCodeIndex = 41;
    fixture->staticParent->refCount = 1;
    put_selfvar(fixture->staticParent, 100, RValue_makeString(fixture->strgPtrs[1]));

    fixture->staticChild = Instance_create(200002, STRUCT_OBJECT_INDEX, 0, 0);
    fixture->staticChild->pinned = true;
    fixture->staticChild->constructorCodeIndex = 42;
    fixture->staticChild->staticParent = fixture->staticParent;
    fixture->staticChild->refCount = 1;
    // A struct-valued static selfVar exercises the two-pass static-shell restore path.
    put_selfvar(fixture->staticChild, 101, strong_struct_value(fixture->staticParent));
    put_selfvar(fixture->staticChild, 102, owned_string_value("static-child-owned"));

    fixture->ordinaryStruct = Instance_create(200004, STRUCT_OBJECT_INDEX, 0, 0);
    fixture->ordinaryStruct->refCount = 2; // one serialized strong RValue edge + one structInstances registry ref
    put_selfvar(fixture->ordinaryStruct, 201, owned_string_value("ordinary-struct-owned"));
    fixture->shared->modern.data[7] = strong_struct_value(fixture->ordinaryStruct);
    fixture->shared->modern.data[8] = RValue_makeInt64(INT64_C(-9223372036854775807));
    fixture->shared->modern.data[9] = RValue_makeBool(true);
    fixture->shared->modern.data[10] = RValue_makeAssetRef(55, ASSET_TYPE_SPRITE);
    fixture->shared->modern.data[11] = RValue_makeUndefined();
    fixture->shared->modern.data[12] = RValue_makeInt32(-123456);

    fixture->globalScope = Instance_create(200003, STRUCT_OBJECT_INDEX, 0, 0);
    fixture->globalScope->refCount = 0;
    put_selfvar(fixture->globalScope, 1, RValue_makeInt32(77));

    fixture->liveInstance = Instance_create(100100, 5, 10.0f, 20.0f);
    fixture->liveInstance->roomIndex = 2;
    fixture->liveInstance->persistent = true;
    fixture->liveInstance->solid = true;
    fixture->liveInstance->active = false;
    fixture->liveInstance->destroyed = false;
    fixture->liveInstance->visible = false;
    fixture->liveInstance->createEventFired = true;
    fixture->liveInstance->outsideRoom = true;
    fixture->liveInstance->mouseOver = true;
    fixture->liveInstance->cleanupEventFired = true;
    fixture->liveInstance->maskIndex = 9;
    arrput(fixture->liveInstance->collisionCells, 1234); // intentionally non-null: derived data must not block encode
    fixture->liveInstance->lastCollisionQueryId = 999;
    fixture->liveInstance->spatialGridDirty = true;
    fixture->liveInstance->spriteIndex = 17;
    fixture->liveInstance->imageSpeed = 0.25f;
    fixture->liveInstance->imageIndex = 3.5f;
    fixture->liveInstance->imageXscale = -1.25f;
    fixture->liveInstance->imageYscale = 2.5f;
    fixture->liveInstance->imageAlpha = 0.75f;
    fixture->liveInstance->imageAngle = 123.25;
    fixture->liveInstance->imageBlend = 0x80aabbcc;
    fixture->liveInstance->depth = -44;
    fixture->liveInstance->layer = 88;
    fixture->liveInstance->speed = 6.5f;
    fixture->liveInstance->direction = 123.0f;
    fixture->liveInstance->hspeed = 4.5f;
    fixture->liveInstance->vspeed = -3.5f;
    fixture->liveInstance->friction = 0.125f;
    fixture->liveInstance->gravity = 0.5f;
    fixture->liveInstance->gravityDirection = 271.0f;
    for (int i = 0; i < 5; i++) fixture->liveInstance->physicsContact[i] = 10.0f + i;
    fixture->liveInstance->pathIndex = 6;
    fixture->liveInstance->pathPosition = 0.25f;
    fixture->liveInstance->pathPositionPrevious = 0.125f;
    fixture->liveInstance->pathSpeed = 2.25f;
    fixture->liveInstance->pathScale = -1.0f;
    fixture->liveInstance->pathOrientation = 45.0f;
    fixture->liveInstance->pathEndAction = 3;
    fixture->liveInstance->pathXStart = 9.5f;
    fixture->liveInstance->pathYStart = -8.5f;
    for (int i = 0; i < GML_ALARM_COUNT; i++) fixture->liveInstance->alarm[i] = -1;
    fixture->liveInstance->alarm[0] = 5;
    fixture->liveInstance->alarm[3] = 2;
    fixture->liveInstance->activeAlarmMask = (uint16_t) ((1u << 0) | (1u << 3));
    fixture->liveInstance->timelineIndex = 11;
    fixture->liveInstance->timelinePosition = 3.75f;
    fixture->liveInstance->timelineSpeed = 1.5f;
    fixture->liveInstance->timelineLoop = true;
    fixture->liveInstance->timelineRunning = false;
    put_selfvar(fixture->liveInstance, 10, weak_array_value(fixture->shared));
    put_selfvar(fixture->liveInstance, 11, strong_struct_value(fixture->staticChild));
    put_selfvar(fixture->liveInstance, 12, owned_string_value("instance-owned"));
    put_selfvar(fixture->liveInstance, 13, RValue_makeInstanceRef(100100));
}

static bool master_encode(MasterFixture* fixture, uint8_t** outBytes, size_t* outLen,
                          VssnapWireRValue outRoots[3], VssnapGraphRef* outLiveRef) {
    GraphEncoder* enc = GraphEncoder_create(&fixture->vm, &fixture->dw);
    CHECK(enc != nullptr, "encoder create failed");
    RValue rootWeak = weak_array_value(fixture->shared);
    RValue rootStrong = strong_array_value(fixture->shared);
    RValue rootLegacy = strong_array_value(fixture->legacy);
    bool ok = GraphEncoder_encodeRValue(enc, &rootWeak, &outRoots[0]) &&
        GraphEncoder_encodeRValue(enc, &rootStrong, &outRoots[1]) &&
        GraphEncoder_encodeRValue(enc, &rootLegacy, &outRoots[2]) &&
        GraphEncoder_encodeInstanceRef(enc, fixture->liveInstance, outLiveRef) &&
        GraphEncoder_noteStructRegistryEntry(enc, fixture->staticParent) &&
        GraphEncoder_noteStructRegistryEntry(enc, fixture->staticChild) &&
        GraphEncoder_noteStructRegistryEntry(enc, fixture->ordinaryStruct) &&
        GraphEncoder_noteStaticStruct(enc, 41, fixture->staticParent) &&
        GraphEncoder_noteStaticStruct(enc, 42, fixture->staticChild) &&
        GraphEncoder_noteGlobalScopeInstance(enc, fixture->globalScope) &&
        GraphEncoder_buildGRPH(enc, outBytes, outLen);
    if (!ok) fprintf(stderr, "master encode failed: %s\n", GraphEncoder_error(enc));
    GraphEncoder_free(enc);
    return ok;
}

static bool same_bits_float(float a, float b) {
    uint32_t x, y;
    memcpy(&x, &a, sizeof(x));
    memcpy(&y, &b, sizeof(y));
    return x == y;
}

static bool same_bits_real(GMLReal a, GMLReal b) {
    uint64_t x = 0, y = 0;
    size_t n = sizeof(GMLReal) < sizeof(uint64_t) ? sizeof(GMLReal) : sizeof(uint64_t);
    memcpy(&x, &a, n);
    memcpy(&y, &b, n);
    return x == y;
}

static bool check_live_instance_fields(Instance* a, Instance* b) {
    CHECK(a != nullptr && b != nullptr, "missing live instances");
    CHECK(a->instanceId == b->instanceId, "instanceId mismatch");
    CHECK(a->objectIndex == b->objectIndex, "objectIndex mismatch");
    CHECK(a->roomIndex == b->roomIndex, "roomIndex mismatch");
    CHECK(a->persistent == b->persistent && a->solid == b->solid && a->active == b->active &&
        a->destroyed == b->destroyed && a->visible == b->visible && a->createEventFired == b->createEventFired &&
        a->outsideRoom == b->outsideRoom && a->mouseOver == b->mouseOver && a->cleanupEventFired == b->cleanupEventFired,
        "instance bool fields mismatch");
    CHECK(a->activeAlarmMask == b->activeAlarmMask, "activeAlarmMask mismatch");
    CHECK(a->maskIndex == b->maskIndex && a->spriteIndex == b->spriteIndex, "mask/sprite mismatch");
    CHECK(same_bits_float(a->x, b->x) && same_bits_float(a->y, b->y) &&
        same_bits_float(a->xprevious, b->xprevious) && same_bits_float(a->yprevious, b->yprevious) &&
        same_bits_float(a->xstart, b->xstart) && same_bits_float(a->ystart, b->ystart), "coordinate mismatch");
    CHECK(same_bits_float(a->imageSpeed, b->imageSpeed) && same_bits_float(a->imageIndex, b->imageIndex) &&
        same_bits_float(a->imageXscale, b->imageXscale) && same_bits_float(a->imageYscale, b->imageYscale) &&
        same_bits_float(a->imageAlpha, b->imageAlpha) && same_bits_real(a->imageAngle, b->imageAngle),
        "image fields mismatch");
    CHECK(a->imageBlend == b->imageBlend && a->depth == b->depth && a->layer == b->layer, "blend/depth/layer mismatch");
    CHECK(same_bits_float(a->speed, b->speed) && same_bits_float(a->direction, b->direction) &&
        same_bits_float(a->hspeed, b->hspeed) && same_bits_float(a->vspeed, b->vspeed) &&
        same_bits_float(a->friction, b->friction) && same_bits_float(a->gravity, b->gravity) &&
        same_bits_float(a->gravityDirection, b->gravityDirection), "motion mismatch");
    for (int i = 0; i < 5; i++) CHECK(same_bits_float(a->physicsContact[i], b->physicsContact[i]), "physicsContact mismatch");
    CHECK(a->pathIndex == b->pathIndex && same_bits_float(a->pathPosition, b->pathPosition) &&
        same_bits_float(a->pathPositionPrevious, b->pathPositionPrevious) && same_bits_float(a->pathSpeed, b->pathSpeed) &&
        same_bits_float(a->pathScale, b->pathScale) && same_bits_float(a->pathOrientation, b->pathOrientation) &&
        a->pathEndAction == b->pathEndAction && same_bits_float(a->pathXStart, b->pathXStart) &&
        same_bits_float(a->pathYStart, b->pathYStart), "path mismatch");
    for (int i = 0; i < GML_ALARM_COUNT; i++) CHECK(a->alarm[i] == b->alarm[i], "alarm mismatch");
    CHECK(a->timelineIndex == b->timelineIndex && same_bits_float(a->timelinePosition, b->timelinePosition) &&
        same_bits_float(a->timelineSpeed, b->timelineSpeed) && a->timelineLoop == b->timelineLoop &&
        a->timelineRunning == b->timelineRunning, "timeline mismatch");
    return true;
}

static bool find_struct_id_by_instance_id(VssnapGrph* grph, uint32_t instanceId, uint32_t* outId) {
    for (uint32_t i = 0; i < grph->structCount; i++) {
        if (grph->structs[i].instanceId == instanceId) {
            *outId = i;
            return true;
        }
    }
    return false;
}

static bool test_master_roundtrip(void) {
    MasterFixture fixture;
    master_fixture_init(&fixture);
    uint8_t* bytes = nullptr;
    size_t len = 0;
    VssnapWireRValue roots[3] = {0};
    VssnapGraphRef liveRef = {0};
    bool ok = master_encode(&fixture, &bytes, &len, roots, &liveRef);
    CHECK(ok && bytes != nullptr && len != 0, "master encode failed");

    GraphDecoder* dec = GraphDecoder_create(&fixture.vm, &fixture.dw);
    CHECK(dec != nullptr, "decoder create failed");
    ok = GraphDecoder_loadGRPH(dec, bytes, len);
    CHECK(ok, "master decode load failed: %s", GraphDecoder_error(dec));

    RValue decodedRoots[3];
    for (int i = 0; i < 3; i++) {
        ok = GraphDecoder_decodeRValue(dec, &roots[i], &decodedRoots[i]);
        CHECK(ok, "decode root %d failed: %s", i, GraphDecoder_error(dec));
    }

    VssnapGrph* wireView = nullptr;
    CHECK(vssnap_grph_decode_wire(bytes, len, &wireView), "wire view decode failed");
    uint32_t parentId = 0, childId = 0, ordinaryId = 0, globalId = 0;
    CHECK(find_struct_id_by_instance_id(wireView, fixture.staticParent->instanceId, &parentId), "parent graph id missing");
    CHECK(find_struct_id_by_instance_id(wireView, fixture.staticChild->instanceId, &childId), "child graph id missing");
    CHECK(find_struct_id_by_instance_id(wireView, fixture.ordinaryStruct->instanceId, &ordinaryId), "ordinary graph id missing");
    CHECK(find_struct_id_by_instance_id(wireView, fixture.globalScope->instanceId, &globalId), "global graph id missing");
    vssnap_grph_free(wireView);
    CHECK(GraphDecoder_noteStructRegistryEntry(dec, parentId), "parent registry note failed");
    CHECK(GraphDecoder_noteStructRegistryEntry(dec, childId), "child registry note failed");
    CHECK(GraphDecoder_noteStructRegistryEntry(dec, ordinaryId), "ordinary registry note failed");
    CHECK(GraphDecoder_noteStaticStruct(dec, 41, parentId), "parent static note failed");
    CHECK(GraphDecoder_noteStaticStruct(dec, 42, childId), "child static note failed");
    CHECK(GraphDecoder_noteGlobalScopeInstance(dec, globalId), "global note failed");
    CHECK(GraphDecoder_finish(dec), "decoder finish failed: %s", GraphDecoder_error(dec));

    CHECK(decodedRoots[0].type == RVALUE_ARRAY && decodedRoots[1].type == RVALUE_ARRAY && decodedRoots[2].type == RVALUE_ARRAY,
        "decoded root types wrong");
    GMLArray* shared = decodedRoots[1].array;
    CHECK(decodedRoots[0].array == shared, "synthetic multi-root weak/strong intern identity broken");
    CHECK(decodedRoots[0].ownsReference == 0 && decodedRoots[1].ownsReference == 1, "root ownership flags wrong");
    CHECK(shared->modern.data[3].array == decodedRoots[2].array->legacy.rows[1].data[1].array,
        "nested weak cycle array identity broken");
    CHECK(decodedRoots[2].array->legacy.rows[1].data[0].array == decodedRoots[2].array,
        "legacy cross-row self-cycle identity broken");

    shared->modern.data[2].real = 99.25;
    CHECK(decodedRoots[0].array->modern.data[2].real == 99.25,
        "mutating through one reference is not visible through the other");
    shared->modern.data[2].real = 42.5; // restore canonical payload before byte-equality re-encode
    uint64_t realBits = 0;
    memcpy(&realBits, &shared->modern.data[6].real, sizeof(double));
    double expectedNegInf = -INFINITY;
    uint64_t expectedBits = 0;
    memcpy(&expectedBits, &expectedNegInf, sizeof(double));
    CHECK(realBits == expectedBits, "non-finite REAL bits did not round-trip");

    CHECK(shared->modern.data[0].string == fixture.strgPtrs[0] && !shared->modern.data[0].ownsReference,
        "donor STRG weak string did not remain a borrowed STRG pointer");
    CHECK(shared->modern.data[1].ownsReference && strcmp(shared->modern.data[1].string, "owned-shared") == 0,
        "owned string content/ownership mismatch");
    CHECK((uintptr_t) shared->owner == (uintptr_t) 100100, "modern array owner token mismatch");
    CHECK(shared->modern.data[8].type == RVALUE_INT64 && shared->modern.data[8].int64 == INT64_C(-9223372036854775807),
        "INT64 scalar mismatch");
    CHECK(shared->modern.data[9].type == RVALUE_BOOL && shared->modern.data[9].int32 == 1,
        "BOOL scalar mismatch");
    CHECK(shared->modern.data[10].type == RVALUE_ASSETREF && shared->modern.data[10].assetRefType == ASSET_TYPE_SPRITE &&
        shared->modern.data[10].int32 == 55, "ASSETREF scalar mismatch");
    CHECK(shared->modern.data[11].type == RVALUE_UNDEFINED, "UNDEFINED scalar mismatch");
    CHECK(shared->modern.data[12].type == RVALUE_INT32 && shared->modern.data[12].assetRefType == 0 &&
        shared->modern.data[12].int32 == -123456, "plain INT32 scalar mismatch");

    GMLMethod* script = shared->modern.data[4].method;
    GMLMethod* uniqueBuiltin = shared->modern.data[5].method;
    GMLMethod* alias = decodedRoots[2].array->legacy.rows[1].data[2].method;
    GMLMethod* unresolved = decodedRoots[2].array->legacy.rows[1].data[3].method;
    CHECK(script->codeIndex == 3 && script->boundInstanceId == 100005 && script->refCount == 1,
        "script method mismatch/refcount wrong");
    CHECK(uniqueBuiltin->builtin == test_unique_impl && strcmp(uniqueBuiltin->builtinName, "unique_func") == 0 &&
        uniqueBuiltin->refCount == 1, "unique builtin mismatch");
    CHECK(alias->builtin == test_alias_impl && strcmp(alias->builtinName, "alias_a") == 0 && alias->refCount == 1,
        "aliased-with-name builtin did not round-trip");
    CHECK(unresolved->builtin == nullptr && unresolved->unresolvedName != nullptr &&
        strcmp(unresolved->unresolvedName, "missing_func") == 0 && unresolved->refCount == 1,
        "unresolved method mismatch");

    Instance* decodedParent = GraphDecoder_getStruct(dec, parentId);
    Instance* decodedChild = GraphDecoder_getStruct(dec, childId);
    Instance* decodedOrdinary = GraphDecoder_getStruct(dec, ordinaryId);
    Instance* decodedGlobal = GraphDecoder_getStruct(dec, globalId);
    CHECK(decodedParent != nullptr && decodedChild != nullptr && decodedOrdinary != nullptr && decodedGlobal != nullptr, "struct getters failed");
    CHECK(decodedChild->staticParent == decodedParent, "staticParent chain identity broken");
    RValue parentFromStaticVar = Instance_getSelfVar(decodedChild, 101);
    CHECK(parentFromStaticVar.type == RVALUE_STRUCT && parentFromStaticVar.structInst == decodedParent,
        "struct-valued static selfVar did not resolve to the same shell");
    CHECK(decodedParent->pinned && decodedChild->pinned && decodedParent->refCount == 1 && decodedChild->refCount == 1,
        "pinned static registry refcounts wrong");
    CHECK(decodedOrdinary->refCount == 2, "ordinary non-pinned struct strong+registry refcount reconstruction wrong");
    CHECK(decodedGlobal->refCount == 0, "globalScope refcount should be zero/non-registry");
    CHECK(decodedParent->constructorCodeIndex == 41 && decodedChild->constructorCodeIndex == 42,
        "constructorCodeIndex mismatch");

    Instance* live = GraphDecoder_getInstance(dec, liveRef.id);
    CHECK(check_live_instance_fields(fixture.liveInstance, live), "live instance field roundtrip mismatch");
    CHECK(live->collisionCells == nullptr && live->lastCollisionQueryId == 0 && !live->spatialGridDirty,
        "derived collision fields were not stripped/rebuilt");
    RValue liveShared = Instance_getSelfVar(live, 10);
    CHECK(liveShared.type == RVALUE_ARRAY && liveShared.array == shared, "live instance selfVar array identity mismatch");
    RValue liveInstanceRef = Instance_getSelfVar(live, 13);
    CHECK(liveInstanceRef.type == RVALUE_INT32 && liveInstanceRef.assetRefType == ASSET_TYPE_INSTANCE &&
        liveInstanceRef.int32 == 100100, "INT32+ASSET_TYPE_INSTANCE mismatch");

    CHECK(shared->refCount == 1 && decodedRoots[2].array->refCount == 2 &&
        shared->modern.data[3].array->refCount == 1, "array global refcount reconstruction wrong");

    uint8_t* bytes2 = nullptr;
    size_t len2 = 0;
    GraphEncoder* reenc = GraphEncoder_create(&fixture.vm, &fixture.dw);
    VssnapWireRValue ignoredRoots[3];
    VssnapGraphRef ignoredLive;
    bool reok = GraphEncoder_encodeRValue(reenc, &decodedRoots[0], &ignoredRoots[0]) &&
        GraphEncoder_encodeRValue(reenc, &decodedRoots[1], &ignoredRoots[1]) &&
        GraphEncoder_encodeRValue(reenc, &decodedRoots[2], &ignoredRoots[2]) &&
        GraphEncoder_encodeInstanceRef(reenc, live, &ignoredLive) &&
        GraphEncoder_noteStructRegistryEntry(reenc, decodedParent) &&
        GraphEncoder_noteStructRegistryEntry(reenc, decodedChild) &&
        GraphEncoder_noteStructRegistryEntry(reenc, decodedOrdinary) &&
        GraphEncoder_noteStaticStruct(reenc, 41, decodedParent) &&
        GraphEncoder_noteStaticStruct(reenc, 42, decodedChild) &&
        GraphEncoder_noteGlobalScopeInstance(reenc, decodedGlobal) &&
        GraphEncoder_buildGRPH(reenc, &bytes2, &len2);
    if (!reok) fprintf(stderr, "re-encode failed: %s\n", GraphEncoder_error(reenc));
    CHECK(reok, "re-encode of decoded graph failed");
    CHECK(len2 == len && memcmp(bytes, bytes2, len) == 0, "re-encode byte equality failed");
    free(bytes2);
    GraphEncoder_free(reenc);

    GraphDecoder_free(dec);
    free(bytes);
    master_fixture_free(&fixture);
    return true;
}

static bool test_r5_non_strg_weak_string_promoted(void) {
    DataWin dw = {0};
    VMContext vm = {0};
    vm.dataWin = &dw;
    GMLArray* array = alloc_modern_array(2);
    array->modern.data[0] = RValue_makeString("borrowed-non-strg");
    array->modern.data[1] = weak_array_value(nullptr);
    array->refCount = 1;
    RValue root = strong_array_value(array);

    GraphEncoder* enc = GraphEncoder_create(&vm, &dw);
    VssnapWireRValue wireRoot;
    uint8_t* bytes = nullptr;
    size_t len = 0;
    bool ok = GraphEncoder_encodeRValue(enc, &root, &wireRoot) && GraphEncoder_buildGRPH(enc, &bytes, &len);
    CHECK(ok, "R5 encode failed: %s", GraphEncoder_error(enc));
    GraphEncoder_free(enc);

    GraphDecoder* dec = GraphDecoder_create(&vm, &dw);
    CHECK(GraphDecoder_loadGRPH(dec, bytes, len), "R5 load failed: %s", GraphDecoder_error(dec));
    RValue decodedRoot;
    CHECK(GraphDecoder_decodeRValue(dec, &wireRoot, &decodedRoot), "R5 root decode failed");
    CHECK(GraphDecoder_finish(dec), "R5 finish failed: %s", GraphDecoder_error(dec));
    RValue cell = decodedRoot.array->modern.data[0];
    CHECK(cell.type == RVALUE_STRING && cell.ownsReference && strcmp(cell.string, "borrowed-non-strg") == 0,
        "R5 non-STRG weak string was not promoted to an owned copy");
    RValue nullCell = decodedRoot.array->modern.data[1];
    CHECK(nullCell.type == RVALUE_ARRAY && nullCell.array == nullptr && !nullCell.ownsReference,
        "weak typed-null array reference did not round-trip");
    GraphDecoder_free(dec);
    free(bytes);
    bulk_free_test_array(array);
    return true;
}

static bool test_builtin_negative_cases(void) {
    DataWin dw = {0};
    VMContext vm = {0};
    vm.dataWin = &dw;
    sh_new_strdup(vm.builtinMap);
    register_builtin(&vm, "unique_func", test_unique_impl);
    register_builtin(&vm, "alias_a", test_alias_impl);
    register_builtin(&vm, "alias_b", test_alias_impl);
    register_builtin(&vm, "mismatch_impl", test_mismatch_impl);

    struct {
        const char* label;
        BuiltinFunc pointer;
        const char* name;
    } cases[] = {
        {"un-named aliased", test_alias_impl, nullptr},
        {"unknown pointer", test_unknown_impl, nullptr},
        {"name absent", test_unique_impl, "not_registered"},
        {"name/pointer mismatch", test_unique_impl, "mismatch_impl"},
    };
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        GMLMethod* method = GMLMethod_createBuiltin(cases[i].pointer, -1, cases[i].name);
        RValue root = strong_method_value(method);
        GraphEncoder* enc = GraphEncoder_create(&vm, &dw);
        VssnapWireRValue wire;
        bool ok = GraphEncoder_encodeRValue(enc, &root, &wire);
        CHECK(!ok && GraphEncoder_errorCode(enc) == GRAPH_ERROR_BUILTIN_IDENTITY,
            "%s builtin unexpectedly encoded (code=%d)", cases[i].label, GraphEncoder_errorCode(enc));
        GraphEncoder_free(enc);
        free(method);
    }
    shfree(vm.builtinMap);
    return true;
}

static bool test_refcount_encode_negatives(void) {
    DataWin dw = {0};
    VMContext vm = {0};
    vm.dataWin = &dw;

    GMLArray* mismatch = alloc_modern_array(0);
    mismatch->refCount = 2;
    RValue strong = strong_array_value(mismatch);
    GraphEncoder* enc = GraphEncoder_create(&vm, &dw);
    VssnapWireRValue wire;
    uint8_t* bytes = nullptr;
    size_t len = 0;
    bool ok = GraphEncoder_encodeRValue(enc, &strong, &wire) && GraphEncoder_buildGRPH(enc, &bytes, &len);
    CHECK(!ok && GraphEncoder_errorCode(enc) == GRAPH_ERROR_REFCOUNT_MISMATCH,
        "refcount mismatch did not hard-fail encode (code=%d)", GraphEncoder_errorCode(enc));
    GraphEncoder_free(enc);
    bulk_free_test_array(mismatch);

    GMLArray* weakOnly = alloc_modern_array(0);
    weakOnly->refCount = 0;
    RValue weak = weak_array_value(weakOnly);
    enc = GraphEncoder_create(&vm, &dw);
    ok = GraphEncoder_encodeRValue(enc, &weak, &wire) && GraphEncoder_buildGRPH(enc, &bytes, &len);
    CHECK(!ok && GraphEncoder_errorCode(enc) == GRAPH_ERROR_WEAK_ONLY_CLOSURE,
        "weak-only encode did not hard-fail (code=%d)", GraphEncoder_errorCode(enc));
    GraphEncoder_free(enc);
    bulk_free_test_array(weakOnly);
    return true;
}

static bool test_graph_walker_census(void) {
    GMLArray* cycle = alloc_modern_array(1);
    cycle->modern.data[0] = weak_array_value(cycle);
    RValue root = weak_array_value(cycle);
    GraphObjectCensus census;
    CHECK(GraphWalker_censusRValue(&root, &census), "graph walker census failed");
    CHECK(census.arrayCount == 1 && census.arrays[0] == cycle, "pure array cycle missing from census");
    CHECK(census.methodCount == 0 && census.structCount == 0 && census.instanceCount == 0, "unexpected census objects");
    GraphObjectCensus_free(&census);
    bulk_free_test_array(cycle);
    return true;
}

static bool test_field_tamper(void) {
    DataWin dw = {0};
    VMContext vm = {0};
    vm.dataWin = &dw;

    // Instance scalar tamper changes bytes.
    Instance* inst = Instance_create(100200, 3, 1.0f, 2.0f);
    uint8_t* a = nullptr; size_t alen = 0;
    GraphEncoder* enc = GraphEncoder_create(&vm, &dw);
    VssnapGraphRef ref;
    CHECK(GraphEncoder_encodeInstanceRef(enc, inst, &ref) && GraphEncoder_buildGRPH(enc, &a, &alen),
        "instance baseline encode failed: %s", GraphEncoder_error(enc));
    GraphEncoder_free(enc);
    inst->x = 1.5f;
    uint8_t* b = nullptr; size_t blen = 0;
    enc = GraphEncoder_create(&vm, &dw);
    CHECK(GraphEncoder_encodeInstanceRef(enc, inst, &ref) && GraphEncoder_buildGRPH(enc, &b, &blen),
        "instance tamper encode failed: %s", GraphEncoder_error(enc));
    GraphEncoder_free(enc);
    CHECK(alen != blen || memcmp(a, b, alen) != 0, "Instance x tamper did not change GRPH bytes");
    free(a); free(b);
    bulk_free_test_instance(inst);

    // Array cell tamper changes bytes.
    GMLArray* array = alloc_modern_array(1);
    array->modern.data[0] = RValue_makeReal(1.0);
    RValue root = strong_array_value(array);
    VssnapWireRValue wire;
    enc = GraphEncoder_create(&vm, &dw);
    CHECK(GraphEncoder_encodeRValue(enc, &root, &wire) && GraphEncoder_buildGRPH(enc, &a, &alen),
        "array baseline encode failed: %s", GraphEncoder_error(enc));
    GraphEncoder_free(enc);
    array->modern.data[0].real = 2.0;
    enc = GraphEncoder_create(&vm, &dw);
    CHECK(GraphEncoder_encodeRValue(enc, &root, &wire) && GraphEncoder_buildGRPH(enc, &b, &blen),
        "array tamper encode failed: %s", GraphEncoder_error(enc));
    GraphEncoder_free(enc);
    CHECK(alen != blen || memcmp(a, b, alen) != 0, "GMLArray cell tamper did not change GRPH bytes");
    free(a); free(b);
    bulk_free_test_array(array);

    // Method field tamper changes bytes.
    GMLMethod* method = GMLMethod_create(7, 100001);
    RValue methodRoot = strong_method_value(method);
    enc = GraphEncoder_create(&vm, &dw);
    CHECK(GraphEncoder_encodeRValue(enc, &methodRoot, &wire) && GraphEncoder_buildGRPH(enc, &a, &alen),
        "method baseline encode failed: %s", GraphEncoder_error(enc));
    GraphEncoder_free(enc);
    method->boundInstanceId = 100002;
    enc = GraphEncoder_create(&vm, &dw);
    CHECK(GraphEncoder_encodeRValue(enc, &methodRoot, &wire) && GraphEncoder_buildGRPH(enc, &b, &blen),
        "method tamper encode failed: %s", GraphEncoder_error(enc));
    GraphEncoder_free(enc);
    CHECK(alen != blen || memcmp(a, b, alen) != 0, "GMLMethod boundInstanceId tamper did not change GRPH bytes");
    free(a); free(b);
    free(method);
    return true;
}

static void write_manual_header(VssnapWireWriter* writer, uint32_t strings, uint32_t arrays, uint32_t methods,
                                uint32_t structs, uint32_t instances) {
    vssnap_wire_write_u32(writer, strings);
    vssnap_wire_write_u32(writer, arrays);
    vssnap_wire_write_u32(writer, methods);
    vssnap_wire_write_u32(writer, structs);
    vssnap_wire_write_u32(writer, instances);
    vssnap_wire_write_u32(writer, 0);
}

static void write_manual_array_header(VssnapWireWriter* writer, uint8_t type, uint8_t ownerKind, uint64_t ownerToken,
                                      uint32_t rowCount) {
    vssnap_wire_write_u8(writer, type);
    vssnap_wire_write_u8(writer, ownerKind);
    vssnap_wire_write_u64(writer, ownerToken);
    vssnap_wire_write_u32(writer, rowCount);
}

static void write_manual_valid_array_cell(VssnapWireWriter* writer, uint8_t type, uint8_t owns, uint8_t refKind, uint32_t refId) {
    VssnapWireRValue value;
    memset(&value, 0, sizeof(value));
    value.type = type;
    value.ownsReference = owns;
    value.gmlStackType = GML_TYPE_VARIABLE;
    value.stringIndex = VSSNAP_GRAPH_STRING_INDEX_NULL;
    value.objectRef.kind = refKind;
    value.objectRef.id = refId;
    vssnap_wire_write_rvalue(writer, &value);
}

static void write_manual_raw_bool(VssnapWireWriter* writer, int32_t payload) {
    vssnap_wire_write_u8(writer, RVALUE_BOOL);
    vssnap_wire_write_u8(writer, 0);
    vssnap_wire_write_u8(writer, GML_TYPE_BOOL);
    vssnap_wire_write_u8(writer, 0);
    vssnap_wire_write_u32(writer, (uint32_t) payload);
}

static uint8_t* manual_writer_finish(VssnapWireWriter* writer, size_t* outLen) {
    if (writer->error) {
        vssnap_wire_writer_free(writer);
        return nullptr;
    }
    uint8_t* bytes = writer->bytes;
    *outLen = writer->len;
    return bytes;
}

static bool expect_decode_load_fail(DataWin* dw, VMContext* vm, const uint8_t* bytes, size_t len,
                                    GraphErrorCode expectedCode, const char* label) {
    GraphDecoder* dec = GraphDecoder_create(vm, dw);
    bool ok = GraphDecoder_loadGRPH(dec, bytes, len);
    bool pass = !ok && (expectedCode == GRAPH_ERROR_NONE || GraphDecoder_errorCode(dec) == expectedCode);
    if (!pass) fprintf(stderr, "%s: load ok=%d code=%d error=%s\n", label, ok, GraphDecoder_errorCode(dec), GraphDecoder_error(dec));
    GraphDecoder_free(dec);
    return pass;
}

static bool test_decode_negatives(void) {
    DataWin dw = {0};
    VMContext vm = {0};
    vm.dataWin = &dw;

    // Dangling graph id.
    VssnapWireWriter w;
    vssnap_wire_writer_init(&w);
    write_manual_header(&w, 0, 1, 0, 0, 0);
    write_manual_array_header(&w, VSSNAP_WIRE_ARRAY_MODERN, VSSNAP_WIRE_ARRAY_OWNER_NULL, 0, 1);
    vssnap_wire_write_u32(&w, 1);
    write_manual_valid_array_cell(&w, RVALUE_ARRAY, 0, VSSNAP_GRAPH_REF_ARRAY, 99);
    size_t len = 0;
    uint8_t* bytes = manual_writer_finish(&w, &len);
    CHECK(bytes != nullptr, "dangling manual write failed");
    CHECK(expect_decode_load_fail(&dw, &vm, bytes, len, GRAPH_ERROR_MALFORMED_GRPH, "dangling graph id"), "dangling graph id accepted");
    free(bytes);

    // Bad RValue flag combo: owned scalar INT32.
    vssnap_wire_writer_init(&w);
    write_manual_header(&w, 0, 1, 0, 0, 0);
    write_manual_array_header(&w, VSSNAP_WIRE_ARRAY_MODERN, VSSNAP_WIRE_ARRAY_OWNER_NULL, 0, 1);
    vssnap_wire_write_u32(&w, 1);
    vssnap_wire_write_u8(&w, RVALUE_INT32);
    vssnap_wire_write_u8(&w, 1);
    vssnap_wire_write_u8(&w, GML_TYPE_INT32);
    vssnap_wire_write_u8(&w, 0);
    vssnap_wire_write_u32(&w, 0);
    bytes = manual_writer_finish(&w, &len);
    CHECK(bytes != nullptr, "bad flags manual write failed");
    CHECK(expect_decode_load_fail(&dw, &vm, bytes, len, GRAPH_ERROR_MALFORMED_GRPH, "bad rvalue flags"), "bad RValue flag combo accepted");
    free(bytes);

    // Weak-only closure: valid graph, but the only array self-edge is weak.
    vssnap_wire_writer_init(&w);
    write_manual_header(&w, 0, 1, 0, 0, 0);
    write_manual_array_header(&w, VSSNAP_WIRE_ARRAY_MODERN, VSSNAP_WIRE_ARRAY_OWNER_NULL, 0, 1);
    vssnap_wire_write_u32(&w, 1);
    write_manual_valid_array_cell(&w, RVALUE_ARRAY, 0, VSSNAP_GRAPH_REF_ARRAY, 0);
    bytes = manual_writer_finish(&w, &len);
    CHECK(bytes != nullptr, "weak-only manual write failed");
    GraphDecoder* dec = GraphDecoder_create(&vm, &dw);
    CHECK(GraphDecoder_loadGRPH(dec, bytes, len), "weak-only fixture should load before finish");
    CHECK(!GraphDecoder_finish(dec) && GraphDecoder_errorCode(dec) == GRAPH_ERROR_WEAK_ONLY_CLOSURE,
        "weak-only closure did not fail at finish");
    GraphDecoder_free(dec);
    free(bytes);

    // Pointer-shaped/non-null legacy owner.
    vssnap_wire_writer_init(&w);
    write_manual_header(&w, 0, 1, 0, 0, 0);
    write_manual_array_header(&w, VSSNAP_WIRE_ARRAY_LEGACY, VSSNAP_WIRE_ARRAY_OWNER_U64, UINT64_C(0x1000), 0);
    bytes = manual_writer_finish(&w, &len);
    CHECK(bytes != nullptr, "legacy owner manual write failed");
    CHECK(expect_decode_load_fail(&dw, &vm, bytes, len, GRAPH_ERROR_MALFORMED_GRPH, "pointer-shaped legacy owner"),
        "pointer-shaped legacy owner accepted");
    free(bytes);

    // Deep nesting beyond VSSNAP_MAX_GRAPH_DEPTH.
    const uint32_t deepCount = VSSNAP_MAX_GRAPH_DEPTH + 2;
    vssnap_wire_writer_init(&w);
    write_manual_header(&w, 0, deepCount, 0, 0, 0);
    for (uint32_t i = 0; i < deepCount; i++) {
        write_manual_array_header(&w, VSSNAP_WIRE_ARRAY_MODERN, VSSNAP_WIRE_ARRAY_OWNER_NULL, 0, 1);
        vssnap_wire_write_u32(&w, 1);
        uint32_t target = i + 1 < deepCount ? i + 1 : 0;
        write_manual_valid_array_cell(&w, RVALUE_ARRAY, 1, VSSNAP_GRAPH_REF_ARRAY, target);
    }
    bytes = manual_writer_finish(&w, &len);
    CHECK(bytes != nullptr, "deep manual write failed");
    CHECK(expect_decode_load_fail(&dw, &vm, bytes, len, GRAPH_ERROR_DEPTH_EXCEEDED, "deep nesting"), "deep nesting accepted");
    free(bytes);

    // Legacy-row allocation bomb: huge total-cell count is rejected before allocation.
    vssnap_wire_writer_init(&w);
    write_manual_header(&w, 0, 1, 0, 0, 0);
    write_manual_array_header(&w, VSSNAP_WIRE_ARRAY_LEGACY, VSSNAP_WIRE_ARRAY_OWNER_NULL, 0, 1);
    vssnap_wire_write_u32(&w, 2000000);
    bytes = manual_writer_finish(&w, &len);
    CHECK(bytes != nullptr, "alloc bomb manual write failed");
    CHECK(expect_decode_load_fail(&dw, &vm, bytes, len, GRAPH_ERROR_RESOURCE_LIMIT, "legacy alloc bomb"), "legacy alloc bomb accepted");
    free(bytes);

    // BOOL payload outside {0,1}.
    vssnap_wire_writer_init(&w);
    write_manual_header(&w, 0, 1, 0, 0, 0);
    write_manual_array_header(&w, VSSNAP_WIRE_ARRAY_MODERN, VSSNAP_WIRE_ARRAY_OWNER_NULL, 0, 1);
    vssnap_wire_write_u32(&w, 1);
    write_manual_raw_bool(&w, 2);
    bytes = manual_writer_finish(&w, &len);
    CHECK(bytes != nullptr, "bool manual write failed");
    CHECK(expect_decode_load_fail(&dw, &vm, bytes, len, GRAPH_ERROR_MALFORMED_GRPH, "bool outside domain"), "invalid bool accepted");
    free(bytes);

    // Embedded NUL in a wire C/byte string.
    vssnap_wire_writer_init(&w);
    write_manual_header(&w, 1, 0, 0, 0, 0);
    vssnap_wire_write_u32(&w, 3);
    vssnap_wire_write_bytes(&w, (const uint8_t*) "a\0b", 3);
    bytes = manual_writer_finish(&w, &len);
    CHECK(bytes != nullptr, "embedded NUL manual write failed");
    CHECK(expect_decode_load_fail(&dw, &vm, bytes, len, GRAPH_ERROR_MALFORMED_GRPH, "embedded NUL"), "embedded NUL accepted");
    free(bytes);

    return true;
}

int main(void) {
    struct {
        const char* name;
        bool (*run)(void);
    } tests[] = {
        {"master roundtrip", test_master_roundtrip},
        {"R5 string promotion", test_r5_non_strg_weak_string_promoted},
        {"builtin negatives", test_builtin_negative_cases},
        {"encode refcount negatives", test_refcount_encode_negatives},
        {"graph walker census", test_graph_walker_census},
        {"per-field tamper", test_field_tamper},
        {"decode negatives", test_decode_negatives},
    };
    int failures = 0;
    for (size_t i = 0; i < sizeof(tests) / sizeof(tests[0]); i++) {
        bool ok = tests[i].run();
        printf("%s: %s\n", tests[i].name, ok ? "PASS" : "FAIL");
        if (!ok) failures++;
    }
    if (failures != 0) {
        fprintf(stderr, "%d graph roundtrip test group(s) failed\n", failures);
        return 1;
    }
    printf("graph_roundtrip: all tests passed\n");
    return 0;
}
