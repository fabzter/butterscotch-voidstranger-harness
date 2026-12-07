#include "runner.h"
#include "snapshot/capture_runner.h"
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

void platformLog(const logType type, const char* format, va_list va) {
    (void) type;
    vfprintf(stderr, format, va);
}

// The layer-2 graph adapter references these engine entry points. The focused
// host-test closure intentionally does not link all of data_win.c/vm.c.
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

#define BASE_DYNAMIC_VAR_ID 1001
#define DYN_A 1001
#define DYN_M 1005
#define DYN_Z 1009
#define NEXT_DYNAMIC_VAR_ID 1010
#define OWNER_TOKEN UINT64_C(0x1122334455667788)
#define MATH_EPSILON_TEST 0.000012345678901234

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

static void put_selfvar(Instance* inst, int32_t key, RValue value) {
    RValue* slot = IntRValueHashMap_getOrInsertUndefined(&inst->selfVars, key);
    RValue_free(slot);
    *slot = value;
}

// Bulk teardown for the synthetic object graph. The fixture deliberately uses
// refcount values as serialized ownership facts, not as a teardown protocol.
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
    Runner runner;
    const char* strgPtrs[2];
    Variable variStorage[4];
    bool staticInitializedStorage[4];
    Instance* staticStructStorage[4];

    GMLArray* shared;
    GMLMethod* script;
    Instance* ordinaryStruct;
    Instance* staticParent;
    Instance* staticChild;
    Instance* globalScope;
    Instance* liveA;
    Instance* liveB;
    Instance* liveC;
} CaptureFixture;

static void fixture_free(CaptureFixture* fixture) {
    arrfree(fixture->runner.instances);
    arrfree(fixture->runner.structInstances);
    arrfree(fixture->runner.eventDispatchInstances);
    arrfree(fixture->runner.instanceSnapshots);
    arrfree(fixture->runner.deferredInstanceDepthChanges);
    arrfree(fixture->runner.observedRandomizeSeeds);
    if (fixture->runner.disabledObjects != nullptr) shfree(fixture->runner.disabledObjects);
    free(fixture->runner.windowTitle);
    if (fixture->vm.varNameMap != nullptr) shfree(fixture->vm.varNameMap);
    if (fixture->vm.builtinMap != nullptr) shfree(fixture->vm.builtinMap);

    bulk_free_test_array(fixture->shared);
    free(fixture->script);
    bulk_free_test_instance(fixture->ordinaryStruct);
    bulk_free_test_instance(fixture->staticParent);
    bulk_free_test_instance(fixture->staticChild);
    bulk_free_test_instance(fixture->globalScope);
    bulk_free_test_instance(fixture->liveA);
    bulk_free_test_instance(fixture->liveB);
    bulk_free_test_instance(fixture->liveC);
    memset(fixture, 0, sizeof(*fixture));
}

