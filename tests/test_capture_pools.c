// P1b Phase-1 Task-4 capture/codec tests. Written before the implementation
// target exists as the TDD red step.

#include "runner.h"
#include "snapshot/capture_pools.h"
#include "snapshot/capture_file.h"
#include "snapshot/capture_time.h"
#include "snapshot/capture_input.h"
#include "snapshot/capture_layers.h"
#include "snapshot/capture_vspc.h"
#include "snapshot/graph.h"
#include "snapshot/vssnap.h"
#include "d3d_state.h"

#include "gml_array.h"
#include "instance.h"
#include "int_rvalue_hashmap.h"
#include "log.h"
#include "stb_ds.h"
#include "vm.h"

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

static char* copy_string(const char* string) {
    size_t len = strlen(string);
    char* out = (char*) malloc(len + 1);
    memcpy(out, string, len + 1);
    return out;
}

static VssnapWireRValue wire_real(double value) {
    VssnapWireRValue out = {0};
    out.type = VSSNAP_WIRE_RVALUE_REAL;
    out.gmlStackType = VSSNAP_WIRE_GML_TYPE_DOUBLE;
    out.real = value;
    return out;
}

static VssnapWireRValue wire_i32(int32_t value) {
    VssnapWireRValue out = {0};
    out.type = VSSNAP_WIRE_RVALUE_INT32;
    out.gmlStackType = VSSNAP_WIRE_GML_TYPE_INT32;
    out.int32 = value;
    return out;
}

static bool encode_decode_dscr(VssnapDscr* value, VssnapDscr** outDecoded, uint8_t** outBytes, size_t* outLen) {
    VssnapWireWriter writer;
    vssnap_wire_writer_init(&writer);
    if (!vssnap_dscr_encode_wire(value, &writer) || writer.error) {
        vssnap_wire_writer_free(&writer);
        return false;
    }
    if (!vssnap_dscr_decode_wire(writer.bytes, writer.len, outDecoded)) {
        vssnap_wire_writer_free(&writer);
        return false;
    }
    *outBytes = writer.bytes;
    *outLen = writer.len;
    return true;
}

static bool reencode_equal_dscr(VssnapDscr* decoded, const uint8_t* bytes, size_t len) {
    VssnapWireWriter writer;
    vssnap_wire_writer_init(&writer);
    bool ok = vssnap_dscr_encode_wire(decoded, &writer) && !writer.error &&
        writer.len == len && memcmp(writer.bytes, bytes, len) == 0;
    vssnap_wire_writer_free(&writer);
    return ok;
}

static bool test_dscr_wire_roundtrip(void) {
    VssnapDscr value = {0};
    value.dsListCount = 2;
    value.dsLists = (VssnapDscrRValuePoolSlot*) calloc(2, sizeof(*value.dsLists));
    value.dsLists[0].itemCount = 2;
    value.dsLists[0].items = (VssnapWireRValue*) calloc(2, sizeof(VssnapWireRValue));
    value.dsLists[0].items[0] = wire_real(1.25);
    value.dsLists[0].items[1] = wire_i32(-4);
    value.dsLists[1].freed = 1;

    value.dsQueueCount = 1;
    value.dsQueues = (VssnapDscrRValuePoolSlot*) calloc(1, sizeof(*value.dsQueues));
    value.dsQueues[0].itemCount = 1;
    value.dsQueues[0].items = (VssnapWireRValue*) calloc(1, sizeof(VssnapWireRValue));
    value.dsQueues[0].items[0] = wire_real(2.5);

    value.dsStackCount = 1;
    value.dsStacks = (VssnapDscrRValuePoolSlot*) calloc(1, sizeof(*value.dsStacks));
    value.dsStacks[0].freed = 1;

    value.dsPriorityCount = 1;
    value.dsPriorities = (VssnapDscrDsPrioritySlot*) calloc(1, sizeof(*value.dsPriorities));
    value.dsPriorities[0].itemCount = 2;
    value.dsPriorities[0].items = (VssnapDscrDsPriorityItem*) calloc(2, sizeof(VssnapDscrDsPriorityItem));
    value.dsPriorities[0].items[0].depth = -3.5;
    value.dsPriorities[0].items[0].item = wire_i32(10);
    value.dsPriorities[0].items[1].depth = 8.25;
    value.dsPriorities[0].items[1].item = wire_real(20.0);

    value.dsGridCount = 2;
    value.dsGrids = (VssnapDscrDsGridSlot*) calloc(2, sizeof(*value.dsGrids));
    value.dsGrids[0].freed = 1;
    value.dsGrids[1].width = 2;
    value.dsGrids[1].height = 2;
    value.dsGrids[1].cellCount = 4;
    value.dsGrids[1].cells = (VssnapWireRValue*) calloc(4, sizeof(VssnapWireRValue));
    for (int i = 0; i < 4; i++) value.dsGrids[1].cells[i] = wire_i32(i + 1);

    value.dsMapCount = 2;
    value.dsMaps = (VssnapDscrDsMapSlot*) calloc(2, sizeof(*value.dsMaps));
    value.dsMaps[1].entryCount = 2;
    value.dsMaps[1].entries = (VssnapDscrDsMapEntry*) calloc(2, sizeof(VssnapDscrDsMapEntry));
    value.dsMaps[1].entries[0].key = copy_string("z-first-in-table");
    value.dsMaps[1].entries[0].keyLength = (uint32_t) strlen(value.dsMaps[1].entries[0].key);
    value.dsMaps[1].entries[0].value = wire_real(30.0);
    value.dsMaps[1].entries[1].key = copy_string("a-first-in-table");
    value.dsMaps[1].entries[1].keyLength = (uint32_t) strlen(value.dsMaps[1].entries[1].key);
    value.dsMaps[1].entries[1].value = wire_i32(31);

    value.bufferCount = 2;
    value.buffers = (VssnapDscrBufferSlot*) calloc(2, sizeof(*value.buffers));
    value.buffers[0].isValid = 1;
    value.buffers[0].size = 5;
    value.buffers[0].position = 3;
    value.buffers[0].usedSize = 4;
    value.buffers[0].alignment = 2;
    value.buffers[0].type = 1;
    value.buffers[0].byteLength = 5;
    value.buffers[0].bytes = (uint8_t*) malloc(5);
    memcpy(value.buffers[0].bytes, "abcde", 5);
    value.buffers[1].isValid = 0;
    value.buffers[1].size = 8;
    value.buffers[1].position = 7;
    value.buffers[1].usedSize = 6;
    value.buffers[1].alignment = 4;
    value.buffers[1].type = 2;

    value.mpGridCount = 2;
    value.mpGrids = (VssnapDscrMpGridSlot*) calloc(2, sizeof(*value.mpGrids));
    value.mpGrids[0].inUse = 0;
    value.mpGrids[1].inUse = 1;
    value.mpGrids[1].left = 1.5;
    value.mpGrids[1].top = -2.5;
    value.mpGrids[1].hcells = 2;
    value.mpGrids[1].vcells = 3;
    value.mpGrids[1].cellWidth = 8.0;
    value.mpGrids[1].cellHeight = 4.0;
    value.mpGrids[1].cellCount = 6;
    value.mpGrids[1].cells = (uint8_t*) malloc(6);
    uint8_t mpBytes[6] = {0, 1, 0, 1, 1, 0};
    memcpy(value.mpGrids[1].cells, mpBytes, 6);

    VssnapDscr* decoded = nullptr;
    uint8_t* bytes = nullptr;
    size_t len = 0;
    CHECK(encode_decode_dscr(&value, &decoded, &bytes, &len), "DSCR valid wire shape encode/decode failed");
    CHECK(reencode_equal_dscr(decoded, bytes, len), "DSCR decode/re-encode is not byte equal");
    CHECK(decoded->dsListCount == 2 && decoded->dsLists[1].freed == 1 && decoded->dsLists[1].itemCount == 0,
        "DSCR dsList tombstone position did not round-trip exactly");
    CHECK(decoded->dsMapCount == 2 && decoded->dsMaps[0].entryCount == 0 && decoded->dsMaps[1].entryCount == 2,
        "DSCR dsMap append-only nullptr slot semantics did not round-trip");
    CHECK(strcmp(decoded->dsMaps[1].entries[0].key, "z-first-in-table") == 0 &&
        strcmp(decoded->dsMaps[1].entries[1].key, "a-first-in-table") == 0,
        "DSCR dsMap exact stb_ds table order was not preserved");
    CHECK(decoded->buffers[0].position == 3 && decoded->buffers[0].usedSize == 4 &&
        decoded->buffers[0].byteLength == 5 && memcmp(decoded->buffers[0].bytes, "abcde", 5) == 0 &&
        decoded->buffers[1].byteLength == 0,
        "DSCR buffer bytes/position/usedSize/tombstone invariants did not round-trip");
    CHECK(decoded->mpGrids[1].cellCount == 6 && memcmp(decoded->mpGrids[1].cells, mpBytes, 6) == 0,
        "DSCR mp-grid cell bytes did not round-trip");

    // Duplicate keys are malformed even though stb_ds itself cannot normally
    // represent them; decode must name the hard failure rather than collapse.
    size_t firstKeyOffset = 0;
    bool found = false;
    for (size_t i = 0; i + 16 < len; i++) {
        if (memcmp(bytes + i, "z-first-in-table", 16) == 0) {
            firstKeyOffset = i;
            found = true;
            break;
        }
    }
    CHECK(found, "DSCR test fixture could not locate first serialized key");
    memcpy(bytes + firstKeyOffset, "a-first-in-table", 16);
    VssnapDscr* duplicateDecode = nullptr;
    const char* duplicateReason = nullptr;
    CHECK(!vssnap_dscr_decode_wire_ex(bytes, len, &duplicateDecode, &duplicateReason) && duplicateDecode == nullptr,
        "DSCR duplicate ds_map key on decode did not hard-fail");
    CHECK(duplicateReason != nullptr && strcmp(duplicateReason, "duplicate ds_map key") == 0,
        "DSCR duplicate-key failure reason mismatch: %s", duplicateReason != nullptr ? duplicateReason : "(null)");

    free(bytes);
    vssnap_dscr_free(decoded);
    // Manual fixture cleanup. Values are POD wire references; strings are the only owned entries.
    free(value.dsLists[0].items); free(value.dsLists[1].items); free(value.dsLists);
    free(value.dsQueues[0].items); free(value.dsQueues);
    free(value.dsStacks);
    free(value.dsPriorities[0].items); free(value.dsPriorities);
    free(value.dsGrids[1].cells); free(value.dsGrids);
    free(value.dsMaps[1].entries[0].key); free(value.dsMaps[1].entries[1].key); free(value.dsMaps[1].entries); free(value.dsMaps);
    free(value.buffers[0].bytes); free(value.buffers);
    free(value.mpGrids[1].cells); free(value.mpGrids);
    return true;
}

static void write_test_file_state_wire(VssnapWireWriter* writer, uint8_t present, uint8_t dirty, uint8_t pathPresent) {
    vssnap_wire_write_u8(writer, present);
    vssnap_wire_write_u8(writer, dirty);
    vssnap_wire_write_u8(writer, pathPresent);
    if (pathPresent) {
        vssnap_wire_write_u32(writer, 1);
        vssnap_wire_write_bytes(writer, "x", 1);
    } else {
        vssnap_wire_write_u32(writer, 0);
    }
    vssnap_wire_write_u32(writer, 0); // INI sectionCount
}

