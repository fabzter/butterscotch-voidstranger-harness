#include "runner.h"
#include "snapshot/capture_semantic.h"
#include "snapshot/graph.h"
#include "snapshot/vssnap.h"

#include "data_win.h"
#include "gml_array.h"
#include "instance.h"
#include "int_rvalue_hashmap.h"
#include "log.h"
#include "stb_ds.h"
#include "vm.h"

#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>

#ifndef _WIN32
#include <signal.h>
#include <unistd.h>
#include <sys/wait.h>
#endif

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

#define ARRAY_SELFVAR_KEY 42
#define SAVED_ARRAY_SELFVAR_KEY 43
#define CYCLE_SELFVAR_KEY 44

static RValue weak_array_value(GMLArray* array) {
    return RValue_makeArrayWeak(array);
}

static RValue strong_array_value(GMLArray* array) {
    RValue value = RValue_makeArrayWeak(array);
    value.ownsReference = true;
    return value;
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

static void bulk_free_test_array(GMLArray* array) {
    if (array == nullptr) return;
    if (array->type == GML_MODERN_ARRAY) free(array->modern.data);
    free(array);
}

static void bulk_free_test_instance(Instance* inst) {
    if (inst == nullptr) return;
    if (inst->selfVars.entries != nullptr) free(inst->selfVars.entries);
    arrfree(inst->collisionCells);
    free(inst);
}

typedef struct {
    DataWin dw;
    VMContext vm;
    Runner runner;
    Room roomStorage[2];
    RunnerKeyboardState keyboard;
    RunnerMouseState mouse;
    RunnerGamepadState gamepads;
    SavedRoomState* savedRoomStates;

    GMLArray* sharedArray;
    GMLArray* cycleArray;
    Instance* globalScope;
    Instance* liveInstance;
    Instance* savedInstance;
} SemanticFixture;

static void fixture_free(SemanticFixture* fixture) {
    if (fixture->runner.dsListPool != nullptr) {
        for (size_t i = 0; i < (size_t) arrlen(fixture->runner.dsListPool); i++) {
            arrfree(fixture->runner.dsListPool[i].items);
        }
        arrfree(fixture->runner.dsListPool);
    }
    arrfree(fixture->runner.instances);
    arrfree(fixture->runner.structInstances);
    arrfree(fixture->runner.eventDispatchInstances);
    arrfree(fixture->runner.instanceSnapshots);
    arrfree(fixture->runner.deferredInstanceDepthChanges);
    arrfree(fixture->runner.observedRandomizeSeeds);
    if (fixture->savedRoomStates != nullptr) {
        for (uint32_t i = 0; i < fixture->dw.room.count; i++) {
            arrfree(fixture->savedRoomStates[i].instances);
        }
        free(fixture->savedRoomStates);
    }
    bulk_free_test_array(fixture->sharedArray);
    bulk_free_test_array(fixture->cycleArray);
    bulk_free_test_instance(fixture->globalScope);
    bulk_free_test_instance(fixture->liveInstance);
    bulk_free_test_instance(fixture->savedInstance);
    memset(fixture, 0, sizeof(*fixture));
}

static bool fixture_init(SemanticFixture* fixture) {
    memset(fixture, 0, sizeof(*fixture));

    fixture->dw.detectedFormat.major = 2;
    fixture->dw.detectedFormat.minor = 3;
    fixture->dw.gen8.wadVersion = 17;
    fixture->dw.hasSha256 = true;
    for (unsigned i = 0; i < 32; i++) fixture->dw.sha256[i] = (uint8_t) (0x40 + i);

    memset(fixture->roomStorage, 0, sizeof(fixture->roomStorage));
    fixture->roomStorage[0].present = true;
    fixture->roomStorage[0].name = "room_current";
    fixture->roomStorage[0].width = 640;
    fixture->roomStorage[0].height = 360;
    fixture->roomStorage[0].speed = 60;
    fixture->roomStorage[0].persistent = false;
    fixture->roomStorage[1].present = true;
    fixture->roomStorage[1].name = "room_persistent";
    fixture->roomStorage[1].width = 640;
    fixture->roomStorage[1].height = 360;
    fixture->roomStorage[1].speed = 60;
    fixture->roomStorage[1].persistent = true;
    fixture->dw.room.count = 2;
    fixture->dw.room.rooms = fixture->roomStorage;

    fixture->sharedArray = alloc_modern_array(1);
    fixture->sharedArray->modern.data[0] = RValue_makeReal(17.25);

    fixture->globalScope = Instance_create(9000, STRUCT_OBJECT_INDEX, 0, 0);
    fixture->liveInstance = Instance_create(5001, 1, 10.0, 20.0);
    fixture->liveInstance->roomIndex = 0;
    put_selfvar(fixture->liveInstance, ARRAY_SELFVAR_KEY, weak_array_value(fixture->sharedArray));
    fixture->savedInstance = Instance_create(5002, 2, 30.0, 40.0);
    fixture->savedInstance->roomIndex = 1;
    fixture->savedInstance->persistent = true;
    put_selfvar(fixture->savedInstance, SAVED_ARRAY_SELFVAR_KEY, weak_array_value(fixture->sharedArray));

    if (fixture->sharedArray == nullptr || fixture->globalScope == nullptr ||
        fixture->liveInstance == nullptr || fixture->savedInstance == nullptr) return false;

    arrput(fixture->runner.instances, fixture->liveInstance);

    fixture->savedRoomStates = (SavedRoomState*) calloc(fixture->dw.room.count, sizeof(SavedRoomState));
    if (fixture->savedRoomStates == nullptr) return false;
    fixture->savedRoomStates[1].initialized = true;
    arrput(fixture->savedRoomStates[1].instances, fixture->savedInstance);

    DsList list = {0};
    arrput(fixture->runner.dsListPool, list);
    arrput(fixture->runner.dsListPool[0].items, strong_array_value(fixture->sharedArray));

    fixture->vm.dataWin = &fixture->dw;
    fixture->vm.runner = &fixture->runner;
    fixture->vm.globalScopeInstance = fixture->globalScope;
    fixture->vm.nextDynamicVarID = 1000;

    fixture->runner.dataWin = &fixture->dw;
    fixture->runner.vmContext = &fixture->vm;
    fixture->runner.currentRoom = &fixture->roomStorage[0];
    fixture->runner.currentRoomIndex = 0;
    fixture->runner.currentRoomOrderPosition = 0;
    fixture->runner.savedRoomStates = fixture->savedRoomStates;
    fixture->runner.keyboard = &fixture->keyboard;
    fixture->runner.mouse = &fixture->mouse;
    fixture->runner.gamepads = &fixture->gamepads;
    fixture->runner.pendingRoom = -1;
    fixture->runner.currentVertexFormatId = 1;
    fixture->runner.xboxAccountPickerPendingId = -1;
    fixture->runner.gameStartFired = true;
    fixture->runner.frameCount = 996;
    fixture->runner.nextInstanceId = 6000;
    fixture->runner.osType = OS_MACOSX;
    fixture->runner.mathEpsilon = 0.000001;
    fixture->runner.deltaTime = 16666.0;
    fixture->runner.virtualTimeEnabled = true;
    fixture->runner.virtualTimeFrameLocked = true;
    fixture->runner.virtualOsTimeMs = 123456.0;
    fixture->runner.virtualSessionNanos = 996000000.0;
    fixture->runner.fps = 60.0;
    fixture->runner.fpsReal = 61.0;
    for (int i = 0; i < MAX_SURFACES; i++) fixture->runner.surfaceStack[i] = -1;
    for (unsigned i = 0; i < 16; i++) fixture->runner.random.state[i] = 0x1000u + i;
    fixture->runner.random.index = 3;
    fixture->runner.initialRandomSeed = 1337;
    return true;
}

static CaptureRequest make_request(CaptureInstancesError* error) {
    CaptureRequest request;
    memset(&request, 0, sizeof(request));
    request.captureLane = "synthetic-test";
    request.artifactProvenance = "test_capture_semantic fixture";
    request.engineCommit = "test-engine-commit";
    request.semanticFeatureFlags = UINT64_C(0x21);
    request.error = error;
    return request;
}

static const VssnapWireRValue* find_instance_selfvar(const VssnapWireInstance* inst, int32_t key) {
    for (uint32_t i = 0; i < inst->selfVarCount; i++) {
        if (inst->selfVars[i].key == key) return &inst->selfVars[i].value;
    }
    return nullptr;
}

static bool writer_bytes_equal(const char* label, VssnapWireWriter* writer,
                               const uint8_t* expected, size_t expectedLen) {
    bool equal = !writer->error && writer->len == expectedLen &&
        (expectedLen == 0 || memcmp(writer->bytes, expected, expectedLen) == 0);
    if (!equal) {
        fprintf(stderr, "re-encode mismatch in %s: got len=%zu expected=%zu writer_error=%d\n",
            label, writer->len, expectedLen, writer->error ? 1 : 0);
    }
    vssnap_wire_writer_free(writer);
    return equal;
}

static bool check_snapshot_reencode(const SemanticSnapshot* snapshot) {
    VssnapWireWriter writer;

    vssnap_wire_writer_init(&writer);
    CHECK(vssnap_grph_encode_wire(snapshot->grph, &writer), "GRPH re-encode failed");
    CHECK(writer_bytes_equal("GRPH", &writer, snapshot->grphBytes, snapshot->grphLen), "GRPH byte mismatch");

    vssnap_wire_writer_init(&writer);
    CHECK(vssnap_inst_encode_wire(snapshot->inst, &writer), "INST re-encode failed");
    CHECK(writer_bytes_equal("INST", &writer, snapshot->instBytes, snapshot->instLen), "INST byte mismatch");

    vssnap_wire_writer_init(&writer);
    CHECK(vssnap_dscr_encode_wire(snapshot->dscr, &writer), "DSCR re-encode failed");
    CHECK(writer_bytes_equal("DSCR", &writer, snapshot->dscrBytes, snapshot->dscrLen), "DSCR byte mismatch");

    vssnap_wire_writer_init(&writer);
    CHECK(vssnap_file_encode_wire(snapshot->file, &writer), "FILE re-encode failed");
    CHECK(writer_bytes_equal("FILE", &writer, snapshot->fileBytes, snapshot->fileLen), "FILE byte mismatch");

    vssnap_wire_writer_init(&writer);
    CHECK(vssnap_time_encode_wire(snapshot->time, &writer), "TIME re-encode failed");
    CHECK(writer_bytes_equal("TIME", &writer, snapshot->timeBytes, snapshot->timeLen), "TIME byte mismatch");

    vssnap_wire_writer_init(&writer);
    CHECK(vssnap_inpt_encode_wire(snapshot->inpt, &writer), "INPT re-encode failed");
    CHECK(writer_bytes_equal("INPT", &writer, snapshot->inptBytes, snapshot->inptLen), "INPT byte mismatch");

    vssnap_wire_writer_init(&writer);
    CHECK(vssnap_room_encode_wire(snapshot->room, &writer), "ROOM re-encode failed");
    CHECK(writer_bytes_equal("ROOM", &writer, snapshot->roomBytes, snapshot->roomLen), "ROOM byte mismatch");

    vssnap_wire_writer_init(&writer);
    CHECK(vssnap_vspc_encode_wire(snapshot->vspc, &writer), "VSPC re-encode failed");
    CHECK(writer_bytes_equal("VSPC", &writer, snapshot->vspcBytes, snapshot->vspcLen), "VSPC byte mismatch");

    vssnap_wire_writer_init(&writer);
    CHECK(vssnap_digs_encode_wire(snapshot->digs, &writer), "DIGS re-encode failed");
    CHECK(writer_bytes_equal("DIGS", &writer, snapshot->digsBytes, snapshot->digsLen), "DIGS byte mismatch");
    return true;
}

static bool check_digs_recompute(const SemanticSnapshot* snapshot) {
    VssnapDigsSource source;
    memset(&source, 0, sizeof(source));
    source.grph = snapshot->grph;
    source.inst = snapshot->inst;
    source.dscr = snapshot->dscr;
    source.file = snapshot->file;
    source.time = snapshot->time;
    source.inpt = snapshot->inpt;
    source.room = snapshot->room;
    source.vspc = snapshot->vspc;
    VssnapDigs recomputed;
    memset(&recomputed, 0, sizeof(recomputed));
    CHECK(vssnap_digs_compute(&source, &recomputed), "DIGS recomputation failed");
    CHECK(recomputed.presentMask == snapshot->digs->presentMask,
        "DIGS present mask mismatch: recomputed=0x%x committed=0x%x",
        recomputed.presentMask, snapshot->digs->presentMask);
    CHECK(memcmp(recomputed.digests, snapshot->digs->digests, sizeof(recomputed.digests)) == 0,
        "DIGS digest bytes do not round-trip");
    return true;
}

static bool check_chunk_order_and_presence(VssnapReader* reader) {
    static const char expected[10][4] = {
        {'M','E','T','A'}, {'I','N','S','T'}, {'D','S','C','R'}, {'F','I','L','E'},
        {'T','I','M','E'}, {'I','N','P','T'}, {'R','O','O','M'}, {'V','S','P','C'},
        {'D','I','G','S'}, {'G','R','P','H'}
    };
    CHECK(vssnap_reader_chunk_count(reader) == 10, "chunk count %u != 10", vssnap_reader_chunk_count(reader));
    for (uint32_t i = 0; i < 10; i++) {
        VssnapChunkInfo info;
        CHECK(vssnap_reader_chunk_info_at(reader, i, &info), "missing directory entry %u", i);
        CHECK(memcmp(info.fourcc, expected[i], 4) == 0,
            "directory[%u] fourcc %.4s != %.4s", i, info.fourcc, expected[i]);
        CHECK(info.schemaVersion == VSSNAP_CHUNK_SCHEMA_VERSION, "%.4s schema version mismatch", info.fourcc);
    }
    VssnapChunkInfo grph;
    CHECK(vssnap_reader_chunk_info(reader, "GRPH", &grph), "GRPH missing");
    CHECK(memcmp(grph.fourcc, expected[9], 4) == 0, "GRPH is not the physical final chunk");
    return true;
}

static bool mutate_json_capture_frame(const char* sourcePath, const char* outPath) {
    FILE* in = fopen(sourcePath, "rb");
    if (in == nullptr) return false;
    CHECK(fseek(in, 0, SEEK_END) == 0, "mutate source seek end failed");
    long size = ftell(in);
    CHECK(size > 12, "mutate source too small");
    CHECK(fseek(in, 0, SEEK_SET) == 0, "mutate source rewind failed");
    uint8_t* bytes = (uint8_t*) malloc((size_t) size);
    CHECK(bytes != nullptr, "mutate allocation failed");
    bool ok = fread(bytes, 1, (size_t) size, in) == (size_t) size;
    fclose(in);
    CHECK(ok, "mutate read failed");

    uint32_t headerLen = (uint32_t) bytes[8] | ((uint32_t) bytes[9] << 8) |
        ((uint32_t) bytes[10] << 16) | ((uint32_t) bytes[11] << 24);
    CHECK(headerLen + 12u <= (uint32_t) size, "mutate header length out of bounds");
    static const char needle[] = "\"capture_frame\":996";
    bool found = false;
    for (uint32_t i = 12; i + sizeof(needle) - 1 < 12u + headerLen; i++) {
        if (memcmp(bytes + i, needle, sizeof(needle) - 1) == 0) {
            bytes[i + sizeof(needle) - 2] = '7'; /* final digit: 996 -> 997, preserving length */
            found = true;
            break;
        }
    }
    CHECK(found, "capture_frame JSON needle not found");

    FILE* out = fopen(outPath, "wb");
    CHECK(out != nullptr, "mutate output open failed");
    ok = fwrite(bytes, 1, (size_t) size, out) == (size_t) size;
    fclose(out);
    free(bytes);
    CHECK(ok, "mutate output write failed");
    return true;
}

static bool test_synthetic_capture_roundtrip(void) {
    SemanticFixture fixture;
    CHECK(fixture_init(&fixture), "fixture initialization failed");

    CaptureInstancesError error = {0};
    CaptureRequest request = make_request(&error);
    SemanticSnapshot* snapshot = Runner_captureSemantic(&fixture.runner, &request);
    CHECK(snapshot != nullptr, "Runner_captureSemantic failed: %s", error.message);
    CHECK(snapshot->meta.captureFrame == 996, "META capture frame mismatch");
    CHECK(memcmp(snapshot->meta.donorSha256, fixture.dw.sha256, 32) == 0, "META donor hash mismatch");
    CHECK(strcmp(snapshot->meta.captureLane, "synthetic-test") == 0, "META capture lane mismatch");
    CHECK(snapshot->meta.semanticFeatureFlags == UINT64_C(0x21), "META feature flags mismatch");
    CHECK(snapshot->grph != nullptr && snapshot->inst != nullptr && snapshot->dscr != nullptr &&
        snapshot->file != nullptr && snapshot->time != nullptr && snapshot->inpt != nullptr &&
        snapshot->room != nullptr && snapshot->vspc != nullptr && snapshot->digs != nullptr,
        "decoded semantic snapshot is incomplete");
    CHECK((snapshot->digs->presentMask & 0x1fffu) == 0x1fffu,
        "DIGS phase-1 channels are not all present: 0x%x", snapshot->digs->presentMask);

    CHECK(snapshot->inst->instanceCount == 1, "synthetic INST live instance count mismatch");
    VssnapGraphRef liveRef = snapshot->inst->instances[0];
    CHECK(liveRef.kind == VSSNAP_GRAPH_REF_INSTANCE && liveRef.id < snapshot->grph->instanceCount,
        "live instance ref invalid");
    const VssnapWireInstance* liveWire = &snapshot->grph->instances[liveRef.id];
    const VssnapWireRValue* liveArray = find_instance_selfvar(liveWire, ARRAY_SELFVAR_KEY);
    CHECK(liveArray != nullptr && liveArray->type == RVALUE_ARRAY && liveArray->ownsReference == 0,
        "live instance weak array selfvar missing");

    CHECK(snapshot->dscr->dsListCount == 1 && snapshot->dscr->dsLists[0].itemCount == 1,
        "synthetic DSCR ds_list shape mismatch");
    const VssnapWireRValue* dsArray = &snapshot->dscr->dsLists[0].items[0];
    CHECK(dsArray->type == RVALUE_ARRAY && dsArray->ownsReference == 1,
        "ds_list strong array item missing");

    CHECK(snapshot->room->savedRoomCount == 1 && snapshot->room->savedRooms[0].instanceCount == 1,
        "saved-room shape mismatch");
    VssnapGraphRef savedRef = snapshot->room->savedRooms[0].instances[0];
    CHECK(savedRef.kind == VSSNAP_GRAPH_REF_INSTANCE && savedRef.id < snapshot->grph->instanceCount,
        "saved-room instance ref invalid");
    const VssnapWireInstance* savedWire = &snapshot->grph->instances[savedRef.id];
    const VssnapWireRValue* savedArray = find_instance_selfvar(savedWire, SAVED_ARRAY_SELFVAR_KEY);
    CHECK(savedArray != nullptr && savedArray->type == RVALUE_ARRAY && savedArray->ownsReference == 0,
        "saved-room weak array selfvar missing");

    CHECK(liveArray->objectRef.kind == VSSNAP_GRAPH_REF_ARRAY &&
        dsArray->objectRef.kind == VSSNAP_GRAPH_REF_ARRAY &&
        savedArray->objectRef.kind == VSSNAP_GRAPH_REF_ARRAY,
        "cross-chunk array ref kind mismatch");
    CHECK(liveArray->objectRef.id == dsArray->objectRef.id &&
        savedArray->objectRef.id == dsArray->objectRef.id,
        "cross-chunk shared array did not intern to ONE graph id (live=%u ds=%u saved=%u)",
        liveArray->objectRef.id, dsArray->objectRef.id, savedArray->objectRef.id);

    /* Decode GRPH first by fourcc payload, then feed the cross-chunk roots. The
     * two weak instance selfvars contribute zero; the ds_list item contributes
     * the sole strong ownership edge. */
    GraphDecoder* decoder = GraphDecoder_create(&fixture.vm, &fixture.dw);
    CHECK(decoder != nullptr, "GraphDecoder_create failed");
    CHECK(GraphDecoder_loadGRPH(decoder, snapshot->grphBytes, snapshot->grphLen),
        "GRPH-first decode failed: %s", GraphDecoder_error(decoder));
    CHECK(GraphDecoder_noteGlobalScopeInstance(decoder, snapshot->inst->globalScopeInstance.id),
        "global-scope role decode failed: %s", GraphDecoder_error(decoder));
    RValue decodedDsRoot;
    CHECK(GraphDecoder_decodeRValue(decoder, dsArray, &decodedDsRoot),
        "DSCR strong root decode failed: %s", GraphDecoder_error(decoder));
    CHECK(GraphDecoder_finish(decoder), "global refcount closure failed: %s", GraphDecoder_error(decoder));
    GMLArray* decodedArray = GraphDecoder_getArray(decoder, dsArray->objectRef.id);
    CHECK(decodedArray != nullptr, "decoded shared array missing");
    CHECK(decodedArray->refCount == 1,
        "shared array strong closure count %d != exactly 1", decodedArray->refCount);
    GraphDecoder_free(decoder);

    char pathTemplate[] = "/tmp/capture-semantic-synthetic-XXXXXX";
    char* dir = mkdtemp(pathTemplate);
    CHECK(dir != nullptr, "mkdtemp synthetic failed");
    char artifactPath[4096];
    char mutatedPath[4096];
    snprintf(artifactPath, sizeof(artifactPath), "%s/synthetic.vssnap", dir);
    snprintf(mutatedPath, sizeof(mutatedPath), "%s/mutated.vssnap", dir);

    CHECK(vssnap_write_semantic(artifactPath, snapshot),
        "vssnap_write_semantic failed: %s", capture_semantic_last_error());
    VssnapReader* reader = vssnap_reader_open(artifactPath);
    CHECK(reader != nullptr, "written container failed reader validation: %s", vssnap_last_diagnostic());
    CHECK(check_chunk_order_and_presence(reader), "chunk order/presence validation failed");
    vssnap_reader_close(reader);

    SemanticSnapshot* reread = vssnap_read_semantic(artifactPath, &fixture.dw);
    CHECK(reread != nullptr, "vssnap_read_semantic failed: %s", capture_semantic_last_error());
    CHECK(check_snapshot_reencode(reread), "decoded wire re-encode is not byte-equal");
    CHECK(check_digs_recompute(reread), "DIGS recompute mismatch");
    CHECK(reread->grphLen == snapshot->grphLen && memcmp(reread->grphBytes, snapshot->grphBytes, reread->grphLen) == 0,
        "GRPH bytes differ across write/read");
    CHECK(reread->instLen == snapshot->instLen && memcmp(reread->instBytes, snapshot->instBytes, reread->instLen) == 0,
        "INST bytes differ across write/read");

    CHECK(mutate_json_capture_frame(artifactPath, mutatedPath), "failed to create JSON/META mismatch fixture");
    VssnapReader* mismatch = vssnap_reader_open(mutatedPath);
    CHECK(mismatch == nullptr, "JSON-header/META capture_frame mismatch unexpectedly opened");
    CHECK(vssnap_last_error() == VSSNAP_ERROR_META_MISMATCH,
        "JSON/META mismatch error %s != META_MISMATCH (%s)",
        vssnap_error_name(vssnap_last_error()), vssnap_last_diagnostic());
    CHECK(strstr(vssnap_last_diagnostic(), "capture_frame") != nullptr,
        "META mismatch diagnostic does not name capture_frame: %s", vssnap_last_diagnostic());

    SemanticSnapshot_free(reread);
    SemanticSnapshot_free(snapshot);
    unlink(artifactPath);
    unlink(mutatedPath);
    rmdir(dir);
    fixture_free(&fixture);
    return true;
}

static bool test_quiescence_and_unsupported_hard_fail(void) {
    SemanticFixture fixture;
    CHECK(fixture_init(&fixture), "fixture initialization failed");
    fixture.runner.inGuiPass = true;
    CaptureInstancesError error = {0};
    CaptureRequest request = make_request(&error);
    SemanticSnapshot* snapshot = Runner_captureSemantic(&fixture.runner, &request);
    CHECK(snapshot == nullptr, "quiescence violation unexpectedly captured");
    CHECK(error.code == CAPTURE_INSTANCES_ERROR_QUIESCENCE,
        "quiescence error code %d mismatch", error.code);
    CHECK(strstr(error.message, "inGuiPass == false") != nullptr,
        "quiescence failure does not name predicate: %s", error.message);
    fixture_free(&fixture);

    CHECK(fixture_init(&fixture), "fixture reinitialization failed");
    fixture.runner.currentVertexFormatId = 0;
    memset(&error, 0, sizeof(error));
    request = make_request(&error);
    snapshot = Runner_captureSemantic(&fixture.runner, &request);
    CHECK(snapshot == nullptr, "unsupported vertex state unexpectedly captured");
    CHECK(strstr(error.message, "currentVertexFormatId") != nullptr,
        "unsupported failure does not name family/field: %s", error.message);
    fixture_free(&fixture);
    return true;
}

static bool test_digs_excludes_debug_measurement_channels(void) {
    SemanticFixture fixture;
    CHECK(fixture_init(&fixture), "fixture initialization failed");
    CaptureInstancesError error = {0};
    CaptureRequest request = make_request(&error);
    SemanticSnapshot* baseline = Runner_captureSemantic(&fixture.runner, &request);
    CHECK(baseline != nullptr, "baseline capture failed: %s", error.message);

    fixture.runner.debugMode = true;
    fixture.runner.freeCamPanX = 33.5f;
    fixture.runner.freeCamPanY = -44.5f;
    fixture.runner.freeCamZoom = 2.5f;
    fixture.runner.fps = 12.0;
    fixture.runner.fpsReal = 9.0;
    memset(&error, 0, sizeof(error));
    SemanticSnapshot* mutated = Runner_captureSemantic(&fixture.runner, &request);
    CHECK(mutated != nullptr, "mutated capture failed: %s", error.message);
    CHECK(mutated->instLen != baseline->instLen ||
        memcmp(mutated->instBytes, baseline->instBytes, baseline->instLen) != 0,
        "debug/freecam mutation did not change serialized INST bytes");
    CHECK(mutated->timeLen != baseline->timeLen ||
        memcmp(mutated->timeBytes, baseline->timeBytes, baseline->timeLen) != 0,
        "fps mutation did not change serialized TIME bytes");
    CHECK(mutated->digs->presentMask == baseline->digs->presentMask &&
        memcmp(mutated->digs->digests, baseline->digs->digests, sizeof(mutated->digs->digests)) == 0,
        "debug/freecam/fps measurement mutation leaked into DIGS");

    SemanticSnapshot_free(mutated);
    SemanticSnapshot_free(baseline);
    fixture_free(&fixture);
    return true;
}

static bool test_live_runner_array_cycle_walker(void) {
    SemanticFixture fixture;
    CHECK(fixture_init(&fixture), "fixture initialization failed");
    fixture.cycleArray = alloc_modern_array(1);
    CHECK(fixture.cycleArray != nullptr, "cycle array allocation failed");
    fixture.cycleArray->modern.data[0] = weak_array_value(fixture.cycleArray);
    put_selfvar(fixture.liveInstance, CYCLE_SELFVAR_KEY, weak_array_value(fixture.cycleArray));

    RValue root = Instance_getSelfVar(fixture.liveInstance, CYCLE_SELFVAR_KEY);
    GraphObjectCensus census;
    memset(&census, 0, sizeof(census));
    CHECK(GraphWalker_censusRValue(&root, &census), "graph walker rejected pure array cycle");
    CHECK(census.arrayCount == 1 && census.arrays[0] == fixture.cycleArray,
        "walker did not discover exactly the live instance selfvar array cycle");
    GraphObjectCensus_free(&census);
    fixture_free(&fixture);
    return true;
}

#ifndef _WIN32
static bool file_exists(const char* path) {
    struct stat st;
    return stat(path, &st) == 0 && S_ISREG(st.st_mode);
}

static void remove_save_folder(const char* path) {
    char child[4096];
    const char* leaves[] = { "save.vs", "save_backup_1.vs", "settings.vs", "settings.vslocal" };
    for (size_t i = 0; i < sizeof(leaves) / sizeof(leaves[0]); i++) {
        snprintf(child, sizeof(child), "%s/%s", path, leaves[i]);
        unlink(child);
    }
    rmdir(path);
}

static int spawn_donor_capture(const char* artifactPath, const char* saveFolder, const char* runLogPath) {
    unlink(runLogPath);
    int logFd = open(runLogPath, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (logFd < 0) return -1;
    pid_t pid = fork();
    if (pid < 0) {
        close(logFd);
        return -1;
    }
    if (pid == 0) {
        dup2(logFd, STDOUT_FILENO);
        dup2(logFd, STDERR_FILENO);
        if (chdir(CAPTURE_SEMANTIC_DONOR_DIR) != 0) _exit(127);
        char* const argv[] = {
            (char*) CAPTURE_SEMANTIC_ENGINE_BIN,
            (char*) "data.win",
            (char*) "--playback-inputs", (char*) CAPTURE_SEMANTIC_INPUTS,
            (char*) "--time-log", (char*) CAPTURE_SEMANTIC_TIMELOG,
            (char*) "--headless",
            (char*) "--seed", (char*) "1337",
            (char*) "--test-legacy-debug-keys",
            (char*) "--exit-at-frame", (char*) "996",
            (char*) "--capture-semantic", (char*) artifactPath,
            (char*) "--capture-semantic-frame", (char*) "996",
            (char*) "--save-folder", (char*) saveFolder,
            nullptr
        };
        execv(CAPTURE_SEMANTIC_ENGINE_BIN, argv);
        _exit(127);
    }
    close(logFd);
    int status = 0;
    int waitedMs = 0;
    while (true) {
        pid_t result = waitpid(pid, &status, WNOHANG);
        if (result == pid) break;
        if (result < 0) return -1;
        if (waitedMs >= 240000) {
            kill(pid, SIGKILL);
            waitpid(pid, &status, 0);
            return -1;
        }
        usleep(20000);
        waitedMs += 20;
    }
    if (!WIFEXITED(status)) return -1;
    return WEXITSTATUS(status);
}

static void enable_full_parse(DataWinParserOptions* options) {
    memset(options, 0, sizeof(*options));
    options->parseGen8 = true;
    options->parseOptn = true;
    options->parseLang = true;
    options->parseExtn = true;
    options->parseSond = true;
    options->parseAgrp = true;
    options->parseSprt = true;
    options->parseBgnd = true;
    options->parsePath = true;
    options->parseScpt = true;
    options->parseGlob = true;
    options->parseShdr = true;
    options->parseFont = true;
    options->parseTmln = true;
    options->parseObjt = true;
    options->parseRoom = true;
    options->parseTpag = true;
    options->parseCode = true;
    options->parseVari = true;
    options->parseFunc = true;
    options->parseStrg = true;
    options->parseTxtr = true;
    options->skipLoadingPreciseMasksForNonPreciseSprites = true;
    options->loadType = DATAWINLOADTYPE_LOAD_IN_MEMORY_AHEAD_OF_TIME;
    options->computeSha256 = true;
}

static bool env_truthy(const char* name) {
    const char* value = getenv(name);
    return value != nullptr && value[0] != '\0' && strcmp(value, "0") != 0 && strcmp(value, "false") != 0;
}

static bool donor_e2e_required(void) {
    /* CI/gate lanes must never pass by silently skipping the only real donor
     * end-to-end coverage. Local development may still opt in explicitly. */
    return env_truthy("VSA_REQUIRE_DONOR_E2E") || env_truthy("CI");
}

static bool test_donor_end_to_end(void) {
    if (!file_exists(CAPTURE_SEMANTIC_ENGINE_BIN) || !file_exists(CAPTURE_SEMANTIC_INPUTS) ||
        !file_exists(CAPTURE_SEMANTIC_TIMELOG)) {
        CHECK(!donor_e2e_required(),
            "donor end-to-end fixtures or Release engine binary missing in gate mode");
        fprintf(stderr, "skip - donor end-to-end fixtures or Release engine binary missing\n");
        return true;
    }

    mkdir(CAPTURE_SEMANTIC_OUT_DIR, 0755);
    char artifactPath[4096];
    char runLogPath[4096];
    snprintf(artifactPath, sizeof(artifactPath), "%s/donor-f996.vssnap", CAPTURE_SEMANTIC_OUT_DIR);
    snprintf(runLogPath, sizeof(runLogPath), "%s/donor-run.log", CAPTURE_SEMANTIC_OUT_DIR);
    unlink(artifactPath);

    char saveTemplate[] = "/tmp/capture-semantic-donor-save-XXXXXX";
    char* saveFolder = mkdtemp(saveTemplate);
    CHECK(saveFolder != nullptr, "donor save-folder mkdtemp failed");
    int exitCode = spawn_donor_capture(artifactPath, saveFolder, runLogPath);
    CHECK(exitCode == 0, "donor capture child exit code %d (see %s)", exitCode, runLogPath);
    remove_save_folder(saveFolder);
    CHECK(file_exists(artifactPath), "donor capture artifact missing (see %s)", runLogPath);

    VssnapReader* reader = vssnap_reader_open(artifactPath);
    CHECK(reader != nullptr, "donor artifact failed container validation: %s", vssnap_last_diagnostic());
    CHECK(check_chunk_order_and_presence(reader), "donor artifact chunk order/presence invalid");
    const VssnapMeta* readerMeta = vssnap_reader_meta(reader);
    CHECK(readerMeta->captureFrame == 996, "donor META capture frame %llu != 996",
        (unsigned long long) readerMeta->captureFrame);
    vssnap_reader_close(reader);

    DataWinParserOptions options;
    enable_full_parse(&options);
    char dataWinPath[4096];
    snprintf(dataWinPath, sizeof(dataWinPath), "%s/data.win", CAPTURE_SEMANTIC_DONOR_DIR);
    DataWin* donor = DataWin_parse(dataWinPath, options);
    CHECK(donor != nullptr, "failed to parse donor data.win for semantic validation");
    SemanticSnapshot* snapshot = vssnap_read_semantic(artifactPath, donor);
    CHECK(snapshot != nullptr, "donor vssnap_read_semantic failed: %s", capture_semantic_last_error());
    CHECK(check_snapshot_reencode(snapshot), "donor decoded chunks are not canonical byte-equal");
    CHECK(check_digs_recompute(snapshot), "donor DIGS does not recompute from decoded wire structs");
    CHECK(snapshot->digs->presentMask == UINT32_C(0x1fff),
        "donor DIGS present mask 0x%x != phase-1 mask", snapshot->digs->presentMask);

    /* Richness floor: the donor path must prove it captured real gameplay
     * state rather than an empty-but-well-formed shell. These are floors or
     * donor-data invariants, not incidental implementation details. */
    CHECK(snapshot->inst->frameCount == 996,
        "donor INST frameCount %d != capture frame 996", snapshot->inst->frameCount);
    CHECK(snapshot->inst->instanceCount >= 64,
        "donor live-instance floor too low: %u", snapshot->inst->instanceCount);
    CHECK(snapshot->grph->instanceCount == snapshot->inst->instanceCount,
        "donor GRPH/INST live-instance counts diverge: %u vs %u",
        snapshot->grph->instanceCount, snapshot->inst->instanceCount);
    CHECK(snapshot->grph->stringCount != 0 && snapshot->grph->arrayCount != 0 &&
        snapshot->grph->methodCount != 0 && snapshot->grph->structCount != 0,
        "donor GRPH object tables are degenerate: strings=%u arrays=%u methods=%u structs=%u",
        snapshot->grph->stringCount, snapshot->grph->arrayCount,
        snapshot->grph->methodCount, snapshot->grph->structCount);
    CHECK(snapshot->inst->staticEntryCount != 0,
        "donor static registry is empty");
    CHECK(snapshot->room->runtimeLayerCount != 0,
        "donor current-room runtime layers are empty");
    CHECK(snapshot->room->savedRoomCount == 314 && snapshot->room->savedRoomCount <= donor->room.count,
        "deterministic donor saved-room expectation mismatch: got %u, expected 314 within donor table %u",
        snapshot->room->savedRoomCount, donor->room.count);
    CHECK(snapshot->vspc->present == 1,
        "donor VSPC payload is absent");

    SemanticSnapshot_free(snapshot);
    DataWin_free(donor);
    return true;
}
#else
static bool test_donor_end_to_end(void) {
    fprintf(stderr, "skip - donor end-to-end requires POSIX fork/exec\n");
    return true;
}
#endif

int main(void) {
    struct {
        const char* name;
        bool (*fn)(void);
    } tests[] = {
        {"synthetic_capture_roundtrip", test_synthetic_capture_roundtrip},
        {"quiescence_and_unsupported_hard_fail", test_quiescence_and_unsupported_hard_fail},
        {"digs_excludes_debug_measurement_channels", test_digs_excludes_debug_measurement_channels},
        {"live_runner_array_cycle_walker", test_live_runner_array_cycle_walker},
        {"donor_end_to_end", test_donor_end_to_end},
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