static void fixture_init(CaptureFixture* fixture) {
    memset(fixture, 0, sizeof(*fixture));

    fixture->strgPtrs[0] = "donor-alpha";
    fixture->strgPtrs[1] = "donor-beta";
    fixture->dw.strg.count = 2;
    fixture->dw.strg.strings = fixture->strgPtrs;
    fixture->dw.detectedFormat.major = 2;
    fixture->dw.detectedFormat.minor = 3;
    fixture->dw.gen8.wadVersion = 17;
    fixture->dw.code.count = 4;

    fixture->variStorage[0].name = "donor_alpha";
    fixture->variStorage[0].instanceType = INSTANCE_SELF;
    fixture->variStorage[0].varID = 0;
    fixture->variStorage[1].name = "donor_beta";
    fixture->variStorage[1].instanceType = INSTANCE_SELF;
    fixture->variStorage[1].varID = 1;
    fixture->variStorage[2].name = "donor_global";
    fixture->variStorage[2].instanceType = INSTANCE_GLOBAL;
    fixture->variStorage[2].varID = 1000;
    fixture->variStorage[3].name = "donor_builtinish";
    fixture->variStorage[3].instanceType = INSTANCE_LOCAL;
    fixture->variStorage[3].varID = -6;
    fixture->dw.vari.variableCount = 4;
    fixture->dw.vari.variables = fixture->variStorage;

    fixture->shared = alloc_modern_array(4);
    fixture->shared->owner = (void*) (uintptr_t) OWNER_TOKEN;
    fixture->shared->refCount = 2; // strong edges from liveA[DYN_A] and globalScope[4]
    fixture->shared->modern.data[0] = RValue_makeReal(11.25);
    fixture->shared->modern.data[1] = RValue_makeString(fixture->strgPtrs[0]);
    fixture->shared->modern.data[2] = owned_string_value("shared-owned");
    fixture->shared->modern.data[3] = RValue_makeInt32(-77);

    fixture->script = GMLMethod_create(2, 100101);
    fixture->script->refCount = 1;

    fixture->ordinaryStruct = Instance_create(200010, STRUCT_OBJECT_INDEX, 0, 0);
    fixture->ordinaryStruct->refCount = 2; // registry + liveC[DYN_M]
    fixture->ordinaryStruct->structRegistryIndex = 1;
    put_selfvar(fixture->ordinaryStruct, 21, owned_string_value("ordinary-value"));

    fixture->staticParent = Instance_create(200011, STRUCT_OBJECT_INDEX, 0, 0);
    fixture->staticParent->pinned = true;
    fixture->staticParent->constructorCodeIndex = 1;
    fixture->staticParent->refCount = 1; // registry only; pinned strong edges do not increment
    fixture->staticParent->structRegistryIndex = 2;
    put_selfvar(fixture->staticParent, 31, RValue_makeReal(10.25));

    fixture->staticChild = Instance_create(200012, STRUCT_OBJECT_INDEX, 0, 0);
    fixture->staticChild->pinned = true;
    fixture->staticChild->constructorCodeIndex = 2;
    fixture->staticChild->staticParent = fixture->staticParent;
    fixture->staticChild->refCount = 1;
    fixture->staticChild->structRegistryIndex = 0;
    put_selfvar(fixture->staticChild, 32, strong_struct_value(fixture->staticParent));
    put_selfvar(fixture->staticChild, 33, owned_string_value("static-child-value"));

    fixture->globalScope = Instance_create(200013, STRUCT_OBJECT_INDEX, 0, 0);
    fixture->globalScope->refCount = 0;
    put_selfvar(fixture->globalScope, 4, strong_array_value(fixture->shared));
    put_selfvar(fixture->globalScope, 5, strong_method_value(fixture->script));
    put_selfvar(fixture->globalScope, 6, RValue_makeInt32(4444));

    fixture->liveA = Instance_create(100101, 2, 10.0, 20.0);
    fixture->liveA->roomIndex = 1;
    fixture->liveA->alarm[1] = 3;
    fixture->liveA->activeAlarmMask = (uint16_t) (1u << 1);
    fixture->liveA->maskIndex = 0x0a0b0c0d;
    fixture->liveA->xprevious = 9.0f;
    fixture->liveA->yprevious = 19.0f;
    fixture->liveA->imageXscale = 1.5f;
    fixture->liveA->depth = -20;
    fixture->liveA->speed = 2.25f;
    fixture->liveA->direction = 45.0f;
    put_selfvar(fixture->liveA, DYN_Z, owned_string_value("live-a-z"));
    put_selfvar(fixture->liveA, DYN_A, strong_array_value(fixture->shared));
    put_selfvar(fixture->liveA, 1, RValue_makeInt32(1234));

    fixture->liveB = Instance_create(100102, 2, -5.0, 7.0);
    fixture->liveB->roomIndex = 1;
    fixture->liveB->visible = false;
    fixture->liveB->active = false;
    put_selfvar(fixture->liveB, DYN_A, weak_array_value(fixture->shared));
    put_selfvar(fixture->liveB, DYN_M, RValue_makeBool(true));

    fixture->liveC = Instance_create(100103, 3, 99.0, -100.0);
    fixture->liveC->roomIndex = 1;
    fixture->liveC->alarm[11] = 8;
    fixture->liveC->activeAlarmMask = (uint16_t) (1u << 11);
    fixture->liveC->persistent = true;
    put_selfvar(fixture->liveC, DYN_M, strong_struct_value(fixture->ordinaryStruct));
    put_selfvar(fixture->liveC, DYN_Z, weak_struct_value(fixture->staticChild));

    arrput(fixture->runner.instances, fixture->liveB);
    arrput(fixture->runner.instances, fixture->liveA);
    arrput(fixture->runner.instances, fixture->liveC);
    arrput(fixture->runner.structInstances, fixture->staticChild);
    arrput(fixture->runner.structInstances, fixture->ordinaryStruct);
    arrput(fixture->runner.structInstances, fixture->staticParent);

    fixture->staticInitializedStorage[0] = false;
    fixture->staticInitializedStorage[1] = true;
    fixture->staticInitializedStorage[2] = true;
    fixture->staticInitializedStorage[3] = true;
    fixture->staticStructStorage[0] = nullptr;
    fixture->staticStructStorage[1] = fixture->staticParent;
    fixture->staticStructStorage[2] = fixture->staticChild;
    fixture->staticStructStorage[3] = nullptr;

    fixture->vm.dataWin = &fixture->dw;
    fixture->vm.runner = &fixture->runner;
    fixture->vm.globalScopeInstance = fixture->globalScope;
    fixture->vm.staticInitialized = fixture->staticInitializedStorage;
    fixture->vm.staticStructs = fixture->staticStructStorage;
    fixture->vm.currentArrayOwner = (void*) (uintptr_t) OWNER_TOKEN;
    fixture->vm.actionRelativeFlag = true;
    fixture->vm.nextDynamicVarID = NEXT_DYNAMIC_VAR_ID;
    fixture->vm.varNameMap = nullptr;
    shput(fixture->vm.varNameMap, (char*) "donor_alpha", 0);
    shput(fixture->vm.varNameMap, (char*) "donor_beta", 1);
    shput(fixture->vm.varNameMap, (char*) "donor_global", 1000);
    shput(fixture->vm.varNameMap, (char*) "dyn_zz", DYN_Z);
    shput(fixture->vm.varNameMap, (char*) "dyn_aa", DYN_A);
    shput(fixture->vm.varNameMap, (char*) "dyn_mm", DYN_M);

    fixture->runner.dataWin = &fixture->dw;
    fixture->runner.vmContext = &fixture->vm;
    fixture->runner.pendingRoom = -1;
    fixture->runner.gameStartFired = true;
    fixture->runner.frameCount = 996;
    fixture->runner.nextInstanceId = 100200;
    fixture->runner.paused = true;
    fixture->runner.debugMode = true;
    fixture->runner.appSurfaceEnabled = true;
    fixture->runner.appSurfaceAutoDraw = false;
    fixture->runner.usingAppSurface = true;
    fixture->runner.applicationWidth = 640;
    fixture->runner.applicationHeight = 360;
    fixture->runner.oldApplicationWidth = 320;
    fixture->runner.oldApplicationHeight = 180;
    fixture->runner.freeCamPanX = 12.5f;
    fixture->runner.freeCamPanY = -13.5f;
    fixture->runner.freeCamZoom = 1.75f;
    fixture->runner.applicationSurfaceId = 3;
    fixture->runner.currentCursor = -2;
    fixture->runner.cursorSprite = 17;
    fixture->runner.cursorSpriteSubimage = 2;
    fixture->runner.windowTitle = strdup("Capture \xce\xb2 title");
    fixture->runner.drawEnabled = false;
    fixture->runner.forceDrawDepth = true;
    fixture->runner.applyOffsetForPrimitives = true;
    fixture->runner.forcedDepth = -123;
    for (int i = 0; i < MAX_SURFACES; i++) fixture->runner.surfaceStack[i] = -1;
    fixture->runner.surfaceStack[0] = 7;
    fixture->runner.surfaceStack[1] = 9;
    fixture->runner.score = 1234.5;
    fixture->runner.lives = 3.0;
    fixture->runner.health = 87.5;
    fixture->runner.mpPotMaxrot = 1.25;
    fixture->runner.mpPotStep = 2.5;
    fixture->runner.mpPotAhead = 3.75;
    fixture->runner.mpPotOnSpot = true;
    fixture->runner.dateTimeLocal = true;
    fixture->runner.mathEpsilon = MATH_EPSILON_TEST;
    fixture->runner.osType = OS_MACOSX;
    fixture->runner.guiWidth = 800;
    fixture->runner.guiHeight = 450;
    fixture->runner.collisionCompatibilityMode = true;
    fixture->runner.asyncLoadMapId = 12;
    fixture->runner.eventDataMapId = 34;
    fixture->runner.asyncBufferNextRequestId = 56;
    fixture->runner.xboxAsyncIdCounter = 78;
    fixture->runner.nextCallLaterId = 90;
    fixture->runner.disabledObjects = nullptr;
    shput(fixture->runner.disabledObjects, (char*) "zeta", 29);
    shput(fixture->runner.disabledObjects, (char*) "alph", 13);
}