static bool test_file_time_input_wire_roundtrip(void) {
    VssnapFile file = {0};
    file.current.present = 1;
    file.current.dirty = 1;
    file.current.pathPresent = 1;
    file.current.path = copy_string("save.ini");
    file.current.pathLength = 8;
    file.current.ini.sectionCount = 2;
    file.current.ini.sections = (VssnapFileIniSection*) calloc(2, sizeof(VssnapFileIniSection));
    file.current.ini.sections[0].name = copy_string("z-section");
    file.current.ini.sections[0].nameLength = 9;
    file.current.ini.sections[0].keyCount = 2;
    file.current.ini.sections[0].keys = (VssnapFileIniKey*) calloc(2, sizeof(VssnapFileIniKey));
    file.current.ini.sections[0].keys[0].key = copy_string("b");
    file.current.ini.sections[0].keys[0].keyLength = 1;
    file.current.ini.sections[0].keys[0].value = copy_string("2");
    file.current.ini.sections[0].keys[0].valueLength = 1;
    file.current.ini.sections[0].keys[1].key = copy_string("a");
    file.current.ini.sections[0].keys[1].keyLength = 1;
    file.current.ini.sections[0].keys[1].value = copy_string("1");
    file.current.ini.sections[0].keys[1].valueLength = 1;
    file.current.ini.sections[1].name = copy_string("empty");
    file.current.ini.sections[1].nameLength = 5;
    file.cached.present = 1;
    file.cached.pathPresent = 1;
    file.cached.path = copy_string("cache.ini");
    file.cached.pathLength = 9;

    VssnapWireWriter writer;
    vssnap_wire_writer_init(&writer);
    CHECK(vssnap_file_encode_wire(&file, &writer) && !writer.error, "FILE valid wire encode failed");
    VssnapFile* decodedFile = nullptr;
    CHECK(vssnap_file_decode_wire(writer.bytes, writer.len, &decodedFile), "FILE decode failed");
    CHECK(decodedFile->current.dirty == 1 && decodedFile->current.ini.sectionCount == 2 &&
        strcmp(decodedFile->current.ini.sections[0].name, "z-section") == 0 &&
        strcmp(decodedFile->current.ini.sections[0].keys[0].key, "b") == 0 &&
        strcmp(decodedFile->current.ini.sections[0].keys[1].key, "a") == 0,
        "FILE dirty flag or exact IniFile array order did not survive");
    vssnap_file_free(decodedFile);
    vssnap_wire_writer_free(&writer);

    // An absent current/cached INI must not carry path identity. Encode fails
    // at validation, and hand-built wire bytes with the same impossible shape
    // fail decode validation too.
    VssnapFile absentWithPath = {0};
    absentWithPath.current.present = 0;
    absentWithPath.current.dirty = 1; // legal residual bit; path is the illegal part
    absentWithPath.current.pathPresent = 1;
    absentWithPath.current.path = copy_string("x");
    absentWithPath.current.pathLength = 1;
    CHECK(vssnap_file_validate_wire_shape(&absentWithPath) != nullptr,
        "absent current FILE state with pathPresent did not fail validation");
    VssnapWireWriter invalidEncodeWriter;
    vssnap_wire_writer_init(&invalidEncodeWriter);
    CHECK(!vssnap_file_encode_wire(&absentWithPath, &invalidEncodeWriter),
        "absent current FILE state with pathPresent did not fail encode");
    vssnap_wire_writer_free(&invalidEncodeWriter);
    free(absentWithPath.current.path);

    vssnap_wire_writer_init(&invalidEncodeWriter);
    write_test_file_state_wire(&invalidEncodeWriter, 0, 1, 1); // current: absent, dirty, impossible path
    write_test_file_state_wire(&invalidEncodeWriter, 0, 0, 0); // cached
    vssnap_wire_write_u32(&invalidEncodeWriter, 0);
    VssnapFile* invalidDecoded = nullptr;
    CHECK(!vssnap_file_decode_wire(invalidEncodeWriter.bytes, invalidEncodeWriter.len, &invalidDecoded) && invalidDecoded == nullptr,
        "wire absent current FILE state with pathPresent did not fail decode");
    vssnap_wire_writer_free(&invalidEncodeWriter);

    absentWithPath.current.pathPresent = 0;
    absentWithPath.current.dirty = 0;
    absentWithPath.cached.present = 0;
    absentWithPath.cached.pathPresent = 1;
    absentWithPath.cached.path = copy_string("x");
    absentWithPath.cached.pathLength = 1;
    CHECK(vssnap_file_validate_wire_shape(&absentWithPath) != nullptr,
        "absent cached FILE state with pathPresent did not fail validation");
    free(absentWithPath.cached.path);

    vssnap_wire_writer_init(&invalidEncodeWriter);
    write_test_file_state_wire(&invalidEncodeWriter, 0, 0, 0); // current
    write_test_file_state_wire(&invalidEncodeWriter, 0, 0, 1); // cached: absent, impossible path
    vssnap_wire_write_u32(&invalidEncodeWriter, 0);
    invalidDecoded = nullptr;
    CHECK(!vssnap_file_decode_wire(invalidEncodeWriter.bytes, invalidEncodeWriter.len, &invalidDecoded) && invalidDecoded == nullptr,
        "wire absent cached FILE state with pathPresent did not fail decode");
    vssnap_wire_writer_free(&invalidEncodeWriter);

    VssnapTime timeValue = {0};
    timeValue.deltaTime = 16666.6666667;
    timeValue.osTimeMs = 1765000000123.25;
    timeValue.sessionTimeNanos = UINT64_C(123456789012345);
    for (int i = 0; i < 16; i++) timeValue.randomState[i] = 0x10000000u + (uint32_t) i;
    timeValue.randomIndex = 7;
    timeValue.initialRandomSeed = 0xdeadbeefu;
    timeValue.randomizeEntropyEnabled = 1;
    timeValue.gameSpeedOverride = 60.0;
    timeValue.fps = 59.75;
    timeValue.fpsReal = 61.25;
    vssnap_wire_writer_init(&writer);
    CHECK(vssnap_time_encode_wire(&timeValue, &writer) && !writer.error, "TIME valid wire encode failed");
    VssnapTime* decodedTime = nullptr;
    CHECK(vssnap_time_decode_wire(writer.bytes, writer.len, &decodedTime), "TIME decode failed");
    CHECK(decodedTime->randomIndex == 7 && decodedTime->randomState[15] == 0x1000000fu &&
        decodedTime->initialRandomSeed == 0xdeadbeefu && decodedTime->fpsReal == 61.25,
        "TIME RNG lane/index/entropy provenance did not round-trip exactly");
    vssnap_time_free(decodedTime);
    vssnap_wire_writer_free(&writer);

    VssnapInpt input = {0};
    input.keyboard.keyDown[39] = 1;
    input.keyboard.keyPressed[39] = 1;
    input.keyboard.keyReleased[38] = 1;
    input.keyboard.keyMap[39] = 37;
    input.keyboard.lastKey = 39;
    input.keyboard.lastNonSaveStateKey = 39;
    input.keyboard.lastChar[0] = 'x';
    input.keyboard.stringLength = 3;
    input.keyboard.string = copy_string("abc");
    input.mouse.screenX = 10.5;
    input.mouse.screenY = 20.25;
    input.mouse.normalizedX = 0.25;
    input.mouse.normalizedY = 0.75;
    input.mouse.roomX = 33.0;
    input.mouse.roomY = 44.0;
    input.mouse.buttonDown[0] = 1;
    input.mouse.buttonPressed[1] = 1;
    input.mouse.wheelUp = 1;
    input.mouse.currentButton = 1;
    input.mouse.lastButton = 2;
    input.connectedCount = 1;
    input.gamepads[0].connectedPrev = 1;
    input.gamepads[0].connected = 1;
    input.gamepads[0].jid = 4;
    input.gamepads[0].description = copy_string("pad desc");
    input.gamepads[0].descriptionLength = 8;
    input.gamepads[0].guid = copy_string("guid");
    input.gamepads[0].guidLength = 4;
    input.gamepads[0].buttonDown[2] = 1;
    input.gamepads[0].buttonPressed[2] = 1;
    input.gamepads[0].buttonValue[2] = 0.5f;
    input.gamepads[0].axisValue[3] = -0.75f;
    input.gamepads[0].deadzone = 0.2f;
    input.gamepads[0].triggerThreshold = 0.3f;
    vssnap_wire_writer_init(&writer);
    CHECK(vssnap_inpt_encode_wire(&input, &writer) && !writer.error, "INPT valid wire encode failed");
    VssnapInpt* decodedInput = nullptr;
    CHECK(vssnap_inpt_decode_wire(writer.bytes, writer.len, &decodedInput), "INPT decode failed");
    CHECK(decodedInput->keyboard.keyDown[39] == 1 && decodedInput->keyboard.keyMap[39] == 37 &&
        strcmp(decodedInput->keyboard.string, "abc") == 0 && decodedInput->mouse.roomY == 44.0 &&
        decodedInput->gamepads[0].axisValue[3] == -0.75f,
        "INPT keyboard/mouse/gamepad persistent state did not round-trip exactly");
    vssnap_inpt_free(decodedInput);
    vssnap_wire_writer_free(&writer);

    // FILE manual fixture cleanup.
    for (uint32_t si = 0; si < file.current.ini.sectionCount; si++) {
        for (uint32_t ki = 0; ki < file.current.ini.sections[si].keyCount; ki++) {
            free(file.current.ini.sections[si].keys[ki].key);
            free(file.current.ini.sections[si].keys[ki].value);
        }
        free(file.current.ini.sections[si].keys);
        free(file.current.ini.sections[si].name);
    }
    free(file.current.ini.sections);
    free(file.current.path);
    free(file.cached.path);
    free(input.keyboard.string);
    free(input.gamepads[0].description);
    free(input.gamepads[0].guid);
    return true;
}

static bool test_capture_pools_dsmap_scramble(void) {
    Runner runner;
    VMContext vm;
    DataWin dw;
    memset(&runner, 0, sizeof(runner));
    memset(&vm, 0, sizeof(vm));
    memset(&dw, 0, sizeof(dw));
    runner.vmContext = &vm;
    runner.dataWin = &dw;
    vm.runner = &runner;
    vm.dataWin = &dw;

    DsMapEntry* map = nullptr;
    shput(map, copy_string("aaa"), RValue_makeReal(1.0));
    shput(map, copy_string("bbb"), RValue_makeReal(2.0));
    shput(map, copy_string("ccc"), RValue_makeReal(3.0));
    shput(map, copy_string("ddd"), RValue_makeReal(4.0));
    // stb_ds shdel swap-removes, so the observable iteration order is neither
    // insertion order nor sorted order. The wire must preserve exactly this.
    char* doomed = nullptr;
    ptrdiff_t doomedIndex = shgeti(map, "bbb");
    CHECK(doomedIndex >= 0, "test ds_map missing key before delete");
    doomed = map[doomedIndex].key;
    RValue_free(&map[doomedIndex].value);
    shdel(map, "bbb");
    free(doomed);
    arrput(runner.dsMapPool, map);

    // Zero-width/zero-height live ds_grids are legal GMS shapes. They carry no
    // cell allocation at all and must not be confused with inconsistent state.
    DsGrid zeroHeightGrid = {0};
    zeroHeightGrid.width = 0;
    zeroHeightGrid.height = 3;
    arrput(runner.dsGridPool, zeroHeightGrid);
    DsGrid zeroWidthGrid = {0};
    zeroWidthGrid.width = 2;
    zeroWidthGrid.height = 0;
    arrput(runner.dsGridPool, zeroWidthGrid);
    DsGrid zeroZeroGrid = {0};
    arrput(runner.dsGridPool, zeroZeroGrid);

    // A valid fixed buffer created from an empty file is exactly size=0,
    // position=0, usedSize=0 with no backing bytes.
    GmlBuffer emptyBuffer = {0};
    emptyBuffer.isValid = true;
    emptyBuffer.alignment = 1;
    emptyBuffer.type = GML_BUFFER_FIXED;
    arrput(runner.gmlBufferPool, emptyBuffer);

    GraphEncoder* encoder = GraphEncoder_create(&vm, &dw);
    CHECK(encoder != nullptr, "GraphEncoder_create failed for DSCR capture");
    uint8_t* bytes = nullptr;
    size_t len = 0;
    CaptureInstancesError error = {0};
    CHECK(capture_pools(&runner, encoder, &bytes, &len, &error), "capture_pools failed: %s", error.message);
    VssnapDscr* decoded = nullptr;
    CHECK(vssnap_dscr_decode_wire(bytes, len, &decoded), "captured DSCR decode failed");
    CHECK(decoded->dsMapCount == 1 && decoded->dsMaps[0].entryCount == (uint32_t) shlen(map),
        "captured dsMap count mismatch after swap-remove scramble");
    for (uint32_t i = 0; i < decoded->dsMaps[0].entryCount; i++) {
        CHECK(strcmp(decoded->dsMaps[0].entries[i].key, map[i].key) == 0,
            "captured dsMap order mismatch at %u after swap-remove: got '%s' expected '%s'",
            i, decoded->dsMaps[0].entries[i].key, map[i].key);
    }
    CHECK(decoded->dsGridCount == 3 &&
        decoded->dsGrids[0].width == 0 && decoded->dsGrids[0].height == 3 &&
        decoded->dsGrids[1].width == 2 && decoded->dsGrids[1].height == 0 &&
        decoded->dsGrids[2].width == 0 && decoded->dsGrids[2].height == 0,
        "zero-dimension dsGrid shapes did not round-trip");
    for (uint32_t i = 0; i < 3; i++) {
        CHECK(decoded->dsGrids[i].freed == 0 && decoded->dsGrids[i].cellCount == 0 && decoded->dsGrids[i].cells == nullptr,
            "zero-dimension dsGrid slot %u did not serialize as zero cells/null payload", i);
    }
    CHECK(decoded->bufferCount == 1 && decoded->buffers[0].isValid == 1 &&
        decoded->buffers[0].size == 0 && decoded->buffers[0].position == 0 && decoded->buffers[0].usedSize == 0 &&
        decoded->buffers[0].byteLength == 0 && decoded->buffers[0].bytes == nullptr,
        "empty-file zero-size buffer did not round-trip exactly");
    CHECK(reencode_equal_dscr(decoded, bytes, len), "captured DSCR re-encode not byte equal");

    vssnap_dscr_free(decoded);
    free(bytes);
    GraphEncoder_free(encoder);
    for (ptrdiff_t i = 0; i < shlen(map); i++) free(map[i].key);
    shfree(map);
    arrfree(runner.dsMapPool);
    arrfree(runner.dsGridPool);
    arrfree(runner.gmlBufferPool);
    return true;
}

static void write_dscr_counts(VssnapWireWriter* writer, uint32_t gridCount, uint32_t bufferCount) {
    vssnap_wire_write_u32(writer, 0); // dsListCount
    vssnap_wire_write_u32(writer, 0); // dsQueueCount
    vssnap_wire_write_u32(writer, 0); // dsStackCount
    vssnap_wire_write_u32(writer, 0); // dsPriorityCount
    vssnap_wire_write_u32(writer, gridCount);
    vssnap_wire_write_u32(writer, 0); // dsMapCount
    vssnap_wire_write_u32(writer, bufferCount);
    vssnap_wire_write_u32(writer, 0); // mpGridCount
    vssnap_wire_write_u32(writer, 0); // reserved0
}

