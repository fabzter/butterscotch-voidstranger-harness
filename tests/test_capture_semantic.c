#include "runner.h"
#include "snapshot/capture_semantic.h"
#include "snapshot/graph.h"
#include "snapshot/vssnap.h"
#include "snapshot/vssnap_json.h"

#include "data_win.h"
#include "gml_array.h"
#include "ini.h"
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
    request.semanticFeatureFlags = UINT64_C(0x20);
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

    if (snapshot->surf != nullptr) {
        vssnap_wire_writer_init(&writer);
        CHECK(vssnap_surf_encode_wire(snapshot->surf, &writer), "SURF re-encode failed");
        CHECK(writer_bytes_equal("SURF", &writer, snapshot->surfBytes, snapshot->surfLen), "SURF byte mismatch");
    }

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

static bool check_chunk_order_and_presence_shape(VssnapReader* reader, bool expectSurf) {
    static const char expected10[10][4] = {
        {'M','E','T','A'}, {'I','N','S','T'}, {'D','S','C','R'}, {'F','I','L','E'},
        {'T','I','M','E'}, {'I','N','P','T'}, {'R','O','O','M'}, {'V','S','P','C'},
        {'D','I','G','S'}, {'G','R','P','H'}
    };
    static const char expected11[11][4] = {
        {'M','E','T','A'}, {'I','N','S','T'}, {'D','S','C','R'}, {'F','I','L','E'},
        {'T','I','M','E'}, {'I','N','P','T'}, {'R','O','O','M'}, {'V','S','P','C'},
        {'D','I','G','S'}, {'S','U','R','F'}, {'G','R','P','H'}
    };
    const char (*expected)[4] = expectSurf ? expected11 : expected10;
    uint32_t expectedCount = expectSurf ? 11u : 10u;
    CHECK(vssnap_reader_chunk_count(reader) == expectedCount,
        "chunk count %u != %u", vssnap_reader_chunk_count(reader), expectedCount);
    for (uint32_t i = 0; i < expectedCount; i++) {
        VssnapChunkInfo info;
        CHECK(vssnap_reader_chunk_info_at(reader, i, &info), "missing directory entry %u", i);
        CHECK(memcmp(info.fourcc, expected[i], 4) == 0,
            "directory[%u] fourcc %.4s != %.4s", i, info.fourcc, expected[i]);
        CHECK(info.schemaVersion == VSSNAP_CHUNK_SCHEMA_VERSION, "%.4s schema version mismatch", info.fourcc);
    }
    VssnapChunkInfo finalInfo;
    CHECK(vssnap_reader_chunk_info_at(reader, expectedCount - 1, &finalInfo), "missing final directory entry");
    CHECK(memcmp(finalInfo.fourcc, "GRPH", 4) == 0, "GRPH is not the physical final chunk");
    return true;
}

static bool check_chunk_order_and_presence(VssnapReader* reader) {
    return check_chunk_order_and_presence_shape(reader, false);
}