static bool capture_only(CaptureFixture* fixture, CaptureInstancesError* error) {
    GraphEncoder* encoder = GraphEncoder_create(&fixture->vm, &fixture->dw);
    if (encoder == nullptr) return false;
    uint8_t* instBytes = nullptr;
    size_t instLen = 0;
    bool ok = capture_instances(&fixture->runner, encoder, &instBytes, &instLen, error);
    free(instBytes);
    if (!ok && error != nullptr && error->message[0] == '\0') {
        snprintf(error->message, sizeof(error->message), "graph: %s", GraphEncoder_error(encoder));
    }
    GraphEncoder_free(encoder);
    return ok;
}

static bool capture_fixture(CaptureFixture* fixture, uint8_t** outInst, size_t* outInstLen,
                            uint8_t** outGrph, size_t* outGrphLen) {
    CaptureInstancesError error = {0};
    GraphEncoder* encoder = GraphEncoder_create(&fixture->vm, &fixture->dw);
    CHECK(encoder != nullptr, "GraphEncoder_create failed");
    bool ok = capture_instances(&fixture->runner, encoder, outInst, outInstLen, &error);
    if (!ok) fprintf(stderr, "capture_instances failed: %s\n", error.message);
    if (ok) ok = GraphEncoder_buildGRPH(encoder, outGrph, outGrphLen);
    if (!ok) fprintf(stderr, "graph build failed: %s\n", GraphEncoder_error(encoder));
    GraphEncoder_free(encoder);
    return ok;
}

static bool same_bits_double(double a, double b) {
    uint64_t x, y;
    memcpy(&x, &a, sizeof(x));
    memcpy(&y, &b, sizeof(y));
    return x == y;
}

static bool same_bits_float(float a, float b) {
    uint32_t x, y;
    memcpy(&x, &a, sizeof(x));
    memcpy(&y, &b, sizeof(y));
    return x == y;
}

static bool expect_string_bytes(const char* expected, uint32_t len, const char* bytes, const char* label) {
    CHECK(bytes != nullptr, "%s missing", label);
    CHECK(strlen(expected) == len && memcmp(expected, bytes, len) == 0, "%s bytes mismatch", label);
    CHECK(bytes[len] == '\0', "%s is not NUL-terminated in memory", label);
    return true;
}

static bool check_scalar_payload(CaptureFixture* fixture, const VssnapInst* wire) {
    Runner* r = &fixture->runner;
    CHECK(wire->paused == 1 && wire->appSurfaceEnabled == 1 && wire->appSurfaceAutoDraw == 0 && wire->usingAppSurface == 1,
        "application-surface bool payload mismatch");
    CHECK(wire->applicationWidth == r->applicationWidth && wire->applicationHeight == r->applicationHeight &&
        wire->oldApplicationWidth == r->oldApplicationWidth && wire->oldApplicationHeight == r->oldApplicationHeight,
        "application dimensions mismatch");
    CHECK(same_bits_double(wire->score, r->score) && same_bits_double(wire->lives, r->lives) &&
        same_bits_double(wire->health, r->health), "score/lives/health mismatch");
    CHECK(same_bits_double(wire->mpPotMaxrot, r->mpPotMaxrot) && same_bits_double(wire->mpPotStep, r->mpPotStep) &&
        same_bits_double(wire->mpPotAhead, r->mpPotAhead) && wire->mpPotOnSpot == 1,
        "mp-pot payload mismatch");
    CHECK(wire->dateTimeLocal == 1 && same_bits_double(wire->mathEpsilon, r->mathEpsilon),
        "dateTimeLocal/mathEpsilon mismatch");
    CHECK(wire->collisionCompatibilityMode == 1 && wire->guiWidth == r->guiWidth && wire->guiHeight == r->guiHeight,
        "collision/gui payload mismatch");
    CHECK(wire->currentCursor == r->currentCursor && wire->cursorSprite == r->cursorSprite &&
        wire->cursorSpriteSubimage == r->cursorSpriteSubimage, "cursor payload mismatch");
    CHECK(wire->windowTitlePresent == 1, "windowTitle presence mismatch");
    if (!expect_string_bytes(r->windowTitle, wire->windowTitleLength, wire->windowTitle, "windowTitle")) return false;
    CHECK(wire->drawEnabled == 0 && wire->forceDrawDepth == 1 && wire->forcedDepth == r->forcedDepth &&
        wire->applyOffsetForPrimitives == 1, "draw-control payload mismatch");
    for (int i = 0; i < MAX_SURFACES; i++) {
        CHECK(wire->surfaceStack[i] == r->surfaceStack[i], "surfaceStack[%d] mismatch", i);
    }
    CHECK(wire->asyncLoadMapId == r->asyncLoadMapId && wire->eventDataMapId == r->eventDataMapId &&
        wire->asyncBufferNextRequestId == r->asyncBufferNextRequestId && wire->xboxAsyncIdCounter == r->xboxAsyncIdCounter &&
        wire->nextCallLaterId == r->nextCallLaterId, "async/call-later counters mismatch");
    CHECK(wire->osType == (int32_t) r->osType && wire->debugMode == 1, "osType/debugMode mismatch");
    CHECK(same_bits_float(wire->freeCamPanX, r->freeCamPanX) && same_bits_float(wire->freeCamPanY, r->freeCamPanY) &&
        same_bits_float(wire->freeCamZoom, r->freeCamZoom), "freeCam payload mismatch");
    CHECK(wire->applicationSurfaceId == r->applicationSurfaceId && wire->audioOutputSuppressed == 0 &&
        wire->observedRandomizeSeedCount == 0, "surface/audio/observed fixed-state mismatch");
    CHECK(wire->gameStartFired == 1 && wire->frameCount == r->frameCount &&
        wire->nextInstanceId == r->nextInstanceId && wire->pendingRoom == -1,
        "game/frame/id/pendingRoom payload mismatch");
    CHECK(wire->actionRelativeFlag == 1, "actionRelativeFlag was not serialized");
    CHECK(wire->currentArrayOwnerKind == VSSNAP_WIRE_ARRAY_OWNER_U64 && wire->currentArrayOwnerToken == OWNER_TOKEN,
        "currentArrayOwner non-null token did not round-trip");
    return true;
}

static bool decode_notes_finish(GraphDecoder* decoder, const VssnapInst* wire) {
    for (uint32_t i = 0; i < wire->structInstanceCount; i++) {
        if (!GraphDecoder_noteStructRegistryEntry(decoder, wire->structInstances[i].id)) return false;
    }
    for (uint32_t i = 0; i < wire->staticEntryCount; i++) {
        if (wire->staticEntries[i].staticStruct.kind == VSSNAP_GRAPH_REF_STRUCT &&
            !GraphDecoder_noteStaticStruct(decoder, wire->staticEntries[i].codeIndex, wire->staticEntries[i].staticStruct.id)) return false;
    }
    if (!GraphDecoder_noteGlobalScopeInstance(decoder, wire->globalScopeInstance.id)) return false;
    return GraphDecoder_finish(decoder);
}