static bool test_dscr_zero_shape_negative_validation(void) {
    // Malformed negative dimensions must survive the full decode path and then
    // fail validation with a named reason (not be reinterpreted as huge u32s).
    VssnapWireWriter writer;
    vssnap_wire_writer_init(&writer);
    write_dscr_counts(&writer, 1, 0);
    vssnap_wire_write_u8(&writer, 0);
    vssnap_wire_write_u32(&writer, (uint32_t)-1);
    vssnap_wire_write_u32(&writer, 1);
    vssnap_wire_write_u64(&writer, 0);
    VssnapDscr* decoded = nullptr;
    const char* reason = nullptr;
    CHECK(!vssnap_dscr_decode_wire_ex(writer.bytes, writer.len, &decoded, &reason) && decoded == nullptr,
        "negative-width dsGrid wire did not hard-fail");
    CHECK(reason != nullptr && strstr(reason, "negative") != nullptr,
        "negative-width dsGrid decode reason mismatch: %s", reason != nullptr ? reason : "(null)");
    vssnap_wire_writer_free(&writer);

    // width*height/cellCount disagreement is malformed even when dimensions are positive.
    vssnap_wire_writer_init(&writer);
    write_dscr_counts(&writer, 1, 0);
    vssnap_wire_write_u8(&writer, 0);
    vssnap_wire_write_u32(&writer, 1);
    vssnap_wire_write_u32(&writer, 1);
    vssnap_wire_write_u64(&writer, 0);
    decoded = nullptr;
    reason = nullptr;
    CHECK(!vssnap_dscr_decode_wire_ex(writer.bytes, writer.len, &decoded, &reason) && decoded == nullptr,
        "cellCount mismatch dsGrid wire did not hard-fail");
    CHECK(reason != nullptr && strstr(reason, "width*height") != nullptr,
        "cellCount mismatch dsGrid decode reason mismatch: %s", reason != nullptr ? reason : "(null)");
    vssnap_wire_writer_free(&writer);

    // Nonzero cellCount with a null cell payload is impossible on a valid wire;
    // validate the decoded-shape fence directly as well.
    VssnapDscr manual = {0};
    VssnapDscrDsGridSlot nullCells = {0};
    nullCells.width = 1;
    nullCells.height = 1;
    nullCells.cellCount = 1;
    manual.dsGridCount = 1;
    manual.dsGrids = &nullCells;
    CHECK(vssnap_dscr_validate_wire_shape(&manual) != nullptr,
        "nonzero dsGrid cellCount/null cells wire shape did not hard-fail validation");
    VssnapWireRValue strayCell = wire_i32(1);
    nullCells.cellCount = 0;
    nullCells.width = 0;
    nullCells.height = 0;
    nullCells.cells = &strayCell;
    CHECK(vssnap_dscr_validate_wire_shape(&manual) != nullptr,
        "zero dsGrid cellCount/nonnull cells wire shape did not hard-fail validation");

    // Negative buffer size is malformed even with a zero byte payload.
    vssnap_wire_writer_init(&writer);
    write_dscr_counts(&writer, 0, 1);
    vssnap_wire_write_u8(&writer, 1);
    vssnap_wire_write_u32(&writer, (uint32_t)-1);
    vssnap_wire_write_u32(&writer, 0);
    vssnap_wire_write_u32(&writer, 0);
    vssnap_wire_write_u32(&writer, 1);
    vssnap_wire_write_u32(&writer, GML_BUFFER_FIXED);
    vssnap_wire_write_u64(&writer, 0);
    decoded = nullptr;
    reason = nullptr;
    CHECK(!vssnap_dscr_decode_wire_ex(writer.bytes, writer.len, &decoded, &reason) && decoded == nullptr,
        "negative-size buffer wire did not hard-fail");
    CHECK(reason != nullptr && strstr(reason, "negative") != nullptr,
        "negative-size buffer decode reason mismatch: %s", reason != nullptr ? reason : "(null)");
    vssnap_wire_writer_free(&writer);

    // Capture-side malformed live shapes are fail-closed before serialization.
    Runner runner;
    VMContext vm;
    DataWin dw;
    memset(&runner, 0, sizeof(runner));
    memset(&vm, 0, sizeof(vm));
    memset(&dw, 0, sizeof(dw));
    runner.vmContext = &vm;
    runner.dataWin = &dw;
    vm.runner = &runner;
    vm.dataWin = &dw;
    DsGrid negativeGrid = {0};
    negativeGrid.width = -1;
    negativeGrid.height = 1;
    arrput(runner.dsGridPool, negativeGrid);
    GraphEncoder* encoder = GraphEncoder_create(&vm, &dw);
    CaptureInstancesError error = {0};
    uint8_t* bytes = nullptr;
    size_t len = 0;
    CHECK(!capture_pools(&runner, encoder, &bytes, &len, &error) && bytes == nullptr,
        "negative-dimension live dsGrid capture did not hard-fail");
    GraphEncoder_free(encoder);
    arrfree(runner.dsGridPool);

    DsGrid missingCells = {0};
    missingCells.width = 1;
    missingCells.height = 1;
    arrput(runner.dsGridPool, missingCells);
    encoder = GraphEncoder_create(&vm, &dw);
    memset(&error, 0, sizeof(error));
    CHECK(!capture_pools(&runner, encoder, &bytes, &len, &error) && bytes == nullptr,
        "null-payload nonzero live dsGrid capture did not hard-fail");
    GraphEncoder_free(encoder);
    arrfree(runner.dsGridPool);

    GmlBuffer negativeBuffer = {0};
    negativeBuffer.isValid = true;
    negativeBuffer.size = -1;
    negativeBuffer.alignment = 1;
    arrput(runner.gmlBufferPool, negativeBuffer);
    encoder = GraphEncoder_create(&vm, &dw);
    memset(&error, 0, sizeof(error));
    CHECK(!capture_pools(&runner, encoder, &bytes, &len, &error) && bytes == nullptr,
        "negative-size live buffer capture did not hard-fail");
    GraphEncoder_free(encoder);
    arrfree(runner.gmlBufferPool);
    return true;
}

static IniFile* make_ini(void) {
    IniFile* ini = (IniFile*) calloc(1, sizeof(IniFile));
    ini->capacity = 2;
    ini->count = 2;
    ini->sections = (IniSection*) calloc(2, sizeof(IniSection));
    ini->sections[0].name = copy_string("z-first");
    ini->sections[0].capacity = 2;
    ini->sections[0].count = 2;
    ini->sections[0].keys = (char**) calloc(2, sizeof(char*));
    ini->sections[0].values = (char**) calloc(2, sizeof(char*));
    ini->sections[0].keys[0] = copy_string("b");
    ini->sections[0].values[0] = copy_string("2");
    ini->sections[0].keys[1] = copy_string("a");
    ini->sections[0].values[1] = copy_string("1");
    ini->sections[1].name = copy_string("later");
    return ini;
}

static void free_ini(IniFile* ini) {
    if (ini == nullptr) return;
    for (int si = 0; si < ini->count; si++) {
        for (int ki = 0; ki < ini->sections[si].count; ki++) {
            free(ini->sections[si].keys[ki]);
            free(ini->sections[si].values[ki]);
        }
        free(ini->sections[si].keys);
        free(ini->sections[si].values);
        free(ini->sections[si].name);
    }
    free(ini->sections);
    free(ini);
}

static bool test_capture_file_time_input(void) {
    Runner runner;
    memset(&runner, 0, sizeof(runner));
    runner.currentIni = make_ini();
    runner.currentIniPath = copy_string("current.ini");
    runner.currentIniDirty = true;
    runner.cachedIni = make_ini();
    runner.cachedIniPath = copy_string("cached.ini");

    CaptureInstancesError error = {0};
    uint8_t* bytes = nullptr;
    size_t len = 0;
    CHECK(capture_file(&runner, &bytes, &len, &error), "capture_file failed: %s", error.message);
    VssnapFile* decodedFile = nullptr;
    CHECK(vssnap_file_decode_wire(bytes, len, &decodedFile), "captured FILE decode failed");
    CHECK(decodedFile->current.dirty == 1 && strcmp(decodedFile->current.path, "current.ini") == 0 &&
        strcmp(decodedFile->cached.path, "cached.ini") == 0 &&
        strcmp(decodedFile->current.ini.sections[0].name, "z-first") == 0 &&
        strcmp(decodedFile->current.ini.sections[0].keys[0].key, "b") == 0,
        "captured FILE paths/dirty/exact INI array order mismatch");
    vssnap_file_free(decodedFile);
    free(bytes);

    // ini_close leaves currentIniDirty untouched. A closed-but-dirty residual
    // bit is therefore legal serialized state and must round-trip exactly even
    // though no current INI payload/path exists.
    IniFile* openedCurrentIni = runner.currentIni;
    char* openedCurrentIniPath = runner.currentIniPath;
    runner.currentIni = nullptr;
    runner.currentIniPath = nullptr;
    runner.currentIniDirty = true;
    memset(&error, 0, sizeof(error));
    bytes = nullptr;
    len = 0;
    CHECK(capture_file(&runner, &bytes, &len, &error), "closed-dirty capture_file failed: %s", error.message);
    decodedFile = nullptr;
    CHECK(vssnap_file_decode_wire(bytes, len, &decodedFile), "closed-dirty captured FILE decode failed");
    CHECK(decodedFile->current.present == 0 && decodedFile->current.dirty == 1 &&
        decodedFile->current.pathPresent == 0 && decodedFile->current.ini.sectionCount == 0,
        "closed-dirty residual FILE dirty bit did not serialize exactly");
    vssnap_file_free(decodedFile);
    free(bytes);
    runner.currentIni = openedCurrentIni;
    runner.currentIniPath = openedCurrentIniPath;

    runner.deltaTime = 16666.75;
    runner.virtualTimeEnabled = true;
    runner.virtualTimeFrameLocked = true;
    runner.virtualOsTimeMs = 123456789.5;
    runner.virtualSessionNanos = 987654321;
    runner.gameSpeedOverride = 30.0;
    runner.fps = 29.5;
    runner.fpsReal = 31.5;
    for (int i = 0; i < 16; i++) runner.random.state[i] = 0xabc00000u + (uint32_t) i;
    runner.random.index = 13;
    runner.initialRandomSeed = 424242u;
    runner.randomizeEntropyEnabled = true;
    CHECK(capture_time(&runner, &bytes, &len, &error), "capture_time failed: %s", error.message);
    VssnapTime* decodedTime = nullptr;
    CHECK(vssnap_time_decode_wire(bytes, len, &decodedTime), "captured TIME decode failed");
    CHECK(decodedTime->randomIndex == 13 && decodedTime->randomState[3] == 0xabc00003u &&
        decodedTime->osTimeMs == 123456789.5 && decodedTime->sessionTimeNanos == 987654321 &&
        decodedTime->initialRandomSeed == 424242u && decodedTime->randomizeEntropyEnabled == 1,
        "captured TIME logical base/RNG/entropy mismatch");
    vssnap_time_free(decodedTime);
    free(bytes);

    runner.deltaTime = NAN;
    CHECK(!capture_time(&runner, &bytes, &len, &error),
        "capture_time accepted NaN deltaTime; required-finite negative missing");
    runner.deltaTime = 16666.75;

    RunnerKeyboardState keyboard = {0};
    RunnerMouseState mouse = {0};
    RunnerGamepadState gamepads = {0};
    keyboard.keyDown[39] = true;
    keyboard.keyMap[39] = 37;
    keyboard.lastKey = 39;
    keyboard.lastNonSaveStateKey = 39;
    keyboard.lastChar[0] = 'q';
    memcpy(keyboard.string, "hi", 3);
    keyboard.stringLen = 2;
    mouse.screenX = 1.5;
    mouse.roomY = 88.0;
    mouse.buttonDown[0] = true;
    gamepads.connectedCount = 1;
    gamepads.slots[0].connected = true;
    gamepads.slots[0].axisValue[1] = 0.25f;
    snprintf(gamepads.slots[0].description, sizeof(gamepads.slots[0].description), "pad");
    snprintf(gamepads.slots[0].guid, sizeof(gamepads.slots[0].guid), "guid");
    runner.keyboard = &keyboard;
    runner.mouse = &mouse;
    runner.gamepads = &gamepads;
    CHECK(capture_input(&runner, &bytes, &len, &error), "capture_input failed: %s", error.message);
    VssnapInpt* decodedInput = nullptr;
    CHECK(vssnap_inpt_decode_wire(bytes, len, &decodedInput), "captured INPT decode failed");
    CHECK(decodedInput->keyboard.keyDown[39] == 1 && decodedInput->keyboard.keyMap[39] == 37 &&
        strcmp(decodedInput->keyboard.string, "hi") == 0 && decodedInput->mouse.roomY == 88.0 &&
        decodedInput->gamepads[0].axisValue[1] == 0.25f,
        "captured INPT exact state mismatch");
    vssnap_inpt_free(decodedInput);
    free(bytes);

    free_ini(runner.currentIni);
    free_ini(runner.cachedIni);
    free(runner.currentIniPath);
    free(runner.cachedIniPath);
    return true;
}

typedef struct {
    DataWin dw;
    VMContext vm;
    Runner runner;
    Room rooms[2];
    RoomLayer layers[2];
    RoomLayerAssetsData assets;
    RoomLayerTilesData tilesData;
    RoomTile legacyTile;
    SpriteInstance sprite;
    RoomLayer savedLayers[1];
    RoomLayerAssetsData savedAssets;
    RoomTile savedTile;
    uint32_t tilePixels[4];
    Instance* savedInstance;
} RoomFixture;

static void room_fixture_free(RoomFixture* f) {
    // tileLayerMap is a hash map and TileLayerState is by-value; no per-entry heap allocations in this fixture.
    if (f->runner.tileLayerMap != nullptr) hmfree(f->runner.tileLayerMap);
    if (f->runner.savedRoomStates[1].tileLayerMap != nullptr) hmfree(f->runner.savedRoomStates[1].tileLayerMap);
    size_t runtimeLayerCount = (size_t)arrlen(f->runner.runtimeLayers);
    for (size_t li = 0; li < runtimeLayerCount; li++) {
        Runner_freeRuntimeLayer(&f->runner.runtimeLayers[li]);
    }
    arrfree(f->runner.runtimeLayers);
    size_t savedRuntimeLayerCount = (size_t)arrlen(f->runner.savedRoomStates[1].runtimeLayers);
    for (size_t li = 0; li < savedRuntimeLayerCount; li++) {
        Runner_freeRuntimeLayer(&f->runner.savedRoomStates[1].runtimeLayers[li]);
    }
    arrfree(f->runner.savedRoomStates[1].runtimeLayers);
    arrfree(f->runner.savedRoomStates[1].instances);
    free(f->runner.savedRoomStates);
    if (f->runner.instancesById != nullptr) hmfree(f->runner.instancesById);
    arrfree(f->runner.instances);
    if (f->savedInstance != nullptr) {
        if (f->savedInstance->selfVars.entries != nullptr) free(f->savedInstance->selfVars.entries);
        arrfree(f->savedInstance->collisionCells);
        free(f->savedInstance);
    }
}