static bool check_chunk_order_and_presence_surf(VssnapReader* reader) {
    return check_chunk_order_and_presence_shape(reader, true);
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

#define SURF_TEST_RECORD_WIRE_SIZE 23u
#define SURF_TEST_WIRE_SIZE (8u + (3u * SURF_TEST_RECORD_WIRE_SIZE))

typedef struct {
    bool fail;
    bool nullOnSuccess;
    bool malformed;
} SurfCallbackFixture;

static void write_u32le_at(uint8_t* bytes, size_t offset, uint32_t value) {
    bytes[offset + 0] = (uint8_t) value;
    bytes[offset + 1] = (uint8_t) (value >> 8);
    bytes[offset + 2] = (uint8_t) (value >> 16);
    bytes[offset + 3] = (uint8_t) (value >> 24);
}

static void write_u64le_at(uint8_t* bytes, size_t offset, uint64_t value) {
    for (unsigned i = 0; i < 8; i++) bytes[offset + i] = (uint8_t) (value >> (i * 8u));
}

static uint8_t* copy_test_bytes(const uint8_t* bytes, size_t len) {
    uint8_t* copy = (uint8_t*) malloc(len == 0 ? 1 : len);
    if (copy != nullptr && len != 0) memcpy(copy, bytes, len);
    return copy;
}

static bool write_test_surf_slot_wire(VssnapWireWriter* writer, uint32_t surfaceId,
                                      uint32_t width, uint32_t height, uint8_t present) {
    return vssnap_wire_write_u32(writer, surfaceId) &&
        vssnap_wire_write_u32(writer, width) &&
        vssnap_wire_write_u32(writer, height) &&
        vssnap_wire_write_u64(writer, 0) &&
        vssnap_wire_write_u8(writer, present) &&
        vssnap_wire_write_u8(writer, 0) &&
        vssnap_wire_write_u8(writer, 0);
}

static bool build_test_surf_payload(uint8_t** outBytes, size_t* outLen) {
    VssnapWireWriter writer;
    vssnap_wire_writer_init(&writer);
    bool ok = vssnap_wire_write_u32(&writer, 3) &&
        vssnap_wire_write_u32(&writer, (uint32_t) (int32_t) 2) &&
        write_test_surf_slot_wire(&writer, 0, 640, 360, 1) &&
        write_test_surf_slot_wire(&writer, 1, 0, 0, 0) &&
        write_test_surf_slot_wire(&writer, 2, 320, 240, 1) &&
        !writer.error;
    if (!ok) {
        vssnap_wire_writer_free(&writer);
        return false;
    }
    *outBytes = writer.bytes;
    *outLen = writer.len;
    writer.bytes = nullptr;
    vssnap_wire_writer_free(&writer);
    return true;
}

static bool test_callback_error(CaptureInstancesError* error, const char* message) {
    if (error != nullptr) {
        error->code = CAPTURE_INSTANCES_ERROR_INCONSISTENT_STATE;
        snprintf(error->message, sizeof(error->message), "%s", message);
    }
    return false;
}

static bool synthetic_surface_callback(Runner* runner, void* context,
                                       uint8_t** outBytes, size_t* outLen,
                                       CaptureInstancesError* error) {
    (void) runner;
    if (outBytes == nullptr || outLen == nullptr) {
        return test_callback_error(error, "synthetic SURF callback output arguments are null");
    }
    *outBytes = nullptr;
    *outLen = 0;
    SurfCallbackFixture* fixture = (SurfCallbackFixture*) context;
    if (fixture != nullptr && fixture->fail) {
        return test_callback_error(error, "synthetic surface backend failure");
    }
    if (!build_test_surf_payload(outBytes, outLen)) {
        return test_callback_error(error, "synthetic SURF payload encode failed");
    }
    if (fixture != nullptr && fixture->nullOnSuccess) {
        free(*outBytes);
        *outBytes = nullptr;
        *outLen = 0;
        return true;
    }
    if (fixture != nullptr && fixture->malformed) {
        (*outBytes)[8] = 9; /* first slot surfaceId no longer equals slot index zero */
    }
    return true;
}

static bool synthetic_audio_callback(Runner* runner, void* context,
                                     uint8_t** outBytes, size_t* outLen,
                                     CaptureInstancesError* error) {
    (void) runner;
    (void) context;
    if (outBytes != nullptr) *outBytes = nullptr;
    if (outLen != nullptr) *outLen = 0;
    return test_callback_error(error, "synthetic audio backend must not be representable in Phase 2");
}

static void init_test_surf(VssnapSurf* surf, VssnapSurfSlot slots[3]) {
    memset(slots, 0, sizeof(VssnapSurfSlot) * 3);
    slots[0].surfaceId = 0;
    slots[0].width = 640;
    slots[0].height = 360;
    slots[0].present = 1;
    slots[1].surfaceId = 1;
    slots[2].surfaceId = 2;
    slots[2].width = 320;
    slots[2].height = 240;
    slots[2].present = 1;
    memset(surf, 0, sizeof(*surf));
    surf->slotCount = 3;
    surf->applicationSurfaceId = 2;
    surf->slots = slots;
}

static bool encode_test_surf_payload(uint8_t** outBytes, size_t* outLen) {
    VssnapSurfSlot slots[3];
    VssnapSurf surf;
    init_test_surf(&surf, slots);
    VssnapWireWriter writer;
    vssnap_wire_writer_init(&writer);
    if (!vssnap_surf_encode_wire(&surf, &writer) || writer.error) {
        vssnap_wire_writer_free(&writer);
        return false;
    }
    *outBytes = writer.bytes;
    *outLen = writer.len;
    writer.bytes = nullptr;
    vssnap_wire_writer_free(&writer);
    return true;
}

static bool expect_surf_decode_reject(const uint8_t* bytes, size_t len, const char* needle) {
    VssnapSurf* decoded = nullptr;
    const char* reason = nullptr;
    bool ok = vssnap_surf_decode_wire_ex(bytes, len, &decoded, &reason);
    if (ok) vssnap_surf_free(decoded);
    CHECK(!ok, "malformed SURF payload unexpectedly decoded (expected %s)", needle);
    CHECK(decoded == nullptr, "failed SURF decode leaked an output object");
    CHECK(reason != nullptr && strstr(reason, needle) != nullptr,
        "SURF decode rejection reason %s does not contain %s",
        reason != nullptr ? reason : "(null)", needle);
    return true;
}

static bool test_surf_codec_roundtrip_and_malformed(void) {
    VssnapSurfSlot slots[3];
    VssnapSurf surf;
    init_test_surf(&surf, slots);
    CHECK(vssnap_surf_validate_wire_shape(&surf) == nullptr, "valid SURF shape rejected");

    uint8_t* canonical = nullptr;
    size_t canonicalLen = 0;
    CHECK(encode_test_surf_payload(&canonical, &canonicalLen), "valid SURF encode failed");
    CHECK(canonicalLen == SURF_TEST_WIRE_SIZE,
        "SURF wire length %zu != fixed fixture length %u", canonicalLen, SURF_TEST_WIRE_SIZE);

    VssnapSurf* decoded = nullptr;
    const char* reason = nullptr;
    CHECK(vssnap_surf_decode_wire_ex(canonical, canonicalLen, &decoded, &reason),
        "valid SURF decode failed: %s", reason != nullptr ? reason : "(null)");
    CHECK(decoded != nullptr && decoded->slotCount == 3 && decoded->applicationSurfaceId == 2,
        "decoded SURF header mismatch");
    CHECK(decoded->slots[0].surfaceId == 0 && decoded->slots[0].width == 640 &&
        decoded->slots[0].height == 360 && decoded->slots[0].present == 1,
        "decoded SURF slot zero mismatch");
    CHECK(decoded->slots[1].surfaceId == 1 && decoded->slots[1].present == 0 &&
        decoded->slots[1].width == 0 && decoded->slots[1].height == 0,
        "decoded SURF tombstone mismatch");
    CHECK(decoded->slots[2].surfaceId == 2 && decoded->slots[2].width == 320 &&
        decoded->slots[2].height == 240 && decoded->slots[2].present == 1,
        "decoded SURF slot two mismatch");

    VssnapWireWriter reencoded;
    vssnap_wire_writer_init(&reencoded);
    CHECK(vssnap_surf_encode_wire(decoded, &reencoded), "decoded SURF re-encode failed");
    CHECK(writer_bytes_equal("SURF", &reencoded, canonical, canonicalLen), "SURF re-encode byte mismatch");
    vssnap_surf_free(decoded);

    VssnapSurf empty;
    memset(&empty, 0, sizeof(empty));
    empty.applicationSurfaceId = -1;
    CHECK(vssnap_surf_validate_wire_shape(&empty) == nullptr, "valid empty SURF table rejected");
    VssnapWireWriter emptyWriter;
    vssnap_wire_writer_init(&emptyWriter);
    CHECK(vssnap_surf_encode_wire(&empty, &emptyWriter), "empty SURF encode failed");
    VssnapSurf* emptyDecoded = nullptr;
    CHECK(vssnap_surf_decode_wire(emptyWriter.bytes, emptyWriter.len, &emptyDecoded) &&
        emptyDecoded != nullptr && emptyDecoded->slotCount == 0 && emptyDecoded->applicationSurfaceId == -1,
        "empty SURF roundtrip mismatch");
    vssnap_surf_free(emptyDecoded);
    vssnap_wire_writer_free(&emptyWriter);

    CHECK(expect_surf_decode_reject(canonical, canonicalLen - 1, "truncated"),
        "truncated SURF rejection mismatch");

    uint8_t* mutation = copy_test_bytes(canonical, canonicalLen + 1);
    CHECK(mutation != nullptr, "trailing mutation allocation failed");
    mutation[canonicalLen] = 0;
    CHECK(expect_surf_decode_reject(mutation, canonicalLen + 1, "trailing"),
        "trailing-byte SURF rejection mismatch");
    free(mutation);

    mutation = copy_test_bytes(canonical, canonicalLen);
    mutation[8] = 1;
    CHECK(expect_surf_decode_reject(mutation, canonicalLen, "surfaceId"),
        "surface-id-index SURF rejection mismatch");
    free(mutation);

    mutation = copy_test_bytes(canonical, canonicalLen);
    mutation[35] = 1; /* tombstone slot 1 width low byte */
    CHECK(expect_surf_decode_reject(mutation, canonicalLen, "tombstone"),
        "tombstone-dimension SURF rejection mismatch");
    free(mutation);

    mutation = copy_test_bytes(canonical, canonicalLen);
    mutation[28] = 2; /* slot 0 present */
    CHECK(expect_surf_decode_reject(mutation, canonicalLen, "bool"),
        "non-bool present SURF rejection mismatch");
    free(mutation);

    mutation = copy_test_bytes(canonical, canonicalLen);
    mutation[29] = 1; /* slot 0 hasPixels */
    CHECK(expect_surf_decode_reject(mutation, canonicalLen, "hasPixels"),
        "hasPixels SURF rejection mismatch");
    free(mutation);

    mutation = copy_test_bytes(canonical, canonicalLen);
    mutation[30] = 1; /* slot 0 mode */
    CHECK(expect_surf_decode_reject(mutation, canonicalLen, "mode"),
        "nonzero-mode SURF rejection mismatch");
    free(mutation);

    mutation = copy_test_bytes(canonical, canonicalLen);
    write_u64le_at(mutation, 20, 1); /* slot 0 pixelPayloadLength */
    CHECK(expect_surf_decode_reject(mutation, canonicalLen, "pixelPayloadLength"),
        "pixel-payload SURF rejection mismatch");
    free(mutation);

    mutation = copy_test_bytes(canonical, canonicalLen);
    write_u32le_at(mutation, 4, 3);
    CHECK(expect_surf_decode_reject(mutation, canonicalLen, "applicationSurfaceId"),
        "out-of-bounds applicationSurfaceId SURF rejection mismatch");
    free(mutation);

    mutation = copy_test_bytes(canonical, canonicalLen);
    write_u32le_at(mutation, 4, (uint32_t) -2);
    CHECK(expect_surf_decode_reject(mutation, canonicalLen, "applicationSurfaceId"),
        "negative applicationSurfaceId SURF rejection mismatch");
    free(mutation);

    mutation = copy_test_bytes(canonical, canonicalLen);
    write_u32le_at(mutation, 4, 1);
    CHECK(expect_surf_decode_reject(mutation, canonicalLen, "applicationSurfaceId"),
        "tombstone applicationSurfaceId SURF rejection mismatch");
    free(mutation);

    mutation = copy_test_bytes(canonical, canonicalLen);
    write_u32le_at(mutation, 4, 0);
    write_u32le_at(mutation, 12, 0);
    write_u32le_at(mutation, 16, 0);
    CHECK(expect_surf_decode_reject(mutation, canonicalLen, "positive dims"),
        "zero-dims applicationSurfaceId SURF rejection mismatch");
    free(mutation);

    uint8_t overCap[8] = {0};
    write_u32le_at(overCap, 0, 65537);
    write_u32le_at(overCap, 4, (uint32_t) -1);
    CHECK(expect_surf_decode_reject(overCap, sizeof(overCap), "cap"),
        "over-cap slotCount SURF rejection mismatch");

    free(canonical);
    return true;
}

static bool add_variant_chunk(VssnapWriter* writer, const char fourcc[4], const uint8_t* bytes, size_t len) {
    return vssnap_writer_add_chunk(writer, fourcc, VSSNAP_CHUNK_SCHEMA_VERSION, bytes, len) == VSSNAP_OK;
}

static bool write_semantic_variant_artifact(const char* path, const SemanticSnapshot* snapshot,
                                            uint64_t featureFlags, bool includeSurf,
                                            bool mutateSurfApplicationId, bool includeAudi) {
    VssnapMeta meta = snapshot->meta;
    meta.semanticFeatureFlags = featureFlags;
    VssnapWriter* writer = vssnap_writer_create(path, &meta);
    if (writer == nullptr) return false;
    uint8_t* surfCopy = nullptr;
    const uint8_t* surfBytes = snapshot->surfBytes;
    size_t surfLen = snapshot->surfLen;
    if (includeSurf && mutateSurfApplicationId) {
        surfCopy = copy_test_bytes(snapshot->surfBytes, snapshot->surfLen);
        if (surfCopy == nullptr || snapshot->surfLen < 8) {
            free(surfCopy);
            vssnap_writer_free(writer);
            return false;
        }
        write_u32le_at(surfCopy, 4, 0);
        surfBytes = surfCopy;
    }
    bool ok = add_variant_chunk(writer, "INST", snapshot->instBytes, snapshot->instLen) &&
        add_variant_chunk(writer, "DSCR", snapshot->dscrBytes, snapshot->dscrLen) &&
        add_variant_chunk(writer, "FILE", snapshot->fileBytes, snapshot->fileLen) &&
        add_variant_chunk(writer, "TIME", snapshot->timeBytes, snapshot->timeLen) &&
        add_variant_chunk(writer, "INPT", snapshot->inptBytes, snapshot->inptLen) &&
        add_variant_chunk(writer, "ROOM", snapshot->roomBytes, snapshot->roomLen) &&
        add_variant_chunk(writer, "VSPC", snapshot->vspcBytes, snapshot->vspcLen) &&
        add_variant_chunk(writer, "DIGS", snapshot->digsBytes, snapshot->digsLen);
    if (ok && includeSurf) ok = add_variant_chunk(writer, "SURF", surfBytes, surfLen);
    if (ok && includeAudi) ok = add_variant_chunk(writer, "AUDI", nullptr, 0);
    if (ok) ok = add_variant_chunk(writer, "GRPH", snapshot->grphBytes, snapshot->grphLen);
    VssnapError commitError = VSSNAP_OK;
    if (ok) commitError = vssnap_writer_commit(writer);
    free(surfCopy);
    vssnap_writer_free(writer);
    return ok && commitError == VSSNAP_OK;
}

static bool write_semantic_grph_before_surf_artifact(const char* path, const SemanticSnapshot* snapshot,
                                                     uint64_t featureFlags) {
    VssnapMeta meta = snapshot->meta;
    meta.semanticFeatureFlags = featureFlags;
    VssnapWriter* writer = vssnap_writer_create(path, &meta);
    if (writer == nullptr) return false;
    bool ok = add_variant_chunk(writer, "INST", snapshot->instBytes, snapshot->instLen) &&
        add_variant_chunk(writer, "DSCR", snapshot->dscrBytes, snapshot->dscrLen) &&
        add_variant_chunk(writer, "FILE", snapshot->fileBytes, snapshot->fileLen) &&
        add_variant_chunk(writer, "TIME", snapshot->timeBytes, snapshot->timeLen) &&
        add_variant_chunk(writer, "INPT", snapshot->inptBytes, snapshot->inptLen) &&
        add_variant_chunk(writer, "ROOM", snapshot->roomBytes, snapshot->roomLen) &&
        add_variant_chunk(writer, "VSPC", snapshot->vspcBytes, snapshot->vspcLen) &&
        add_variant_chunk(writer, "DIGS", snapshot->digsBytes, snapshot->digsLen) &&
        add_variant_chunk(writer, "GRPH", snapshot->grphBytes, snapshot->grphLen) &&
        add_variant_chunk(writer, "SURF", snapshot->surfBytes, snapshot->surfLen);
    VssnapError commitError = VSSNAP_OK;
    if (ok) commitError = vssnap_writer_commit(writer);
    vssnap_writer_free(writer);
    return ok && commitError == VSSNAP_OK;
}

static bool expect_semantic_read_reject(const char* path, const DataWin* donor, const char* needle) {
    SemanticSnapshot* decoded = vssnap_read_semantic(path, donor);
    if (decoded != nullptr) SemanticSnapshot_free(decoded);
    CHECK(decoded == nullptr, "incoherent semantic artifact unexpectedly read (expected %s)", needle);
    CHECK(strstr(capture_semantic_last_error(), needle) != nullptr,
        "semantic read rejection %s does not contain %s", capture_semantic_last_error(), needle);
    return true;
}

static bool check_snapdump_surf_render(const char* artifactPath) {
    FILE* out = tmpfile();
    CHECK(out != nullptr, "tmpfile for snapdump SURF render failed");
    char error[512];
    error[0] = '\0';
    CHECK(vssnap_json_dump_container(artifactPath, "SURF", out, error, sizeof(error)),
        "snapdump SURF render failed: %s", error);
    CHECK(fseek(out, 0, SEEK_END) == 0, "snapdump output seek end failed");
    long size = ftell(out);
    CHECK(size > 0, "snapdump SURF output is empty");
    CHECK(fseek(out, 0, SEEK_SET) == 0, "snapdump output rewind failed");
    char* json = (char*) calloc((size_t) size + 1u, 1);
    CHECK(json != nullptr, "snapdump output allocation failed");
    CHECK(fread(json, 1, (size_t) size, out) == (size_t) size, "snapdump output read failed");
    fclose(out);
    CHECK(strstr(json, "\"status\":\"ok\"") != nullptr, "snapdump SURF decode status is not ok: %s", json);
    CHECK(strstr(json, "no layer-1 decoder") == nullptr, "snapdump still lacks a SURF decoder");
    CHECK(strstr(json, "\"slot_count\":3") != nullptr, "snapdump SURF slot_count missing: %s", json);
    CHECK(strstr(json, "\"application_surface_id\":2") != nullptr,
        "snapdump SURF application_surface_id missing: %s", json);
    CHECK(strstr(json, "\"surface_id\":1") != nullptr && strstr(json, "\"present\":false") != nullptr,
        "snapdump SURF tombstone slot missing: %s", json);
    CHECK(strstr(json, "\"pixel_payload_length\":0") != nullptr,
        "snapdump SURF pixel payload length missing: %s", json);
    free(json);
    return true;
}

static SemanticSnapshot* capture_test_surf_snapshot(SemanticFixture* fixture, CaptureInstancesError* error) {
    fixture->runner.applicationSurfaceId = 2;
    CaptureRequest request = make_request(error);
    request.semanticFeatureFlags = UINT64_C(0x20) | VSSNAP_SEMANTIC_FEATURE_SURFACE_METADATA;
    SurfCallbackFixture surface;
    memset(&surface, 0, sizeof(surface));
    request.surfaceCallback = synthetic_surface_callback;
    request.surfaceCallbackContext = &surface;
    return Runner_captureSemantic(&fixture->runner, &request);
}

static bool test_surf_capture_roundtrip(void) {
    SemanticFixture fixture;
    CHECK(fixture_init(&fixture), "fixture initialization failed");
    CaptureInstancesError error = {0};
    SemanticSnapshot* snapshot = capture_test_surf_snapshot(&fixture, &error);
    CHECK(snapshot != nullptr, "SURF semantic capture failed: %s", error.message);
    CHECK((snapshot->meta.semanticFeatureFlags & VSSNAP_SEMANTIC_FEATURE_SURFACE_METADATA) != 0,
        "SURF capture feature bit missing");
    CHECK(snapshot->surf != nullptr && snapshot->surfBytes != nullptr,
        "SURF capture did not retain decoded and canonical payloads");
    CHECK(snapshot->surfLen == SURF_TEST_WIRE_SIZE,
        "captured SURF length %zu != %u", snapshot->surfLen, SURF_TEST_WIRE_SIZE);
    CHECK(snapshot->surf->slotCount == 3 && snapshot->surf->applicationSurfaceId == 2,
        "captured SURF header mismatch");
    CHECK(snapshot->surf->applicationSurfaceId == snapshot->inst->applicationSurfaceId,
        "captured SURF/INST applicationSurfaceId mismatch");

    char pathTemplate[] = "/tmp/capture-semantic-surf-XXXXXX";
    char* dir = mkdtemp(pathTemplate);
    CHECK(dir != nullptr, "mkdtemp SURF failed");
    char artifactPath[4096];
    snprintf(artifactPath, sizeof(artifactPath), "%s/surf.vssnap", dir);
    CHECK(vssnap_write_semantic(artifactPath, snapshot),
        "SURF vssnap_write_semantic failed: %s", capture_semantic_last_error());

    VssnapReader* reader = vssnap_reader_open(artifactPath);
    CHECK(reader != nullptr, "SURF container failed reader validation: %s", vssnap_last_diagnostic());
    CHECK(check_chunk_order_and_presence_surf(reader), "SURF chunk order/presence validation failed");
    uint8_t* surfPayload = nullptr;
    size_t surfPayloadLen = 0;
    uint32_t surfSchema = 0;
    CHECK(vssnap_reader_chunk(reader, "SURF", &surfPayload, &surfPayloadLen, &surfSchema) == VSSNAP_OK,
        "SURF chunk payload missing");
    CHECK(surfSchema == VSSNAP_CHUNK_SCHEMA_VERSION, "SURF schema mismatch");
    CHECK(surfPayloadLen == snapshot->surfLen && memcmp(surfPayload, snapshot->surfBytes, surfPayloadLen) == 0,
        "SURF payload bytes differ in container");
    free(surfPayload);
    vssnap_reader_close(reader);

    SemanticSnapshot* reread = vssnap_read_semantic(artifactPath, &fixture.dw);
    CHECK(reread != nullptr, "SURF vssnap_read_semantic failed: %s", capture_semantic_last_error());
    CHECK(reread->surf != nullptr && reread->surf->applicationSurfaceId == reread->inst->applicationSurfaceId,
        "reread SURF/INST applicationSurfaceId mismatch");
    CHECK(reread->surfLen == snapshot->surfLen &&
        memcmp(reread->surfBytes, snapshot->surfBytes, reread->surfLen) == 0,
        "SURF bytes differ across write/read");
    CHECK(check_snapshot_reencode(reread), "reread SURF artifact is not canonical byte-equal");
    CHECK(check_digs_recompute(reread), "SURF artifact DIGS recompute mismatch");
    CHECK((reread->digs->presentMask & 0x1fffu) == 0x1fffu,
        "SURF artifact changed DIGS phase-1 present mask: 0x%x", reread->digs->presentMask);
    CHECK(check_snapdump_surf_render(artifactPath), "snapdump SURF render assertions failed");

    SemanticSnapshot_free(reread);
    SemanticSnapshot_free(snapshot);
    unlink(artifactPath);
    rmdir(dir);
    fixture_free(&fixture);
    return true;
}

static bool test_surf_capture_callback_coherence(void) {
    SemanticFixture fixture;
    CHECK(fixture_init(&fixture), "fixture initialization failed");
    CaptureInstancesError error = {0};
    CaptureRequest request;
    SurfCallbackFixture surface;
    SemanticSnapshot* snapshot = nullptr;

    memset(&surface, 0, sizeof(surface));
    memset(&error, 0, sizeof(error));
    request = make_request(&error);
    request.surfaceCallback = synthetic_surface_callback;
    request.surfaceCallbackContext = &surface;
    snapshot = Runner_captureSemantic(&fixture.runner, &request);
    CHECK(snapshot == nullptr, "bit0-clear capture with a surface callback unexpectedly succeeded");
    CHECK(strstr(error.message, "surface feature-bit coherence") != nullptr,
        "bit0-clear/callback failure is not a named coherence error: %s", error.message);

    memset(&error, 0, sizeof(error));
    request = make_request(&error);
    request.semanticFeatureFlags |= VSSNAP_SEMANTIC_FEATURE_SURFACE_METADATA;
    snapshot = Runner_captureSemantic(&fixture.runner, &request);
    CHECK(snapshot == nullptr, "bit0-set capture without a surface callback unexpectedly succeeded");
    CHECK(strstr(error.message, "surface feature-bit coherence") != nullptr,
        "bit0-set/null-callback failure is not a named coherence error: %s", error.message);

    memset(&surface, 0, sizeof(surface));
    memset(&error, 0, sizeof(error));
    request = make_request(&error);
    request.semanticFeatureFlags |= VSSNAP_SEMANTIC_FEATURE_SURFACE_METADATA;
    request.surfaceCallback = synthetic_surface_callback;
    request.surfaceCallbackContext = &surface;
    request.audioCallback = synthetic_audio_callback;
    snapshot = Runner_captureSemantic(&fixture.runner, &request);
    CHECK(snapshot == nullptr, "Phase-2 capture with an audio callback unexpectedly succeeded");
    CHECK(strstr(error.message, "audio") != nullptr,
        "audio callback hard-fail does not name audio: %s", error.message);

    memset(&surface, 0, sizeof(surface));
    surface.fail = true;
    memset(&error, 0, sizeof(error));
    request = make_request(&error);
    request.semanticFeatureFlags |= VSSNAP_SEMANTIC_FEATURE_SURFACE_METADATA;
    request.surfaceCallback = synthetic_surface_callback;
    request.surfaceCallbackContext = &surface;
    snapshot = Runner_captureSemantic(&fixture.runner, &request);
    CHECK(snapshot == nullptr, "failing surface callback unexpectedly captured");
    CHECK(strstr(error.message, "synthetic surface backend failure") != nullptr,
        "surface callback failure diagnostic missing: %s", error.message);

    memset(&surface, 0, sizeof(surface));
    surface.nullOnSuccess = true;
    memset(&error, 0, sizeof(error));
    request = make_request(&error);
    request.semanticFeatureFlags |= VSSNAP_SEMANTIC_FEATURE_SURFACE_METADATA;
    request.surfaceCallback = synthetic_surface_callback;
    request.surfaceCallbackContext = &surface;
    snapshot = Runner_captureSemantic(&fixture.runner, &request);
    CHECK(snapshot == nullptr, "null-success surface callback unexpectedly captured");
    CHECK(strstr(error.message, "SURF") != nullptr,
        "null-success surface callback failure does not name SURF: %s", error.message);

    memset(&surface, 0, sizeof(surface));
    surface.malformed = true;
    memset(&error, 0, sizeof(error));
    request = make_request(&error);
    request.semanticFeatureFlags |= VSSNAP_SEMANTIC_FEATURE_SURFACE_METADATA;
    request.surfaceCallback = synthetic_surface_callback;
    request.surfaceCallbackContext = &surface;
    snapshot = Runner_captureSemantic(&fixture.runner, &request);
    CHECK(snapshot == nullptr, "malformed surface callback bytes unexpectedly captured");
    CHECK(strstr(error.message, "SURF") != nullptr,
        "malformed surface callback failure does not name SURF: %s", error.message);

    fixture_free(&fixture);
    return true;
}

static bool test_surf_artifact_coherence(void) {
    SemanticFixture fixture;
    CHECK(fixture_init(&fixture), "fixture initialization failed");
    CaptureInstancesError error = {0};
    SemanticSnapshot* snapshot = capture_test_surf_snapshot(&fixture, &error);
    CHECK(snapshot != nullptr, "baseline SURF capture failed: %s", error.message);
    uint64_t surfFlags = snapshot->meta.semanticFeatureFlags;
    uint64_t clearFlags = surfFlags & ~VSSNAP_SEMANTIC_FEATURE_SURFACE_METADATA;

    char pathTemplate[] = "/tmp/capture-semantic-surf-coherence-XXXXXX";
    char* dir = mkdtemp(pathTemplate);
    CHECK(dir != nullptr, "mkdtemp SURF coherence failed");
    char mismatchPath[4096];
    char clearWithSurfPath[4096];
    char setWithoutSurfPath[4096];
    char elevenWithoutSurfPath[4096];
    char grphBeforeSurfPath[4096];
    snprintf(mismatchPath, sizeof(mismatchPath), "%s/mismatch.vssnap", dir);
    snprintf(clearWithSurfPath, sizeof(clearWithSurfPath), "%s/clear-with-surf.vssnap", dir);
    snprintf(setWithoutSurfPath, sizeof(setWithoutSurfPath), "%s/set-without-surf.vssnap", dir);
    snprintf(elevenWithoutSurfPath, sizeof(elevenWithoutSurfPath), "%s/eleven-without-surf.vssnap", dir);
    snprintf(grphBeforeSurfPath, sizeof(grphBeforeSurfPath), "%s/grph-before-surf.vssnap", dir);

    CHECK(write_semantic_variant_artifact(mismatchPath, snapshot, surfFlags, true, true, false),
        "failed to write SURF applicationSurfaceId mismatch artifact");
    CHECK(expect_semantic_read_reject(mismatchPath, &fixture.dw, "applicationSurfaceId"),
        "cross-chunk applicationSurfaceId mismatch was not rejected");

    CHECK(write_semantic_variant_artifact(clearWithSurfPath, snapshot, clearFlags, true, false, false),
        "failed to write bit0-clear eleven-chunk artifact");
    CHECK(expect_semantic_read_reject(clearWithSurfPath, &fixture.dw, "bit0"),
        "bit0-clear eleven-chunk artifact was not rejected");

    CHECK(write_semantic_variant_artifact(setWithoutSurfPath, snapshot, surfFlags, false, false, false),
        "failed to write bit0-set ten-chunk artifact");
    CHECK(expect_semantic_read_reject(setWithoutSurfPath, &fixture.dw, "bit0"),
        "bit0-set ten-chunk artifact was not rejected");

    CHECK(write_semantic_variant_artifact(elevenWithoutSurfPath, snapshot, clearFlags, false, false, true),
        "failed to write eleven-chunk no-SURF artifact");
    CHECK(expect_semantic_read_reject(elevenWithoutSurfPath, &fixture.dw, "SURF"),
        "eleven-chunk artifact without SURF was not rejected");

    CHECK(write_semantic_grph_before_surf_artifact(grphBeforeSurfPath, snapshot, surfFlags),
        "failed to write GRPH-before-SURF artifact");
    CHECK(expect_semantic_read_reject(grphBeforeSurfPath, &fixture.dw, "GRPH is not physically final"),
        "GRPH-before-SURF artifact was not rejected");

    SemanticSnapshot_free(snapshot);
    unlink(mismatchPath);
    unlink(clearWithSurfPath);
    unlink(setWithoutSurfPath);
    unlink(elevenWithoutSurfPath);
    unlink(grphBeforeSurfPath);
    rmdir(dir);
    fixture_free(&fixture);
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
    CHECK(snapshot->meta.semanticFeatureFlags == UINT64_C(0x20), "META feature flags mismatch");
    CHECK(snapshot->grph != nullptr && snapshot->inst != nullptr && snapshot->dscr != nullptr &&
        snapshot->file != nullptr && snapshot->time != nullptr && snapshot->inpt != nullptr &&
        snapshot->room != nullptr && snapshot->vspc != nullptr && snapshot->digs != nullptr,
        "decoded semantic snapshot is incomplete");
    CHECK(snapshot->surf == nullptr && snapshot->surfBytes == nullptr && snapshot->surfLen == 0,
        "legacy bit0-clear capture unexpectedly contains SURF");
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


// Scans a run log for a needle; used to pin that hermetic save-area reads
// never hid donor-faithful data during the lane (the positive-list splice is
// load-bearing, not decorative).
static bool log_contains(const char* path, const char* needle) {
    FILE* f = fopen(path, "rb");
    if (f == nullptr) return false;
    fseek(f, 0, SEEK_END);
    long size = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (size <= 0 || size > 64 * 1024 * 1024) {
        fclose(f);
        return false;
    }
    char* buf = (char*) malloc((size_t) size + 1);
    if (buf == nullptr) {
        fclose(f);
        return false;
    }
    size_t got = fread(buf, 1, (size_t) size, f);
    fclose(f);
    buf[got] = '\0';
    bool found = strstr(buf, needle) != nullptr;
    free(buf);
    return found;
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
            // Donor-faithful positive inventory: every shipped read-only Included
            // File must stay readable or hermetic save-area reads hide it.
            // Mirrored from session/donor.py DONOR_BUNDLE_INCLUDE_FILES;
            // test_donor_inventory.py pins this splice against drift.
            (char*) "--bundle-include-file", (char*) "voidstranger_data.csv",
            (char*) "--bundle-include-file", (char*) "audiogroup1.dat",
            (char*) "--bundle-include-file", (char*) "audiogroup2.dat",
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
    CHECK(!log_contains(runLogPath, "hiding bundle file"),
          "donor capture run hid bundle files the game reads - the "
          "--bundle-include-file positive-list splice is missing or incomplete "
          "(see %s)",
          runLogPath);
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

static bool test_file_capture_open_handle_refusal(void) {
    // Review Focus #4(c): open text/binary file handles and active file_find
    // enumerations are ephemeral host resources with no wire representation,
    // so semantic capture must hard-fail rather than silently drop them.
    SemanticFixture fixture;
    CaptureInstancesError error = {0};
    CaptureRequest request;
    SemanticSnapshot* snapshot = nullptr;

    CHECK(fixture_init(&fixture), "fixture initialization failed");
    fixture.runner.openTextFiles[0].isOpen = true;
    memset(&error, 0, sizeof(error));
    request = make_request(&error);
    snapshot = Runner_captureSemantic(&fixture.runner, &request);
    CHECK(snapshot == nullptr, "capture with an open text file unexpectedly succeeded");
    CHECK(strstr(error.message, "openTextFiles") != nullptr,
        "text-file refusal does not name the resource family: %s", error.message);
    fixture.runner.openTextFiles[0].isOpen = false;
    fixture_free(&fixture);

    CHECK(fixture_init(&fixture), "fixture reinitialization failed");
    fixture.runner.openBinaryFiles[1].isOpen = true;
    memset(&error, 0, sizeof(error));
    request = make_request(&error);
    snapshot = Runner_captureSemantic(&fixture.runner, &request);
    CHECK(snapshot == nullptr, "capture with an open binary file unexpectedly succeeded");
    CHECK(strstr(error.message, "openBinaryFiles") != nullptr,
        "binary-file refusal does not name the resource family: %s", error.message);
    fixture.runner.openBinaryFiles[1].isOpen = false;
    fixture_free(&fixture);

    CHECK(fixture_init(&fixture), "fixture reinitialization failed");
    arrput(fixture.runner.fileFindResults, safeStrdup("matched.txt"));
    fixture.runner.fileFindPosition = 0;
    memset(&error, 0, sizeof(error));
    request = make_request(&error);
    snapshot = Runner_captureSemantic(&fixture.runner, &request);
    CHECK(snapshot == nullptr, "capture with an active file_find enumeration unexpectedly succeeded");
    CHECK(strstr(error.message, "file_find") != nullptr,
        "file_find refusal does not name the resource family: %s", error.message);
    free(fixture.runner.fileFindResults[0]);
    arrfree(fixture.runner.fileFindResults);
    fixture.runner.fileFindResults = nullptr;
    fixture_free(&fixture);

    // Review Focus #4(a) capture half: a dirty currentIni serializes in-memory
    // state without flushing it to disk - the dirty flag must survive capture
    // and the serialized FILE chunk must carry it.
    CHECK(fixture_init(&fixture), "fixture reinitialization failed");
    fixture.runner.currentIni = Ini_parse("[current]\n");
    CHECK(fixture.runner.currentIni != nullptr, "INI fixture parse failed");
    Ini_setString(fixture.runner.currentIni, "current", "key", "live");
    fixture.runner.currentIniPath = safeStrdup("current.ini");
    fixture.runner.currentIniDirty = true;
    memset(&error, 0, sizeof(error));
    request = make_request(&error);
    snapshot = Runner_captureSemantic(&fixture.runner, &request);
    CHECK(snapshot != nullptr, "capture with dirty currentIni failed: %s", error.message);
    CHECK(fixture.runner.currentIniDirty,
        "capture flushed/cleared the live dirty flag (capture must be side-effect free)");
    CHECK(snapshot->file != nullptr && snapshot->file->current.present == 1 &&
        snapshot->file->current.dirty == 1,
        "serialized FILE chunk does not carry the dirty in-memory state");
    CHECK(snapshot->file->current.ini.sectionCount == 1 &&
        snapshot->file->current.ini.sections[0].keyCount == 1 &&
        strcmp(snapshot->file->current.ini.sections[0].keys[0].value, "live") == 0,
        "serialized FILE chunk payload mismatch");
    SemanticSnapshot_free(snapshot);
    free((void*) fixture.runner.currentIniPath);
    fixture.runner.currentIniPath = nullptr;
    fixture_free(&fixture);
    return true;
}

int main(void) {
    struct {
        const char* name;
        bool (*fn)(void);
    } tests[] = {
        {"surf_codec_roundtrip_and_malformed", test_surf_codec_roundtrip_and_malformed},
        {"surf_capture_roundtrip", test_surf_capture_roundtrip},
        {"surf_capture_callback_coherence", test_surf_capture_callback_coherence},
        {"surf_artifact_coherence", test_surf_artifact_coherence},
        {"synthetic_capture_roundtrip", test_synthetic_capture_roundtrip},
        {"quiescence_and_unsupported_hard_fail", test_quiescence_and_unsupported_hard_fail},
        {"digs_excludes_debug_measurement_channels", test_digs_excludes_debug_measurement_channels},
        {"live_runner_array_cycle_walker", test_live_runner_array_cycle_walker},
        {"file_capture_open_handle_refusal", test_file_capture_open_handle_refusal},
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