static bool test_master_roundtrip(void) {
    CaptureFixture fixture;
    fixture_init(&fixture);
    uint8_t* instBytes = nullptr;
    uint8_t* grphBytes = nullptr;
    size_t instLen = 0, grphLen = 0;
    bool ok = capture_fixture(&fixture, &instBytes, &instLen, &grphBytes, &grphLen);
    CHECK(ok, "capture fixture failed");

    VssnapInst* wire = nullptr;
    CHECK(vssnap_inst_decode_wire(instBytes, instLen, &wire), "INST decode failed: %s", vssnap_last_diagnostic());
    CHECK(wire->instanceCount == 3, "live instance count mismatch");
    CHECK(wire->structInstanceCount == 3, "struct registry count mismatch");
    CHECK(wire->baseDynamicVarID == BASE_DYNAMIC_VAR_ID && wire->nextDynamicVarID == NEXT_DYNAMIC_VAR_ID,
        "dynamic var base/next mismatch");
    CHECK(wire->dynamicVarCount == 3, "donor varNameMap entries were not filtered");
    CHECK(wire->dynamicVars[0].varId == DYN_A && wire->dynamicVars[1].varId == DYN_M && wire->dynamicVars[2].varId == DYN_Z,
        "dynamic vars are not sorted ascending by varId");
    if (!expect_string_bytes("dyn_aa", wire->dynamicVars[0].nameLength, wire->dynamicVars[0].name, "dyn_aa") ||
        !expect_string_bytes("dyn_mm", wire->dynamicVars[1].nameLength, wire->dynamicVars[1].name, "dyn_mm") ||
        !expect_string_bytes("dyn_zz", wire->dynamicVars[2].nameLength, wire->dynamicVars[2].name, "dyn_zz")) return false;
    CHECK(wire->disabledObjectCount == 2, "disabled object count mismatch");
    if (!expect_string_bytes("alph", wire->disabledObjects[0].keyLength, wire->disabledObjects[0].key, "disabled alph") ||
        !expect_string_bytes("zeta", wire->disabledObjects[1].keyLength, wire->disabledObjects[1].key, "disabled zeta")) return false;
    CHECK(wire->disabledObjects[0].value == 13 && wire->disabledObjects[1].value == 29,
        "disabledObjects are not sorted lexicographically with values preserved");
    CHECK(wire->staticEntryCount == 4, "static entry count mismatch");
    const bool expectedInit[4] = {false, true, true, true};
    for (uint32_t i = 0; i < 4; i++) {
        CHECK(wire->staticEntries[i].codeIndex == (int32_t) i, "static code index mismatch at %u", i);
        CHECK((wire->staticEntries[i].staticInitialized != 0) == expectedInit[i], "staticInitialized bit mismatch at %u", i);
    }
    CHECK(wire->staticEntries[0].staticStruct.kind == VSSNAP_GRAPH_REF_NULL &&
        wire->staticEntries[3].staticStruct.kind == VSSNAP_GRAPH_REF_NULL, "null static holes mismatch");
    CHECK(wire->staticEntries[1].staticStruct.kind == VSSNAP_GRAPH_REF_STRUCT &&
        wire->staticEntries[2].staticStruct.kind == VSSNAP_GRAPH_REF_STRUCT, "static struct refs mismatch");
    if (!check_scalar_payload(&fixture, wire)) return false;

    // Layer-1 canonical re-encode is byte exact.
    VssnapWireWriter reencode;
    vssnap_wire_writer_init(&reencode);
    CHECK(vssnap_inst_encode_wire(wire, &reencode), "INST canonical re-encode failed");
    CHECK(reencode.len == instLen && memcmp(reencode.bytes, instBytes, instLen) == 0,
        "INST decode/re-encode is not byte exact");
    vssnap_wire_writer_free(&reencode);

    GraphDecoder* decoder = GraphDecoder_create(&fixture.vm, &fixture.dw);
    CHECK(decoder != nullptr, "GraphDecoder_create failed");
    CHECK(GraphDecoder_loadGRPH(decoder, grphBytes, grphLen), "GRPH decode failed: %s", GraphDecoder_error(decoder));
    CHECK(decode_notes_finish(decoder, wire), "decode role notes/finish failed: %s", GraphDecoder_error(decoder));

    const uint32_t expectedLiveIds[3] = {100102, 100101, 100103};
    Instance* decodedLive[3] = {nullptr, nullptr, nullptr};
    for (uint32_t i = 0; i < 3; i++) {
        CHECK(wire->instances[i].kind == VSSNAP_GRAPH_REF_INSTANCE, "live ref %u kind mismatch", i);
        decodedLive[i] = GraphDecoder_getInstance(decoder, wire->instances[i].id);
        CHECK(decodedLive[i] != nullptr, "live ref %u dangling", i);
        CHECK(decodedLive[i]->instanceId == expectedLiveIds[i], "instance ORDER not preserved at index %u", i);
    }

    RValue aShared = Instance_getSelfVar(decodedLive[1], DYN_A);
    RValue bWeak = Instance_getSelfVar(decodedLive[0], DYN_A);
    CHECK(aShared.type == RVALUE_ARRAY && bWeak.type == RVALUE_ARRAY && aShared.array == bWeak.array,
        "shared array identity across live instances was not preserved");
    RValue aString = Instance_getSelfVar(decodedLive[1], DYN_Z);
    CHECK(aString.type == RVALUE_STRING && strcmp(aString.string, "live-a-z") == 0,
        "dynamic-id string selfVar mismatch");
    RValue aInt = Instance_getSelfVar(decodedLive[1], 1);
    CHECK(aInt.type == RVALUE_INT32 && aInt.int32 == 1234, "donor-id int selfVar mismatch");
    RValue cStruct = Instance_getSelfVar(decodedLive[2], DYN_M);
    CHECK(cStruct.type == RVALUE_STRUCT && cStruct.structInst != nullptr, "ordinary struct selfVar missing");

    const uint32_t expectedRegistryIds[3] = {200012, 200010, 200011};
    for (uint32_t i = 0; i < 3; i++) {
        CHECK(wire->structInstances[i].kind == VSSNAP_GRAPH_REF_STRUCT, "struct registry ref %u kind mismatch", i);
        Instance* registryEntry = GraphDecoder_getStruct(decoder, wire->structInstances[i].id);
        CHECK(registryEntry != nullptr && registryEntry->instanceId == expectedRegistryIds[i],
            "struct registry ORDER not preserved at index %u", i);
    }

    Instance* decodedParent = GraphDecoder_getStruct(decoder, wire->staticEntries[1].staticStruct.id);
    Instance* decodedChild = GraphDecoder_getStruct(decoder, wire->staticEntries[2].staticStruct.id);
    CHECK(decodedParent != nullptr && decodedChild != nullptr, "decoded static structs missing");
    CHECK(decodedParent->instanceId == 200011 && decodedChild->instanceId == 200012, "static struct identities mismatch");
    CHECK(decodedChild->staticParent == decodedParent, "staticParent identity mismatch");
    RValue parentValue = Instance_getSelfVar(decodedParent, 31);
    CHECK(parentValue.type == RVALUE_REAL && same_bits_double(parentValue.real, 10.25), "static parent value mismatch");
    RValue childStaticRef = Instance_getSelfVar(decodedChild, 32);
    CHECK(childStaticRef.type == RVALUE_STRUCT && childStaticRef.structInst == decodedParent,
        "struct-valued static selfVar did not round-trip");
    RValue childString = Instance_getSelfVar(decodedChild, 33);
    CHECK(childString.type == RVALUE_STRING && strcmp(childString.string, "static-child-value") == 0,
        "static child string mismatch");

    Instance* decodedGlobal = GraphDecoder_getStruct(decoder, wire->globalScopeInstance.id);
    CHECK(decodedGlobal != nullptr && decodedGlobal->instanceId == 200013, "globalScopeInstance mismatch");
    RValue globalArray = Instance_getSelfVar(decodedGlobal, 4);
    CHECK(globalArray.type == RVALUE_ARRAY && globalArray.array == aShared.array,
        "global/shared array identity mismatch");
    RValue globalMethod = Instance_getSelfVar(decodedGlobal, 5);
    CHECK(globalMethod.type == RVALUE_METHOD && globalMethod.method == GraphDecoder_getMethod(decoder, 0),
        "global script method identity mismatch");
    CHECK(decodedGlobal->refCount == 0, "globalScopeInstance must not gain a registry refcount");

    Instance* decodedOrdinary = cStruct.structInst;
    CHECK(decodedOrdinary->instanceId == 200010 && decodedOrdinary->refCount == 2,
        "ordinary struct refcount closure mismatch");
    CHECK(decodedParent->refCount == 1 && decodedChild->refCount == 1,
        "pinned static registry refcount mismatch");

    GraphDecoder_free(decoder);
    vssnap_inst_free(wire);
    free(instBytes);
    free(grphBytes);
    fixture_free(&fixture);
    return true;
}