// Shared standard ROOM fixture construction: one borrowed legacy tile
// element, one borrowed tilemap element, sprite/background elements, full
// fixed visual state, plus an initialized saved-room state for room 1.
// Negative tests plant mutations after this build, before capture.
static void room_fixture_init(RoomFixture* f) {
    memset(f, 0, sizeof(*f));
    f->runner.vmContext = &f->vm;
    f->runner.dataWin = &f->dw;
    f->vm.runner = &f->runner;
    f->vm.dataWin = &f->dw;
    f->dw.room.count = 2;
    f->dw.room.rooms = f->rooms;

    f->sprite.name = "spr_asset_instance";
    f->sprite.spriteIndex = 9;
    f->legacyTile.x = 3;
    f->legacyTile.y = 4;
    f->legacyTile.width = 16;
    f->legacyTile.height = 16;
    f->legacyTile.instanceID = 777;
    f->assets.legacyTileCount = 1;
    f->assets.legacyTiles = &f->legacyTile;
    f->assets.spriteCount = 1;
    f->assets.sprites = &f->sprite;
    f->tilePixels[0] = 10; f->tilePixels[1] = 11; f->tilePixels[2] = 12; f->tilePixels[3] = 13;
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

    f->rooms[0].present = true;
    f->rooms[0].name = "rm_current";
    f->rooms[0].persistent = false;
    f->rooms[0].payloadLoaded = true;
    f->rooms[0].layerCount = 2;
    f->rooms[0].layers = f->layers;
    f->rooms[1].present = true;
    f->rooms[1].name = "rm_saved";
    f->rooms[1].persistent = true;
    f->rooms[1].payloadLoaded = true;
    f->savedTile.x = 8;
    f->savedAssets.legacyTileCount = 1;
    f->savedAssets.legacyTiles = &f->savedTile;
    f->savedLayers[0].name = "saved_assets";
    f->savedLayers[0].id = 99;
    f->savedLayers[0].type = RoomLayerType_Assets;
    f->savedLayers[0].assetsData = &f->savedAssets;
    f->rooms[1].layerCount = 1;
    f->rooms[1].layers = f->savedLayers;

    f->runner.currentRoom = &f->rooms[0];
    f->runner.currentRoomIndex = 0;
    f->runner.currentRoomOrderPosition = 0;
    f->runner.backgroundColor = 0x112233;
    f->runner.drawBackgroundColor = true;
    f->runner.viewsEnabled = true;
    f->runner.nextLayerId = 500;
    f->runner.nextLayerDrawOrder = 44;
    f->runner.views[0].enabled = true;
    f->runner.views[0].cameraId = 0;
    f->runner.defaultCameras[0].allocated = true;
    f->runner.defaultCameras[0].viewWidth = 320;
    f->runner.userCameras[0].allocated = true;
    f->runner.userCameras[0].viewWidth = 640;
    f->runner.surfaceCamera.allocated = true;
    f->runner.guiCamera.allocated = true;
    f->runner.backgrounds[0].visible = true;
    f->runner.backgrounds[0].backgroundIndex = 3;
    int32_t tileDepthA = 20;
    int32_t tileDepthB = -10;
    hmput(f->runner.tileLayerMap, tileDepthA, ((TileLayerState){ .visible = true, .offsetX = 2.0f, .offsetY = 3.0f }));
    hmput(f->runner.tileLayerMap, tileDepthB, ((TileLayerState){ .visible = false, .offsetX = -1.0f, .offsetY = -2.0f }));

    RuntimeLayer rl0 = {0};
    rl0.id = 77; rl0.depth = -100; rl0.drawOrder = 1; rl0.visible = true; rl0.beginScript = -1; rl0.endScript = -1; rl0.shaderIndex = -1;
    RuntimeLayerElement spriteEl = {0};
    spriteEl.id = 101; spriteEl.type = RuntimeLayerElementType_Sprite; spriteEl.visible = true; spriteEl.alpha = 0.75f; spriteEl.blend = 0xff00ff;
    RuntimeSpriteElement* spritePayload = (RuntimeSpriteElement*) calloc(1, sizeof(RuntimeSpriteElement));
    spritePayload->name = f->sprite.name;
    spritePayload->spriteIndex = 9; spritePayload->x = 12; spritePayload->y = 13; spritePayload->scaleX = 2.0f; spritePayload->frameIndex = 1.0f;
    spriteEl.spriteElement = spritePayload;
    arrput(rl0.elements, spriteEl);
    RuntimeLayerElement tileEl = {0};
    tileEl.id = 102; tileEl.type = RuntimeLayerElementType_Tile; tileEl.visible = true; tileEl.alpha = 1.0f; tileEl.blend = 0xffffff;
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
    RuntimeLayerElement deadInstanceEl = {0};
    deadInstanceEl.id = 103; deadInstanceEl.type = RuntimeLayerElementType_Instance; deadInstanceEl.visible = true;
    deadInstanceEl.instanceId = 123456;
    arrput(rl0.elements, deadInstanceEl);
    arrput(f->runner.runtimeLayers, rl0);

    RuntimeLayer rl1 = {0};
    rl1.id = 88; rl1.depth = -200; rl1.drawOrder = 2; rl1.visible = true; rl1.beginScript = -1; rl1.endScript = -1; rl1.shaderIndex = -1;
    RuntimeLayerElement mapEl = {0};
    mapEl.id = 104; mapEl.type = RuntimeLayerElementType_Tilemap; mapEl.visible = true; mapEl.alpha = 1.0f; mapEl.blend = 0xffffff;
    mapEl.tilemapData = &f->tilesData;
    arrput(rl1.elements, mapEl);
    arrput(f->runner.runtimeLayers, rl1);

    f->runner.savedRoomStates = (SavedRoomState*) calloc(2, sizeof(SavedRoomState));
    SavedRoomState* saved = &f->runner.savedRoomStates[1];
    saved->initialized = true;
    saved->backgroundColor = 0x445566;
    saved->drawBackgroundColor = true;
    saved->viewsEnabled = true;
    saved->backgrounds[1].visible = true;
    saved->views[0].enabled = true;
    saved->defaultCameras[0].allocated = true;
    int32_t savedTileDepth = 7;
    hmput(saved->tileLayerMap, savedTileDepth, ((TileLayerState){ .visible = true, .offsetX = 5.0f, .offsetY = 6.0f }));
    RuntimeLayer sl = {0};
    sl.id = 99; sl.depth = 7; sl.drawOrder = 9; sl.visible = true; sl.dynamic = true; sl.dynamicName = copy_string("saved_dynamic");
    sl.beginScript = -1; sl.endScript = -1; sl.shaderIndex = -1;
    RuntimeLayerElement st = {0};
    st.id = 105; st.type = RuntimeLayerElementType_Tile; st.visible = true; st.tileElement = &f->savedTile;
    arrput(sl.elements, st);
    arrput(saved->runtimeLayers, sl);
    f->savedInstance = Instance_create(100777, 0, 1.0, 2.0);
    arrput(saved->instances, f->savedInstance);
}

static bool test_capture_layers_room(void) {
    RoomFixture f;
    room_fixture_init(&f);

    GraphEncoder* encoder = GraphEncoder_create(&f.vm, &f.dw);
    CHECK(encoder != nullptr, "GraphEncoder_create failed for ROOM capture");
    CaptureInstancesError error = {0};
    uint8_t* bytes = nullptr;
    size_t len = 0;
    CHECK(capture_layers(&f.runner, encoder, &bytes, &len, &error), "capture_layers failed: %s", error.message);
    VssnapRoom* decoded = nullptr;
    CHECK(vssnap_room_decode_wire(bytes, len, &decoded), "captured ROOM decode failed");
    CHECK(decoded->currentRoomIndex == 0 && decoded->nextLayerId == 500 && decoded->nextLayerDrawOrder == 44,
        "ROOM scalar layer counters did not round-trip");
    CHECK(decoded->tileLayerCount == 2 && decoded->tileLayers[0].depth == -10 && decoded->tileLayers[1].depth == 20,
        "ROOM tileLayerMap is not canonical ascending depth");
    CHECK(decoded->runtimeLayerCount == 2 && decoded->runtimeLayers[0].id == 77 && decoded->runtimeLayers[1].id == 88,
        "ROOM runtime layer order not exact");
    CHECK(decoded->runtimeLayers[0].elementCount == 4 &&
        decoded->runtimeLayers[0].elements[0].type == RuntimeLayerElementType_Sprite &&
        decoded->runtimeLayers[0].elements[1].type == RuntimeLayerElementType_Tile &&
        decoded->runtimeLayers[0].elements[2].type == RuntimeLayerElementType_Background &&
        decoded->runtimeLayers[0].elements[3].type == RuntimeLayerElementType_Instance,
        "ROOM element order/types not exact");
    VssnapRoomElement* wireSprite = &decoded->runtimeLayers[0].elements[0];
    CHECK(wireSprite->spritePresent == 1 && wireSprite->sprite.nameKind == VSSNAP_ROOM_SPRITE_NAME_BORROWED &&
        wireSprite->sprite.nameRebind.roomIndex == 0 && wireSprite->sprite.nameRebind.layerId == 77 &&
        wireSprite->sprite.nameRebind.elementIndex == 0,
        "RuntimeSpriteElement.name borrowed-pointer rebind key mismatch");
    VssnapRoomElement* wireTile = &decoded->runtimeLayers[0].elements[1];
    CHECK(wireTile->tilePresent == 1 && wireTile->tileProvenance == VSSNAP_ROOM_TILE_PROVENANCE_BORROWED_PARSED &&
        wireTile->tileRebind.roomIndex == 0 && wireTile->tileRebind.layerId == 77 && wireTile->tileRebind.elementIndex == 0 &&
        wireTile->tile.instanceID == 777,
        "borrowed tileElement provenance/rebind key/full tile payload mismatch");
    VssnapRoomElement* wireBackground = &decoded->runtimeLayers[0].elements[2];
    CHECK(wireBackground->backgroundPresent == 1 && wireBackground->background.spriteIndex == 4 &&
        wireBackground->background.visible == 1 && wireBackground->background.hTiled == 1 &&
        wireBackground->background.vTiled == 0 && wireBackground->background.xScale == 2.0f &&
        wireBackground->background.yScale == 0.5f && wireBackground->background.stretch == 1 &&
        wireBackground->background.xOffset == 17.0f && wireBackground->background.yOffset == 18.0f &&
        wireBackground->background.imageIndex == 2,
        "RuntimeLayerElementType_Background full payload did not round-trip");
    VssnapRoomElement* wireDead = &decoded->runtimeLayers[0].elements[3];
    CHECK(wireDead->instanceId == 123456 && wireDead->instanceLive == 0,
        "dead RuntimeLayerElement.instanceId was not serialized as dead instead of hard-failing");
    VssnapRoomElement* wireMap = &decoded->runtimeLayers[1].elements[0];
    CHECK(wireMap->tilemapPresent == 1 && wireMap->tilemap.cellCount == 4 &&
        wireMap->tilemap.tileData[0] == 10 && wireMap->tilemap.tileData[1] == 11 &&
        wireMap->tilemap.tileData[2] == 12 && wireMap->tilemap.tileData[3] == 13 &&
        wireMap->tilemap.rebind.roomIndex == 0 && wireMap->tilemap.rebind.layerId == 88,
        "tilemapData full flat integer array/rebind mismatch");
    CHECK(decoded->savedRoomCount == 1 && decoded->savedRooms[0].roomIndex == 1 &&
        decoded->savedRooms[0].runtimeLayerCount == 1 && decoded->savedRooms[0].instanceCount == 1 &&
        decoded->savedRooms[0].tileLayerCount == 1,
        "savedRoomStates initialized persistent room did not round-trip");
    CHECK(decoded->savedRooms[0].tileLayers[0].depth == 7,
        "savedRoomStates tileLayerMap canonical order mismatch");
    CHECK(decoded->savedRooms[0].instances[0].kind == VSSNAP_GRAPH_REF_INSTANCE,
        "savedRoomStates instance is not a pure INSTANCE graph ref");

    VssnapWireWriter writer;
    vssnap_wire_writer_init(&writer);
    CHECK(vssnap_room_encode_wire(decoded, &writer) && !writer.error && writer.len == len &&
        memcmp(writer.bytes, bytes, len) == 0, "ROOM decode/re-encode not byte equal");
    vssnap_wire_writer_free(&writer);

    vssnap_room_free(decoded);
    free(bytes);
    GraphEncoder_free(encoder);
    room_fixture_free(&f);
    return true;
}

static bool test_capture_layers_lazy_unload_mutation_survival(void) {
    Runner runner;
    VMContext vm;
    DataWin dw;
    Room rooms[2];
    memset(&runner, 0, sizeof(runner));
    memset(&vm, 0, sizeof(vm));
    memset(&dw, 0, sizeof(dw));
    memset(rooms, 0, sizeof(rooms));
    runner.vmContext = &vm;
    runner.dataWin = &dw;
    vm.runner = &runner;
    vm.dataWin = &dw;
    dw.room.count = 2;
    dw.room.rooms = rooms;
    dw.lazyLoadRooms = true;

    rooms[0].present = true;
    rooms[0].name = "rm_current";
    rooms[0].persistent = false;
    rooms[1].present = true;
    rooms[1].name = "rm_persistent";
    rooms[1].persistent = true;
    rooms[1].payloadLoaded = true;
    rooms[1].layerCount = 2;
    rooms[1].layers = (RoomLayer*) calloc(2, sizeof(RoomLayer));

    RoomLayerAssetsData* assets = (RoomLayerAssetsData*) calloc(1, sizeof(RoomLayerAssetsData));
    assets->legacyTileCount = 1;
    assets->legacyTiles = (RoomTile*) calloc(1, sizeof(RoomTile));
    assets->legacyTiles[0].x = 3;
    assets->legacyTiles[0].y = 4;
    assets->legacyTiles[0].width = 16;
    assets->legacyTiles[0].height = 16;
    assets->legacyTiles[0].instanceID = 777;
    rooms[1].layers[0].name = "assets";
    rooms[1].layers[0].id = 77;
    rooms[1].layers[0].type = RoomLayerType_Assets;
    rooms[1].layers[0].assetsData = assets;

    RoomLayerTilesData* tilesData = (RoomLayerTilesData*) calloc(1, sizeof(RoomLayerTilesData));
    tilesData->backgroundIndex = 5;
    tilesData->tilesX = 2;
    tilesData->tilesY = 2;
    tilesData->tileData = (uint32_t*) calloc(4, sizeof(uint32_t));
    tilesData->tileData[0] = 10;
    tilesData->tileData[1] = 11;
    tilesData->tileData[2] = 12;
    tilesData->tileData[3] = 13;
    rooms[1].layers[1].name = "tiles";
    rooms[1].layers[1].id = 88;
    rooms[1].layers[1].type = RoomLayerType_Tiles;
    rooms[1].layers[1].tilesData = tilesData;

    RuntimeLayer tileLayer = {0};
    tileLayer.id = 77;
    tileLayer.depth = -100;
    tileLayer.drawOrder = 1;
    tileLayer.visible = true;
    tileLayer.beginScript = -1;
    tileLayer.endScript = -1;
    tileLayer.shaderIndex = -1;
    RuntimeLayerElement tileElement = {0};
    tileElement.id = 101;
    tileElement.type = RuntimeLayerElementType_Tile;
    tileElement.visible = true;
    tileElement.tileElement = &assets->legacyTiles[0];
    arrput(tileLayer.elements, tileElement);
    arrput(runner.runtimeLayers, tileLayer);

    RuntimeLayer tilemapLayer = {0};
    tilemapLayer.id = 88;
    tilemapLayer.depth = -200;
    tilemapLayer.drawOrder = 2;
    tilemapLayer.visible = true;
    tilemapLayer.beginScript = -1;
    tilemapLayer.endScript = -1;
    tilemapLayer.shaderIndex = -1;
    RuntimeLayerElement tilemapElement = {0};
    tilemapElement.id = 102;
    tilemapElement.type = RuntimeLayerElementType_Tilemap;
    tilemapElement.visible = true;
    tilemapElement.tilemapData = tilesData;
    arrput(tilemapLayer.elements, tilemapElement);
    arrput(runner.runtimeLayers, tilemapLayer);

    // Mutate through the same borrowed storage that layer_tile_x/layer_tile_y
    // and tilemap_set/tilemap_set_at_pixel mutate in the live room.
    assets->legacyTiles[0].x = 91;
    assets->legacyTiles[0].y = 92;
    tilesData->tileData[1] = 77;

    Runner_makeRuntimeLayersTileDataSelfContained(runner.runtimeLayers);
    RuntimeLayerElement* copiedTileElement = &runner.runtimeLayers[0].elements[0];
    RuntimeLayerElement* copiedTilemapElement = &runner.runtimeLayers[1].elements[0];
    CHECK(copiedTileElement->tileElementOwned && copiedTileElement->tileElement != &assets->legacyTiles[0],
        "persist-time tile deep copy did not replace borrowed tileElement");
    CHECK(copiedTilemapElement->tilemapDataOwned && copiedTilemapElement->tilemapData != tilesData &&
        copiedTilemapElement->tilemapData->tileData != tilesData->tileData,
        "persist-time tilemap deep copy did not replace borrowed tilesData/tileData");
    RoomTile* ownedTileCopy = copiedTileElement->tileElement;
    RoomLayerTilesData* ownedTilemapCopy = copiedTilemapElement->tilemapData;
    Runner_makeRuntimeLayersTileDataSelfContained(runner.runtimeLayers);
    CHECK(copiedTileElement->tileElement == ownedTileCopy && copiedTilemapElement->tilemapData == ownedTilemapCopy,
        "persist-time ownership deep copy is not idempotent");

    // Mirror persistRoomState's ownership transfer, then perform the real lazy
    // payload unload. The parsed backing allocations are now gone.
    runner.savedRoomStates = (SavedRoomState*) calloc(2, sizeof(SavedRoomState));
    SavedRoomState* saved = &runner.savedRoomStates[1];
    saved->initialized = true;
    saved->runtimeLayers = runner.runtimeLayers;
    runner.runtimeLayers = nullptr;
    runner.currentRoom = &rooms[0];
    runner.currentRoomIndex = 0;
    DataWin_freeRoomPayload(&rooms[1]);
    CHECK(!rooms[1].payloadLoaded && rooms[1].layers == nullptr,
        "test fixture failed to unload persistent room payload");

    // The inactive saved copies are self-contained mutable state as well:
    // mutate them after unload and require capture to preserve those bytes too.
    saved->runtimeLayers[0].elements[0].tileElement->x = 103;
    saved->runtimeLayers[1].elements[0].tilemapData->tileData[2] = 88;

    GraphEncoder* encoder = GraphEncoder_create(&vm, &dw);
    CaptureInstancesError error = {0};
    uint8_t* bytes = nullptr;
    size_t len = 0;
    CHECK(capture_layers(&runner, encoder, &bytes, &len, &error),
        "lazy-unloaded owned tile/tilemap capture failed: %s", error.message);
    VssnapRoom* decoded = nullptr;
    CHECK(vssnap_room_decode_wire(bytes, len, &decoded), "lazy-unloaded ROOM decode failed");
    CHECK(decoded->savedRoomCount == 1 && decoded->savedRooms[0].roomIndex == 1 &&
        decoded->savedRooms[0].runtimeLayerCount == 2,
        "lazy-unloaded saved room shape mismatch");
    VssnapRoomElement* wireTile = &decoded->savedRooms[0].runtimeLayers[0].elements[0];
    CHECK(wireTile->tilePresent == 1 && wireTile->tileProvenance == VSSNAP_ROOM_TILE_PROVENANCE_OWNED_PERSISTED_PARSED &&
        wireTile->tileRebind.present == 0 &&
        wireTile->tile.x == 103 && wireTile->tile.y == 92 && wireTile->tile.instanceID == 777,
        "mutated borrowed tile payload/provenance did not survive lazy room-payload unload");
    VssnapRoomElement* wireTilemap = &decoded->savedRooms[0].runtimeLayers[1].elements[0];
    CHECK(wireTilemap->tilemapPresent == 1 && wireTilemap->tilemap.cellCount == 4 &&
        wireTilemap->tilemap.tileData[0] == 10 && wireTilemap->tilemap.tileData[1] == 77 &&
        wireTilemap->tilemap.tileData[2] == 88 && wireTilemap->tilemap.tileData[3] == 13,
        "mutated borrowed tilemap cell payload did not survive lazy room-payload unload");
    CHECK(wireTilemap->tilemap.rebind.present == 1 && wireTilemap->tilemap.rebind.roomIndex == 1 &&
        wireTilemap->tilemap.rebind.layerId == 88,
        "owned tilemap semantic rebind identity mismatch");

    vssnap_room_free(decoded);
    free(bytes);

    // Churn repeated restore/persist ownership transfers plus mutation/capture
    // cycles. The copies must remain idempotently owned with noUAF, leak, or
    // double-free across the lifecycle.
    for (int cycle = 0; cycle < 8; cycle++) {
        runner.runtimeLayers = saved->runtimeLayers;
        saved->runtimeLayers = nullptr;
        Runner_makeRuntimeLayersTileDataSelfContained(runner.runtimeLayers);
        saved->runtimeLayers = runner.runtimeLayers;
        runner.runtimeLayers = nullptr;
        saved->runtimeLayers[0].elements[0].tileElement->x += 1;
        saved->runtimeLayers[1].elements[0].tilemapData->tileData[2] += 1;

        bytes = nullptr;
        len = 0;
        memset(&error, 0, sizeof(error));
        CHECK(capture_layers(&runner, encoder, &bytes, &len, &error),
            "lazy-unload churn capture %d failed: %s", cycle, error.message);
        decoded = nullptr;
        CHECK(vssnap_room_decode_wire(bytes, len, &decoded), "lazy-unload churn ROOM decode %d failed", cycle);
        CHECK(decoded->savedRooms[0].runtimeLayers[0].elements[0].tile.x == 104 + cycle &&
            decoded->savedRooms[0].runtimeLayers[1].elements[0].tilemap.tileData[2] == 89u + (uint32_t)cycle,
            "lazy-unload churn cycle %d lost owned mutations", cycle);
        vssnap_room_free(decoded);
        free(bytes);
    }
    GraphEncoder_free(encoder);
    for (size_t i = 0; i < (size_t)arrlen(saved->runtimeLayers); i++) {
        Runner_freeRuntimeLayer(&saved->runtimeLayers[i]);
    }
    arrfree(saved->runtimeLayers);
    free(runner.savedRoomStates);
    return true;
}

/* ===[ ROOM finite-validation and tile-provenance negatives ]===
 *
 * The serialized ROOM scalar transforms (camera geometry/matrices, background
 * positions/scales/speeds/alpha, tile-layer offsets, runtime layer
 * offsets/speeds, element alpha, sprite transforms, tile transforms,
 * background-element transforms) must reject NaN/±Inf at BOTH boundaries:
 * capture (live state → wire validation hard-fail) and decode (non-finite
 * wire bytes → strict decode rejection). The field table covers every
 * serialized ROOM float scalar; variants cycle NaN/+Inf/-Inf across rows.
 */

typedef enum {
    NF_CAMERA_VIEWX, NF_CAMERA_VIEWY, NF_CAMERA_ANGLE, NF_CAMERA_VIEWMATRIX, NF_CAMERA_PROJMATRIX,
    NF_USERCAMERA_VIEWX, NF_SURFACECAM_ANGLE, NF_GUICAM_PROJMATRIX,
    NF_BACKGROUND_X, NF_BACKGROUND_Y, NF_BACKGROUND_SPEEDX, NF_BACKGROUND_SPEEDY,
    NF_BACKGROUND_XSCALE, NF_BACKGROUND_YSCALE, NF_BACKGROUND_ALPHA,
    NF_TILELAYER_OFFSETX, NF_TILELAYER_OFFSETY,
    NF_LAYER_XOFFSET, NF_LAYER_YOFFSET, NF_LAYER_HSPEED, NF_LAYER_VSPEED,
    NF_ELEMENT_ALPHA,
    NF_SPRITE_SCALEX, NF_SPRITE_SCALEY, NF_SPRITE_ANIMSPEED, NF_SPRITE_FRAMEINDEX, NF_SPRITE_ROTATION,
    NF_TILE_SCALEX, NF_TILE_SCALEY, NF_TILE_ALPHA,
    NF_BGEL_XSCALE, NF_BGEL_YSCALE, NF_BGEL_ALPHA, NF_BGEL_XOFFSET, NF_BGEL_YOFFSET,
    NF_SAVED_CAMERA_VIEWX, NF_SAVED_CAMERA_VIEWMATRIX, NF_SAVED_BACKGROUND_X, NF_SAVED_BACKGROUND_ALPHA,
    NF_SAVED_TILELAYER_OFFSETX, NF_SAVED_LAYER_HSPEED, NF_SAVED_TILE_SCALEX, NF_SAVED_TILE_ALPHA,
    NF_FIELD_COUNT
} NonfiniteFieldId;

static const char* nf_field_names[NF_FIELD_COUNT] = {
    "camera.viewX", "camera.viewY", "camera.viewAngle", "camera.viewMatrix", "camera.projectionMatrix",
    "userCamera.viewX", "surfaceCamera.viewAngle", "guiCamera.projectionMatrix",
    "background.x", "background.y", "background.speedX", "background.speedY",
    "background.xScale", "background.yScale", "background.alpha",
    "tileLayer.offsetX", "tileLayer.offsetY",
    "layer.xOffset", "layer.yOffset", "layer.hSpeed", "layer.vSpeed",
    "element.alpha",
    "sprite.scaleX", "sprite.scaleY", "sprite.animationSpeed", "sprite.frameIndex", "sprite.rotation",
    "tile.scaleX", "tile.scaleY", "tile.alpha",
    "backgroundElement.xScale", "backgroundElement.yScale", "backgroundElement.alpha",
    "backgroundElement.xOffset", "backgroundElement.yOffset",
    "saved.camera.viewX", "saved.camera.viewMatrix", "saved.background.x", "saved.background.alpha",
    "saved.tileLayer.offsetX", "saved.layer.hSpeed", "saved.tile.scaleX", "saved.tile.alpha"
};

static float nf_bad_value(int variant) {
    if (variant == 0) return nanf("");
    if (variant == 1) return INFINITY;
    return -INFINITY;
}

static void nf_plant(RoomFixture* f, int field, float value) {
    switch (field) {
        case NF_CAMERA_VIEWX: f->runner.defaultCameras[0].viewX = value; break;
        case NF_CAMERA_VIEWY: f->runner.defaultCameras[0].viewY = value; break;
        case NF_CAMERA_ANGLE: f->runner.defaultCameras[0].viewAngle = value; break;
        case NF_CAMERA_VIEWMATRIX: f->runner.defaultCameras[0].viewMatrix.m[5] = value; break;
        case NF_CAMERA_PROJMATRIX: f->runner.defaultCameras[0].projectionMatrix.m[3] = value; break;
        case NF_USERCAMERA_VIEWX: f->runner.userCameras[0].viewX = value; break;
        case NF_SURFACECAM_ANGLE: f->runner.surfaceCamera.viewAngle = value; break;
        case NF_GUICAM_PROJMATRIX: f->runner.guiCamera.projectionMatrix.m[9] = value; break;
        case NF_BACKGROUND_X: f->runner.backgrounds[0].x = value; break;
        case NF_BACKGROUND_Y: f->runner.backgrounds[0].y = value; break;
        case NF_BACKGROUND_SPEEDX: f->runner.backgrounds[0].speedX = value; break;
        case NF_BACKGROUND_SPEEDY: f->runner.backgrounds[0].speedY = value; break;
        case NF_BACKGROUND_XSCALE: f->runner.backgrounds[0].xScale = value; break;
        case NF_BACKGROUND_YSCALE: f->runner.backgrounds[0].yScale = value; break;
        case NF_BACKGROUND_ALPHA: f->runner.backgrounds[0].alpha = value; break;
        case NF_TILELAYER_OFFSETX: {
            int32_t key = 20;
            ptrdiff_t idx = hmgeti(f->runner.tileLayerMap, key);
            if (idx >= 0) f->runner.tileLayerMap[idx].value.offsetX = value;
        } break;
        case NF_TILELAYER_OFFSETY: {
            int32_t key = -10;
            ptrdiff_t idx = hmgeti(f->runner.tileLayerMap, key);
            if (idx >= 0) f->runner.tileLayerMap[idx].value.offsetY = value;
        } break;
        case NF_LAYER_XOFFSET: f->runner.runtimeLayers[0].xOffset = value; break;
        case NF_LAYER_YOFFSET: f->runner.runtimeLayers[0].yOffset = value; break;
        case NF_LAYER_HSPEED: f->runner.runtimeLayers[0].hSpeed = value; break;
        case NF_LAYER_VSPEED: f->runner.runtimeLayers[0].vSpeed = value; break;
        case NF_ELEMENT_ALPHA: f->runner.runtimeLayers[0].elements[0].alpha = value; break;
        case NF_SPRITE_SCALEX: f->runner.runtimeLayers[0].elements[0].spriteElement->scaleX = value; break;
        case NF_SPRITE_SCALEY: f->runner.runtimeLayers[0].elements[0].spriteElement->scaleY = value; break;
        case NF_SPRITE_ANIMSPEED: f->runner.runtimeLayers[0].elements[0].spriteElement->animationSpeed = value; break;
        case NF_SPRITE_FRAMEINDEX: f->runner.runtimeLayers[0].elements[0].spriteElement->frameIndex = value; break;
        case NF_SPRITE_ROTATION: f->runner.runtimeLayers[0].elements[0].spriteElement->rotation = value; break;
        case NF_TILE_SCALEX: f->legacyTile.scaleX = value; break;
        case NF_TILE_SCALEY: f->legacyTile.scaleY = value; break;
        case NF_TILE_ALPHA: f->legacyTile.alpha = value; break;
        case NF_BGEL_XSCALE: f->runner.runtimeLayers[0].elements[2].backgroundElement->xScale = value; break;
        case NF_BGEL_YSCALE: f->runner.runtimeLayers[0].elements[2].backgroundElement->yScale = value; break;
        case NF_BGEL_ALPHA: f->runner.runtimeLayers[0].elements[2].backgroundElement->alpha = value; break;
        case NF_BGEL_XOFFSET: f->runner.runtimeLayers[0].elements[2].backgroundElement->xOffset = value; break;
        case NF_BGEL_YOFFSET: f->runner.runtimeLayers[0].elements[2].backgroundElement->yOffset = value; break;
        case NF_SAVED_CAMERA_VIEWX: f->runner.savedRoomStates[1].defaultCameras[0].viewX = value; break;
        case NF_SAVED_CAMERA_VIEWMATRIX: f->runner.savedRoomStates[1].defaultCameras[0].viewMatrix.m[7] = value; break;
        case NF_SAVED_BACKGROUND_X: f->runner.savedRoomStates[1].backgrounds[0].x = value; break;
        case NF_SAVED_BACKGROUND_ALPHA: f->runner.savedRoomStates[1].backgrounds[0].alpha = value; break;
        case NF_SAVED_TILELAYER_OFFSETX: {
            int32_t key = 7;
            ptrdiff_t idx = hmgeti(f->runner.savedRoomStates[1].tileLayerMap, key);
            if (idx >= 0) f->runner.savedRoomStates[1].tileLayerMap[idx].value.offsetX = value;
        } break;
        case NF_SAVED_LAYER_HSPEED: f->runner.savedRoomStates[1].runtimeLayers[0].hSpeed = value; break;
        case NF_SAVED_TILE_SCALEX: f->savedTile.scaleX = value; break;
        case NF_SAVED_TILE_ALPHA: f->savedTile.alpha = value; break;
        default: break;
    }
}