#define EXPECT_CAPTURE_NEGATIVE(setup, repair, needle) do { \
    setup; \
    CaptureInstancesError error = {0}; \
    bool negativeOk = capture_only(&fixture, &error); \
    repair; \
    CHECK(!negativeOk, "negative case did not fail: %s", needle); \
    CHECK(strstr(error.message, needle) != nullptr, \
        "negative case '%s' diagnostic mismatch: %s", needle, error.message); \
} while (0)

static bool test_quiescence_negatives(void) {
    CaptureFixture fixture;
    fixture_init(&fixture);

    EXPECT_CAPTURE_NEGATIVE(fixture.vm.stack.top = 1, fixture.vm.stack.top = 0, "stack.top == 0");
    {
        EnvFrame env;
        memset(&env, 0, sizeof(env));
        EXPECT_CAPTURE_NEGATIVE(fixture.vm.envStack = &env, fixture.vm.envStack = nullptr, "envStack == nullptr");
    }
#ifdef ENABLE_WAD17
    EXPECT_CAPTURE_NEGATIVE(fixture.vm.exceptionHandlerStackTop = 1, fixture.vm.exceptionHandlerStackTop = 0,
        "exceptionHandlerStackTop == 0");
    {
        VMException exception;
        memset(&exception, 0, sizeof(exception));
        EXPECT_CAPTURE_NEGATIVE(fixture.vm.exception = &exception, fixture.vm.exception = nullptr, "exception == nullptr");
        EXPECT_CAPTURE_NEGATIVE(fixture.vm.parkedException = &exception, fixture.vm.parkedException = nullptr,
            "parkedException == nullptr");
    }
#endif
    EXPECT_CAPTURE_NEGATIVE(arrput(fixture.runner.instanceSnapshots, fixture.liveA), arrsetlen(fixture.runner.instanceSnapshots, 0),
        "instanceSnapshots empty");
    EXPECT_CAPTURE_NEGATIVE(fixture.runner.shouldExit = true, fixture.runner.shouldExit = false, "shouldExit == false");
    EXPECT_CAPTURE_NEGATIVE(fixture.runner.inGuiPass = true, fixture.runner.inGuiPass = false, "inGuiPass == false");
    EXPECT_CAPTURE_NEGATIVE(fixture.vm.savearefBalance = 1, fixture.vm.savearefBalance = 0, "savearefBalance == 0");
    EXPECT_CAPTURE_NEGATIVE(fixture.runner.deferInstanceDepthChanges = true, fixture.runner.deferInstanceDepthChanges = false,
        "deferInstanceDepthChanges == false");
    EXPECT_CAPTURE_NEGATIVE(arrput(fixture.runner.deferredInstanceDepthChanges, UINT32_C(44)),
        arrsetlen(fixture.runner.deferredInstanceDepthChanges, 0), "deferredInstanceDepthChanges empty");
    EXPECT_CAPTURE_NEGATIVE(fixture.runner.pendingWorkingDirectory = (char*) "wd", fixture.runner.pendingWorkingDirectory = nullptr,
        "pendingWorkingDirectory == nullptr");
    EXPECT_CAPTURE_NEGATIVE(fixture.runner.pendingLaunchParameters = (char*) "args", fixture.runner.pendingLaunchParameters = nullptr,
        "pendingLaunchParameters == nullptr");
    EXPECT_CAPTURE_NEGATIVE(fixture.runner.pendingRoom = 0, fixture.runner.pendingRoom = -1, "pendingRoom == -1");
    EXPECT_CAPTURE_NEGATIVE(arrput(fixture.runner.eventDispatchInstances, fixture.liveA), arrsetlen(fixture.runner.eventDispatchInstances, 0),
        "eventDispatchInstances empty");
    {
        CallFrame frame;
        memset(&frame, 0, sizeof(frame));
        EXPECT_CAPTURE_NEGATIVE(fixture.vm.currentCallFrame = &frame, fixture.vm.currentCallFrame = nullptr,
            "currentCallFrame == nullptr");
    }

    EXPECT_CAPTURE_NEGATIVE(fixture.runner.audioOutputSuppressed = true, fixture.runner.audioOutputSuppressed = false,
        "audioOutputSuppressed == false");
    EXPECT_CAPTURE_NEGATIVE(arrput(fixture.runner.observedRandomizeSeeds, UINT32_C(77)),
        arrsetlen(fixture.runner.observedRandomizeSeeds, 0), "observedRandomizeSeeds empty");
    EXPECT_CAPTURE_NEGATIVE(fixture.liveB->destroyed = true, fixture.liveB->destroyed = false,
        "destroyed instance");

    fixture_free(&fixture);
    return true;
}