static bool test_capture_layers_room_nonfinite_rejection(void) {
    bool sawNan = false, sawPosInf = false, sawNegInf = false;
    for (int field = 0; field < NF_FIELD_COUNT; field++) {
        int variant = field % 3;
        if (variant == 0) sawNan = true;
        else if (variant == 1) sawPosInf = true;
        else sawNegInf = true;
        RoomFixture f;
        room_fixture_init(&f);
        nf_plant(&f, field, nf_bad_value(variant));
        GraphEncoder* encoder = GraphEncoder_create(&f.vm, &f.dw);
        CHECK(encoder != nullptr, "GraphEncoder_create failed for nonfinite capture negative");
        CaptureInstancesError error = {0};
        uint8_t* bytes = nullptr;
        size_t len = 0;
        bool captured = capture_layers(&f.runner, encoder, &bytes, &len, &error);
        if (captured) {
            fprintf(stderr, "FAIL: nonfinite %s capture succeeded (must hard-fail)\n", nf_field_names[field]);
            free(bytes);
            GraphEncoder_free(encoder);
            room_fixture_free(&f);
            return false;
        }
        if (strstr(error.message, "not finite") == nullptr) {
            fprintf(stderr, "FAIL: nonfinite %s capture rejection is not the named finite diagnostic: %s\n",
                nf_field_names[field], error.message);
            GraphEncoder_free(encoder);
            room_fixture_free(&f);
            return false;
        }
        GraphEncoder_free(encoder);
        room_fixture_free(&f);
    }
    CHECK(sawNan && sawPosInf && sawNegInf, "capture-negative variant coverage incomplete");
    return true;
}

/* Patch exactly one occurrence of a 32-bit LE pattern inside the byte stream.
 * The uniqueness requirement is load-bearing: a colliding needle would patch
 * the wrong field and silently invalidate the negative. */
static bool patch_unique_bits32(uint8_t* bytes, size_t len, uint32_t needle, uint32_t replacement) {
    size_t found = 0;
    size_t pos = 0;
    for (size_t i = 0; i + 4 <= len; i++) {
        uint32_t v = (uint32_t) bytes[i] | ((uint32_t) bytes[i + 1] << 8) |
            ((uint32_t) bytes[i + 2] << 16) | ((uint32_t) bytes[i + 3] << 24);
        if (v == needle) {
            found++;
            pos = i;
        }
    }
    if (found != 1) return false;
    bytes[pos] = (uint8_t) (replacement & 0xffu);
    bytes[pos + 1] = (uint8_t) ((replacement >> 8) & 0xffu);
    bytes[pos + 2] = (uint8_t) ((replacement >> 16) & 0xffu);
    bytes[pos + 3] = (uint8_t) ((replacement >> 24) & 0xffu);
    return true;
}

static bool test_room_decode_nonfinite_rejection(void) {
    const float sentinel = 8192.25f;
    uint32_t sentinelBits = 0;
    memcpy(&sentinelBits, &sentinel, sizeof(sentinelBits));
    for (int field = 0; field < NF_FIELD_COUNT; field++) {
        int variant = (field + 1) % 3;
        float bad = nf_bad_value(variant);
        uint32_t badBits = 0;
        memcpy(&badBits, &bad, sizeof(badBits));
        RoomFixture f;
        room_fixture_init(&f);
        nf_plant(&f, field, sentinel);
        GraphEncoder* encoder = GraphEncoder_create(&f.vm, &f.dw);
        CHECK(encoder != nullptr, "GraphEncoder_create failed for decode negative");
        CaptureInstancesError error = {0};
        uint8_t* bytes = nullptr;
        size_t len = 0;
        if (!capture_layers(&f.runner, encoder, &bytes, &len, &error)) {
            fprintf(stderr, "FAIL: sentinel-planted %s capture failed: %s\n", nf_field_names[field], error.message);
            GraphEncoder_free(encoder);
            room_fixture_free(&f);
            return false;
        }
        // Sanity: the unpatched sentinel capture decodes.
        VssnapRoom* decoded = nullptr;
        if (!vssnap_room_decode_wire(bytes, len, &decoded)) {
            fprintf(stderr, "FAIL: unpatched sentinel %s bytes did not decode\n", nf_field_names[field]);
            free(bytes);
            GraphEncoder_free(encoder);
            room_fixture_free(&f);
            return false;
        }
        vssnap_room_free(decoded);
        if (!patch_unique_bits32(bytes, len, sentinelBits, badBits)) {
            fprintf(stderr, "FAIL: sentinel for %s is not unique in the wire bytes\n", nf_field_names[field]);
            free(bytes);
            GraphEncoder_free(encoder);
            room_fixture_free(&f);
            return false;
        }
        decoded = nullptr;
        if (vssnap_room_decode_wire(bytes, len, &decoded)) {
            fprintf(stderr, "FAIL: nonfinite-patched %s wire bytes decoded successfully\n", nf_field_names[field]);
            vssnap_room_free(decoded);
            free(bytes);
            GraphEncoder_free(encoder);
            room_fixture_free(&f);
            return false;
        }
        free(bytes);
        GraphEncoder_free(encoder);
        room_fixture_free(&f);
    }
    return true;
}

static bool test_tile_provenance_wire_negatives(void) {
    // Capture-side invariant: a dynamic tile element that is not owned is a
    // shape the runtime never produces; capture must hard-fail with the named
    // diagnostic instead of silently misclassifying provenance.
    {
        RoomFixture f;
        room_fixture_init(&f);
        // The borrowed legacy tile is not owned; flipping only its dynamic flag
        // creates the invalid (owned=0, dynamic=1) shape. Borrowed memory
        // ownership is unchanged, so teardown remains exact.
        f.runner.runtimeLayers[0].elements[1].tileElementDynamic = true;
        GraphEncoder* encoder = GraphEncoder_create(&f.vm, &f.dw);
        CHECK(encoder != nullptr, "GraphEncoder_create failed for provenance negative");
        CaptureInstancesError error = {0};
        uint8_t* bytes = nullptr;
        size_t len = 0;
        bool captured = capture_layers(&f.runner, encoder, &bytes, &len, &error);
        CHECK(!captured, "dynamic-but-not-owned tile capture succeeded (must hard-fail)");
        CHECK(strstr(error.message, "dynamic tile element is not owned") != nullptr,
            "dynamic-not-owned capture rejection is not the named diagnostic: %s", error.message);
        GraphEncoder_free(encoder);
        room_fixture_free(&f);
    }
    // Decode-side tri-state validation: mutate decoded structs and require the
    // wire-shape validator to reject each malformed provenance shape.
    {
        RoomFixture f;
        room_fixture_init(&f);
        GraphEncoder* encoder = GraphEncoder_create(&f.vm, &f.dw);
        CaptureInstancesError error = {0};
        uint8_t* bytes = nullptr;
        size_t len = 0;
        CHECK(capture_layers(&f.runner, encoder, &bytes, &len, &error),
            "baseline provenance capture failed: %s", error.message);
        VssnapRoom* decoded = nullptr;
        CHECK(vssnap_room_decode_wire(bytes, len, &decoded), "baseline provenance decode failed");
        // The borrowed tile element must validate as-is (provenance 0 + rebind).
        CHECK(vssnap_room_validate_wire_shape(decoded) == NULL, "baseline decoded room does not validate");
        VssnapRoomElement* tileElement = &decoded->runtimeLayers[0].elements[1];
        CHECK(tileElement->tileProvenance == VSSNAP_ROOM_TILE_PROVENANCE_BORROWED_PARSED,
            "baseline borrowed tile provenance is not 0");

        // Out-of-range provenance value must be rejected.
        tileElement->tileProvenance = 3;
        CHECK(vssnap_room_validate_wire_shape(decoded) != NULL,
            "provenance 3 was not rejected by wire-shape validation");
        tileElement->tileProvenance = 255;
        CHECK(vssnap_room_validate_wire_shape(decoded) != NULL,
            "provenance 255 was not rejected by wire-shape validation");
        tileElement->tileProvenance = VSSNAP_ROOM_TILE_PROVENANCE_BORROWED_PARSED;

        // Owned provenance legs on a borrowed (rebind-bearing) element violate
        // the rebind invariant in both directions.
        tileElement->tileProvenance = VSSNAP_ROOM_TILE_PROVENANCE_OWNED_DYNAMIC;
        CHECK(vssnap_room_validate_wire_shape(decoded) != NULL,
            "owned-dynamic provenance with a present rebind key was not rejected");
        tileElement->tileProvenance = VSSNAP_ROOM_TILE_PROVENANCE_OWNED_PERSISTED_PARSED;
        CHECK(vssnap_room_validate_wire_shape(decoded) != NULL,
            "owned-persisted-parsed provenance with a present rebind key was not rejected");
        // Borrowed provenance without a rebind key must be rejected.
        tileElement->tileProvenance = VSSNAP_ROOM_TILE_PROVENANCE_BORROWED_PARSED;
        tileElement->tileRebind.present = 0;
        tileElement->tileRebind.roomIndex = 0;
        tileElement->tileRebind.layerId = 0;
        tileElement->tileRebind.elementIndex = 0;
        CHECK(vssnap_room_validate_wire_shape(decoded) != NULL,
            "borrowed provenance without a rebind key was not rejected");
        // Non-tile elements must carry provenance 0.
        VssnapRoomElement* spriteElement = &decoded->runtimeLayers[0].elements[0];
        spriteElement->tileProvenance = VSSNAP_ROOM_TILE_PROVENANCE_OWNED_DYNAMIC;
        CHECK(vssnap_room_validate_wire_shape(decoded) != NULL,
            "non-tile element with nonzero provenance was not rejected");
        vssnap_room_free(decoded);

        // Byte-level end-to-end: patching the provenance byte to 3 in the wire
        // stream must make strict decode fail. The tile element id is rewritten
        // to a distinctive needle before capture so the byte offset is found
        // unambiguously; provenance sits 17 bytes after the id (u32 id, u8 type,
        // u8 visible, f32 alpha, u32 blend, 3x u8 present flags, u8 tilePresent).
        room_fixture_free(&f);
        room_fixture_init(&f);
        f.runner.runtimeLayers[0].elements[1].id = 0x0BADCAFEu;
        free(bytes);
        bytes = nullptr;
        len = 0;
        memset(&error, 0, sizeof(error));
        CHECK(capture_layers(&f.runner, encoder, &bytes, &len, &error),
            "needle provenance capture failed: %s", error.message);
        size_t needleCount = 0;
        size_t needlePos = 0;
        for (size_t i = 0; i + 4 <= len; i++) {
            if (bytes[i] == 0xFE && bytes[i + 1] == 0xCA && bytes[i + 2] == 0xAD && bytes[i + 3] == 0x0B) {
                needleCount++;
                needlePos = i;
            }
        }
        CHECK(needleCount == 1, "tile element needle is not unique in wire bytes (%zu)", needleCount);
        CHECK(bytes[needlePos + 4] == 7, "needle is not the tile element header (layerelementtype_tile=7)");
        size_t provenanceOffset = needlePos + 17;
        CHECK(bytes[provenanceOffset] == VSSNAP_ROOM_TILE_PROVENANCE_BORROWED_PARSED,
            "expected borrowed provenance byte at computed offset");
        bytes[provenanceOffset] = 3;
        decoded = nullptr;
        CHECK(!vssnap_room_decode_wire(bytes, len, &decoded),
            "wire bytes with provenance byte 3 decoded successfully");
        free(bytes);
        GraphEncoder_free(encoder);
        room_fixture_free(&f);
    }
    return true;
}

static bool test_capture_layers_saved_room_ordering(void) {
    Runner runner;
    VMContext vm;
    DataWin dw;
    Room rooms[3];
    memset(&runner, 0, sizeof(runner));
    memset(&vm, 0, sizeof(vm));
    memset(&dw, 0, sizeof(dw));
    memset(rooms, 0, sizeof(rooms));
    runner.vmContext = &vm;
    runner.dataWin = &dw;
    vm.runner = &runner;
    vm.dataWin = &dw;
    dw.room.count = 3;
    dw.room.rooms = rooms;
    for (int i = 0; i < 3; i++) {
        rooms[i].present = true;
        rooms[i].persistent = true;
    }
    runner.currentRoom = &rooms[1];
    runner.currentRoomIndex = 1;
    runner.savedRoomStates = (SavedRoomState*) calloc(3, sizeof(SavedRoomState));

    // Initialize high-to-low deliberately: output identity order must be the
    // canonical room-index order, not registration/mutation order.
    runner.savedRoomStates[2].initialized = true;
    runner.savedRoomStates[2].backgroundColor = 0x222222;
    runner.savedRoomStates[0].initialized = true;
    runner.savedRoomStates[0].backgroundColor = 0x000000;

    GraphEncoder* encoder = GraphEncoder_create(&vm, &dw);
    CaptureInstancesError error = {0};
    uint8_t* bytes = nullptr;
    size_t len = 0;
    CHECK(capture_layers(&runner, encoder, &bytes, &len, &error), "multi-room capture_layers failed: %s", error.message);
    VssnapRoom* decoded = nullptr;
    CHECK(vssnap_room_decode_wire(bytes, len, &decoded), "multi-room ROOM decode failed");
    CHECK(decoded->savedRoomCount == 2 && decoded->savedRooms[0].roomIndex == 0 && decoded->savedRooms[1].roomIndex == 2,
        "initialized saved persistent rooms are not canonically ascending by roomIndex");
    CHECK(decoded->savedRooms[0].backgroundColor == 0x000000 && decoded->savedRooms[1].backgroundColor == 0x222222,
        "multi-room saved visual payloads attached to wrong canonical room order");

    vssnap_room_free(decoded);
    free(bytes);
    GraphEncoder_free(encoder);
    free(runner.savedRoomStates);
    return true;
}

static void vspc_set_cell(DsGrid* grid, int x, int y, RValue value) {
    grid->items[x + y * grid->width] = value;
}

static bool test_capture_vspc_golden(void) {
    Runner runner;
    VMContext vm;
    DataWin dw;
    GameObject object;
    Variable variable;
    memset(&runner, 0, sizeof(runner));
    memset(&vm, 0, sizeof(vm));
    memset(&dw, 0, sizeof(dw));
    memset(&object, 0, sizeof(object));
    memset(&variable, 0, sizeof(variable));
    runner.vmContext = &vm;
    runner.dataWin = &dw;
    vm.runner = &runner;
    vm.dataWin = &dw;
    object.present = true;
    object.name = "obj_inventory";
    dw.objt.count = 1;
    dw.objt.objects = &object;
    variable.name = "ds_player_info";
    variable.instanceType = INSTANCE_SELF;
    variable.varID = 42;
    dw.vari.variableCount = 1;
    dw.vari.variables = &variable;

    Instance* inventory = Instance_create(100001, 0, 0.0, 0.0);
    arrput(runner.instances, inventory);
    /* Exercise the production object-bucket resolution branch, not just the
     * fixture fallback: mirror the live instances array membership and order in
     * a real per-object bucket table exactly as the runner's lockstep appends
     * produce it. Every reordering in the duplicate pins below mirrors both
     * arrays, so capture_vspc resolves through instancesByObject here. */
    runner.instancesByObject = (Instance***) calloc(dw.objt.count, sizeof(Instance**));
    arrput(runner.instancesByObject[0], inventory);
    DsGrid empty0 = {0};
    empty0.freed = true;
    arrput(runner.dsGridPool, empty0);
    arrput(runner.dsGridPool, empty0);
    arrput(runner.dsGridPool, empty0);
    DsGrid grid = {0};
    grid.width = 23;
    grid.height = 4;
    grid.items = (RValue*) calloc((size_t) 23 * 4, sizeof(RValue));
    for (int i = 0; i < 23 * 4; i++) grid.items[i] = RValue_makeUndefined();
    vspc_set_cell(&grid, 2, 0, RValue_makeReal(1.5));
    vspc_set_cell(&grid, 2, 1, RValue_makeInt32(2));
    vspc_set_cell(&grid, 2, 2, RValue_makeInt64(3));
    vspc_set_cell(&grid, 2, 3, RValue_makeReal(-0.0));
    vspc_set_cell(&grid, 4, 2, RValue_makeBool(true));
    vspc_set_cell(&grid, 4, 3, RValue_makeBool(false));
    vspc_set_cell(&grid, 5, 2, RValue_makeReal(5.25));
    vspc_set_cell(&grid, 5, 3, RValue_makeString("lineage"));
    vspc_set_cell(&grid, 6, 1, RValue_makeInt32(-7));
    vspc_set_cell(&grid, 6, 3, RValue_makeReal(8.5));
    vspc_set_cell(&grid, 8, 0, RValue_makeUndefined());
    vspc_set_cell(&grid, 8, 1, RValue_makeInt64(INT64_C(9000000000000)));
    vspc_set_cell(&grid, 9, 0, RValue_makeReal(11.0));
    vspc_set_cell(&grid, 9, 1, RValue_makeString("x"));
    vspc_set_cell(&grid, 9, 2, RValue_makeReal(13.0));
    vspc_set_cell(&grid, 9, 3, RValue_makeInt32(14));
    vspc_set_cell(&grid, 10, 0, RValue_makeReal(15.0));
    vspc_set_cell(&grid, 10, 1, RValue_makeBool(true));
    arrput(runner.dsGridPool, grid);
    RValue* varSlot = IntRValueHashMap_getOrInsertUndefined(&inventory->selfVars, 42);
    *varSlot = RValue_makeReal(3.0);

    CaptureInstancesError error = {0};
    uint8_t* bytes = nullptr;
    size_t len = 0;
    CHECK(capture_vspc(&runner, &bytes, &len, &error), "capture_vspc failed: %s", error.message);
    CHECK(len == 33, "VSPC payload length is %zu, expected exactly 33", len);
    VssnapVspc* decoded = nullptr;
    CHECK(vssnap_vspc_decode_wire(bytes, len, &decoded), "VSPC decode failed");
    static const uint8_t expected[32] = {
        0xac,0x05,0xe6,0x3b,0xc4,0xda,0xd2,0xa4,0x03,0xa2,0x00,0x56,0xd4,0x2d,0xfc,0x64,
        0xe6,0x7f,0xe3,0xbf,0x36,0x51,0xf2,0xc9,0xe8,0x8a,0x4f,0xbf,0xb8,0x74,0x51,0xea
    };
    CHECK(decoded->present == 1 && memcmp(decoded->sha256, expected, 32) == 0,
        "VSPC golden digest mismatch (literal canonical tag table)");
    vssnap_vspc_free(decoded);
    free(bytes);

    /* Duplicate obj_inventory is genuine donor game state, not an inconsistency:
     * rm_room7 carries an authored persistent copy while the boot instance keeps
     * traveling, so later rooms run with two live copies. Capture must resolve
     * exactly like VM_findInstanceByTarget object-index resolution: the first
     * ACTIVE instance in object order. */
    Instance* duplicate = Instance_create(100002, 0, 0.0, 0.0);
    arrput(runner.instances, duplicate);
    arrput(runner.instancesByObject[0], duplicate);
    /* The duplicate carries its own distinct grid from the start so every phase
     * below is discriminating at its own assertion: a resolution picking the
     * wrong instance digests the wrong grid and fails the comparison instead of
     * erroring on a missing ds_player_info. */
    DsGrid dupGrid = {0};
    dupGrid.width = 23;
    dupGrid.height = 4;
    dupGrid.items = (RValue*) calloc((size_t) 23 * 4, sizeof(RValue));
    for (int i = 0; i < 23 * 4; i++) dupGrid.items[i] = RValue_makeUndefined();
    arrput(runner.dsGridPool, dupGrid);
    RValue* dupVarSlot = IntRValueHashMap_getOrInsertUndefined(&duplicate->selfVars, 42);
    *dupVarSlot = RValue_makeReal(4.0);

    // A duplicate appended AFTER the original does not change the resolution:
    // the first active instance still wins, so the digest is the golden one.
    memset(&error, 0, sizeof(error));
    CHECK(capture_vspc(&runner, &bytes, &len, &error), "VSPC capture with trailing duplicate failed: %s", error.message);
    CHECK(len == 33, "VSPC trailing-duplicate payload length is %zu", len);
    VssnapVspc* dupDecoded = nullptr;
    CHECK(vssnap_vspc_decode_wire(bytes, len, &dupDecoded), "VSPC trailing-duplicate decode failed");
    CHECK(dupDecoded->present == 1 && memcmp(dupDecoded->sha256, expected, 32) == 0,
        "trailing duplicate changed the resolved inventory digest");
    vssnap_vspc_free(dupDecoded);
    free(bytes);
    bytes = nullptr;

    // A duplicate ordered FIRST with its own distinct grid wins the resolution,
    // exactly as the VM's bucket-head pick would.
    runner.instances[0] = duplicate;
    runner.instances[1] = inventory;
    runner.instancesByObject[0][0] = duplicate;
    runner.instancesByObject[0][1] = inventory;
    memset(&error, 0, sizeof(error));
    CHECK(capture_vspc(&runner, &bytes, &len, &error), "VSPC leading-duplicate capture failed: %s", error.message);
    uint8_t* leadingBytes = bytes;
    size_t leadingLen = len;
    bytes = nullptr;
    CHECK(leadingLen == 33, "VSPC leading-duplicate payload length is %zu", leadingLen);
    VssnapVspc* leadingDecoded = nullptr;
    CHECK(vssnap_vspc_decode_wire(leadingBytes, leadingLen, &leadingDecoded), "VSPC leading-duplicate decode failed");
    CHECK(leadingDecoded->present == 1 && memcmp(leadingDecoded->sha256, expected, 32) != 0,
        "leading duplicate did not win the resolution over the original");
    vssnap_vspc_free(leadingDecoded);

    // Deactivating the leading duplicate skips it exactly like the VM active test:
    // resolution falls through to the original inventory and its golden digest.
    duplicate->active = false;
    memset(&error, 0, sizeof(error));
    CHECK(capture_vspc(&runner, &bytes, &len, &error), "VSPC inactive-leader capture failed: %s", error.message);
    VssnapVspc* inactiveDecoded = nullptr;
    CHECK(vssnap_vspc_decode_wire(bytes, len, &inactiveDecoded), "VSPC inactive-leader decode failed");
    CHECK(inactiveDecoded->present == 1 && memcmp(inactiveDecoded->sha256, expected, 32) == 0,
        "inactive leading duplicate was not skipped in favour of the original");
    vssnap_vspc_free(inactiveDecoded);
    free(bytes);
    bytes = nullptr;

    // Restore the original ordering and reactivate for the remaining negative pins.
    duplicate->active = true;
    runner.instances[0] = inventory;
    runner.instances[1] = duplicate;
    runner.instancesByObject[0][0] = inventory;
    runner.instancesByObject[0][1] = duplicate;
    arrpop(runner.instances);
    arrpop(runner.instancesByObject[0]);
    free(duplicate->selfVars.entries);
    duplicate->selfVars.entries = nullptr;
    duplicate->selfVars.capacity = 0;
    duplicate->selfVars.mask = 0;
    duplicate->selfVars.count = 0;
    arrpop(runner.dsGridPool);
    free(dupGrid.items);
    free(leadingBytes);

    // A non-scalar lineage cell hard-fails.
    RValue nonScalar = {0};
    nonScalar.type = RVALUE_ARRAY;
    vspc_set_cell(&grid, 2, 0, nonScalar);
    CHECK(!capture_vspc(&runner, &bytes, &len, &error), "VSPC accepted non-scalar lineage cell");
    vspc_set_cell(&grid, 2, 0, RValue_makeReal(1.5));

    free(grid.items);
    arrfree(runner.dsGridPool);
    arrfree(runner.instances);
    arrfree(runner.instancesByObject[0]);
    free(runner.instancesByObject);
    if (inventory->selfVars.entries != nullptr) free(inventory->selfVars.entries);
    arrfree(inventory->collisionCells);
    arrfree(duplicate->collisionCells);
    free(inventory);
    free(duplicate);
    return true;
}

/* The production pins above exercise the object-bucket branch. This companion
 * pins the synthetic-fixture fallback (no instancesByObject table): the array
 * scan must resolve first-active in runner->instances order and skip inactive
 * leaders exactly like the bucket walk, so fixture-level captures cannot
 * silently diverge from production resolution. */
static bool test_capture_vspc_fallback_order(void) {
    Runner runner;
    VMContext vm;
    DataWin dw;
    GameObject object;
    Variable variable;
    memset(&runner, 0, sizeof(runner));
    memset(&vm, 0, sizeof(vm));
    memset(&dw, 0, sizeof(dw));
    memset(&object, 0, sizeof(object));
    memset(&variable, 0, sizeof(variable));
    runner.vmContext = &vm;
    runner.dataWin = &dw;
    vm.runner = &runner;
    vm.dataWin = &dw;
    object.present = true;
    object.name = "obj_inventory";
    dw.objt.count = 1;
    dw.objt.objects = &object;
    variable.name = "ds_player_info";
    variable.instanceType = INSTANCE_SELF;
    variable.varID = 42;
    dw.vari.variableCount = 1;
    dw.vari.variables = &variable;

    // Grid slot 0 belongs to the leading instance, slot 1 to the trailing one.
    // The grids differ in exactly one lineage cell, so their digests differ.
    DsGrid gridA = {0};
    gridA.width = 23;
    gridA.height = 4;
    gridA.items = (RValue*) calloc((size_t) 23 * 4, sizeof(RValue));
    for (int i = 0; i < 23 * 4; i++) gridA.items[i] = RValue_makeUndefined();
    vspc_set_cell(&gridA, 2, 0, RValue_makeReal(1.0));
    arrput(runner.dsGridPool, gridA);
    DsGrid gridB = {0};
    gridB.width = 23;
    gridB.height = 4;
    gridB.items = (RValue*) calloc((size_t) 23 * 4, sizeof(RValue));
    for (int i = 0; i < 23 * 4; i++) gridB.items[i] = RValue_makeUndefined();
    vspc_set_cell(&gridB, 2, 0, RValue_makeReal(2.0));
    arrput(runner.dsGridPool, gridB);

    Instance* leader = Instance_create(100001, 0, 0.0, 0.0);
    arrput(runner.instances, leader);
    RValue* leaderSlot = IntRValueHashMap_getOrInsertUndefined(&leader->selfVars, 42);
    *leaderSlot = RValue_makeReal(0.0);
    Instance* trailer = Instance_create(100002, 0, 0.0, 0.0);
    arrput(runner.instances, trailer);
    RValue* trailerSlot = IntRValueHashMap_getOrInsertUndefined(&trailer->selfVars, 42);
    *trailerSlot = RValue_makeReal(1.0);

    CaptureInstancesError error = {0};
    uint8_t* bytes = nullptr;
    size_t len = 0;
    CHECK(capture_vspc(&runner, &bytes, &len, &error), "fallback leader capture failed: %s", error.message);
    VssnapVspc* leaderDecoded = nullptr;
    CHECK(vssnap_vspc_decode_wire(bytes, len, &leaderDecoded), "fallback leader decode failed");
    CHECK(leaderDecoded->present == 1, "fallback leader resolution absent");
    uint8_t leaderDigest[32];
    memcpy(leaderDigest, leaderDecoded->sha256, 32);
    vssnap_vspc_free(leaderDecoded);
    free(bytes);
    bytes = nullptr;

    // Reordering the array must reorder the fallback resolution exactly.
    runner.instances[0] = trailer;
    runner.instances[1] = leader;
    memset(&error, 0, sizeof(error));
    CHECK(capture_vspc(&runner, &bytes, &len, &error), "fallback reordered capture failed: %s", error.message);
    VssnapVspc* reorderedDecoded = nullptr;
    CHECK(vssnap_vspc_decode_wire(bytes, len, &reorderedDecoded), "fallback reordered decode failed");
    CHECK(reorderedDecoded->present == 1 && memcmp(reorderedDecoded->sha256, leaderDigest, 32) != 0,
        "fallback resolution did not follow the array order");
    vssnap_vspc_free(reorderedDecoded);
    free(bytes);
    bytes = nullptr;

    // An inactive leader is skipped in favour of the next active instance.
    trailer->active = false;
    memset(&error, 0, sizeof(error));
    CHECK(capture_vspc(&runner, &bytes, &len, &error), "fallback inactive-leader capture failed: %s", error.message);
    VssnapVspc* inactiveDecoded = nullptr;
    CHECK(vssnap_vspc_decode_wire(bytes, len, &inactiveDecoded), "fallback inactive-leader decode failed");
    CHECK(inactiveDecoded->present == 1 && memcmp(inactiveDecoded->sha256, leaderDigest, 32) == 0,
        "fallback did not skip the inactive leader");
    vssnap_vspc_free(inactiveDecoded);
    free(bytes);
    bytes = nullptr;

    free(gridA.items);
    free(gridB.items);
    arrfree(runner.dsGridPool);
    arrfree(runner.instances);
    if (leader->selfVars.entries != nullptr) free(leader->selfVars.entries);
    if (trailer->selfVars.entries != nullptr) free(trailer->selfVars.entries);
    arrfree(leader->collisionCells);
    arrfree(trailer->collisionCells);
    free(leader);
    free(trailer);
    return true;
}

static bool test_has_streams_true(const AudioSystem* audio) {
    (void) audio;
    return true;
}