static bool test_encode_negatives(void) {
    CaptureFixture fixture;
    fixture_init(&fixture);

    uint16_t canonicalMask = fixture.liveA->activeAlarmMask;
    fixture.liveA->activeAlarmMask = 0;
    CaptureInstancesError error = {0};
    CHECK(!capture_only(&fixture, &error), "activeAlarmMask mismatch did not hard-fail encode");
    CHECK(strstr(error.message, "activeAlarmMask") != nullptr, "activeAlarmMask diagnostic missing: %s", error.message);
    fixture.liveA->activeAlarmMask = canonicalMask;

    double canonicalEpsilon = fixture.runner.mathEpsilon;
    fixture.runner.mathEpsilon = NAN;
    error = (CaptureInstancesError) {0};
    CHECK(!capture_only(&fixture, &error), "NaN mathEpsilon did not hard-fail encode");
    CHECK(strstr(error.message, "mathEpsilon finite") != nullptr, "mathEpsilon diagnostic missing: %s", error.message);
    fixture.runner.mathEpsilon = canonicalEpsilon;

    EXPECT_CAPTURE_NEGATIVE(fixture.runner.surfaceStack[3] = 4, fixture.runner.surfaceStack[3] = -1,
        "surfaceStack has a hole after -1");

    fixture_free(&fixture);
    return true;
}

static bool test_capture_consistency_negatives(void) {
    CaptureFixture fixture;
    fixture_init(&fixture);

    EXPECT_CAPTURE_NEGATIVE(shput(fixture.vm.varNameMap, (char*) "dyn_dup", DYN_A),
        ((void) shdel(fixture.vm.varNameMap, (char*) "dyn_dup")), "duplicate dynamic varId");
    EXPECT_CAPTURE_NEGATIVE(fixture.ordinaryStruct->destroyed = true, fixture.ordinaryStruct->destroyed = false,
        "struct registry");
    EXPECT_CAPTURE_NEGATIVE(fixture.globalScope->destroyed = true, fixture.globalScope->destroyed = false,
        "globalScopeInstance");
    EXPECT_CAPTURE_NEGATIVE((fixture.staticParent->destroyed = true, arrsetlen(fixture.runner.structInstances, 2)),
        (fixture.staticParent->destroyed = false, arrput(fixture.runner.structInstances, fixture.staticParent)),
        "static struct");

    fixture_free(&fixture);
    return true;
}

static size_t find_bytes_nth(const uint8_t* haystack, size_t haystackLen,
                             const uint8_t* needle, size_t needleLen, uint32_t occurrence) {
    if (needleLen == 0 || haystackLen < needleLen) return SIZE_MAX;
    uint32_t seen = 0;
    for (size_t i = 0; i + needleLen <= haystackLen; i++) {
        if (memcmp(haystack + i, needle, needleLen) == 0) {
            seen++;
            if (seen == occurrence) return i;
        }
    }
    return SIZE_MAX;
}

static void append_u32le(uint8_t out[4], uint32_t value) {
    out[0] = (uint8_t) value;
    out[1] = (uint8_t) (value >> 8);
    out[2] = (uint8_t) (value >> 16);
    out[3] = (uint8_t) (value >> 24);
}


typedef struct {
    size_t staticEntries;
    size_t ownerKind;
    size_t paused;
    size_t surfaceStack;
} InstWireOffsets;

static bool read_u32le_at(const uint8_t* bytes, size_t len, size_t offset, uint32_t* out) {
    if (offset > len || len - offset < 4) return false;
    *out = (uint32_t) bytes[offset] |
        ((uint32_t) bytes[offset + 1] << 8) |
        ((uint32_t) bytes[offset + 2] << 16) |
        ((uint32_t) bytes[offset + 3] << 24);
    return true;
}

static bool inst_wire_advance(uint64_t* pos, uint64_t amount, size_t len) {
    if (*pos > (uint64_t) len || amount > (uint64_t) len - *pos) return false;
    *pos += amount;
    return true;
}

// Computes offsets by walking the canonical INST wire shape. This keeps the
// mutation tests coupled to the schema rather than to magic byte patterns.
static bool inst_compute_wire_offsets(const uint8_t* bytes, size_t len, InstWireOffsets* out) {
    memset(out, 0, sizeof(*out));
    if (len < 24) return false;
    uint32_t counts[5] = {0};
    for (size_t i = 0; i < 5; i++) {
        if (!read_u32le_at(bytes, len, i * 4, &counts[i])) return false;
    }
    uint64_t pos = 24;
    const uint64_t graphRefWidth = 5;
    const uint64_t staticEntryWidth = 10;
    if (!inst_wire_advance(&pos, (uint64_t) counts[0] * graphRefWidth, len) ||
        !inst_wire_advance(&pos, (uint64_t) counts[1] * graphRefWidth, len) ||
        !inst_wire_advance(&pos, graphRefWidth, len)) return false;
    out->staticEntries = (size_t) pos;
    if (!inst_wire_advance(&pos, (uint64_t) counts[2] * staticEntryWidth, len) ||
        !inst_wire_advance(&pos, 8, len)) return false;

    for (uint32_t i = 0; i < counts[3]; i++) {
        uint32_t nameLength = 0;
        if (!read_u32le_at(bytes, len, (size_t) pos + 4, &nameLength)) return false;
        if (!inst_wire_advance(&pos, (uint64_t) 8 + nameLength, len)) return false;
    }
    for (uint32_t i = 0; i < counts[4]; i++) {
        uint32_t keyLength = 0;
        if (!read_u32le_at(bytes, len, (size_t) pos, &keyLength)) return false;
        if (!inst_wire_advance(&pos, (uint64_t) 8 + keyLength, len)) return false;
    }

    out->ownerKind = (size_t) pos;
    if (!inst_wire_advance(&pos, 1 + 8, len)) return false; // owner kind + token
    if (!inst_wire_advance(&pos, 1, len)) return false;     // actionRelativeFlag
    out->paused = (size_t) pos;
    if (!inst_wire_advance(&pos, 4, len)) return false;     // paused/appSurfaceEnabled/appSurfaceAutoDraw/usingAppSurface
    if (!inst_wire_advance(&pos, 16 + 24 + 24 + 2 + 8 + 1 + 20, len)) return false;
    if (!inst_wire_advance(&pos, 1, len)) return false;     // windowTitlePresent
    uint32_t windowTitleLength = 0;
    if (!read_u32le_at(bytes, len, (size_t) pos, &windowTitleLength)) return false;
    if (!inst_wire_advance(&pos, (uint64_t) 4 + windowTitleLength, len)) return false;
    if (!inst_wire_advance(&pos, 1 + 1 + 4 + 1, len)) return false;
    out->surfaceStack = (size_t) pos;
    return inst_wire_advance(&pos, (uint64_t) VSSNAP_INST_SURFACE_STACK_LEN * 4, len);
}