static bool test_unsupported_matrix(void) {
    Runner runner;
    memset(&runner, 0, sizeof(runner));
    runner.currentVertexFormatId = 1;
    runner.xboxAccountPickerPendingId = -1;
    CHECK(capture_unsupported_find_active(&runner) == nullptr,
        "idle runner was not idle: %s", capture_unsupported_find_active(&runner));

    runner.physics = (struct PhysicsEngine*) (uintptr_t) 1;
    const char* reason = capture_unsupported_find_active(&runner);
    CHECK(reason != nullptr && strstr(reason, "physics") != nullptr, "physics hard-fail reason missing");
    runner.physics = nullptr;

    runner.physicsResources = (struct PhysicsResources*) (uintptr_t) 1;
    reason = capture_unsupported_find_active(&runner);
    CHECK(reason != nullptr && strstr(reason, "physicsResources") != nullptr, "physicsResources hard-fail reason missing");
    runner.physicsResources = nullptr;

    DataWin physicsDw;
    Room physicsRoomsPresent[2];
    memset(&physicsDw, 0, sizeof(physicsDw));
    memset(physicsRoomsPresent, 0, sizeof(physicsRoomsPresent));
    physicsDw.room.count = 2;
    physicsDw.room.rooms = physicsRoomsPresent;
    runner.dataWin = &physicsDw;
    runner.physicsRooms = (struct PhysicsEngine**) calloc(2, sizeof(struct PhysicsEngine*));
    runner.physicsRooms[1] = (struct PhysicsEngine*) (uintptr_t) 1;
    reason = capture_unsupported_find_active(&runner);
    CHECK(reason != nullptr && strstr(reason, "physicsRooms") != nullptr, "physicsRooms hard-fail reason missing");
    free(runner.physicsRooms);
    runner.physicsRooms = nullptr;

    Instance* physicsInstance = Instance_create(100001, 0, 0.0, 0.0);
    physicsInstance->physicsBody = (struct PhysicsBody*) (uintptr_t) 1;
    arrput(runner.instances, physicsInstance);
    reason = capture_unsupported_find_active(&runner);
    CHECK(reason != nullptr && strstr(reason, "physicsBody") != nullptr, "live physicsBody hard-fail reason missing");
    arrfree(runner.instances);
    runner.instances = nullptr;
    physicsInstance->physicsBody = nullptr;
    Instance_free(physicsInstance);

    runner.savedRoomStates = (SavedRoomState*) calloc(2, sizeof(SavedRoomState));
    runner.savedRoomStates[1].initialized = true;
    Instance* savedPhysicsInstance = Instance_create(100002, 0, 0.0, 0.0);
    savedPhysicsInstance->physicsBody = (struct PhysicsBody*) (uintptr_t) 1;
    arrput(runner.savedRoomStates[1].instances, savedPhysicsInstance);
    reason = capture_unsupported_find_active(&runner);
    CHECK(reason != nullptr && strstr(reason, "physicsBody") != nullptr, "saved physicsBody hard-fail reason missing");
    arrfree(runner.savedRoomStates[1].instances);
    savedPhysicsInstance->physicsBody = nullptr;
    Instance_free(savedPhysicsInstance);
    free(runner.savedRoomStates);
    runner.savedRoomStates = nullptr;
    runner.dataWin = nullptr;

    ParticleSystem particleSystem = {0};
    arrput(runner.particleSystemPool, particleSystem);
    reason = capture_unsupported_find_active(&runner);
    CHECK(reason != nullptr && strstr(reason, "particles") != nullptr, "particles hard-fail reason missing");
    arrfree(runner.particleSystemPool);
    runner.particleSystemPool = nullptr;

    ParticleType particleType = {0};
    arrput(runner.particleTypePool, particleType);
    reason = capture_unsupported_find_active(&runner);
    CHECK(reason != nullptr && strstr(reason, "particleTypePool") != nullptr, "particleTypePool hard-fail reason missing");
    arrfree(runner.particleTypePool);
    runner.particleTypePool = nullptr;

    arrput(runner.vertexFormats, (VmVertexFormat*) (uintptr_t) 1);
    reason = capture_unsupported_find_active(&runner);
    CHECK(reason != nullptr && strstr(reason, "vertexFormats") != nullptr, "vertexFormats hard-fail reason missing");
    arrfree(runner.vertexFormats);
    runner.vertexFormats = nullptr;

    runner.newVertexFormat = (VmVertexFormat*) (uintptr_t) 1;
    reason = capture_unsupported_find_active(&runner);
    CHECK(reason != nullptr && strstr(reason, "newVertexFormat") != nullptr, "newVertexFormat hard-fail reason missing");
    runner.newVertexFormat = nullptr;

    arrput(runner.vertexBuffers, (Buffer_Vertex*) (uintptr_t) 1);
    reason = capture_unsupported_find_active(&runner);
    CHECK(reason != nullptr && strstr(reason, "vertexBuffers") != nullptr, "vertexBuffers hard-fail reason missing");
    arrfree(runner.vertexBuffers);
    runner.vertexBuffers = nullptr;

    runner.vertexBufferCount = 1;
    reason = capture_unsupported_find_active(&runner);
    CHECK(reason != nullptr && strstr(reason, "vertexBufferCount") != nullptr, "vertexBufferCount hard-fail reason missing");
    runner.vertexBufferCount = 0;

    runner.vertexFormatBit = 1;
    reason = capture_unsupported_find_active(&runner);
    CHECK(reason != nullptr && strstr(reason, "vertex") != nullptr, "vertexFormatBit hard-fail reason missing");
    runner.vertexFormatBit = 0;
    runner.currentVertexFormatId = 0;
    reason = capture_unsupported_find_active(&runner);
    CHECK(reason != nullptr && strstr(reason, "currentVertexFormatId") != nullptr,
        "currentVertexFormatId idle sentinel wrong (idle is 1, not 0)");
    runner.currentVertexFormatId = 1;

    runner.xboxAccountPickerPendingId = 0;
    reason = capture_unsupported_find_active(&runner);
    CHECK(reason != nullptr && strstr(reason, "xboxAccountPickerPendingId") != nullptr,
        "xboxAccountPickerPendingId idle sentinel wrong (idle is -1, not 0)");
    runner.xboxAccountPickerPendingId = -1;
    runner.asyncBufferGroupActive = true;
    reason = capture_unsupported_find_active(&runner);
    CHECK(reason != nullptr && strstr(reason, "async") != nullptr, "async hard-fail reason missing");
    runner.asyncBufferGroupActive = false;

    AsyncSaveLoadCompletion completion = {0};
    arrput(runner.asyncSaveLoadQueue, completion);
    reason = capture_unsupported_find_active(&runner);
    CHECK(reason != nullptr && strstr(reason, "asyncSaveLoadQueue") != nullptr, "asyncSaveLoadQueue hard-fail reason missing");
    arrfree(runner.asyncSaveLoadQueue);
    runner.asyncSaveLoadQueue = nullptr;

    runner.asyncBufferGroupName = (char*) "group";
    reason = capture_unsupported_find_active(&runner);
    CHECK(reason != nullptr && strstr(reason, "asyncBufferGroupName") != nullptr, "asyncBufferGroupName hard-fail reason missing");
    runner.asyncBufferGroupName = nullptr;

    AsyncBufferOp asyncOp = {0};
    arrput(runner.asyncBufferGroupOps, asyncOp);
    reason = capture_unsupported_find_active(&runner);
    CHECK(reason != nullptr && strstr(reason, "asyncBufferGroupOps") != nullptr, "asyncBufferGroupOps hard-fail reason missing");
    arrfree(runner.asyncBufferGroupOps);
    runner.asyncBufferGroupOps = nullptr;

    runner.xboxAccountPickerPadIndex = 2;
    reason = capture_unsupported_find_active(&runner);
    CHECK(reason != nullptr && strstr(reason, "xboxAccountPickerPadIndex") != nullptr, "xboxAccountPickerPadIndex hard-fail reason missing");
    runner.xboxAccountPickerPadIndex = 0;

    CallLaterEntry callLater = {0};
    arrput(runner.callLaterEntries, callLater);
    reason = capture_unsupported_find_active(&runner);
    CHECK(reason != nullptr && strstr(reason, "call_later") != nullptr, "call_later hard-fail reason missing");
    arrfree(runner.callLaterEntries);
    runner.callLaterEntries = nullptr;

    AudioEmitter audioEmitter = {0};
    arrput(runner.audioEmitters, audioEmitter);
    reason = capture_unsupported_find_active(&runner);
    CHECK(reason != nullptr && strstr(reason, "audioEmitters") != nullptr, "audioEmitters hard-fail reason missing");
    arrfree(runner.audioEmitters);
    runner.audioEmitters = nullptr;

    AudioSystem audio;
    AudioSystemVtable audioVtable;
    memset(&audio, 0, sizeof(audio));
    memset(&audioVtable, 0, sizeof(audioVtable));
    audio.vtable = &audioVtable;
    runner.audioSystem = &audio;
    CHECK(capture_unsupported_find_active(&runner) == nullptr,
        "guarded missing hasActiveStreams vtable hook was not treated as no streams");
    audioVtable.hasActiveStreams = test_has_streams_true;
    reason = capture_unsupported_find_active(&runner);
    CHECK(reason != nullptr && strstr(reason, "audio") != nullptr, "active audio stream hard-fail reason missing");
    audioVtable.hasActiveStreams = nullptr;
    int dummyFmod = 0;
    audio.fmodSystem = (struct FmodSystem*) &dummyFmod;
    reason = capture_unsupported_find_active(&runner);
    CHECK(reason != nullptr && strstr(reason, "fmodSystem") != nullptr, "fmodSystem hard-fail reason missing");
    audio.fmodSystem = nullptr;
    runner.audioSystem = nullptr;

    runner.openTextFiles[3].isOpen = true;
    reason = capture_unsupported_find_active(&runner);
    CHECK(reason != nullptr && strstr(reason, "openTextFiles") != nullptr, "open text file hard-fail reason missing");
    runner.openTextFiles[3].isOpen = false;
    runner.openBinaryFiles[2].isOpen = true;
    reason = capture_unsupported_find_active(&runner);
    CHECK(reason != nullptr && strstr(reason, "openBinaryFiles") != nullptr, "open binary file hard-fail reason missing");
    runner.openBinaryFiles[2].isOpen = false;
    arrput(runner.fileFindResults, copy_string("file.txt"));
    runner.fileFindPosition = 1;
    reason = capture_unsupported_find_active(&runner);
    CHECK(reason != nullptr && strstr(reason, "file_find") != nullptr, "active file_find hard-fail reason missing");
    free(runner.fileFindResults[0]);
    arrfree(runner.fileFindResults);
    runner.fileFindResults = nullptr;
    runner.fileFindPosition = 0;

    Renderer renderer;
    memset(&renderer, 0, sizeof(renderer));
    runner.renderer = &renderer;
    CHECK(capture_unsupported_find_active(&runner) == nullptr,
        "null/default D3D state was incorrectly nontrivial");
    renderer.d3d = (D3DState*) calloc(1, sizeof(D3DState));
    renderer.d3d->write = true;
    renderer.d3d->perspective = true;
    CHECK(capture_unsupported_find_active(&runner) == nullptr,
        "default allocated D3D state was incorrectly nontrivial");
    renderer.d3d->write = false;
    reason = capture_unsupported_find_active(&runner);
    CHECK(reason != nullptr && strstr(reason, "d3d") != nullptr, "d3d write=false hard-fail reason missing");
    renderer.d3d->write = true;

    // Model-pool shape itself is observable because slots are append/reuse:
    // even an empty live model slot and even a freed tombstone must hard-fail.
    D3DModel emptyLiveModel = {0};
    arrput(renderer.d3d->models, emptyLiveModel);
    reason = capture_unsupported_find_active(&runner);
    CHECK(reason != nullptr && strstr(reason, "d3d model pool shape") != nullptr,
        "empty live d3d model slot hard-fail reason missing");
    renderer.d3d->models[0].freed = true;
    reason = capture_unsupported_find_active(&runner);
    CHECK(reason != nullptr && strstr(reason, "d3d model pool shape") != nullptr,
        "tombstoned d3d model slot hard-fail reason missing");
    renderer.d3d->models[0].freed = false;
    renderer.d3d->models[0].recording = true;
    reason = capture_unsupported_find_active(&runner);
    CHECK(reason != nullptr && strstr(reason, "recording") != nullptr,
        "recording d3d model hard-fail reason missing");
    renderer.d3d->models[0].recording = false;
    D3DPrimitive primitive = {0};
    arrput(renderer.d3d->models[0].primitives, primitive);
    reason = capture_unsupported_find_active(&runner);
    CHECK(reason != nullptr && strstr(reason, "primitive payload") != nullptr,
        "primitive-bearing d3d model hard-fail reason missing");
    arrfree(renderer.d3d->models[0].primitives);
    arrfree(renderer.d3d->models);
    renderer.d3d->models = nullptr;
    free(renderer.d3d);
    renderer.d3d = nullptr;
    renderer.drawDepth = 0.01f;
    reason = capture_unsupported_find_active(&runner);
    CHECK(reason != nullptr && strstr(reason, "drawDepth") != nullptr, "d3d drawDepth hard-fail reason missing");

    return true;
}

typedef bool (*TestFn)(void);

static bool run_test(const char* name, TestFn fn) {
    bool ok = fn();
    printf("%s: %s\n", name, ok ? "PASS" : "FAIL");
    return ok;
}

int main(void) {
    int failures = 0;
    if (!run_test("dscr wire roundtrip", test_dscr_wire_roundtrip)) failures++;
    if (!run_test("file/time/input wire roundtrip", test_file_time_input_wire_roundtrip)) failures++;
    if (!run_test("capture pools ds_map scramble", test_capture_pools_dsmap_scramble)) failures++;
    if (!run_test("dscr zero-shape negative validation", test_dscr_zero_shape_negative_validation)) failures++;
    if (!run_test("capture file/time/input", test_capture_file_time_input)) failures++;
    if (!run_test("capture layers room", test_capture_layers_room)) failures++;
    if (!run_test("capture layers saved room ordering", test_capture_layers_saved_room_ordering)) failures++;
    if (!run_test("capture layers lazy-unload mutation survival", test_capture_layers_lazy_unload_mutation_survival)) failures++;
    if (!run_test("capture layers room nonfinite rejection", test_capture_layers_room_nonfinite_rejection)) failures++;
    if (!run_test("room decode nonfinite rejection", test_room_decode_nonfinite_rejection)) failures++;
    if (!run_test("tile provenance wire negatives", test_tile_provenance_wire_negatives)) failures++;
    if (!run_test("capture vspc golden", test_capture_vspc_golden)) failures++;
    if (!run_test("capture vspc fallback order", test_capture_vspc_fallback_order)) failures++;
    if (!run_test("unsupported matrix", test_unsupported_matrix)) failures++;
    if (failures != 0) {
        fprintf(stderr, "capture_pools: %d test group(s) failed\n", failures);
        return 1;
    }
    puts("capture_pools: PASS");
    return 0;
}