static bool expect_inst_decode_mutation_fail(uint8_t* bytes, size_t len, size_t offset,
                                             const uint8_t* replacement, size_t replacementLen,
                                             const char* label) {
    CHECK(offset <= len && replacementLen <= len - offset, "%s mutation range is outside the wire", label);
    uint8_t* copy = (uint8_t*) malloc(len);
    CHECK(copy != nullptr, "allocation failed");
    memcpy(copy, bytes, len);
    memcpy(copy + offset, replacement, replacementLen);
    VssnapInst* decoded = nullptr;
    bool ok = vssnap_inst_decode_wire(copy, len, &decoded);
    if (ok) vssnap_inst_free(decoded);
    free(copy);
    CHECK(!ok, "%s did not hard-fail INST decode", label);
    CHECK(decoded == nullptr, "%s unexpectedly produced a decoded INST", label);
    CHECK(vssnap_last_error() == VSSNAP_ERROR_INST_MALFORMED,
        "%s error mismatch: got %s (%s)", label, vssnap_error_name(vssnap_last_error()), vssnap_last_diagnostic());
    return true;
}

static bool test_inst_decode_negatives(void) {
    CaptureFixture fixture;
    fixture_init(&fixture);
    uint8_t* instBytes = nullptr;
    uint8_t* grphBytes = nullptr;
    size_t instLen = 0, grphLen = 0;
    bool ok = capture_fixture(&fixture, &instBytes, &instLen, &grphBytes, &grphLen);
    CHECK(ok, "capture fixture failed");

    // Required-finite INST scalar: mathEpsilon. TIME-owned deltaTime/gameSpeedOverride/fps/fpsReal
    // are deliberately absent from this chunk and are covered by their Task-4 capturer.
    double canonicalEpsilon = MATH_EPSILON_TEST;
    uint8_t epsilonNeedle[8];
    memcpy(epsilonNeedle, &canonicalEpsilon, 8);
    size_t epsilonOffset = find_bytes_nth(instBytes, instLen, epsilonNeedle, 8, 1);
    CHECK(epsilonOffset != SIZE_MAX, "could not locate serialized mathEpsilon bytes");
    double nanValue = NAN;
    double posInf = INFINITY;
    double negInf = -INFINITY;
    if (!expect_inst_decode_mutation_fail(instBytes, instLen, epsilonOffset, (const uint8_t*) &nanValue, 8, "NaN mathEpsilon") ||
        !expect_inst_decode_mutation_fail(instBytes, instLen, epsilonOffset, (const uint8_t*) &posInf, 8, "+Inf mathEpsilon") ||
        !expect_inst_decode_mutation_fail(instBytes, instLen, epsilonOffset, (const uint8_t*) &negInf, 8, "-Inf mathEpsilon")) return false;

    // Dynamic var uniqueness/range decode checks. Names have equal lengths so
    // the mutations preserve the canonical byte shape.
    uint8_t firstDynNeedle[4 + 4 + 6];
    append_u32le(firstDynNeedle, (uint32_t) DYN_A);
    append_u32le(firstDynNeedle + 4, 6);
    memcpy(firstDynNeedle + 8, "dyn_aa", 6);
    size_t firstDynOffset = find_bytes_nth(instBytes, instLen, firstDynNeedle, sizeof(firstDynNeedle), 1);
    CHECK(firstDynOffset != SIZE_MAX, "could not locate first dynamic var entry");
    uint8_t duplicateId[4];
    append_u32le(duplicateId, (uint32_t) DYN_M);
    if (!expect_inst_decode_mutation_fail(instBytes, instLen, firstDynOffset, duplicateId, 4, "duplicate dynamic varId")) return false;
    uint8_t belowBase[4];
    append_u32le(belowBase, (uint32_t) BASE_DYNAMIC_VAR_ID - 1u);
    if (!expect_inst_decode_mutation_fail(instBytes, instLen, firstDynOffset, belowBase, 4, "dynamic varId below base")) return false;
    uint8_t atNext[4];
    append_u32le(atNext, (uint32_t) NEXT_DYNAMIC_VAR_ID);
    if (!expect_inst_decode_mutation_fail(instBytes, instLen, firstDynOffset, atNext, 4, "dynamic varId at nextDynamicVarID")) return false;
    if (!expect_inst_decode_mutation_fail(instBytes, instLen, firstDynOffset + 8, (const uint8_t*) "dyn_mm", 6,
        "duplicate dynamic var name")) return false;

    // Disabled-object keys are canonical lexicographic order. Equal-length keys
    // let this mutation test ordering without changing lengths.
    uint8_t disabledNeedle[4 + 4];
    append_u32le(disabledNeedle, 4);
    memcpy(disabledNeedle + 4, "alph", 4);
    size_t disabledOffset = find_bytes_nth(instBytes, instLen, disabledNeedle, sizeof(disabledNeedle), 1);
    CHECK(disabledOffset != SIZE_MAX, "could not locate first disabled object key");
    if (!expect_inst_decode_mutation_fail(instBytes, instLen, disabledOffset + 4, (const uint8_t*) "zzzz", 4,
        "disabledObjects canonical-order")) return false;

    // Strict-validation branches: mutate exactly one wire field per row. The
    // offsets are schema-walked from the captured canonical bytes above.
    InstWireOffsets offsets;
    CHECK(inst_compute_wire_offsets(instBytes, instLen, &offsets), "could not walk canonical INST wire offsets");
    uint8_t invalidOwnerKind[] = {0xff};
    uint8_t nullOwnerKind[] = {VSSNAP_WIRE_ARRAY_OWNER_NULL};
    uint8_t surfaceHole[4];
    append_u32le(surfaceHole, 5);
    uint8_t badStaticCodeIndex[4];
    append_u32le(badStaticCodeIndex, 0);
    uint8_t nullStaticRefId[4];
    append_u32le(nullStaticRefId, 1);
    uint8_t boolPayloadTwo[] = {2};
    uint8_t reservedOne[4];
    append_u32le(reservedOne, 1);
    typedef struct {
        const char* label;
        size_t offset;
        const uint8_t* replacement;
        size_t replacementLen;
    } InstWireMutation;
    const InstWireMutation mutations[] = {
        {"invalid currentArrayOwnerKind", offsets.ownerKind, invalidOwnerKind, sizeof(invalidOwnerKind)},
        {"null owner with nonzero token", offsets.ownerKind, nullOwnerKind, sizeof(nullOwnerKind)},
        {"surfaceStack hole after -1", offsets.surfaceStack + 3 * 4, surfaceHole, sizeof(surfaceHole)},
        {"non-contiguous static codeIndex", offsets.staticEntries + 10, badStaticCodeIndex, sizeof(badStaticCodeIndex)},
        {"null static ref with nonzero id", offsets.staticEntries + 6, nullStaticRefId, sizeof(nullStaticRefId)},
        {"bool payload greater than one", offsets.paused, boolPayloadTwo, sizeof(boolPayloadTwo)},
        {"reserved count word nonzero", 20, reservedOne, sizeof(reservedOne)},
    };
    for (size_t i = 0; i < sizeof(mutations) / sizeof(mutations[0]); i++) {
        if (!expect_inst_decode_mutation_fail(instBytes, instLen, mutations[i].offset,
                mutations[i].replacement, mutations[i].replacementLen, mutations[i].label)) return false;
    }

    // activeAlarmMask mismatch vs alarm[12] is a hard GRPH decode error. The
    // mask is followed by maskIndex in the fixed instance wire layout; the
    // distinctive fixture maskIndex lets us find exactly that mask byte.
    uint8_t maskNeedle[6] = {0x02, 0x00, 0x0d, 0x0c, 0x0b, 0x0a};
    size_t maskOffset = find_bytes_nth(grphBytes, grphLen, maskNeedle, sizeof(maskNeedle), 1);
    CHECK(maskOffset != SIZE_MAX, "could not locate activeAlarmMask in GRPH");
    uint8_t* grphCopy = (uint8_t*) malloc(grphLen);
    CHECK(grphCopy != nullptr, "allocation failed");
    memcpy(grphCopy, grphBytes, grphLen);
    grphCopy[maskOffset] = 0;
    VssnapGrph* decodedGrph = nullptr;
    CHECK(!vssnap_grph_decode_wire(grphCopy, grphLen, &decodedGrph),
        "activeAlarmMask mismatch did not hard-fail GRPH decode");
    free(grphCopy);

    // Trailing bytes are malformed.
    uint8_t* trailing = (uint8_t*) malloc(instLen + 1);
    CHECK(trailing != nullptr, "allocation failed");
    memcpy(trailing, instBytes, instLen);
    trailing[instLen] = 0;
    VssnapInst* trailingDecoded = nullptr;
    CHECK(!vssnap_inst_decode_wire(trailing, instLen + 1, &trailingDecoded), "trailing INST byte did not hard-fail");
    free(trailing);

    free(instBytes);
    free(grphBytes);
    fixture_free(&fixture);
    return true;
}

static bool test_inst_resource_limit_headers(void) {
    typedef struct {
        const char* label;
        uint32_t dynamicVarCount;
        uint32_t disabledObjectCount;
    } HostileCountCase;
    const HostileCountCase cases[] = {
        {"hostile dynamicVarCount resource fence", 200000, 0},
        {"hostile disabledObjectCount resource fence", 0, 200000},
    };
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        uint8_t header[24] = {0};
        append_u32le(header + 12, cases[i].dynamicVarCount);
        append_u32le(header + 16, cases[i].disabledObjectCount);
        VssnapInst* decoded = nullptr;
        bool ok = vssnap_inst_decode_wire(header, sizeof(header), &decoded);
        CHECK(!ok, "%s unexpectedly decoded", cases[i].label);
        CHECK(decoded == nullptr, "%s unexpectedly produced a decoded INST", cases[i].label);
        CHECK(vssnap_last_error() == VSSNAP_ERROR_INST_RESOURCE_LIMIT,
            "%s error mismatch: got %s (%s)", cases[i].label,
            vssnap_error_name(vssnap_last_error()), vssnap_last_diagnostic());
    }
    return true;
}

static bool test_current_array_owner_null_variant(void) {
    CaptureFixture fixture;
    fixture_init(&fixture);
    fixture.vm.currentArrayOwner = nullptr;
    uint8_t* instBytes = nullptr;
    size_t instLen = 0;
    CaptureInstancesError error = {0};
    GraphEncoder* encoder = GraphEncoder_create(&fixture.vm, &fixture.dw);
    CHECK(encoder != nullptr, "GraphEncoder_create failed");
    CHECK(capture_instances(&fixture.runner, encoder, &instBytes, &instLen, &error),
        "null currentArrayOwner capture failed: %s", error.message);
    GraphEncoder_free(encoder);
    VssnapInst* wire = nullptr;
    CHECK(vssnap_inst_decode_wire(instBytes, instLen, &wire), "null-owner INST decode failed");
    CHECK(wire->currentArrayOwnerKind == VSSNAP_WIRE_ARRAY_OWNER_NULL && wire->currentArrayOwnerToken == 0,
        "null currentArrayOwner token shape mismatch");
    vssnap_inst_free(wire);
    free(instBytes);
    fixture_free(&fixture);
    return true;
}

int main(void) {
    struct {
        const char* name;
        bool (*fn)(void);
    } tests[] = {
        {"master_roundtrip", test_master_roundtrip},
        {"quiescence_negatives", test_quiescence_negatives},
        {"encode_negatives", test_encode_negatives},
        {"inst_decode_negatives", test_inst_decode_negatives},
        {"inst_resource_limit_headers", test_inst_resource_limit_headers},
        {"capture_consistency_negatives", test_capture_consistency_negatives},
        {"current_array_owner_null_variant", test_current_array_owner_null_variant},
    };
    for (size_t i = 0; i < sizeof(tests) / sizeof(tests[0]); i++) {
        if (!tests[i].fn()) {
            fprintf(stderr, "not ok - %s\n", tests[i].name);
            return 1;
        }
        fprintf(stderr, "ok - %s\n", tests[i].name);
    }
    return 0;
}
